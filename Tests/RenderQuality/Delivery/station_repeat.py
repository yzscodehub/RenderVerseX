"""Compare independent 2K Observe launches without normalizing away scene or plan changes."""
import argparse
from datetime import datetime
import json
from pathlib import Path
import re

import numpy as np

import adaptive_capture as capture
import adaptive_pairs as pairs
import gorge_sampling as audit
from matrix import checked_bytes, expect, parse, require, uint
import scene_transport as scene


ORDER = ("sourceSceneRevision", "executedObjectIdHash", "transparentOrderHash")
IDENTITY = ("sceneRuntimeId", "surfaceGeneration", "configurationRevision", "temporalEpoch", "historyCommitted",
            "aoExecuted", "aoConsumed", "iblExecuted", "taaExecuted", "fallbackUsed")


def run_names(prefix, api, shot, witness):
    require(api in scene.APIS and shot in ("hero-station", "window"), "Unexpected repeat case")
    for name in (prefix, witness) if witness else (prefix,):
        require(re.fullmatch("[A-Za-z0-9][A-Za-z0-9-]*", name), "Invalid capture prefix")
    suffix = f"-{shot}-adaptive-observe-{api}"
    n = 2 if shot == "window" and witness else 3
    names = [f"{prefix}-r{i}{suffix}" for i in range(1, n + 1)]
    if witness:
        names.append(witness + suffix)
    require(len(set(names)) == len(names) >= 3, "Missing independent launches")
    return names


def registered_window(run, ledger):
    """Accept a replacement only for a fixture rejection before the engine launched."""
    suffix = "-window-adaptive-observe-vulkan"
    if not run.endswith(suffix):
        return run
    retry = run.removesuffix(suffix) + "-retry1" + suffix
    feature, = (f for f in ledger["features"] if f["id"] == "gfx-24")
    retries = [t for t in feature["verification"] if t["id"] == retry]
    if not retries:
        return run
    replacement, = retries
    original, = (t for t in feature["verification"] if t["id"] == run)
    failure, = (r for r in feature["evidence"] if r["verificationId"] == run)
    path = f"build/RVXBatch01/{run}"
    command = original["command"]
    require(command.count(f" -RunId {run} ") == 1, "Ambiguous original capture command")
    def study(name):
        return (scene.CAPTURES/name/"study.json").relative_to(scene.ROOT).as_posix()

    expect(original, required=True, expectedArtifact=study(run))
    expect(failure, command=command, result="failed", exitCode=1, artifact=path+".err")
    expect(replacement, required=True, expectedArtifact=study(retry),
           command=command.replace(f" -RunId {run} ", f" -RunId {retry} "))
    # CaptureRealScenes verifies the fixture before creating the run directory.
    # Never substitute a timeout, a partial launch or a differing image.
    require(not (scene.CAPTURES/run).exists(), "Original launch has capture evidence")
    # The same fixture is verified again *after* the renderer prints its result.
    require(checked_bytes(scene.ROOT/(path+".log")) == b"", "Original launch produced console output")
    error = checked_bytes(scene.ROOT/failure["artifact"], failure["artifactSha256"])
    require(b"Unverified Vulkan shader inputs" in error and b"Missing, incomplete or stale shader fixture" in error,
            "Expected a pre-launch fixture rejection")
    receipt = parse(checked_bytes(scene.ROOT/(path+".json")))
    expect(receipt, command=command, exitCode=1, end=failure["recordedAt"])
    require("sha256" not in receipt, "Original launch has a study digest")
    success, = (r for r in feature["evidence"] if r["verificationId"] == retry)
    expect(success, command=replacement["command"], result="passed", exitCode=0, artifact=study(retry))
    resumed = parse(checked_bytes(scene.ROOT/f"build/RVXBatch01/{retry}.json"))
    expect(resumed, command=success["command"], exitCode=0, end=success["recordedAt"],
           sha256=success["artifactSha256"])
    times = [datetime.fromisoformat(t) for t in (receipt["start"], receipt["end"], resumed["start"], resumed["end"])]
    require(all(t.utcoffset() is not None for t in times) and times[0] <= times[1] < times[2] < times[3],
            "Retry must follow the rejected launch")
    return retry


