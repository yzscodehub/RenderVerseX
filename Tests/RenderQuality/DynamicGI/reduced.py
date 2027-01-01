"""Measure the quality and whole-frame cost of 1/2/4 samples on the same layered GI path."""
import argparse
import copy
from pathlib import Path
import re

import numpy as np

from layered import catalog
from lights import delta
from probes import HOME, verify
import profile_probes
from response import THRESHOLDS, captured, static_detail
from room import SEEDS, check, sha, write

BUDGETS = (4, 2, 1)
MODES = ("both", "moved", "jump", "sweep", "settle")
TIMED = (4, 2, 1, 1, 2, 4)
PERF_FIELDS = ("opaqueDraws", "visibleObjects", "packetReferenceCount", "packetReferenceBytes",
               "directionalShadowDraws", "localShadowDraws")


def check_work(input_record, reduced, spp):
    check(type(spp) is int and spp in BUDGETS, "Unknown budget")
    check(input_record["sceneRevision"] == reduced["sceneRevision"] and reduced["lights"] == 2 and
          reduced["truncated"] == 0, "Wrong lighting or truncated transport")
    for key in ("rays", "hits", "visible", "emitted"):
        target = input_record[key]*spp/4
        # Sampling noise affects the secondary path and light connection count.
        tolerance = .03 if key in ("visible", "emitted") else .01
        check(0 < reduced[key] and abs(reduced[key]-target) <= tolerance*target,
              "Recorded work does not follow the requested sample count: "+key)


def detail_pass(detail):
    low, high = THRESHOLDS["staticHighContrastGradientRatio"]
    return bool(max(detail["rgb"]["mae"]) <= THRESHOLDS["staticChannelMaeLimit8Bit"] and
                abs(detail["lumaMeanBias"]) <= THRESHOLDS["staticLumaMeanBiasLimit8Bit"] and
                detail["highContrastLumaMae"] <= THRESHOLDS["staticHighContrastLumaMaeLimit8Bit"] and
                low <= detail["highContrastGradientRatio"] <= high)


def quality(root, seed, index, controls, evidence, backend, pilot):
    images, records, rows = {}, {}, {}
    order = BUDGETS if index % 2 == 0 else BUDGETS[::-1]
    modes = ("both", "moved", "sweep") if pilot else MODES
    for spp in order:
        images[spp], records[spp] = {}, {}
        for mode in modes:
            host = "candidate" if spp != 4 else "baseline"
            record, image = captured(root, host, seed, mode, f"{spp}-{mode}", controls, evidence, layers=True,
                                     backend=backend, samples=spp, shared=True)
            evidence[-1]["samples"] = spp
            records[spp][mode] = record
            images[spp][mode] = image
    reference = images[4]["moved"]
    roi = np.abs(images[4]["both"][:, 2].astype(np.int16)-reference[:, 2]) >= 8
    check(roi.any() and not roi.all(), "Missing light-change region")
    for spp in BUDGETS:
        scores = {}
        for mode in modes:
            check_work(records[4][mode], records[spp][mode], spp)
            image = images[spp][mode]
            scores[mode] = dict(full=delta(image, reference), changed=delta(image[roi], reference[roi]),
                                rest=delta(image[~roi], reference[~roi]))
        static = {m:static_detail(images[4][m], images[spp][m]) for m in ("both", "moved")}
        transient = static_detail(reference, images[spp]["sweep"])
        initial, sweep = (scores[m]["full"]["mae"][2] for m in ("both", "sweep"))
        gates = dict(static=all(detail_pass(s) for s in static.values()),
                     early=sweep < min(initial, delta(images[4]["both"], reference)["mae"][2]),
                     transientDetail=transient["highContrastLumaMae"] <=
                         static_detail(reference, images[4]["sweep"])["highContrastLumaMae"] +
                         THRESHOLDS["highContrastMaeSlack8Bit"])
        if not pilot:
            gates.update(late=scores["settle"]["full"]["mae"][2] < sweep and
                         scores["settle"]["full"]["mae"][2] <= delta(images[4]["settle"], reference)["mae"][2]+.05,
                         immediate=scores["jump"]["changed"]["mae"][2] < scores["both"]["changed"]["mae"][2])
        rows[str(spp)] = dict(scores=scores, static=static, sweepDetail=transient, gates=gates)
        print(seed, spp, "spp, 20-frame blue MAE", round(sweep, 4), "gates", gates, flush=True)
    return dict(seed=seed, changedPixels=int(roi.sum()), budgets=rows)


def fingerprint(controls, spp):
    value = copy.deepcopy(controls)
    tokens = value["renderConfiguration"].split("|")
    field = f"room-gi-samples={spp}"
    check(tokens.count(field) == 1 and sum(t.startswith("room-gi-samples=") for t in tokens) == 1,
          "Mixed sample counts")
    tokens.remove(field)
    value["renderConfiguration"] = "|".join(tokens)
    return value


def benchmark(root, backend):
    runs = []
    reference = None
    for index, spp in enumerate(TIMED):
        loc = root/f"{root.name}-time-{index}"
        result, work = profile_probes.run(root/"baseline", loc, backend=backend, lights=True, layers=True, samples=spp)
        if reference is None:
            reference = work
            controls = fingerprint(result["controls"], spp)
        check(all(a[k] == b[k] for a, b in zip(reference, work, strict=True) for k in PERF_FIELDS)
              and fingerprint(result["controls"], spp) == controls, "Unpaired benchmark work")
        result.update(spp=spp, directory=loc.name)
        runs.append(result)
    return runs


def main(tag, backend, pilot):
    check(HOME.resolve() == HOME and re.fullmatch("[a-z][a-z0-9-]{0,40}", tag), "Use a fresh local tag")
    folder = HOME/tag
    folder.mkdir()
    records, controls, rows, runs = [], {}, [], []
    tools = {name:sha(Path(__file__).with_name(name)) for name in ("profile_probes.py", "layered.py", "reduced.py")}
    result = dict(schema="RVX.G3.RayBudget.v1", backend=backend, pilot=pilot, quality=rows, controls=controls,
                  evidence=records, timing=runs, thresholds=THRESHOLDS, tools=tools, status="invalid")
    try:
        pins = catalog(folder, backend, shared=True)
        result["inputs"] = sha(folder/"inputs.json")
        verify(folder, pins)
        for index, seed in enumerate(SEEDS[:1] if pilot else SEEDS):
            rows.append(quality(folder, seed, index, controls, records, backend, pilot))
        verify(folder, pins)
        if not pilot:
            runs.extend(benchmark(folder, backend))
        verify(folder, pins)
        for name, h in tools.items():
            check(sha(Path(__file__).with_name(name)) == h, "Runner changed during measurement")
        for item in (*records, *runs):
            for name, value in item["files"].items():
                check(sha(folder/item["directory"]/name) == value, "Capture or timing file changed")
        result["eligibility"] = {}
        for spp in BUDGETS:
            trials = [r for r in runs if r["spp"] == spp]
            visual = all(all(r["budgets"][str(spp)]["gates"].values()) for r in rows)
            fast = len(trials) == 2 and all(r["fps"] >= 60 and r["presentP95"] <= 1000/60 for r in trials)
            result["eligibility"][str(spp)] = dict(visual=visual, fast=fast, qualified=visual and fast and not pilot)
        result["status"] = "pilot-only" if pilot else "measured"
    except Exception as error:
        result["error"] = str(error)
        raise
    finally:
        write(folder/"result.json", result)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--backend", choices=("dx12", "vulkan"), required=True)
    parser.add_argument("--pilot", action="store_true")
    main(**vars(parser.parse_args()))
