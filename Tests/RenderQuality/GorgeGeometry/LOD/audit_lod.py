"""Check the isolated LOD captures, including actual IA work, depth, silhouettes and timings."""
import argparse
import csv
from pathlib import Path

import numpy as np

from run_lod import CHOICES, DATA, HOME, LodTrial, digest, read, require, verify_data
from audit_gorge import check_profile, raw_pixels
from audit_order import rgb
from query_rows import read_capture, signature
from run_gorge import write
from run_order import cascades


def verify_topology():
    verify_data()
    data = read(DATA / "result.json")
    original = np.fromfile(DATA / "original.bin", dtype="<u4").reshape(-1, 3)
    previous = []
    for name in ("fine.bin", "coarse.bin"):
        record = data["quality"][name]
        pairs = record["sourceVertexCollapses"]
        require(len(pairs) == record["collapseCount"] and len(pairs) > len(previous) and
                pairs[:len(previous)] == previous, "Non-monotone LOD schedule")
        previous = pairs
        remap = np.arange(80238)
        changes = np.asarray(pairs, dtype=np.int64)
        require(changes.shape == (len(pairs), 2) and np.unique(changes).size == changes.size and
                changes.min() >= 0 and changes.max() < len(remap), "Invalid LOD endpoint ownership")
        remap[changes[:, 1]] = changes[:, 0]
        faces = remap[original]
        valid = (np.diff(np.sort(faces, axis=1), axis=1) != 0).all(axis=1)
        require((~valid).sum() == 2 * len(pairs) and
                np.array_equal(faces[valid].ravel(), np.fromfile(DATA/name, dtype="<u4")),
                "Live face order or endpoint remap changed")
        for key in ("topology", "positionTopology"):
            for field in ("components", "boundaryEdges", "eulerCharacteristic"):
                require(record[key][field] == data["source"][key][field], f"Topology changed: {key}/{field}")
        require(record["sampledPatchErrorMaxMeters"] <= record["sampledPatchErrorLimitMeters"],
                "Measured local error exceeds the candidate limit")
    return data


def positive_view_distance(depth, near, far):
    require(0 < near < far and np.all(np.isfinite(depth) & (depth >= 0) & (depth <= 1)),
            "Expected finite forward D32")
    # Both held cameras use the standard [0, 1] perspective depth convention.
    return (near * far) / (far - depth.astype(np.float64) * (far - near))


def quality(reference, candidate, rgb_before, rgb_after, near, far):
    before, after = reference[3] == 453, candidate[3] == 453
    region = before | after
    overlap = before & after
    require(region.any() and overlap.any(), "No shared visible wall")
    changed = []
    for i, (a, b) in enumerate(zip(reference, candidate, strict=True)):
        difference = a != b
        require(not np.any(difference & ~region), f"Attachment {i} drifted away from 211")
        changed.append(int(difference.sum()))
    depth_a, depth_b = (q[4].view("<f4")[overlap] for q in (reference, candidate))
    distance = np.abs(positive_view_distance(depth_a, near, far) -
                      positive_view_distance(depth_b, near, far)) * 1000
    # Retain the same-material outlier and its local depth neighborhood.
    # A tiny silhouette shift can switch which depth surface wins a pixel.
    loc = int(np.argmax(distance))
    y, x = (int(axis[loc]) for axis in np.nonzero(overlap))
    region3 = np.s_[max(0, y-1):y+2, max(0, x-1):x+2]
    depths = [positive_view_distance(q[4].view("<f4")[region3], near, far) for q in (reference, candidate)]
    delta = np.abs(rgb_after.astype(np.int16) - rgb_before)
    peak = delta.max(axis=2)
    return dict(coverageUnion=int(region.sum()), changedOwner=int((before ^ after).sum()),
                attachmentChanges=changed, sharedDepthP99mm=float(np.percentile(distance, 99)),
                sharedDepthMaxMm=float(distance.max()), sharedDepthOver10cm=int(np.count_nonzero(distance > 100)),
                sharedDepthOver50cm=int(np.count_nonzero(distance > 500)),
                worstDepth=dict(x=x, y=y, beforeMeters=depths[0].tolist(), afterMeters=depths[1].tolist()),
                changedFinal=int(np.count_nonzero(peak)),
                changedOutsideWall=int(np.count_nonzero(peak[~region])), maxChannel=int(peak.max()),
                wallMeanChannel=float(delta[region].mean()), wallPeakP99=int(np.percentile(peak[region], 99,
                method="higher")), wallOverEight=int((peak[region] > 8).sum()))


def draw_layout(directory):
    # Digest all recorded draws. Normalize only the expected shorter indexCount
    # of 211 in GBuffer, after read_capture checks the requested length and IA.
    ordered, labels = [], {}
    with (directory / "queries.csv").open(encoding="ascii", newline="") as stream:
        for r in csv.DictReader(stream):
            obj = labels.setdefault(r["object"], len(labels))
            count = "main211" if r["mesh"] == "211" and r["layer"] == "1" else r["indexCount"]
            ordered.append((obj, count, *(r[key] for key in (
                "request", "layer", "draw", "drawCount", "geometryAsset", "materialAsset", "submesh",
                "source", "ordinal", "instances", "firstIndex", "vertexOffset", "firstInstance",
                "mesh", "node", "reverse")), *(r[f"m{i}"] for i in range(16))))
    return signature(ordered)


