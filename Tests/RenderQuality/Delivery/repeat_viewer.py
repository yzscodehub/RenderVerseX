"""Package the verified launch records for the local 5.6c viewer."""
import argparse
import base64
import json
from pathlib import Path
import re

import numpy as np

import gorge_sampling as audit
from matrix import checked_bytes, digest, expect, parse, require
import scene_transport as scene
import station_startup as launch


def read_report(root, ledger, label):
    group, = [f for f in ledger["features"] if f["id"] == "gfx-24"]
    task, = [t for t in group["verification"] if t["id"] == label]
    receipt, = [r for r in group["evidence"] if r["verificationId"] == label]
    path = root / (label+".json")
    relative = path.relative_to(scene.ROOT).as_posix()
    expect(task, required=True, expectedArtifact=relative)
    expect(receipt, command=task["command"], artifact=relative)
    doc = parse(checked_bytes(path, receipt["artifactSha256"]))
    expect(doc, evidenceComplete=True)
    expect(receipt, exitCode=0 if doc["passed"] else 1, result="passed" if doc["passed"] else "failed")
    return doc


def tracks(series, api, ledger):
    rows = []
    for result in series["runs"]:
        name = result["label"]
        trace, pin = audit.registered(launch.ROOT / (name+"-trace.json"), ledger, name)
        require(result == launch.read(name, api, ledger) and pin == result["timelineSha256"], "Changed startup")
        events = trace["events"]
        zero, = [e["timestampNs"] for e in events if e["name"] == "SetupReturned"]
        publish, work, workers = {}, [], {}
        for event in events:
            stage = event["name"]
            if stage not in ("CPUPublishCommitted", "ResourcePrepare"):
                continue
            key = event["attributes"]["requestedPath"].split("/")[3]
            at = (event["timestampNs"] - zero) / 1e6
            if stage == "CPUPublishCommitted":
                publish[key] = at
            else:
                thread = workers.setdefault(event["threadId"], len(workers))
                work.append([key, thread, at, event["durationNs"] / 1e6])
        rows.append(dict(ms=result["setupToReadyMs"], frame=result["firstReadyFrame"], revision=result["revision"],
                         overlap=result["workerOverlapMs"], workers=len(workers), label=name,
                         spans=[[k, t, at, dur, publish[k]] for k, t, at, dur in work]))
    return dict(median=series["medianReadyMs"], rows=rows)


def tile_density(frame, reference, trial):
    a = audit.read_rgb(reference, frame)
    other, = [x for x in trial["frames"] if x["tick"] == frame["tick"]]
    b = audit.read_rgb(trial, other)
    error = np.abs(a.astype(np.int16)-b)
    changed = np.any(error != 0, axis=2)
    counts = changed.reshape(45, 32, 80, 32).sum(axis=(1, 3)).astype("<u2")
    return dict(pixels=int(counts.sum()), peak=int(error.max()),
                bins=base64.b64encode(counts.tobytes()).decode("ascii") if counts.any() else "")


def comparison(data, index):
    a, b = data["observations"][0], data["observations"][index]
    paired = data["comparisons"][index-1]
    expect(paired, trial=b["run"])
    result = []
    for x, y, item in zip(a["frames"], b["frames"], paired["frames"], strict=True):
        expect(y, tick=x["tick"])
        expect(item, tick=x["tick"])
        checks = item["checks"]
        image = tile_density(x, a, b)
        require((image["pixels"] == 0) == checks["rgb8"], "Incorrect image verdict")
        if "differentPixels" in item:
            expect(item, differentPixels=image["pixels"], maxChannel=image["peak"])
        def point(r):
            gather = r["sceneGI"]["sampling"]["gather"]
            return dict(revision=r["sourceSceneRevision"], objects=str(r["executedObjectIdHash"]),
                        transparent=str(r["transparentOrderHash"]), plan=r["adaptiveResult"]["plan"],
                        raw=r["adaptiveResult"]["raw"], probes=gather["probeRays"],
                        fallback=gather["fallbackRays"], frame=r["frameSequence"])
        result.append(dict(tick=x["tick"], a=point(x), b=point(y), image=image,
                           changed=item.get("changedReductions", []),
                           failures=[k for k, ok in checks.items() if not ok]+paired.get("inputDifferences", [])))
    return dict(left=a["run"], right=b["run"], frames=result)


def build(prefix, target):
    require(re.fullmatch("[A-Za-z0-9-]+", prefix), "Invalid capture prefix")
    ledger = parse(checked_bytes(scene.ROOT / "feature_list.json"))
    report = lambda name: read_report(launch.ROOT, ledger, name)
    data = dict(schema="RVX.RepeatViewer.v1", prefix=prefix, startup={}, cases={})
    times = report(prefix+"-startup-proof")
    for api, series in times["backends"].items():
        data["startup"][api] = [tracks(series[k], api, ledger) for k in ("before", "serial", "trial")]
    def add(key, label, group, indices):
        data["cases"][key] = dict(label=label, comparisons=[comparison(group, j) for j in indices])
    for version, name in (("old", "align56old-repeat-recheck"), ("serial", "align56s-repeat-recheck"),
                          ("trial", prefix+"-repeat")):
        for api, group in report(name)["backends"].items():
            add("station-"+api+"-"+version, name, group, (3, 1, 2) if version == "old" else (1, 2))
    for key, name in (("old", "align56old-gorge-recheck"), ("trial", prefix+"-gorge")):
        add("gorge-"+key, name, report(name)["backends"]["vulkan"], (2, 1) if key == "old" else (1, 2))
    for key in ("ray", "ord", "dir"):
        label = "align56"+key+"-proof"
        add("gorge-"+key, label, report(label), (1, 2))
    require(len(data["cases"]) == 11, "Missing comparisons")
    raw = json.dumps(data, ensure_ascii=False, separators=(",", ":"), allow_nan=False).replace("<", "\\u003c")
    page = checked_bytes(Path(__file__).resolve().parent / "Viewer/repeat.html.in").decode("utf8")
    require(page.count("REPEAT_DATA_HERE") == 1, "Expected one data marker")
    with target.open("x", encoding="utf8", newline="\n") as out:
        out.write(page.replace("REPEAT_DATA_HERE", raw))
    print("Reports and startup traces verified. Offline HTML", digest(target.read_bytes()))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    build(args.prefix, args.output)
