"""Validate the optional cooked package in the room beauty view and reject missing variants."""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess

from lights import delta, measure
from probes import HOME
from room import SEEDS, TREE, check, sha, stage, write


def reject_missing(folder, good, source):
    root = folder/"incomplete"
    pins = stage(root, source/"Programs")
    run = folder/"reject"
    run.mkdir()
    command = json.loads((good/"command.json").read_bytes())
    command[0] = str(root/"RenderVerseSamplesCooked.exe")
    for option, value in (("--cooked-shader-root", root/"Shaders"), ("--ready-timeout-ms", "15000"),
                          ("--screenshot", run/"frame.ppm"), ("--report", run/"report.json")):
        command[command.index(option)+1] = str(value)
    write(run/"command.json", command)
    env = {k:v for k, v in os.environ.items() if not k.upper().startswith(("RVX_", "GTEST_"))}
    with (run/"host.log").open("xb") as log:
        result = subprocess.run(command, stdout=log, stderr=subprocess.STDOUT, env=env, cwd=run, timeout=90)
    text = (run/"host.log").read_text(encoding="utf8", errors="replace")
    doc = {}
    if (run/"report.json").exists():
        doc = json.loads((run/"report.json").read_bytes())
    cause = re.search(r"(?:LayeredDiffuseGI|[Gg][Ii] pipeline family is unavailable|Required diffuse GI shader unavailable)",
                      text+json.dumps(doc))
    check(0 < result.returncode < 256 and not doc.get("pass", False) and not (run/"frame.ppm").exists() and cause,
          "Missing layered programs did not fail with an explicit shader error")
    check(all(sha(root/name) == h for name, h in pins.items()), "Base-only control changed")
    return dict(code=result.returncode, message=cause[0], log=sha(run/"host.log"), command=sha(run/"command.json"))


def run(tag, backend):
    check(HOME.resolve() == HOME and re.fullmatch("[a-z][a-z0-9-]{0,40}", tag), "Expected a fresh package tag")
    source = TREE/"RealScene/RoomLayers"/tag
    inventory = json.loads((source/"inventory.json").read_bytes())
    check(source.resolve() == source and inventory["backend"].lower() == backend, "Wrong local shader package")
    package = source/"Shaders"
    programs = package/inventory["backend"]
    base = source/"Programs"/inventory["backend"]
    check(len(inventory["programs"]) == len(list(base.glob("*.rvxshader")))+5 and
          {p.name for p in programs.glob("*.rvxshader")} == set(inventory["programs"]) and
          all(sha(programs/name) == h.lower() for name, h in inventory["programs"].items()), "Incomplete package")
    folder = HOME/tag
    folder.mkdir()
    host = folder/"host"
    pins = stage(host, package)
    write(folder/"inputs.json", pins)
    images, results = {}, {}
    controls = None
    for mode in ("off", "both"):
        observed, record, images[mode] = measure(host, folder/mode, SEEDS[0], "beauty", mode,
                                                 layers=True, backend=backend)
        observed.pop("sceneRevision")
        if controls is None:
            controls = observed
        check(controls == observed, "Unpaired room controls")
        report = json.loads((folder/mode/"report.json").read_bytes())
        features = set(report["enabledFeatures"])
        check("RayTracedDiffuseGI" in features and not features.intersection(
            {"RoomGIScreenSpaceTraceExecuted", "IncidentLitSelectedLobeReflections"}),
            "Incompatible beauty domain")
        results[mode] = record
    difference = delta(images["both"], images["off"])
    check(difference["pixels"] > 100 and difference["mean"][0] > 0 and difference["mean"][2] > 0,
          "Missing two-light room response")
    check(all(sha(host/path) == h for path, h in pins.items()), "Stage changed during capture")
    negative = reject_missing(folder, folder/"both", source)
    write(folder/"result.json", dict(schema="RVX.G3.Package.v1", backend=backend, results=results,
          inputs=sha(folder/"inputs.json"), inventory=sha(source/"inventory.json"), controls=controls,
          beautyDifference=difference, rejection=negative, runner=sha(Path(__file__))))
    print(backend, "beauty change", difference, "base-only rejection", negative["code"])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--backend", required=True, choices=("dx12", "vulkan"))
    run(**vars(parser.parse_args()))
