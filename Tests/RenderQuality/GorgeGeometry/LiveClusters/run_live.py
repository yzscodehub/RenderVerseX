"""Audit live projection-driven V2 page requests and DX12 main-view draws."""
import argparse
from collections import Counter, defaultdict
from dataclasses import dataclass
from hashlib import sha256
import os
from pathlib import Path
import re
import subprocess
import sys
import time

import numpy as np

import audit_pages
import observe_workers
import pressure
HERE = Path(__file__).resolve().parent
MOTION = HERE.parent/"MotionReplay"
previous = sys.path.copy()
try:
    sys.path.insert(0,str(MOTION))
    import replay as walk
    from replay import (HOME, ROOT, TREE, RELEASE, STOCK, VIEW, WINDOWS, MEASURED, FRAMES, DRAWS, ATTACHMENTS,
                        cap, clusters, digest, gorge, inventory, numbers, profile, queries, query_rows, read,
                        require, timing_report, verify_pins, write)
finally:
    sys.path[:] = previous
require(Path(walk.__file__).resolve() == MOTION/"replay.py", "Wrong walk helper")
SCHEMA = "RVX.Gorge.LiveComparison.v1"
CAPACITY = 4*1024*1024
SLOTS = 12
LEAVES = 1199


@dataclass
class Source:
    info: dict
    sizes: dict
    leaf_pages: np.ndarray
    leaf_by_ordinal: np.ndarray
    indices: np.ndarray
    boxes: np.ndarray
    budget: int = 38


