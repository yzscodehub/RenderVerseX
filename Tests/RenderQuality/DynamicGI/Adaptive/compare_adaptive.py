"""Compare a fixed four-sample run with the dual-history adaptive policy."""
import argparse
from contextlib import contextmanager
import os
from pathlib import Path
import re
import sys

import numpy as np

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
from build_adaptive import HOME, ROOT
from budget import check, epoch
from lights import delta
from package import inventory, read, stage, verify, verify_host
from profile_probes import run, FRAMES
from reduced import check_work, detail_pass, MODES, PERF_FIELDS
from response import THRESHOLDS, captured, static_detail
from room import SEEDS, sha, write

MOVES = {"jump":[120], "sweep":range(61,101), "settle":range(21,61)}
ARMS = ("fixed","adaptive")


@contextmanager
def policy(arm, sweep=False):
    check(arm in ARMS, "Invalid policy")
    env = {"RENDERVERSE_ADAPTIVE":str(int(arm=="adaptive")), "RENDERVERSE_BUDGET_SWEEP":str(int(sweep))}
    previous = {key:os.environ.get(key) for key in env}
    try:
        os.environ.update(env)
        yield env
    finally:
        for key,value in previous.items():
            if value is None:
                os.environ.pop(key, None)
            else:
                os.environ[key] = value


def trajectory(root, item, arm, env, last, count, seed, moves):
    loc = root/item["directory"]
    selected, summary = epoch(loc, last, count, seed, arm=="adaptive", moves)
    item.update(policy=arm, environment=env, trajectory=summary)
    item["files"]["present.csv"] = sha(loc/"present.csv")
    args = read(loc/"command.json")
    host = root/"baseline"
    check(Path(args[0]) == host/"RenderVerseSamplesCooked.exe" and
          Path(args[args.index("--cooked-shader-root")+1]) == host/"Shaders", "Changed host path")
    return selected


def quality(root, backend, seed, index, controls, records):
    images, evidence = {}, {}
    for arm in ARMS if index%2 == 0 else ARMS[::-1]:
        images[arm], evidence[arm] = {}, {}
        for mode in MODES:
            with policy(arm) as env:
                record, image = captured(root, arm, seed, mode, mode, controls, records, layers=True,
                                         backend=backend, samples=4, shared=True)
            selected = trajectory(root, records[-1], arm, env, record["frame"], 120, seed, MOVES.get(mode, []))
            check(bool(selected[-1]["point"]) == record["historySampled"] and
                  bool(selected[-1]["environment"]) == record["environmentSampled"], "Unpaired history proof")
            evidence[arm][mode] = records[-1]
            images[arm][mode] = image
    fixed, adaptive = images["fixed"], images["adaptive"]
    reference = fixed["moved"]
    roi = np.abs(fixed["both"][:,2].astype(np.int16)-reference[:,2]) >= THRESHOLDS["changedBlueThreshold8Bit"]
    check(roi.any() and not roi.all(), "Missing moving-light ROI")
    scores, detail = {}, {}
    for mode in MODES:
        candidate = evidence["adaptive"][mode]
        check_work(evidence["fixed"][mode], candidate, candidate["trajectory"]["finalSamples"])
        detail[mode] = static_detail(fixed[mode], adaptive[mode])
    for arm in ARMS:
        scores[arm] = {m:dict(full=delta(x, reference), changed=delta(x[roi],reference[roi]),
                              rest=delta(x[~roi],reference[~roi])) for m,x in images[arm].items()}
    sweep_detail = {arm:static_detail(reference, images[arm]["sweep"]) for arm in ARMS}
    def blue(arm, mode, region="full"):
        return scores[arm][mode][region]["mae"][2]
    early = blue("adaptive","sweep")
    late = blue("adaptive","settle")
    gates = dict(static=all(detail_pass(detail[m]) for m in ("both","moved")),
                 early=early < min(blue(a,"both") for a in ARMS),
                 immediate=blue("adaptive","jump","changed") < blue("adaptive","both","changed"),
                 late=late < early and late <= blue("fixed","settle")+THRESHOLDS["lateBlueMaeSlack8Bit"],
                 transientDetail=sweep_detail["adaptive"]["highContrastLumaMae"] <=
                    sweep_detail["fixed"]["highContrastLumaMae"]+THRESHOLDS["highContrastMaeSlack8Bit"])
    print(seed, "adaptive gates", gates, flush=True)
    return dict(seed=seed, changedPixels=int(roi.sum()), scores=scores, vsFixed=detail,
                sweepDetail=sweep_detail, gates=gates)


def distribution(values):
    check(values and min(values)>0, "Missing or invalid duration")
    return dict(count=len(values), meanMs=float(np.mean(values)), p95Ms=float(np.percentile(values,95)),
                overBudget=sum(1 for v in values if v>1000/60))


def phases(selected, series):
    by_frame = {r["frame"]:r for r in selected}
    check(len(series) == FRAMES and len(selected) == 60+FRAMES, "Incomplete timing timeline")
    groups = {}
    changed = False
    for row in series:
        r = by_frame[row["sourceFrameSequence"]]
        check(selected[row["tick"]-1] is r, "Unbound benchmark tick")
        changed |= bool(r["motion"])
        label = ("moving" if r["motion"] else "stable" if r["before"] >= 256 else
                 "recovering" if changed else "cold")
        groups.setdefault(label, []).append(row)
    cold = []
    for a,b in zip(selected, selected[1:]):
        if b["before"] >= 256 or b["motion"]:
            break
        cold.append((b["ns"]-a["ns"])*1.e-6)
    return dict(coldCommitIntervals=distribution(cold), measured={
        key:dict(gpu=distribution([r["gpu"]["terminalCriticalPathMs"] for r in rows]),
                 present=distribution([r["presentIntervalNs"]*1.e-6 for r in rows]))
        for key, rows in groups.items()})


