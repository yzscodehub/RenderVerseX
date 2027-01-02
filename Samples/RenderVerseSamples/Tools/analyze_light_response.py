"""Audit a fixed-camera 2K RoomSteps light-response experiment.

Compare display RGB8 separately from the raw GI probe. The fixed rectangle is a
diagnostic intervention for this camera, never a mask for production rendering.
"""
import argparse
import hashlib
import json
from pathlib import Path, PureWindowsPath

WIDTH, HEIGHT = 2560, 1440
ROI = (1536, 0, 2240, 576)
SEEDS = (2603, 9457, 17389, 42131)
STEPS = {20: "off", 40: "20", 60: "40", 80: "moved", 100: "20"}
IMAGE = "authored-living-room-deferred.ppm"
HEADER = b"P6\n2560 1440\n255\n"


def require(condition, message):
    if not condition:
        raise ValueError(message)


def read_case(root, case, identity, duration):
    seed, mode, local = case["seed"], case["mode"], case["local"]
    require(seed in SEEDS and mode in ("static", "pulse") and type(local) is bool, "Invalid case")
    label = f"{seed}-{mode}-{'local' if local else 'control'}"
    require(case["name"] == label, "Invalid case label")

    def read(name):
        path = root / label / name
        require(path.resolve(strict=True) == path, f"Unexpected link for {label}/{name}")
        data = path.read_bytes()
        require(hashlib.sha256(data).hexdigest() == case["files"][name], f"Hash mismatch for {label}/{name}")
        return data

    launch = json.loads(read("launch.json"))
    report = json.loads(read("sample.json"))
    native = json.loads(read("native.json"))
    env = launch["environment"]
    args = launch["argv"]
    require(isinstance(args, list) and "--validation" in args and "--no-validation" not in args
            and "--room-gi-point-cone" in args, "Unqualified diagnostic launch")
    for option, value in (("--room-gi-seed", str(seed)), ("--room-gi-point", "20"),
                          ("--room-gi-view", "raw"), ("--room-exposure-ev100", "1"),
                          ("--cooked-shader-root", report["runtimeComposition"]["cookedShaderRoot"])):
        require(args.count(option) == 1 and args[args.index(option) + 1:args.index(option) + 2] == [value],
                f"Unexpected {option} for {label}")
    screenshot = PureWindowsPath(report["screenshotPath"])
    require(screenshot.name == IMAGE and screenshot.parent.name == label and
            PureWindowsPath(env["RVX_G1_STEPS_LOG"]) == screenshot.with_name("steps.jsonl") and
            PureWindowsPath(env["RVX_DX12_DEBUG_QUEUE_REPORT_PATH"]) == screenshot.with_name("native.json"),
            f"Unpaired output paths for {label}")
    for option, value in (("--capture-tick", "120"), ("--frames", "120"),
                          ("--screenshot", str(screenshot)), ("--report", str(screenshot.with_name("sample.json")))):
        require(args.count(option) == 1 and args[args.index(option) + 1:args.index(option) + 2] == [value],
                f"Unexpected {option} for {label}")
    require(launch["image"] == identity["host"] and env["RVX_VALIDATION_SOURCE_COMMIT"] == identity["commit"]
            and env["RVX_G1_STEPS_MODE"] == mode and env["RVX_G1_CUT"] == str(int(local))
            and env["RVX_VALIDATION_RUN_ID"] == report["validationRunId"], f"Launch mismatch for {label}")
    require(report["pass"] is True and not report["fallbackReasons"] and
            report["backend"] == report["requestedBackend"] == "dx12" and
            report["sampleName"] == "authored-living-room" and report["showcaseProfile"] == "cinematic"
            and report["actualRenderPath"] == "direct" and report["quality"] == "high"
            and (report["width"], report["height"]) == (WIDTH, HEIGHT), f"Wrong capture for {label}")
    require(all(native[k] is True for k in ("passed", "debugLayerEnabled", "available",
                                            "readComplete", "criticalMessagesVisible")) and
            not any(native[k] for k in ("messageCount", "retrievalMessageCount", "discardedMessageCount",
                                        "warningCount", "errorCount", "corruptionCount", "messages")),
            f"DX12 validation failed for {label}")
    header, *rows, end = map(json.loads, read("steps.jsonl").splitlines())
    require(header["schema"] == "RVX.RoomSteps.v1" and header["mode"] == mode and
            header["cutEnabled"] is local and header["sampling"] == "cone" and
            end["valid"] is True and end["hostExit"] == 0 and end["cutCount"] == duration * int(local)
            and end["rows"] == len(rows) == 120, f"Incomplete sequence for {label}")
    state = "20"
    for tick, row in enumerate(rows, 1):
        if mode == "pulse":
            state = STEPS.get(tick, state)
        check_frame(row, tick, rows[0]["frameSequence"] + tick - 1, seed, state, local, mode, duration)
    last = rows[-1]
    require(last["frameSequence"] == report["presentedFrameSequence"] and last["exposureProbeReady"]
            and last["targetEV100"] == last["adaptedEV100"] == 1, f"Wrong final frame or EV for {label}")
    image = read(IMAGE)
    require(image.startswith(HEADER) and len(image) == len(HEADER) + WIDTH * HEIGHT * 3, "Invalid P6 readback")
    check_receipt(report, last, seed, identity)
    composition = report["runtimeComposition"]
    key = (report["catalogPath"], composition["cookedShaderRoot"], composition["cookedResourceRoot"],
           header["tag"], header["planSHA256"], header["displayPlanSHA256"])
    return key, rows, image[len(HEADER):]


