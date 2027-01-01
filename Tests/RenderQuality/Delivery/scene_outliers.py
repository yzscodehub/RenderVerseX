"""Describe spatial DX12/Vulkan RGB8 differences in already registered Hero frames."""
import argparse
from collections import Counter
import json
from pathlib import Path
import re

import numpy as np

import history_parity as history
import matrix
import scene_transport as scene
from matrix import checked_bytes, checksum, digest, expect, parse, require, uint


HOME = scene.ROOT / "build/RVXBatch01"
LIMITS = (16, 64)
W, H = 2560, 1440


def registered(path, ledger, label):
    pin = history.registered_hash(path, ledger, label)
    feature, = (f for f in ledger["features"] if f["id"] == "gfx-24")
    task, = (t for t in feature["verification"] if t["id"] == label)
    record, = (e for e in feature["evidence"] if e["verificationId"] == label)
    expect(task, expectedArtifact=path.relative_to(scene.ROOT).as_posix(), required=True)
    expect(record, command=task["command"])
    return parse(checked_bytes(path, pin)), pin


def studies(records, ledger, commit, exe):
    found = {}
    for record in records:
        run = record["runId"]
        require(re.fullmatch("[a-zA-Z0-9-]+", run) and run not in found, "Invalid or duplicate study")
        study, pin = registered(scene.CAPTURES/run/"study.json", ledger, run)
        expect(record, studySha256=pin)
        expect(study, **matrix.COMMON, schema="RVX.RealSceneStudy", runId=run, width=W, height=H,
               sourceCommit=commit, executableSha256=exe, shaderFixtureSha256=record["shaderFixtureSha256"])
        found[run] = study
    return found


def read_frame(frame, studies_by_id, tick, profile, api, name, baseline, mode=None):
    stem = name+"-deferred"
    run = frame["runId"].removesuffix("-"+stem)
    study = studies_by_id[run]
    folder = scene.CAPTURES/run
    path = folder/(stem+".json")
    image = folder/(stem+".ppm")
    expect(study, captureTick=tick, backend=api, showcaseProfile=profile)
    item, = (it for it in study["results"] if it["scene"] == name)
    expect(item, runId=run+"-"+stem, report=str(path), pipeline="deferred",
           catalogSha256=baseline["catalogs"][name]["sha256"])
    expect(frame, scene=name, backend=api, profile=profile, runId=item["runId"], image=str(image), report=str(path))
    hashes = {}
    for key, suffix in (("report", ".json"), ("image", ".ppm"), ("native", "-native.json"),
                        ("log", ".log"), ("launch", "-launch.json")):
        tag = key+"Sha256"
        hashes[tag] = checksum(item[tag], tag)
        require(checksum(frame[tag], tag) == hashes[tag], "Frame and registered study disagree: "+tag)
        if key not in ("image", "report"):
            checked_bytes(folder/(stem+suffix), hashes[tag])
    sample = parse(checked_bytes(path, hashes["reportSha256"]))
    expect(sample, sampleName=name, validationRunId=item["runId"], requestedBackend=api, backend=api,
           showcaseProfile=profile, screenshotPath=str(image), width=W, height=H, **{"pass":True})
    require(sample.get("showcaseTour", False) is False, "Unexpected tour")
    d, view = sample["renderDiagnostics"], sample["visualContractReceipt"]
    sequence = uint(sample, "presentedFrameSequence", minimum=tick)
    expect(sample, submittedFrameSequence=sequence)
    fixed = baseline["fixedTimes"][name]
    manifest = baseline["catalogs"][name]["manifestSha256"].lower()
    expect(view, satisfied=True, cameraBookmarkId="hero", captureTick=tick,
           fixedTimeNumerator=1, fixedTimeDenominator=60, deterministicSeed=fixed["deterministicSeed"],
           manifestContentSha256=manifest, captureCarryingFrameSequence=sequence)
    e, pp = view["renderExecutionReceipt"], d["postProcessActualExecution"]
    expect(e, backend=api, presented=True, executionSucceeded=True, succeeded=True, resolvedRecipe="deferred")
    expect(e["frameIdentity"], frameSequence=sequence, sceneRevision=view["captureSceneRevision"],
           surfaceGeneration=view["captureSurfaceGeneration"], configurationRevision=view["captureConfigurationRevision"])
    expect(e["viewIdentity"], role="main", subViewIndex=0, cameraEntityPacked=view["captureCameraEntityPacked"],
           sceneRuntimeId=view["captureSceneRuntimeId"])
    expect(d, activeCameraIdentity=view["captureCameraEntityPacked"], completedPresentedFrameSequence=sequence)
    expect(pp, receiptFrameSequence=sequence, presentedFrameAligned=True)
    if mode:
        _, _, spp = scene.settings(tick == 8, mode)
        expect(study, sceneGI=mode, sceneGISamples=spp, shortDiagnostic=tick == 8)
        expect(frame, tick=tick, mode=mode, samples=spp, shutdownVerified=True)
        detail = scene.verify_report(sample, item, api, profile, mode, spp, tick, study["sourceCommit"], fixed, manifest)
        expect(frame, **{**detail, "passes":{str(k):v for k, v in detail["passes"].items()}})
    else:
        expect(frame, execution=matrix.execution(sample, name, profile))
    camera = dict(bookmark=view["cameraBookmarkId"], entity=d["activeCameraIdentity"],
                  cutRevision=d["activeCameraCutRevision"], seed=view["deterministicSeed"],
                  jitter=pp["currentJitterPixels"], previousJitter=pp["previousJitterPixels"],
                  exposureMode=pp["exposureMode"])
    info = dict(runId=frame["runId"], tick=tick, profile=profile, backend=api,
                frameIdentity=e["frameIdentity"], viewIdentity=e["viewIdentity"], camera=camera,
                history=history.history_identity(sample, e, d["diffuseGIRequested"]),
                enabledFeatures=sample["enabledFeatures"], hashes=hashes)
    return info, scene.image_bytes(image, hashes["imageSha256"]).reshape(H, W, 3)


