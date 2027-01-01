"""Evaluate authored-room finite bounce using paired display captures and hardware counters."""
import argparse
import json
import re
from pathlib import Path

import numpy as np

from room import HOME, HEADER, SEEDS, capture, check, sha, stage, write

COUNTS = {None: 0, "off": 0, "red": 1, "blue": 1, "both": 2, "moved": 2}


def measure(host, folder, seed, view, mode, *, layers=False, backend="vulkan", samples=None):
    _, controls, record = capture(host, folder, seed, view, mode, layers=layers, backend=backend, samples=samples)
    report = json.loads((folder/"report.json").read_bytes())
    d = report["renderDiagnostics"]
    record["mode"] = mode
    if layers:
        record.update(environmentSampled=d["diffuseGIEnvironmentHistorySampled"],
                      environmentCommitted=d["diffuseGIEnvironmentHistoryCommitted"],
                      environmentFrame=d["diffuseGIEnvironmentHistoryFrameSequence"])
    if mode is None:
        check("pointLightsEnabled" not in d, "Unexpected point transport in legacy mode")
    else:
        count = 2 if mode in ("jump", "sweep", "settle") else COUNTS[mode]
        emitted, visible = d["pointLightRays"], d["pointLightVisible"]
        check(d["pointLightsEnabled"] and d["pointLightCount"] == count and
              0 <= visible <= emitted <= d["diffuseGIRays"] and d["pointLightTruncated"] == 0 and
              ((count == 0 and emitted == 0) or (count > 0 and visible > 0)), "Missing finite shadow evidence")
        record.update(lights=count, emitted=emitted, visible=visible, truncated=d["pointLightTruncated"],
                      historySampled=d["diffuseGIHistorySampled"], historyCommitted=d["diffuseGIHistoryCommitted"])
    image = np.frombuffer((folder/"frame.ppm").read_bytes(), np.uint8, offset=len(HEADER)).reshape(-1, 3)
    return controls, record, image


def delta(image, control):
    diff = image.astype(np.int16)-control
    return dict(mean=diff.mean(axis=0).tolist(), mae=np.abs(diff).mean(axis=0).tolist(),
                pixels=int((diff != 0).any(axis=1).sum()), maximum=int(np.abs(diff).max()))


def main(tag, pilot):
    check(HOME.resolve() == HOME and re.fullmatch(r"[a-z][a-z0-9-]{0,40}", tag), "Bad local tag")
    run = HOME/tag
    run.mkdir()
    host = run/"host"
    pins = stage(host)
    write(run/"inputs.json", pins)
    controls = None
    records, rows = [], []
    windows = [(SEEDS[0], "raw")] if pilot else [(s, "raw") for s in SEEDS]+[(SEEDS[0], "spatial"), (SEEDS[0], "history")]
    for seed, view in windows:
        images = {}
        for mode in (("off", "both") if pilot else COUNTS):
            location = run/f"{seed}-{view}-{mode or 'legacy'}"
            actual, record, image = measure(host, location, seed, view, mode)
            if controls is None:
                controls = actual
            check(actual == controls, "Jitter, scene, exposure or adapter drift")
            images[mode] = image
            records.append(record)
        row = dict(seed=seed, view=view, both=delta(images["both"], images["off"]))
        check(row["both"]["pixels"] > 0, "No receiver display response")
        if not pilot:
            row["disabled"] = delta(images["off"], images[None])
            row["moved"] = delta(images["moved"], images["both"])
            row["red"] = delta(images["red"], images["off"])
            row["blue"] = delta(images["blue"], images["off"])
            noise = max(1.e-7, max(row["disabled"]["mae"]))
            for light, channel in (("red", 0), ("blue", 2)):
                check(row[light]["mean"][channel] > 3*noise and row["both"]["mean"][channel] > 3*noise,
                      f"{light} response not separated from disabled noise")
            check(max(row["moved"]["mae"]) > 3*noise, "No distinct change for the relocated emitter")
        print(seed, view, row, flush=True)
        rows.append(row)
    for name, value in pins.items():
        check(sha(host/name) == value, "Binary or dependency changed")
    write(run/"result.json", dict(schema="RVX.G211.Finite.v1", pilot=pilot, controls=controls,
          inputs=sha(run/"inputs.json"), runners={name:sha(Path(__file__).with_name(name))
          for name in ("room.py", "lights.py")}, records=records, displayChanges=rows))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--pilot", action="store_true")
    main(**vars(parser.parse_args()))
