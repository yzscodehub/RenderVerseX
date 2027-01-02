"""Join the complete frame series to exact GPU posture and image evidence."""
import argparse
import json
from pathlib import Path
import re
from statistics import fmean, median

import numpy as np

from budget_frames import check_series
from budget_run import HOME, check_sample, check_capture, check_benchmark, collect_inputs, verify_pins
from budget_suite import ORDER, PANELS, measurements
from coverage_projection import PANELS as REGIONS
from motion_audit import MOVING, check_light, check_restoration
from run import MOTION_HOME, digest, read


ARMS = ("off", "reference", "settled", "restore")
RECORD = np.dtype([("meta", "<u8", 12), ("words", "<u4", 64), ("decision", "<u4", 6)])


def check_inputs(folder, variant, panel, seed, capture):
    pins = read(folder/"result.json")
    assert pins and set(pins) == {p.name for p in folder.iterdir() if p.name != "result.json"}
    for item, wanted in pins.items():
        assert Path(item).name == item and digest(folder/item) == wanted, "output hash mismatch"
    launch = read(folder/"launch.json")
    assert launch["capture"] is capture and launch["panel"] == panel
    assert launch["seed"] == seed and launch["variant"] == variant
    run_id = "g295-"+folder.name
    s = launch["settings"]
    assert s["RVX_G28_MODE"] == "static" and s["RVX_VALIDATION_RUN_ID"] == run_id
    assert s["RVX_G28_VARIANT"] == variant and s["RVX_G291_PANEL"] == panel
    assert int(s["RVX_G28_SEED"]) == seed and s["RVX_G291_SLICES"] == "8"
    assert int(s["RVX_G295_WARMUP"]) == (0 if capture else 60)
    argv = launch["args"]
    assert ("--screenshot" in argv) == capture and ("--validation" in argv) == capture
    assert ("--benchmark-frame-series" in argv) != capture and ("--no-validation" in argv) != capture
    assert not any(a in argv for a in ("--trace-setup", "--prepare-ahead", "--qualification-performance"))
    host = Path(launch["executable"])
    root = Path(argv[argv.index("--cooked-shader-root")+1])
    actual, shader, input_pins = collect_inputs(host.parent.name, root.parent.name, panel)
    assert (actual, shader) == (host, root)
    assert launch["inputs"] == {str(p): v for p,v in input_pins.items()}
    assert launch["host"] == input_pins[host]
    verify_pins(input_pins)
    sample = check_sample(folder, shader, run_id, variant != "off")
    ticks = np.fromfile(folder/"ticks.bin", dtype="<u8").reshape(-1,2)
    n = 120 if capture else 180
    assert len(ticks) == launch["expectedTicks"] == n
    assert np.array_equal(ticks[:, 0], np.arange(1, n+1)) and (np.diff(ticks[:, 1]) == 1).all()
    assert ticks[-1, 1] == sample["presentedFrameSequence"]
    log = (folder/"stdout.log").read_text(encoding="utf8")
    assert "NVIDIA GeForce RTX 4070 Ti" in log and "G292Cart " in log and "G28Lamp " in log
    assert "G28Tables seq=" not in log and "G28Tick " not in log and "G292Pose " not in log
    assert not (folder/"frames.bin").exists() and (folder/"native.json").exists() == capture
    assert (folder/"budget.bin").exists() == (variant != "off")
    result = dict(tag=folder.name, variant=variant, panel=panel, seed=seed, runId=run_id,
                  result=digest(folder/"result.json"), host=launch["host"],
                  source=s["RVX_VALIDATION_SOURCE_COMMIT"], cook=digest(root.parent/"result.json"))
    if capture:
        check_capture(folder, sample, True)
    else:
        check_benchmark(folder, sample, run_id, ticks.tolist())
        series = read(folder/"frames.json")
        result["series"] = check_series(series, run_id, ticks[-120:,1])
        assert not result["series"]["preparedAhead"]
        result["fingerprint"] = read(folder/"assessment.json")["metadata"]["fingerprint"]
        result["times"] = [[x["presentIntervalNs"], x["cpuNs"]["accepted"],
                            x["gpu"]["terminalCriticalPathMs"]] for x in series["rows"]]
        result["work"] = [[x["submission"], x["work"]] for x in series["rows"]]
    return result, ticks[:, 1]


