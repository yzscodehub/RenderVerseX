"""Recompute N0.1 equivalence and cost from actual captures, not just run exit status."""
import argparse
from pathlib import Path

import numpy as np

from audit_gorge import check_profile, raw_pixels
from query_rows import read_capture
from run_gorge import HOME, digest, read, require, write
from run_order import HASHES, IndexTrial, cascades


def check_permutation(original, candidate, order):
    require(original.shape == candidate.shape and order.shape == (len(original),) and
            np.array_equal(np.sort(order), np.arange(len(original))) and
            np.array_equal(original[order], candidate), "Not a complete oriented triangle permutation")


def validate_indices():
    folder = HOME / "order"
    for name, expected in HASHES.items():
        require(digest(folder / name) == expected, name)
    def load(filename):
        return np.fromfile(folder / filename, dtype="<u4")
    check_permutation(load("original.bin").reshape(-1, 3), load("morton.bin").reshape(-1, 3), load("permutation.bin"))


def check_run(tag, view, scope, variant, bindings):
    directory = HOME / tag
    receipt = read(directory / "result.json")
    launch = read(directory / "launch.json")
    settings = launch["settings"]
    require(receipt["passed"] and receipt["view"] == view and not launch["changedPrograms"] and
            not receipt["changedPrograms"] and launch["executableSha256"] == receipt["executableSha256"] and
            settings["RVX_N0_RASTER_SCOPE"] == scope and
            Path(settings["RVX_N0_INDEX_FILE"]) == HOME / "order" / (variant + ".bin") and
            Path(settings["RVX_N0_INDEX_REPORT"]) == directory / "index.json", f"Mixed index trial {tag}")
    for name, checksum in receipt["files"].items():
        require(Path(name).name == name and digest(directory / name) == checksum, (tag, name))
    bindings[tag] = digest(directory / "result.json")
    frames = receipt.get("frames")
    if frames:
        require(read(directory / "native.json")["messageCount"] == 0, "Nonempty DX12 validation log")
        sequences = [r["frameSequence"] for r in frames]
    else:
        first, last = receipt["timeline"]["sourceFrameSequences"]
        sequences = list(range(first, last+1))
    evidence = IndexTrial(variant, scope).check(directory, view, sequences, frames)
    require(evidence <= set(receipt["files"]), "Unpinned index evidence")
    return directory, receipt


def rgb(path):
    with path.open("rb") as stream:
        require(stream.read(17) == b"P6\n2560 1440\n255\n", "Unexpected PPM encoding")
        return np.fromfile(stream, np.uint8).reshape(1440, 2560, 3)


def compare_frame(before, after, index):
    base, base_receipt = before
    candidate, receipt = after
    ref, current = (q["frames"][index] for q in (base_receipt, receipt))
    require((ref["tick"], ref["jitterX"], ref["jitterY"]) ==
            (current["tick"], current["jitterX"], current["jitterY"]), "Mismatched temporal frame")
    delta = np.abs(rgb(base / ref["image"]).astype(np.int16) - rgb(candidate / current["image"]))
    maximum = delta.max(axis=2)
    ref_planes = raw_pixels(base, ref["requestId"])
    new_planes = raw_pixels(candidate, current["requestId"])
    changed, outside = [], []
    for a, b in zip(ref_planes, new_planes):
        diff = a != b
        changed.append(int(diff.sum()))
        outside.append(int(np.count_nonzero(diff & (ref_planes[3] != 453))))
    shadow_a = cascades(base / f"csm-{ref['requestId']}.csv")
    shadow_b = cascades(candidate / f"csm-{current['requestId']}.csv")
    pixels = int(np.count_nonzero(maximum))
    csm = [a == b for a, b in zip(shadow_a, shadow_b, strict=True)]
    return dict(tick=current["tick"], differingPixels=pixels, worstChannel=int(maximum.max()),
                meanAbsoluteCodeError=float(delta.mean()), differentAttachmentPixels=changed,
                outsideWallPixels=outside, cascadesMatched=csm,
                exact=not pixels and not any(changed) and all(csm))


def scene(view, bindings):
    projection = read(HOME / f"post-projection-{view}.json")
    controls, reports = {}, {}
    for name, scope, variant in (("ib-base", "original", "original"), ("ib-same", "all", "original"),
                                 ("ib-morton", "all", "morton"), ("cast-original", "shadow", "original"),
                                 ("cast-morton", "shadow", "morton")):
        row = check_run(f"{name}-{view}", view, scope, variant, bindings)
        controls[name] = row
        reports[name] = read_capture(row[0], projection)
    require(len({q["drawSignature"] for q in reports.values()}) == 1, "Direct packets changed")
    require(len({r["executableSha256"] for d, r in controls.values()}) == 1, "Capture host mismatch")
    reference = controls["ib-base"]
    require(reference[1]["imageParity"]["status"] == "matched", "Original index path differs from stock")
    result = {}
    for name, row in controls.items():
        frames = []
        for i, actual in enumerate(reports[name]["frames"]):
            info = compare_frame(reference, row, i)
            before = reports["ib-base"]["frames"][i]
            layers = {}
            for layer, group in actual["layers"].items():
                src = before["layers"][layer]["byMesh"]
                for mesh, gl in group["byMesh"].items():
                    a, b = gl["counters"], src[mesh]["counters"]
                    for field in ("iaVertices", "iaPrimitives", "clipIn", "clipOut"):
                        require(a[field] == b[field], f"Geometry changed in {layer}/{mesh}")
                    if mesh == "212" or name != "ib-morton" and (name != "cast-morton" or layer == "gbuffer"):
                        require(a["samples"] == b["samples"], f"Unexpected coverage drift {layer}/{mesh}")
                layers[layer] = group["byMesh"]["211"]["counters"]
            info["byLayer211"] = layers
            info["vsTotal211"] = sum(measures["vs"] for measures in layers.values())
            frames.append(info)
        result[name] = dict(exact=all(f["exact"] for f in frames), frames=frames)
    require(result["ib-same"]["exact"] and result["cast-original"]["exact"],
            "Identical-byte sidecar did not reproduce the original")
    timing = {}
    binaries = set()
    for kind in ("passes", "bench"):
        for variant in ("original", "morton"):
            tag = f"csm-{kind}-{variant}-{view}"
            directory, receipt = check_run(tag, view, "shadow", variant, bindings)
            binaries.add(receipt["executableSha256"])
            data = check_profile(directory, receipt)
            if kind == "passes":
                table = {p["passName"]: p for p in data["perFrameTotalsByName"]}
                data = dict(terminal=data["terminal"], shadow=table["ShadowPass"], gbuffer=table["GBufferPass"])
            timing[f"{kind}-{variant}"] = data
    require(len(binaries) == 1, "Timing executable mismatch")
    return dict(captures=result, timing=timing, drawSignature=reports["ib-base"]["drawSignature"])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    validate_indices()
    bindings = {}
    views = {view: scene(view, bindings) for view in ("hero", "forest")}
    exact = {name: all(q["captures"][name]["exact"] for q in views.values())
             for name in ("ib-same", "ib-morton", "cast-original", "cast-morton")}
    write(args.output, dict(schema="RVX.GorgeGeometry.OrderStudy.v1", evidenceChecked=True, views=views,
                            receipts=bindings, strictParity=exact, permutation=HASHES,
                            additionalIndexBytes=(HOME / "order/morton.bin").stat().st_size))
    print("Optical equivalence", exact, "evidence", digest(args.output))


if __name__ == "__main__":
    main()
