"""Extend the independent Vulkan Observe comparison to 32 consecutive presented Gorge frames."""
import argparse
import json
from pathlib import Path
import re

import adaptive_capture as capture
import adaptive_pairs as pairs
import gorge_ray_source as trace
import gorge_sampling as audit
from matrix import checked_bytes, digest, expect, parse, require, uint
import scene_transport as scene
import station_repeat


LENGTH = 32


def coverage(rows):
    """Only an observed change of terrain revision can explain missing history in this window."""
    cold = []
    for i, row in enumerate(rows):
        revision = row["sourceSceneRevision"]
        stats = row["sceneGI"]
        adaptive = stats["sampling"]["adaptive"]
        if i and revision != rows[i-1]["sourceSceneRevision"]:
            require(revision > rows[i-1]["sourceSceneRevision"], "Scene revision regressed")
            expect(adaptive, sourceFrame=0, safeQuads=0, sharedQuads=0, plannedQuads=0)
            expect(row["diffuseGI"], historySampled=False)
            expect(stats, tablesReused=False)
            expect(row["pairEvidence"], count=0, passed=False)
            cold.append(row["tick"])
        else:
            expect(adaptive, sourceFrame=row["frameSequence"]-1)
            expect(row["diffuseGI"], historySampled=True)
            expect(row["pairEvidence"], passed=True)
    require(cold == [884, 892], "Expected both declared late terrain transitions")
    return cold


def read_run(name, ledger, product):
    root = scene.CAPTURES/name
    study, pin = audit.registered(root/"study.json", ledger, name)
    task, = (v for f in ledger["features"] if f["id"] == "gfx-24" for v in f["verification"] if v["id"] == name)
    expect(task, command=f"& ./Samples/RenderVerseSamples/Tools/CaptureRealScenes.ps1 -RunId {name} "
           "-BuildDir build/win_x64_release -Preset win_x64_release -Configuration Release -Backend vulkan "
           "-Scenes rainfall-gorge -ShowcaseProfile realtime -Pipelines deferred -RenderPath direct "
           "-View walkthrough -CaptureTick 900 -Width 2560 -Height 1440 -BorderlessWindow -SceneGI diffuse "
           "-SceneGISamples 1 -CaptureWindow 32 -SceneGIMask alpha -SceneGIGather -SceneGIAdaptive observe")
    expect(study, runId=name, backend="vulkan", view="walkthrough", captureTick=900, captureWindow=LENGTH,
           sceneGISamplingFlags=577, sceneGI="diffuse", sceneGISamples=1, sceneGIAdaptiveMode="observe",
           showcaseProfile="realtime", renderPath="direct", width=2560, height=1440, visualApproval=False,
           configuration="Release", preset="win_x64_release", probe="none", cookedShaderRoot=product["shaderRoot"])
    require(not any(k in study for k in ("shaderRootOverride", "deferredInstancing", "instancingDisabled",
                                        "renderBudgetMiB")), "Unexpected history override")
    item, rows, report, log = trace.read_evidence(root, study, product, LENGTH)
    require(trace.MARKER not in log, "Unexpected diagnostic ray program")
    archive = Path(product["archive"])
    shader = archive/Path(product["shaderRoot"]).relative_to(scene.BUILD)
    inventory = digest(json.dumps(study["shaders"], separators=(",", ":")).encode())
    proof = scene.history.check_shaders(dict(study, cookedShaderRoot=str(shader)), shader,
                                       {"inventorySha256": inventory}, False)
    require(proof == product["shaderFixtureSha256"], "Unverified shader fixture")
    identity = trace.route_identity(report, item, product)
    for i, row in enumerate(rows):
        expect(row, requestId=i+1, sceneGIAdaptiveMode="observe", sceneGISamplingFlags=577)
        for key in ("sourceSceneRevision", "executedObjectIdHash", "visibleObjects", "opaqueDraws",
                    "vegetationVelocityDraws", "cameraIdentity"):
            uint(row, key, minimum=1)
        uint(row, "transparentOrderHash")
    state = dict(run=name, studySha256=pin, sourceCommit=study["sourceCommit"], **identity,
                 frames=rows, shaderInventorySha256=inventory, shaderFixtureSha256=proof,
                 deterministicSeed=item["deterministicSeed"], **{k: item[k] for k in audit.event.PINS})
    maps, _ = pairs.analyze_arm(log, state, "observe")
    state["coldTicks"] = coverage(rows)
    return state, maps


def summary(frames):
    require([v["tick"] for v in frames] == list(range(869, 901)), "Wrong history range")
    keys = tuple(frames[0]["checks"])
    first = {k: next((v["tick"] for v in frames if not v["checks"][k]), None) for k in keys}
    count = {k: sum(not v["checks"][k] for v in frames) for k in keys}
    return dict(firstMismatch=first, differentFrames=count, maxChannel=max(v["maxChannel"] for v in frames),
                maxDifferentPixels=max(v["differentPixels"] for v in frames),
                passed=all(v["passed"] for v in frames))


def collect(result):
    prefix, archive = result["prefix"], result["archive"]
    require(all(re.fullmatch("[a-zA-Z0-9][a-zA-Z0-9-]*", x) for x in (prefix, archive)), "Invalid prefix")
    ledger = parse(checked_bytes(scene.ROOT/"feature_list.json"))
    product = capture.first.product(archive, "vulkan", ledger)
    result.update(archiveSha256=product["archiveSha256"], executableSha256=product["executableSha256"])
    (a, tx), (b, ty) = [read_run(f"{prefix}-r{i}-window-adaptive-observe-vulkan", ledger, product) for i in (1, 2)]
    station_repeat.independent((a, b))
    diff = result["inputDifferences"] = audit.differences(a, b, ("sourceCommit", "route", "assets", "profileHash",
        "finalViewIdentity", "shaderInventorySha256", "shaderFixtureSha256", "deterministicSeed"))
    result["observations"] = [a, b]
    frames = [station_repeat.compare_frame(a, b, x, y, t, u)
              for x, y, t, u in zip(a["frames"], b["frames"], tx, ty, strict=True)]
    require(capture.first.product(archive, "vulkan", ledger) == product, "Archive changed during readback")
    info = summary(frames)
    result.update(frames=frames, summary=info, evidenceComplete=True, passed=not diff and info["passed"])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", required=True)
    parser.add_argument("--archive", required=True)
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    result = dict(schema="RVX.GorgeHistoryRepeat.v1", prefix=args.prefix, archive=args.archive, errors=[],
                  passed=False, evidenceComplete=False, performanceQualification=False, visualApproval=False)
    with args.output.open("x", encoding="utf8") as out:
        try:
            collect(result)
        except capture.first.BAD_EVIDENCE as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
        json.dump(result, out, indent=2, allow_nan=False)
        out.write("\n")
    print(result.get("summary", result["errors"]))
    if not result["passed"]:
        raise SystemExit(1)


if __name__ == "__main__":
    main()
