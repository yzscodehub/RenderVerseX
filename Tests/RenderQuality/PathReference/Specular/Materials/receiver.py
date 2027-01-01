"""Separate the receiver's coat multiplier from changes in secondary surface lighting.

Both arms use the fractional Cooked room. Only the final primary multiplier in
the diagnostic ray generator is changed. Closest-hit shaders, random directions,
rejections and all other camera, probe and material inputs must match.
"""
import argparse
from pathlib import Path
import shutil

import numpy as np

import energy
from energy import HOME, capture, evidence, require
from capture import ROOT, cook, digest

INCLUDE = "RayTracing/FilteredClearcoat.hlsli"
GUIDES = ("material", "depth", "guide", "tag", "eligible", "active", "route", "weight", "baseline", "scene")
COUNTERS = ("rays", "hits", "through", "scheduled", "proposals", "rejected", "opaque", "thin", "sky")
IDENTITY = "RVX.UnitCoatReceiver.v1"


def unit_source(text):
    formula = "sum * ((-tag) * RVXExposureProducerScale(GIExposure[0]) / float(samples))"
    require(text.count(formula) == 1 and text.count("GITraceIncident(") == 1 and
            text.index("GITraceIncident(") < text.index(formula), "Unknown coat estimator")
    return text.replace(formula, formula.replace("(-tag)", "1.0"))


def make_control(root, api, pins):
    parent = "spec-pair-cook-" + api
    base = evidence.bind(parent, pins)
    src, out = root/"source", root/"Shaders"
    backend = {"dx": "DX12", "vk": "Vulkan"}[api]
    require(base["schema"] == cook.SCHEMA and base["backend"] == backend.lower() and
            base["grid"] and base["recovery"] and
            cook.inventory(HOME/parent/"source") == base["sources"] and
            cook.inventory(HOME/parent/"Shaders") == base["shaders"], "Unmatched paired room")
    capture.verify(base["pins"])
    shutil.copytree(HOME/parent/"source", src)
    catalog = HOME/parent/"programs.rvxshadercatalog.json"
    spec = capture.read(catalog)
    raygen, = [row for row in spec["programs"] if row["asset"] == cook.SECONDARY and
               row["stage"] == "RayGeneration" and row["entry"] == "DiffuseGIRayGen" and backend in row["backends"]]
    single = root/"receiver.rvxshadercatalog.json"
    cook.write(single, {**spec, "programs": [raygen]})
    original = cook.hybrid.pilot.compile_one(root, single, backend, "original")
    key = base["extra"]
    reference = cook.parts(original, backend)
    require(original.relative_to(root/"original").as_posix() == key and
            reference == cook.parts(HOME/parent/"Shaders"/key, backend), "Ray generator control drift")
    source = src/INCLUDE
    source.write_text(unit_source(source.read_text(encoding="utf-8-sig")), encoding="utf8", newline="\n")
    changed = cook.hybrid.pilot.compile_one(root, single, backend, "unit")
    require(changed.relative_to(root/"unit").as_posix() == key, "Changed program key")
    cook.hybrid.compatible(reference, cook.parts(changed, backend))
    shutil.copytree(HOME/parent/"Shaders", out)
    shutil.copyfile(changed, out/key)
    programs, sources = cook.inventory(out), cook.inventory(src)
    require(programs == {**base["shaders"], key: digest(changed)} and
            sources == {**base["sources"], INCLUDE: digest(source)}, "Change outside receiver raygen")
    keys = {k: base[k] for k in ("primary", "producer", "resolve", "extra", "filter", "trace", "recovery")}
    delta = {**base["changed"], key: digest(changed)}
    cook.check_package(base["stock"], programs, delta, **keys)
    for path in (catalog, single, original, changed, source):
        pins[path] = digest(path)
    capture.verify(base["pins"])
    return dict(schema=cook.SCHEMA, **keys, backend=base["backend"], sourcePackage=parent,
                receiverControl=IDENTITY, stock=base["stock"], grid=True, changed=delta,
                shaders=programs, sources=sources,
                pins={**base["pins"], **{p.relative_to(ROOT).as_posix(): h for p, h in pins.items()}})


