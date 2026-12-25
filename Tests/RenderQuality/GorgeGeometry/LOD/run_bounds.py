"""Replay the bounded Gorge visibility trial on the unchanged Direct pipeline."""

import argparse
import csv
from dataclasses import dataclass
import math
from pathlib import Path
import sys


HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
import profile_gorge
import run_gorge as gorge
import run_order


SUPPORT_DIRECTORY = gorge.HOME / "supports"
HEADER = "GorgeSupportData.h"
MEMBER_HEADER = "sequence,completion,layer,draws,members,bindings,valid".split(",")
require = gorge.require


def support_pins(input_pins):
    path = SUPPORT_DIRECTORY / "result.json"
    pin = gorge.digest(path)
    data = gorge.read(path)
    model = gorge.PACKAGE / "cooked/rainfall-gorge-v1/scene.rva"
    mesh = model.parent / "scene.rvdeps/meshes.rva"
    require(data["schema"] == "RVX.GorgeGeometry.DopSupport.v1" and data["passed"] is True and
            data["meshIndex"] == 211 and data["vertexCount"] == 80238 and data["guardPixels"] == 1 and
            data["marginScale"] == 1.e-4 and
            data["inputs"]["modelSha256"] == input_pins[model] and
            data["inputs"]["meshSha256"] == input_pins[mesh] and
            data["inputs"]["originalHero"]["sourceIndexSha256"] == run_order.HASHES["original.bin"] and
            data["views"]["hero"]["newlyRejectedNodes"] == [] and
            data["views"]["forest"]["newlyRejectedNodes"] == [79] and
            len(data["supports"]) == 27 and all(math.isfinite(value) for value in data["supports"]) and
            data["supports"][13] == 0 and set(data["files"]) == {HEADER}, "Invalid certified Gorge support")
    header = SUPPORT_DIRECTORY / HEADER
    require(input_pins.get(header) == data["files"][HEADER],
            "The isolated Gorge host does not pin the certified support header it compiled")
    return {path: pin, header: data["files"][HEADER]}


def verify_members(rows, view, sequences, *, omit_wall=False):
    main_draws = profile_gorge.bound_draw_count(view, omit_wall)
    seen = {}
    for row in rows:
        require(len(row) == len(MEMBER_HEADER) and all(value.isascii() and value.isdecimal() for value in row),
                "Invalid Gorge bound membership row")
        seq, point, layer, draws, members, bindings, valid = map(int, row)
        require(0 < seq < 1 << 64 and 0 < point < 1 << 64 and 0 <= layer < 4 and
                draws < 1 << 32 and members < 1 << 24 and bindings == 0 and valid in (0, 1) and
                (seq, layer) not in seen, "Duplicate frame identity or changed index binding")
        seen[seq, layer] = (point, draws, members, valid)
    expected = []
    for layer, (draws, nodes) in enumerate(run_order.LAYERS[view]):
        if layer == 0:
            draws = main_draws
            if omit_wall:
                nodes = tuple(node for node in nodes if node != 79)
        members, _ = run_order.masks(nodes, layer, "original")
        expected.append((draws, members, 1))
    points = {}
    previous = 0
    for seq in sequences:
        first = seen.get((seq, 0))
        require(first is not None and first[0] > previous and seq not in points,
                f"Missing or stale bound frame completion for {seq}")
        point = first[0]
        for layer, facts in enumerate(expected):
            require(seen.get((seq, layer)) == (point, *facts),
                    f"Gorge bound frame {seq} layer {layer} has the wrong actual members, draw count or completion")
        points[seq], previous = point, point
    require(points, "No measured Gorge bound frames")
    return points


@dataclass(frozen=True)
class BoundTrial:
    variant: str
    view: str

    @property
    def omit_wall(self):
        return self.variant == "dop" and self.view == "forest"

    def configure(self, directory, settings, pins):
        require(self.variant in ("base", "dop") and self.view in run_order.LAYERS,
                "Invalid Gorge bound launch")
        pins.update(support_pins(pins))
        pins[Path(__file__).resolve()] = gorge.digest(__file__)
        order = Path(run_order.__file__).resolve()
        pins[order] = gorge.digest(order)
        gorge.verify_pins(pins)
        settings.update(RVX_N1_BOUNDS=self.variant, RVX_N0_RASTER_SCOPE="original")

    def check(self, directory, view, sequences, frames=None):
        require(view == self.view and not (directory / "index.json").exists(), "Unexpected Gorge index experiment")
        with (directory / "members.csv").open(encoding="ascii", newline="") as stream:
            rows = csv.reader(stream, strict=True)
            require(next(rows, None) == MEMBER_HEADER, "Invalid Gorge bound membership header")
            points = verify_members(rows, view, sequences, omit_wall=self.omit_wall)
        require((directory / "bounds.csv").read_bytes().strip(), "Missing Gorge bound proof")
        files = {"members.csv", "bounds.csv"}
        if frames is not None:
            for frame in frames:
                name = f"csm-{frame['requestId']}.csv"
                run_order.cascades(directory / name)
                files.add(name)
            with (directory / "queries.csv").open(encoding="ascii", newline="") as stream:
                seen = set()
                for row in csv.DictReader(stream, strict=True):
                    seq = int(row["sequence"])
                    require(points.get(seq) == int(row["completion"]), "Bound members and Direct query completion disagree")
                    seen.add(seq)
                require(seen == points.keys(), "Missing Direct query rows for a measured Gorge bound frame")
        else:
            passes = (directory / "gpu-passes.json").is_file()
            rows = (gorge.read(directory / "gpu-passes.json")["frames"] if passes else
                    gorge.read(directory / "frames.json")["rows"])
            require([row["sourceFrameSequence"] for row in rows] == sequences and
                    all(points[row["sourceFrameSequence"]] == (row if passes else row["gpu"])["completionValue"]
                        for row in rows), "Official timing and Gorge bound member completion disagree")
        return files


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--host", required=True)
    parser.add_argument("--view", required=True, choices=("hero", "forest"))
    parser.add_argument("--kind", required=True, choices=("capture", "passes", "bench"))
    parser.add_argument("--variant", required=True, choices=("base", "dop"))
    args = parser.parse_args()
    trial = BoundTrial(args.variant, args.view)
    if args.kind == "capture":
        gorge.run_gorge(args.tag, "stats", args.view, args.host, None, "post", order=trial)
    else:
        profile_gorge.run_profile(args.tag, args.host, args.view, args.kind, None, order=trial)


if __name__ == "__main__":
    main()
