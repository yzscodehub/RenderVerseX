"""Generate a self-contained Chinese lab notebook from pinned local measurements."""
import base64
import csv
import io
import json
from pathlib import Path

import numpy as np
from PIL import Image

from hierarchy import DTYPE
from pack import HEADER
from stage import ROOT, digest

BUILD = ROOT/"build"
HERE = Path(__file__).resolve().parent
OUT = ROOT/"build/VirtualGeometryGI.html"


def read(path):
    return json.loads((BUILD/path).read_bytes())


def thumb(path, expected):
    image = BUILD/path
    if digest(image) != expected:
        raise ValueError(f"Image drift: {path}")
    with Image.open(image) as frame:
        if frame.size != (2560, 1440):
            raise ValueError("Unexpected control size")
        frame.thumbnail((1120, 630), Image.Resampling.LANCZOS)
        content = io.BytesIO()
        frame.save(content, format="WEBP", quality=92, method=6)
    return "data:image/webp;base64,"+base64.b64encode(content.getvalue()).decode("ascii")


def relief(tag):
    """Reconstruct view-space slopes from the actual 2K Vulkan readback."""
    folder = BUILD/"VG"/tag
    path = folder/"out/331.d32"
    row = json.loads((folder/"result.json").read_bytes())
    if digest(path) != row["depths"]["331"]["depth"]:
        raise ValueError("D32 readback changed")
    depth = np.flipud(np.fromfile(path, dtype="<f4").reshape(1440, 2560)).astype(float)
    z = 500 / (5000 - depth*4999.9)
    focal = 720/np.tan(np.deg2rad(30))
    def slope(axis):
        a, b = np.roll(z, -1, axis)-z, z-np.roll(z, 1, axis)
        return np.where(abs(a) < abs(b), a, b)*focal/z
    u, v = slope(1), slope(0)
    w = 1-u*((np.arange(2560)+.5-1280)/focal)-v*((np.arange(1440)[:, None]+.5-720)/focal)
    norm = np.sqrt(u*u+v*v+w*w)
    light = np.clip((-.35*u-.67*v+.645*w)/np.maximum(norm, 1.e-8), 0., 1.)
    lit = (.18+.8*light)*np.clip(1.-z/160., .55, 1.)
    rgb = np.array([28,58,67])+lit[:, :, None]*np.array([220,182,146])
    rgb[depth >= 1] = [20,37,43]
    image = Image.fromarray(rgb.clip(0,255).astype("uint8"))
    image.thumbnail((864,486), Image.Resampling.LANCZOS)
    content = io.BytesIO()
    image.save(content, format="WEBP", quality=92)
    return "data:image/webp;base64,"+base64.b64encode(content.getvalue()).decode("ascii")


def transition(folder, observed, reference):
    def load(entry):
        path = BUILD/folder/entry["directory"]/"frame.ppm"
        if digest(path) != entry["files"]["frame.ppm"]:
            raise ValueError("GI image drift")
        with Image.open(path) as frame:
            if frame.size != (2560, 1440) or frame.mode != "RGB":
                raise ValueError("Wrong response image")
            return np.asarray(frame, dtype=np.int16)

    # Compute the blue residual before resizing. Use the same scale, origin
    # and display-domain reference for all six maps in a given backend.
    b = np.abs(load(observed)[:, :, 2]-load(reference)[:, :, 2])
    heat = np.minimum(b.astype(np.float32)/8, 1.)[:, :, None]
    colors = np.array([13, 32, 39]) + heat*np.array([241, 153, 58])
    image = Image.fromarray(colors.astype(np.uint8))
    image.thumbnail((960, 540), Image.Resampling.LANCZOS)
    stream = io.BytesIO()
    image.save(stream, "WEBP", quality=94)
    return dict(error="data:image/webp;base64,"+base64.b64encode(stream.getvalue()).decode("ascii"),
                color=thumb(f'{folder}/{observed["directory"]}/frame.ppm', observed["files"]["frame.ppm"]),
                blue=float(b.mean()))


