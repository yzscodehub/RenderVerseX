"""Re-audit every same-density pairing across two explicit Gorge sampling reports."""
import argparse
from itertools import combinations
import json
from pathlib import Path
import re

import numpy as np

import gorge_sampling as audit
from gorge_viewer import read_report
from matrix import checked_bytes, expect, parse, require, uint
import scene_transport as scene


GROUPS = {"full":("full","alpha","compare"), "shared":("shared","both","compare-shared")}
ROUNDS = ("first","second")
TRANSPORT = ("rays","hits","reflectedRays")
PLAN = ("tracedReceivers","sharedReceivers")
IDENTITY = ("frameSequence","temporalEpoch","cameraIdentity","sourceSceneRevision","configurationRevision",
            "surfaceGeneration","sceneRuntimeId","drawPlanHash","executedObjectIdHash","transparentOrderHash")
THRESHOLDS = (0,16,32)
POPCOUNT = np.array([i.bit_count() for i in range(256)],dtype=np.uint8)


def differences(first, second):
    """Retain both observed values. Never subtract IDs or treat boolean flags as counts."""
    require(first.keys() == second.keys(), "Different evidence fields")
    return {key:[first[key],second[key]] for key in first if type(first[key]) is not type(second[key])
            or first[key] != second[key]}


def deltas(first, second, keys):
    return {k:uint(second,k)-uint(first,k) for k in keys}


def box(mask):
    y = np.flatnonzero(mask.any(axis=1))
    if not y.size:
        return None
    x = np.flatnonzero(mask.any(axis=0))
    return list(map(int,(x[0],y[0],x[-1]-x[0]+1,y[-1]-y[0]+1)))


def spatial(a, b):
    """Symmetric max-channel display differences. Keep just three packed masks for the next tick."""
    require(a.dtype == b.dtype == np.uint8 and a.ndim == 3 and a.shape == b.shape and
            a.shape[2] == 3 and a.size > 0, "Expected matching RGB8 frames")
    peak = np.zeros(a.shape[:2],np.uint8)
    total = 0
    if a is not b:
        for i in range(3):
            x,y = a[:,:,i],b[:,:,i]
            channel = np.maximum(x,y)-np.minimum(x,y)
            total += int(channel.sum())
            np.maximum(peak,channel,out=peak)
    # Bound the size of bincount's temporary integer array.
    hist = np.zeros(256,np.int64)
    for start in range(0,len(peak),128):
        hist += np.bincount(peak[start:start+128].ravel(),minlength=256)
    nonzero = np.flatnonzero(hist)
    largest = int(nonzero[-1])
    cumulative = hist.cumsum()
    def percentile(q):
        return int(np.searchsorted(cumulative,int(np.ceil(q*peak.size))))
    stats = dict(pixelCount=int(peak.size),differentPixels=int(peak.size-hist[0]),
                 meanAbsoluteChannelError=total/a.size,maxChannel=largest,
                 histogram={str(k):int(hist[k]) for k in nonzero},
                 p95=percentile(.95),p99=percentile(.99),p999=percentile(.999),peakXY=None,regions={})
    if largest:
        y,x = divmod(int(peak.argmax()),peak.shape[1])
        stats["peakXY"] = [x,y]
    masks = {}
    for limit in THRESHOLDS:
        key = f"over{limit}"
        n = int(peak.size-cumulative[limit])
        mask = peak > limit if n else None
        stats["regions"][key] = dict(pixels=n,box=box(mask) if n else None)
        masks[key] = np.packbits(mask) if n else None
    return stats, masks


def overlap(previous, current):
    result = {}
    for key,(count,bits) in current.items():
        prior,older = previous[key]
        common = 0 if not count or not prior else int(POPCOUNT[older & bits].sum())
        union = prior+count-common
        result[key] = dict(previousPixels=prior,currentPixels=count,samePixel=common,
                           added=count-common,removed=prior-common,iou=common/union if union else None)
    return result


def counters(row):
    gi, stats = row["diffuseGI"],row["sceneGI"]
    return {**{k:gi[k] for k in TRANSPORT},**{k:stats[k] for k in scene.WORK},
            **{k:stats["sampling"][k] for k in PLAN}}


