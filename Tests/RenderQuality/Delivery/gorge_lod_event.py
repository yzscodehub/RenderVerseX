"""Audit the two registered Rainfall Gorge walkthrough windows ending at tick 360."""
import argparse
import json
from pathlib import Path
import re

import history_parity as history
import matrix
from matrix import checked_bytes, checksum, digest, expect, parse, require, uint
from scene_outliers import registered
import scene_transport as scene
import analyze_temporal_window as temporal


NAME = "rainfall-gorge"
STEM = NAME + "-deferred"
TICKS = tuple(range(353, 361))
PINS = ("reportSha256", "logSha256", "nativeSha256", "launchSha256", "windowSha256", "imageSha256")


def study_for(api, ledger):
    run = f"scene-gorge-event-360-{api}"
    root = scene.CAPTURES / run
    study, pin = registered(root / "study.json", ledger, run)
    feature, = (f for f in ledger["features"] if f["id"] == "gfx-24")
    task, = (v for v in feature["verification"] if v["id"] == run)
    expect(task, command=f"& ./Samples/RenderVerseSamples/Tools/CaptureRealScenes.ps1 -RunId {run} "
           f"-BuildDir build/win_x64_release -Preset win_x64_release -Configuration Release -Backend {api} "
           "-Scenes rainfall-gorge -ShowcaseProfile realtime -Pipelines deferred -RenderPath direct "
           "-View walkthrough -CaptureTick 360 -Width 2560 -Height 1440 -BorderlessWindow "
           "-SceneGI diffuse -SceneGISamples 1 -CaptureWindow 8")
    expect(study, backend=api, runId=run, view="walkthrough", renderPath="direct", sceneGI="diffuse",
           sceneGISamples=1, captureTick=360, captureWindow=8, showcaseProfile="realtime",
           preset=matrix.PRESET, configuration="Release", visualApproval=False, width=2560, height=1440)
    return root, study, pin


def route(sample):
    lines = sample["resourceDiagnostics"]
    terrain, = (x for x in lines if x.startswith("Gorge terrain chunks="))
    progress, = (x for x in lines if x.startswith("Gorge tour elapsed seconds="))
    lod = re.fullmatch(r"Gorge terrain chunks=(\d+), mesh LOD switches=(\d+)", terrain)
    time = re.fullmatch(r"Gorge tour elapsed seconds=(\d+(?:\.\d+)?)", progress)
    require(lod and time and float(time[1]) > 0, "Missing terrain or walkthrough diagnostic")
    return dict(chunks=int(lod[1]), cumulativeMeshLODSwitches=int(lod[2]), elapsedSeconds=float(time[1]))


def observe(root, rows):
    frames = []
    previous = None
    for row in rows:
        # frame_luma rechecks the digest of the bytes used here, including the final screenshot.
        luma = temporal.frame_luma(root, row)
        require(luma.max() > luma.min(), f"Uniform readback at tick {row['tick']}")
        mean = float(luma.mean())
        revision = row["sourceSceneRevision"]
        frames.append(dict(row, meanY8=mean,
                           adjacentDeltaY8=mean - previous["meanY8"] if previous else None,
                           sceneRevisionDelta=revision - previous["sourceSceneRevision"] if previous else None))
        previous = frames[-1]
    return dict(frames=frames,
                tableNonReuseTicks=[f["tick"] for f in frames if not f["sceneGI"]["tablesReused"]],
                giHistoryNotSampledTicks=[f["tick"] for f in frames if not f["diffuseGI"]["historySampled"]])


