"""Cook two isolated fallback entries and retain all other Release program bytes."""
import argparse
import json
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys

HERE = Path(__file__).resolve().parent
ROOT = next(p for p in HERE.parents if (p/"Tests/RenderQuality/DynamicGI/room.py").is_file())
GI = ROOT/"Tests/RenderQuality/DynamicGI"
sys.path.insert(0,str(GI))
from catalog_parity import parts
from probes import COOK, SOURCE
from room import TREE, check, sha, write

HOME = ROOT/"build/G3"
BODY = HERE/"Retrace.hlsli"
RAY = "RayTracing/RayTracedDiffuseGI.hlsl"
SECONDARY = "RayTracing/RoomRetrace.hlsl"
SSR = "Reflection/HiZScreenSpaceReflection.hlsl"
ENTRIES = {RAY:("RayGeneration","DiffuseGIRayGen"),SSR:("Pixel","PSResolve")}
SCHEMA = "RVX.Room.RetraceCook.v1"
REGIONS = ("all","hearth","mirror","floor","window")
COUNTERS = ["rays","invalid","hits","transmission","failureMask","firstPixel","instance","valueBits"] + [
    f"{region}.{counter}" for region in REGIONS for counter in ("examined","eligible","applied","allMiss")]


def once(text,anchor,replacement):
    check(text.count(anchor)==1,"Changed retrace anchor: "+anchor)
    return text.replace(anchor,replacement)


def shader(asset,text,variant="shared"):
    check(variant in ("shared","full","contact","grazing"),"Unexpected path length mode")
    if asset == SSR:
        # Even a tiny nonzero screen-space contribution must not be replaced.
        # Do not modify PSResolve's radiance calculation or local-probe handling.
        return once(text,"    const bool screenSpaceRoute = confidence > 0.001;",
                    "    const bool screenSpaceRoute = confidence != 0.0;")
    check(asset==RAY and "RetraceGlobalFallback" not in text,"Not an original non-layered ray program")
    body = BODY.read_text(encoding="utf8")
    check("#include" not in body and "register(" not in body,"Unexpected shader dependency or binding")
    if variant == "grazing":
        body = "#define RVX_CONTACT_GRAZING 1\n"+body
    if variant in ("contact","grazing"):
        # A contact ray that escapes the first 20 cm retains the original IBL
        # lobe. Do not cap subsequent transport from a real nearby hit.
        text = once(text,"GIPayload GITrace(float3 origin,float3 direction)",
                    "GIPayload GITrace(float3 origin,float3 direction,bool shortSegment=false)")
        text = once(text,"ray.TMax=GICameraAndDistance.w;",
                    "ray.TMax=shortSegment ? min(GICameraAndDistance.w,0.20) : GICameraAndDistance.w;")
        text = once(text,"GIPayload hit=GITrace(position,direction);",
                    "GIPayload hit=GITrace(position,direction,GIEnvironmentAndBias.w==3.0 && segment==0u);")
    entry = '[shader("raygeneration")]\nvoid DiffuseGIRayGen()'
    text = once(text,entry,body+"\n"+entry)
    anchor = """    if (any(pixel>=GIExtentSamplesSeed.xy)) return;
    GIOutput[pixel]=0;"""
    return once(text,anchor,"""    if (any(pixel>=GIExtentSamplesSeed.xy)) return;
#if !RVX_GI_SEPARATE_POINT && !RVX_GI_POINT_BOUNCE_REFERENCE
    [branch] if (GIEnvironmentAndBias.w == 2.0 || GIEnvironmentAndBias.w == 3.0)
    {
        RetraceGlobalFallback(pixel);
        return;
    }
#endif
    GIOutput[pixel]=0;""")


def inventory(root):
    return {p.relative_to(root).as_posix():sha(p) for p in sorted(root.rglob("*")) if p.is_file()}


def selected(spec,target):
    rows = [r for r in spec["programs"] if target in r["backends"] and
            (r["stage"],r["entry"])==ENTRIES.get(r["asset"])]
    check(len(rows)==2 and {r["asset"] for r in rows}==set(ENTRIES),"Missing or duplicate fallback entry")
    return {**spec,"programs":rows}


