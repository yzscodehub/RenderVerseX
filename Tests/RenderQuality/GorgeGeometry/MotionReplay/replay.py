"""Validate bounded, moving DX12 index streaming against the stock Gorge draw path."""
import argparse
from collections import Counter, defaultdict
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import time

import pack as pages
import numpy as np

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent/"ClusterReplay"))
import capture as cap
import measure_clusters as clusters
from capture import HOME, ROOT, TREE, RELEASE, STOCK, digest, gorge, query_rows, read, require, verify_pins, write
import profile_gorge as profile

VIEW = "walkthrough"
WINDOWS = (900, 1800)
FAULT_PAGE = (WINDOWS[-1]-1)//pages.STRIDE
MEASURED = 2049
SCHEMA = "RVX.Gorge.WalkReplay.v1"
FRAMES = "frame tick completion qualified requested resident buffer draws selected".split()
DRAWS = (*cap.DRAW_COLUMNS[:-1], "tick", "page")
ATTACHMENTS = {"DepthPrepass", "ShadowPass", "DeferredRecipeFeatureAdapter", "ObjectVelocityPass", "SceneRenderer"}


def numbers(path, columns):
    for row in cap.csv_rows(path, columns):
        yield {k: v if k == "decision" else -1 if k in ("page", "requested", "resident") and v == "-1"
               else query_rows.csv_number(v, k) for k, v in row.items()}


def check_upload(report, manifest, mode, fault):
    require(report["schema"] == "RVX.Gorge.Walk.v1" and report["valid"] is True and report["mode"] == mode
            and report["indexSha256"] == manifest["indexSha256"], "Unbound walk or index receipt")
    for k in ("meshSlot", "meshGeneration", "sourceRevision", "contentRevision", "originalBuffer",
              "uploadCompletion", "frames", "draws"):
        cap.uint(report[k], k, 1)
    for k in ("reads", "readBytes", "uploads", "uploadedBytes", "peakAllocatedBytes", "errors"):
        cap.uint(report[k], k)
    failures = [] if fault is None else [fault]
    require(report["rejectedPages"] == failures and report["errors"] == len(failures),
            "Undetected corruption or unexpected page failure")
    catalog = manifest["pages"]
    valid = defaultdict(set)
    uploaded = count = largest = 0
    decoded = sum(catalog[p]["size"] for p in failures)
    for entry in report["pages"]:
        page = cap.uint(entry["page"], "decoded page")
        require(page < len(catalog) and page not in failures, "Rejected or unknown page was published")
        item = catalog[page]
        size = 4*sum(r["indexCount"] for r in item["ranges"])
        buffer = cap.uint(entry["buffer"], "page buffer")
        require(entry["bytes"] == size and entry["bufferSha256"] == item["bufferSha256"] and
                bool(buffer) == bool(size) and buffer != report["originalBuffer"], "Page IB identity or bytes changed")
        valid[page].add(buffer)
        uploaded += size
        largest = max(largest, size)
        count += int(size > 0)
        decoded += item["size"]
    slots = set().union(*valid.values()) - {0}
    require(len(slots) <= 3 and report["peakAllocatedBytes"] == len(slots)*pages.CAP,
            "Physical slot count differs from the allocated bytes")
    extra = report["reads"] - len(report["pages"]) - len(failures)
    require(0 <= extra and extra*pages.COUNT.size <= report["readBytes"]-decoded <= extra*pages.CAP and
            report["uploads"] == count and report["uploadedBytes"] == uploaded and
            largest <= report["peakAllocatedBytes"] <= 3*pages.CAP, "Wrong page I/O or allocation budget")
    if mode == "source":
        require(not valid and not failures and not report["reads"] and not report["peakAllocatedBytes"],
                "Source arm performed streaming work")
    else:
        require(count > 0, "No streaming uploads")
    return valid


