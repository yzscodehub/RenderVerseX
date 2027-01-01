"""Six independent source-only Gorge process launches. Diagnostic timing only."""
import argparse
from collections import Counter, defaultdict
import csv
from itertools import combinations
from pathlib import Path
import re
from statistics import mean, median
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0,str(HERE.parent))
import run_live as live
from run_live import HOME, ROOT, digest, read, require, verify_pins

RUNS = 6
COUNT = 2049
FIELDS = ("sequence acceptedNs process thread beginGroup beginCpu beginClass beginPriority beginCycles "
          "endGroup endCpu endClass endPriority endCycles timeNs kernel100ns user100ns").split()
MEMORY = {"gpuSceneUploadBytes","gpuSceneAllocationBytes"}
ALLOCATION = re.compile(r"GPUScene: allocated set=(\d+) version=(\d+) tooSmall=(\d+) "
                        r"unusable=(\d+) awaitingCompletion=(\d+) recycled=(true|false)")


def samples(stream):
    reader = csv.reader(stream,strict=True)
    require(next(reader,None)==FIELDS,"Unexpected CPU header")
    result = {}
    prior = checkpoint = None
    classes = {}
    for fields in reader:
        require(len(result)<8192 and len(fields)==len(FIELDS) and
                all(re.fullmatch(r"[0-9]{1,20}",s) for s in fields),"Bad CPU observation")
        r = dict(zip(FIELDS,map(int,fields),strict=True))
        seq = r["sequence"]
        require(all(x<2**64 for x in r.values()) and seq>0 and r["acceptedNs"]>0 and
                0<r["process"]<2**32 and 0<r["thread"]<2**32 and
                0<r["beginCycles"]<=r["endCycles"],"Invalid CPU identity or counter")
        if prior:
            require(seq>prior["sequence"] and r["beginCycles"]>=prior["endCycles"] and
                    all(r[k]==prior[k] for k in ("process","thread")),"Changed render owner or regressed counter")
        for side in ("begin","end"):
            cpu = r[side+"Group"],r[side+"Cpu"]
            kind = r[side+"Class"]
            require(cpu[0]<65536 and cpu[1]<64 and kind<256 and r[side+"Priority"]==0 and
                    classes.setdefault(cpu,kind)==kind,"Invalid processor class or non-normal priority")
        if seq%64==0:
            require(r["timeNs"]>0 and r["kernel100ns"]+r["user100ns"]>0,"Missing thread-time checkpoint")
            if checkpoint:
                require(r["timeNs"]>checkpoint["timeNs"] and
                        all(r[k]>=checkpoint[k] for k in ("kernel100ns","user100ns")),
                        "Thread-time checkpoint regressed")
            checkpoint = r
        else:
            require(not any(r[k] for k in ("timeNs","kernel100ns","user100ns")),"Unexpected thread-time checkpoint")
        result[seq] = prior = r
    require(result,"No CPU observations")
    return result


def label(row):
    return f'{row["beginClass"]}->{row["endClass"]}'


def summary(group):
    cycles = [s["endCycles"]-s["beginCycles"] for s,f in group]
    times = [f["cpuNs"]["accepted"] for _,f in group]
    overhead = [f["cpuNs"]["accepted"]-s["acceptedNs"] for s,f in group]
    return dict(frames=len(group),meanAcceptedMs=mean(times)/1.e6,medianAcceptedMs=median(times)/1.e6,
                medianInnerMs=median(s["acceptedNs"] for s,_ in group)/1.e6,
                medianOuterMinusInnerNs=median(overhead),maxOuterMinusInnerNs=max(overhead),
                medianThreadCycles=median(cycles),
                medianGpuMs=median(f["gpu"]["terminalCriticalPathMs"] for s,f in group),
                cpuAboveGpu=sum(f["cpuNs"]["accepted"]/1.e6 > f["gpu"]["terminalCriticalPathMs"] for _,f in group),
                differentProcessor=sum((s["beginGroup"],s["beginCpu"])!=(s["endGroup"],s["endCpu"])
                                       for s,f in group),
                medianPhaseMs={k:median(f["cpuNs"][k] for _,f in group)/1.e6 for k in group[0][1]["cpuNs"]})