def identity(row):
    return dict(**{k:row[k] for k in IDENTITY},exposureStateContentHash=row["diffuseGI"]["exposureStateContentHash"],
                lightContentKey=row["sceneGI"]["lightContentKey"])


def compare_row(x, y, rgb, inputs):
    a,b = x["sceneGI"]["sampling"],y["sceneGI"]["sampling"]
    transport = counters(x)
    delta = deltas(transport,counters(y),transport)
    candidate = deltas(a,b,audit.CANDIDATES)
    work = audit.matched_frame(x,y)
    checks = dict(matchedInputs=not inputs and not work,
                  auditedMasks=a["maskCandidates"]>0 and b["maskCandidates"]>0,
                  fastCandidates=all(not s["flags"] & 1 or s["fastMaskCandidates"]>0 for s in (a,b)),
                  rgb8Exact=rgb["differentPixels"]==0,transportExact=not any(delta.values()))
    return dict(tick=x["tick"],imageSha256=[x["imageSha256"],y["imageSha256"]],rgb8=rgb,
                transportDelta=delta,candidateDelta=candidate,workDifferences=work,
                workValues=differences({k:x[k] for k in audit.RASTER},{k:y[k] for k in audit.RASTER}),
                identityDifferences=differences(identity(x),identity(y)),
                checks=checks,passed=all(checks.values()))


def classify(rows, key):
    classes = {}
    for label,row in rows.items():
        classes.setdefault(key(row),[]).append(label)
    return list(classes.values())


def density_group(arms, reports):
    """Process six captures one tick at a time. Identical digests share one decoded buffer."""
    runs = {f"{which}/{arm}":reports[which]["observations"][arm] for which in ROUNDS for arm in arms}
    pairs = {}
    for left,right in combinations(runs,2):
        a,b = runs[left],runs[right]
        cross = left.split("/")[0] != right.split("/")[0]
        same = left.split("/")[1] == right.split("/")[1]
        pairs[left,right] = dict(left=left,right=right,kind="repeat" if same else "cross" if cross else "within",
            inputDifferences=audit.matched_inputs(a,b),finalWorkDifferences=differences(a["finalRasterWork"],b["finalRasterWork"]),
            endpointCountDifferences=differences(a["endpointCounts"],b["endpointCounts"]),
            frameIdentityDifferences=differences(a["finalFrameIdentity"],b["finalFrameIdentity"]),
            viewIdentityDifferences=differences(a["finalViewIdentity"],b["finalViewIdentity"]),frames=[])
    previous, partitions = {}, []
    for index,tick in enumerate(audit.TICKS):
        rows = {label:run["frames"][index] for label,run in runs.items()}
        images, cache, current = {}, {}, {}
        for label,row in rows.items():
            expect(row,tick=tick)
            pin = row["imageSha256"]
            if pin not in images:
                images[pin] = audit.read_rgb(runs[label],row)
        partitions.append(dict(tick=tick,imageGroups=classify(rows,lambda row:row["imageSha256"]),
                               transportGroups=classify(rows,lambda row:tuple(counters(row).values()))))
        ranges = {k:int(v.max())-int(v.min()) for k,v in images.items()}
        for labels,pair in pairs.items():
            x,y = (rows[k] for k in labels)
            keys = tuple(sorted((x["imageSha256"],y["imageSha256"])))
            if keys not in cache:
                cache[keys] = spatial(images[keys[0]],images[keys[1]])
            rgb,bits = cache[keys]
            measured = compare_row(x,y,rgb,pair["inputDifferences"])
            measured["checks"]["nonEmptyReadbacks"] = min(ranges[k] for k in keys) > 16
            measured["passed"] = all(measured["checks"].values())
            if rgb["peakXY"] is not None:
                u,v = rgb["peakXY"]
                measured["peakRGB"] = [images[row["imageSha256"]][v,u].tolist() for row in (x,y)]
            current[labels] = {k:(rgb["regions"][k]["pixels"],packed) for k,packed in bits.items()}
            if index:
                measured["adjacentOverlap"] = overlap(previous[labels],current[labels])
            pair["frames"].append(measured)
        previous = current
    for pair in pairs.values():
        frames = pair["frames"]
        pair["failedTicks"] = [f["tick"] for f in frames if not f["passed"]]
        pair["imageDriftTicks"] = [f["tick"] for f in frames if not f["checks"]["rgb8Exact"]]
        pair["transportDriftTicks"] = [f["tick"] for f in frames if not f["checks"]["transportExact"]]
        pair["candidateDriftTicks"] = [f["tick"] for f in frames if any(f["candidateDelta"].values())]
        pair["firstDivergenceTick"] = next(iter(pair["failedTicks"]),None)
        pair["strictPassed"] = not pair["failedTicks"]
    return dict(partitions=partitions,pairs=list(pairs.values()))


