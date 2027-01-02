"""Measure one shared private 4 spp host in source, write-only and reuse modes."""
import argparse
from collections import Counter
from contextlib import contextmanager
import csv
import json
import os
from pathlib import Path
import re
import sys

import numpy as np

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
from lights import delta
from profile_probes import FRAMES, run
from reduced import detail_pass, MODES, PERF_FIELDS
from response import THRESHOLDS, captured, static_detail
from room import SEEDS, check, sha, write

ARMS = ("source", "fill", "reuse")
COLUMNS = ("frame tick seed mode epoch prior proof eligible probes hits stored collisions rejected "
           "invalid overflow rays rayHits visible truncated ns").split()
CACHE = COLUMNS[7:15]
TRANSPORT = ("rays", "rayHits", "visible", "truncated")
WARMUP = 60
MIN_MEASURED = 170
MAX_AGE = 8


@contextmanager
def policy(arm):
    check(arm in ARMS, "Invalid G5 mode")
    key = "RENDERVERSE_G5_MODE"
    previous = os.environ.get(key)
    try:
        os.environ[key] = arm
        yield
    finally:
        if previous is None:
            os.environ.pop(key, None)
        else:
            os.environ[key] = previous


def parse(stream):
    rows = []
    for fields in csv.reader(stream, strict=True):
        check(len(fields) == len(COLUMNS) and all(re.fullmatch(r"[0-9]{1,20}", x) for x in fields),
              "Malformed cache CSV")
        rows.append(dict(zip(COLUMNS, map(int, fields), strict=True)))
    return rows


def validate(rows, arm):
    """Reassemble completed Presents in physical order, independently of readback order."""
    check(rows and arm in ARMS, "Missing cache telemetry or unknown mode")
    completed = set()
    for row in rows:
        check(not row["prior"] or row["prior"] in completed, "Table used before its completion receipt")
        completed.add(row["frame"])
    seen = {}
    previous = None
    for r in sorted(rows, key=lambda row:row["frame"]):
        frame, prior = r["frame"], r["prior"]
        check(r.keys() == set(COLUMNS) and all(type(x) is int and 0 <= x < 2**64 for x in r.values())
              and r["seed"] < 2**32 and r["mode"] == ARMS.index(arm) and r["proof"] in (0,1)
              and 0 < frame < 2**32 and frame not in seen and 0 < r["epoch"] < 2**32,
              f"Invalid cache receipt at frame {frame}")
        if r["proof"]:
            check(previous and frame == previous["frame"]+1 and previous["epoch"] == r["epoch"]
                  and previous["seed"] == r["seed"] and r["tick"] == previous["tick"]+1,
                  f"Discontinuous reuse proof at frame {frame}")
        else:
            check(not prior and (not previous or r["epoch"] > previous["epoch"]),
                  f"Unproven history or recycled epoch at frame {frame}")
        if prior:
            check(arm == "reuse" and 1 <= frame-prior <= MAX_AGE and prior in seen
                  and seen[prior]["epoch"] == r["epoch"] and seen[prior]["seed"] == r["seed"],
                  f"Stale or foreign prior table at frame {frame}")
        else:
            check(r["hits"] == r["probes"] == 0, "Probed a missing table")
        check(all(r[k] < 2**32 for k in (*CACHE,*TRANSPORT)) and
              r["hits"] <= r["probes"] <= r["eligible"] <= min(2560*1440*4, r["rayHits"]) and
              r["eligible"] == sum(r[k] for k in CACHE[2:]) and
              r["invalid"] == r["truncated"] == 0 and
              r["rayHits"] <= r["rays"] and r["visible"] <= r["rays"],
              f"Broken cache or transport accounting at frame {frame}")
        if arm == "source":
            check(not any(r[k] for k in CACHE), "Source used the cache")
        seen[frame] = r
        previous = r
    return seen


def summarize(rows):
    totals = {k:sum(r[k] for r in rows) for k in (*CACHE, *TRANSPORT)}
    ages = Counter(r["frame"]-r["prior"] for r in rows if r["prior"])
    return dict(count=len(rows), firstFrame=rows[0]["frame"], lastFrame=rows[-1]["frame"],
                firstTick=rows[0]["tick"], lastTick=rows[-1]["tick"], totals=totals,
                epochStarts=[r["tick"] for r in rows if not r["proof"]],
                priorAgeHistogram=dict(sorted(ages.items())), noPriorFrames=len(rows)-sum(ages.values()),
                hitFractionOfProbes=totals["hits"]/totals["probes"] if totals["probes"] else None,
                hitFractionOfEligible=totals["hits"]/totals["eligible"] if totals["eligible"] else None)