def edge(rgb):
    # Compare opposite neighbours, excluding the pixel being diagnosed.
    contrast = np.zeros(rgb.shape[:2], np.uint8)
    for axis in (0, 1):
        plane = np.swapaxes(rgb, 0, axis)
        target = np.swapaxes(contrast, 0, axis)[1:-1]
        for channel in range(3):
            a, b = plane[:-2, :, channel], plane[2:, :, channel]
            np.maximum(target, np.maximum(a, b)-np.minimum(a, b), out=target)
    return contrast


def connectivity(mask):
    """Label foreground pixels in row-major order using runs and 8-connectivity."""
    ys, boundaries = np.nonzero(np.diff(np.pad(mask, ((0, 0), (1, 1))), axis=1))
    start, end, rows = boundaries[::2], boundaries[1::2], ys[::2]
    parent = list(range(len(rows)))

    def find(i):
        while i != parent[i]:
            parent[i] = parent[parent[i]]
            i = parent[i]
        return i

    # Half-open runs that touch horizontally on consecutive rows are diagonal neighbours.
    j = 0
    for i, y in enumerate(rows):
        while j < i and (rows[j] < y-1 or (rows[j] == y-1 and end[j] < start[i])):
            j += 1
        k = j
        while k < i and rows[k] == y-1 and start[k] <= end[i]:
            parent[find(i)] = find(k)
            k += 1
    return np.repeat(np.array([find(i) for i in range(len(rows))], dtype=np.intp), end-start)


def bounds(x, y):
    return [int(x.min()), int(y.min()), int(x.max()-x.min()+1), int(y.max()-y.min()+1)]


def shape(count, rect):
    if count == 1:
        return "singlePixel"
    if max(rect[2:]) <= 8:
        return "compact"
    if count >= 1024 and 2*count >= rect[2]*rect[3]:
        return "largeDense"
    return "other"