def response_study(backend):
    folder = "G3/same-gi-"+backend
    report = read(folder+"/result.json")
    if (report["backend"] != backend or not report["passed"] or report["pilot"] or
            not read(folder+"/inputs.json")["sharedRoot"] or
            any(e["host"] != "baseline" for e in report["evidence"]) or
            len(report["rows"]) != 4 or len(report["evidence"]) != 46 or
            digest(BUILD/folder/"inputs.json") != report["inputs"]):
        raise ValueError("Only a complete matched GI study can populate this report")
    examples = {(e["arm"], e["tag"]):e for e in report["evidence"] if e["seed"] == 2603}
    reference = examples["baseline", "moved"]
    rows = []
    for row in report["rows"]:
        if not all(row["gates"].values()):
            raise ValueError("Failed GI response gate")
        scores = {mode:[row["scores"][arm][mode]["full"]["mae"][2] for arm in ("baseline","candidate")]
                  for mode in ("both","jump","sweep","settle")}
        rows.append(dict(seed=row["seed"], scores=scores))
    shots = {mode:[transition(folder, examples[arm, mode], reference) for arm in ("baseline", "candidate")]
             for mode in ("jump","sweep","settle")}
    for mode, images in shots.items():
        if [p["blue"] for p in images] != rows[0]["scores"][mode]:
            raise ValueError("Displayed error differs from the paired reference")
    return dict(rows=rows, shots=shots)


def timing(backend):
    name = "VG/timed-boot-"+backend
    report = read(name+"/result.json")
    if report["backend"] != backend or [r["order"] for r in report["runs"]] != ["direct-first", "stream-first"]:
        raise ValueError("Incorrect benchmark order or backend")
    series = []
    for row in report["runs"]:
        if digest(BUILD/name/row["order"]/"out/timing.csv") != row["timing"]:
            raise ValueError("Timing witness changed")
        series.append([[v["directMs"]["mean"], v["streamMs"]["mean"]]
                       for v in (row["intervals"][key] for key in ("measured", "overview", "near", "cut"))])
    return series


def gorge_capture(view):
    folder = "N0/cached-scene-"+view
    report = read(folder+"/result.json")
    if not report["passed"] or not all(r["color"] and r["velocity"] and all(r["csm"]) and
            not r["fallback"] and not any(a["pixels"] for a in r["attachments"].values())
            for r in report["comparisons"]):
        raise ValueError("Gorge identity or attachment drift")
    replay = report["arms"]["replay"]
    frame = replay["frames"][-1]
    draws = replay["evidence"][-1]["draws"]
    saved = sum(r["inputCount"]-r["submittedCount"] for r in draws)//3
    if saved != report["comparisons"][-1]["savedMainTriangles"] or frame["tick"] != 24:
        raise ValueError("Wrong Gorge counters or camera")
    photo = frame["image"]
    triangles = [sum(r[name] for r in draws if r["mesh"] == 211)//3
                 for name in ("inputCount", "submittedCount")]
    return dict(image=thumb(folder+"/replay/"+photo, replay["files"][photo]), saved=saved, triangles=triangles,
                changed=report["comparisons"][-1]["selectedNodes"], frames=len(report["comparisons"]))


def walk_windows():
    result = {}
    for name, location, end in (("early", "walk-colors", 900), ("late", "walk-colors", 1800),
                                ("fault", "walk-fault", 1800)):
        folder = "N0/"+location
        capture = read(folder+"/result.json")
        if not capture["passed"] or capture["pack"] != "walk-cross-pages":
            raise ValueError("Missing boundary proof")
        arm, = [r for r in capture["runs"] if r["tag"] == f"{end}-stream"]
        branch = folder+"/"+arm["tag"]+"/"
        rows = []
        for sample, telemetry in zip(arm["window"],arm["evidence"],strict=True):
            check, = [c for c in capture["comparisons"] if c["tick"]==sample["tick"]]
            meta = telemetry["telemetry"]
            original = sum(d["inputCount"] for d in telemetry["draws"] if d["mesh"]==211)//3
            image = sample["image"]
            if (not all(check[k] for k in ("colorExact","velocityExact","csmExact","drawIdentityExact")) or
                    any(check["pixelDifferences"].values()) or check["page"] != meta["requested"] or
                    sample["imageSha256"] != arm["files"][image] or original <= 0):
                raise ValueError("Incomplete walkthrough comparison")
            rows.append(dict(tick=sample["tick"], original=original, saved=check["savedMainTriangles"],
                             page=check["page"], resident=meta["resident"], nodes=check["selected"],
                             photo=thumb(branch+image,arm["files"][image])))
        if rows[-1]["page"] != rows[0]["page"]+1 or not rows[0]["saved"]:
            raise ValueError("Missed page change")
        if name=="fault":
            if arm["upload"]["rejectedPages"] != [62] or rows[-1]["resident"]!=-1 or rows[-1]["saved"]:
                raise ValueError("No verified fallback")
        elif not rows[-1]["saved"]:
            raise ValueError("A positive transition produced no reduction")
        result[name] = rows
    return result