def verify_optical(doc):
    """Retain the registered density verdict and check its original, unrounded criteria."""
    expected = set(audit.EXACT+audit.DENSITY)
    require(len(doc["comparisons"]) == len(expected), "Missing original comparisons")
    for pair in doc["comparisons"]:
        key = pair["reference"],pair["trial"]
        require(key in expected, "Duplicate or unknown original pair")
        expected.remove(key)
        same = key in audit.EXACT
        expect(pair,sameDensity=same)
        for tick,frame in zip(audit.TICKS,pair["frames"],strict=True):
            checks = frame["checks"]
            names = {"matchedInputs","nonEmptyReadbacks","auditedMasks","fastCandidates"}
            names.update(("rgb8Exact","transportExact") if same else ("quality","shared","fewerTraced","fewerRays"))
            require(set(checks) == names and all(type(v) is bool for v in checks.values()), "Invalid original checks")
            if not same:
                error = frame["error"]
                gates = {k:error["values"][k] <= limit for k,limit in audit.LIMITS.items()}
                expect(error,gates=gates,passed=all(gates.values()))
                expect(checks,quality=error["passed"])
            expect(frame,tick=tick,passed=all(checks.values()))
        expect(pair,passed=all(f["passed"] for f in pair["frames"]))
    passed = all(pair["passed"] for pair in doc["comparisons"])
    expect(doc,passed=passed,qualityPassed=passed)


def replay(prefix, api, ledger, feature, product, pins):
    doc = read_report(prefix,api,feature,pins)
    expect(doc,product=product)
    verify_optical(doc)
    for arm,run in doc["selection"].items():
        # Re-open exactly the selected receipt, including an explicitly registered -rN override.
        observed = audit.capture(run,api,arm,ledger,product)
        observed["passes"] = {str(k):v for k,v in observed["passes"].items()}
        require(observed == doc["observations"][arm], "Changed optical observation "+run)
        sample = parse(checked_bytes(scene.CAPTURES/run/(audit.STEM+".json"),observed["reportSha256"]))
        d = sample["renderDiagnostics"]
        endpoint = {k:uint(d,k) for k in d if k.endswith("Count") and
                    k.startswith(("opaqueInstancing","drawPacket","gpuScene","scene"))}
        require({"opaqueInstancingExecutedPacketCount","drawPacketBuildCount","gpuScenePublishedObjectCount"}
                <= endpoint.keys(), "Missing endpoint counters")
        observed["endpointCounts"] = endpoint
        doc["observations"][arm] = observed
    return doc


def verify_original_pairs(reports, pairs):
    measured = {(p["left"],p["right"]):p for p in pairs}
    for which,doc in reports.items():
        for source in doc["comparisons"]:
            if not source["sameDensity"]:
                continue
            pair = measured[which+"/"+source["reference"],which+"/"+source["trial"]]
            expect(source,passed=pair["strictPassed"],inputDifferences=pair["inputDifferences"])
            for frame,actual in zip(source["frames"],pair["frames"],strict=True):
                changes = actual["transportDelta"]
                expect(frame,tick=actual["tick"],checks=actual["checks"],passed=actual["passed"],
                       candidateDelta=actual["candidateDelta"],workDifferences=actual["workDifferences"],
                       rayDelta=changes["rays"],hitDelta=changes["hits"],
                       counterDifferences=[k for k,v in changes.items() if v],
                       differentPixels=actual["rgb8"]["differentPixels"])