def probe(x, y, data):
    a, b, error, dx_edge, vk_edge = data
    return dict(x=int(x), y=int(y), dx12=a[y,x].tolist(), vulkan=b[y,x].tolist(),
                maxError=int(error[y,x]), dx12Edge=int(dx_edge[y,x]), vulkanEdge=int(vk_edge[y,x]))


def nearby(mask, y, x):
    padded = np.pad(mask, 2)
    return np.logical_or.reduce([padded[y+i, x+j] for i in range(5) for j in range(5)])


def outliers(data, threshold, control=None):
    a, b, error, dx_edge, vk_edge = data
    mask = error > threshold
    y, x = np.nonzero(mask)
    count = len(y)
    report = dict(thresholdExclusive=threshold, pixels=count, fraction=count/mask.size,
                  componentCount=0, largest=[], peakComponent=None, worstPoints=[])
    if not count:
        return report
    labels = connectivity(mask)
    sizes = np.bincount(labels)
    indices = np.flatnonzero(sizes)
    peak = error[y, x]
    delta = b[y,x].astype(np.int16)-a[y,x]
    shared = (dx_edge[y,x] > 16) & (vk_edge[y,x] > 16)
    if control is not None:
        previous = control[2] > threshold
        coincident = previous[y, x]
        close = nearby(previous, y, x)
        report["controlOverlap"] = dict(samePixel=int(coincident.sum()), withinTwoPixels=int(close.sum()),
                                        controlPixels=int(previous.sum()))

    def point(i):
        result = probe(x[i], y[i], data)
        if control is not None:
            result["control"] = probe(x[i], y[i], control)
        return result

    def cluster(label):
        rows = np.flatnonzero(labels == label)
        rect = bounds(x[rows], y[rows])
        result = dict(area=len(rows), rect=rect, shape=shape(len(rows), rect),
                      peak=point(rows[np.argmax(peak[rows])]), sharedEdgePixels=int(shared[rows].sum()),
                      meanSignedRgb=delta[rows].mean(axis=0).tolist())
        if control is not None:
            result.update(samePixel=int(coincident[rows].sum()), withinTwoPixels=int(close[rows].sum()))
        return result

    report.update(componentCount=len(indices), largest=[cluster(i) for i in sorted(
        indices, key=lambda i: (-int(sizes[i]), i))[:8]], peakComponent=cluster(labels[peak.argmax()]),
        worstPoints=[point(i) for i in np.argsort(-peak.astype(np.int16), kind="stable")[:8]],
        signedRgbMean=delta.mean(axis=0).tolist(), sharedEdgePixels=int(shared.sum()),
        eitherEdgePixels=int(((dx_edge[y,x] > 16) | (vk_edge[y,x] > 16)).sum()))
    bins = {}
    for lo, hi, name in ((1,1,"one"), (2,4,"twoToFour"), (5,16,"fiveTo16"), (17,64,"17To64"),
                         (65,255,"65To255"), (256,1023,"256To1023"), (1024,mask.size,"atLeast1024")):
        selected = sizes[(sizes >= lo) & (sizes <= hi)]
        bins[name] = dict(components=len(selected), pixels=int(selected.sum()))
    require(sum(v["pixels"] for v in bins.values()) == count, "Outlier area lost")
    report["areas"] = bins
    for key, image in (("dx12", a), ("vulkan", b)):
        luma = image[y,x] @ np.array([0.2126, 0.7152, 0.0722])
        report[key+"Luma"] = dict(dark=int((luma < 32).sum()), bright=int((luma >= 224).sum()),
                                  mean=float(luma.mean()))
    return report


def channels(a, b):
    require(a.shape == b.shape and a.ndim == 3 and a.shape[2] == 3 and a.dtype == b.dtype == np.uint8,
            "Incompatible RGB8 displays")
    error = np.abs(b.astype(np.int16)-a).max(axis=2).astype(np.uint8)
    return a, b, error, edge(a), edge(b)