def plan_delta(before, after):
    """The v2 checksum also includes the material slot. Keep all 128 original bits in the gate."""
    require(before.shape == after.shape and before.ndim == 2 and before.shape[1] == 8 and
            before.dtype == after.dtype == np.uint32 and len(before), "Invalid tile pair")
    delta = before ^ after
    slots = delta[:, 3] != 0
    pairs_seen = np.unique(np.stack((before[:, 3], after[:, 3]), axis=1), axis=0)
    bijective = len(np.unique(pairs_seen[:, 0])) == len(pairs_seen) == len(np.unique(pairs_seen[:, 1]))
    return dict(capture.decision_delta(before, after),
                fallbackTiles=int(delta[:, :2].any(axis=1).sum()),
                anchorOrCountTiles=int(np.count_nonzero(delta[:, 2] & 0xfffff)),
                tagTiles=int(np.count_nonzero(delta[:, 2] >> 20)), materialTiles=int(slots.sum()),
                oneToOneMaterialMapping=bijective, slotsCompared=len(pairs_seen))


def compare_frame(left, right, x, y, tx, ty):
    return _compare_frame(left, right, x, y, tx, ty, right_start=None)


def compare_shift_overlap(left, right, x, y, tx, ty):
    """The same tick has a different local readback index in the five-frame control."""
    return _compare_frame(left, right, x, y, tx, ty, right_start=896)


def compare_history_overlap(left, right, x, y, tx, ty):
    """The short endpoint and the corresponding frame of the 32-tick control."""
    return _compare_frame(left, right, x, y, tx, ty, right_start=869)


def _compare_frame(left, right, x, y, tx, ty, *, right_start):
    if right_start is not None:
        require(right_start in (896, 869), "Unsupported second Gorge history window")
        require(x["tick"] in audit.TICKS, "Outside the shared Gorge window")
        expect(x, requestId=x["tick"]-897)
        expect(y, tick=x["tick"], requestId=x["tick"]-right_start+1)
    else:
        expect(y, tick=x["tick"], requestId=x["requestId"])
    # Absolute presentation sequence, drawPlanHash and the chained exposure hash depend on
    # loading time. The capture reader checks the local frame chain, including the prior guide.
    changed = audit.matched_frame(x, y) + audit.differences(x, y, IDENTITY)
    if right_start is not None:
        changed.remove("requestId")  # Both original request IDs verified independently above.
    order = audit.differences(x, y, ORDER)
    a, b = x["adaptiveResult"], y["adaptiveResult"]
    expect(b, seed=a["seed"], tick=a["tick"], mode=a["mode"])
    delta = plan_delta(tx, ty)
    require((a["plan"] == b["plan"]) == (delta["planTiles"] == 0) and
            (a["map"] == b["map"]) == bool(np.array_equal(tx, ty)), "Tile digest disagrees with bytes")
    work, trial = capture.work(x), capture.work(y)
    changes = {key: [work[key], trial[key]] for key in audit.differences(work, trial, work)}
    src, dst = audit.read_rgb(left, x), audit.read_rgb(right, y)
    require(all(int(img.max()) - int(img.min()) > 16 for img in (src, dst)), "Empty capture")
    rgb = np.abs(dst.astype(np.int16) - src)
    pixels = int(rgb.any(axis=2).sum())
    require((x["imageSha256"] == y["imageSha256"]) == (pixels == 0), "Inconsistent PPM hashes")
    checks = dict(matchedFrame=not changed, sceneOrder=not order, originalPlan=a["plan"] == b["plan"],
                  physicalWork=not changes, adaptiveMap=a["map"] == b["map"],
                  rawIrradiance=a["raw"] == b["raw"], heldOut=x["pairEvidence"]["pairs"] == y["pairEvidence"]["pairs"],
                  unchangedIrradiance=x["pairEvidence"]["unchanged"] == y["pairEvidence"]["unchanged"],
                  rgb8=pixels == 0)
    return dict(tick=x["tick"], changedFrame=changed, changedOrder=order, changedWork=changes,
                tiles=delta, differentPixels=pixels, maxChannel=int(rgb.max()), meanAbs=float(rgb.mean()),
                checks=checks, passed=all(checks.values()))


def independent(runs):
    for key in ("run", "studySha256", "launchSha256"):
        require(len({r[key] for r in runs}) == len(runs), f"Repeated launch evidence: {key}")


def compare(left, right, before, after):
    independent((left, right))
    issues = audit.matched_inputs(left, right)
    issues.extend(audit.differences(left, right, ("deterministicSeed", "passes", "finalViewIdentity")))
    frames = [compare_frame(left, right, x, y, tx, ty) for x, y, tx, ty in
              zip(left["frames"], right["frames"], before, after, strict=True)]
    require(len(frames) == 3, "Expected three corresponding presented frames")
    return dict(reference=left["run"], trial=right["run"], inputDifferences=issues, frames=frames,
                passed=not issues and all(f["passed"] for f in frames))