def check_receipt(report, last, seed, identity):
    receipt = report["visualContractReceipt"]
    require(receipt["satisfied"] is True and receipt["deterministicSeed"] == seed
            and receipt["captureTick"] == 120 and receipt["cameraBookmarkId"] == "hero"
            and receipt["requestedPipeline"] == receipt["observedPipeline"] == "deferred"
            and receipt["manifestContentSha256"].lower() == identity["manifest"].lower(),
            "Unmatched visual contract")
    for actual, expected in (("CarryingFrameSequence", "frameSequence"), ("SceneRuntimeId", "sceneRuntimeId"),
                             ("CameraEntityPacked", "cameraEntityPacked"), ("SceneRevision", "sceneRevision"),
                             ("SurfaceGeneration", "surfaceGeneration"),
                             ("ConfigurationRevision", "configurationRevision")):
        require(receipt["capture" + actual] == last[expected], f"Unmatched capture {actual}")
    execution = receipt["renderExecutionReceipt"]
    require(all(execution[k] is True for k in ("available", "presented", "executionSucceeded", "succeeded"))
            and execution["build"]["sourceCommit"] == identity["commit"]
            and execution["backend"] == "dx12"
            and all(execution["frameIdentity"][k] == last[k] for k in (
                "frameSequence", "sceneRevision", "surfaceGeneration", "configurationRevision"))
            and all(execution["viewIdentity"][k] == last[k] for k in ("sceneRuntimeId", "cameraEntityPacked")),
            "Stale render execution receipt")
    probe = report["renderDiagnostics"]["pointBounce"]
    require(probe["sampling"] == "cone" and probe["lightId"] == last["lightId"] and
            probe["frameSequence"] == last["frameSequence"] and probe["receiverPixels"] > 0,
            "Unmatched single-light probe")


