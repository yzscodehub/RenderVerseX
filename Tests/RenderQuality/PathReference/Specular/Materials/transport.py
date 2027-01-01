"""Test whether the whole-room residual is consistent with changed incident illumination.

Compare the original room, the fractional room, and the fractional room with
only the final receiver multiplier disabled. A shared nearest distance is a
classification aid; it is not an identity for all bounces of the 16 rays.
"""
import argparse
from pathlib import Path

import numpy as np

from receiver import IDENTITY, COUNTERS, energy, capture, evidence, require


def compare_lighting(original, actual, incident, nearest, factor):
    require(original.shape == actual.shape == incident.shape == (len(nearest), 3) and
            len(nearest) > 0 and np.isfinite(nearest).all() and
            np.all((np.abs(nearest) > 0) & (np.abs(nearest) <= 65504)), "Invalid first returns")
    original, actual, incident = (x.astype("f8") for x in (original, actual, incident))
    delta = actual - factor * original
    tolerance = factor * energy.ulp(original) + energy.ulp(actual) + 2e-7
    outside = np.abs(delta) > tolerance
    receiver = np.abs(actual - factor * incident) > factor * energy.ulp(incident) + energy.ulp(actual) + 2e-7
    groups = dict(opaque=(nearest > 0) & (nearest < 65504), thin=(nearest < 0) & (nearest > -65504),
                  sky=nearest == 65504, rejected=nearest == -65504)
    classified = {k: int(outside[mask].sum()) for k, mask in groups.items()}
    below = int((delta < -tolerance).sum())
    unchanged = int(np.count_nonzero(actual != incident)) if factor == 1 else None
    return dict(components=int(delta.size), above=int((delta > tolerance).sum()), below=below,
                outsideByNearest=classified, receiverOutside=int(receiver.sum()),
                unchangedCoatDifferences=unchanged,
                consistent=not (below or receiver.any() or classified["sky"] or classified["rejected"] or unchanged))


def measure(api, pins):
    backend = {"dx": "dx12", "vk": "vulkan"}[api]
    study = evidence.bind("spec-mx-analysis-" + api, pins)
    check = evidence.bind("spec-receiver-check-" + api, pins)
    require(study["schema"] == energy.SCHEMA and check["schema"] == IDENTITY and
            study["backend"] == check["backend"] == backend and
            study["qualified"] == check["wholeRoomQualified"], "Unmatched studies")
    observations = {}
    for source in ("e", "p"):
        kinds = ("u" + source, "f" + source)
        pairs = [energy.load(study["labels"][k]["beauty"], backend, k, "beauty", pins) for k in kinds]
        pairs.append(energy.load(f"spec-receiver-f{source}-{api}", backend, kinds[1], "beauty", pins))
        require([d["package"] for d, _ in pairs] ==
                ["spec-pair-cook-" + api] * 2 + ["spec-receiver-cook-" + api] and
                len({(d["commit"], d["build"]) for d, _ in pairs}) == 1, "Different programs")
        for seed in energy.SEEDS:
            shots = [rows["fixed", seed] for _, rows in pairs]
            first = shots[0]
            for row, _, camera in shots[1:]:
                require(camera == first[2] and all(row["signal"][k] == first[0]["signal"][k]
                                                   for k in (*COUNTERS, "exposure")),
                        "Exposure, trajectory or ray counts differ")
            signals = [capture.readback.read(folder) for _, folder, _ in shots]
            for s in signals[1:]:
                require(all(np.array_equal(s[k], signals[0][k]) for k in ("depth", "guide", "active")) and
                        np.array_equal(s["raw"][..., 3], signals[0]["raw"][..., 3]),
                        "Non-equivalent receiver or first-return data")
            masks = [energy.material_sites(s) for s in signals]
            for role, factor in energy.derived.FACTORS.values():
                require(all(np.array_equal(m[role], masks[0][role]) for m in masks[1:]), "Changed material roles")
                active = masks[0][role] & signals[0]["active"]
                colors = [s["raw"][active, :3] for s in signals]
                key = f"{source}-{seed}"
                record = compare_lighting(*colors, signals[0]["raw"][active, 3], factor)
                original = study["strength"][key][role]
                control = check["measurements"]["f"+key][role]
                require(original["outside"] == record["above"] + record["below"] and
                        control["outside"] == record["receiverOutside"] and
                        original["samples"] == record["components"] == control["samples"],
                        "Recomputed counts disagree with the measured studies")
                observations[key+"-"+role] = record
    return dict(wholeRoomQualified=study["qualified"], receiverQualified=check["qualified"],
                measurements=observations, consistent=all(v["consistent"] for v in observations.values()))


def main(tag):
    folder = capture.destination(tag)
    pins = {p:capture.digest(p) for p in (Path(__file__).resolve(), Path(energy.__file__))}
    results = {api:measure(api, pins) for api in ("dx", "vk")}
    capture.verify(pins)
    folder.mkdir()
    capture.write_json(folder/"result.json", dict(schema="RVX.CoatTransportComparison.v1", passed=True,
        results=results, pins={str(k):v for k,v in pins.items()}))
    for api, result in results.items():
        print(api, "whole room", result["wholeRoomQualified"], "receiver", result["receiverQualified"],
              "consistent with secondary lighting", result["consistent"])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    main(**vars(parser.parse_args()))