def verify_budget(rows, panel, variant, seed, physical):
    total = len(physical)
    assert len(rows) == total and total in (120, 180)
    meta, w = rows["meta"], rows["words"]
    assert np.array_equal(meta[:, 0], physical) and np.array_equal(meta[:, 1], np.arange(total))
    assert (meta[:, 8] > 0).all() and (meta[1:,8] > meta[:-1,8]).all(), "non-monotonic GPU completion"
    assert all(len(np.unique(meta[:, j])) == 1 and meta[0,j] != 0 for j in (2, 3, 4, 5, 10))
    stamp = w[:, 12].astype("<u8")+(w[:, 13].astype("<u8") << 32)
    assert np.array_equal(stamp, physical) and np.array_equal(meta[:, 1], w[:, 15])
    assert (w[:, 11] == 8).all() and (w[:, 19] == seed).all()
    assert (w[:, 52] == 0x47323931).all() and not w[:, [1,4,9,10,55]].any()
    assert (w[:, 56] == (2 if panel == "floor" else 3)).all()
    assert (w[:, 8] == w[:, 57]+w[:, 58]).all() and (w[:, 8] > 0).all()
    assert (w[:, 32] == w[:, 58]*128).all() and (w[:, 40] == w[:, 63]*16384).all()
    assert (w[:, 0] == w[:, 32]+w[:, 33]+w[:, 40]+w[:, 41]).all()
    assert (w[:, 57] > 0).tolist() == (w[:, 18] == 1).tolist()
    check_light(panel, meta, w)
    assert (meta[8:,9] == meta[:-8,9]).all() and len(np.unique(meta[:,9])) == 8
    if total == 180:
        assert not w[:60, 16:19].any() and not meta[:60, 6:8].any(), "cache populated during warmup"
        assert (meta[:60, 11] == meta[60, 11]).all()
    meta, w = meta[-120:], w[-120:]
    assert np.array_equal(meta[1:, 11] != meta[:-1, 11], MOVING[1:]), "misaligned cart motion"
    assert len(np.unique(meta[:, 11])) == 49
    if variant == "reference":
        assert not w[:, 16:19].any() and not meta[:, 6:8].any()
        return []
    assert variant in ("settled", "restore")
    assert not meta[MOVING, 6:8].any() and (w[MOVING,16:19] == [0,0,2]).all()
    starts, fields = [], []
    for first, last, generation in ((0,24,1),(48,72,2),(96,120,1 if variant=="restore" else 3)):
        block = meta[first:last]
        assert (block[:,6] == generation).all() and (block[:,7] == block[0,7]).all() and block[0,7]
        fields.append(int(block[0,7]))
        job = w[first:last, 16:19]
        if first == 96 and variant == "restore":
            assert (job == [256, 0, 1]).all() and fields[2] == fields[0]
            starts.append(97)
        else:
            assert np.array_equal(job[:8, 0], np.arange(0, 256, 32)) and (job[:8, 1:] == [32, 2]).all()
            assert (job[8:, :2] == [256,0]).all()
            ready = np.flatnonzero(job[:, 2] == 1)
            assert len(ready) and 8 <= ready[0] <= 11
            assert (job[:ready[0], 2] == 2).all() and (job[ready[0]:, 2] == 1).all()
            starts.append(int(first+ready[0]+1))
    assert len(set(fields)) == (2 if variant == "restore" else 3)
    if variant == "restore":
        proof = np.zeros((120,128), dtype="<u4")
        proof[:, 122:128] = rows["decision"][-120:]
        proof[:, :64] = w
        check_restoration(meta, proof, "restore", starts[0])
    else:
        assert not rows["decision"].any()
    return starts


def matrix_hash(values):
    result = 14695981039346656037
    for value in values:
        result = ((result ^ int(value))*1099511628211) & ((1<<64)-1)
    return result


def compare_control(label, variant, panel, seed, archive):
    directory = HOME/label
    report, sequences = check_inputs(directory, variant, panel, seed, True)
    compact = np.fromfile(directory/"budget.bin", RECORD)
    report["ready"] = verify_budget(compact, panel, variant, seed, sequences)
    original = MOTION_HOME/f"{archive}-{panel}-{variant}-{seed}"
    for filename, sha in read(original/"result.json").items():
        assert Path(filename).name == filename and digest(original/filename) == sha
    data = np.memmap(original/"frames.bin", "u1", "r").reshape(120, 1970848)
    previous = data[:,160:416].view("<u4")
    columns = [j for j in range(64) if j not in (9, 10, 12, 13)]
    assert np.array_equal(previous[:, columns], compact["words"][:, columns]), "quiet replay changed transport"
    assert all(matrix_hash(m) == stamp for m, stamp in
               zip(data[:,96:160].view("<u4"), compact["meta"][:,9], strict=True)), "jitter changed"
    report["ppm"] = digest(directory/"bay.ppm")
    assert report["ppm"] == digest(original/"bay.ppm"), "quiet frame differs from full audit"
    report["pairedWith"] = original.name
    report["priorReceipt"] = digest(original/"result.json")
    report["cameraPhases"] = [int(x) for x in compact["meta"][:8, 9]]
    return report


