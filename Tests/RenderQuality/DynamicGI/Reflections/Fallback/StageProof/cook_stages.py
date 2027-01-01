"""Add one copy-only stage probe to an otherwise byte-identical Release package."""
import argparse
import json
from pathlib import Path
import re
import shutil
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0,str(HERE.parent))
import cook_retrace as base
from cook_retrace import HOME, ROOT, RAY, SECONDARY, SOURCE, check, inventory, once, parts, sha, write

BODY = HERE/"StageReadback.hlsli"
SCHEMA = "RVX.Room.StageCook.v1"
CAPTURE_BYTES = 256 + 640*360*64
ENTRY = '[shader("raygeneration")]\nvoid DiffuseGIRayGen()\n{\n    uint2 pixel=DispatchRaysIndex().xy;'
BRANCH = """
    [branch] if (GIEnvironmentAndBias.w == 2.0)
    {
        StageReadback(pixel);
        return;
    }"""


def shader(text):
    body = BODY.read_text(encoding="utf8")
    check("StageReadback" not in text and text.count("Texture2D<float4> GITextures[256] : register(t10);")==1
          and text.count("RWByteAddressBuffer GIDiagnostics : register(u778);")==1,
          "Expected the original non-layered GI ray generator")
    check(not any(token in body for token in ("#include","register(","TraceRay","GITrace","GIInvalid")),
          "Stage capture must use existing bindings without tracing")
    return once(text,ENTRY,body+"\n"+ENTRY+BRANCH)


def selection(spec,target):
    rows = [p for p in spec["programs"] if target in p["backends"] and p["asset"]==RAY and
            (p["stage"],p["entry"])==base.ENTRIES[RAY]]
    check(len(rows)==1 and not any(p["asset"]==SECONDARY for p in spec["programs"]),
          "Missing, ambiguous or already patched shader catalog")
    return {**spec,"programs":[rows[0],dict(rows[0],asset=SECONDARY)]}


def check_package(stock,shaders,changed):
    check(bool(stock) and len(changed)==1 and not (stock.keys() & changed.keys()) and
          shaders=={**stock,**changed},"Expected exactly one new stage program and all original bytes")


def main(tag,backend):
    check(Path.cwd().resolve()==ROOT and HOME.resolve(strict=True)==HOME and
          re.fullmatch("[a-z][a-z0-9-]{0,40}",tag) and backend in ("dx12","vulkan"),"Expected fresh G3 tag")
    root = HOME/tag
    root.mkdir()
    result = dict(schema=SCHEMA,backend=backend,status="invalid",passed=False,diagnosticBytes=256,
                  captureBytes=CAPTURE_BYTES,counters=["examined","invalid","samples","spp"],
                  reservedZero=[4,63],extent=[2560,1440],grid=[640,360],stride=64)
    try:
        target = "DX12" if backend=="dx12" else "Vulkan"
        fixture = base.TREE/"Tests/Fixtures/Gfx25CandidateShaders"/target
        pipelines = ROOT/"Source/Runtime/Render/Private/Pipelines/RayTracingPipelines.cpp"
        inputs = (Path(__file__).resolve(),BODY,Path(base.__file__),base.COOK,
                  base.GI/"catalog_parity.py",base.GI/"probes.py",base.GI/"room.py",pipelines)
        pins = {p:sha(p) for p in inputs}
        result["pins"] = {p.relative_to(ROOT).as_posix():v for p,v in pins.items()}
        cpp = pipelines.read_text(encoding="utf-8-sig")
        end = cpp.index('    bindings.debugName = layered ? "LayeredDiffuseGISetLayout"')
        layout = cpp[cpp.rindex("    RHIDescriptorSetLayoutDesc bindings;",0,end):end]
        check("const auto visibility = RHIShaderStage::AllRayTracing;" in layout and
              "bindings.AddBinding(10, RHIBindingType::SampledTexture, visibility, 256);" in layout,
              "Missing all-ray t10[256] binding")
        original = result["originalSources"] = inventory(SOURCE)
        stock = result["stock"] = inventory(fixture)
        source = root/"source"
        shutil.copytree(SOURCE,source)
        check(SECONDARY not in original and inventory(source)==original,"Unexpected input source")
        with (source/SECONDARY).open("x",encoding="utf8",newline="\n") as out:
            out.write(shader((source/RAY).read_text(encoding="utf-8-sig")))
        expected = result["privateSources"] = {**original,SECONDARY:sha(source/SECONDARY)}
        catalog = root/"stage.rvxshadercatalog.json"
        write(catalog,selection(json.loads((source/"Programs.rvxshadercatalog.json").read_bytes()),target))
        result["catalogSha256"] = sha(catalog)
        programs = base.compile_pair(root,target,catalog,"pair")
        primary, = programs.keys() & stock.keys()
        extra, = programs.keys() - stock.keys()
        control = parts(programs[primary],target)
        check(control==parts(fixture/primary,target),"Stock raygen identity, code or reflection drift")
        candidate = base.original_asset(parts(programs[extra],target))
        check(base.validate_parts(control,candidate)==RAY,"Wrong secondary shader entry")
        package = root/"Shaders"
        shutil.copytree(fixture,package)
        shutil.copyfile(programs[extra],package/extra)
        result.update(primary=primary,extra=extra,overrides={extra:SECONDARY},
                      changed={extra:sha(programs[extra])},shaders=inventory(package))
        check_package(stock,result["shaders"],result["changed"])
        check(inventory(source)==expected and inventory(SOURCE)==original and inventory(fixture)==stock and
              sha(catalog)==result["catalogSha256"] and all(sha(p)==v for p,v in pins.items()),
              "Stage probe cook inputs changed")
        result.update(status="measured",passed=True)
        print("Verified",target,"stage readback",extra,flush=True)
    except Exception as exc:
        result["error"] = f"{type(exc).__name__}: {exc}"
        raise
    finally:
        write(root/"result.json",result)


if __name__=="__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--backend",required=True,choices=("dx12","vulkan"))
    main(**vars(parser.parse_args()))
