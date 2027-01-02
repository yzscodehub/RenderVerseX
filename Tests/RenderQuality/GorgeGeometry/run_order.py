"""Measure a separately uploaded index permutation with unmodified shaders."""
import argparse
import csv
from dataclasses import dataclass
from pathlib import Path
import re

import profile_gorge
import run_gorge as gorge
from run_gorge import HOME, digest, read, require, verify_pins

HASHES = {
    "original.bin": "b3281d2e230602d3e150b3aedc6968660ae301ff0f6da18932fd077ada94847d",
    "morton.bin": "bf1b26e69c268a4ae328a2e2f1c951e400a6437176fbe4c5bebf203e3483e7ad",
    "permutation.bin": "f05b919de9b2c6d7243abeba877b10911d6e407f1dda6bb6d08e67f7ae0f13f8",
}
# Expected membership of source nodes 65-88 in the original, unmodified
# capture, including conservative false positives. Visibility is per view.
LAYERS = {
    "hero": (
        (424, (65, 66, 67, 68, 69, 70, 71, 72, 73, 74, 83, 84, 85, 86, 88)),
        (49, ()), (198, (75, 77, 86, 87)), (854, range(65, 89)),
    ),
    "forest": (
        (425, (65, 66, 67, 68, 69, 70, 71, 72, 73, 74, 75, 76, 78, 79, 80, 83, 84, 85, 86, 87, 88)),
        (42, (75,)), (184, (75, 76, 77, 78, 79, 86, 87)), (856, range(65, 89)),
    ),
}


def masks(nodes, layer, scope):
    selected = scope == "all" or scope == ("main" if layer == 0 else "shadow")
    members = sum(1 << (node-65) for node in nodes)
    walls = sum(1 << (node-65) for node in range(65, 82, 2))
    return members, members & walls if selected else 0


def verify_members(rows, view, sequences, scope):
    seen = {}
    for row in rows:
        require(len(row) == 7 and all(value.isdecimal() for value in row), "Invalid membership row")
        seq, done, layer, draws, members, bindings, valid = map(int, row)
        require(0 <= layer < 4 and (seq, layer) not in seen, "Unexpected layer or duplicate packet group")
        seen[seq, layer] = (done, draws, members, bindings, valid)
    previous = 0
    for seq in sequences:
        point = None
        for layer, (draws, nodes) in enumerate(LAYERS[view]):
            row = seen.get((seq, layer))
            require(row is not None and row[1:] == (draws, *masks(nodes, layer, scope), 1),
                    f"Frame {seq} layer {layer} uses the wrong draw list or index buffer: {row}")
            point = row[0] if point is None else point
            require(point == row[0] and point > previous, "Stale completion or mixed submission")
        previous = point
    require(previous > 0, "No accepted index trial frames")
    return {seq: seen[seq, 0][0] for seq in sequences}


def read_members(path, view, sequences, scope):
    with path.open(encoding="ascii", newline="") as file:
        rows = csv.reader(file)
        require(next(rows) == "sequence,completion,layer,draws,members,bindings,valid".split(","),
                "Unexpected membership file")
        return verify_members(rows, view, sequences, scope)


def check_upload(proof, variant, *, expected_sha=None, expected_bytes=1841664):
    if expected_sha is None:
        expected_sha = HASHES[variant + ".bin"]
    require(proof["schema"] == "RVX.GorgeIndex.v1" and proof["valid"] is True and not proof["error"] and
            proof["assetId"] == 8982253321145511132 and proof["bytes"] == expected_bytes and
            proof["sourceSha256"] == HASHES["original.bin"] and proof["selectedSha256"] == expected_sha and
            proof["distinctBuffers"] is True and proof["originalBuffer"] != proof["selectedBuffer"] and
            proof["handle"]["slot"] > 0 and proof["handle"]["generation"] > 0 and
            proof["revision"] > 0 and proof["sourceRevision"] > 0 and
            proof["completion"]["domain"] == 0 and proof["completion"]["value"] > 0, "Invalid index upload or handle")


