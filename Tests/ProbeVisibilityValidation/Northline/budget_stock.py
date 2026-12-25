"""Replay the four G28 stock1 controls under the current stock Release image."""

import argparse
import os
from pathlib import Path
import subprocess
from typing import NamedTuple

from run import RELEASE, ROOT, STOCK, TREE, digest, read, write


PRESET = "win_x64_release"
BASELINE = ROOT / "build/G28/stock1"
OUTPUT = ROOT / "build/G295/control"
PIN_FILE = ROOT / "build/G25/parity3/inputs.json"
SHADERS = TREE / "Tests/Fixtures/Gfx25CandidateShaders/DX12"
BASELINE_SHA = "96480d32f98c261eee4ba640b55e3416de49b7fdc75f1f46ca8774f78a8ae94e"
PINS_SHA = "dfdbbbdee22d2208f5a9dfe06bf45221b8b512e82ad2cc0775db86b1bf5f9607"
PPM_HEADER = b"P6\n2560 1440\n255\n"


class Scene(NamedTuple):
    name: str
    view: str
    tick: int
    window: int
    package: str
    asset: str
    seed: int

    @property
    def stem(self):
        return self.name + "-deferred"


SCENES = (
    Scene("roadside-station", "bay", 120, 3, "RoadsideStationCooked", "courtyard-porsche-v1", 2611),
    Scene("authored-living-room", "hero", 120, 3, "AuthoredLivingRoomCooked", "grey-white-room-v1", 2603),
    Scene("rainfall-gorge", "hero", 24, 3, "RainfallGorgeCooked", "rainfall-gorge-v1", 2713),
    Scene("bistro-showcase", "hero", 120, 10, "BistroCooked", "bistro-v1", 2612),
)

WINDOW_FIELDS = (
    "tick", "sceneRuntimeId", "cameraIdentity", "submission", "opaqueDraws", "transparentDraws",
    "historyResetReasons", "historySampled", "historyCommitted", "jitterX", "jitterY", "shadowDraws",
    "localShadowDraws", "visibleObjects", "taaExecuted", "aoExecuted", "aoConsumed", "iblExecuted",
    "vegetationVelocityDraws", "fallbackUsed",
)


def arguments(scene, directory):
    args = [str(STOCK), "--sample", scene.name, "--backend", "dx12", "--cooked-shader-root", str(SHADERS),
            "--pipeline", "deferred", "--render-path", "direct", "--quality", "high", "--view", scene.view,
            "--smoke", "--borderless-window", "--frames", str(scene.tick), "--capture-tick", str(scene.tick),
            "--capture-window", str(scene.window), "--fixed-delta", "0.0166666666666667", "--wait-ready",
            "--ready-timeout-ms", "1200000", "--ready-max-frames", "2400", "--width", "2560", "--height", "1440",
            "--screenshot", str(directory / (scene.stem + ".ppm")), "--report", str(directory / (scene.stem + ".json")),
            "--diagnostics", "--validation", "--showcase-profile", "realtime"]
    if scene.name == "bistro-showcase":
        args.append("--showcase-tour")
    return args


def input_pins():
    assert digest(PIN_FILE) == PINS_SHA, "G25 input manifest changed"
    historical = {Path(p): sha for p, sha in read(PIN_FILE).items()}
    artifacts = SHADERS / "DX12"
    shaders = set(artifacts.glob("*.rvxshader"))
    recorded_shaders = {p for p in historical if p.parent == artifacts and p.suffix == ".rvxshader"}
    assert len(shaders) == 139 and shaders == recorded_shaders, "G25 DX12 shader inventory changed"
    manifests = {RELEASE / "Assets" / scene.package / name for scene in SCENES
                 for name in ("catalog.json", "renderverse-samples.json")}
    paths = shaders | manifests | {SHADERS / ".rvx-gfx25-candidate-dx12-shaders"}
    assert paths <= historical.keys(), "missing fixed input signature"
    return {**{p: historical[p] for p in sorted(paths)}, STOCK: digest(STOCK)}


def verify_pins(pins):
    for path, sha in pins.items():
        assert path.resolve(strict=True) == path and digest(path) == sha, f"input changed: {path}"


def validate_native(directory):
    data = read(directory / "native.json")
    assert data["schema"] == "RVX.DX12DebugQueue" and data["schemaVersion"] == 1
    assert data["coverage"] == "warning-error-corruption"
    assert all(data[k] is True for k in ("debugLayerEnabled", "available", "readComplete",
                                         "criticalMessagesVisible", "passed"))
    assert not any(data[k] for k in ("messageCount", "retrievalMessageCount", "discardedMessageCount",
                                    "warningCount", "errorCount", "corruptionCount", "messages"))
    log = (directory / "stdout.log").read_text(encoding="utf-8")
    assert "Selected GPU: NVIDIA GeForce RTX 4070 Ti" in log and "DX12 SwapChain created: 2560x1440" in log
    return data