def window(rows, arm, last, seed, timing=False):
    seen = validate(rows, arm)
    count = FRAMES+WARMUP if timing else 120
    first = last-count+1
    end = max(seen)
    check(first > 0 and last-(FRAMES-MIN_MEASURED if timing else 0) <= end <= last,
          "Missing or excess tail of cache evidence")
    check(all(seq in seen for seq in range(first, end+1)), "Interior gap in deterministic cache timeline")
    selected = [seen[seq] for seq in range(first, end+1)]
    check(not selected[0]["proof"] and not selected[0]["prior"], "Pre-roll history entered the deterministic epoch")
    for tick, r in enumerate(selected):
        check(r["tick"] == tick and r["seed"] == seed and 0 < r["rayHits"] <= r["rays"] and
              r["visible"] > 0 and (arm == "source" or r["eligible"] > 0), f"Invalid deterministic tick {tick}")
    summary = dict(preRollRows=len(seen)-len(selected), missingTailFrames=last-end,
                   expectedFinalFrame=last, completed=summarize(selected))
    if timing:
        summary.update(warmup=summarize(selected[:WARMUP]), measured=summarize(selected[WARMUP:]))
    return selected, summary


def check_report(row, diagnostics):
    check(diagnostics["diffuseGICompleted"] and row["frame"] == diagnostics["diffuseGIFrameSequence"]
          and diagnostics["diffuseGIInvalidSamples"] == 0 and diagnostics["pointLightsEnabled"]
          and diagnostics["pointLightCount"] == 2 and 0 < row["visible"] <= diagnostics["pointLightRays"] <= row["rays"]
          and (row["rays"], row["rayHits"], row["visible"], row["truncated"]) ==
              tuple(diagnostics[k] for k in ("diffuseGIRays","diffuseGIHits","pointLightVisible","pointLightTruncated")),
          "Cache ledger does not match the native transport receipt")


def telemetry(root, item, arm, last, seed, timing=False):
    loc = root/item["directory"]
    path = loc/"cache.csv"
    item["files"]["cache.csv"] = sha(path)
    with path.open("r", encoding="ascii", newline="") as f:
        rows, summary = window(parse(f), arm, last, seed, timing)
    args = json.loads((loc/"command.json").read_bytes())
    host = root/"baseline"
    doc = json.loads((loc/("sample.json" if timing else "report.json")).read_bytes())
    runtime = doc["runtimeComposition"]
    check(Path(args[0]) == host/"RenderVerseSamplesCooked.exe" and
          Path(args[args.index("--cooked-shader-root")+1]) == host/"Shaders" and
          runtime["qualifiedCookedShaderProvider"] and not runtime["sourceShaderFallbackEnabled"] and
          Path(runtime["cookedShaderRoot"]) == host/"Shaders" and doc["presentedFrameSequence"] == last,
          "Unbound executable, shaders or final Present")
    # Readiness can take longer than 64 frames. Report the actual start.
    count = FRAMES+WARMUP if timing else 120
    check(doc["frameCount"] >= count+64, "Private fixed pre-roll lower bound was not honored")
    summary["preRollFrames"] = doc["frameCount"]-count
    summary["finalNativeBoundToCSV"] = summary["missingTailFrames"] == 0
    d = doc["renderDiagnostics"]
    check(d["diffuseGICompleted"] and d["diffuseGIFrameSequence"] == last and d["pointLightsEnabled"]
          and d["diffuseGIEnvironmentHistoryFrameSequence"] == d["diffuseGIHistoryFrameSequence"] == last
          and d["diffuseGIEnvironmentHistoryCommitted"] and d["diffuseGIHistoryCommitted"]
          and d["diffuseGIEnvironmentHistorySampled"]
          and d["pointLightCount"] == 2 and d["pointLightTruncated"] == d["diffuseGIInvalidSamples"] == 0
          and 0 < d["pointLightVisible"] <= d["pointLightRays"] <= d["diffuseGIRays"]
          and 0 < d["diffuseGIHits"] <= d["diffuseGIRays"], "Missing final native transport evidence")
    if summary["finalNativeBoundToCSV"]:
        check_report(rows[-1], d)
    item.update(cacheMode=arm, cache=summary, finalNative={k:d[k] for k in
                ("diffuseGIRays","diffuseGIHits","pointLightVisible","pointLightRays","pointLightTruncated")})
    return rows