def view_pressure():
    # The one recorded route is held fixed for all seven estimates. Store
    # real runs separately, as their delivery times need not match the model.
    report = read("N0/live-pressure-verified/result.json")
    if (not report["passed"] or len(report["rows"])!=2 or
            digest(BUILD/"N0/live-timing/result.json")!=report["sha256"]):
        raise ValueError("Pressure replay does not describe the recorded walk")
    points = report["rows"][0]["admission"]
    if [row["limit"] for row in points] != [4,8,12,16,24,32,38]:
        raise ValueError("Unsupported pressure frontier")
    measured = []
    for tag,budget in (("live-timing",38),("budget-live-timing",12)):
        d = read("N0/"+tag+"/result.json")
        if (not d["passed"] or d["kind"]!="timing" or d["measuredIntervals"]!=2049 or
                d.get("pageBudget",38)!=budget or [r["arm"] for r in d["runs"]]!=["source","stream","stream","source"]):
            raise ValueError("Incomplete ordinary view measurements")
        runs = [r["measuredStream"] for r in d["runs"] if r["arm"]=="stream"]
        measured.append(dict(limit=budget,reads=[r["pageReads"] for r in runs],
                             uploaded=[r["uploadedBytes"] for r in runs],saved=[r["savedMainTriangles"] for r in runs]))
    return dict(points=points,measured=measured)


def cache_response(backend):
    folder = "G5/g5-"+backend
    report = read(folder+"/result.json")
    residual = read("G5/g5-response-"+backend+"/result.json")
    if (report["status"] != "measured" or report["pilot"] or
            not report["allQualityWindowsUsedCache"] or not report["bothTimingRunsUsedCache"] or
            residual["measurement"] != digest(BUILD/folder/"result.json") or len(residual["cases"])!=4):
        raise ValueError("Missing matching grid activity or image evidence")
    def sample(arm,mode):
        match, = [r for r in report["evidence"] if
                  r["seed"]==2603 and r["mode"]==mode and r["cacheMode"]==arm]
        return match
    static = sample("source","moved")
    cached = sample("reuse","moved")
    modes = {}
    for phase in ("moved","sweep","settle"):
        image = sample("reuse",phase)
        pair = [transition(folder,image,endpoint) for endpoint in (static,cached)]
        modes[phase] = [dict(blue=r["blue"],heat=r["error"]) for r in pair]
        if phase != "moved":
            row, = [item for item in residual["cases"] if item["seed"]==2603]
            values = row["regions"]["full"][phase]
            if [s["blue"] for s in pair] != [values[k]["mae"] for k in ("reuseToDirect","reuseToReuse")]:
                raise ValueError("Endpoint errors differ from the independent pixel analysis")
    rows = []
    for key in ("source","fill","reuse"):
        timed = [r for r in report["timing"] if r["mode"]==key]
        if len(timed)!=2:
            raise ValueError("Missing grid timing order")
        rows.append(dict(mode=key,means=[t["meanGpuMs"] for t in timed],
                         fps=[t["fps"] for t in timed],
                         rays=[t["cache"]["measured"]["totals"]["rays"] /
                               t["cache"]["measured"]["count"] for t in timed]))
    return dict(modes=modes,rows=rows)