def check_frame(row, tick, sequence, seed, state, local, mode, duration):
    switched = mode == "pulse" and tick in STEPS
    position = (2.05 if state == "moved" else 1.05, 2.32, -3.45)
    require(row["mode"] == mode and row["cutEnabled"] is local and row["switched"] is switched
            and row["candela"] == {"off": 0, "20": 20, "40": 40, "moved": 20}[state]
            and len(row["lightPosition"]) == 3
            and all(abs(x - y) < 1e-5 for x, y in zip(position, row["lightPosition"])),
            f"Invalid lamp at {tick}")
    if tick in STEPS or tick - 1 in STEPS:
        require(row["diffuseGIHistorySampled"] is (not switched), f"Stale GI history at {tick}")
    require(row["tick"] == row["logicalTick"] == tick and row["simulationTick"] == tick - 1
            and row["deterministicSeed"] == seed and row["state"] == state and
            row["effectiveSeed"] == ((tick - 1) ^ (seed * 0x9E3779B9)) & 0xffffffff and
            row["cutTriggered"] is (local and 100 <= tick < 100 + duration), f"Wrong light step at {tick}")
    require(all(row[k] == sequence for k in (
        "frameSequence", "lastPublishedFrameSequence", "lastSubmittedFrameSequence",
        "lastPresentedFrameSequence", "receiptFrameSequence", "pointFrameSequence",
        "diffuseGIFrameSequence", "diffuseGIHistoryFrameSequence", "taaFrameSequence")),
        f"Stale frame at {tick}")
    require(all(row[k] is True for k in ("continuous", "historyOK", "lightOK", "taaOK",
                                          "taaExecuted", "taaHistoryCommitted", "diffuseGICompleted",
                                          "diffuseGIHistoryCommitted")) and
            not row["diffuseGIInvalidSamples"] and not row["failureMask"] and
            row["sceneRevision"] == row["appliedSceneRevision"] == row["requiredSceneRevision"],
            f"Rejected history or scene at {tick}")
    if 99 <= tick <= 100 + duration:
        require(row["taaHistorySampled"] is True and not row["taaHistoryResetReasons"],
                f"Unexpected whole-frame reset at {tick}")
    words = row["words"]
    require(len(words) == 58 and words[12] == 0x32425047 and words[13] + (words[14] << 32) == sequence
            and words[44:48] == [WIDTH, HEIGHT, 4, row["effectiveSeed"]], f"Invalid GI receipt at {tick}")


def compare_rows(left, right, same_schedule):
    require(len(left) == len(right) == 120, "Expected two complete light sequences")
    for i, (x, y) in enumerate(zip(left, right), 1):
        for key in ("viewBits", "projectionBits", "jitter", "effectiveSeed", "cameraIdentity",
                    "cameraCutRevision", "temporalEpoch", "surfaceGeneration", "configurationRevision",
                    "lightId", "lightEntityPacked", "sceneRuntimeId", "objectCount",
                    "taaHistorySampled", "taaHistoryCommitted", "targetEV100", "adaptedEV100"):
            require(x[key] == y[key], f"Unpaired {key} at {i}")
        # Only the echoed absolute frame sequence varies with loading duration.
        if same_schedule or i >= 100:
            require(x["words"][:13] == y["words"][:13] and x["words"][15:] == y["words"][15:],
                    f"Different GI result at {i}")
        if same_schedule:
            require(x["diffuseGIHistorySampled"] == y["diffuseGIHistorySampled"] and
                    x["sceneRevision"] == y["sceneRevision"], f"Different GI history at {i}")


