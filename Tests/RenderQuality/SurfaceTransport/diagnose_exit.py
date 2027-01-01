"""Local rejection-site probe. This isolated shader is never a fidelity reference."""
import argparse
from pathlib import Path
import json
import os
import shutil
import subprocess
from stage_lab import EXE, ROOT, TREE, SHADERS, inventory, read, require, save, sha
from PIL import Image


def diagnose(stage, output, expected, api):
    stage, output = stage.resolve(), output.resolve()
    require(output.is_relative_to(ROOT / "build") and not output.exists(), "Need an unused local output")
    require(stage.is_relative_to(ROOT / "build") and sha(stage) == expected, "Unexpected input proof")
    doc = read(stage)
    host = stage.parent / "app" / EXE
    require(sha(host) == doc["executableSha256"], "Different application")
    staged = doc["runs"][api]
    source = ROOT / "Source/Runtime/Render/Shaders"
    output.mkdir(parents=True)
    src = output / "source"
    shaders = TREE / "Tests/Fixtures/Gfx25CandidateShaders" / SHADERS[api]
    require(doc["shaders"][api]["files"] == inventory(shaders), "Shader set changed")
    shutil.copytree(shaders, output / "shaders")
    shutil.copytree(source, src)
    include = src / "Include"
    solver, raster = include / "SolidBoxTransport.hlsli", include / "RasterTransport.hlsli"
    def change(path, before, after):
        text = path.read_text(encoding="utf-8")
        require(text.count(before) == 1, "Probe does not match source")
        path.write_text(text.replace(before, after), encoding="utf-8", newline="\n")
    change(solver, "!RVXRecoverSolidEntry(box, width, incident, entry, origin, entryNormal))\n        return false;",
           "!RVXRecoverSolidEntry(box, width, incident, entry, origin, entryNormal))\n    { exitSample.transmission = -1.0; return false; }")
    change(solver, "if (!RVXSolidFace(box, origin + delta * metres, width, exitNormal))\n        return false;",
           "if (!RVXSolidFace(box, origin + delta * metres, width, exitNormal))\n    { exitSample.transmission = -2.0; return false; }")
    change(solver, "if (!RVXSolidInterface(inside, -exitNormal, ior, outgoing, exitPower))\n        return false;",
           "if (!RVXSolidInterface(inside, -exitNormal, ior, outgoing, exitPower))\n    { exitSample.transmission = -3.0; return false; }")
    change(raster, "if (!RVXTraceSolidBox(box, CameraPosition, input.WorldPos, s.ior, hit))\n        return 0.0;",
           """if (!RVXTraceSolidBox(box, CameraPosition, input.WorldPos, s.ior, hit))
        return hit.transmission == -1.0 ? float3(5,0,0) :
            hit.transmission == -2.0 ? float3(0,5,0) :
            hit.transmission == -3.0 ? float3(0,0,5) : float3(5,5,0);""")
    change(raster, "if (!RVXSolidBackgroundUV(hit, float2(w, h), lod, colorUV))\n        return 0.0;",
           "if (!RVXSolidBackgroundUV(hit, float2(w, h), lod, colorUV))\n        return float3(5,0,5);")
    manifest = src / "Programs.rvxshadercatalog.json"
    all_programs = read(manifest)
    programs = [p for p in all_programs["programs"] if p["asset"] == "DefaultLitTransport.hlsl"
                and p["entry"] == "PSForwardTranslucencyGuarded"]
    require(len(programs) == 1, "Unknown guarded program count")
    manifest.write_text(json.dumps(dict(all_programs, programs=programs)), encoding="utf-8")
    build = output / "cooked"
    cooker = TREE / "Source/Programs/RVXCook/Release/RVXCook.exe"
    with (output / "cook.log").open("xb") as stream:
        subprocess.run([cooker, "--source", src, "--output", build, "--shader-catalog", manifest,
                        "--shader-backend", SHADERS[api], "--fail-on-errors"],
                       cwd=output, stdout=stream, stderr=subprocess.STDOUT, check=True,
                       creationflags=subprocess.CREATE_NO_WINDOW)
    changed, = build.rglob("*.rvxshader")
    target = output / "shaders" / changed.relative_to(build)
    require(target.is_file() and sha(target) != sha(changed), "Expected replacement of exactly one shader")
    original = sha(target)
    shutil.copyfile(changed, target)
    argv = list(staged["arguments"])
    for option, name in [("--screenshot", "frame.ppm"), ("--report", "sample.json"),
                         ("--cooked-shader-root", "shaders")]:
        argv[argv.index(option) + 1] = str(output / name)
    env = {k:v for k,v in os.environ.items() if not k.upper().startswith("RVX_")}
    env.update(staged["environment"])
    for key in list(staged["environment"]):
        if key.endswith("_REPORT_PATH"):
            env[key] = str(output / "native.json")
    env["RVX_VALIDATION_RUN_ID"] = output.name
    with (output / "host.log").open("xb") as stream:
        subprocess.run([host, *argv], cwd=output, env=env, stdout=stream, stderr=subprocess.STDOUT,
                       check=True, creationflags=subprocess.CREATE_NO_WINDOW)
    with Image.open(output / "frame.ppm") as frame:
        centers = [frame.getpixel((x,1200)) for x in (2300,1980,1670)]
    result = dict(scope="Diagnostic only. Entry red, exit green, TIR blue, other ray failure yellow, background magenta.",
                  backend=api, stage=expected, shaderBefore=original, shaderAfter=sha(target), centers=centers,
                  frame=sha(output/"frame.ppm"), report=sha(output/"sample.json"), native=sha(output/"native.json"))
    save(output / "probe.json", result)
    print(result["scope"], centers)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--stage", type=Path, required=True)
    parser.add_argument("--sha256", required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--backend", choices=("dx12", "vulkan"), required=True)
    opts = parser.parse_args()
    diagnose(opts.stage, opts.output, opts.sha256, opts.backend)