def check_draw(row, frame, report, catalog):
    node, mesh = row["node"], row["mesh"]
    require(node in cap.ALL_NODES and mesh == (211 if node in cap.WALL_NODES else 212) and
            row["inputCount"] == cap.TARGETS[mesh] and row["page"] == frame["requested"] and
            all(row[k] == frame[k] for k in ("frame", "completion", "tick", "qualified")) and
            all(row[k] > 0 for k in ("materialSlot", "meshSlot", "meshGeneration", "originalBuffer", "boundBuffer")),
            "Draw differs from its frame, node or original shape")
    selected = None
    decision = row["decision"]
    if mesh == 212:
        require(decision == "control" and row["originalBuffer"] not in (report["originalBuffer"], frame["buffer"]),
                "Changed 212 control")
    else:
        require(all(row[k] == report[k] for k in ("meshSlot", "meshGeneration", "originalBuffer")),
                "Changed source mesh generation")
        if report["mode"] == "source":
            allowed = {"source"}
        elif frame["resident"] < 0:
            allowed = {"missing", "identity-fallback"}
        else:
            selected = next((r for r in catalog[frame["resident"]]["ranges"] if r["node"] == node), None)
            allowed = {"selected", "projection-fallback", "transform-fallback"} if selected else {"full-range"}
            allowed.add("identity-fallback")
        require(decision in allowed, "Decision does not match current page")
    if decision == "selected":
        require(selected and frame["buffer"] > 0, "Selected a missing range")
        expected = selected["indexCount"], selected["firstIndex"], frame["buffer"]
    else:
        expected = row["inputCount"], 0, row["originalBuffer"]
    require((row["submittedCount"], row["firstIndex"], row["boundBuffer"]) == expected,
            "Wrong submitted range or IB")