def source(path, *, companion=None):
    info = audit_pages.audit(path,128,companion=companion)
    blocks,ids,sizes = [],[],{}
    with path.open("rb") as stream:
        start = info["wallPageDetails"][0]["firstCluster"]
        stream.seek(audit_pages.HEADER.size + info["pageCount"]*audit_pages.PAGE.size + start*44)
        boxes = np.frombuffer(stream.read(LEAVES*44),dtype="<f4").reshape(-1,11)[:,5:].copy()
        for p in info["wallPageDetails"]:
            stream.seek(p["fileOffset"])
            blob = stream.read(p["byteCount"])
            require(sha256(blob).hexdigest() == p["sha256"], "Wall page changed after audit")
            blocks.append(np.frombuffer(blob,dtype="<u4").reshape(-1,4))
            ids.extend([p["page"]]*p["clusterCount"])
            sizes[p["page"]] = len(blob)
    data = np.concatenate(blocks)
    order = np.argsort(data[:,0])
    require(len(ids) == LEAVES and len(data) == LEAVES*128 and
            np.array_equal(data[order,0],np.arange(len(data))), "Wrong 211 leaf inventory")
    return Source(info,sizes,np.asarray(ids),order//128,data[order,1:].copy(),boxes)


def projected_demand(request,src):
    """Reconstruct the entire prefetch from the last presented matrices, including failed and late jobs."""
    view = np.asarray(request["projection"],dtype="<f4").reshape(4,4)
    require(np.isfinite(view).all() and len(request["worlds"])==len(request["visible"]), "Invalid input view")
    view[:2] /= np.float32(1.10)
    view = view.astype(float)
    lower,upper = np.hsplit(src.boxes.astype(float),2)
    center = (lower+upper)*.5
    radius = (upper-lower)*.5
    plane = np.array([[1,0,0,1],[-1,0,0,1],[0,1,0,1],[0,-1,0,1],[0,0,1,0],[0,0,-1,1]],dtype=float)
    choices = []
    for node,raw in zip(request["visible"],request["worlds"],strict=True):
        world = np.asarray(raw,dtype="<f4").reshape(4,4).astype(float)
        require(np.isfinite(world).all() and np.array_equal(world[3],[0,0,0,1]), "Invalid input world")
        rows = plane @ (view @ world)
        scale = abs(plane) @ (abs(view) @ abs(world))
        distance = center @ rows[:,:3].T + radius @ abs(rows[:,:3]).T + rows[:,3]
        magnitude = np.maximum(abs(lower),abs(upper)) @ scale[:,:3].T + scale[:,3]
        discard = (distance < -(1.e-5 + 64*np.finfo(np.float32).eps*magnitude)).any(axis=1)
        if discard.all():
            discard[0] = False
        if discard.any():
            choices.append((-int(discard.sum()),node,discard))
    masks, candidates, remaining = [], [], CAPACITY
    for _,node,mask in sorted(choices,key=lambda item:item[:2]):
        size = int((~mask).sum())*128*12
        if size>remaining:
            break
        candidates.append((node,set(src.leaf_pages[~mask].tolist()),int(mask.sum())*128,size))
        masks.append((node,np.packbits(mask,bitorder="little").tobytes().hex()))
        remaining -= size
    accepted,pages,_ = pressure.choose(candidates,src.budget)
    masks = [(node,mask) for node,mask in masks if node in accepted]
    require(sorted(pages)==request["demand"], "Page demand differs from submitted-view projection")
    if request["status"]=="ready":
        require([(c["node"],c["omissions"]) for c in request["ranges"]]==masks,
                "Omissions differ from submitted-view projection")


def check_payload(r, src):
    projected_demand(r,src)
    if r["status"] != "ready":
        require(r["buffer"] == r["bytes"] == 0 and r["bufferSha256"] == "" and r["ranges"] == [],
                "Unpublished request exposed a buffer")
        return
    require(not r["failed"], "Failed request published a buffer")
    expected, digestor, end = set(), sha256(), 0
    nodes, rank = set(), []
    for entry in r["ranges"]:
        node = cap.uint(entry["node"],"node")
        require(node in r["visible"] and node not in nodes and
                re.fullmatch("[0-9a-f]{300}", entry["omissions"]), "Invalid range node or mask")
        nodes.add(node)
        mask = np.unpackbits(np.frombuffer(bytes.fromhex(entry["omissions"]),np.uint8),bitorder="little")
        require(not mask[-1] and 0 < mask.sum() < LEAVES, "Invalid omitted leaves or nonzero padding")
        keep = mask[:LEAVES] == 0
        rank.append((-int(mask.sum()),node))
        expected.update(src.leaf_pages[keep].tolist())
        # src.indices is already sorted by mesh-local source ordinal.
        indices = src.indices[keep[src.leaf_by_ordinal]]
        require(entry["firstIndex"] == end and entry["indexCount"] == indices.size,
                "Unbound streamed index range")
        digestor.update(indices)
        end += indices.size
    require(rank == sorted(rank) and sorted(expected) == r["demand"], "Wrong demand or cut order")
    require(r["bytes"] == 4*end <= CAPACITY and bool(r["buffer"]) == bool(end) and
            r["bufferSha256"] == digestor.hexdigest(), "Wrong source-order IB or buffer identity")


def check_io(requests, src, fault):
    lru, rejected = {}, set()
    peak = 0
    for r in requests:
        for name in ("demand","hits","reads","failed"):
            values = r[name]
            require(isinstance(values,list) and values == sorted(set(values)) and
                    all(type(v) is int and v in src.sizes for v in values), "Invalid global wall page list")
        hits = [v for v in r["demand"] if v in lru]
        reads = [v for v in r["demand"] if v not in lru and v not in rejected]
        failed = [v for v in r["demand"] if v == fault]
        require(hits == r["hits"] and reads == r["reads"] and failed == r["failed"] and
                r["readBytes"] == sum(src.sizes[v] for v in reads), "Unproven hit, I/O or failed-page retry")
        for v in hits:
            lru[v] = lru.pop(v)
        for v in reads:
            if v == fault:
                rejected.add(v)
                continue
            if len(lru) == SLOTS:
                del lru[next(iter(lru))]
            lru[v] = src.sizes[v]
        require(r["cacheBytes"] == sum(lru.values()) <= SLOTS*65536, "Wrong CPU cache residency")
        peak = max(peak,r["cacheBytes"])
    require(rejected == (set() if fault is None else {fault}), "Injected fault was not detected")
    return peak


def requests_for(report,src,mode,fault):
    require(report["pageBudget"]==(src.budget if mode=="stream" else 0),
            "Unexpected live page budget")
    require(report["schema"] == "RVX.Gorge.Live.v1" and report["mode"] == mode and report["valid"] is True and
            all(report[k] == src.info[k] for k in ("meshSha256","directorySha256")), "Foreign live archive or mode")
    for name in ("meshSlot","meshGeneration","sourceRevision","contentRevision","uploadCompletion",
                 "originalBuffer","frames","draws"):
        cap.uint(report[name],name,1)
    requests = report["requests"]
    require(isinstance(requests,list) and bool(requests) == (mode=="stream"), "Wrong request activity")
    by_id = {}
    last_frame = last_epoch = 0
    slots = set()
    for generation,r in enumerate(requests,1):
        for key in ("generation","issueFrame","epoch","tick","settledFrame","bytes","buffer","readBytes","cacheBytes"):
            cap.uint(r[key],key)
        require(r["generation"] == generation and r["issueFrame"] > last_frame and r["epoch"] >= max(1,last_epoch)
                and r["status"] in ("ready","failed","stale","stopped") and
                (r["settledFrame"] == 0 or r["settledFrame"] > r["issueFrame"]),
                "Unordered or invalid live request")
        require((r["status"] == "stopped") == (r["settledFrame"] == 0) and
                (r["status"] != "failed" or r["failed"]), "Contradictory settlement status")
        if generation > 1:
            prior = by_id[generation-1]
            require(0 < prior["settledFrame"] <= r["issueFrame"], "Overlapping requests")
            if last_epoch == r["epoch"]:
                require(r["tick"] > prior["tick"] and (r["tick"]-prior["tick"] >= 12 or
                        r["visible"] != prior["visible"]), "Duplicate or premature refresh")
        last_frame,last_epoch = r["issueFrame"],r["epoch"]
        require(r["visible"] and r["visible"] == sorted(set(r["visible"])) and set(r["visible"]) <= cap.WALL_NODES,
                "Foreign visible nodes")
        check_payload(r,src)
        if r["buffer"]:
            slots.add(r["buffer"])
        by_id[generation] = r
    peak = check_io(requests,src,fault)
    require(report["peakCacheBytes"] == peak and report["originalBuffer"] not in slots and len(slots) <= 3 and
            report["peakAllocatedBytes"] == len(slots)*CAPACITY and
            report["uploads"] == sum(bool(r["buffer"]) for r in requests) and
            report["uploadedBytes"] == sum(r["bytes"] for r in requests), "Unbound I/O or GPU allocation counters")
    return by_id


def trace(frame_rows,draw_rows,report,src,mode,fault=None):
    catalog = requests_for(report,src,mode,fault)
    issued = {r["issueFrame"]:r for r in catalog.values()}
    frames,draws = {},defaultdict(dict)
    latest = None
    seq = point = 0
    previous_tick = None
    epoch = None
    epochs = {}
    for f in frame_rows:
        require(f["frame"] > seq and f["completion"] > point and f["qualified"] in (0,1), "Bad presentation order")
        seq,point = f["frame"],f["completion"]
        if previous_tick is not None and f["tick"] not in (previous_tick,previous_tick+1):
            latest = None
            if epoch is not None:
                epoch += 1
        previous_tick = f["tick"]
        require(f["requested"] == (latest["generation"] if latest else -1), "Stale or premature request generation")
        ready = latest and latest["status"] == "ready" and 0 < latest["settledFrame"] <= seq
        require((f["resident"],f["buffer"]) == ((latest["generation"],latest["buffer"]) if ready else (-1,0)),
                "Invalid current resident generation or buffer")
        frames[seq] = f
        if seq in issued:
            latest = issued[seq]
            if epoch is None:
                epoch = latest["epoch"]
            require(f["qualified"] and latest["tick"] == f["tick"] and latest["epoch"] == epoch,
                    "Request did not follow a qualified Present in this epoch")
        epochs[seq] = epoch
    require(len(frames)==report["frames"] and issued.keys() <= frames.keys(), "Missing frame or issue")
    for row in draw_rows:
        seq,node = row["frame"],row["node"]
        require(seq in frames and node not in draws[seq] and
                (row["mesh"] != 211 or row["completion"] > report["uploadCompletion"]),
                "Duplicate, early or unbound draw")
        walk.check_draw(row,frames[seq],report,catalog)
        draws[seq][node] = row
    require(sum(map(len,draws.values())) == report["draws"], "Missing live draws")
    for seq,f in frames.items():
        group = draws[seq]
        require(len(group) == f["draws"] and f["selected"] == sum(r["decision"]=="selected" for r in group.values()),
                "Wrong draw or activation count")
    for seq,r in issued.items():
        require(set(r["visible"]) == set(draws[seq]).intersection(cap.WALL_NODES), "Wrong issue-frame visibility")
        if r["settledFrame"]:
            require(r["settledFrame"] in frames, "Foreign settlement frame")
            require((epochs[r["settledFrame"]] != r["epoch"]) == (r["status"]=="stale"),
                    "Settlement crossed a camera epoch")
        if r["status"] == "ready":
            require(r["settledFrame"] and frames[r["settledFrame"]]["resident"] == r["generation"],
                    "Published request not resident at settlement")
    return frames,draws


def stats(frames,draws,requests):
    group = [r for r in requests if r["issueFrame"] in frames]
    published = [r for r in requests if r["settledFrame"] in frames and r["status"]=="ready"]
    rows = [r for seq in frames for r in draws[seq].values()]
    return dict(frames=len(frames),draws=len(rows),activatedFrames=sum(f["selected"]>0 for f in frames.values()),
                selectedDraws=sum(f["selected"] for f in frames.values()),
                residentFrames=sum(f["resident"]>=0 for f in frames.values()),
                framesWithBuffer=sum(bool(f["buffer"]) for f in frames.values()),
                decisions=dict(Counter(r["decision"] for r in rows)),
                savedMainTriangles=sum(r["inputCount"]-r["submittedCount"] for r in rows)//3,
                requests=len(group),statuses=dict(Counter(r["status"] for r in group)),
                requestedPages=sum(len(r["demand"]) for r in group),
                uniquePages=sorted({p for r in group for p in r["demand"]}),
                pageHits=sum(len(r["hits"]) for r in group),pageReads=sum(len(r["reads"]) for r in group),
                readBytes=sum(r["readBytes"] for r in group),uploadedBytes=sum(r["bytes"] for r in published))


def inputs(host, archive, timing, *, companion=None, joint=False):
    require(type(joint) is bool and type(timing) is bool,"Use an explicit host configuration")
    src = source(archive,companion=companion)
    pins = {STOCK:digest(STOCK), **gorge.pinned_assets(VIEW), archive:src.info["fileSha256"],
            Path(src.info["companion"]):src.info["v1Sha256"], Path(src.info["mesh"]):src.info["meshSha256"]}
    shaders, shader_pins = cap.shader_inputs(True)
    pins.update(shader_pins)
    pins.update({Path(m.__file__).resolve():digest(Path(m.__file__)) for m in
                 (observe_workers,observe_workers.workers,sys.modules["compare_gpu_variants"],
                  sys.modules["diagnose_showcase"])})
    pins.update(gorge.launcher_pins(Path(__file__).resolve(), *(Path(m.__file__).resolve()
                for m in (pressure,audit_pages,audit_pages.gorge,audit_pages.leaves,audit_pages.gorge.geo,walk,cap, clusters, profile, profile.bench, query_rows, sys.modules["velocity_run"],
                          sys.modules["velocity_capture"], sys.modules["audit_gorge"], sys.modules["run_order"]))))
    exe = gorge.executable_for(host, pins)
    build = read(HOME/host/"result.json")
    needed = clusters.PROFILE_UNITS | (set() if timing else ATTACHMENTS)
    if joint:
        needed = needed | {"DiffuseGI"}
    expected_name = ("GorgeJointTime.exe" if timing else "GorgeJoint.exe") if joint else "GorgeLive.exe"
    require(exe.name == expected_name and not list(exe.parent.glob("*.dll")) and
            set(build["objects"]) == needed, "Wrong walkthrough executable or unit set")
    pins[exe.with_suffix(".map")] = build["mapSHA256"]
    for unit in build["objects"].values():
        path = Path(unit["object"])
        require(path.parent == exe.parent, "Foreign object")
        pins[path] = unit["objectSHA256"]
    for name, value in build["inputs"].items():
        path = Path(name)
        require(pins.get(path, value) == value, "Conflicting host input")
        pins[path] = value
    dlls = {p:digest(p) for p in RELEASE.glob("*.dll")}
    require(len(dlls) == 7, "Unexpected Release dependency inventory")
    pins.update(dlls)
    verify_pins(pins)
    return src, exe, shaders, pins


def launch(folder, exe, shaders, pins, commit, archive, mode, end, page_budget, workers=False, *, packed=None,
           retention=None):
    require((packed is None and exe.name=="GorgeLive.exe") or
            (type(packed) is bool and not workers and
             exe.name==("GorgeJoint.exe" if end else "GorgeJointTime.exe")),
            "Unexpected host or GI launch policy")
    require(retention is None or (packed is True and retention in ("cold","retain")),
            "Retention requires a packed run")
    require(end or packed is not True or retention in ("cold","retain"),
            "Packed timing requires explicit traffic evidence")
    folder.mkdir()
    settings = dict(RVX_VALIDATION_PRESET=gorge.PRESET, RVX_VALIDATION_SOURCE_COMMIT=commit,
                    RVX_VALIDATION_RUN_ID=f"n0-{folder.parent.name}-{folder.name}", RVX_LIVE_MODE=mode,
                    RVX_LIVE_ARCHIVE=str(archive), RVX_LIVE_REPORT=str(folder/"draws.csv"),
                    RVX_LIVE_PAGE_BUDGET=str(page_budget))
    if packed is not None:
        settings["RVX_GORGE_PACK"] = "1" if packed else "0"
    if retention is not None:
        settings["RVX_GORGE_REUSE"] = retention
    if workers:
        require(not end,"Setup traces cannot capture attachments")
        settings.update(RVX_SHOWCASE_SETUP_TIMING="1",RVX_SHOWCASE_WORKER_OBSERVATION="normal")
    if end:
        scene = gorge.stock_control.Scene(gorge.SCENE_ID, VIEW, end, 3, gorge.PACKAGE.name, gorge.ASSET_ID, gorge.SEED)
        args = gorge.stock_control.arguments(scene, folder)
        settings.update(RVX_N0_MODE="stats", RVX_N0_OUTPUT=str(folder/"queries.csv"),
                        RVX_C7_OUTPUT=str(folder/"velocity.csv"), RVX_DX12_DEBUG_QUEUE_REPORT_PATH=str(folder/"native.json"))
    else:
        args = profile.arguments(folder, shaders, "bench", VIEW)
        args[args.index("--frames")+1] = str(MEASURED)
    require(Path(args[args.index("--cooked-shader-root")+1]) == shaders, "Incorrect shader package")
    env = {k:v for k, v in os.environ.items() if not k.upper().startswith("RVX_")}
    env["PATH"] = os.pathsep.join([str(RELEASE), str(TREE/"vcpkg_installed/x64-windows/bin"), env["PATH"]])
    cwd = RELEASE if end else folder
    write(folder/"launch.json", dict(args=args, executable=str(exe), workDirectory=str(cwd), settings=settings,
                                    inputPins={str(p):v for p,v in pins.items()}))
    verify_pins(pins)
    print("Launching", folder.name, flush=True)
    begin = time.perf_counter_ns()
    with (folder/"stdout.log").open("xb") as log:
        subprocess.run(args, executable=str(exe), cwd=cwd, env={**env, **settings}, stdout=log,
                       stderr=subprocess.STDOUT, timeout=1800, check=True,
                       creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    finish = time.perf_counter_ns()
    log = (folder/"stdout.log").read_text(encoding="utf8")
    require(re.findall(r"Selected GPU: ([^\r\n]+)", log) == [profile.ADAPTER] and
            "DX12 SwapChain created: 2560x1440" in log and not re.search(r"\[(?:error|critical)\]", log, re.I)
            and (end or "PSO cache initialized (empty)" in log), "Hardware, renderer or PSO baseline drift")
    return settings, begin, finish


def bind(frame, tick, completion):
    require(frame["qualified"] == 1 and frame["completion"] == completion and
            frame["tick"] == tick-1,
            f"Unbound simulation tick, page or completion at logical tick {tick}")


CAMERA = np.dtype([("frame","<u8"),("tick","<u8"),("values","<f4",(2,4,4))])


def bind_views(payload, frames, requests):
    require(len(payload) and len(payload)%CAMERA.itemsize==0,"Truncated live camera trace")
    previous = 0
    views = {}
    for camera in np.frombuffer(payload,dtype=CAMERA):
        seq = int(camera["frame"])
        values = camera["values"]
        require(seq>previous and seq in frames and int(camera["tick"])==frames[seq]["tick"] and
                np.isfinite(values).all() and np.all(np.any(values!=0,axis=(1,2))),"Missing or invalid camera")
        views[seq] = values
        frames[seq]["viewHash"] = sha256(values).hexdigest()
        previous = seq
    for request in requests:
        seq = request["issueFrame"]
        require(seq in views and np.array_equal(views[seq][1],np.asarray(request["projection"],dtype="<f4").reshape(4,4)),
                "Prefetch did not originate from the submitted view")


def optical(folder, settings, shaders, end, frames, draws, item):
    bind_views((folder/"cameras.bin").read_bytes(),frames,item["upload"]["requests"])
    item["native"] = gorge.stock_control.validate_native(folder)
    window = gorge.validate_window(folder, settings, shaders, VIEW, ticks=range(end-2, end+1))
    motion = cap.exact_motion(folder/"velocity.csv", window)
    velocity = cap.csv_rows(folder/"velocity.csv",
                            "sequence request completion width height format rowBytes sha256 nonzero".split())
    layers = queries(folder, frames, draws, window)
    evidence = []
    for frame, vector, raw in zip(window, motion, velocity, strict=True):
        seq, request = frame["frameSequence"], frame["requestId"]
        f = frames[seq]
        bind(f, frame["tick"], int(raw["completion"]))
        require("viewHash" in f, "Missing capture matrix")
        depth = cap.raw_pixels(folder, request)[4].view("<f4")
        require(np.isfinite(depth).all() and np.all((depth >= 0) & (depth <= 1)), "Invalid D32 values")
        evidence.append(dict(sequence=seq, telemetry=f, draws=list(draws[seq].values()), layers=layers[seq],
                             motion=vector, csm=cap.cascades(folder/f"csm-{request}.csv", allow_clear_first=True),
                             attachments=[digest(folder/f"gbuffer-{request}-{i}.bin") for i in range(5)]))
    item.update(window=window, evidence=evidence)


def compare(root, a, b, fault=None):
    findings = []
    for fa, fb, old, new in zip(a["window"], b["window"], a["evidence"], b["evidence"], strict=True):
        require(all(fa[key] == fb[key] for key in gorge.RENDER_REPLAY_FIELDS), "Different walkthrough view or work")
        require(old["telemetry"]["viewHash"] == new["telemetry"]["viewHash"],
                "Capture projection or raster jitter changed")
        first = cap.raw_pixels(root/a["tag"], fa["requestId"])
        second = cap.raw_pixels(root/b["tag"], fb["requestId"])
        diffs = {name:int(np.count_nonzero(x != y)) for name,x,y in
                 zip(("albedo","normal","emissive","material","depth"), first, second, strict=True)}
        require(not any(diffs.values()) and old["attachments"] == new["attachments"], f"GBuffer mismatch: {diffs}")
        for key in ("layers", "motion", "csm"):
            require(old[key] == new[key], f"{key} differs at tick {fa['tick']}")
        require((root/a["tag"]/fa["image"]).read_bytes() == (root/b["tag"]/fb["image"]).read_bytes(),
                "Final color differs")
        scoped = [r for r in new["draws"] if r["mesh"] == 211]
        f = new["telemetry"]
        findings.append(dict(tick=fa["tick"],generation=f["requested"],resident=f["resident"], pixelDifferences=diffs,
                             csmExact=True, velocityExact=True, colorExact=True, drawIdentityExact=True,
                             selected=[r["node"] for r in scoped if r["decision"] == "selected"],
                             savedMainTriangles=sum(r["inputCount"]-r["submittedCount"] for r in scoped)//3))
    if fault is not None:
        require(fallback_frames(b,fault), "No target frame exercised an actual failed generation")
    return findings


def timed(folder, settings, shaders, frames, draws, item, *, packed=False):
    bind_views((folder/"cameras.bin").read_bytes(),frames,item["upload"]["requests"])
    run_id = settings["RVX_VALIDATION_RUN_ID"]
    require(type(packed) is bool and settings.get("RVX_GORGE_PACK","0")==str(int(packed)),
            "Unexpected GI configuration in timing data")
    presented = profile.check_sample(folder, dict(runId=run_id, kind="bench", view=VIEW, shaderRoot=shaders),
                                     packed=packed)
    doc = read(folder/"frames.json")
    if settings.get("RVX_SHOWCASE_WORKER_OBSERVATION")=="normal":
        measured,sequences = observe_workers.inspect(doc,run_id,presented,profile,VIEW,sys.modules["velocity_run"])
    else:
        measured, sequences, _ = profile.check_bench(doc, run_id, VIEW, presented, count=MEASURED)
    require(profile.bench.WARMUP == 60 and len(sequences)+60 == 2109, "Unexpected timeline")
    work, route = [], []
    for tick in range(1,61):
        seq = sequences[0]-61+tick
        warm = frames[seq]
        bind(warm, tick, warm["completion"])
        shape = sorted((r["node"], r["mesh"], r["inputCount"]) for r in draws[seq].values())
        route.append((warm["tick"],shape,warm["viewHash"]))
    for seq, row in zip(sequences, doc["rows"], strict=True):
        f = frames[seq]
        bind(f, row["tick"], row["gpu"]["completionValue"])
        group = draws[seq]
        shape = sorted((r["node"], r["mesh"], r["inputCount"]) for r in group.values())
        route.append((f["tick"],shape,f["viewHash"]))
        counters = profile.bench.scene_work(row)
        require(row["submission"] == dict(directOpaqueDraws=counters["opaqueDraws"], executedTier="Direct",
                                          indirectOpaqueBatches=0, indirectSourcePackets=0, selectedTier="Direct",
                                          tierFallbackReason="None"), "Changed submission tier or draw count")
        work.append(counters)
    current = {seq:frames[seq] for seq in sequences}
    summary = stats(current,draws,item["upload"]["requests"])
    if item["arm"] == "stream":
        require(summary["savedMainTriangles"] > 0 and summary["requests"] > 0, "No active page stream")
    fingerprint = read(folder/"assessment.json")["metadata"]["fingerprint"]
    require(f"deterministic-seed={gorge.SEED}" in fingerprint["renderConfiguration"].split("|"),
            "Changed deterministic timing seed")
    item.update(measured=measured, device=fingerprint["device"], fingerprint=fingerprint,
                sequences=[sequences[0], sequences[-1]], routeHash=query_rows.signature(route),
                measuredStream=summary)
    return work


def check_control(name, result, pins, src, shaders):
    root = HOME/name
    path = root/"result.json"
    require(root.resolve(strict=True) == root, "Redirected control")
    pins[path] = digest(path)
    control = read(path)
    require(control["passed"] is True and control["kind"] == "capture" and
            all(control[k] == result[k] for k in ("schema", "sourceCommit", "archiveSha256", "stockSha256", "runner","pageBudget")) and
            [r["tick"] for r in control["comparisons"]] == [t for end in WINDOWS for t in range(end-2,end+1)]
            and any(r["savedMainTriangles"] > 0 for r in control["comparisons"]), "Missing matching optical control")
    require([r["tag"] for r in control["runs"]] == [f"{end}-{arm}" for end in WINDOWS for arm in ("source","stream")],
            "Wrong control runs")
    require(re.fullmatch(gorge.NAME_PATTERN, control["host"]) and control["archive"] == result["archive"],
            "Foreign optical inputs")
    host = HOME/control["host"]
    build = read(host/"result.json")
    require(host.resolve(strict=True) == host and digest(host/"result.json") == control["hostSha256"] and
            build["stock"] == result["stockSha256"] and set(build["objects"]) == clusters.PROFILE_UNITS | ATTACHMENTS,
            "Missing matching optical host")
    rerun = []
    for run in control["runs"]:
        directory = root/run["tag"]
        require(directory.resolve(strict=True) == directory and inventory(directory) == run["files"],
                "Optical artifacts changed")
        launch_record = read(directory/"launch.json")
        for key, val in launch_record["inputPins"].items():
            p = Path(key)
            require((ROOT in p.parents or p in pins) and pins.get(p,val) == val,
                    "Control and ordinary inputs differ")
            pins[p] = val
        end, arm = run["tag"].split("-")
        settings = launch_record["settings"]
        require(Path(launch_record["executable"]) == host/"GorgeLive.exe" and
                launch_record["inputPins"][str(host/"GorgeLive.exe")] ==
                build["imageSHA256"] == pins[host/"GorgeLive.exe"] and
                settings["RVX_VALIDATION_SOURCE_COMMIT"] == result["sourceCommit"] and
                settings["RVX_LIVE_MODE"] == arm and settings["RVX_LIVE_ARCHIVE"] == src.info["archive"] and
                settings["RVX_LIVE_PAGE_BUDGET"] == str(src.budget) and
                Path(settings["RVX_LIVE_REPORT"]) == directory/"draws.csv",
                "Wrong optical execution identity")
        frames, draws = trace(numbers(directory/"frames.csv", FRAMES), numbers(directory/"draws.csv", DRAWS),
                              read(directory/"live.json"), src, arm)
        replay = dict(tag=run["tag"],upload=read(directory/"live.json"))
        optical(directory, settings, shaders, int(end), frames, draws, replay)
        if arm == "source":
            baseline = replay
        else:
            rerun.extend(compare(root, baseline, replay, None))
    require(rerun == control["comparisons"], "Optical control does not reproduce")
    result.update(control=name, controlSha256=pins[path])
    return replay


def fault_target(control):
    # A new node can enter immediately before the final capture. Select
    # only from proven, actually shortened draws in the fixed 3-frame
    # window. No substitution of a pending generation or an earlier view.
    require(control["window"][-1]["tick"]==WINDOWS[-1], "Foreign fault window")
    requests = control["upload"]["requests"]
    demand = Counter()
    for view, record in zip(control["window"],control["evidence"],strict=True):
        require(WINDOWS[-1]-2 <= view["tick"] <= WINDOWS[-1], "Outside the fault window")
        frame = record["telemetry"]
        if not frame["selected"]:
            continue
        generation = frame["resident"]
        require(0 < generation <= len(requests) and generation==frame["requested"], "Unbound fault generation")
        target = requests[generation-1]
        require(target["generation"] == generation and target["status"] == "ready" and target["demand"],
                "Foreign fault target")
        demand.update(target["demand"])
    require(demand, "No active frames in the fault window")
    frequency = Counter(v for r in requests for v in r["demand"])
    return max(demand,key=lambda v:(demand[v],frequency[v],-v))


def fallback_frames(item,fault):
    confirms = []
    for row in item["evidence"]:
        frame = row["telemetry"]
        g = frame["requested"]
        if g < 1:
            continue
        request = item["upload"]["requests"][g-1]
        if request["status"] != "failed" or fault not in request["failed"] or not (
                0 < request["settledFrame"] <= frame["frame"]):
            continue
        scoped = [r for r in row["draws"] if r["mesh"] == 211]
        if not scoped:
            continue
        require(frame["resident"] == -1 and not frame["buffer"] and not frame["selected"] and
                all(r["decision"]=="missing" and r["originalBuffer"]==r["boundBuffer"] and
                    not r["firstIndex"] and r["submittedCount"]==r["inputCount"] for r in scoped),
                "Invalid complete fallback on corrupted generation")
        confirms.append(frame["frame"])
    return confirms


def main(tag, host, archive, kind, control=None, page_budget=38):
    timing = kind in ("timing","workers")
    preview = kind == "preview"
    tags = [tag, host, archive] + ([control] if control else [])
    require(__debug__ and Path.cwd().resolve() == ROOT and HOME.resolve() == HOME and
            kind in ("capture","fault","timing","workers","preview") and
            bool(control) == (timing or kind == "fault") and len(tags) == len(set(tags)) and
            all(re.fullmatch(gorge.NAME_PATTERN, word) for word in tags), "Invalid walk request")
    root = HOME/tag
    location = (HOME/archive/"v2" if preview else audit_pages.INPUT/archive)/"geometry.rvpages"
    companion = HOME/archive/"v1/geometry.rvvg" if preview else None
    root.mkdir()
    result = dict(schema=SCHEMA, kind=kind, host=host, archive=archive, passed=False, runs=[], comparisons=[])
    try:
        src, exe, shaders, pins = inputs(host, location, timing, companion=companion)
        require(page_budget in (12,38), "Unknown live page limit")
        src.budget = page_budget
        result["pageBudget"] = page_budget
        commit = gorge.revision()
        result.update(sourceCommit=commit, runner=digest(__file__), stockSha256=pins[STOCK],
                      archiveSha256=pins[location],audit=src.info, hostSha256=pins[HOME/host/"result.json"])
        damaged = None
        if control:
            verified = check_control(control,result,pins,src,shaders)
        if timing:
            result.update(measuredIntervals=MEASURED, warmup=60)
        elif kind == "fault":
            bad = fault_target(verified)
            damaged = root/"damaged.rvpages"
            record = next(p for p in src.info["wallPageDetails"] if p["page"] == bad)
            result["faultOffset"] = walk.damage(location,damaged,dict(offset=record["fileOffset"],size=record["byteCount"]))
            pins[damaged] = digest(damaged)
            require(pins[damaged] != pins[location], "Corruption injection failed")
            result.update(faultPage=bad, damagedSha256=pins[damaged])
        work = []
        # A one-window preview can never pass check_control as the full
        # capture required for damaged and benchmark runs.
        windows = (None,) if timing else WINDOWS[-1:] if damaged else WINDOWS[:1] if preview else WINDOWS
        for end in windows:
            arms = ("source", "stream", "stream", "source") if timing else ("source", "stream")
            for i, arm in enumerate(arms):
                folder = root/f"{i if timing else end}-{arm}"
                item = dict(tag=folder.name, arm=arm)
                result["runs"].append(item)
                fault = bad if damaged and arm == "stream" else None
                settings, start, finish = launch(folder, exe, shaders, pins, commit,
                                                 damaged if fault is not None else location, arm, end, page_budget,
                                                 workers=kind=="workers")
                report = read(folder/"live.json")
                item.update(wallStartNs=start, wallEndNs=finish, upload=report)
                frames, draws = trace(numbers(folder/"frames.csv", FRAMES), numbers(folder/"draws.csv", DRAWS),
                                      report, src, arm, fault)
                item["stream"] = stats(frames,draws,report["requests"])
                if timing:
                    require(not any((folder/name).exists() for name in ("queries.csv","velocity.csv","native.json"))
                            and not list(folder.glob("gbuffer-*")), "Capture artifacts on timing path")
                    work.append(timed(folder, settings, shaders, frames, draws, item))
                else:
                    optical(folder, settings, shaders, end, frames, draws, item)
                item["files"] = inventory(folder)
            if not timing:
                result["comparisons"].extend(compare(root, *result["runs"][-2:], fault))
                if damaged:
                    result["fallbackFrames"] = fallback_frames(item,bad)
        if kind=="workers":
            observe_workers.compare(result,work)
        elif timing:
            timing_report(result, work)
            result["allGpuSceneCountersMatch"] = all(not any(item["memoryWorkDifferences"].values())
                                                      for item in result["runs"])
            result["timingScope"] = ("Paired whole frames. A completed run is not a speed qualification. "
                                     "Check allocation, upload, scheduling and arrival differences separately.")
        elif not damaged:
            require(any(r["savedMainTriangles"] > 0 for r in result["comparisons"]), "No shorter captured draw")
        verify_pins(pins)
        require(gorge.revision() == commit and all(inventory(root/r["tag"]) == r["files"] for r in result["runs"]),
                "Changed commit or replay files")
        result["passed"] = True
    except Exception as error:
        result["error"] = f"{type(error).__name__}: {error}"
        raise
    finally:
        write(root/"result.json", result)
    print("Verified", root/"result.json", flush=True)
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--host", required=True)
    parser.add_argument("--archive", required=True)
    parser.add_argument("--kind", choices=("capture","fault","timing","workers"), required=True)
    parser.add_argument("--control")
    parser.add_argument("--page-budget",type=int,choices=(12,38),default=38)
    main(**vars(parser.parse_args()))