def light_trajectory(backend):
    folder = "G3/separate-"+backend
    report = read(folder+"/result.json")
    if (report["schema"]!="RVX.G3.SplitBudget.v1" or report["status"]!="measured" or
            report["backend"]!=backend or len(report["quality"])!=4 or len(report["pairs"])!=2 or
            [r["arm"] for r in report["timing"]]!=["coupled","split","split","coupled"]):
        raise ValueError("Incomplete independent budget study")
    def load(run):
        path = BUILD/folder/run["directory"]
        for name in ("frames.json","edge.csv","env-rays.csv","present.csv"):
            if digest(path/name)!=run["files"][name]:
                raise ValueError("The motion example changed after the paired comparison")
        def columns(name):
            with (path/name).open(encoding="ascii",newline="") as stream:
                table = [list(map(int,r)) for r in csv.reader(stream)]
            index = {row[0]:row for row in table}
            if len(index)!=len(table):
                raise ValueError("Duplicate frame readback")
            return index
        point,environment,present = columns("edge.csv"),columns("env-rays.csv"),columns("present.csv")
        rows = []
        for tick,row in enumerate(read(folder+"/"+run["directory"]+"/frames.json")["rows"],61):
            seq = row["sourceFrameSequence"]
            p,e,t = point[seq],environment[seq],present[seq]
            if (row["tick"]!=tick or t[1]+1!=tick or t[6]!=int(101<=tick<=140) or
                    p[4]-e[2]!=e[4] or not 0<=e[5]<=e[4]):
                raise ValueError("Unpaired light workload")
            rows.append(dict(tick=tick,sequence=seq,point=p[1],environment=e[1],rays=p[5],
                             primary=p[4],stops=e[5],gpu=row["gpu"]["terminalCriticalPathMs"],
                             present=row["presentIntervalNs"]/1.e6))
        if len(rows)!=180:
            raise ValueError("Incomplete light trajectory")
        return rows
    result = []
    for a,b,pair in ((0,1,0),(3,2,1)):
        left,right = (load(report["timing"][i]) for i in (a,b))
        entries = []
        for x,y,proof in zip(left,right,report["pairs"][pair]["transport"]["perTick"],strict=True):
            if (x["tick"]!=y["tick"] or proof["tick"]+1!=x["tick"] or
                    (proof["coupledFrame"],proof["splitFrame"])!=(x["sequence"],y["sequence"]) or
                    x["point"]!=y["point"] or x["point"]!=x["environment"] or
                    (x["rays"]-y["rays"])!=proof["raysSaved"] or y["stops"]!=proof["terminated"]):
                raise ValueError("Native ray and timing records disagree")
            entries.append([x["tick"],x["rays"],y["rays"],round(x["gpu"],4),round(y["gpu"],4),
                            y["point"],y["environment"],y["stops"]])
        if sum(r[5]!=r[6] for r in entries)!=103:
            raise ValueError("Wrong timing split interval")
        result.append(entries)
    return dict(rows=result,passed=sum(all(q["gates"]["split"].values()) for q in report["quality"]),
                exact=report["matchedWorkExact"])


def temporal_budget(backend):
    name = "adaptive-dx12" if backend=="dx12" else "adaptive-vk-repeat"
    table = []
    for mode,tag in (("global",name),("edge","edge-"+backend),("tiles","coverage-"+backend)):
        folder = "G3/"+tag
        doc = read(folder+"/result.json")
        if doc["status"]!="measured" or doc["backend"]!=backend or doc["pilot"] or len(doc["quality"])!=4:
            raise ValueError("Incomplete budget comparison")
        if mode=="tiles":
            proof = doc["coverageProof"]
            if (not doc["pairedTiles"] or not proof["passed"] or
                    proof["activeTicks"]!=1166 or proof["matchedPairs"]!=1022):
                raise ValueError("Unverified tiled coverage")
        for workload in ("static","sweep"):
            runs = [r for r in doc["timing"] if r["workload"]==workload and r["policy"]=="adaptive"]
            if len(runs)!=2 or any(len(r["phases"]["measured"])<2 for r in runs):
                raise ValueError("Missing budget timing pair")
            contrast = [q["vsFixed"][view]["highContrastLumaMae"] for q in doc["quality"]
                        for view in ("both","moved")]
            table.append(dict(mode=mode,workload=workload,fps=[r["fps"] for r in runs],
                              p95=[r["presentP95"] for r in runs],peak=max(contrast),
                              staticSeeds=sum(q["gates"]["static"] for q in doc["quality"]),
                              fast=doc["fast"][workload],qualified=doc["qualified"],
                              meanGpu=[r["meanGpuMs"] for r in runs],
                              pairs=doc["coverageProof"]["matchedPairs"] if mode=="tiles" else 0))
    return table


def budgets(backend):
    check = read("G3/same-budget-"+backend+"/result.json")
    if check["status"] != "measured" or check["pilot"] or len(check["quality"]) != 4:
        raise ValueError("Missing paired sample-budget data")
    rows = []
    for spp in (1, 2, 4):
        trials = [r for r in check["timing"] if r["spp"] == spp]
        if len(trials) != 2:
            raise ValueError("Insufficient timing pairs")
        error = [r["budgets"][str(spp)]["scores"]["sweep"]["full"]["mae"][2] for r in check["quality"]]
        rows.append(dict(spp=spp, fps=[r["fps"] for r in trials], p95=[r["presentP95"] for r in trials],
                         error=sum(error)/4, **check["eligibility"][str(spp)]))
    return rows