def trace(frame_rows, draw_rows, report, manifest, mode, fault=None):
    valid = check_upload(report, manifest, mode, fault)
    frames, draws = {}, defaultdict(dict)
    seq = point = 0
    publications = []
    prior = None
    for f in frame_rows:
        page, resident = f["requested"], f["resident"]
        require(f["frame"] > seq and f["completion"] > point and f["qualified"] in (0, 1) and
                (page == -1 or 0 <= page < len(manifest["pages"]) and f["tick"] < pages.TICKS
                 and page == f["tick"]//pages.STRIDE), "Unordered frame, invalid tick or page")
        seq, point = f["frame"], f["completion"]
        require((resident == -1 and not f["buffer"]) or
                (resident >= 0 and resident == page and f["buffer"] in valid.get(page, ())),
                "Stale or unbound resident IB")
        if page >= 0:
            if resident >= 0 and (not prior or prior["resident"] != resident or
                                  f["tick"] not in (prior["tick"], prior["tick"]+1)):
                publications.append((resident, f["buffer"]))
            elif resident >= 0:
                require(prior["buffer"] == f["buffer"], "Buffer changed inside a resident interval")
            prior = f
        frames[seq] = f
    require(publications == [(p["page"], p["buffer"]) for p in report["pages"]],
            "Publication order differs from actual frame residency")
    for r in draw_rows:
        seq, node = r["frame"], r["node"]
        require(seq in frames and node not in draws[seq] and
                (r["mesh"] != 211 or r["completion"] > report["uploadCompletion"]),
                "Duplicate, early or orphan draw")
        check_draw(r, frames[seq], report, manifest["pages"])
        draws[seq][node] = r
    require(len(frames) == report["frames"] and sum(map(len, draws.values())) == report["draws"],
            "Incomplete walk trace")
    for seq, f in frames.items():
        group = draws[seq]
        require(f["draws"] == len(group) and f["selected"] == sum(r["decision"] == "selected" for r in group.values()),
                "Incorrect per-frame selection count")
    return frames, draws


def inputs(host, pack, timing):
    location = HOME/pack
    require(location.resolve(strict=True) == location, "Redirected page folder")
    manifest = read(location/"manifest.json")
    pins = {STOCK:digest(STOCK), **gorge.pinned_assets(VIEW), location/"manifest.json":digest(location/"manifest.json"),
            location/"index.bin":manifest["indexSha256"], location/"pages.bin":manifest["pagesSha256"]}
    pages.verify(location, pages.load_source())
    shaders, shader_pins = cap.shader_inputs(True)
    pins.update(shader_pins)
    pins.update(gorge.launcher_pins(Path(__file__).resolve(), *(Path(m.__file__).resolve()
                for m in (pages, cap, clusters, profile, profile.bench, query_rows, sys.modules["velocity_run"],
                          sys.modules["velocity_capture"], sys.modules["audit_gorge"], sys.modules["run_order"]))))
    exe = gorge.executable_for(host, pins)
    build = read(HOME/host/"result.json")
    needed = clusters.PROFILE_UNITS | (set() if timing else ATTACHMENTS)
    require(exe.name == "GorgeWalk.exe" and not list(exe.parent.glob("*.dll")) and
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
    return manifest, exe, shaders, pins


def launch(folder, exe, shaders, pins, commit, location, mode, end, damaged):
    folder.mkdir()
    settings = dict(RVX_VALIDATION_PRESET=gorge.PRESET, RVX_VALIDATION_SOURCE_COMMIT=commit,
                    RVX_VALIDATION_RUN_ID=f"n0-{folder.parent.name}-{folder.name}", RVX_WALK_MODE=mode,
                    RVX_WALK_INDEX=str(location/"index.bin"), RVX_WALK_PAGES=str(damaged or location/"pages.bin"),
                    RVX_WALK_SHA256=pins[location/"index.bin"], RVX_WALK_REPORT=str(folder/"draws.csv"))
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
                       stderr=subprocess.STDOUT, timeout=1800, check=True)
    finish = time.perf_counter_ns()
    log = (folder/"stdout.log").read_text(encoding="utf8")
    require(re.findall(r"Selected GPU: ([^\r\n]+)", log) == [profile.ADAPTER] and
            "DX12 SwapChain created: 2560x1440" in log and not re.search(r"\[(?:error|critical)\]", log, re.I)
            and (end or "PSO cache initialized (empty)" in log), "Hardware, renderer or PSO baseline drift")
    return settings, begin, finish


def queries(folder, frames, draws, window):
    result = {}
    lookup = {f["frameSequence"]: f for f in window}
    groups = defaultdict(list)
    for raw in cap.csv_rows(folder/"queries.csv", query_rows.HEADER):
        r = {k:query_rows.csv_number(raw[k], k) for k in query_rows.REQUIRED_INT}
        seq, layer, node, mesh = (r[k] for k in ("sequence", "layer", "node", "mesh"))
        require(seq in lookup and layer in query_rows.LAYERS and r["request"] == lookup[seq]["requestId"]
                and r["completion"] == frames[seq]["completion"], "Unbound query frame")
        group = groups[seq, layer]
        require(r["draw"] == len(group), "Discontinuous query draw")
        if mesh:
            ia = query_rows.csv_number(raw["iaVertices"], "iaVertices")
            primitives = query_rows.csv_number(raw["iaPrimitives"], "iaPrimitives")
            require(node in cap.ALL_NODES and mesh == (211 if node in cap.WALL_NODES else 212) and layer <= 4
                    and ia == 3*primitives == r["indexCount"] > 0 and r["instances"] == 1 and
                    r["submesh"] == r["vertexOffset"] == r["firstInstance"] == 0, "Invalid native IA evidence")
            if layer == 1:
                submission = draws[seq].get(node)
                require(submission and submission["submittedCount"] == ia and
                        all(submission[k] == r[k] for k in ("firstIndex", "mesh", "materialSlot",
                                                            "meshSlot", "meshGeneration")), "Submission and IA disagree")
            else:
                require(ia == cap.TARGETS[mesh] and not r["firstIndex"], "Shadow index range changed")
        group.append(r)
    for seq, frame in lookup.items():
        layers = {}
        require(len(groups[seq, 1]) == frame["opaqueDraws"] and
                sum(len(groups[seq, layer]) for layer in (2,3,4)) == frame["shadowDraws"],
                "Query inventory differs from presented draw totals")
        for layer in query_rows.LAYERS:
            rows = groups[seq, layer]
            require(all(r["drawCount"] == len(rows) for r in rows), "Incomplete query pass")
            if layer == 1:
                require(sorted(r["node"] for r in rows if r["mesh"]) == sorted(draws[seq]), "Missing main IA query")
            # Only the two range parameters on 211 GBuffer draws may differ.
            fields = ("geometryAsset", "materialAsset", "submesh", "mesh", "node", *query_rows.ARGS)
            identity = [[r[k] for k in fields if not (layer == 1 and r["mesh"] == 211 and
                                                      k in ("indexCount", "firstIndex"))] for r in rows]
            layers[str(layer)] = dict(draws=len(rows), identity=query_rows.signature(identity))
        result[seq] = layers
    return result


def bind(frame, tick, completion):
    require(frame["qualified"] == 1 and frame["completion"] == completion and
            frame["tick"] == tick-1 and frame["requested"] == (tick-1)//pages.STRIDE,
            f"Unbound simulation tick, page or completion at logical tick {tick}")


def optical(folder, settings, shaders, end, frames, draws, item):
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
        depth = cap.raw_pixels(folder, request)[4].view("<f4")
        require(np.isfinite(depth).all() and np.all((depth >= 0) & (depth <= 1)), "Invalid D32 values")
        evidence.append(dict(sequence=seq, telemetry=f, draws=list(draws[seq].values()), layers=layers[seq],
                             motion=vector, csm=cap.cascades(folder/f"csm-{request}.csv", allow_clear_first=True),
                             attachments=[digest(folder/f"gbuffer-{request}-{i}.bin") for i in range(5)]))
    item.update(window=window, evidence=evidence)


def compare(root, a, b, fault):
    findings = []
    for fa, fb, old, new in zip(a["window"], b["window"], a["evidence"], b["evidence"], strict=True):
        require(all(fa[key] == fb[key] for key in gorge.RENDER_REPLAY_FIELDS), "Different walkthrough view or work")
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
        if fault is not None and new["telemetry"]["requested"] == fault:
            require(scoped and all(r["page"] == fault and r["decision"] == "missing" for r in scoped),
                    "Corrupted page did not fall back to original geometry")
        findings.append(dict(tick=fa["tick"], page=new["telemetry"]["requested"], pixelDifferences=diffs,
                             csmExact=True, velocityExact=True, colorExact=True, drawIdentityExact=True,
                             selected=[r["node"] for r in scoped if r["decision"] == "selected"],
                             savedMainTriangles=sum(r["inputCount"]-r["submittedCount"] for r in scoped)//3))
    before, after = findings[0]["page"], findings[-1]["page"]
    require(after == before+1 and all(r["page"] in (before,after) for r in findings),
            "Optical window missed the page boundary")
    require(fault is None or after == fault, "Fault window never reached the rejected page")
    return findings


def timed(folder, settings, shaders, frames, draws, item):
    run_id = settings["RVX_VALIDATION_RUN_ID"]
    presented = profile.check_sample(folder, dict(runId=run_id, kind="bench", view=VIEW, shaderRoot=shaders))
    doc = read(folder/"frames.json")
    measured, sequences, _ = profile.check_bench(doc, run_id, VIEW, presented, count=MEASURED)
    require(profile.bench.WARMUP == 60 and len(sequences)+60 == pages.TICKS, "Unexpected timeline")
    for tick in range(1,61):
        warm = frames[sequences[0]-61+tick]
        bind(warm, tick, warm["completion"])
    work, route, reductions, transitions, active = [], [], [], [], []
    for seq, row in zip(sequences, doc["rows"], strict=True):
        f = frames[seq]
        bind(f, row["tick"], row["gpu"]["completionValue"])
        group = draws[seq]
        shape = sorted((r["node"], r["mesh"], r["inputCount"]) for r in group.values())
        route.append((f["tick"], f["requested"], shape))
        counters = profile.bench.scene_work(row)
        require(row["submission"] == dict(directOpaqueDraws=counters["opaqueDraws"], executedTier="Direct",
                                          indirectOpaqueBatches=0, indirectSourcePackets=0, selectedTier="Direct",
                                          tierFallbackReason="None"), "Changed submission tier or draw count")
        work.append(counters)
        reductions.append(sum(r["inputCount"]-r["submittedCount"] for r in group.values())//3)
        active.append((f["resident"], f["selected"]))
        if len(route) > 1 and route[-1][1] != route[-2][1]:
            transitions.append(dict(tick=f["tick"], page=f["requested"], resident=f["resident"],
                                    previousResident=active[-2][0], selected=f["selected"], sequence=seq))
    expected = range(60//pages.STRIDE+1, (pages.TICKS-1)//pages.STRIDE+1)
    require([r["page"] for r in transitions] == list(expected), "Missing page transition")
    if item["arm"] == "stream":
        require(sum(reductions) > 0 and any(t["resident"] == t["page"] and t["previousResident"] == t["page"]-1
                                            for t in transitions), "No active streaming or consecutive residency")
    fingerprint = read(folder/"assessment.json")["metadata"]["fingerprint"]
    require(f"deterministic-seed={gorge.SEED}" in fingerprint["renderConfiguration"].split("|"),
            "Changed deterministic timing seed")
    item.update(measured=measured, device=fingerprint["device"], fingerprint=fingerprint,
                sequences=[sequences[0], sequences[-1]], routeHash=query_rows.signature(route),
                transitions=transitions, savedMainTriangles=sum(reductions),
                selectedDraws=sum(a[1] for a in active), residentFrames=sum(a[0] >= 0 for a in active))
    return work


def timing_report(result, work):
    runs = result["runs"]
    ref = runs[0]
    require([r["arm"] for r in runs] == ["source","stream","stream","source"] and
            all(a["wallEndNs"] <= b["wallStartNs"] for a,b in zip(runs,runs[1:])), "Wrong ABBA order")
    fields = set(profile.bench.WORK_COUNTERS)-clusters.GPU_SCENE
    for item, group in zip(runs, work, strict=True):
        require(item["fingerprint"] == ref["fingerprint"] and item["routeHash"] == ref["routeHash"] and
                item["measured"]["timestampFrequency"] == ref["measured"]["timestampFrequency"],
                "Different adapter, route or timestamp clock")
        require(all(all(x[k] == y[k] for k in fields) for x,y in zip(group,work[0],strict=True)),
                "Non-geometry workload drift")
        item["memoryWorkDifferences"] = {k:sum(x[k] != y[k] for x,y in zip(group,work[0],strict=True))
                                          for k in clusters.GPU_SCENE}
    result["pairs"] = [clusters.compare_pair("source-first", runs[0], runs[1]),
                       clusters.compare_pair("stream-first", runs[3], runs[2])]


def inventory(folder):
    return {p.relative_to(folder).as_posix():digest(p) for p in folder.rglob("*") if p.is_file()}


def check_control(name, result, pins, manifest, shaders):
    root = HOME/name
    path = root/"result.json"
    require(root.resolve(strict=True) == root, "Redirected control")
    pins[path] = digest(path)
    control = read(path)
    require(control["passed"] is True and control["kind"] == "capture" and
            all(control[k] == result[k] for k in ("schema", "sourceCommit", "packSha256", "stockSha256", "runner")) and
            [r["tick"] for r in control["comparisons"]] == [t for end in WINDOWS for t in range(end-2,end+1)]
            and any(r["savedMainTriangles"] > 0 for r in control["comparisons"]), "Missing matching optical control")
    require([r["tag"] for r in control["runs"]] == [f"{end}-{arm}" for end in WINDOWS for arm in ("source","stream")],
            "Wrong control runs")
    require(re.fullmatch(gorge.NAME_PATTERN, control["host"]) and control["pack"] == result["pack"],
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
        require(Path(launch_record["executable"]) == host/"GorgeWalk.exe" and
                launch_record["inputPins"][str(host/"GorgeWalk.exe")] ==
                build["imageSHA256"] == pins[host/"GorgeWalk.exe"] and
                settings["RVX_VALIDATION_SOURCE_COMMIT"] == result["sourceCommit"] and
                settings["RVX_WALK_MODE"] == arm and settings["RVX_WALK_SHA256"] == manifest["indexSha256"],
                "Wrong optical execution identity")
        frames, draws = trace(numbers(directory/"frames.csv", FRAMES), numbers(directory/"draws.csv", DRAWS),
                              read(directory/"walk.json"), manifest, arm)
        replay = dict(tag=run["tag"])
        optical(directory, settings, shaders, int(end), frames, draws, replay)
        if arm == "source":
            baseline = replay
        else:
            rerun.extend(compare(root, baseline, replay, None))
    require(rerun == control["comparisons"], "Optical control does not reproduce")
    result.update(control=name, controlSha256=pins[path])


def damage(original, destination, record):
    shutil.copyfile(original, destination)
    pos = record["offset"]+record["size"]-1
    with destination.open("r+b") as f:
        f.seek(pos)
        byte = f.read(1)
        require(len(byte) == 1, "Truncated fault target")
        f.seek(pos)
        f.write(bytes([byte[0] ^ 1]))
    return pos


def main(tag, host, pack, kind, control=None):
    timing = kind == "timing"
    tags = [tag, host, pack] + ([control] if control else [])
    require(__debug__ and Path.cwd().resolve() == ROOT and HOME.resolve() == HOME and
            bool(control) == timing and len(tags) == len(set(tags)) and
            all(re.fullmatch(gorge.NAME_PATTERN, word) for word in tags), "Invalid walk request")
    root, location = HOME/tag, HOME/pack
    root.mkdir()
    result = dict(schema=SCHEMA, kind=kind, host=host, pack=pack, passed=False, runs=[], comparisons=[])
    try:
        manifest, exe, shaders, pins = inputs(host, pack, timing)
        commit = gorge.revision()
        result.update(sourceCommit=commit, runner=digest(__file__), stockSha256=pins[STOCK],
                      packSha256=pins[location/"manifest.json"], hostSha256=pins[HOME/host/"result.json"])
        damaged = None
        if timing:
            check_control(control, result, pins, manifest, shaders)
            result.update(measuredIntervals=MEASURED, warmup=60)
        elif kind == "fault":
            damaged = root/"damaged.bin"
            result["faultOffset"] = damage(location/"pages.bin", damaged, manifest["pages"][FAULT_PAGE])
            pins[damaged] = digest(damaged)
            require(pins[damaged] != manifest["pagesSha256"], "Corruption injection failed")
            result.update(faultPage=FAULT_PAGE, damagedSha256=pins[damaged])
        work = []
        for end in ((None,) if timing else WINDOWS[-1:] if damaged else WINDOWS):
            arms = ("source", "stream", "stream", "source") if timing else ("source", "stream")
            for i, arm in enumerate(arms):
                folder = root/f"{i if timing else end}-{arm}"
                item = dict(tag=folder.name, arm=arm)
                result["runs"].append(item)
                fault = FAULT_PAGE if damaged and arm == "stream" else None
                settings, start, finish = launch(folder, exe, shaders, pins, commit, location, arm, end,
                                                 damaged if fault is not None else None)
                report = read(folder/"walk.json")
                item.update(wallStartNs=start, wallEndNs=finish, upload=report)
                frames, draws = trace(numbers(folder/"frames.csv", FRAMES), numbers(folder/"draws.csv", DRAWS),
                                      report, manifest, arm, fault)
                item["decisions"] = dict(Counter(r["decision"] for g in draws.values() for r in g.values()))
                if timing:
                    require(not any((folder/name).exists() for name in ("queries.csv","velocity.csv","native.json"))
                            and not list(folder.glob("gbuffer-*")), "Capture artifacts on timing path")
                    work.append(timed(folder, settings, shaders, frames, draws, item))
                else:
                    optical(folder, settings, shaders, end, frames, draws, item)
                item["files"] = inventory(folder)
            if not timing:
                result["comparisons"].extend(compare(root, *result["runs"][-2:], fault))
        if timing:
            timing_report(result, work)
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


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--host", required=True)
    parser.add_argument("--pack", required=True)
    parser.add_argument("--kind", choices=("capture","fault","timing"), required=True)
    parser.add_argument("--control")
    main(**vars(parser.parse_args()))