def read_run(run, api, shot, ledger, product):
    state, log = capture.capture(run, api, shot, capture.OBSERVE, ledger, product)
    maps, _ = pairs.analyze_arm(log, state, "observe")
    require(state["sameFramePassed"], "Incomplete same-frame sample evidence")
    final = state["frames"][-1]
    expect(state["finalFrameIdentity"], frameSequence=final["frameSequence"],
           sceneRevision=final["sourceSceneRevision"], configurationRevision=final["configurationRevision"],
           surfaceGeneration=final["surfaceGeneration"])
    expect(state["finalViewIdentity"], sceneRuntimeId=final["sceneRuntimeId"],
           cameraEntityPacked=final["cameraIdentity"], subViewIndex=0, role="main")
    for row in state["frames"]:
        for key in ORDER:
            uint(row, key, minimum=0 if key == "transparentOrderHash" and not row["transparentDraws"] else 1)
        guide = row["sceneGI"]["sampling"]["adaptive"]["sourceFrame"]
        require(guide > 0 and guide + 1 == row["frameSequence"], "Missing preceding guide")
        if shot == "hero-station":
            expect(row, visibleObjects=140, opaqueDraws=114, transparentDraws=26,
                   sourceSceneRevision=final["sourceSceneRevision"])
    return state, maps


def archive_files(product):
    return parse(checked_bytes(Path(product["archive"]) / "index.json", product["archiveSha256"]))["files"]


def collect(result):
    prefix, archive, witness = result["prefix"], result["archive"], result["witness"]
    shot = result["shot"]
    require(re.fullmatch("[A-Za-z0-9][A-Za-z0-9-]*", archive), "Invalid archive prefix")
    ledger = parse(checked_bytes(scene.ROOT / "feature_list.json"))
    for api in (("vulkan",) if shot == "window" else scene.APIS):
        names = run_names(prefix, api, shot, witness)
        product = capture.first.product(archive, api, ledger)
        data = result["backends"][api] = dict(archiveSha256=product["archiveSha256"],
                executableSha256=product["executableSha256"], observations=[], comparisons=[], passed=False)
        if witness:
            earlier = capture.first.product(witness, api, ledger)
            require(archive_files(earlier) == archive_files(product), "Different witness archive inputs")
            data["witnessArchiveSha256"] = earlier["archiveSha256"]
        for name in names:
            run = registered_window(name, ledger) if shot == "window" else name
            state, maps = read_run(run, api, shot, ledger, product)
            if data["observations"]:
                data["comparisons"].append(compare(data["observations"][0], state, first, maps))
            else:
                first = maps
            data["observations"].append(state)
        independent(data["observations"])
        require(capture.first.product(archive, api, ledger) == product, "Inputs changed during audit")
        data["passed"] = all(item["passed"] for item in data["comparisons"])
    result["evidenceComplete"] = True
    result["passed"] = all(data["passed"] for data in result["backends"].values())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", required=True)
    parser.add_argument("--archive", required=True)
    parser.add_argument("--witness", help="Add a registered earlier Observe run with byte-identical inputs")
    parser.add_argument("--gorge", action="store_true", help="Check Vulkan walkthrough ticks 898-900")
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    result = dict(schema="RVX.SceneRepeatability.v1", prefix=args.prefix, archive=args.archive, witness=args.witness,
                  shot="window" if args.gorge else "hero-station", backends={}, evidenceComplete=False,
                  passed=False, visualApproval=False, performanceQualification=False, errors=[])
    with args.output.open("x", encoding="utf8") as out:
        try:
            collect(result)
        except capture.first.BAD_EVIDENCE as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
        json.dump(result, out, indent=2, allow_nan=False)
        out.write("\n")
    for api, data in result["backends"].items():
        print(api, data["passed"], [r["frames"][0]["sourceSceneRevision"] for r in data["observations"]])
        for pair in data["comparisons"]:
            print(pair["trial"], pair["inputDifferences"],
                  [[k for k, ok in f["checks"].items() if not ok] for f in pair["frames"]])
    for error in result["errors"]:
        print(error)
    if not result["passed"]:
        raise SystemExit(1)


if __name__ == "__main__":
    main()
