"""Move one ECS light during the deterministic epoch and verify GI history decisions."""
import argparse
import json
from pathlib import Path
import re

from lights import delta, measure
from room import HOME, SEEDS, check, sha, stage, write


def main(tag):
    check(HOME.resolve() == HOME and re.fullmatch(r"[a-z][a-z0-9-]{0,40}", tag), "Bad local tag")
    run = HOME/tag
    run.mkdir()
    host = run/"host"
    pins = stage(host)
    write(run/"inputs.json", pins)
    controls = None
    rows = []
    for seed in SEEDS:
        evidence = {}
        images = {}
        for mode in ("both", "moved", "jump", "sweep", "settle"):
            folder = run/f"{seed}-{mode}"
            actual, record, image = measure(host, folder, seed, "history", mode)
            report = json.loads((folder/"report.json").read_bytes())
            if mode in ("jump", "sweep", "settle"):
                count = 1 if mode == "jump" else 40
                check(f"GI motion tick=120 blue light updates={count}" in report["resourceDiagnostics"],
                      "Incorrect number of ECS transform updates")
            # A moving light may change scene revision. It must not change lens, jitter or exposure.
            record["sceneRevision"] = actual.pop("sceneRevision")
            if controls is None:
                controls = actual
            check(controls == actual, "Non-light control drift")
            evidence[mode] = record
            images[mode] = image
        for mode in ("jump", "sweep", "settle"):
            for key in ("emitted", "visible"):
                destination = evidence["moved"][key]
                difference = abs(evidence[mode][key]-destination)
                check(difference <= 0.001*destination and difference < abs(evidence[mode][key]-evidence["both"][key]),
                      "Final shadow work does not match destination light")
        before = delta(images["both"], images["moved"])
        early = delta(images["sweep"], images["moved"])
        late = delta(images["settle"], images["moved"])
        # Exploratory localization only. The decision still uses all pixels.
        mask = abs(images["both"][:, 2].astype(float)-images["moved"][:, 2]) >= 8
        check(mask.any() and not mask.all(), "Missing spatial contrast")
        region = {mode:delta(images[mode][mask], images["moved"][mask])["mae"][2]
                  for mode in ("both", "jump", "sweep", "settle")}
        rows.append(dict(seed=seed, records=evidence, initial=before, after20=early, after60=late,
                         recovered20=early["mae"][2] < before["mae"][2],
                         recovered60=late["mae"][2] < min(before["mae"][2], early["mae"][2]),
                         changedRegionPixels=int(mask.sum()), exploratoryRegion=region,
                         immediate=delta(images["jump"], images["moved"])))
        print(seed, "blue MAE", before["mae"][2], early["mae"][2], late["mae"][2], flush=True)
    for name, value in pins.items():
        check(sha(host/name) == value, "Host input drift")
    write(run/"result.json", dict(schema="RVX.G211.Motion.v2", controls=controls,
          inputs=sha(run/"inputs.json"), runners={name:sha(Path(__file__).with_name(name))
          for name in ("room.py", "lights.py", "motion.py")}, rows=rows))
    check(all(row["recovered60"] for row in rows), "Whole-frame blue residual did not recover in 60 stable frames")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    main(**vars(parser.parse_args()))