def validate_event(state):
    frames = state["frames"]
    require(len(frames) == len(TICKS), "Expected eight Gorge observations")
    expect(state["route"], chunks=64, cumulativeMeshLODSwitches=75)
    first = frames[0]
    light = uint(first["sceneGI"], "lightContentKey", minimum=1)
    _, lights, tables, _ = scene.SCENES[NAME]
    for i, (tick, row) in enumerate(zip(TICKS, frames, strict=True)):
        expect(row, tick=tick, requestId=i+1, frameSequence=first["frameSequence"]+i,
               cameraIdentity=first["cameraIdentity"], temporalEpoch=first["temporalEpoch"],
               sceneGIRequest="diffuse", sceneGISamples=1, historySampled=True, historyCommitted=True,
               historyResetReasons=0, aoExecuted=True, aoConsumed=True, fallbackUsed=False)
        gi, stats = row["diffuseGI"], row["sceneGI"]
        temporal.validate_scene_counters(stats, gi, row["frameSequence"], "diffuse", 1)
        expect(stats, lightContentKey=light, **dict(zip(scene.LIGHTS, lights, strict=True)),
               **dict(zip(scene.TABLES, tables, strict=True)))
        for key in ("visibleObjects", "opaqueDraws", "shadowDraws", "vegetationVelocityDraws"):
            uint(row, key, minimum=1)
        uint(stats, "shadowVisible", minimum=1)
    require(any(f["sceneGI"]["tablesReused"] and f["diffuseGI"]["historySampled"] for f in frames[:-1]),
            "No earlier control frame reused both the scene tables and GI history")
    require(not frames[-1]["sceneGI"]["tablesReused"], "Tick 360 reused the scene tables")
    require(not frames[-1]["diffuseGI"]["historySampled"], "Tick 360 sampled the previous GI history")


def compare(states):
    require(set(states) == set(scene.APIS), "Missing Gorge backend")
    dx, vk = states["dx12"], states["vulkan"]
    for key in ("sourceCommit", "executableSha256", "assets", "profileHash", "route"):
        require(dx[key] == vk[key], "Different walkthrough inputs: " + key)
    pairs = []
    for a, b in zip(dx["frames"], vk["frames"], strict=True):
        # Absolute frame sequences and scene revisions belong to each process.
        expect(b, **{k:a[k] for k in ("tick", "cameraIdentity", "jitterX", "jitterY")})
        expect(b["sceneGI"], **{k:a["sceneGI"][k] for k in (*scene.TABLES, *scene.LIGHTS, "lightContentKey")})
        pairs.append(dict(tick=a["tick"], deltaMeanY8=b["meanY8"]-a["meanY8"],
                          sameTableReuse=a["sceneGI"]["tablesReused"] == b["sceneGI"]["tablesReused"],
                          sameGIHistorySampling=a["diffuseGI"]["historySampled"] == b["diffuseGI"]["historySampled"]))
    return pairs


def capture(api, ledger, context, state):
    root, study, pin = study_for(api, ledger)
    require(re.fullmatch(r"[0-9a-f]{40}", study["sourceCommit"]) and
            checksum(study["executableSha256"], "program") == context["executableSha256"],
            "Unexpected source identity or deployed executable")
    item, = study["results"]
    report = root / (STEM + ".json")
    expect(item, scene=NAME, pipeline="deferred", report=str(report), catalog=context["catalog"],
           deterministicSeed=context["fixedTime"]["deterministicSeed"])
    require(checksum(item["catalogSha256"], "catalog") == context["catalogSha256"], "Changed Gorge catalog")
    state.update(run=root.name, studySha256=pin, sourceCommit=study["sourceCommit"],
                 executableSha256=context["executableSha256"], **{key:item[key] for key in PINS})
    current, rows = temporal.read_gorge_event(root)
    require(current == study, "Study changed while reading the window")
    sample = parse(checked_bytes(report, item["reportSha256"]))
    expect(sample, assetId=scene.SCENES[NAME][0], assetLoaded=True, diagnostics=True,
           screenshotPath=str(root / (STEM + ".ppm")))
    view = sample["visualContractReceipt"]
    expect(view, manifestContentSha256=context["manifestSha256"], fixedTimeNumerator=1, fixedTimeDenominator=60,
           deterministicSeed=item["deterministicSeed"])
    launch = parse(checked_bytes(root / (STEM + "-launch.json"), item["launchSha256"]))
    expect(launch, readyTimeoutMs=1200000)
    require("--borderless-window" in launch["arguments"], "Missing borderless capture")
    uint(launch, "processElapsedMs", minimum=1)
    scene.check_native(parse(checked_bytes(root / (STEM + "-native.json"), item["nativeSha256"])), api)
    log = root / (STEM + ".log")
    scene.check_log(checked_bytes(log, item["logSha256"]).decode("utf8", "replace"), api)
    require(matrix.check_log(log) == item["logSha256"].lower(), "Capture log changed")
    shader = scene.BUILD / "Tests/Fixtures/Gfx25CandidateShaders" / history.BACKENDS[api]
    inventory = digest(json.dumps(study["shaders"], separators=(",", ":")).encode())
    state["shaderInventorySha256"] = inventory
    state["shaderFixtureSha256"] = history.check_shaders(study, shader, {"inventorySha256":inventory}, False)
    matrix.asset_location(sample, context["catalog"], declared_root=context["package"], manifest=context["manifest"])
    state["assets"] = history.check_assets(sample, Path(context["package"]))
    require(sorted(state["assets"]) == context["assetIds"], "Incomplete loaded Gorge package")
    execution, d = view["renderExecutionReceipt"], sample["renderDiagnostics"]
    frame = rows[-1]["frameSequence"]
    passes = scene.owners(execution, d, frame, False)
    require("ObjectVelocityPass" in passes[4] and "RiverSurface" in passes[6], "Missing live Gorge passes")
    state.update(route=route(sample), profileHash=uint(execution, "profileHash", minimum=1),
                 finalFrameIdentity=execution["frameIdentity"], finalViewIdentity=execution["viewIdentity"],
                 finalAOHistorySampled=execution["ambientOcclusion"]["historySampled"],
                 finalAOHistoryCommitted=execution["ambientOcclusion"]["historyCommitted"],
                 **observe(root, rows))
    # Retain observations even if the predicted tick-360 transition did not occur.
    validate_event(state)
    scene.check_history(execution, d, frame)
    scene.counters(d, item, NAME, "diffuse", 1, frame, execution["lighting"], expect_reuse=False)


