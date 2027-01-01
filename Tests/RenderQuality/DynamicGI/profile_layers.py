"""Measure end-to-end cost of two separately accumulated GI components in a static room."""
import argparse
import json
from pathlib import Path
import re

from layered import catalog
from probes import HOME, verify
from profile_probes import FRAMES, run
from room import check, sha, write


def normalize(record):
    fingerprint = dict(record["controls"])
    text = fingerprint["renderConfiguration"]
    layered = record["mode"] == "candidate"
    check(text.count("|room-gi-layers=on") == int(layered), "Wrong history fingerprint")
    fingerprint["renderConfiguration"] = text.replace("|room-gi-layers=on", "").replace("|room-gi-samples=4", "")
    return fingerprint


def profile(tag, backend):
    check(re.fullmatch("[a-z][a-z0-9-]{0,40}", tag) and HOME.resolve() == HOME, "Expected new local tag")
    root = HOME/tag
    root.mkdir()
    pins = catalog(root, backend, shared=True)
    verify(root, pins)
    rows = []
    baseline = None
    for i, arm in enumerate(("baseline", "candidate", "candidate", "baseline")):
        directory = root/f"{tag}-{i}"
        result, work = run(root/"baseline", directory, backend=backend, lights=True, layers=arm=="candidate")
        result.update(host="baseline", mode=arm)
        if i == 0:
            baseline = work
        for field in ("opaqueDraws", "visibleObjects", "packetReferenceCount", "packetReferenceBytes",
                      "directionalShadowDraws", "localShadowDraws"):
            check(all(a[field] == b[field] for a, b in zip(baseline, work, strict=True)), "Work changed: "+field)
        result["memoryWorkDifferences"] = {field:sum(a[field] != b[field] for a, b in zip(baseline, work))
                                           for field in ("gpuSceneAllocationBytes", "gpuSceneUploadBytes")}
        result["directory"] = directory.name
        rows.append(result)
    verify(root, pins)
    check(len({r["adapter"] for r in rows}) == 1 and all(normalize(r) == normalize(rows[0]) for r in rows),
          "Benchmark input drift")
    diffs = []
    for a, b in ((rows[0], rows[1]), (rows[3], rows[2])):
        diffs.append(dict(meanGpuMs=b["meanGpuMs"]-a["meanGpuMs"], presentP95=b["presentP95"]-a["presentP95"],
                          peakBytes=b["peakLocalBytes"]-a["peakLocalBytes"], fpsPercent=100*(b["fps"]/a["fps"]-1)))
    write(root/"result.json", dict(schema="RVX.G3.LayerCost.v1", frames=FRAMES, inputs=sha(root/"inputs.json"),
                                    runs=rows, delta=diffs, backend=backend,
                                    tools={n:sha(Path(__file__).with_name(n))
                                           for n in ("profile_layers.py", "profile_probes.py", "layered.py")}))
    print(json.dumps(diffs), flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--backend", choices=("dx12", "vulkan"), required=True)
    profile(**vars(parser.parse_args()))
