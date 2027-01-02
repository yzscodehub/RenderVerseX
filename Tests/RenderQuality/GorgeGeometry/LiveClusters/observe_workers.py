"""Use the stock render-owner samples. This diagnostic series never qualifies presentation speed."""
from collections import defaultdict
from pathlib import Path
import sys

from audit_pages import ROOT, require

TOOLS = ROOT/"Samples/RenderVerseSamples/Tools"
sys.path.insert(0,str(TOOLS))
import compare_render_workers as workers


def inspect(document, run_id, presented, profile, view, velocity):
    rows = velocity.require_timeline(document["rows"])
    summary = workers.observe(rows,"normal")
    groups = defaultdict(list)
    for frame in rows:
        raw = frame["graphSetup"]
        require(raw["sequence"]==frame["sourceFrameSequence"] and "events" in raw,
                "Missing setup frame binding")
        worker = raw["worker"]
        # Check the ordinary creation and owner timing schema separately
        # from the six independently verified CPU samples.
        velocity.check_trace_row({**frame, "graphSetup":{k:v for k,v in raw.items() if k!="worker"}})
        points = worker["points"]
        classes = {p["efficiencyClass"] for p in points.values()}
        require(min(classes)>=0, "Unknown CPU class")
        label = ",".join(str(x) for x in sorted(classes))
        groups[label].append(frame)
    # The ordinary benchmark rejects all diagnostic fields by design. Use
    # its common work/clock envelope, discarding its FPS summary entirely.
    shared = {**document,"rows":[{k:v for k,v in row.items() if k not in velocity.TRACE_KEYS} for row in rows]}
    clocks, sequences,_ = profile.check_bench(shared,run_id,view,presented,count=len(rows))
    measured = {}
    for label,group in groups.items():
        cycles = []
        for frame in group:
            points = frame["graphSetup"]["worker"]["points"]
            cycles.append(points["end"]["threadCycles"]-points["apply"]["threadCycles"])
        measured[label] = dict(count=len(group),meanCycles=sum(cycles)/len(group),
                               aboveBudget=sum(r["cpuNs"]["accepted"]>16670000 for r in group),
                               meanCpuMs={phase:sum(r["cpuNs"][phase] for r in group)/len(group)/1.e6 for phase in
                                          ("accepted","frameApply","visibility","graphBuild","graphRecord","submit")})
    return dict(diagnostic=True,classes=measured,worker=summary,timestampFrequency=clocks["timestampFrequency"]),sequences


def compare(result, work):
    runs = result["runs"]
    require([r["arm"] for r in runs]==["source","stream","stream","source"] and
            all(a["wallEndNs"]<=b["wallStartNs"] for a,b in zip(runs,runs[1:])), "Wrong worker order")
    require(all(r["measured"]["diagnostic"] and "meanFps" not in r["measured"] for r in runs),
            "Mixed diagnostic and benchmark output")
    ref = runs[0]
    for item,rows in zip(runs,work,strict=True):
        require(all(item[k]==ref[k] for k in ("routeHash","fingerprint","device")) and
                item["measured"]["timestampFrequency"]==ref["measured"]["timestampFrequency"],
                "Changed worker observation inputs")
        fields = {"gpuSceneUploadBytes","gpuSceneAllocationBytes"}
        require(all(x.keys()==y.keys() and all(x[k]==y[k] for k in x if k not in fields)
                    for x,y in zip(work[0],rows,strict=True)), "Worker workload changed")
        item["memoryWorkDifferences"] = {k:sum(x[k]!=y[k] for x,y in zip(work[0],rows,strict=True)) for k in fields}
    result["scope"] = "Six CPU samples per frame. No residency duration, frame-rate attribution or affinity change."