def contrast(a, b, arm):
    """Compare matching ticks only. Never replace a missing readback with a zero."""
    check(arm in ("fill","reuse") and a and b, "Empty transport comparison")
    n = min(len(a),len(b))
    check(all((x["tick"],x["seed"]) == (y["tick"],y["seed"]) for x,y in zip(a,b)),
          "Mismatched simulation schedule")
    metrics = {}
    strict = True
    keys = (*TRANSPORT, "eligible") if a[0]["mode"] == ARMS.index("fill") else TRANSPORT
    for key in keys:
        values = [y[key]-x[key] for x,y in zip(a,b)]
        largest = max(map(abs,values))
        relative = max(abs(v)/max(1,x[key]) for v,x in zip(values,a))
        metrics[key] = dict(source=sum(x[key] for x in a[:n]), candidate=sum(y[key] for y in b[:n]),
                            totalDelta=sum(values), maxAbsoluteDelta=largest, maxRelativeDelta=relative,
                            changedTicks=sum(int(v != 0) for v in values))
        if arm == "fill" or key in ("visible","truncated","eligible"):
            check(relative <= THRESHOLDS["counterRelativeTolerance"], f"Unexpected {arm} drift in {key}: {metrics[key]}")
            strict &= largest == 0
    return dict(comparedTicks=n, firstTick=a[0]["tick"], lastTick=a[n-1]["tick"],
                strictCounters=strict, counters=metrics, raysSaved=-metrics["rays"]["totalDelta"])


def final_comparison(a, b, arm):
    keys = ("pointLightRays","pointLightVisible","pointLightTruncated")
    if arm == "fill":
        keys += ("diffuseGIRays","diffuseGIHits")
    shifts = {k:b["finalNative"][k]-a["finalNative"][k] for k in keys}
    check(all(abs(v) <= THRESHOLDS["counterRelativeTolerance"]*a["finalNative"][k] for k,v in shifts.items()),
          f"Unexpected final {arm} work delta: {shifts}")
    return dict(delta=shifts, exact=not any(shifts.values()))


def activity(reference, cached, mode):
    check(len(reference) == len(cached) == 120 and mode in MODES, "Expected a full light trajectory")
    # Half-open simulation ticks. The final jump sample is itself the
    # movement. An image with no successful lookups is inconclusive.
    spans = {"jump":[("jump",119,120)], "sweep":[("motion",60,100),("settled",100,120)],
             "settle":[("motion",20,60),("settled",60,120)]}.get(mode,[("stationary",0,120)])
    output = {}
    for label, start, end in spans:
        rows = cached[start:end]
        used = sum(r["hits"] for r in rows)
        saved = sum(r["rays"] for r in reference[start:end])-sum(r["rays"] for r in rows)
        output[label] = dict(first=start, last=end-1, hits=used, raysSaved=saved,
                             noTable=sum(not r["prior"] for r in rows),
                             framesWithHits=sum(r["hits"]>0 for r in rows), active=bool(used and saved>0))
    return output


