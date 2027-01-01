"""Reverse the authored-walk timing order, retaining the original optical controls."""

import argparse
from collections import Counter
from pathlib import Path
import re

import replay as r
from replay import HOME, ROOT, STOCK, digest, read, require, write

ABBA = ("source","stream","stream","source")
BAAB = tuple("source" if arm=="stream" else "stream" for arm in ABBA)
PIN_FIELDS = ("sourceCommit","runner","stockSha256","packSha256","hostSha256","controlSha256")


def checked_tag(tag):
    require(re.fullmatch(r.gorge.NAME_PATTERN,tag) and (HOME/tag).resolve() == HOME/tag, "Foreign walk tag")
    return HOME/tag


def validate_order(runs, order):
    require(tuple(x["arm"] for x in runs) == order and
            all(x["tag"] == f"{i}-{order[i]}" and 0<x["wallStartNs"]<x["wallEndNs"]
                for i,x in enumerate(runs)) and
            all(a["wallEndNs"] <= b["wallStartNs"] for a,b in zip(runs,runs[1:])), "Unexpected execution order")


def load_forward(name):
    directory = checked_tag(name)
    doc = read(directory/"result.json")
    require(doc["schema"]==r.SCHEMA and doc["kind"]=="timing" and doc["passed"] is True and
            doc["measuredIntervals"] == r.MEASURED and doc["warmup"]==60, "No complete positive walk")
    validate_order(doc["runs"],ABBA)
    for item in doc["runs"]:
        path = directory/item["tag"]
        require(path.resolve()==path and r.inventory(path)==item["files"], "Forward evidence has drifted")
    return doc


def setup(doc):
    for key in ("host","pack","control"):
        checked_tag(doc[key])
    manifest, exe, shaders, pins = r.inputs(doc["host"],doc["pack"],True)
    location = HOME/doc["pack"]
    actual = dict(sourceCommit=r.gorge.revision(), runner=digest(r.__file__), stockSha256=pins[STOCK],
                  packSha256=pins[location/"manifest.json"], hostSha256=pins[HOME/doc["host"]/"result.json"],
                  schema=r.SCHEMA, pack=doc["pack"])
    r.check_control(doc["control"],actual,pins,manifest,shaders)
    require(all(doc[k] == actual[k] for k in PIN_FIELDS), "Forward control no longer bound")
    return manifest,exe,shaders,pins


def match_run(baseline, item, expected, actual):
    require(all(baseline[k] == item[k] for k in ("routeHash","fingerprint","device")) and
            baseline["measured"]["timestampFrequency"] == item["measured"]["timestampFrequency"],
            "Device, clock, route or configuration changed")
    keys = set(r.profile.bench.WORK_COUNTERS)-r.clusters.GPU_SCENE
    require(all(all(x[k]==y[k] for k in keys) for x,y in zip(expected,actual,strict=True)),
            "Non-geometry work changed")
    return {k:sum(x[k]!=y[k] for x,y in zip(expected,actual,strict=True)) for k in sorted(r.clusters.GPU_SCENE)}


def main(tag, forward):
    require(__debug__ and Path.cwd().resolve()==ROOT and HOME.resolve()==HOME and tag!=forward, "Invalid walk root")
    doc = load_forward(forward)
    manifest, exe, shaders, pins = setup(doc)
    root, source = checked_tag(tag), HOME/forward
    pins[Path(__file__).resolve()] = digest(__file__)
    pins[source/"result.json"] = digest(source/"result.json")
    root.mkdir()
    result = {k:doc[k] for k in (*PIN_FIELDS,"schema","kind","host","pack","control","measuredIntervals","warmup")}
    result.update(passed=False, order="BAAB", forward=forward, forwardSha256=pins[source/"result.json"],
                  reverseDriver=digest(__file__), runs=[])
    try:
        baseline = doc["runs"][0]
        expected = [r.profile.bench.scene_work(row) for row in read(source/baseline["tag"]/"frames.json")["rows"]]
        for i,arm in enumerate(BAAB):
            directory = root/f"{i}-{arm}"
            settings,start,end = r.launch(directory,exe,shaders,pins,doc["sourceCommit"],HOME/doc["pack"],arm,None,None)
            report = read(directory/"walk.json")
            frames,draws = r.trace(r.numbers(directory/"frames.csv",r.FRAMES), r.numbers(directory/"draws.csv",r.DRAWS),
                                   report,manifest,arm)
            item = dict(arm=arm,tag=directory.name,wallStartNs=start,wallEndNs=end,upload=report,
                        decisions=dict(Counter(x["decision"] for g in draws.values() for x in g.values())))
            require(not any((directory/n).exists() for n in ("queries.csv","velocity.csv","native.json")) and
                    not list(directory.glob("gbuffer-*")), "Instrumentation on reverse timing run")
            work = r.timed(directory,settings,shaders,frames,draws,item)
            item["memoryWorkDifferences"] = match_run(baseline,item,expected,work)
            item["files"] = r.inventory(directory)
            result["runs"].append(item)
        runs = result["runs"]
        validate_order(runs,BAAB)
        result["pairs"] = [r.clusters.compare_pair("stream-first",runs[1],runs[0]),
                           r.clusters.compare_pair("source-first",runs[2],runs[3])]
        r.verify_pins(pins)
        require(r.gorge.revision()==doc["sourceCommit"] and
                all(r.inventory(root/item["tag"])==item["files"] for item in runs), "Reverse evidence drift")
        result["passed"] = True
    except Exception as exc:
        result["error"] = str(exc)
        raise
    finally:
        write(root/"result.json",result)
    print("Verified reversed order",result["pairs"],flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--forward", required=True)
    main(**vars(parser.parse_args()))