def checked_run(tag, view, variant, kind, bindings):
    directory = HOME / tag
    receipt = read(directory / "result.json")
    launch = read(directory / "launch.json")
    trial = LodTrial(variant)
    settings = launch["settings"]
    require(receipt["passed"] and receipt["view"] == view and not launch["changedPrograms"] and
            not receipt["changedPrograms"] and launch["executableSha256"] == receipt["executableSha256"] and
            settings["RVX_N0_RASTER_SCOPE"] == "main" and settings["RVX_N1_LOD_SHA"] == CHOICES[variant][1] and
            Path(settings["RVX_N0_INDEX_FILE"]) == DATA / (variant + ".bin") and
            Path(settings["RVX_N0_INDEX_REPORT"]) == directory / "index.json", "Wrong LOD variant")
    require(launch["inputPins"][str(DATA/"result.json")] == digest(DATA/"result.json"), "Generator receipt drift")
    for name, expected in receipt["files"].items():
        require(Path(name).name == name and digest(directory / name) == expected, f"Changed {tag}/{name}")
    frames = receipt.get("frames")
    if kind == "capture":
        require(frames and len(frames) == 3 and read(directory/"native.json")["messageCount"] == 0,
                "Actual capture is absent or has native errors")
        sequences = [f["frameSequence"] for f in frames]
    else:
        require(not frames and receipt["kind"] == kind, "Mixed timing mode")
        first, last = receipt["timeline"]["sourceFrameSequences"]
        sequences = list(range(first, last+1))
    require(trial.check(directory, view, sequences, frames) <= set(receipt["files"]), "Unpinned LOD proof")
    bindings[tag] = digest(directory / "result.json")
    return directory, receipt


def assess(view, bindings):
    projection = read(HOME / f"post-projection-{view}.json")
    near, far = (projection["camera"][key] for key in ("nearPlane", "farPlane"))
    results, binaries = {}, {}
    reference = HOME / f"lod-original-{view}"
    baseline = read(reference / "result.json")
    require(baseline["imageParity"]["status"] == "matched", "Full-length IB altered the production control")
    layout = draw_layout(reference)
    for variant, (triangles, _) in CHOICES.items():
        directory, receipt = checked_run(f"lod-{variant}-{view}", view, variant, "capture", bindings)
        count = triangles * 3
        require(binaries.setdefault("capture", receipt["executableSha256"]) == receipt["executableSha256"],
                "Capture binary changed")
        queries = read_capture(directory, projection, wall_count=count)
        require(queries["targetMaterials"]["211"]["materialSlot"] == 453 and draw_layout(directory) == layout,
                "Scene layout changed outside the permitted 211 GBuffer length")
        results[variant] = dict(frames=[])
        for idx, frame in enumerate(queries["frames"]):
            first, here = baseline["frames"][idx], receipt["frames"][idx]
            a, b = first["requestId"], here["requestId"]
            require(cascades(reference/f"csm-{a}.csv") == cascades(directory/f"csm-{b}.csv"),
                    "A main-view LOD changed a shadow layer")
            wall = frame["layers"]["gbuffer"]["byMesh"]["211"]
            require(all(r["indexCount"] == count and r["counters"]["iaPrimitives"] == triangles
                        for r in wall["draws"]), "IA range or primitive count mismatch")
            sample = quality(raw_pixels(reference, a), raw_pixels(directory, b),
                             rgb(reference/first["image"]), rgb(directory/here["image"]), near, far)
            results[variant]["frames"].append(dict(tick=frame["tick"], frameSequence=frame["frameSequence"],
                indexCount=count, instances=wall["drawCount"], counters=wall["counters"], image=sample))
        for kind in ("passes", "bench"):
            d, r = checked_run(f"lod-{kind}-{variant}-{view}", view, variant, kind, bindings)
            require(binaries.setdefault("timing", r["executableSha256"]) == r["executableSha256"],
                    "Profile binary changed")
            data = check_profile(d, r, wall_count=count)
            if kind == "passes":
                passes = {row["passName"]: row for row in data["perFrameTotalsByName"]}
                require(not any("depthprepass" in name.lower() for name in passes), "Unexpected main depth prepass")
                data = dict(terminal=data["terminal"], gbuffer=passes["GBufferPass"], shadow=passes["ShadowPass"])
            results[variant][kind] = data
    return dict(variants=results, layout=layout, binaries=binaries)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    data = verify_topology()
    bindings = {"lod-data": digest(DATA/"result.json")}
    views = {view: assess(view, bindings) for view in ("hero", "forest")}
    write(args.output, dict(schema="RVX.GorgeGeometry.StaticLodStudy.v1", evidenceChecked=True, views=views,
                            receipts=bindings, counts=data["triangleCounts"], safety=data["source"]))
    print("Replayed LOD identities, IA ranges, CSM and quality evidence", digest(args.output))


if __name__ == "__main__":
    main()