def quality(root, backend, seed, index, controls, evidence):
    images, records, series = {}, {}, {}
    for arm in ARMS if index%2 == 0 else ARMS[::-1]:
        images[arm], records[arm], series[arm] = {}, {}, {}
        for mode in ("both",) if arm == "fill" else MODES:
            with policy(arm):
                record, image = captured(root, arm, seed, mode, mode, controls, evidence,
                                         layers=True, backend=backend, samples=4, shared=True)
            item = evidence[-1]
            series[arm][mode] = telemetry(root,item,arm,record["frame"],seed)
            images[arm][mode] = image
            records[arm][mode] = item
    source, reuse = images["source"], images["reuse"]
    reference = source["moved"]
    roi = np.abs(source["both"][:,2].astype(np.int16)-reference[:,2]) >= THRESHOLDS["changedBlueThreshold8Bit"]
    check(roi.any() and not roi.all(), "Missing source light-change region")
    comparisons = {}
    for arm in ("fill","reuse"):
        comparisons[arm] = {}
        for mode, r in records[arm].items():
            original = records["source"][mode]
            check(all(original[k] == r[k] for k in ("sceneRevision","lights","historySampled","historyCommitted",
                                                    "environmentSampled","environmentCommitted","motionUpdates")),
                  "Changed scene, lights or history controls")
            row = contrast(series["source"][mode],series[arm][mode],arm)
            if arm == "reuse":
                row["activity"] = activity(series["source"][mode],series[arm][mode],mode)
            row["final"] = final_comparison(original,r,arm)
            comparisons[arm][mode] = row
    fill = delta(images["fill"]["both"],source["both"])
    comparisons["reuseVsFill"] = {"both":contrast(series["fill"]["both"],series["reuse"]["both"],"reuse")}
    comparisons["reuseVsFill"]["both"]["final"] = final_comparison(records["fill"]["both"],
                                                                  records["reuse"]["both"],"reuse")
    fill["pixelExact"] = fill["pixels"] == 0
    fill["fileExact"] = records["fill"]["both"]["files"]["frame.ppm"] == records["source"]["both"]["files"]["frame.ppm"]
    check(fill["fileExact"] == fill["pixelExact"], "Inconsistent fill image evidence")
    details = {m:static_detail(source[m],reuse[m]) for m in MODES}
    scores = {arm:{m:dict(full=delta(x,reference), changed=delta(x[roi],reference[roi]),
                          rest=delta(x[~roi],reference[~roi])) for m,x in images[arm].items()}
              for arm in ("source","reuse")}
    sweep = {arm:static_detail(reference,images[arm]["sweep"]) for arm in scores}

    def blue(arm, mode, region="full"):
        return scores[arm][mode][region]["mae"][2]

    early = blue("reuse","sweep")
    late = blue("reuse","settle")
    lo,hi = THRESHOLDS["staticHighContrastGradientRatio"]
    gates = dict(static=all(detail_pass(details[m]) for m in ("both","moved")),
                 immediate=blue("reuse","jump","changed") < blue("reuse","both","changed"),
                 recovered20=early < min(blue(arm,"both") for arm in scores) and
                             early <= blue("source","sweep")+THRESHOLDS["lateBlueMaeSlack8Bit"],
                 recovered60=late < early and late <= blue("source","settle")+THRESHOLDS["lateBlueMaeSlack8Bit"],
                 sweepDetail=sweep["reuse"]["highContrastLumaMae"] <=
                    sweep["source"]["highContrastLumaMae"]+THRESHOLDS["highContrastMaeSlack8Bit"] and
                    lo <= sweep["reuse"]["highContrastGradientRatio"] <= hi)
    strict = all(r["strictCounters"] and r["final"]["exact"] for group in comparisons.values() for r in group.values())
    print(seed, "G5 visual", gates, "exact source-fill pixels", fill["pixelExact"], "strict work", strict, flush=True)
    return dict(seed=seed, changedPixels=int(roi.sum()), fillControl=fill, vsSource=details,
                response=scores, sweepVsMoved=sweep, visualGates=gates, transport=comparisons, strictCounters=strict,
                blue20Difference=early-blue("source","sweep"), blue60Difference=late-blue("source","settle"))


def benchmark(root, backend, timing):
    scheduled = (*ARMS,*ARMS[::-1])
    traces = []
    for i, arm in enumerate(scheduled):
        folder = root/f"time-{i}-{arm}"
        with policy(arm):
            item, work = run(root/"baseline",folder,backend=backend,lights=True,layers=True,samples=4)
        item.update(directory=folder.name, mode=arm)
        timing.append(item)
        frames = json.loads((folder/"frames.json").read_bytes())["rows"]
        last = frames[-1]["sourceFrameSequence"]
        selected = telemetry(root,item,arm,last,2603,timing=True)
        for row in frames:
            check(row["sourceFrameSequence"] == last-FRAMES-WARMUP+row["tick"] and
                  row["submission"] == dict(selectedTier="Direct",executedTier="Direct",tierFallbackReason="None",
                     directOpaqueDraws=row["work"]["opaqueDraws"],indirectOpaqueBatches=0,indirectSourcePackets=0),
                  "Unbound benchmark tick or submission")
        traces.append(selected[WARMUP:])
        if not i:
            base = work
        check(item["controls"] == timing[0]["controls"] and item["adapter"] == timing[0]["adapter"] and
              all(x[k] == y[k] for x,y in zip(work,base,strict=True) for k in PERF_FIELDS),
              "Timing workload, device or metadata changed")
        item["memoryWorkDifferences"] = {k:sum(x[k]!=y[k] for x,y in zip(work,base,strict=True))
                                         for k in ("gpuSceneAllocationBytes","gpuSceneUploadBytes")}
    pairs = []
    for s,f,r in ((0,1,2),(5,4,3)):
        row = dict(order="forward" if s == 0 else "reverse")
        for a,b,label in ((s,f,"fillVsSource"), (s,r,"reuseVsSource"), (f,r,"reuseVsFill")):
            left,right = timing[a],timing[b]
            delta_timing = {k:right[k]-left[k] for k in ("fps","meanGpuMs","gpuP95","presentP95","peakLocalBytes")}
            counts = contrast(traces[a],traces[b],right["mode"])
            row[label] = dict(before=left["directory"], after=right["directory"], delta=delta_timing,
                              counts=counts, final=final_comparison(left,right,right["mode"]))
        pairs.append(row)
    return pairs