def controls(fresh):
    entries = []
    for panel in PANELS:
        for variant in ARMS[1:]:
            folder = f"{fresh}-control" if fresh else "control"
            audit = fresh or ("study" if variant == "reference" else "proof")
            entries.append(compare_control(f"{folder}-{panel}-{variant}", variant, panel, 2603, audit))
    assert len({row["host"] for row in entries}) == 1
    assert len({tuple(row["cameraPhases"]) for row in entries}) == 1
    return dict(schema="RVX.BayBudget.Parity.v1", passed=True, records=entries)


def pooled(rows):
    from budget_frames import CPU_PHASES, timing_summary, PHASES
    out = {}
    for name, (start, stop) in {"whole": (1,120), **PHASES}.items():
        samples = [tick for row in rows for tick in row["times"][start-1:stop]]
        present, cpu, gpu = zip(*samples, strict=True)
        out[name] = dict(samples=len(samples), meanFps=1.e9/fmean(present),
                         present=timing_summary(n/1.e6 for n in present),
                         cpu=timing_summary(n/1.e6 for n in cpu),
                         gpu=timing_summary(gpu), over=sum(n > 16670000 for n in present),
                         cpuBreakdownMs={k: fmean(t[k] for row in rows
                                            for t in row["cpu"][start-1:stop])/1.e6 for k in CPU_PHASES})
    qualified = [r["series"]["all"]["meetsRealtimeBudget"] for r in rows]
    memory = [r["series"]["deviceLocalMemory"]["peakUsageBytes"] for r in rows]
    return dict(summary=out, passingRuns=sum(qualified), totalRuns=len(rows),
                worstRunP95=max(r["series"]["all"]["presentIntervalMs"]["p95"] for r in rows),
                minRunFps=min(r["series"]["all"]["meanFps"] for r in rows),
                peakSampleBytes=max(memory), medianRunPeakBytes=median(memory))


def deltas(first, second):
    """Keep the four paired deltas. No independent-frame significance test."""
    result = {}
    for window in ("all", "returnRebuild", "moveOut", "moveBack", "initialHold"):
        stats = {}
        for clock in ("presentIntervalMs", "cpuAcceptedMs", "gpuTerminalCriticalPathMs"):
            def series(row):
                data = row["series"]
                return (data["all"] if window == "all" else data["phases"][window])[clock]["mean"]
            diff = [series(y)-series(x) for x,y in zip(first, second, strict=True)]
            stats[clock] = dict(perSeed=diff, mean=fmean(diff), median=median(diff),
                                improved=sum(v < 0 for v in diff))
        result[window] = stats
    return result


def check_completion_signals(meta, series):
    signals = np.asarray([row["gpu"]["completionValue"] for row in series["rows"]], dtype="<u8")
    assert np.array_equal(meta[:, 8], signals), "frame-series Graphics completion differs from submitted GI"


def verify_control_bindings(parity, prefix=None):
    assert parity["schema"] == "RVX.BayBudget.Parity.v1" and parity["passed"] is True
    entries = parity["records"]
    assert len(entries) == 6 and {(x["panel"],x["variant"]) for x in entries} == {
        (p,a) for p in PANELS for a in ARMS[1:]}, "duplicate or missing optical control"
    for row in entries:
        p, mode = row["panel"], row["variant"]
        expected = f"{prefix}-control" if prefix else "control"
        old = prefix or ("study" if mode == "reference" else "proof")
        assert row["tag"] == f"{expected}-{p}-{mode}" and row["seed"] == 2603
        assert row["pairedWith"] == f"{old}-{p}-{mode}-2603"
        assert digest(HOME/row["tag"]/"result.json") == row["result"], "changed optical control"
        assert digest(MOTION_HOME/row["pairedWith"]/"result.json") == row["priorReceipt"], "changed full audit"
        if not prefix:
            archive = MOTION_HOME/"accepted.json" if mode == "reference" else MOTION_HOME.parent/"G294/returns.json"
            baseline = read(archive)["panels"][p]["captures"]
            assert [v["result"] for v in baseline if v["name"] == row["pairedWith"]] == [row["priorReceipt"]]
    # This also binds camera phases, executable and shader hashes to actual
    # inputs, not just to summaries supplied to an offline analyzer.
    assert parity["records"] == controls(prefix)["records"], "replayed parity records disagree"