def compare_signals(actual, control, roles):
    require(all(np.array_equal(actual[k], control[k]) for k in GUIDES) and
            np.array_equal(actual["raw"][..., 3], control["raw"][..., 3]),
            "Geometry, routing, receiver inputs or trace distances changed")
    # Retain all active observations, including sky-only and rejected proposals.
    require(np.array_equal(sum(mask.astype(int) for mask in roles.values()), actual["eligible"]),
            "Incomplete or overlapping receiver roles")
    result = {}
    for name, factor in energy.derived.FACTORS.values():
        mask = roles[name] & actual["active"]
        require(mask.any() and np.all(actual["tag"][mask] == -factor), "Wrong receiver factor")
        full = control["raw"][mask, :3].astype("f8")
        measured = actual["raw"][mask, :3].astype("f8")
        require((full > 0).any() and (measured > 0).any(), "No receiver energy")
        error = np.abs(measured - factor * full)
        bound = energy.ulp(measured) + factor * energy.ulp(full) + 2e-7
        result[name] = dict(**energy.summarize(error, bound), factor=factor,
                            receivers=int(mask.sum()), ratio=float(measured.sum()/full.sum()))
    return result


def check_capture(api, pins):
    backend = {"dx": "dx12", "vk": "vulkan"}[api]
    unisolated = evidence.bind("spec-mx-analysis-" + api, pins)
    ordinary = "spec-pair-cook-" + api
    control = "spec-receiver-cook-" + api
    base, trial = [evidence.bind(x, pins) for x in (ordinary, control)]
    key = base["extra"]
    require(trial["sourcePackage"] == ordinary and trial["receiverControl"] == IDENTITY and
            trial["shaders"][key] != base["shaders"][key] and
            trial["shaders"] == {**base["shaders"], key: trial["shaders"][key]} and
            unisolated["schema"] == energy.SCHEMA and unisolated["backend"] == backend,
            "Unbound receiver control")
    data = {}
    for kind in ("fe", "fp"):
        a, sample = energy.load(unisolated["labels"][kind]["beauty"], backend, kind, "beauty", pins)
        b, unit = energy.load(f"spec-receiver-{kind}-{api}", backend, kind, "beauty", pins)
        require(a["package"] == ordinary and b["package"] == control and
                a["commit"] == b["commit"] and a["build"] == b["build"] and
                b["stage"] == {**a["stage"], "Shaders/"+key: trial["shaders"][key]},
                "Unmatched receiver deployments")
        for seed in energy.SEEDS:
            x, folder, trajectory = sample["fixed", seed]
            y, reference, track = unit["fixed", seed]
            require(trajectory == track and x["measured"]["receipt"] == y["measured"]["receipt"] and
                    all(x["signal"][n] == y["signal"][n] for n in COUNTERS),
                    "Changed camera, probe, or aggregate ray work")
            signals, full = [capture.readback.read(path) for path in (folder, reference)]
            data[f"{kind}-{seed}"] = compare_signals(signals, full, energy.material_sites(signals))
    qualified = all(v["outside"] == 0 for group in data.values() for v in group.values())
    print(backend, "isolated receiver", qualified, "original whole-room", unisolated["qualified"])
    return dict(schema=IDENTITY, backend=backend, measurements=data, qualified=qualified,
                wholeRoomQualified=unisolated["qualified"], wholeRoomExceptions=unisolated["exceptions"],
                scope="Receiver coefficient only. Original whole-room results and eligibility remain separate.",
                pins={str(p):h for p,h in pins.items()})


def main(action, tag, api):
    root = capture.destination(tag)
    pins = {p:digest(p) for p in (Path(__file__).resolve(), Path(energy.__file__), Path(evidence.__file__))}
    result = dict(passed=False, action=action)
    root.mkdir()
    try:
        result.update(make_control(root, api, pins) if action == "cook" else check_capture(api, pins))
        capture.verify(pins)
        result["passed"] = True
    except Exception as exc:
        result["failure"] = f"{type(exc).__name__}: {exc}"
        raise
    finally:
        capture.write_json(root/"result.json", result)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=("cook", "check"))
    parser.add_argument("tag")
    parser.add_argument("--api", choices=("dx", "vk"), required=True)
    main(**vars(parser.parse_args()))