def main(tag, host, backend, pilot):
    from package_cache import ROOT, HOME, stage, verify

    check(Path.cwd().resolve() == ROOT and HOME.resolve() == HOME and tag != host and
          all(re.fullmatch("[a-z][a-z0-9-]{0,30}",s) for s in (tag,host)), "Use fresh checkout-local G5 tags")
    root, built = HOME/tag, HOME/host
    root.mkdir()
    tools = {str(p.relative_to(ROOT)):sha(p) for p in (*HERE.glob("*.py"), *HERE.parent.glob("*.py"))}
    controls, records, scores, timing = {}, [], [], []
    report = dict(schema="RVX.G5.WorldCacheComparison.v1", status="invalid", qualified=False, pilot=pilot,
                  backend=backend, host=host, tools=tools, controls=controls, evidence=records, quality=scores,
                  timing=timing, thresholds=THRESHOLDS, cacheColumns=COLUMNS, modes=ARMS,
                  comparison="One private executable and shader package, 2560x1440, layered 4 spp, manual EV100 1.",
                  visualScope="8-bit history display after TAA. Shared source moved endpoint and source blue ROI.",
                  timingScope="Static both lights. All 180 measured intervals after 60 warmup frames, including instrumentation.",
                  readbackScope="Cache counts use only matched completed prefixes. ns is a host timestamp, not GPU time.",
                  overflowScope="Hot-cell refusals are separate from invalid samples.",
                  framesPerTimingRun=FRAMES, minimumMeasuredReadbacks=MIN_MEASURED)
    try:
        pins = stage(root,built,backend)
        path = root/"cache-inputs.json"
        write(path,pins)
        report["inputs"] = sha(path)
        verify(root,built,pins)
        for index,seed in enumerate(SEEDS[:1] if pilot else SEEDS):
            scores.append(quality(root,backend,seed,index,controls,records))
        verify(root,built,pins)
        pairs = benchmark(root,backend,timing)
        report["pairs"] = pairs
        verify(root,built,pins)
        check(sha(path)==report["inputs"] and all(sha(ROOT/k)==v for k,v in tools.items()),
              "Changed measurement code or staged input manifest")
        for item in (*records,*timing):
            check(all(sha(root/item["directory"]/name)==v for name,v in item["files"].items()), "Output drift")
        visual = all(all(x["visualGates"].values()) for x in scores)
        fill_exact = all(x["fillControl"]["pixelExact"] for x in scores)
        strict = all(x["strictCounters"] for x in scores) and all(
            pair[k]["counts"]["strictCounters"] and pair[k]["final"]["exact"]
            for pair in pairs for k in ("fillVsSource","reuseVsSource","reuseVsFill"))
        coverage = all(span["active"] for x in scores for row in x["transport"]["reuse"].values()
                       for span in row["activity"].values())
        reused = all(x["cache"]["measured"]["totals"]["hits"] > 0 for x in timing if x["mode"] == "reuse") and all(
            pair["reuseVsSource"]["counts"]["raysSaved"] > 0 for pair in pairs)
        faster = all(p["reuseVsSource"]["delta"]["meanGpuMs"] < 0 and p["reuseVsSource"]["delta"]["fps"] > 0
                     for p in pairs)
        report.update(status="pilot-measured" if pilot else "measured", visual=visual, fillPixelsExact=fill_exact,
                      strictCounters=strict, bothTimingRunsUsedCache=reused, fasterBothOrders=faster,
                      allQualityWindowsUsedCache=coverage,
                      qualified=not pilot and visual and coverage and fill_exact and strict and reused and faster)
        print(report["status"], "visual", visual, "strict", strict, "qualified", report["qualified"], flush=True)
    except Exception as error:
        report["error"] = f"{type(error).__name__}: {error}"
        raise
    finally:
        write(root/"result.json",report)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--host",required=True)
    parser.add_argument("--backend",required=True,choices=("dx12","vulkan"))
    parser.add_argument("--pilot",action="store_true")
    main(**vars(parser.parse_args()))
