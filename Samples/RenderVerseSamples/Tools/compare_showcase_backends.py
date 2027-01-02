"""Compare matching Release hero captures. This tool never approves a Golden."""

import argparse
import json
from pathlib import Path

import numpy as np
from PIL import Image

from showcase_asset_identity import asset_location
from stage_showcase_previews import read_study


def collect(directories, catalog):
    images = {}
    for directory in directories:
        directory = directory.resolve(strict=True)
        study = json.loads((directory / "study.json").read_bytes())
        if study["configuration"] != "Release":
            raise ValueError(f"Expected a Release study in {directory}")
        for scene, ppm, evidence in read_study(directory, catalog):
            key = scene, evidence["profile"], evidence["backend"]
            if key in images:
                raise ValueError(f"Duplicate scene/profile/backend: {key}")
            row = next(item for item in study["results"] if item["scene"] == scene)
            report = json.loads(ppm.with_suffix(".json").read_bytes())
            receipt = report["visualContractReceipt"]
            identity = {k: study.get(k) for k in (
                "sourceCommit", "executableSha256", "preset", "roomGI", "roomGIView",
                "roomGISsr", "roomExposureEV100", "roomGISeed", "captureWindow")}
            identity.update({k: study.get(k, False) for k in (
                "roomGlobalIBL", "roomSettingsOverride", "deferredInstancing",
                "instancingDisabled", "shaderRootOverride")})
            identity.update({k: receipt[k] for k in (
                "manifestContentSha256", "visualContractVersion", "deterministicSeed",
                "fixedTimeNumerator", "fixedTimeDenominator", "captureTick", "quality")})
            identity["catalogSha256"] = row["catalogSha256"]
            identity["assetLocation"] = asset_location(report, row.get("catalog"))
            images[key] = ppm, identity, evidence
    return images


def compare(images, scenes):
    for scene in sorted(scenes):
        for profile in ("realtime", "cinematic"):
            a, left, dx = images[scene, profile, "dx12"]
            b, right, vk = images[scene, profile, "vulkan"]
            mismatch = [key for key in left if left[key] != right[key]]
            if mismatch:
                raise ValueError(f"{scene}/{profile}: mismatched inputs {mismatch}")
            with Image.open(a) as first, Image.open(b) as second:
                difference = np.abs(np.asarray(first, dtype=np.int16) - np.asarray(second, dtype=np.int16))
            yield dict(scene=scene, profile=profile, identity=left, dx12=dx, vulkan=vk,
                       meanAbsoluteRgb8=float(difference.mean()),
                       p99AbsoluteRgb8=float(np.percentile(difference, 99)),
                       maxAbsoluteRgb8=int(difference.max()),
                       fractionOfPixelsAbove20=float(np.mean(difference.max(axis=2) > 20)))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("studies", type=Path, nargs="+")
    args = parser.parse_args()
    path = Path(__file__).resolve().parents[1] / "Showcases/ShowcaseCatalog.json"
    scenes = {item["id"] for item in json.loads(path.read_bytes())["scenes"] if item["group"] == "showcase"}
    pairs = list(compare(collect(args.studies, scenes), scenes))
    with args.output.open("x", encoding="utf-8") as stream:
        json.dump(dict(schema="RVX.ShowcaseBackendComparison", schemaVersion=1,
                       visualApproval=False, comparisons=pairs), stream, indent=2, allow_nan=False)
        stream.write("\n")
    for pair in pairs:
        print(pair["scene"], pair["profile"], round(pair["meanAbsoluteRgb8"], 4), pair["p99AbsoluteRgb8"])