def visibility_study(backend):
    series = []
    labels = ("visibility","snap","calibrated","runnerup")
    for key in labels:
        study = read("VG/"+key+"-"+backend+"/result.json")
        if (study["status"]!="measured" or len(study["results"])!=8 or
                study["backend"]!=backend or (key!="visibility" and not study["referenceUnchanged"])):
            raise ValueError("Unmatched visibility precision stage")
        rows = study["results"]
        if any(r["audit"]["failures"]["depthDiff"] or r["audit"]["failures"]["idDiff"] for r in rows):
            raise ValueError("Mismatched visibility raster")
        counts = {k:sum(r["audit"]["groups"]["all"][k]["over"] for r in rows) for k in study["limits"]}
        series.append(dict(qualified=study["qualifiedFrames"],counts=counts))
    if not study["qualified"] or any(series[-1]["counts"].values()):
        raise ValueError("Missing the accepted correction")
    root = "VG/vis-blank-"+backend
    times = read(root+"/result.json")
    if not times["qualified"] or times["status"]!="measured" or times["backend"]!=backend:
        raise ValueError("Unqualified background timing")
    by_view = {}
    for view in ("hero","forest"):
        result = {}
        for mode in ("write","discard"):
            runs = [r for r in times["results"] if r["view"]==view and r["background"]==mode]
            for r in runs:
                if (not r["qualified"] or r["identityDrift"] or
                        digest(BUILD/root/r["directory"]/"out/timing.csv")!=r["files"]["out/timing.csv"]):
                    raise ValueError("Unbound visibility timing capture")
            groups = [order for r in runs for order in r["timing"]["orders"].values()]
            if len(groups)!=4 or any(group["count"]!=60 for group in groups):
                raise ValueError("Incomplete visibility timing distribution")
            result[mode] = {k:sum(g[k]["mean"] for g in groups)/4
                            for k in ("forward","id","resolve","idToResolve","delta")}
            result[mode]["faster"] = sum(g["faster"] for g in groups)
        r, = [r for r in rows if r["mode"]=="motion" and r["view"]==view]
        by_view[view] = dict(times=result,coverage=r["audit"]["covered"],micro=r["microPixelFraction"])
    cut = read(f"VG/clip-{backend}/result.json")
    patch = read(f"VG/repair-{backend}/result.json")
    if (cut["qualifiedFrames"] != 0 or not patch["qualified"] or patch["qualifiedFrames"] != 8 or
            len(patch["uncut"]) != 8 or any(r["repair"]["draws"] for r in patch["uncut"])):
        raise ValueError("Missing near-plane stress or no-work control")
    for before, after in zip(cut["results"], patch["results"], strict=True):
        if (before["correction"]["packed"] != after["correction"]["packed"] or
                before["files"]["view.bin"] != after["files"]["view.bin"] or
                any(after["correction"]["badByCode"]) or after["repair"]["draws"] != 1):
            raise ValueError("Mismatched repair or unidentified clipping error")
        if after["mode"] == "motion":
            by_view[after["view"]]["repair"] = dict(candidates=after["repair"]["candidates"],
                    clipped=after["correction"]["clipped"], failed=before["correction"]["badByCode"][3])
    return dict(precision=series,views=by_view)


def indoor_tour():
    doc = read("G3/inside-proof/result.json")
    if not doc["passed"] or doc["geometry"]["minimumMargin"] <= 0:
        raise ValueError("Missing camera clearance")
    frames = {}
    for api, rows in doc["runs"].items():
        for tick in (120, 360):
            names = [f"{arm}-tour-{tick}-{api}" for arm in ("ssr", "inside")]
            pair = []
            for name in names:
                row = rows[name]
                path = f"win_x64_release/RealScene/Captures/{name}/authored-living-room-deferred.ppm"
                pair.append(dict(img=thumb(path, row["imageSha256"]), hits=row["hits"], rays=row["rays"],
                                 spread=row["image"]["full"]["spread"]))
            frames[f"{api}-{tick}"] = pair
    return dict(geometry=doc["geometry"], frames=frames)