def compatible_layout(asset,original,modified):
    if original == modified:
        return True
    # The hit shader already reads t10[256]. The private raygen now also
    # reads its last two entries, in the existing all-ray descriptor range.
    # Permit only that precise declaration, with every other byte intact.
    if asset != RAY or len(original)<8 or len(modified)<8:
        return False
    version,count = struct.unpack_from("<2I",original)
    if version != 1 or count > 256 or struct.unpack_from("<2I",modified)!=(version,count+1):
        return False
    declaration = struct.pack("<I10s4I",10,b"GITextures",0,10,4,256)
    if declaration in original or modified.count(declaration)!=1:
        return False
    offset = 8
    for _ in range(count+1):
        if modified.startswith(declaration,offset):
            return modified[8:offset]+modified[offset+len(declaration):] == original[8:]
        if len(modified)-offset < 4:
            return False
        offset += struct.unpack_from("<I",modified,offset)[0]+20
    return False


def validate_parts(control,candidate):
    check(len(control)==len(candidate)==4 and all(control) and all(candidate) and
          control[:2]==candidate[:2] and control[2]!=candidate[2],"Unchanged code or shader identity drift")
    size, = struct.unpack_from("<I",control[0])
    check(0 < size <= len(control[0])-4,"Invalid shader asset name")
    asset = control[0][4:4+size].decode("utf8")
    check(asset in ENTRIES,"Unrequested shader asset")
    check(compatible_layout(asset,control[3],candidate[3]),"Unexpected reflected resource change: "+asset)
    expected = ENTRIES[asset][1].encode("utf8")
    check(control[0][4+size:].startswith(struct.pack("<I",len(expected))+expected),
          "Wrong entry within the requested shader asset")
    return asset


def compile_pair(root,target,spec,name):
    output = root/name
    command = list(map(str,(COOK,"--source",root/"source","--output",output,"--shader-catalog",spec,
                            "--shader-backend",target,"--fail-on-errors")))
    write(root/(name+"-command.json"),command)
    with (root/(name+".log")).open("xb") as log:
        subprocess.run(command,cwd=root,stdout=log,stderr=subprocess.STDOUT,timeout=480,check=True,
                       creationflags=subprocess.CREATE_NO_WINDOW)
    programs = {p.relative_to(output).as_posix():p for p in output.rglob("*.rvxshader")}
    check(len(programs)==2 and all(p.parent==output/target for p in programs.values()),
          "Expected exactly two cooked programs for the selected backend")
    return programs


def check_package(stock,shaders,changed,*,extra=None):
    check(set(shaders)==set(stock).union([extra] if extra else []) and len(changed)==2 and
          (not extra or (extra in changed and extra not in stock)) and
          {k:v for k,v in shaders.items() if v!=stock.get(k)}==changed,"Unexpected staged delta")


def original_asset(parts):
    # Prove that only the asset path in the private ray program key changed.
    key = parts[0]
    prefix = struct.pack("<I",len(SECONDARY))+SECONDARY.encode()
    check(key.startswith(prefix),"Wrong private program key")
    return [struct.pack("<I",len(RAY))+RAY.encode()+key[len(prefix):],*parts[1:]]


