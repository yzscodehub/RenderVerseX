"""Read a diagnostic-only 4 KiB extension on independently launched Vulkan Gorge captures."""
import argparse
import json
from pathlib import Path
import re

import numpy as np

import adaptive_capture as capture
import adaptive_pairs as pairs
import gorge_sampling as audit
from matrix import checked_bytes, checksum, digest, expect, parse, require
import scene_transport as scene
import station_repeat


STAGES = ("source", "depthNormal", "decodedNormal", "worldXYZ", "worldWUV", "position", "origin", "direction",
          "firstHit", "firstPosition", "firstNormal", "firstTransport", "firstLight", "firstFlags", "firstEmission",
          "incoming", "firstDistance", "secondOrigin", "secondDirection", "secondHit")
# Preselected from the original 5.6b held-out samples. A fallback pixel need not remain one on a different tick.
PIXELS = ((635, 836), (7, 1176), (9, 412), (2473, 1079))
MARKER = b"RVX_PATH_TRACE"
TRACE = re.compile(rb"RVX_PATH_TRACE frame=([0-9]+) request=([0-9]+) block=([0-9]+) data=([0-9a-f]{1024})")
STEM = "rainfall-gorge-deferred"


def words(log, rows, *, version=1):
    require(version in (1, 2), "Unknown ray trace layout")
    lines = [line[line.index(MARKER):] for line in log.splitlines() if MARKER in line]
    require(len(lines) == 8 * len(rows), "Incomplete or extra ray traces")
    for i, row in enumerate(rows):
        blocks = bytearray()
        for block in range(8):
            match = TRACE.fullmatch(lines[i*8+block])
            require(match and [int(v) for v in match.groups()[:3]] ==
                    [row["frameSequence"], row["requestId"], block], "Mismatched ray block")
            blocks.extend(bytes.fromhex(match[4].decode("ascii")))
        data = np.frombuffer(blocks, "<u4")
        require(data[:4].tolist() == [0x52565830+version, row["adaptiveResult"]["seed"], 2560, 1440] and
                data[51] == capture.work(row)["directions"], "Wrong ray trace phase, extent or coverage")
        yield data


