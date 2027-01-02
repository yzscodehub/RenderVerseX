"""Cook the fixed-room ray-generation control and an isolated GGX coat variant."""
import argparse
import importlib.util
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys

HERE = Path(__file__).resolve().parent
GI = HERE.parents[1]/"DynamicGI"


def dependencies():
    names = ("room", "catalog_parity", "probes")
    saved = {name: sys.modules.pop(name, None) for name in names}
    previous = sys.path.copy()
    try:
        path = GI/"Reflections/Fallback/cook_retrace.py"
        spec = importlib.util.spec_from_file_location("coat_tools", path)
        tools = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(tools)
        return tools
    finally:
        sys.path[:] = previous
        for name, module in saved.items():
            sys.modules.pop(name, None)
            if module is not None:
                sys.modules[name] = module


base = dependencies()
ROOT, TREE, SOURCE, RAY, COOK = base.ROOT, base.TREE, base.SOURCE, base.RAY, base.COOK
check, once, parts, sha, write = base.check, base.once, base.parts, base.sha, base.write
inventory = base.inventory
HOME = ROOT/"build/Reference"
PACKAGE = TREE/"Samples/RenderVerseSamples/Release/Assets/AuthoredLivingRoomCooked"
CATALOG = "53146fe39a9d444e2193d7c3c37cc9925e088ce4888378087d71c5c920816bc3"
BODY = HERE/"GgxCoat.hlsli"
ENTRY = "DiffuseGIRayGen"
SCHEMA = "RVX.PathReference.CoatCook.v1"


def coat(data):
    # Fixed V2 subset of CookedMaterialArtifact.cpp::WritePayload. The package
    # SHA-256 check binds every byte before this narrow fixture check.
    check(data.startswith(b"RVX_MATERIAL_ARTIFACT_V2") and
          struct.unpack_from("<IQ", data, 24) == (2, len(data)-68), "Expected V2 cooked material")
    pos = 68
    for skip in (0, 0, 18):  # ABI, logical id, then descriptor prefix and program family
        pos += skip
        length, = struct.unpack_from("<I", data, pos)
        pos += 4+length
        check(0 < length and pos <= len(data), "Malformed material header")
    factor, roughness = struct.unpack_from("<ff", data, pos + 16 + 16*4)
    check(factor in (0., 1.) and (not factor or .04 <= roughness <= 1.), "Unsupported coat parameters")
    return dict(factor=factor, roughness=roughness)


def room_inputs():
    catalog = PACKAGE/"catalog.json"
    check(PACKAGE.resolve(strict=True) == PACKAGE and sha(catalog) == CATALOG, "Expected Release room catalog")
    pins = {catalog: CATALOG}
    materials = {}
    for asset in json.loads(catalog.read_bytes())["assets"]:
        for row in asset["files"]:
            p = PACKAGE/row["path"]
            check(p.resolve(strict=True) == p and p.is_relative_to(PACKAGE/"cooked") and
                  p not in pins and sha(p) == row["sha256"], "Changed room dependency")
            pins[p] = row["sha256"]
            if p.suffix == ".rvmat":
                materials[p.name] = coat(p.read_bytes())
    coated = {k: v for k, v in materials.items() if v["factor"]}
    check(len(materials) == 19 and set(coated) == {"material_1.rvmat", "material_2.rvmat", "material_6.rvmat"},
          "Unexpected clearcoat material set")
    return coated, pins


def shader(text):
    body = BODY.read_text(encoding="utf8")
    check(not any(t in body for t in ("#include", "register(", "TraceRay", "GITrace", "GIExposure")) and
          "SampleRoomCoat" not in text and text.count("if (GIEnvironmentAndBias.w>0.5)") == 1,
          "Expected unmodified lit-reflection estimator")
    entry = '[shader("raygeneration")]\nvoid DiffuseGIRayGen()'
    text = once(text, entry, body+"\n"+entry)
    text = once(text, "        if (valid && guide.w>0.5 && any(response>0))", """        const bool roomCoat = !pointLightsEnabled && guide.w == 2.0;
        if (valid && guide.w>0.5 && (roomCoat || any(response>0)))""")
    old = "float3 direction = RVX_SampleReflectionPrefilter(reflection, roughness, index, seed, weight);"
    text = once(text, old, """float3 direction;
                if (roomCoat)
                    direction = SampleRoomCoat(selectedNormal, normalize(GICameraAndDistance.xyz-world.xyz/world.w),
                                               roughness, index, seed, weight);
                else
                    direction = RVX_SampleReflectionPrefilter(reflection, roughness, index, seed, weight);""")
    # Preserve the existing ray, secondary transport and rejection path. The
    # coat denominator counts every sample, including below-horizon proposals.
    return once(text, "            response*(weightSum>0 ? reflected/weightSum : 0);",
                """            (roomCoat ? reflected / float(GIExtentSamplesSeed.z) :
                        response*(weightSum>0 ? reflected/weightSum : 0));""")