def correlate(observations, rows):
    pairs, windows = [], []
    grouped = defaultdict(list)
    previous = None
    for f in rows:
        seq = f["sourceFrameSequence"]
        # RenderThreadRuntime replaces acceptedFrameTotal with the outer
        # consumeEnd-consumeStart. The probe encloses RenderSubsystem only.
        require(seq in observations and (not pairs or seq>pairs[-1][0]["sequence"]) and
                max(v for k,v in f["cpuNs"].items() if k!="accepted") <=
                observations[seq]["acceptedNs"] <= f["cpuNs"]["accepted"],
                "Missing, reordered or non-nested accepted frame")
        row = observations[seq]
        pairs.append((row,f))
        grouped[label(row)].append((row,f))
        if row["timeNs"]:
            if previous:
                require(seq==previous["sequence"]+64,"Incomplete thread-time window")
                wall = row["timeNs"]-previous["timeNs"]
                cpu = 100*sum(row[k]-previous[k] for k in ("kernel100ns","user100ns"))
                windows.append(dict(firstTick=f["tick"]-63,lastTick=f["tick"],elapsedNs=wall,
                                    threadNs=cpu,threadShare=cpu/wall,
                                    classes=dict(Counter(label(s) for s,_ in pairs[-64:]))))
            previous = row
    require(pairs,"Empty measured observation window")
    first = pairs[0][0]
    return dict(process=first["process"],thread=first["thread"],allFrames=summary(pairs),
                byClassEndpoints={k:summary(v) for k,v in grouped.items()},threadWindows=windows,
                allocations=dict(Counter(f["work"]["gpuSceneAllocationBytes"] for f in rows)),
                uploadFrames=sum(f["work"]["gpuSceneUploadBytes"]>0 for f in rows),
                totalUploadBytes=sum(f["work"]["gpuSceneUploadBytes"] for f in rows))


def full_source(frames,draws,observations):
    counts = Counter()
    for seq,f in frames.items():
        require(seq in observations and f["requested"]==f["resident"]==-1 and
                not f["selected"] and not f["buffer"],"Unexpected stream or missing CPU observation")
        for r in draws[seq].values():
            mesh = r["mesh"]
            require(mesh in live.cap.TARGETS and r["decision"]==("source" if mesh==211 else "control") and
                    r["originalBuffer"]==r["boundBuffer"] and r["inputCount"]==r["submittedCount"]==
                    live.cap.TARGETS[mesh] and r["firstIndex"]==0,"Not a full-range source draw")
            counts[mesh] += 1
    require(set(counts)=={211,212},"Missing source or control draws")
    return dict(counts)


def compare(left,right):
    selected = []
    for a,b in zip(left,right,strict=True):
        require(a["tick"]==b["tick"] and a["submission"]==b["submission"] and
                a["work"].keys()==b["work"].keys() and
                all(a["work"][k]==b["work"][k] for k in a["work"].keys()-MEMORY),"A/A work mismatch")
        if a["work"]["gpuSceneUploadBytes"]==b["work"]["gpuSceneUploadBytes"]==0:
            selected.append((a,b))
    require(selected,"No paired zero-upload frames")
    return dict(zeroUploadFrames=len(selected),
                allocationDifferences=sum(a["work"]["gpuSceneAllocationBytes"]!=b["work"]["gpuSceneAllocationBytes"]
                                          for a,b in zip(left,right)),
                medianCpuRatio={k:median(a["cpuNs"][k]/b["cpuNs"][k] for a,b in selected if b["cpuNs"][k])
                                for k in left[0]["cpuNs"] if any(b["cpuNs"][k] for _,b in selected)},
                medianGpuRatio=median(a["gpu"]["terminalCriticalPathMs"]/b["gpu"]["terminalCriticalPathMs"]
                                      for a,b in selected))