def evidence(data, tile_map):
    record = dict(digest=digest(data.tobytes()), directions=int(data[51]), pixels={},
                  reductions={s: data[4+2*i:6+2*i].tolist() for i, s in enumerate(STAGES)})
    for i, (x, y) in enumerate(PIXELS):
        base = 64 + 224*i
        a = data[base:base+224]
        tile, lane = y//8 * 320 + x//8, y%8 * 8 + x%8
        present = bool(int(tile_map[tile, lane//32]) & (1 << (lane%32)))
        name = f"{x},{y}"
        if not present:
            require(not a[:208].any(), "Unexpected non-fallback ray record")
            record["pixels"][name] = None
            continue
        require(a[:2].tolist() == [x, y] and a[3] == data[1], "Wrong ray pixel or phase")
        require(np.array_equal(a[16:24], a[48:56]), "Ray origin/direction changed on entry")
        first_hit = bool(a[56])
        if first_hit:
            require(a[215] == a[57] and a[219] == a[58] and
                    np.array_equal(a[212:215], a[16:19]) and np.array_equal(a[216:219], a[20:23]),
                    "Hit record does not belong to this ray")
        # Preserve float bit patterns, including signed zero, for reproducible inspection.
        record["pixels"][name] = dict(source=a[:8].tolist(), normalBias=a[8:12].tolist(),
            inverse=a[24:40].tolist(), homogeneous=a[12:16].tolist(), position=a[40:43].tolist(),
            origin=a[16:19].tolist(), direction=a[20:23].tolist(), interval=a[[19, 23]].tolist(),
            firstHit=a[56:60].tolist(), triangle=a[208:212].tolist() if first_hit else None,
            segments=a[48:208].reshape(5, 32).tolist(), incoming=a[44:48].tolist())
    return record


def validate_catalog(study, shader):
    expect(study, shaderRootOverride=True, cookedShaderRoot=str(shader))
    inventory = {f.relative_to(shader).as_posix(): digest(checked_bytes(f))
                 for f in shader.rglob("*") if f.is_file()}
    recorded = {Path(item["path"]).as_posix(): checksum(item["sha256"], "shader") for item in study["shaders"]}
    require(inventory == recorded and len(recorded) == len(study["shaders"]) > 0, "Private catalog mismatch")
    return digest(json.dumps(recorded, sort_keys=True).encode())


def check_window(rows, report, item, length=3):
    require(length in (3, 32) and len(rows) == length, "Wrong diagnostic window length")
    visual = report["visualContractReceipt"]
    expect(visual, cameraBookmarkId="walkthrough", captureTick=900, captureSceneRevision=rows[-1]["sourceSceneRevision"])
    require(checksum(rows[-1]["imageSha256"], "final window image") ==
            checksum(item["imageSha256"], "final report image"), "Changed final image")
    for i, row in enumerate(rows):
        tick = 901 - length + i
        filename = STEM + (f"-frame-{tick}" if tick < 900 else "") + ".ppm"
        expect(row, tick=tick, image=filename, frameSequence=report["presentedFrameSequence"] - length + 1 + i,
               temporalEpoch=report["renderDiagnostics"]["temporalEpoch"], cameraIdentity=visual["captureCameraEntityPacked"],
               configurationRevision=visual["captureConfigurationRevision"], sceneRuntimeId=visual["captureSceneRuntimeId"],
               surfaceGeneration=visual["captureSurfaceGeneration"], fallbackUsed=False, taaExecuted=True,
               aoExecuted=True, aoConsumed=True, iblExecuted=True)
        audit.temporal.validate_history(row, i)


def check_device(native, diagnostics):
    scene.check_native(native, "vulkan")
    audit.temporal.validate_native(native, diagnostics, "vulkan")


def read_evidence(root, study, host, length):
    require(checksum(study["executableSha256"], "host") == host["executableSha256"], "Wrong trace host")
    item, = study["results"]
    expect(item, scene="rainfall-gorge", runId=root.name+"-"+STEM, pipeline="deferred",
           deterministicSeed=host["fixedTime"]["deterministicSeed"])
    require(checksum(item["catalogSha256"], "catalog") == host["catalogSha256"], "Changed Gorge assets")
    t = audit.temporal
    rows = t.document(root, STEM+"-window.json", item["windowSha256"])["frames"]
    report = t.document(root, STEM+".json", item["reportSha256"])
    launch = t.document(root, STEM+"-launch.json", item["launchSha256"])
    opts = dict(sampling_flags=577, adaptive_mode="observe")
    t.validate_launch(launch, study, item, report, STEM, **opts)
    t.validate_presentation(study, item, report)
    t.validate_scene_history(study, item, report, rows, **opts)
    t.validate_final_frame(rows, report)
    t.validate_submission(study, report, rows)
    check_device(t.document(root, STEM+"-native.json", item["nativeSha256"]), report["renderDiagnostics"])
    check_window(rows, report, item, length)
    log = checked_bytes(root / (STEM+".log"), item["logSha256"])
    scene.check_log(log.decode("utf8", "replace"), "vulkan")
    return item, rows, report, log


def route_identity(report, item, host):
    visual = report["visualContractReceipt"]
    expect(visual, fixedTimeNumerator=1, fixedTimeDenominator=60,
           deterministicSeed=item["deterministicSeed"], manifestContentSha256=host["manifestSha256"])
    execution = visual["renderExecutionReceipt"]
    route = audit.event.route(report)
    require(route["chunks"] == 64 and route["cumulativeMeshLODSwitches"] > 0 and
            abs(route["elapsedSeconds"] - 15) < .001, "Wrong route")
    assets = scene.history.check_assets(report, Path(host["package"]))
    require(sorted(assets) == host["assetIds"], "Incomplete Gorge assets")
    return dict(profileHash=execution["profileHash"], finalViewIdentity=execution["viewIdentity"],
                route=route, assets=assets)


def require_sources(frames):
    require(frames, "Missing ray evidence")
    for i, frame in enumerate(frames):
        samples = frame["trace"]["pixels"]
        require(set(samples) == {f"{x},{y}" for x, y in PIXELS}, "Incomplete pixel set")
        for pixel in samples.values():
            # Only the first tick is guaranteed to use all selected fallback pixels.
            if pixel is None and i:
                continue
            require(pixel and pixel["segments"][0][19] == 1, "Missing issued ray witness")
            words = pixel["direction"]
            require(len(words) == 3 and all(type(w) is int and 0 <= w < 2**32 for w in words),
                    "Invalid direction encoding")
            # The record stores the float bits. Keep them unchanged for the comparison.
            d = np.asarray(words, dtype="<u4").view("<f4").astype(np.float64)
            require(np.isfinite(d).all() and abs(float(d @ d)-1.) <= 2.e-5,
                    "Expected a finite unit direction")


def read_run(prefix, i, ledger, host):
    name = f"{prefix}-r{i}-window-adaptive-observe-vulkan"
    root = scene.CAPTURES / name
    study, pin = audit.registered(root / "study.json", ledger, name)
    expect(study, backend="vulkan", runId=name, view="walkthrough", captureTick=900, captureWindow=3,
           sceneGISamplingFlags=577, sceneGI="diffuse", sceneGISamples=1, sceneGIAdaptiveMode="observe",
           showcaseProfile="realtime", renderPath="direct", width=2560, height=1440, visualApproval=False,
           configuration="Release", preset="win_x64_release", probe="none")
    shader = scene.ROOT / "build/RVXBatch01" / (prefix+"-stage-vulkan-out")
    catalog = validate_catalog(study, shader)
    item, rows, report, log = read_evidence(root, study, host, 3)
    capture.validate_frames(rows, "window", capture.OBSERVE)
    run = dict(run=name, studySha256=pin, shaderSha256=catalog, sourceCommit=study["sourceCommit"],
               deterministicSeed=item["deterministicSeed"], frames=rows, **{k: item[k] for k in audit.event.PINS})
    run.update(route_identity(report, item, host))
    maps, _ = pairs.analyze_arm(log, run, "observe")
    require(run["sameFramePassed"], "Missing held-out observations")
    for row, data, tile_map in zip(rows, words(log, rows), maps, strict=True):
        audit.read_rgb(run, row)
        row["trace"] = evidence(data, tile_map)
    require_sources(rows)
    return run


def compare(left, right):
    expect(right, shaderSha256=left["shaderSha256"], deterministicSeed=left["deterministicSeed"],
           sourceCommit=left["sourceCommit"], profileHash=left["profileHash"], route=left["route"],
           assets=left["assets"], finalViewIdentity=left["finalViewIdentity"])
    frames = []
    for x, y in zip(left["frames"], right["frames"], strict=True):
        changed = audit.matched_frame(x, y) + audit.differences(x, y, station_repeat.ORDER + station_repeat.IDENTITY)
        a, b = x["trace"], y["trace"]
        diff = audit.differences(a["reductions"], b["reductions"], STAGES)
        samples = {}
        for pixel, src in a["pixels"].items():
            dst = b["pixels"][pixel]
            if src is None or dst is None:
                if src != dst:
                    samples[pixel] = ["fallback"]
            elif src != dst:
                samples[pixel] = audit.differences(src, dst, src)
        pa, pb = x["adaptiveResult"], y["adaptiveResult"]
        checks = dict(inputs=not changed, plan=pa["plan"] == pb["plan"], map=pa["map"] == pb["map"],
                      rayEvidence=a["digest"] == b["digest"], work=capture.work(x) == capture.work(y),
                      raw=pa["raw"] == pb["raw"], rgb8=x["imageSha256"] == y["imageSha256"])
        frames.append(dict(tick=x["tick"], changedInputs=changed, changedReductions=diff, changedPixels=samples,
                           checks=checks, passed=all(checks.values())))
    return dict(trial=right["run"], frames=frames, passed=all(f["passed"] for f in frames))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", required=True)
    parser.add_argument("--host", required=True)
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    result = dict(schema="RVX.GorgeRaySource.v1", prefix=args.prefix, host=args.host, passed=False,
                  evidenceComplete=False, diagnosticOnly=True, errors=[], observations=[], comparisons=[])
    with args.output.open("x", encoding="utf8") as out:
        try:
            require(all(re.fullmatch("[A-Za-z0-9][A-Za-z0-9-]*", s) for s in (args.prefix, args.host)),
                    "Invalid study prefix")
            ledger = parse(checked_bytes(scene.ROOT / "feature_list.json"))
            host = capture.first.product(args.host, "vulkan", ledger)
            result.update(hostSha256=host["executableSha256"], archiveSha256=host["archiveSha256"])
            runs = result["observations"]
            for i in range(1, 4):
                runs.append(read_run(args.prefix, i, ledger, host))
            station_repeat.independent(runs)
            for r in runs[1:]:
                result["comparisons"].append(compare(runs[0], r))
            result["evidenceComplete"] = True
            result["passed"] = all(c["passed"] for c in result["comparisons"])
        except capture.first.BAD_EVIDENCE as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
        json.dump(result, out, indent=2, allow_nan=False)
        out.write("\n")
    for pair in result["comparisons"]:
        for frame in pair["frames"]:
            print(pair["trial"], frame["tick"], frame["changedReductions"], frame["checks"])
    if not result["passed"]:
        print(result["errors"])
        raise SystemExit(1)


if __name__ == "__main__":
    main()
