"""Validate five linear RGBA16F planes in isolated, non-timing SceneGI captures."""
import argparse
import json
from pathlib import Path
import re

import numpy as np

import adaptive_capture as capture
import adaptive_pairs as pairs
from matrix import digest, expect, parse, checked_bytes, require
import scene_transport as scene
import station_repeat


STAGES = ("raw", "spatial1", "spatial2", "temporal", "replacement")
TAG = "RVX_LINEAR_"
PRE = pairs.replay.PREFIX + TAG
IDS = r" frame=(\d+) request=(\d+) stage=(\d+)"
BLOCK = re.compile(PRE + "GRID" + IDS + r" first=(\d+) data=([a-f0-9]{2880})")
SUMMARY = re.compile(PRE + "RESULT" + IDS + r" plane=([a-f0-9]{64}) grid=([a-f0-9]{64})")
GRID = (45, 80, 3)
MAX_SUM = 32*32*65504*(1 << 24)


def decode(log, rows, stage_names=STAGES):
    """An integer is one binary16 subnormal step. All 1,024 RGB values enter each tile sum."""
    lines = iter(line for line in log.decode("utf-8-sig", "replace").splitlines() if TAG in line)

    def packet(pattern, row, stage):
        m = pattern.fullmatch(next(lines, ""))
        require(m and [int(m[k]) for k in (1, 2, 3)] == [row["frameSequence"], row["requestId"], stage],
                "Wrong linear frame, request or pass")
        return m

    grids = []
    for row in rows:
        images = {}
        planes = row["linear"] = {}
        for stage, name in enumerate(stage_names):
            raw = bytearray()
            for first in range(0, 80*45, 60):
                m = packet(BLOCK, row, stage)
                require(int(m[4]) == first, "Wrong grid offset")
                raw.extend(bytes.fromhex(m[5]))
            end = packet(SUMMARY, row, stage)
            require(digest(raw) == end[5], "Grid digest mismatch")
            if not stage and "adaptiveResult" in row:
                expect(row["adaptiveResult"], raw=end[4])
            grid = np.frombuffer(raw, dtype="<i8").reshape(GRID)
            require(np.all((grid >= -MAX_SUM) & (grid <= MAX_SUM)), "Out of range RGB16F sum")
            if not stage:
                require(np.all(grid >= 0) and np.any(grid > 0), "Empty or negative incident energy")
            images[name] = grid
            planes[name] = dict(plane=end[4], grid=end[5], sumRGB=(grid.sum(axis=(0, 1))/float(1 << 24)).tolist())
        grids.append(images)
    require(next(lines, None) is None, "Extra linear observation")
    return grids


def changed_tiles(a, b):
    require(a.shape == b.shape == GRID and a.dtype == b.dtype == np.dtype("<i8"), "Invalid grid")
    different = (a != b).any(axis=2)
    y, x = np.nonzero(different)
    delta = np.abs(b-a)
    return dict(changedTiles=len(y), firstTile=[int(x[0]), int(y[0])] if len(y) else None,
                maxAbsTileSum=float(delta.max()) / (1 << 24))


def compare(left, right, before, after):
    result = []
    for x, y, a, b in zip(left["frames"], right["frames"], before, after, strict=True):
        expect(y, tick=x["tick"])
        inputs = capture.audit.matched_frame(x, y) + capture.audit.differences(
            x, y, station_repeat.ORDER + station_repeat.IDENTITY)
        steps = {}
        for key in STAGES:
            delta = changed_tiles(a[key], b[key])
            lhs, rhs = x["linear"][key], y["linear"][key]
            same = lhs["plane"] == rhs["plane"]
            require((lhs["grid"] == rhs["grid"]) == (delta["changedTiles"] == 0) and
                    (not same or not delta["changedTiles"]), "Linear digest inconsistency")
            steps[key] = dict(same=same, **delta)
        same_work = capture.work(x) == capture.work(y)
        same_maps = all(x["adaptiveResult"][k] == y["adaptiveResult"][k] for k in ("plan", "map"))
        image = np.abs(capture.audit.read_rgb(left, x).astype(np.int16)-capture.audit.read_rgb(right, y))
        pixels = int(image.any(axis=2).sum())
        stage = next((k for k in STAGES if not steps[k]["same"]), "display" if pixels else None)
        result.append(dict(tick=x["tick"], inputDifferences=inputs, sameWork=same_work, sameMaps=same_maps,
                           planes=steps, differentPixels=pixels, peak=int(image.max()), firstPlane=stage,
                           passed=not inputs and same_work and same_maps and stage is None))
    return result


def collect(result):
    prefix = result["prefix"]
    require(re.fullmatch("[A-Za-z0-9][A-Za-z0-9-]*", prefix), "Invalid prefix")
    ledger = parse(checked_bytes(scene.ROOT/"feature_list.json"))
    product = capture.first.product(prefix, "vulkan", ledger)
    result.update(archiveSha256=product["archiveSha256"], executableSha256=product["executableSha256"])
    runs, data = result["observations"], []
    for name in station_repeat.run_names(prefix, "vulkan", "window", None):
        state, log = capture.capture(name, "vulkan", "window", capture.OBSERVE, ledger, product)
        pairs.analyze_arm(log, state, "observe")
        require(state["sameFramePassed"], "Missing real samples")
        data.append(decode(log, state["frames"]))
        runs.append(state)
    station_repeat.independent(runs)
    for i in (1, 2):
        issues = capture.audit.matched_inputs(runs[0], runs[i])
        frames = compare(runs[0], runs[i], data[0], data[i])
        result["comparisons"].append(dict(trial=runs[i]["run"], inputs=issues, frames=frames,
                                          passed=not issues and all(x["passed"] for x in frames)))
    require(capture.first.product(prefix, "vulkan", ledger) == product, "Changed diagnostic archive")
    result["evidenceComplete"] = True
    result["passed"] = all(x["passed"] for x in result["comparisons"])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    result = dict(schema="RVX.SceneGIStages.v1", prefix=args.prefix, errors=[], observations=[], comparisons=[],
                  diagnosticOnly=True, passed=False, evidenceComplete=False)
    with args.output.open("x", encoding="utf8") as stream:
        try:
            collect(result)
        except capture.first.BAD_EVIDENCE as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
        json.dump(result, stream, indent=2, allow_nan=False)
        stream.write("\n")
    for pair in result["comparisons"]:
        print(pair["trial"], [(r["tick"], r["firstPlane"], r["differentPixels"]) for r in pair["frames"]])
    if not result["passed"]:
        print(result["errors"])
        raise SystemExit(1)


if __name__ == "__main__":
    main()