def proxy_capacity(api):
    before = read(f"VG/proxy16-{api}/result.json")
    fixed = read(f"VG/part-order-{api}/result.json")
    other = read(f"VG/proxy-holdout-{api}/result.json")
    if (not fixed["qualified"] or before["qualified"] or not other["holdout"] or
            any(doc["status"] != "measured" or doc["backend"] != api for doc in (before, fixed, other))):
        raise ValueError("Unexpected proxy control")
    frames = {}
    for run in (fixed, other):
        for entry in run["results"]:
            label = entry["label"]
            if not entry["sameHitBytes"] or any(entry.get("versusPartition32", {}).values()):
                raise ValueError("Changed segment or typed result")
            if label.endswith("-order16"):
                frames[label.split("-")[0]] = entry["versusSource"]["motionDifferences"]
    if len(frames) != 6:
        raise ValueError("Expected all six authored views")
    layouts = []
    for name in ("source32", "order32", "order16"):
        row, = [r for r in fixed["results"] if r["label"] == "hero-"+name]
        layouts.append(dict(geometry=row["geometry"]["geometryBytes"], total=row["trackedGeometryAndAS"],
                            blas=row["trace"]["uniqueBLAS"], draws=row["raster"]["draws"]))
    return dict(layouts=layouts, frames=frames,
                original=[r["versusSource"]["motionDifferences"] for r in before["results"]
                          if r["label"].endswith("-parts16")])


def reflection_frames(backend):
    folder = "G3/layer-ssr-"+backend
    study = read(folder+"/result.json")
    proof = read("G3/layer-signal/result.json")["studies"][backend]
    if (not study["passed"] or study["status"]!="measured" or len(study["evidence"])!=42 or
            study["backend"]!=backend or proof["study"]!=digest(BUILD/folder/"result.json")):
        raise ValueError("Missing layered reflection series")
    selection = {(r["mode"],r["arm"]):r for r in study["evidence"] if not r["repeat"] and r["seed"]==2603}
    first, = [r for r in study["rows"] if r["seed"]==2603]
    result = {}
    for phase in ("moved","jump","sweep","settle"):
        a,b = (selection[phase,k] for k in ("control","ssr"))
        if (not a["validated"] or not b["validated"] or a["trace"] or
                b["trace"]["frameSequence"]!=b["frame"] or b["trace"]["tracePassCount"]!=1 or
                b["trace"]["resolvePassCount"]!=1 or b["pointSampled"]!=(phase!="jump") or
                not b["environmentSampled"] or a["identity"]["sceneRevision"]!=b["identity"]["sceneRevision"]):
            raise ValueError("Wrong reflection history or presentation")
        display = first["ssrMinusControl"][phase]["display"]
        images = [thumb(f"{folder}/{item['directory']}/frame.ppm",item["files"]["frame.ppm"]) for item in (a,b)]
        result[phase] = dict(images=images,pixels=display["rgb"]["pixels"],luma=display["lumaMae"],
                             mips=b["trace"]["hiZMipCount"],frame=b["frame"])
    return dict(views=result,exact=proof["seriesCountersExact"],aboveRepeat=proof["aboveRepeat"],
                errors={k:[study["recoveryMeans"][a][k]["blueMae"] for a in ("control","ssr")]
                        for k in ("jump","sweep","settle")})


def support_study(backend):
    folder = "G3/"+("support-fresh-dx12" if backend=="dx12" else "support-vulkan")
    report = read(folder+"/result.json")
    if (report["schema"]!="RVX.G3.RaySupport.v1" or report["status"]!="measured" or
            report["backend"]!=backend or len(report["evidence"])!=60 or
            [r["arm"] for r in report["timing"]]!=["control","cull","cull","control"] or
            len(report["pairs"])!=2 or len(report["quality"])!=4):
        raise ValueError("Incomplete light support evidence")
    reference, = [r for r in report["quality"] if r["seed"]==2603]
    samples = {}
    for mode,case in reference["modes"].items():
        work = case["transport"]
        row = work["perTick"][-1]
        if not work["witnessed"] or len(work["perTick"])!=120 or row["tick"]!=119:
            raise ValueError("Unbound light support witness")
        samples[mode] = dict(control=row["controlRays"],cull=row["cullRays"],skipped=row["skipped"],
                             measured=row["witnessDebit"]["rays"],changed=case["vsControl"]["cull"]["pixels"])
    if set(samples)!={"both","moved","jump","sweep","settle"}:
        raise ValueError("Missing lighting controls")
    performance = []
    for group,(i,j) in zip(report["pairs"],((0,1),(3,2)),strict=True):
        a,b = (report["timing"][index] for index in (i,j))
        work = group["transport"]
        if (a["directory"]!=group["control"] or b["directory"]!=group["cull"] or
                work["frames"]!=180 or work["activeTicks"]!=103):
            raise ValueError("Mismatched timing order or activity")
        performance.append(dict(fps=[a["fps"],b["fps"]],p95=[a["presentP95"],b["presentP95"]],
                                rays=work["rayReductionFraction"],differences=len(work["debitMismatchTicks"])))
    return dict(samples=samples,performance=performance,qualified=report["qualified"],
                exact=sum(c["pixelsExact"] and c["transport"]["witnessDebitExact"] for item in report["quality"]
                          for c in item["modes"].values()))


