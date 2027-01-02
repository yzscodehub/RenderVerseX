"""Distinguish shader code-generation drift from the effect of enabling the telemetry UAV tail."""
import argparse
import os
from pathlib import Path
import re
import shutil

import numpy as np

import demand
from demand import HOME, HERE, ROOT, SOURCE, COOK, check, inventory, read, sha, write


def raw_pair(root, runs):
    hashes = {}
    for name in ("reference-first", "tracked", "reference-last"):
        latest = runs[name]["frame"]
        stamps = []
        for tick, frame in ((118, latest-1), (119, latest)):
            record = demand.parse((root/name/f"surface-{frame}.bin").read_bytes(), inactive=name!="tracked")
            info = record["identity"]
            check(info["frame"] == frame and info["tick"] == tick and info["seed"] == 2603,
                  "Wrong linear transport frame")
            target = root/name/f"raw-{frame}.rgba16f"
            data = np.fromfile(target, "<f2").reshape(1440, 2560, 4)
            check(np.isfinite(data).all() and np.all(data >= 0) and np.all(data[:, :, 3] <= 1.) and
                  int(np.count_nonzero(data[:, :, 3])) > 1000, "Invalid unfiltered irradiance")
            stamps.append(dict(tick=tick, sha256=sha(target), counters=record["gpuCounters"][:11]))
        hashes[name] = stamps
    return dict(frames=hashes, exact=hashes["reference-first"] == hashes["tracked"] == hashes["reference-last"])


def collect(tag, host, backend):
    check(Path.cwd().resolve() == ROOT and HOME.resolve() == HOME and tag != host and
          all(re.fullmatch("[a-z][a-z0-9-]{0,28}", s) for s in (tag, host)), "Expected new local tag")
    manifest = HOME/host/"result.json"
    build = read(manifest)
    check(Path(build["image"]).parent == manifest.parent, "Mismatched executable")
    demand.verify_host(build)
    folder = HOME/tag
    folder.mkdir()
    report = dict(schema="RVX.G4.InstrumentationControl.v5", passed=False, shaderComparison="diagnostic-only",
                  seed=2603, view="raw", host=sha(manifest), backend=backend, period=2048,
                  mode="same-absolute-host-and-assets")
    try:
        compiler = sha(COOK)
        tools = {p.name:sha(p) for p in HERE.glob("*.py")}
        original = inventory(SOURCE)
        pins = demand.stage_pair(folder, build, backend)
        check(pins["originalShaders"] == original and sha(COOK) == compiler, "Compiler or source drift during cook")
        # Preserve the real application as an independent contrast. Both
        # reference and tracked use the same executable, programs, and UAV.
        inactive = folder/"inactive"
        shutil.copytree(folder/"probe", inactive)
        pins["inactive"] = inventory(inactive)
        check(pins["inactive"] == pins["probe"], "Telemetry arm changed binary inputs")
        write(folder/"inputs.json", dict(pins=pins, scripts=tools, cook=compiler))
        report["inputs"] = sha(folder/"inputs.json")
        runs, camera = {}, None
        report["captures"] = runs
        for label, program in (("stock-a", "control"), ("other-root", "inactive"), ("reference-first", "probe"),
                               ("tracked", "probe"), ("reference-last", "probe"), ("stock-b", "control")):
            previous = os.environ.get("RENDERVERSE_G4_WRITE_SAMPLES")
            try:
                enabled = label == "tracked"
                os.environ["RENDERVERSE_G4_WRITE_SAMPLES"] = "1" if enabled else "0"
                _, actual, record = demand.capture(folder/program, folder/label, report["seed"], report["view"],
                                                   backend=backend)
            finally:
                if previous is None:
                    os.environ.pop("RENDERVERSE_G4_WRITE_SAMPLES", None)
                else:
                    os.environ["RENDERVERSE_G4_WRITE_SAMPLES"] = previous
            record["writes"] = enabled
            if "SampleRunner" in build["objects"] and program != "control":
                check(record["frame"] == 184 and read(folder/label/"report.json")["frameCount"] == 184,
                      "Expected 64 pre-roll frames followed by 120 deterministic ticks")
                record["fixedPreRollFrames"] = 64
            if camera is None:
                camera = actual
            check(camera == actual, "Camera, exposure, scene or present controls drifted")
            expected_files = 0 if program == "control" else 2
            check(len(list((folder/label).glob("surface-*.bin"))) == expected_files and
                  len(list((folder/label).glob("raw-*.rgba16f"))) == expected_files,
                  "Unexpected telemetry activation")
            if program != "control" and not enabled:
                path = folder/label/f'surface-{record["frame"]}.bin'
                control = demand.parse(path.read_bytes(), inactive=True)
                check(control["identity"]["frame"] == record["frame"] and
                      control["gpuCounters"][0] == record["rays"] and
                      control["gpuCounters"][2] == record["hits"] and len(control["rows"]) == 0,
                      "Telemetry control emitted records or used another frame")
                record["controlHeader"] = sha(path)
            runs[label] = record
        report["camera"] = camera
        def contrast(left, right):
            return demand.image_delta(folder/left/"frame.ppm", folder/right/"frame.ppm")
        report["supplemental"] = dict(stockToPrivateA=contrast("stock-a", "reference-first"),
                                      stockToPrivateB=contrast("stock-b", "reference-last"),
                                      separateRoot=contrast("other-root", "reference-first"),
                                      stockRepeat=contrast("stock-a", "stock-b"))
        report["sameProgram"] = dict(active=contrast("reference-first", "tracked"),
                                     repeat=contrast("reference-first", "reference-last"))
        try:
            report["displayComparison"] = demand.check_image(folder, runs)
            report["displayMatched"] = True
        except ValueError as error:
            if str(error) != "Traced output changed the 2K display beyond the repeated-control envelope":
                raise
            report["displayMatched"] = False
            report["displayError"] = str(error)
        report["linearControl"] = raw_pair(folder, runs)
        check(report["linearControl"]["exact"], "Unfiltered FP16 irradiance or transport counters changed")
        report["demand"] = demand.native_evidence(folder, runs, camera, report["seed"])
        for name in ("probe", "control", "inactive"):
            check(inventory(folder/name) == pins[name], "Staged host drifted")
        for label, record in runs.items():
            check(all(sha(folder/label/name) == value for name, value in record["files"].items()),
                  "Capture files changed during comparison")
            if "controlHeader" in record:
                check(sha(folder/label/f'surface-{record["frame"]}.bin') == record["controlHeader"],
                      "Inactive GPU header drift")
        check(sha(COOK) == compiler and sha(manifest) == report["host"] and
              sha(folder/"inputs.json") == report["inputs"] and
              inventory(SOURCE) == pins["originalShaders"] and
              inventory(folder/"stock-source") == pins["controlSources"] and
              inventory(folder/"instrumented-source") == pins["demandSources"] and
              all(sha(HERE/name) == h for name, h in tools.items()), "Changed tracking program or source")
        demand.verify_host(build)
        report["rawDemandAccepted"] = True
        report["passed"] = report["displayMatched"]
    except Exception as error:
        report.update(error=str(error), passed=False)
        raise
    finally:
        write(folder/"result.json", report)
    print("Same-shader activation control", report["sameProgram"], flush=True)
    check(report["passed"], "Display comparison failed; see independent linear result")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--host", required=True)
    parser.add_argument("--backend", choices=("dx12", "vulkan"), default="vulkan")
    collect(**vars(parser.parse_args()))