def compare_pixels(left, right, width=WIDTH, height=HEIGHT, roi=ROI):
    """Count peak-channel RGB8 differences. Far field is a subset of outside."""
    require(len(left) == len(right) == width * height * 3, "Incompatible image sizes")
    x0, y0, x1, y1 = roi
    require(0 <= x0 < x1 <= width and 0 <= y0 < y1 <= height, "Invalid rectangle")
    counts = {name: dict(changed=0, aboveOne=0, aboveFour=0, peak=0, absoluteSum=0)
              for name in ("inside", "outside", "far")}
    for i in range(0, len(left), 3):
        if left[i] == right[i] and left[i + 1] == right[i + 1] and left[i + 2] == right[i + 2]:
            continue
        y, x = divmod(i // 3, width)
        d = [abs(left[j] - right[j]) for j in range(i, i + 3)]
        peak = max(d)
        regions = ["inside" if x0 <= x < x1 and y0 <= y < y1 else "outside"]
        if x < width // 2 or y >= height // 2:
            regions.append("far")
        for region in regions:
            item = counts[region]
            item["changed"] += 1
            item["aboveOne"] += peak > 1
            item["aboveFour"] += peak > 4
            item["peak"] = max(item["peak"], peak)
            item["absoluteSum"] += sum(d)
    area = (x1 - x0) * (y1 - y0)
    far = width * height - (width - width // 2) * (height // 2)
    for key, pixels in (("inside", area), ("outside", width * height - area), ("far", far)):
        counts[key]["mae"] = counts[key]["absoluteSum"] / (3 * pixels) if pixels else None
    return counts


def summarize(seed, values):
    baseline = values["control"]["inside"]
    matched = values["local"]["inside"]
    actual = values["versusUntouched"]["inside"]
    initial = baseline["aboveFour"]
    return dict(seed=seed, pilot=seed == SEEDS[0], comparisons=values,
                matchedReduction=1 - matched["aboveFour"] / initial if initial else None,
                untouchedReduction=1 - actual["aboveFour"] / initial if initial else None,
                improvesUntouched=(actual["aboveFour"] < initial and actual["mae"] < baseline["mae"]))


def analyze(path):
    path = path.resolve(strict=True)
    raw = path.read_bytes()
    doc = json.loads(raw)
    require(doc["schema"] == "RVX.LightResponse.v1" and tuple(doc["roi"]) == ROI and doc["tick"] == 100,
            "Unknown diagnostic protocol")
    duration = doc.get("duration", 1)
    require(type(duration) is int and duration in (1, 8), "Invalid intervention duration")
    cases = {(c["seed"], c["mode"], c["local"]): c for c in doc["cases"]}
    expected = {(s, m, l) for s in SEEDS for m in ("static", "pulse") for l in (False, True)}
    require(set(cases) == expected and len(doc["cases"]) == len(expected), "Missing or duplicate case")
    reference = None
    results = []
    for seed in SEEDS:
        samples = {}
        for mode in ("static", "pulse"):
            for local in (False, True):
                key, rows, pixels = read_case(path.parent, cases[seed, mode, local], doc["identity"], duration)
                reference = reference or key
                require(key == reference, "Different asset, shader root or test plan")
                samples[mode, local] = rows, pixels
            compare_rows(samples[mode, False][0], samples[mode, True][0], True)
        for local in (False, True):
            compare_rows(samples["static", local][0], samples["pulse", local][0], False)
        static, changed_static = (samples["static", enabled][1] for enabled in (False, True))
        pulse, changed_pulse = (samples["pulse", enabled][1] for enabled in (False, True))
        values = dict(control=compare_pixels(static, pulse), local=compare_pixels(changed_static, changed_pulse),
                      staticCost=compare_pixels(static, changed_static), pulseCost=compare_pixels(pulse, changed_pulse),
                      versusUntouched=compare_pixels(static, changed_pulse))
        results.append(summarize(seed, values))
    return dict(schema="RVX.LightResponseAnalysis.v1", roi=ROI, tick=100, duration=duration, measuredTick=120,
                recordedIdentity=doc["identity"], indexSha256=hashlib.sha256(raw).hexdigest(),
                results=results)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("index", type=Path)
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    try:
        result = json.dumps(analyze(args.index), indent=2, allow_nan=False)
        if args.output:
            with args.output.open("x", encoding="utf-8") as out:
                out.write(result + "\n")
        print(result)
    except (ValueError, KeyError, TypeError, OSError) as error:
        parser.exit(1, f"{error}\n")