def report_pair(data, control=None):
    a, b, error, dx_edge, vk_edge = data
    height, width = error.shape
    full = scene.rgb_difference(a.reshape(-1, 3), b.reshape(-1, 3))
    signed = b.astype(np.int16)-a
    regions = []
    for row in range(4):
        for col in range(4):
            x, right = col*width//4, (col+1)*width//4
            y, bottom = row*height//4, (row+1)*height//4
            crop = signed[y:bottom, x:right]
            peak = error[y:bottom, x:right]
            regions.append(dict(rect=[x, y, right-x, bottom-y], pixels=peak.size,
                                differentPixels=int(np.count_nonzero(peak)),
                                meanAbsoluteChannelError=float(np.abs(crop).mean()),
                                peakAbsoluteChannelError=int(peak.max()), signedRgbMean=crop.mean(axis=(0,1)).tolist(),
                                over16=int((peak > 16).sum()), over64=int((peak > 64).sum())))
    levels = {f"over{t}":outliers(data, t, control) for t in LIMITS}
    for key, value in levels.items():
        require(sum(r[key] for r in regions) == value["pixels"], "ROI area lost")
    require(sum(r["differentPixels"] for r in regions) == full["differentPixels"], "ROI mismatch")
    worst_y, worst_x = np.unravel_index(error.argmax(), error.shape)
    return dict(rgb8=full, signedRgbMean=signed.mean(axis=(0,1)).tolist(), regions=regions,
                sharedEdgePixels=int(((dx_edge>16) & (vk_edge>16)).sum()),
                worstPoint=probe(worst_x, worst_y, data) if error.max() else None, **levels)


def index_pairs(rows, key, expected):
    require(Counter(map(key, rows)) == Counter(expected), "Missing, duplicate or unexpected pair")
    return {key(row):row for row in rows}


def cross_api(observations):
    left, right = (entry[0] for entry in observations)
    expect(left, backend="dx12")
    expect(right, backend="vulkan", tick=left["tick"], profile=left["profile"], camera=left["camera"])
    return dict(dx12=left, vulkan=right, sameViewIdentity=left["viewIdentity"] == right["viewIdentity"],
                sameSceneRevision=left["frameIdentity"]["sceneRevision"] == right["frameIdentity"]["sceneRevision"],
                sameHistoryFlags=left["history"] == right["history"])


