"""Compare static 211 LODs on the original vertex stream, leaving shadow and RT data intact."""
import argparse
from pathlib import Path
import sys

import numpy as np

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
import profile_gorge
import run_gorge
from run_gorge import HOME, digest, read, require, verify_pins
from run_order import HASHES, IndexTrial, check_upload

# These are the tested 211 presets. Reject unrelated, reordered or truncated data.
CHOICES = {
    "original": (153472, HASHES["original.bin"]),
    "fine": (149678, "8fc3bdbbf3d3146b17fa92183cfe882c9bdb007825687e02ef359d6577b351b6"),
    "coarse": (148218, "572bd45ad5fdb3bdf66ca50f7495ac508fa3f1eb4404893d38c59c3739abbed4"),
}
DATA = HOME / "lod-data"


def verify_data():
    source = DATA / "result.json"
    j = read(source)
    require(j["schema"] == "RVX.GorgeGeometry.LodData.v1" and j["passed"] is True and
            j["meshIndex"] == 211 and j["vertexCount"] == 80238 and j["submeshIndex"] == 0 and
            j["originalIndexSha256"] == HASHES["original.bin"] and j["indexType"] == "UInt32",
            "Incompatible source or vertex stream")
    files = {source: digest(source)}
    for name, (n, sha) in CHOICES.items():
        filename = name + ".bin"
        require(j["files"][filename] == sha and j["byteCounts"][filename] == 12*n and
                j["triangleCounts"][filename] == n, f"Unexpected index data for {name}")
        files[DATA / filename] = sha
    verify_pins(files)
    for name, (n, _) in CHOICES.items():
        buf = np.fromfile(DATA / (name + ".bin"), dtype="<u4").reshape(-1, 3)
        require(len(buf) == n and buf.max() < 80238 and
                not (np.diff(np.sort(buf, axis=1), axis=1) == 0).any(), "Invalid triangle list")
    return files


class LodTrial(IndexTrial):
    def __init__(self, variant):
        super().__init__(variant, "main")

    @property
    def wall_count(self):
        return CHOICES[self.variant][0] * 3

    def configure(self, directory, settings, pins):
        pins.update(verify_data())
        pins[Path(__file__).resolve()] = digest(__file__)
        verify_pins(pins)
        settings.update(RVX_N0_INDEX_FILE=str(DATA / (self.variant + ".bin")),
                        RVX_N0_INDEX_REPORT=str(directory / "index.json"),
                        RVX_N0_RASTER_SCOPE=self.scope, RVX_N1_LOD_SHA=CHOICES[self.variant][1])

    def validate_upload(self, proof):
        check_upload(proof, self.variant, expected_sha=CHOICES[self.variant][1],
                     expected_bytes=self.wall_count * 4)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--host", required=True)
    parser.add_argument("--view", required=True, choices=("hero", "forest"))
    parser.add_argument("--kind", required=True, choices=("capture", "passes", "bench"))
    parser.add_argument("--variant", required=True, choices=CHOICES)
    args = parser.parse_args()
    trial = LodTrial(args.variant)
    if args.kind == "capture":
        run_gorge.run_gorge(args.tag, "stats", args.view, args.host, None, "post", order=trial)
    else:
        profile_gorge.run_profile(args.tag, args.host, args.view, args.kind, None, order=trial)


if __name__ == "__main__":
    main()
