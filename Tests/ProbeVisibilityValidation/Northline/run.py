"""Capture the real cooked inspection bay on hardware. No sample asset edits."""
from pathlib import Path
import argparse
import hashlib
import json
import os
import re
import subprocess

ROOT = Path(__file__).resolve().parents[3]
HOME = ROOT / "build/G28"
COVERAGE_HOME = ROOT / "build/G291"
TREE = ROOT / "build/win_x64_release"
RELEASE = TREE / "Samples/RenderVerseSamples/Release"
STOCK = RELEASE / "RenderVerseSamplesCooked.exe"
PACKAGE = RELEASE / "Assets/RoadsideStationCooked"
SCENE = ROOT / "Samples/RenderVerseSamples/Showcases/Northline/Scene.json"


def digest(path):
    with Path(path).open("rb") as file:
        return hashlib.file_digest(file, "sha256").hexdigest()


def read(path):
    return json.loads(path.read_bytes())


def write(path, value):
    with path.open("x", encoding="utf8") as file:
        json.dump(value, file, indent=2)


def capture(host, cook, tag, mode, variant, seed, frames, panel=None):
    if not __debug__ or not all(re.fullmatch("[a-z0-9-]{1,40}", x) for x in [host, cook, tag]):
        raise ValueError("Use assertions and fresh local tags")
    coverage = panel is not None
    if coverage and (panel not in ("wall", "floor", "seam") or cook == "stock" or
                     variant not in ("reference", "cache", "lean", "baseline")):
        raise ValueError("Choose a G291 panel, coverage shader package, and coverage capture variant")
    base = COVERAGE_HOME if coverage else HOME
    assert ROOT == Path.cwd() and base.resolve(strict=True) == base
    result = base / tag
    exe = base / host / "BayCamera.exe"
    host_receipt = base / host / "result.json"
    meta = read(host_receipt)
    schema_prefix = "RVX.BayCoverage" if coverage else "RVX.BayCamera"
    assert meta["schema"] == schema_prefix + ".Host.v1", "Mismatched host schema"
    assert Path(meta["image"]) == exe == exe.resolve(strict=True)
    assert digest(exe) == meta["imageSHA256"] and digest(STOCK) == meta["stock"]
    pins = {
        PACKAGE / "catalog.json": "a61068df9d26e8ac448c4feddefdb113252b96a1f137a5f528acbc849eaa1d09",
        PACKAGE / "renderverse-samples.json": "ad39a8ddfc0f945edc7654ef1818e8890d7d1d72ee5d89e00a245f1b7e1758dc",
        SCENE: "170e709f895274b54cdc16a268bc85a317d507d328f63231ff7b8774f1b13446",
        exe: meta["imageSHA256"],
        STOCK: meta["stock"],
    }
    if cook == "stock":
        root = TREE / "Tests/Fixtures/Gfx25CandidateShaders/DX12"
        data = read(TREE / "ShowcasePerformance/f11-tour/summary.json")
        pins.update({root / row["path"]: row["sha256"].lower() for row in data["shaderHashes"]["dx12"]})
    else:
        root = base / cook / "shaders"
        cook_receipt = base / cook / "result.json"
        package = read(cook_receipt)
        assert package["schema"] == schema_prefix + ".Cook.v1", "Mismatched cook schema"
        if coverage:
            assert (root / "DX12").resolve(strict=True) == root / "DX12"
            assert Path(package["artifactRoot"]) == root / "DX12"
            assert package["samplesPerPixel"] in (128, 512)
            pins[host_receipt] = digest(host_receipt)
            pins[cook_receipt] = digest(cook_receipt)
        assert len(package["files"]) > 0
        pins.update({root / "DX12" / name: value for name, value in package["files"].items()})
    assert all(digest(p)==value for p,value in pins.items())
    assert len(list((root / "DX12").glob("*.rvxshader"))) == 139
    result.mkdir()
    env = {k:v for k,v in os.environ.items() if not k.upper().startswith("RVX_")}
    env["PATH"] = os.pathsep.join([str(RELEASE), str(TREE / "vcpkg_installed/x64-windows/bin"), env["PATH"]])
    run_prefix = "g291-" if coverage else "g28-"
    settings = dict(RVX_G28_MODE=mode, RVX_G28_VARIANT=variant, RVX_G28_SEED=str(seed),
                    RVX_G28_OUTPUT=str(result), RVX_VALIDATION_RUN_ID=run_prefix+tag,
                    RVX_VALIDATION_PRESET="win_x64_release",
                    RVX_VALIDATION_SOURCE_COMMIT=subprocess.check_output(["git","rev-parse","HEAD"]).decode().strip(),
                    RVX_DX12_DEBUG_QUEUE_REPORT_PATH=str(result / "native.json"))
    if coverage:
        settings["RVX_G291_PANEL"] = panel
        assert package["referenceSlices"] in (1, 8)
        settings["RVX_G291_SLICES"] = str(package["referenceSlices"])
    args = [str(STOCK), "--sample","roadside-station","--backend","dx12","--cooked-shader-root",str(root),
            "--pipeline","deferred","--render-path","direct","--quality","high","--view","bay",
            "--smoke","--borderless-window","--frames",str(frames),"--capture-tick",str(frames),
            "--fixed-delta","0.0166666666666667","--wait-ready","--ready-timeout-ms","120000",
            "--ready-max-frames","2400","--width","2560","--height","1440",
            "--screenshot",str(result/"bay.ppm"),"--report",str(result/"bay.json"),
            "--diagnostics","--validation","--showcase-profile","realtime"]
    write(result / "launch.json",dict(args=args, settings=settings, executable=str(exe), host=digest(exe),
          launchScript=digest(__file__), inputs={str(p):v for p,v in pins.items()}))
    with (result / "stdout.log").open("xb") as output:
        done = subprocess.run(args, executable=str(exe), cwd=RELEASE, env={**env, **settings},
                              stdout=output, stderr=output, timeout=230)
    assert done.returncode == 0, (result, done.returncode)
    sample = read(result/"bay.json")
    native = read(result/"native.json")
    assert sample["pass"] and not sample["fallbackReasons"] and sample["backend"] == "dx12"
    assert sample["validationRunId"] == settings["RVX_VALIDATION_RUN_ID"]
    assert sample["sampleName"] == "roadside-station" and sample["actualRenderPath"] == "direct"
    assert [sample["width"],sample["height"]] == [2560,1440]
    assert Path(sample["catalogPath"]) == PACKAGE/"catalog.json"
    assert Path(sample["runtimeComposition"]["cookedShaderRoot"]) == root
    receipt = sample["visualContractReceipt"]
    assert receipt["satisfied"] and receipt["cameraBookmarkId"] == "bay"
    assert receipt["captureTick"] == frames and receipt["captureCarryingFrameSequence"] == sample["presentedFrameSequence"]
    assert sample["renderDiagnostics"]["diffuseGIRequested"]
    assert not sample["renderDiagnostics"]["diffuseGIInvalidSamples"]
    assert all(native[k] for k in ("passed","debugLayerEnabled","available","readComplete","criticalMessagesVisible"))
    assert not any(native[k] for k in ("messageCount","retrievalMessageCount","discardedMessageCount",
                                       "warningCount","errorCount","corruptionCount","messages"))
    assert (result/"bay.ppm").stat().st_size >= 2560*1440*3
    if coverage:
        record_bytes = 416 if variant == "lean" else 1970848
    else:
        record_bytes = 384 if variant == "lean" else 264112
    assert (result/"frames.bin").stat().st_size == frames * record_bytes
    assert sample["renderDiagnostics"]["diffuseGICompleted"]
    assert sample["renderDiagnostics"]["diffuseGIFrameSequence"] == sample["presentedFrameSequence"]
    assert all(digest(p)==value for p,value in pins.items())
    write(result/"result.json",{p.name:digest(p) for p in result.iterdir() if p.is_file()})
    print(tag, sample["presentedFrameSequence"], digest(result/"bay.ppm"))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ("host","cook","tag"):
        parser.add_argument(key)
    parser.add_argument("--mode", choices=["off","cycle","static"],default="static")
    parser.add_argument("--variant", choices=["reference","cache","single","lean","baseline"],default="reference")
    parser.add_argument("--panel", choices=["wall", "floor", "seam"], help="Capture G291 coverage under build/G291")
    parser.add_argument("--seed",type=int,choices=[2603,9457,17389,42131],default=2603)
    parser.add_argument("--frames",type=int,choices=[120],default=120)
    capture(**vars(parser.parse_args()))