def collect(path, control_path):
    ledger = parse(checked_bytes(scene.ROOT/"feature_list.json"))
    path, control_path = path.absolute(), control_path.absolute()
    require(path.stem in ("scene-full-short", "scene-full-hero", "scene-round-hero", "scene-review-hero") and path == HOME/(path.stem+".json") and
            control_path == HOME/"clip04-parity.json", "Wrong evidence selection")
    current, current_hash = registered(path, ledger, path.stem)
    control, control_hash = registered(control_path, ledger, "clip04-parity")
    baseline, base_hash = history.registered_matrix(HOME/"matrix.json", ledger)
    short = path.stem == "scene-full-short"
    commit = baseline["sourceCommit"]
    expect(current, schema="RVX.SceneTransport.v1", passed=True, errors=[], short=short, sourceCommit=commit,
           baselineSha256=base_hash, catalogs=baseline["catalogs"], adapter=matrix.GPU)
    expect(control, schema="RVX.ProjectionParity.v1", prefix="clip04", sourceCommit=commit, passed=True,
           baselineSha256=base_hash, evidenceComplete=True, comparisonCompleted=True)
    current_studies = studies(current["studies"], ledger, commit, current["executableSha256"])
    old_studies = studies([s["current"] for s in control["studies"]], ledger, commit,
                          control["currentExecutableSha256"])
    require(len(current_studies) == (16 if short else 4) and len(old_studies) == 4 and
            set(current_studies) == set(current["requested"]), "Incomplete studies")
    frames = scene.validate_matrix(current["frames"])
    originals = index_pairs(current["pairs"], lambda p:(p["scene"],p["mode"]),
                            {(n,m) for n in scene.SCENES for m in scene.MODES})
    old = index_pairs(control["pairs"], lambda p:(p["scene"],p["profile"],p["backend"]),
                      {(n,p,a) for n in scene.SCENES for p in history.PROFILES for a in scene.APIS})
    pairs, controls = [], {}
    for name in scene.SCENES:
        last_profile = None
        for mode in scene.MODES:
            tick, profile, _ = scene.settings(short, mode)
            key = name+"/"+profile
            if profile != last_profile:
                # clip04's "current" is the projection-corrected arm, not the baseline.
                entries = [old[name,profile,api] for api in scene.APIS]
                samples = [read_frame(entry["current"], old_studies, 120, profile, api, name, baseline)
                           for api, entry in zip(scene.APIS, entries, strict=True)]
                for (info, _), source in zip(samples, entries, strict=True):
                    require(info["history"] == source["currentHistory"], "Unmatched control history")
                previous = channels(samples[0][1], samples[1][1])
                controls[key] = dict(identity=cross_api(samples), **report_pair(previous))
                last_profile = profile
            selected = [frames[name, api, mode] for api in scene.APIS]
            observations = [read_frame(row, current_studies, tick, profile, api, name, baseline, mode)
                            for api, row in zip(scene.APIS, selected, strict=True)]
            identity = cross_api(observations)
            expected = originals[name, mode]
            expect(expected, dx12=identity["dx12"]["runId"], vulkan=identity["vulkan"]["runId"])
            details = report_pair(channels(observations[0][1], observations[1][1]), previous)
            require(details["rgb8"] == expected["rgb8"], "Source pair RGB metrics disagree")
            context = {}
            for api in scene.APIS:
                now, prior = identity[api], controls[key]["identity"][api]
                context[api] = dict(sameTick=now["tick"] == prior["tick"],
                    sameCameraFields=now["camera"] == prior["camera"],
                    sameViewIdentity=now["viewIdentity"] == prior["viewIdentity"],
                    sameSceneRevision=now["frameIdentity"]["sceneRevision"] == prior["frameIdentity"]["sceneRevision"],
                    sameHistoryFlags=now["history"] == prior["history"])
            pairs.append(dict(scene=name, mode=mode, tick=tick, profile=profile, identity=identity,
                              control=key, relationToControl=context, **details))
    return dict(schema="RVX.SceneOutliers.v1", passed=True, visualApproval=False, short=short,
                inputSha256=current_hash, controlSha256=control_hash, baselineSha256=base_hash, sourceCommit=commit,
                executableSha256=current["executableSha256"], controlExecutableSha256=control["currentExecutableSha256"],
                adapter=matrix.GPU, pairs=pairs, controls=controls,
                method="Top-left integer pixels. Rectangles [x,y,width,height]. Signed RGB is Vulkan minus DX12. "
                       "Exclusive thresholds on max absolute RGB8 channel. Fixed 4x4 grid. 8-connected components. "
                       "Up to eight largest regions and worst pixels. Peak ties prefer first in scan order. "
                       "Compact means at most 8x8. Large dense means >=1024 pixels with >=50% bounding-box fill. "
                       "Edge means opposite horizontal or vertical neighbours differ by >16 in any channel, "
                       "excluding the centre. Dark/bright are Rec.709-weighted display codes below 32/at least 224.",
                scope="Passed verifies evidence and measurements only. Each difference compares APIs at one tick. "
                      "Controls are clip04/current at tick 120 and the same profile. Overlap uses equal image "
                      "coordinates or a two-pixel Chebyshev radius at the same threshold. Camera fields do not "
                      "prove registered geometry or identical temporal inputs. No cross-tick subtraction, temporal "
                      "sparkle classification, physical cause or performance conclusion is implied.")


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    for key in ("input", "control", "output"):
        cli.add_argument("--"+key, type=Path, required=True)
    args = cli.parse_args()
    output = collect(args.input, args.control)
    matrix.write_output(args.output, output)
    print("Verified", len(output["pairs"]), "API comparisons and", len(output["controls"]), "controls")
