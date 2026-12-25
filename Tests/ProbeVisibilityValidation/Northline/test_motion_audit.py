"""In-memory motion counterexamples. All source captures remain read-only."""
import argparse
import re

import numpy as np

from analyze import cart_records
from coverage_audit import capture
from coverage_projection import CACHED
from motion_audit import check_generations, check_light, check_witnesses
from motion_compare import disocclusion
from motion_geometry import check_motion_geometry
from run import MOTION_HOME


def reject(label, expected, check, *args):
    try:
        check(*args)
    except AssertionError as e:
        if expected not in str(e):
            raise AssertionError(f"{label} failed at an unrelated check: {e}") from e
        print("Rejected", label)
        return
    raise AssertionError(f"Missed {label}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("prefix")
    args = parser.parse_args()
    if not __debug__ or not re.fullmatch("[a-z0-9-]+", args.prefix):
        raise ValueError("Use assertions and a local prefix")
    name = args.prefix+"-floor-settled-9457"
    subject = capture(name, "floor", "settled", 9457, motion=True)
    info, words, meta = subject["info"], subject["words"], subject["meta"]
    identity = info["cartInstance"], info["cartMaterial"]
    grid = subject["grid"]
    bad = words.copy()
    bad[24, 18] = 1
    reject("late invalidation", "stale cache", check_generations, meta, bad, grid, "settled")
    alias = meta.copy()
    alias[96:, 6] = 1
    reject("reusing pre-motion field", "generation", check_generations, alias, words, grid, "settled")
    bad_grid = grid.copy()
    bad_grid[-1] = grid[65]
    reject("wrong contents on return", "unfinished field", check_generations, meta, words, bad_grid, "settled")
    bad = words.copy()
    bad.view("<f4")[0, 53] = np.inf
    reject("infinite exposure", "invalid exposure", check_light, "floor", meta, bad)
    for column, kind in ((64, "camera"), (72, "shadow")):
        bad = words.copy()
        bad.view("<f4")[53, column] = np.nan
        reject("invalid "+kind+" coordinate", "non-finite "+kind+" hit", check_witnesses,
               "floor", bad, *identity)
    bad = words.copy()
    bad[53, 68:71] = words[0, 68:71]
    reject("stale TLAS identity", "eye hit", check_witnesses, "floor", bad, *identity)
    bad = words.copy()
    bad[53, 92:95] = words[0, 92:95]
    reject("leaking through the cart", "blocked lamp leaked", check_witnesses, "floor", bad, *identity)
    bad = words.copy()
    bad[8, 72:79] = words[53, 72:79]
    reject("phantom shadow", "stale shadow blocker", check_witnesses, "floor", bad, *identity)
    pixels = subject["pixels"].copy()
    pixels[47:72] = pixels[7:15][np.arange(25)%8]
    reject("frozen raster", "failed to obscure", check_motion_geometry, "floor", subject["view"], pixels)
    pixels[:] = subject["pixels"]
    flags = pixels[:, :, 3].view("<u4")
    revealed = ((flags[72] >> 31) == 1) & ((flags[64] >> 31) == 0)
    assert revealed.any()
    flags[72, revealed] |= CACHED
    reject("history on first reveal", "newly exposed", disocclusion, subject, dict(subject, pixels=pixels))

    class Stream:
        def __init__(self, data):
            self.data = data

        def read_bytes(self):
            return self.data

    # A logger write can appear inside another stream's 4 KiB flush.
    samples = cart_records(MOTION_HOME/name/"stdout.log").encode("utf8")
    offset = samples.index(b"G28Tick 38 ")+3
    line = b"[13:22:11] [RHI] [debug] timestamped message\r\n"
    assert cart_records(Stream(samples[:offset]+line+samples[offset:])).encode("utf8") == samples
    reject("missing frame marker", "incomplete cart trace", cart_records,
           Stream(samples[:offset]+samples[offset+1:]))
    print("Interleaved logger bytes separated without inventing missing evidence")


if __name__ == "__main__":
    main()