def selection(spec, target):
    rows = [p for p in spec["programs"] if target in p["backends"] and p["asset"] == RAY and
            (p["stage"], p["entry"]) == ("RayGeneration", ENTRY)]
    check(len(rows) == 1 and set(rows[0]) == {"asset", "backends", "stage", "entry"}, "Expected plain raygen")
    return {**spec, "programs": rows}


def compile_one(root, catalog, target, name):
    output = root/name
    command = list(map(str, (COOK, "--source", root/"source", "--output", output, "--shader-catalog", catalog,
                             "--shader-backend", target, "--fail-on-errors")))
    write(root/(name+"-command.json"), command)
    with (root/(name+".log")).open("xb") as log:
        subprocess.run(command, cwd=root, stdout=log, stderr=subprocess.STDOUT, timeout=480, check=True,
                       creationflags=subprocess.CREATE_NO_WINDOW)
    programs = list(output.rglob("*.rvxshader"))
    check(len(programs) == 1 and programs[0].parent == output/target, "Expected one raygen program")
    return programs[0]


def check_package(stock, shaders, changed, primary):
    check(set(stock) == set(shaders) and set(changed) == {primary} and
          {k: v for k, v in shaders.items() if stock[k] != v} == changed, "Unexpected shader delta")


def main(tag, backend):
    root = HOME/tag
    check(__debug__ and ROOT == Path.cwd() and HOME.resolve() == HOME and backend in ("dx12", "vulkan") and
          re.fullmatch("[a-z][a-z0-9-]{0,36}", tag) and not os.path.lexists(root), "Expected fresh Reference tag")
    root.mkdir(parents=True)
    report = dict(schema=SCHEMA, passed=False, backend=backend, asset=RAY, entry=ENTRY)
    try:
        target = "DX12" if backend == "dx12" else "Vulkan"
        fixture = TREE/"Tests/Fixtures/Gfx25CandidateShaders"/target
        source, package = root/"source", root/"Shaders"
        report["coatMaterials"], pins = room_inputs()
        files = [Path(__file__).resolve(), BODY, Path(base.__file__), GI/"catalog_parity.py", GI/"probes.py",
                 GI/"room.py", COOK, HERE.parent/"Transport.cpp", *COOK.parent.glob("*.dll")]
        pins.update({p: sha(p) for p in files})
        stock = report["stock"] = inventory(fixture)
        original = report["originalSources"] = inventory(SOURCE)
        shutil.copytree(SOURCE, source)
        check(inventory(source) == original, "Incomplete private shader tree")
        catalog = root/"coat.rvxshadercatalog.json"
        write(catalog, selection(json.loads((source/"Programs.rvxshadercatalog.json").read_bytes()), target))
        pins[catalog] = report["catalogSha256"] = sha(catalog)
        control = compile_one(root, catalog, target, "control")
        primary = control.relative_to(root/"control").as_posix()
        before = parts(control, target)
        check(primary in stock and before == parts(fixture/primary, target) and inventory(source) == original,
              "Fresh raygen differs from stock key, permutation, bytecode or reflection")
        path = source/RAY
        path.write_text(shader(path.read_text(encoding="utf-8-sig")), encoding="utf8", newline="\n")
        expected = report["privateSources"] = {**original, RAY: sha(path)}
        candidate = compile_one(root, catalog, target, "candidate")
        after = parts(candidate, target)
        check(candidate.name == control.name and base.validate_parts(before, after) == RAY and before[3] == after[3],
              "Raygen identity, reflection or layout changed")
        shutil.copytree(fixture, package)
        shutil.copyfile(candidate, package/primary)
        report.update(primary=primary, shaders=inventory(package), changed={primary: sha(candidate)},
                      controlSha256=sha(control), pins={p.relative_to(ROOT).as_posix(): h for p, h in pins.items()})
        check_package(stock, report["shaders"], report["changed"], primary)
        check(inventory(source) == expected and inventory(SOURCE) == original and inventory(fixture) == stock and
              all(sha(p) == h for p, h in pins.items()), "Cook inputs changed")
        report["passed"] = True
        print("Verified", target, primary, flush=True)
    except Exception as exc:
        report["failure"] = f"{type(exc).__name__}: {exc}"
        raise
    finally:
        write(root/"result.json", report)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--backend", required=True, choices=("dx12", "vulkan"))
    main(**vars(parser.parse_args()))
