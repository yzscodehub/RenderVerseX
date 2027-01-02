"""Cook the paired 4x4 Gorge raygen and first-step reconstruction experiment."""
import argparse
import json
from pathlib import Path
import re
import shutil
import struct
import sys

HERE = Path(__file__).resolve().parent
GI = HERE.parents[2]/"DynamicGI"
sys.path.insert(0,str(GI/"Reflections/Fallback"))
from cook_retrace import COOK, ROOT, SOURCE, TREE, RAY, check, compile_pair, inventory, once, parts, sha, write

HOME = ROOT/"build/N0"
FIXTURE = TREE/"Tests/Fixtures/Gfx25CandidateShaders/DX12"
MARKER = ".rvx-gfx25-candidate-dx12-shaders"
BODY = HERE/"ReceiverProbe.hlsli"
SPATIAL = "RayTracing/DiffuseGISpatial.hlsl"
ENTRIES = {RAY:("RayGeneration","DiffuseGIRayGen","lib_6_3"),SPATIAL:("Compute","CSMain","cs_6_0")}
SCHEMA = "RVX.Gorge.ProbeCook.v1"


def shader(asset,text):
    body = BODY.read_text(encoding="utf8")
    check("GorgeAnchor" not in text and "#include" not in body and "register(" not in body,
          "Unexpected probe source or dependency")
    if asset==RAY:
        entry = '[shader("raygeneration")]\nvoid DiffuseGIRayGen()'
        text = once(text,entry,"#define RVX_GORGE_PROBE_RAY 1\n"+body+"\n"+entry)
        loop = "\n    for(uint sampleIndex=0;valid && sampleIndex<GIExtentSamplesSeed.z;++sampleIndex)"
        # All receivers participate in the original wave reductions. Only real
        # trace calls increment rays/hits. Sequence and frame seed stay intact.
        text = once(text,loop,"""
    uint probePhase = 0u;
    bool sharedProbe = false;
    if (valid && !backfacing) sharedProbe = GorgeShare(pixel,probePhase);
    for(uint sampleIndex=0;!sharedProbe && valid && sampleIndex<GIExtentSamplesSeed.z;++sampleIndex)""")
        return once(text,"    GIOutput[pixel]=float4(irradiance,1);",
                    "    GIOutput[pixel]=sharedProbe ? float4(0,0,0,2u+probePhase) : float4(irradiance,1);")

    check(asset==SPATIAL,"Unexpected probe entry")
    text = once(text,"[numthreads(8,8,1)]",body+"\n[numthreads(8,8,1)]")
    text = once(text,"    if(center.a<0.5) {Output[id.xy]=center;return;}",
                """    uint2 source;
    if (!GorgeRestore(id.xy,center,source)) { Output[id.xy]=0; return; }""")
    text = once(text,"    float depth=LinearDepth(id.xy);","""    float depth=LinearDepth(id.xy);
    if (!isfinite(depth) || depth <= 0 || !all(isfinite(normal)))
    {
        Output[id.xy]=center;
        return;
    }""")
    text = once(text,"        if(value.a<0.5) continue;","""        if (x == 0 && y == 0)
            value = center;
        else if ((any(source != id.xy) && all(p == int2(source))) || !GorgeValid(value))
            continue;""")
    text = once(text,"        if(agreement<0.9) continue;","""        const float neighborDepth = LinearDepth(p);
        if (!isfinite(agreement) || agreement < 0.9 || !isfinite(neighborDepth) || neighborDepth <= 0)
            continue;""")
    text = once(text,"abs(depth-LinearDepth(p))","abs(depth-neighborDepth)")
    return once(text,"    Output[id.xy]=float4(sum/max(total,1e-8),center.a);",
                """    const float3 filtered = sum/max(total,1e-8);
    Output[id.xy]=float4(total > 1e-8 && all(isfinite(filtered)) && all(filtered <= 65504.0)
                         ? filtered : center.rgb,1.0);""")


def selection(spec):
    rows = [p for p in spec["programs"] if "DX12" in p["backends"] and p["asset"] in ENTRIES and
            (p["stage"],p["entry"])==ENTRIES[p["asset"]][:2]]
    check(len(rows)==2 and {p["asset"] for p in rows}==set(ENTRIES),"Expected exactly two probe entries")
    return {**spec,"programs":rows}