def matching_surfaces(backend):
    folder = "VG/both-centers"
    report = read(folder+"/result.json")
    if not report["measured"] or report["schema"]!="RVX.CrossLevelIdentity.v2":
        raise ValueError("Missing double-sided surface evidence")
    group = report["backends"][backend]["changed"]
    source = folder+"/"+backend+"-changed.json"
    if digest(BUILD/source)!=group["evidence"]:
        raise ValueError("Changed per-pixel correspondence evidence")
    rows = read(source)
    if (len(rows)!=group["pixels"] or len(set(x["pixel"] for x in rows))!=len(rows) or
            sum(x["reason"]=="candidate" for x in rows)!=group["candidates"]):
        raise ValueError("Incomplete surface accounting")
    table = []
    for limit in (.05,.10,.25,.50,1.0,2.0):
        eligible = [x for x in rows if x["reason"] in ("candidate","textureShift") and
                    "reverseShiftPixels" in x and x["textureShift"]<=limit]
        table.append([limit,len(eligible),sum(x["sourceRemoved"] for x in eligible)])
    if table[2]!=[report["limits"]["uvTexels"],group["candidates"],group["mappedRemoved"]]:
        raise ValueError("Default correspondence limit disagrees with double-sided audit")
    return dict(table=table,pixels=len(rows),sameFace=group["sameSourceFace"],packed=group["samePacked"],
                both=group["bothCenters"],lost=group["removed"])


def zone_views(backend):
    base = "VG/strict-zones-"+backend
    study = read(base+"/result.json")
    archive = BUILD/"VG/linked-terrain"
    index = archive/"hierarchy.bin"
    layout = read("VG/linked-terrain/manifest.json")
    if (study["schema"] != "RVX.ZoneReturn.v1" or study["backend"] != backend or
            study["poolBytes"] != 66110208 or digest(archive/"manifest.json") != study["manifest"] or
            layout["groups"] != 15360 or digest(index) != layout["files"]["hierarchy.bin"]):
        raise ValueError("Unbound multi-zone study")
    bounds = np.fromfile(index, DTYPE, count=15360*4, offset=HEADER.size).reshape(-1,4)
    origins = bounds["lo"][:,0][:,(0,2)]/2
    if not np.array_equal(origins,origins.astype(int)) or len(np.unique(origins,axis=0)) != len(origins):
        raise ValueError("Non-unique or off-grid heightfield cells")
    visits = {str(t):{} for t in (1,61,81,101,150,210,255,305,331,420)}
    totals = {}
    for name in ("discard","retain","damaged"):
        arm = study["runs"][name]
        folder = BUILD/base/name
        record = read(base+"/"+name+"/result.json")
        feedback = folder/"out/feedback.bin"
        if (digest(folder/"result.json") != arm["sha256"] or digest(feedback) != record["feedback"] or
                digest(folder/"out/publications.csv") != arm["publications"] or
                record["totals"]["rejected"] != int(name == "damaged") or not arm["overwrites"]):
            raise ValueError("Unverified zone or slot data")
        rows = np.fromfile(feedback,np.uint8).reshape(420,15360,2)
        totals[name] = dict(upload=arm["totals"]["uploadedBytes"], rewrites=arm["overwrites"],
                            returned=arm["phases"]["return"]["published"])
        for tick, view in visits.items():
            wanted, selected = rows[int(tick)-1].T
            active = np.flatnonzero(wanted < 4)
            missing = wanted[active] != selected[active]
            cut = record["cuts"][int(tick)-1]
            if (not len(active) or len(active) != cut["visible"] or int(missing.sum()) != cut["fallback"] or
                    tick in arm["depth"] and digest(folder/"out"/(tick+".d32")) != arm["depth"][tick]):
                raise ValueError("Frame selection differs from the verified replay")
            cells = np.column_stack((origins[active],missing)).astype(int).tolist()
            if "cells" not in view:
                view["cells"] = [a[:2] for a in cells]
            if view["cells"] != [a[:2] for a in cells]:
                raise ValueError("Unequal visible workload")
            view[name] = dict(coarse=np.flatnonzero(missing).tolist(), triangles=cut["selectedTriangles"])
    return dict(views=visits, totals=totals)