def inspect(folder,settings,shaders,src,item):
    log = (folder/"stdout.log").read_text(encoding="utf8")
    require("Render worker running at normal thread priority" in log and
            "Performance CPU sets" not in log and "selected performance-class CPU sets" not in log and
            not any((folder/p).exists() for p in ("velocity.csv","queries.csv","native.json")) and
            not list(folder.glob("gbuffer-*")),"Unexpected scheduling or capture mode")
    decisions = ALLOCATION.findall(log)
    require(decisions and len(decisions)==log.count("GPUScene: allocated set="),"Missing GPUScene allocation log")
    item["setDecisions"] = [dict(slot=int(i),version=int(v),tooSmall=int(t),unusable=int(u),
                                 awaitingCompletion=int(p),recycled=r=="true") for i,v,t,u,p,r in decisions]
    report = read(folder/"live.json")
    frames,draws = live.trace(live.numbers(folder/"frames.csv",live.FRAMES),
                              live.numbers(folder/"draws.csv",live.DRAWS),report,src,"source")
    item["upload"] = report
    live.timed(folder,settings,shaders,frames,draws,item)
    rows = read(folder/"frames.json")["rows"]
    require(len(rows)==COUNT and all(r["gpu"]["terminalCriticalPathMs"]>0 for r in rows),
            "Missing hardware timestamps")
    # Reuse the ordinary checks, not its FPS result or its qualification.
    measured = item.pop("measured")
    item["timestampFrequency"] = measured["timestampFrequency"]
    item["intervalP95Ms"] = measured["presentReturnIntervalMs"]["p95"]
    with (folder/"cpu.csv").open("r",encoding="ascii",newline="") as stream:
        observed = samples(stream)
    item["fullDrawCountsIncludingPreroll"] = full_source(frames,draws,observed)
    item["cpu"] = correlate(observed,rows)
    final = read(folder/"sample.json")["renderDiagnostics"]
    item["finalSets"] = final["gpuSceneCurrentBufferSetCount"]
    item["finalAllocationBytes"] = final["gpuSceneAllocationBytes"]
    require(item["finalSets"]==sum(not a["recycled"] for a in item["setDecisions"]) and
            item["finalAllocationBytes"]==rows[-1]["work"]["gpuSceneAllocationBytes"],
            "GPUScene allocation log disagrees with final state")
    return rows


def main(tag,host,archive):
    require(__debug__ and Path.cwd().resolve()==ROOT and HOME.resolve()==HOME and
            len({tag,host,archive})==3 and all(re.fullmatch(live.gorge.NAME_PATTERN,t) for t in (tag,host,archive)),
            "Expected independent local tags")
    root = HOME/tag
    location = live.audit_pages.INPUT/archive/"geometry.rvpages"
    root.mkdir()
    runs = []
    result = dict(schema="RVX.Gorge.CpuReplay.v1",diagnostic=True,passed=False,runs=runs,host=host,archive=archive,
                  scope="Six source-only processes. No optical qualification or regular FPS inference. "
                        "Processor endpoints do not prove continuous placement. Thread cycles are not frequency. "
                        "Thread-time windows include inter-frame work. Visibility is nested in frameApply. "
                        "Accepted is the outer consume interval. Inner is the instrumented subsystem interval.",
                  pairScope="All unordered pairs, earlier divided by later, on same-tick zero-upload rows.")
    try:
        src,exe,shaders,pins = live.inputs(host,location,True)
        build = read(HOME/host/"result.json")
        for p in (HERE/"Samples.h",HERE/"build_cpu.py"):
            require(build["sources"].get(str(p))==digest(p),"Wrong CPU observation host")
        pins[Path(__file__).resolve()] = digest(Path(__file__).resolve())
        commit = live.gorge.revision()
        result.update(sourceCommit=commit,hostSha256=pins[HOME/host/"result.json"],imageSha256=pins[exe],
                      stockSha256=pins[live.STOCK],archiveSha256=pins[location],runner=digest(__file__))
        verify_pins(pins)
        tables = []
        for index in range(RUNS):
            folder = root/f"{index}-source"
            item = dict(tag=folder.name,arm="source")
            runs.append(item)
            settings,start,end = live.launch(folder,exe,shaders,pins,commit,location,"source",None,12)
            item.update(wallStartNs=start,wallEndNs=end)
            record = read(folder/"launch.json")
            require(record["settings"]==settings and record["executable"]==str(exe) and
                    record["inputPins"]=={str(p):v for p,v in pins.items()} and
                    settings["RVX_LIVE_MODE"]=="source" and not any(k.startswith("RVX_SHOWCASE_") for k in settings),
                    "Unbound CPU launch")
            tables.append(inspect(folder,settings,shaders,src,item))
            require(all(item[k]==runs[0][k] for k in ("routeHash","fingerprint","device","timestampFrequency"))
                    and (not index or runs[-2]["wallEndNs"]<=start<end),"Changed view, clock, adapter or run order")
            item["files"] = live.inventory(folder)
            print(folder.name,item["cpu"]["allFrames"],flush=True)
        result["pairs"] = [dict(earlier=i,later=j,**compare(tables[i],tables[j])) for i,j in combinations(range(RUNS),2)]
        verify_pins(pins)
        require(live.gorge.revision()==commit and all(live.inventory(root/r["tag"])==r["files"] for r in runs),
                "Changed revision or CPU observations")
        result["passed"] = True
    except Exception as exc:
        result["error"] = f"{type(exc).__name__}: {exc}"
        raise
    finally:
        live.write(root/"result.json",result)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--host",required=True)
    parser.add_argument("--archive",required=True)
    main(**vars(parser.parse_args()))
