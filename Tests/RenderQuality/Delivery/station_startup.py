"""Compare Northline startup timelines separately from GI replay and normal frame timings."""
import argparse
import json
from pathlib import Path
import re
from statistics import median

import gorge_sampling as audit
from matrix import checked_bytes, digest, expect, parse, require, uint
import scene_transport as scene


ROOT = scene.ROOT / "build/RVXBatch01"


def timeline(trace, api, expected):
    expect(trace, schemaId="RVX.SampleStartupTimeline", schemaVersion=1, name="sample-startup")
    expect(trace["metadata"], sample="roadside-station", requestedBackend=api, backend=api)
    events = trace["events"]

    def selected(name):
        items = [e for e in events if e["name"] == name]
        require(items and all(e["completed"] is True for e in items), f"Missing or incomplete {name}")
        return items

    def asset(event):
        path = event["attributes"]["requestedPath"]
        match = re.fullmatch(r"cooked://cooked/([^/]+)/[^/]+\.rva", path)
        require(match, "Unexpected resource path")
        return match[1]

    setup, = selected("SetupReturned")
    ready, = selected("FirstModelFramePresented")
    expect(setup["attributes"], success=True)
    start, end = (uint(e, "timestampNs", minimum=1) for e in (setup, ready))
    require(end > start, "Unordered setup/ready events")
    spans = selected("ResourcePrepare")
    published = selected("CPUPublishCommitted")
    names = [asset(e) for e in published]
    require(len(expected) == len(set(expected)) == 10 and sorted(names) == sorted(expected) ==
            sorted(asset(e) for e in spans), "Expected one environment and nine distinct models")
    commits = {asset(e): uint(e, "timestampNs") for e in published}
    require(list(commits.values()) == sorted(commits.values()) and max(commits.values()) <= end and
            all(e["threadId"] == setup["threadId"] for e in published), "Invalid owner publication sequence")
    workers = []
    for e in spans:
        key = asset(e)
        expect(e["attributes"], result="prepared")
        begin = uint(e, "timestampNs")
        finish = begin + uint(e, "durationNs", minimum=1)
        require(finish <= commits[key], "Published before worker completion")
        if key != expected[0]:
            workers.append((begin, finish, e["threadId"]))
    overlap = max((min(t, v) - max(s, u) for s, t, a in workers for u, v, b in workers if a != b), default=0)
    uploads = sorted((e["attributes"] for e in selected("UploadQueued")), key=lambda a: a["requestSequence"])
    items = [(uint(e, "assetId", minimum=1), uint(e, "sourceRevision"), uint(e, "kind"), uint(e, "bytes"))
             for e in uploads]
    require(len({e["requestSequence"] for e in uploads}) == len(items), "Duplicate upload request")
    # ResourceSubsystem assigns sourceRevision in publication order. Verify
    # the asset/kind/byte demand across policies, and each policy's revisions separately.
    demand = sorted((k, kind, size) for k, _, kind, size in items)
    return dict(setupToReadyMs=(end-start)/1e6, firstReadyFrame=uint(ready["attributes"], "frameSequence", minimum=1),
                cpuPublicationOrder=names, ordered=names == expected, workerOverlapMs=max(0, overlap)/1e6,
                lastModelPreparedBeforeFirstModelPublished=max(t for _, t, _ in workers) <=
                min(commits[k] for k in expected[1:]), uploads=len(items), uploadBytes=sum(i[-1] for i in items),
                uploadDemandSha256=digest(json.dumps(demand).encode()),
                uploadRevisionsSha256=digest(json.dumps(sorted(items)).encode()),
                uploadOrderSha256=digest(json.dumps(items).encode()))


