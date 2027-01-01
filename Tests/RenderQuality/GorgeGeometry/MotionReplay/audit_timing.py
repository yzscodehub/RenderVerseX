"""Rebuild eight measured walks and isolate changes in GPUScene work and submitted ranges."""

import argparse
from pathlib import Path

import replay as r
import reverse
from replay import HOME, ROOT, digest, read, require, write
import numpy as np


def measured_ticks(rows, frames, draws):
    result = []
    for row in rows:
        seq = row["sourceFrameSequence"]
        f, group = frames[seq], draws[seq]
        r.bind(f,row["tick"],row["gpu"]["completionValue"])
        # Slots and physical resource instance IDs are process-local. The
        # earlier per-run trace check binds these to the real upload and page.
        order = sorted((item["node"],item["mesh"],item["inputCount"]) for item in group.values())
        submitted = sorted((item["node"],item["submittedCount"],item["firstIndex"],item["decision"])
                           for item in group.values())
        saved = sum(d["inputCount"]-d["submittedCount"] for d in group.values())//3
        result.append(dict(tick=row["tick"], page=f["requested"], resident=f["resident"],
                           population=order, submitted=submitted, saved=saved,
                           work=r.profile.bench.scene_work(row), present=row["presentIntervalNs"]/1.e6,
                           gpu=row["gpu"]["terminalCriticalPathMs"],cpu=row["cpuNs"]["accepted"]/1.e6,
                           graph=row["cpuNs"]["graphBuild"]/1.e6, record=row["cpuNs"]["graphRecord"]/1.e6))
    return result


def timing(rows):
    if not rows:
        return dict(count=0)
    result = dict(count=len(rows), savedTriangles=sum(x["saved"] for x in rows))
    for metric in ("present","gpu","cpu","graph","record"):
        values = [r[metric] for r in rows]
        result[metric] = dict(mean=float(np.mean(values)),p95=float(np.percentile(values,95)),
                              p99=float(np.percentile(values,99)),worst=max(values))
    result["fps"] = 1000/result["present"]["mean"]
    return result


def paired(reference, candidate):
    memory = r.clusters.GPU_SCENE
    differences = {k:[] for k in sorted(memory)}
    groups = {k:([],[]) for k in ("all","matchingGpuScene","changedGpuScene","shortened","full")}
    require(len(reference)==len(candidate)>0, "Missing measured tick")
    for a,b in zip(reference,candidate,strict=True):
        require(all(a[k]==b[k] for k in ("tick","page","population")) and a["saved"]==0 and b["saved"]>=0,
                "Different target population or invalid saving")
        require(a["work"].keys()==b["work"].keys() and
                all(a["work"][k]==b["work"][k] for k in a["work"] if k not in memory),
                "Unpaired scene work")
        changed = False
        for field in memory:
            if a["work"][field]!=b["work"][field]:
                differences[field].append(a["tick"])
                changed = True
        for name in ("all", "changedGpuScene" if changed else "matchingGpuScene",
                     "shortened" if b["saved"] else "full"):
            groups[name][0].append(a)
            groups[name][1].append(b)
    return dict(differences=differences, groups={k:dict(source=timing(a),stream=timing(b))
                                                for k,(a,b) in groups.items()})


def stream_signature(rows):
    return r.query_rows.signature([(v["tick"],v["resident"],v["submitted"]) for v in rows])


