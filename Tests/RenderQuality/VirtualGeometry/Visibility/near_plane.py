"""Measure the corrected 32-bit visibility path across actual near-plane intersections."""
import argparse
from pathlib import Path
import re

import numpy as np

import estimate
from benchmark import HOME, ROOT, TRIANGLES, VIEWS, bind, differences, digest, gorge, read, require, save, study, validate_grid

# Distances lie inside the visible rock depth ranges at these two bookmarks.
# Camera position, field of view, jitter, far plane and scene transforms stay fixed.
CUTS = {"hero": 36.0, "forest": 7.0}


def cut_view(name, bookmark, mode):
    near = CUTS[name]
    require(bookmark["id"] == name and 0. < bookmark["nearPlane"] < near < bookmark["farPlane"],
            "Cut must shorten the original depth interval")
    adjusted = dict(bookmark, nearPlane=near)
    for before, after in zip(gorge.cameras(bookmark, mode), gorge.cameras(adjusted, mode), strict=True):
        require(np.isfinite(after).all() and np.array_equal(before[[0, 1, 3]], after[[0, 1, 3]]) and
                not np.array_equal(before[2], after[2]), "Expected a depth-only change in both cameras")
    return adjusted


def check_cut(prior, current):
    audit = current["audit"]
    grid = current["correction"]
    require(prior["adapter"] == current["adapter"] and
            (prior["view"], prior["mode"]) == (current["view"], current["mode"]) and
            prior["files"]["view.bin"] != current["files"]["view.bin"],
            "Mismatched camera controls or device")
    require(prior["correction"]["clipped"] == 0 and prior["audit"]["groups"]["near"]["covered"] == 0,
            "Original view must have no near clipping")
    require(audit["sha256"]["sourceIds"] != prior["audit"]["sha256"]["sourceIds"] and
            audit["sha256"]["originalDepth"] != prior["audit"]["sha256"]["originalDepth"] and
            audit["groups"]["near"]["covered"] > 0 and audit["uniqueTriangles"]["near"] > 0 and grid["clipped"] > 0,
            "Missing independently observed near-plane intersections")
    require(not any(audit["failures"].values()) and current["referenceSignalsVerified"] and current["motionVerified"],
            "Inexact reference raster or missing forward control signal")
    validate_grid(grid, audit)
    return {key: audit["groups"]["near"][key]["over"] for key in study.LIMITS}


def repaired(before, after):
    require(0 < after["repair"]["candidates"] < TRIANGLES and after["repair"]["draws"] == 1,
            "Missing sparse repair draw")
    require(before["correction"]["badByCode"][:3] == [0, 0, 0] and before["correction"]["badByCode"][3] > 0,
            "No isolated clipped failure in the control")
    for key in ("packed", "corrected", "uncertain", "clipped", "nonuniformTriangles"):
        require(before["correction"][key] == after["correction"][key], "Repair changed the visibility buffer")
    require(after["qualified"] and not any(after["correction"]["badByCode"]), "Incomplete clipped repair")


def clip_reference(backend, pins, source_hash):
    folder = HOME/("clip-"+backend)
    bind(pins, folder/"result.json")
    doc = read(folder/"result.json")
    require(doc["schema"] == "RVX.Visibility.NearPlane.v1" and doc["status"] == "measured" and
            doc["backend"] == backend and doc["cuts"] == CUTS and doc["limits"] == study.LIMITS and
            doc["sourceIndexSha256"] == source_hash and doc["qualifiedFrames"] == 0,
            "Expected the original clipped observations")
    index = estimate.scene_index(doc["results"])
    for (name, mode), item in index.items():
        path = folder/(name+"-"+mode)
        for key in ("command.json", "view.bin", "host.log", "out/audit.json", "out/grid.json"):
            bind(pins, path/key, item["files"][key])
        require(read(path/"out/audit.json") == item["audit"] and read(path/"out/grid.json") == item["correction"]
                and read(path/"command.json")[-2] == "--visibility-correct" and
                study.native_log((path/"host.log").read_text("utf8"), TRIANGLES) == item["adapter"] and
                not study.validate(item["audit"], mode, TRIANGLES, source_hash)["qualified"],
                "Missing native cut evidence")
        validate_grid(item["correction"], item["audit"])
    return index


def measure(tag, backend, repair=False):
    require(Path.cwd().resolve() == ROOT and HOME.resolve() == HOME and re.fullmatch("[a-z][a-z0-9-]{0,45}", tag),
            "Expected a fresh checkout-local tag")
    root = HOME/tag
    root.mkdir()
    pins, frames = {}, []
    report = dict(schema="RVX.Visibility.NearPlane.v1", status="invalid", qualified=False, backend=backend,
                  triangles=TRIANGLES, limits=study.LIMITS, cuts=CUTS, reference="runnerup-"+backend,
                  extent=[2560, 1440], pins=pins, results=frames,
                  scope="Same-frame forward raster and clipped visibility over the original 24 rock instances.")
    try:
        bind(pins, Path(__file__).resolve())
        records, bookmarks, source_hash = estimate.inputs(pins)
        prior = estimate.reference(backend, pins, records, bookmarks, source_hash)
        if repair:
            baseline = clip_reference(backend, pins, source_hash)
            report["clipReference"] = "clip-"+backend
        report["sourceIndexSha256"] = source_hash
        for name, mode in estimate.SCENES:
            camera = cut_view(name, bookmarks[name], mode)
            item = study.frame(root, name, mode, backend, records, camera, TRIANGLES, source_hash, {}, False, True,
                               repair=repair)
            frames.append(item)
            for file, expected in item["files"].items():
                bind(pins, root/item["directory"]/file, expected)
            item["nearExceedances"] = check_cut(prior[name, mode], item)
        indexed = estimate.scene_index(frames)
        if repair:
            study.reference_match(frames, list(baseline.values()))
            for key, item in indexed.items():
                repaired(baseline[key], item)
            clean = root/"uncut"
            clean.mkdir()
            report["uncut"] = []
            for name, mode in estimate.SCENES:
                item = study.frame(clean, name, mode, backend, records, bookmarks[name], TRIANGLES, source_hash,
                                   {}, False, True, repair=True)
                report["uncut"].append(item)
                for file, expected in item["files"].items():
                    bind(pins, clean/item["directory"]/file, expected)
                require(item["qualified"] and item["repair"] == dict(candidates=0, draws=0) and
                        not differences(prior[name, mode], item), "Uncut scene changed or needed additional work")
        checks = {name: study.camera_control({mode: indexed[name, mode]["audit"]["sha256"] for mode in study.MODES})
                  for name in VIEWS}
        require(all(check["passed"] for check in checks.values()), "Motion or jitter controls failed")
        require(all(digest(ROOT/file) == expected for file, expected in pins.items()),
                "Input or output changed during measurement")
        report.update(status="measured", cameraControls=checks, qualified=all(v["qualified"] for v in frames),
                      qualifiedFrames=sum(v["qualified"] for v in frames))
    except Exception as exc:
        report["error"] = f"{type(exc).__name__}: {exc}"
        raise
    finally:
        save(root/"result.json", report)
    print("Clipped controls", report["qualifiedFrames"], "of", len(frames), "within all limits")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--backend", choices=("dx12", "vulkan"), required=True)
    parser.add_argument("--repair", action="store_true")
    measure(**vars(parser.parse_args()))