def key(asset):
    _,entry,profile = ENTRIES[asset]
    return b"".join(struct.pack("<I",len(s))+s.encode("ascii") for s in (asset,entry,profile,entry))


def validate(control,candidate):
    check(len(control)==len(candidate)==4 and control[:2]==candidate[:2] and
          control[1]==bytes(4) and control[3] and control[3]==candidate[3] and
          all(row[2].startswith(b"DXBC") for row in (control,candidate)) and control[2]!=candidate[2],
          "Expected new DXIL with unchanged key, permutation and reflection")
    asset, = [a for a in ENTRIES if key(a)==control[0]]
    return asset


def check_package(stock,shaders,changed,overrides):
    check(MARKER in stock and stock.keys()==shaders.keys() and len(changed)==2 and
          all(re.fullmatch(r"DX12/[0-9a-f]{16}\.rvxshader",k) for k in changed) and
          changed.keys()==overrides.keys() and set(overrides.values())==set(ENTRIES) and
          {k:v for k,v in shaders.items() if v!=stock[k]}==changed,"Unexpected probe package delta")


def main(tag):
    check(Path.cwd().resolve()==ROOT and HOME.resolve(strict=True)==HOME and
          re.fullmatch("[a-z][a-z0-9-]{0,40}",tag),"Expected fresh N0 tag")
    root = HOME/tag
    root.mkdir()
    result = dict(schema=SCHEMA,backend="dx12",status="invalid",passed=False,spacing=4,
                  scope="2560x1440 single-layer environment irradiance, 1 spp, both spatial steps then history. "
                        "Raw contains private tags. Thin silhouettes use geometric support, not leaf identity.")
    try:
        inputs = (Path(__file__).resolve(),BODY,COOK,GI/"Reflections/Fallback/cook_retrace.py",
                  GI/"catalog_parity.py",GI/"room.py",GI/"probes.py",
                  ROOT/"Source/Runtime/Render/Private/RayTracing/DiffuseGI.cpp")
        pins = {p:sha(p) for p in inputs}
        result["pins"] = {p.relative_to(ROOT).as_posix():v for p,v in pins.items()}
        stock = result["stock"] = inventory(FIXTURE)
        original = result["originalSources"] = inventory(SOURCE)
        source = root/"source"
        shutil.copytree(SOURCE,source)
        check(inventory(source)==original and MARKER in stock,"Incomplete source or DX12 fixture")
        catalog = root/"probe.rvxshadercatalog.json"
        write(catalog,selection(json.loads((source/"Programs.rvxshadercatalog.json").read_bytes())))
        result["catalogSha256"] = sha(catalog)
        controls = compile_pair(root,"DX12",catalog,"control")
        check(inventory(source)==original and all(k in stock and parts(p,"DX12")==parts(FIXTURE/k,"DX12")
              for k,p in controls.items()),"Fresh DX12 controls differ from stock")
        expected = result["privateSources"] = dict(original)
        for asset in ENTRIES:
            path = source/asset
            path.write_text(shader(asset,path.read_text(encoding="utf-8-sig")),encoding="utf8",newline="\n")
            expected[asset] = sha(path)
        pair = compile_pair(root,"DX12",catalog,"candidate")
        check(controls.keys()==pair.keys(),"Changed program filenames")
        overrides = {k:validate(parts(FIXTURE/k,"DX12"),parts(p,"DX12")) for k,p in pair.items()}
        package = root/"Shaders"
        shutil.copytree(FIXTURE,package)
        for k,p in pair.items():
            shutil.copyfile(p,package/k)
        result.update(overrides=overrides,control={k:sha(p) for k,p in controls.items()},
                      changed={k:sha(p) for k,p in pair.items()},shaders=inventory(package))
        check_package(stock,result["shaders"],result["changed"],overrides)
        check(inventory(source)==expected and inventory(SOURCE)==original and inventory(FIXTURE)==stock and
              sha(catalog)==result["catalogSha256"] and all(sha(p)==h for p,h in pins.items()),"Cook input drift")
        result.update(status="measured",passed=True)
        print("Verified DX12 screen probe pair",overrides,flush=True)
    except Exception as exc:
        result["error"] = f"{type(exc).__name__}: {exc}"
        raise
    finally:
        write(root/"result.json",result)


if __name__=="__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    main(**vars(parser.parse_args()))