def summarize(reports, groups):
    pairs = [pair for group in groups.values() for pair in group["pairs"]]
    require(len(pairs) == 30, "Incomplete repetition matrix")
    verify_original_pairs(reports,pairs)
    repeats = {p["left"].split("/")[1]:p for p in pairs if p["kind"] == "repeat"}
    require(set(repeats) == set(audit.ARMS), "Missing arm repetition")
    keys = ("strictPassed","firstDivergenceTick","failedTicks","imageDriftTicks","transportDriftTicks","candidateDriftTicks")
    same_arm = all(p["strictPassed"] for p in repeats.values())
    original = {which:doc["passed"] for which,doc in reports.items()}
    all_pairs = all(p["strictPassed"] for p in pairs)
    return dict(originalPassed=original,originalStrictPassed=all(original.values()),
                repeatability={arm:{k:p[k] for k in keys} for arm,p in repeats.items()},
                sameArmRepeatable=same_arm,allSameDensityPairsPassed=all_pairs,
                strictPassed=all(original.values()) and all_pairs)


def collect(result):
    ledger = parse(checked_bytes(scene.ROOT/"feature_list.json"))
    feature, = (f for f in ledger["features"] if f["id"] == "gfx-24")
    product = result["product"] = audit.product()
    reports = result["reports"]
    for which in ROUNDS:
        reports[which] = replay(result[which],result["backend"],ledger,feature,product,result["pins"])
    runs = [r for doc in reports.values() for r in doc["observations"].values()]
    require(len({r["run"] for r in runs}) == 12, "A run cannot stand in for its own repeat")
    for row in runs[1:]:
        expect(row,**{k:runs[0][k] for k in ("sourceCommit","shaderInventorySha256","shaderFixtureSha256","assets")})
    groups = result["groups"]
    for name,arms in GROUPS.items():
        groups[name] = density_group(arms,reports)
    result.update(summarize(reports,groups))
    require(audit.product() == product,"Changed executable, manifest or catalog")
    result["evidenceComplete"] = True


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--first",required=True)
    parser.add_argument("--second",required=True)
    parser.add_argument("--backend",required=True,choices=scene.APIS)
    parser.add_argument("--output",required=True,type=Path)
    args = parser.parse_args()
    require(args.first != args.second and all(re.fullmatch("[A-Za-z0-9][A-Za-z0-9-]*",p)
            for p in (args.first,args.second)), "Two distinct optical prefixes required")
    result = dict(schema="RVX.GorgeSamplingRepetition.v1",backend=args.backend,first=args.first,second=args.second,
                  evidenceComplete=False,strictPassed=False,reports={},groups={},pins={},errors=[],
                  scope="A successful diagnostic exit means complete evidence only. strictPassed requires both original "
                        "optical verdicts and every same-density pair. Repetition uses the same exact RGB8, work proxy "
                        "and transport tests. Candidate counts may differ. Deltas are right minus left. Scene revisions, "
                        "draw identities and frame sequences are local to each process. Endpoint counts are observed "
                        "at tick 900 only and can include startup. Boxes use top-left x,y,width,height. Histograms and "
                        "nearest-rank percentiles use the largest absolute channel per pixel. Overlap counts the same "
                        "screen coordinates on consecutive ticks. No matrix, depth, motion attachment equality, "
                        "surface correspondence, timing, long-term stability or cause is inferred.")
    with args.output.open("x",encoding="utf8") as out:
        try:
            collect(result)
        except Exception as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
            raise
        finally:
            json.dump(result,out,allow_nan=False,indent=2)
            out.write("\n")
    print("Verified both windows. Original verdicts",result["originalPassed"],"strict",result["strictPassed"])
    for arm,summary in result["repeatability"].items():
        print(arm,"image drift",summary["imageDriftTicks"],"transport drift",summary["transportDriftTicks"])


if __name__ == "__main__":
    main()