def main(tag,backend,variant="shared"):
    check(Path.cwd().resolve()==ROOT and HOME.resolve()==HOME and re.fullmatch("[a-z][a-z0-9-]{0,40}",tag)
          and backend in ("dx12","vulkan"),"Expected a fresh local retrace tag")
    root = HOME/tag
    root.mkdir()
    result = dict(schema=SCHEMA,backend=backend,variant=variant,status="invalid",passed=False,diagnosticBytes=256,
                  counters=COUNTERS+["noValidDirection"],reservedZero=[29,63],captureMaskBytes=1843200)
    try:
        target = "DX12" if backend=="dx12" else "Vulkan"
        fixture = TREE/"Tests/Fixtures/Gfx25CandidateShaders"/target
        pipelines = ROOT/"Source/Runtime/Render/Private/Pipelines/RayTracingPipelines.cpp"
        cpp = pipelines.read_text(encoding="utf-8-sig")
        base = cpp.index('    bindings.debugName = layered ? "LayeredDiffuseGISetLayout"')
        start = cpp.rindex("    RHIDescriptorSetLayoutDesc bindings;",0,base)
        check("const auto visibility = RHIShaderStage::AllRayTracing;" in cpp[start:base] and
              "bindings.AddBinding(10, RHIBindingType::SampledTexture, visibility, 256);" in cpp[start:base],
              "Missing t10[256] in the actual all-ray pipeline layout")
        controls = (Path(__file__).resolve(),BODY,GI/"catalog_parity.py",GI/"probes.py",GI/"room.py",COOK,pipelines)
        pins = {p:sha(p) for p in controls}
        result["pins"] = {p.relative_to(ROOT).as_posix():v for p,v in pins.items()}
        original = result["originalSources"] = inventory(SOURCE)
        stock = result["stock"] = inventory(fixture)
        source = root/"source"
        shutil.copytree(SOURCE,source)
        check(inventory(source)==original,"Original source copy changed")
        catalog = root/"retrace.rvxshadercatalog.json"
        selection = selected(json.loads((source/"Programs.rvxshadercatalog.json").read_bytes()),target)
        write(catalog,selection)
        result["catalogSha256"] = sha(catalog)
        control = compile_pair(root,target,catalog,"control")
        check(inventory(source)==original and control.keys()<=stock.keys(),"Unbound control cook")
        for key,file in control.items():
            check(parts(file,target)==parts(fixture/key,target),"Fresh stock program differs from fixture: "+key)
        expected = dict(original)
        independent = variant != "shared"
        for asset in ENTRIES:
            path = source/asset
            dest = SECONDARY if independent and asset==RAY else asset
            check(dest==asset or not (source/dest).exists(),"Unexpected existing secondary shader")
            (source/dest).write_text(shader(asset,path.read_text(encoding="utf-8-sig"),variant),
                                     encoding="utf8",newline="\n")
            expected[dest] = sha(source/dest)
        candidate_catalog = catalog
        if independent:
            candidate_catalog = root/"independent.rvxshadercatalog.json"
            for row in selection["programs"]:
                if row["asset"]==RAY:
                    row["asset"]=SECONDARY
            write(candidate_catalog,selection)
        result["candidateCatalogSha256"] = sha(candidate_catalog)
        candidate = compile_pair(root,target,candidate_catalog,"candidate")
        new_keys = set(candidate)-set(control)
        check(len(new_keys)==int(independent),"Wrong number of new private ray entries")
        extra = next(iter(new_keys),None)
        overrides = {}
        for k,p in candidate.items():
            if k==extra:
                primary_key, = set(control)-set(candidate)
                check(primary_key in stock and k not in stock and
                      validate_parts(parts(control[primary_key],target),original_asset(parts(p,target)))==RAY,
                      "Unmatched separate raygen")
                result["primary"] = primary_key
                overrides[k] = SECONDARY
            else:
                overrides[k] = validate_parts(parts(control[k],target),parts(p,target))
        check(set(overrides.values())=={SECONDARY if independent else RAY,SSR},"Missing private program")
        result.update(overrides=overrides,control={k:sha(p) for k,p in control.items()},
                      changed={k:sha(p) for k,p in candidate.items()},privateSources=expected)
        package = root/"Shaders"
        shutil.copytree(fixture,package)
        for k,p in candidate.items():
            shutil.copyfile(p,package/k)
        result["shaders"] = inventory(package)
        check_package(stock,result["shaders"],result["changed"],extra=extra)
        check(sha(candidate_catalog)==result["candidateCatalogSha256"],"Cook selection changed")
        check(inventory(source)==expected and inventory(SOURCE)==original and inventory(fixture)==stock and
              all(sha(p)==v for p,v in pins.items()) and sha(catalog)==result["catalogSha256"],
              "Retrace inputs changed during cook")
        result.update(status="measured",passed=True)
        print("Verified private",backend,"shader package",overrides,flush=True)
    except Exception as exc:
        result["error"] = f"{type(exc).__name__}: {exc}"
        raise
    finally:
        write(root/"result.json",result)


if __name__=="__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--backend",required=True,choices=("dx12","vulkan"))
    parser.add_argument("--variant",choices=("shared","full","contact","grazing"),default="shared")
    main(**vars(parser.parse_args()))