def validate_window(scene, directory, settings, pins):
    report = read(directory / (scene.stem + ".json"))
    assert report["schemaId"] == "RVX.SampleReport" and report["pass"] is True
    assert report["validationRunId"] == settings["RVX_VALIDATION_RUN_ID"] and not report["fallbackReasons"]
    fields = ("sampleName", "showcaseProfile", "requestedBackend", "backend", "quality",
              "requestedRenderPath", "actualRenderPath", "width", "height", "assetId", "assetLoaded")
    expected = (scene.name, "realtime", "dx12", "dx12", "high", "direct", "direct", 2560, 1440, scene.asset, True)
    assert tuple(report[k] for k in fields) == expected, f"{scene.name}: sample settings changed"
    package = RELEASE / "Assets" / scene.package
    assert Path(report["catalogPath"]) == package / "catalog.json"
    assert Path(report["runtimeComposition"]["cookedShaderRoot"]) == SHADERS
    vcr = report["visualContractReceipt"]
    assert vcr["manifestContentSha256"] == pins[package / "renderverse-samples.json"]
    fields = ("satisfied", "cameraBookmarkId", "captureTick", "deterministicSeed", "fixedTimeNumerator",
              "fixedTimeDenominator", "requestedPipeline", "observedPipeline")
    assert tuple(vcr[k] for k in fields) == (True, scene.view, scene.tick, scene.seed, 1, 60, "deferred", "deferred")
    execution = vcr["renderExecutionReceipt"]
    assert all(execution[k] is True for k in ("available", "graphComposed", "executionSucceeded", "presented", "succeeded"))
    assert execution["build"] == {"preset": PRESET, "sourceCommit": settings["RVX_VALIDATION_SOURCE_COMMIT"]}
    assert vcr["captureCarryingFrameSequence"] == execution["frameIdentity"]["frameSequence"] == report["presentedFrameSequence"]

    window = read(directory / (scene.stem + "-window.json"))
    assert (window["schema"], window["width"], window["height"]) == ("RVX.TemporalCaptureWindow", 2560, 1440)
    frames = window["frames"]
    assert len(frames) == scene.window and frames[-1]["frameSequence"] == report["presentedFrameSequence"]
    for i, frame in enumerate(frames):
        tick = scene.tick - scene.window + 1 + i
        assert frame["tick"] == tick and frame["frameSequence"] == frames[0]["frameSequence"] + i
        assert frame["sceneRuntimeId"] == vcr["captureSceneRuntimeId"] == execution["viewIdentity"]["sceneRuntimeId"]
        assert frame["cameraIdentity"] == vcr["captureCameraEntityPacked"] == execution["viewIdentity"]["cameraEntityPacked"]
        assert not frame["fallbackUsed"] and frame["submission"] == {
            "selectedTier": "Direct", "executedTier": "Direct", "tierFallbackReason": "None",
            "directOpaqueDraws": frame["opaqueDraws"], "indirectOpaqueBatches": 0, "indirectSourcePackets": 0,
        }
        name = scene.stem + (".ppm" if tick == scene.tick else f"-frame-{tick}.ppm")
        assert frame["image"] == name
        image = directory / name
        assert image.stat().st_size == len(PPM_HEADER) + 2560 * 1440 * 3
        with image.open("rb") as stream:
            assert stream.read(len(PPM_HEADER)) == PPM_HEADER
        assert digest(image) == frame["imageSha256"].lower(), f"invalid image digest: {image}"
    return frames