def measure(prefix, parity, fresh=None):
    verify_control_bindings(parity, fresh)
    checked = {(r["panel"], r["variant"]): r for r in parity["records"]}
    groups = {p:{arm:[] for arm in ARMS} for p in PANELS}
    order, fingerprint = [], None
    for panel, arm, seed in measurements():
        folder = HOME/f"{prefix}-{panel}-{arm}-{seed}"
        result, physical = check_inputs(folder, arm, panel, seed, False)
        paired = checked[panel, "reference" if arm == "off" else arm]
        assert (result["host"], result["cook"]) == (paired["host"], paired["cook"])
        if fingerprint is None:
            fingerprint = result["fingerprint"]
        assert fingerprint == result.pop("fingerprint")
        series = read(folder/"frames.json")
        result["cpu"] = [r["cpuNs"] for r in series["rows"]]
        if arm != "off":
            rows = np.fromfile(folder/"budget.bin", RECORD)
            result["ready"] = verify_budget(rows, panel, arm, seed, physical)
            use = rows[-120:]
            check_completion_signals(use["meta"], series)
            # Benchmark warmup progresses the camera's eight-phase jitter by four.
            phases = paired["cameraPhases"]
            assert np.array_equal(use["meta"][:,9], np.array((phases[4:]+phases[:4])*15, dtype="<u8"))
            result["receiver"] = use["words"][:,8].tolist()
            result["batches"] = int((use["words"][:,17] > 0).sum())
            result["rays"] = int(use["words"][:,0].sum())
        order.append(result["tag"])
        groups[panel][arm].append(result)
    panels = {}
    for panel, group in groups.items():
        for i, (seed, _) in enumerate(ORDER):
            ref = group["reference"][i]
            for arm in ARMS:
                shot = group[arm][i]
                assert shot["seed"] == seed and shot["work"] == ref["work"], "different draws or upload work"
                assert shot["source"] == ref["source"]
                if arm != "off":
                    assert shot["receiver"] == ref["receiver"], "mismatched moving receiver"
                    assert shot["batches"] == {"reference":0, "settled":24, "restore":16}[arm]
        for rows in group.values():
            for row in rows:
                row.pop("work")
                row.pop("receiver", None)
        summaries = {arm: pooled(rows) for arm, rows in group.items()}
        pairings = {(a+"To"+b.title()): deltas(group[a], group[b]) for a,b in (
            ("off","reference"), ("reference","settled"), ("settled","restore"), ("reference","restore"))}
        for rows in group.values():
            for row in rows:
                row.pop("cpu")
        panels[panel] = dict(summaries=summaries, paired=pairings, runs=group)
    return dict(schema="RVX.BayBudget.Series.v1", verified=True, fingerprint=fingerprint,
                order=order, panels=panels, sampleCount=len(order)*120, warmupCount=len(order)*60)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    group = parser.add_mutually_exclusive_group(required=True)
    group.add_argument("--controls", action="store_true")
    group.add_argument("--measure", action="store_true")
    parser.add_argument("--prefix")
    parser.add_argument("--output", help="New local output tag when replaying an existing matrix")
    parser.add_argument("--controls-file", default="matched")
    args = parser.parse_args()
    if not __debug__ or not all(x is None or re.fullmatch("[a-z0-9-]+", x)
                                for x in (args.prefix, args.output, args.controls_file)):
        raise ValueError("Use assertions and a fresh prefix")
    path = lambda name: HOME/((args.prefix+"-" if args.prefix else "")+name+".json")
    destination = path(args.output or ("matched" if args.controls else "real"))
    destination.parent.mkdir(exist_ok=True)
    if destination.exists():
        raise FileExistsError(destination)
    if args.controls:
        result = controls(args.prefix)
        print("Six images, frame identities, receiver counts and ray counters matched")
    else:
        result = measure(args.prefix or "bench", read(path(args.controls_file)), args.prefix)
        result["matched"] = digest(path(args.controls_file))
        for name, group in result["panels"].items():
            print(name, {k:(v["passingRuns"],v["worstRunP95"]) for k,v in group["summaries"].items()})
    here = Path(__file__).resolve().parent
    result["scripts"] = {p.name:digest(p) for p in here.glob("budget*.py")}
    with destination.open("x", encoding="utf8", newline="\n") as out:
        out.write(json.dumps(result, ensure_ascii=False, indent=2, allow_nan=False)+"\n")


if __name__ == "__main__":
    main()