def data():
    root = "G211/paired"
    lights = read(root+"/result.json")
    shots = {}
    for record in lights["records"]:
        if record["seed"] != 2603 or record["view"] != "history" or not record["mode"]:
            continue
        mode = record["mode"]
        shots[mode] = dict(image=thumb(f"{root}/2603-history-{mode}/frame.ppm", record["files"]["frame.ppm"]),
                           rays=record["emitted"], visible=record["visible"])
    frames = {}
    for name in ["overview", "near", "cut"]:
        folder = f"VG/current-range-{name}"
        row = read(folder+"/result.json")
        frames[name] = dict(image=thumb(folder+"/frame.ppm", row["files"]["frame.ppm"]), draws=row["opaqueDraws"])
    streams = {}
    for name in ("flat-final", "tiers-final", "hybrid-final", "announced-cut", "mismatch-cut", "announced-fault"):
        doc = read("VG/live-"+name+"/result.json")
        if len(doc["cuts"]) != 420 or len(doc["depths"]) != 7:
            raise ValueError("Incomplete streaming evidence")
        streams[name] = dict(pool=doc["geometryPoolBytes"], uploaded=doc["totals"]["uploadedBytes"],
                             faults=doc["totals"]["rejected"],
                             rows=[[r["visible"],r["fallback"],round(r["maxSelectedPixels"],3),
                                    r["overOnePixel"],r["selectedTriangles"]] for r in doc["cuts"]])
    perf = []
    for spacing, run, variant in [(2, "abba", "anchor"), (4, "wide-time", "wide")]:
        study = read(f"G3/{variant}/result.json")
        history, = [r for r in study["results"] if r["lights"] is None and r["view"] == "history"]
        values = read(f"G3/{run}/result.json")["runs"]
        if [r["mode"] for r in values] != ["dense", "probe", "probe", "dense"]:
            raise ValueError("Unexpected timing order")
        perf.append(dict(spacing=spacing, noise=history["seedSpread"], ratio=history["rayRatio"],
                         p95=[r["presentP95"] for r in values], fps=[r["fps"] for r in values]))
    motion = read("G211/settle/result.json")["rows"]
    lod = [[key, round(100*v["triangleRatio"],2), v["switches"]]
           for key,v in read("VG/n3-checked.json")["results"].items()]
    geometry = {name:timing(name) for name in ("vulkan", "dx12")}
    return dict(lod=lod, shots=shots, frames=frames, streams=streams, perf=perf, geometry=geometry, walk=walk_windows(),
                indoor=indoor_tour(), proxy={name:proxy_capacity(name) for name in geometry},
                pressure=view_pressure(), zones={name:zone_views(name) for name in geometry},
                mapping={name:matching_surfaces(name) for name in geometry},
                support={name:support_study(name) for name in geometry},
                visibility={name:visibility_study(name) for name in geometry},
                reflections={name:reflection_frames(name) for name in geometry},
                history={name:response_study(name) for name in geometry},
                cache={name:cache_response(name) for name in geometry},
                adaptive={name:temporal_budget(name) for name in geometry},
                trajectory={name:light_trajectory(name) for name in geometry},
                gorge={name:gorge_capture(name) for name in ("hero", "forest")},
                budgets={name:budgets(name) for name in geometry},
                cold=relief("live-tiers-final"), warm=relief("live-announced-cut"),
                motion=[[r["seed"], r["initial"]["mae"][2], r["after20"]["mae"][2],
                         r["after60"]["mae"][2]] for r in motion])


if __name__ == "__main__":
    if OUT.parent.resolve(strict=True) != OUT.parent:
        raise ValueError("Redirected report directory")
    text = (HERE/"review.template.html").read_text(encoding="utf-8")
    encoded = json.dumps(data(), ensure_ascii=False, separators=(",", ":"), allow_nan=False)
    assert text.count("{{MEASUREMENTS}}") == 1
    with OUT.open("x", encoding="utf-8", newline="\n") as stream:
        stream.write(text.replace("{{MEASUREMENTS}}", encoded))
    print(OUT, digest(OUT))