def benchmark(root, backend, timing, sweep):
    workload = "sweep" if sweep else "static"
    group = []
    for i,arm in enumerate(("fixed","adaptive","adaptive","fixed")):
        loc = root/f"time-{workload}-{i}-{arm}"
        with policy(arm, sweep) as env:
            item, work = run(root/"baseline", loc, backend=backend, lights=True, layers=True, samples=4)
        item.update(mode=arm, directory=loc.name, workload=workload)
        rows = read(loc/"frames.json")["rows"]
        runtime = read(loc/"sample.json")["runtimeComposition"]
        check(runtime["qualifiedCookedShaderProvider"] and not runtime["sourceShaderFallbackEnabled"] and
              Path(runtime["cookedShaderRoot"]) == root/"baseline/Shaders", "Wrong timing shader provider")
        selected = trajectory(root,item,arm,env,rows[-1]["sourceFrameSequence"],FRAMES+60,2603,
                              range(101,141) if sweep else [])
        item["phases"] = phases(selected,rows)
        if not group:
            baseline = work
            signature = [(r["tick"],r["environment"],r["point"],r["motion"]) for r in selected]
        check(signature == [(r["tick"],r["environment"],r["point"],r["motion"]) for r in selected] and
              all(a[k] == b[k] for a,b in zip(baseline,work,strict=True) for k in PERF_FIELDS),
              "Timing trajectory or scene changed")
        item["memoryWorkDifferences"] = {k:sum(a[k]!=b[k] for a,b in zip(baseline,work))
                                         for k in ("gpuSceneAllocationBytes","gpuSceneUploadBytes")}
        group.append(item)
        timing.append(item)
    check(all(r["controls"] == group[0]["controls"] and r["adapter"] == group[0]["adapter"] for r in group),
          "Timing metadata drift")
    return [dict(meanGpuMs=b["meanGpuMs"]-a["meanGpuMs"], fps=b["fps"]-a["fps"],
                 presentP95=b["presentP95"]-a["presentP95"]) for a,b in ((group[0],group[1]),(group[3],group[2]))]


def main(tag, backend, host, pilot):
    check(HOME.resolve()==HOME and all(re.fullmatch("[a-z][a-z0-9-]{0,28}",s) for s in (tag,host)) and
          tag!=host, "Expected distinct fresh replay and host tags")
    root, built = HOME/tag, HOME/host
    root.mkdir()
    tools = {str(p.relative_to(ROOT)):sha(p) for p in (*HERE.glob("*.py"), *HERE.parent.glob("*.py"))}
    quality_rows, timing, evidence, controls = [], [], [], {}
    result = dict(schema="RVX.G3.AdaptiveBudget.v1", backend=backend, host=host, pilot=pilot, tools=tools,
                  controls=controls, timing=timing, quality=quality_rows, evidence=evidence, thresholds=THRESHOLDS,
                  policy="4 spp until 256 committed dual-history samples, then 1. Per-pixel history mass capped at 1024.",
                  timingScope="Full-frame GPU and Present after warmup. Cold intervals use CPU dual-Present commit times.",
                  diagnostic="Nominal CLI budget is 4. Per-frame dispatch budget is in present.csv. History view in display codes.",
                  status="invalid", qualified=False)
    try:
        pins = stage(root,built,backend)
        manifest = root/"adaptive-inputs.json"
        write(manifest,pins)
        result["inputs"] = sha(manifest)
        verify(root,pins)
        for i,seed in enumerate(SEEDS[:1] if pilot else SEEDS):
            quality_rows.append(quality(root,backend,seed,i,controls,evidence))
        verify(root,pins)
        result["delta"] = {}
        for sweep in (False,True):
            result["delta"]["sweep" if sweep else "static"] = benchmark(root,backend,timing,sweep)
        verify(root,pins)
        check(verify_host(built)[1]==pins["build"] and sha(manifest)==result["inputs"] and
              sha(root/"inputs.json")==pins["stockManifest"] and inventory(root/"private-source")==pins["privateSources"]
              and sha(root/"adaptive.rvxshadercatalog.json")==pins["catalog"], "Private inputs changed")
        check(all(sha(ROOT/k)==v for k,v in tools.items()), "Measurement tools changed")
        for item in (*evidence,*timing):
            check(all(sha(root/item["directory"]/name)==v for name,v in item["files"].items()), "Capture drift")
        result["visual"] = all(all(r["gates"].values()) for r in quality_rows)
        result["fast"] = {w:all(r["fps"]>=60 and r["presentP95"]<=1000/60 for r in timing
                               if r["policy"]=="adaptive" and r["workload"]==w) for w in ("static","sweep")}
        result["status"] = "pilot-measured" if pilot else "measured"
        result["qualified"] = not pilot and result["visual"] and all(result["fast"].values()) and all(
            r["phases"]["coldCommitIntervals"]["p95Ms"]<=1000/60 and
            all(t["present"]["p95Ms"]<=1000/60 for t in r["phases"]["measured"].values())
            for r in timing if r["policy"]=="adaptive")
        print(result["status"],"visual",result["visual"],"fast",result["fast"],flush=True)
    except Exception as error:
        result["error"] = str(error)
        raise
    finally:
        write(root/"result.json",result)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--backend", choices=("dx12","vulkan"), required=True)
    parser.add_argument("--host",required=True)
    parser.add_argument("--pilot",action="store_true")
    main(**vars(parser.parse_args()))