def cascades(path, *, allow_clear_first=False):
    with path.open(encoding="ascii", newline="") as file:
        rows = list(csv.DictReader(file))
    require([r["layer"] for r in rows] == ["0", "1", "2"], "Missing or repeated shadow layer")
    for row in rows:
        size = int(row["width"])
        # The walkthrough looks past the first cascade at 1798-1800.
        # Only accept its exact 2048² D32 1.0 clear. Never accept a null readback.
        clear = (allow_clear_first and row["layer"] == "0" and size == 2048 and row["covered"] == "0" and
                 row["sha256"] == "7752dc2b3cceb8f14367cd5b2000f47de812a3ac09843a82e2cd01a761ebaf38")
        require(int(row["height"]) == size and size > 0 and (clear or 0 < int(row["covered"]) <= size * size) and
                re.fullmatch("[0-9a-f]{64}", row["sha256"]), "Invalid cascade samples")
    return rows


@dataclass(frozen=True)
class IndexTrial:
    variant: str
    scope: str

    def configure(self, directory, settings, pins):
        location = HOME / "order"
        source = location / "result.json"
        result = read(source)
        require(result["schema"] == "RVX.GorgeGeometry.IndexOrder.v1" and result["passed"] is True and
                result["files"] == HASHES and result["meshIndex"] == 211, "Unpinned geometry")
        pins.update({location / name: checksum for name, checksum in HASHES.items()})
        pins[source] = digest(source)
        pins[Path(__file__).resolve()] = digest(__file__)
        verify_pins(pins)
        settings.update(RVX_N0_INDEX_FILE=str(location / (self.variant + ".bin")),
                        RVX_N0_INDEX_REPORT=str(directory / "index.json"), RVX_N0_RASTER_SCOPE=self.scope)

    def validate_upload(self, proof):
        check_upload(proof, self.variant)

    def check(self, directory, view, sequences, frames=None):
        files = {"index.json", "members.csv"}
        proof = read(directory / "index.json")
        self.validate_upload(proof)
        points = read_members(directory / "members.csv", view, sequences, self.scope)
        require(proof["completion"]["value"] < min(points.values()),
                "Index upload did not precede the measured Graphics submissions")
        if frames:
            for frame in frames:
                name = f"csm-{frame['requestId']}.csv"
                cascades(directory / name)
                files.add(name)
            with (directory / "queries.csv").open(encoding="ascii", newline="") as stream:
                for row in csv.DictReader(stream):
                    require(points[int(row["sequence"])] == int(row["completion"]),
                            "Measured draw and binding proofs disagree")
                    if row["mesh"] == "211":
                        require((int(row["meshSlot"]), int(row["meshGeneration"])) ==
                                (proof["handle"]["slot"], proof["handle"]["generation"]),
                                "Draw references another generation")
        else:
            passes = (directory / "gpu-passes.json").is_file()
            rows = (read(directory / "gpu-passes.json")["frames"] if passes else
                    read(directory / "frames.json")["rows"])
            require([r["sourceFrameSequence"] for r in rows] == sequences and
                    all(points[r["sourceFrameSequence"]] == (r if passes else r["gpu"])["completionValue"]
                        for r in rows), "Official timing and index proof disagree")
        return files


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--host", required=True)
    parser.add_argument("--view", required=True, choices=LAYERS)
    parser.add_argument("--kind", required=True, choices=("capture", "passes", "bench"))
    parser.add_argument("--scope", required=True, choices=("original", "main", "shadow", "all"))
    parser.add_argument("--variant", required=True, choices=("original", "morton"))
    args = parser.parse_args()
    trial = IndexTrial(args.variant, args.scope)
    if args.kind == "capture":
        gorge.run_gorge(args.tag, "stats", args.view, args.host, None, "post", order=trial)
    else:
        profile_gorge.run_profile(args.tag, args.host, args.view, args.kind, None, order=trial)


if __name__ == "__main__":
    main()