def read(label, api, ledger):
    trace, pin = audit.registered(ROOT / (label+"-trace.json"), ledger, label)
    task, = (v for f in ledger["features"] if f["id"] == "gfx-24" for v in f["verification"] if v["id"] == label)
    cmd = task["command"]
    stem = (ROOT / label).as_posix()
    backend = scene.history.BACKENDS[api]
    exe = "./build/win_x64_release/Samples/RenderVerseSamples/Release/RenderVerseSamplesCooked.exe"
    shader = (scene.BUILD / "Tests/Fixtures/Gfx25CandidateShaders" / backend).as_posix()
    require(cmd == f"& {exe} --sample roadside-station --backend {api} --cooked-shader-root {shader} "
            "--pipeline deferred --render-path direct --quality high --view hero --smoke --frames 120 "
            "--fixed-delta 0.0166666666666667 --wait-ready --ready-timeout-ms 120000 --ready-max-frames 2400 "
            f"--width 2560 --height 1440 --capture-tick 120 --screenshot {stem}.ppm --report {stem}-sample.json "
            f"--startup-report {stem}-trace.json --diagnostics --validation --showcase-profile realtime "
            "--borderless-window", "Unexpected standalone startup command")
    receipt = checked_bytes(ROOT / (label+"-sample.json"))
    report = parse(receipt)
    expect(report, sampleName="roadside-station", requestedBackend=api, backend=api, width=2560, height=1440,
           screenshotPath=stem+".ppm",
           renderPath="direct", showcaseProfile="realtime", quality="high", assetLoaded=True, diagnostics=True,
           **{"pass": True})
    expect(report["readiness"], ready=True, waitRequested=True, minimumFrames=120, maximumFrames=2400)
    visual = report["visualContractReceipt"]
    expect(visual, satisfied=True, captureTick=120, deterministicSeed=2611, cameraBookmarkId="hero",
           observedPipeline="deferred", fixedTimeNumerator=1, fixedTimeDenominator=60)
    diagnostics = report["renderDiagnostics"]
    expect(diagnostics, transparentOrderValid=True, opaqueExecutedDrawCount=114,
           renderSceneObjectCount=160, materialUsedFallback=False)
    assets = report["assets"]
    sky, = (entry["id"] for entry in assets if entry["role"] == "environment")
    models = [entry["id"] for entry in assets if entry["role"] in ("model", "gallery-model")]
    result = timeline(trace, api, [sky, *models])
    carrying = result["firstReadyFrame"] + 120
    expect(report, presentedFrameSequence=carrying)
    expect(visual, captureCarryingFrameSequence=carrying)
    expect(visual["renderExecutionReceipt"]["frameIdentity"], frameSequence=carrying,
           sceneRevision=visual["captureSceneRevision"])
    result.update(label=label, timelineSha256=pin, reportSha256=digest(receipt),
                  revision=uint(visual, "captureSceneRevision", minimum=1),
                  transparentOrder=uint(diagnostics, "transparentOrderHash", minimum=1))
    return result


def series(prefix, api, ledger):
    names = [f"{prefix}-startup-{api}-r{i}" for i in range(1, 4)]
    # The first two attempts were rejected (no screenshot and then undeclared tick 8).
    # Use the first successful declared 120-tick capture, retaining both rejections.
    if names[0] == "align56old-startup-dx12-r1":
        names[0] += "-hero"
    runs = [read(label, api, ledger) for label in names]
    for key in ("timelineSha256", "reportSha256"):
        require(len({r[key] for r in runs}) == 3, f"Repeated startup evidence: {key}")
    return dict(runs=runs, medianReadyMs=median(r["setupToReadyMs"] for r in runs),
                revisions=sorted({r["revision"] for r in runs}),
                transparentOrders=len({r["transparentOrder"] for r in runs}),
                uploadSequences=len({r["uploadOrderSha256"] for r in runs}))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("prefix", "control", "before"):
        parser.add_argument("--"+name, required=True)
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    result = dict(schema="RVX.StationStartup.v1", backends={}, errors=[], passed=False, evidenceComplete=False,
                  performanceQualification=False, scope="Standalone no-GI startup traces. Upload sequence is "
                  "descriptive. Check actual submitted IDs and slots in the independent Observe captures.")
    with args.output.open("x", encoding="utf8") as out:
        try:
            labels = (args.before, args.control, args.prefix)
            require(len(set(labels)) == 3 and all(re.fullmatch("[A-Za-z0-9][A-Za-z0-9-]*", k) for k in labels),
                    "Invalid startup selection")
            ledger = parse(checked_bytes(scene.ROOT / "feature_list.json"))
            for api in scene.APIS:
                old, control, trial = (series(k, api, ledger) for k in labels)
                all_runs = old["runs"] + control["runs"] + trial["runs"]
                checks = dict(sameUploadDemand=len({r["uploadDemandSha256"] for r in all_runs}) == 1,
                              sameOrderedRevisions=len({r["uploadRevisionsSha256"] for r in
                                                        control["runs"]+trial["runs"]}) == 1,
                              sameRevision=len(trial["revisions"]) == 1, sameTransparentOrder=trial["transparentOrders"] == 1,
                              declaredOrder=all(r["ordered"] for r in trial["runs"]),
                              parallelPreparation=all(r["workerOverlapMs"] > 0 for r in trial["runs"]),
                              groupReady=all(r["lastModelPreparedBeforeFirstModelPublished"] for r in trial["runs"]))
                result["backends"][api] = dict(before=old, serial=control, trial=trial, checks=checks)
                print(api, [round(x["medianReadyMs"], 2) for x in (old, control, trial)], checks)
            result["evidenceComplete"] = True
            result["passed"] = all(all(b["checks"].values()) for b in result["backends"].values())
        except (ValueError, TypeError, KeyError, OSError, IndexError) as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
        json.dump(result, out, indent=2, allow_nan=False)
        out.write("\n")
    if not result["passed"]:
        print(result["errors"])
        raise SystemExit(1)


if __name__ == "__main__":
    main()