def compare(scene, baseline_frames, actual_frames):
    frames = []
    for old, new in zip(baseline_frames, actual_frames, strict=True):
        tick = new["tick"]
        assert old["imageSha256"].lower() == new["imageSha256"].lower(), f"{scene.name} tick {tick}: pixels changed"
        for key in WINDOW_FIELDS:
            assert old[key] == new[key], (scene.name, tick, key, old[key], new[key])
        # Opaque entity identities and transparent-order hashes can be local
        # to a process. They are diagnostics rather than pixel parity gates.
        frames.append(dict(tick=tick, frameSequence=new["frameSequence"], image=new["image"],
                           sha256=new["imageSha256"].lower(), matched={key: new[key] for key in WINDOW_FIELDS},
                           executedIdentitySame=old["executedObjectIdHash"] == new["executedObjectIdHash"],
                           transparentOrderSame=old["transparentOrderHash"] == new["transparentOrderHash"]))
    return frames


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag", choices=["control"])
    parser.add_argument("--dry-run", action="store_true", help="Validate inputs and print the four fixed commands")
    options = parser.parse_args()
    if not __debug__ or Path.cwd() != ROOT or OUTPUT.parent.resolve(strict=True) != OUTPUT.parent:
        raise RuntimeError("Run at the checkout root with assertions and a local build/G295 directory")
    if not options.dry_run and OUTPUT.exists():
        raise FileExistsError(f"Preserving {OUTPUT}")
    head = subprocess.check_output(["git", "-c", f"safe.directory={ROOT.as_posix()}", "rev-parse", "--verify", "HEAD"],
                                   cwd=ROOT, text=True).strip()
    assert len(head) == 40 and all(c in "0123456789abcdef" for c in head)
    script = digest(Path(__file__))
    assert digest(BASELINE / "result.json") == BASELINE_SHA, "accepted stock1 result changed"
    original = read(BASELINE / "result.json")
    pins = input_pins()
    verify_pins(pins)
    print("Stock executable", pins[STOCK], "stock1 executable", original["host"], "current HEAD", head, flush=True)

    archived = {}
    for scene in SCENES:
        path = BASELINE / scene.name
        launch = read(path / "launch.json")
        assert launch["args"] == arguments(scene, path) and launch["exe"] == original["host"]
        settings = launch["settings"]
        assert settings["RVX_VALIDATION_PRESET"] == PRESET and settings["RVX_VALIDATION_RUN_ID"] == "g28-stock1-" + scene.name
        validate_native(path)
        frames = validate_window(scene, path, settings, pins)
        assert [(f["tick"], f["imageSha256"].lower()) for f in frames] == [
            (f["tick"], f["sha256"].lower()) for f in original["frames"] if f["scene"] == scene.name]
        archived[scene.name] = (launch, frames)
        print(subprocess.list2cmdline(arguments(scene, OUTPUT / scene.name)), flush=True)
    if options.dry_run:
        return

    OUTPUT.mkdir()
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith("RVX_")}
    env["PATH"] = os.pathsep.join([str(RELEASE), str(TREE / "vcpkg_installed/x64-windows/bin"), env["PATH"]])
    inputs = {str(path.relative_to(ROOT)): sha for path, sha in pins.items()}
    rows = []
    for scene in SCENES:
        verify_pins(pins)
        folder = OUTPUT / scene.name
        folder.mkdir()
        args = arguments(scene, folder)
        settings = dict(RVX_VALIDATION_PRESET=PRESET, RVX_VALIDATION_SOURCE_COMMIT=head,
                        RVX_VALIDATION_RUN_ID=f"g295-{options.tag}-{scene.name}",
                        RVX_DX12_DEBUG_QUEUE_REPORT_PATH=str(folder / "native.json"))
        write(folder / "launch.json", dict(args=args, settings=settings, executableSha256=pins[STOCK],
                                         inputPins=inputs, scriptSha256=script))
        with (folder / "stdout.log").open("xb") as stdout:
            subprocess.run(args, cwd=RELEASE, env={**env, **settings}, stdout=stdout,
                           stderr=subprocess.STDOUT, check=True, timeout=400)
        native = validate_native(folder)
        frames = validate_window(scene, folder, settings, pins)
        launch, baseline = archived[scene.name]
        matched = compare(scene, baseline, frames)
        evidence = {p.name: digest(p) for p in sorted(folder.iterdir()) if p.is_file()}
        rows.append(dict(scene=scene.name, view=scene.view, frames=matched, native=native, evidence=evidence,
                         baselineLaunchSha256=digest(BASELINE / scene.name / "launch.json"),
                         baselineLaunchCommit=launch["settings"]["RVX_VALIDATION_SOURCE_COMMIT"]))
        print(scene.name, len(matched), "matched", flush=True)
    verify_pins(pins)
    assert digest(Path(__file__)) == script, "stock control script changed during capture"
    assert sum(len(item["frames"]) for item in rows) == 19
    write(OUTPUT / "stock.json", dict(schema="RVX.BayBudget.StockControl.v1", passed=True, sourceCommit=head,
                                     scriptSha256=script, stockExeSha256=pins[STOCK], baselineExeSha256=original["host"],
                                     baselineResultSha256=BASELINE_SHA, historicalInputManifestSha256=PINS_SHA,
                                     inputPins=inputs, sceneCount=len(rows), frameCount=19, scenes=rows))


if __name__ == "__main__":
    main()