def collect(result):
    ledger = parse(checked_bytes(scene.ROOT / "feature_list.json"))
    package = scene.BIN / "Assets" / matrix.PACKAGES[NAME]
    catalog, manifest = package / "catalog.json", package / "renderverse-samples.json"
    raw, source = checked_bytes(catalog), checked_bytes(manifest)
    doc = parse(source)
    entry, = (x for x in doc["samples"] if x["id"] == NAME)
    camera, = (x for x in entry["cameraBookmarks"] if x["id"] == "walkthrough")
    require(360 in entry["captureTicks"], "Missing declared endpoint")
    result.update(executableSha256=digest(checked_bytes(scene.EXE)), package=str(package), catalog=str(catalog),
                  catalogSha256=digest(raw), manifest=str(manifest), manifestSha256=digest(source),
                  fixedTime=matrix.read_fixed_time(doc, NAME), camera=camera, adapter=matrix.GPU,
                  assetIds=sorted(x["id"] for x in parse(raw)["assets"]))
    for api in scene.APIS:
        state = result["observations"][api] = {}
        try:
            capture(api, ledger, result, state)
        except (ValueError, TypeError, KeyError, OSError, IndexError, AttributeError, OverflowError) as exc:
            result["errors"].append(f"{api}: {type(exc).__name__}: {exc}")
    require(not result["errors"], "One or more Gorge event checks failed")
    result["vulkanMinusDx12"] = compare(result["observations"])
    checked_bytes(scene.EXE, result["executableSha256"])
    result["passed"] = True


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    result = dict(schema="RVX.GorgeLODEvent.v1", passed=False, visualApproval=False, performanceQualification=False,
                  observations={}, errors=[], scope="Table non-reuse and GI history sampling are observed independently. "
                  "Mesh switches are cumulative. No individual LOD switch or cause is identified. TAA is recorded "
                  "per frame, AO history only at tick 360. Mean Y8 uses the displayed RGB8 image, including motion "
                  "and post processing. No post-event recovery frames or per-frame camera matrices were captured.")
    with args.output.open("x", encoding="utf8") as out:
        try:
            collect(result)
        except Exception as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
            raise
        finally:
            json.dump(result, out, indent=2, allow_nan=False)
            out.write("\n")
    for api, state in result["observations"].items():
        print(api, "table non-reuse", state["tableNonReuseTicks"], "GI history skipped", state["giHistoryNotSampledTicks"])


if __name__ == "__main__":
    main()
