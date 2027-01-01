"""Compare GPU intervals within the same 2K offscreen graph in both pass orders."""
import argparse
import csv
import json
from pathlib import Path
import re

import numpy as np

from cooked import require
from grid_native import raster
from hierarchy import project
from library_gpu import validate
from resident import projection
from stage import HOME, digest, save
from stream import READBACK, run_verified


def summarize(output, table, route, order, expected):
    native = output/"out"
    depth = {tick:digest(native/f"{tick}.full") for tick in READBACK}
    require(all(depth[tick] == expected[tick] for tick in READBACK), "Original geometry depth mismatch")
    lower = table["lo"][:, 0].reshape(20,256,3).min(axis=1).astype(float)
    upper = table["hi"][:, 0].reshape(20,256,3).max(axis=1).astype(float)
    with (native/"timing.csv").open() as stream:
        rows = [{k:int(v) for k,v in row.items()} for row in csv.DictReader(stream)]
    values, other, triangles = [], [], []
    require(len(rows) == 420, "Incomplete sequence")
    for pose, row in zip(route["poses"], rows, strict=True):
        frustum, _, _ = project(lower, upper, projection(pose,route).astype(float), 2560, 1440)
        require(row["tick"] == pose["tick"] and row["tiles"] == int(frustum.sum()) > 0,
                "Direct frustum population drift")
        freq, bits = row["frequency"], row["bits"]
        require(freq > 0 and 0 < bits <= 64 and freq == rows[0]["frequency"] and bits == rows[0]["bits"],
                "Changed timestamp properties")
        for prefix in ("direct","stream"):
            elapsed = (row[prefix+"End"]-row[prefix+"Start"]) % (1<<bits)
            require(0 < elapsed == row[prefix+"Ticks"] < freq*2, "Invalid GPU duration")
        first, last = ("direct","stream") if order == "direct-first" else ("stream","direct")
        require((row[last+"Start"]-row[first+"End"]) % (1<<bits) < freq*2, "Overlapping GPU intervals")
        values.append(1000.*row["directTicks"]/freq)
        other.append(1000.*row["streamTicks"]/freq)
        triangles.append(row["tiles"]*524288)
    results = {}
    for label, lo, hi in (("measured",61,420),("overview",61,100),("near",241,300),("cut",331,350)):
        ref, test = [np.asarray(data[lo-1:hi]) for data in (values,other)]
        def metrics(a):
            return dict(mean=float(a.mean()), p50=float(np.median(a)), p95=float(np.percentile(a,95)))
        results[label] = dict(ticks=[lo,hi], directMs=metrics(ref), streamMs=metrics(test),
                              pairedDeltaMs=metrics(test-ref), faster=int((test<ref).sum()),
                              directTriangles=int(sum(triangles[lo-1:hi])))
    return dict(order=order, clockHz=rows[0]["frequency"], bits=rows[0]["bits"], depths=depth,
                timing=digest(native/"timing.csv"), evidence=digest(output/"result.json"), intervals=results)


def main(source, target, backend="vulkan", fresh_full=False):
    require(HOME.resolve()==HOME and re.fullmatch(r"[a-z][a-z0-9-]{0,45}/sector-000", source) and
            re.fullmatch(r"[a-z][a-z0-9-]{0,45}", target), "Use local tags and the original full-detail sector")
    root, output = HOME/source, HOME/target
    require(root.resolve() == root, "Unexpected input location")
    table = validate(root, 0)
    route = json.loads((root/"route.json").read_bytes())
    output.mkdir()
    require(backend in ("vulkan", "dx12"), "Unknown timing backend")
    if fresh_full or backend != "vulkan":
        reference = output/"full.json"
        captures = []
        for tick in READBACK:
            pose = route["poses"][tick-1]
            require(pose["tick"] == tick, "Unexpected camera index")
            _, control = raster(root, output/f"full-{tick}", table, np.zeros(len(table), dtype=int),
                                projection(pose, route), backend)
            captures.append(dict(tick=tick, full=control))
        save(reference, dict(backend=backend, source=source, captures=captures))
    else:
        reference = HOME/"raster-checked/result.json"
        captures = json.loads(reference.read_bytes())["captures"]
    expected = {row["tick"]:row["full"]["depth"] for row in captures}
    if reference.parent != output:
        expected[60] = expected[420] = expected[1]
    results = []
    for order in ("direct-first", "stream-first"):
        folder = output/order
        run_verified(root, folder, table, route, False, "tiers", order=order, backend=backend)
        native = json.loads((folder/"result.json").read_bytes())
        require(native["backend"] == backend and all(r["full"]["device"] == native["adapter"] for r in captures),
                "Wrong full-detail control adapter")
        result = summarize(folder, table, route, order, expected)
        print(order, result["intervals"]["measured"], flush=True)
        results.append(result)
    require(results[0]["depths"] == results[1]["depths"], "Reference depth drift")
    save(output/"result.json", dict(schema="RVX.GridTiming.v1", runs=results, backend=backend,
         runner=digest(Path(__file__)), reference=digest(reference)))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source")
    parser.add_argument("target")
    parser.add_argument("--backend", choices=("dx12", "vulkan"), default="vulkan")
    parser.add_argument("--fresh-full", action="store_true")
    main(**vars(parser.parse_args()))