def rebuild(root, doc, item, manifest, exe, shaders):
    path = root/item["tag"]
    require(path.resolve()==path and r.inventory(path)==item["files"], "Changed timing file")
    header = read(path/"launch.json")
    settings = header["settings"]
    args = r.profile.arguments(path,shaders,"bench",r.VIEW)
    args[args.index("--frames")+1] = str(r.MEASURED)
    require(args == header["args"] and Path(header["executable"]) == exe and
            Path(header["workDirectory"]) == path and header["inputPins"][str(exe)] == digest(exe) and
            settings["RVX_WALK_MODE"]==item["arm"] and settings["RVX_WALK_SHA256"]==manifest["indexSha256"] and
            settings["RVX_VALIDATION_SOURCE_COMMIT"]==doc["sourceCommit"] and
            settings["RVX_VALIDATION_RUN_ID"]==f"n0-{root.name}-{path.name}" and
            Path(settings["RVX_WALK_REPORT"])==path/"draws.csv" and
            Path(settings["RVX_WALK_INDEX"])==HOME/doc["pack"]/"index.bin" and
            Path(settings["RVX_WALK_PAGES"])==HOME/doc["pack"]/"pages.bin", "Foreign timing inputs")
    require(read(path/"walk.json")==item["upload"],"Walk summary drift")
    frames,draws = r.trace(r.numbers(path/"frames.csv",r.FRAMES),r.numbers(path/"draws.csv",r.DRAWS),
                           item["upload"],manifest,item["arm"])
    rebuilt = {"arm":item["arm"]}
    r.timed(path,settings,shaders,frames,draws,rebuilt)
    require(all(item[k] == value for k,value in rebuilt.items()), "Benchmark summary disagrees with raw evidence")
    rows = measured_ticks(read(path/"frames.json")["rows"],frames,draws)
    require(len(rows)==r.MEASURED and sum(x["saved"] for x in rows)==item["savedMainTriangles"],
            "Incomplete benchmark replay")
    return rows


def audit(tag, forward, reverse_tag):
    require(__debug__ and Path.cwd().resolve() == ROOT and len({tag,forward,reverse_tag})==3,
            "Expected a fresh local report")
    root = reverse.checked_tag(tag)
    paths = [reverse.checked_tag(v) for v in (forward,reverse_tag)]
    a = reverse.load_forward(forward)
    b = read(paths[1]/"result.json")
    require(b["passed"] and b["order"] == "BAAB" and b["forward"] == forward and
            b["forwardSha256"] == digest(paths[0]/"result.json") and
            b["reverseDriver"] == digest(reverse.__file__) and
            all(a[k] == b[k] for k in (*reverse.PIN_FIELDS,"schema","kind","host","pack","control")),
            "Unrelated reverse-order document")
    reverse.validate_order(b["runs"],reverse.BAAB)
    manifest,exe,shaders,pins = reverse.setup(a)
    summary = dict(schema="RVX.Gorge.Walk.Audit.v1", pairs=[], inputs={}, runs=[], driver=digest(__file__))
    signatures = set()
    reference_work = None
    for origin,doc in zip(paths,(a,b),strict=True):
        summary["inputs"][origin.name] = digest(origin/"result.json")
        ticks = []
        for item in doc["runs"]:
            rows = rebuild(origin,doc,item,manifest,exe,shaders)
            actual = [row["work"] for row in rows]
            if reference_work is None:
                reference_work = actual
            differences = reverse.match_run(a["runs"][0],item,reference_work,actual)
            require(differences == item["memoryWorkDifferences"], "GPUScene deltas disagree with raw reports")
            signature = stream_signature(rows)
            if item["arm"]=="stream":
                signatures.add(signature)
            summary["runs"].append(dict(name=origin.name+"/"+item["tag"], mode=item["arm"], signature=signature,
                                        active=sum(x["saved"]>0 for x in rows), timing=timing(rows)))
            ticks.append(rows)
        for i in (0,2):
            j,k = (i,i+1) if doc["runs"][i]["arm"]=="source" else (i+1,i)
            result = paired(ticks[j],ticks[k])
            result.update(order=doc["runs"][i]["arm"]+"-first",tag=origin.name,
                          source=doc["runs"][j]["tag"],stream=doc["runs"][k]["tag"])
            summary["pairs"].append(result)
    summary.update(passed=True,sameStreamWork=len(signatures)==1)
    r.verify_pins(pins)
    require(all(summary["inputs"][p.name]==digest(p/"result.json") for p in paths), "Timing report changed")
    root.mkdir()
    write(root/"result.json",summary)
    print("Exact stream submissions across orders",summary["sameStreamWork"])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--forward", required=True)
    parser.add_argument("--reverse", required=True)
    args = parser.parse_args()
    audit(args.tag,args.forward,args.reverse)
