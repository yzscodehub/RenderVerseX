"""Run destructive counterexamples on in-memory copies, never on archived frames."""
import argparse
import re

import numpy as np

from coverage_audit import capture, check_counters, check_exposure, check_schedule
from coverage_compare import check_fallback, require_matched
from coverage_projection import ACCEPTED, CACHED, check_projection
from coverage_taps import check_taps


def rejected(label, function, *args, reason=None):
    try:
        function(*args)
    except AssertionError as error:
        if reason is not None and reason not in str(error):
            raise AssertionError(f"{label} rejected for the wrong reason: {error}") from error
        print("Rejected", label, str(error).splitlines()[0] if str(error) else "")
        return
    raise AssertionError(f"Negative control accepted: {label}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("prefix")
    args = parser.parse_args()
    if not __debug__ or not re.fullmatch("[a-z0-9-]+", args.prefix):
        raise ValueError("Use assertions and a local capture prefix")
    seam = args.prefix+"-seam-"
    ref = capture(seam+"reference-9457", "seam", "reference", 9457)
    row = capture(seam+"wide-9457", "seam", "cache", 9457, layout="wide")
    check_fallback(ref, row)
    words, grid = row["words"], row["grid"]
    for index, label in ((55, "receiver beyond readback"), (11, "wrong slice count"),
                         (32, "missing ray"), (63, "phantom site"), (9, "missing reduction query")):
        bad = words.copy()
        bad[0, index] = 0 if index == 9 else int(bad[0, index])+1
        rejected(label, check_counters, "seam", bad, 128, 8)
    field = grid.copy()
    field[-1] = field[88]
    rejected("stale pose on return", check_schedule, row["meta"], words, field, "cache")
    bad = words.copy()
    bad[3, 18] = 1
    rejected("partial batch publication", check_schedule, row["meta"], bad, grid, "cache")
    pixels = row["pixels"].copy()
    flags = pixels[:, :, 3].view("<u4")
    edge = np.flatnonzero(((flags[-1] & ACCEPTED) != 0) & (pixels[-1, :, 1] > .002))[0]
    assert not flags[-1, edge] & CACHED
    flags[-1, edge] |= CACHED
    rejected("cache on raised joint", check_taps, "seam", row["view"], pixels, words, grid)
    flags[-1, edge] &= np.uint32(0xbfffffff)
    pixels[-1, edge, 14] += 1.e-5
    rejected("fallback gain", check_fallback, ref, dict(row, pixels=pixels), reason="fallback changed")
    pixels[-1, edge] = row["pixels"][-1, edge]
    pixels[0, 0, 4] -= .05
    rejected("normal mismatch", require_matched, ref, dict(row, pixels=pixels), reason="normal, depth")
    pixels[0, 0] = row["pixels"][0, 0]
    dark = np.flatnonzero(flags[19] & ACCEPTED)[0]
    pixels[19, dark, 12] = 1.e-5
    rejected("residual light", check_exposure, words, pixels, reason="nonzero radiance during lamp-off")
    pixels[19] = row["pixels"][19]
    hit = np.flatnonzero(flags[-1] & CACHED)[0]
    pixels[-1, hit, 15] += 1.e-3
    rejected("incorrect exposure", check_exposure, words, pixels, reason="composite red error")
    del flags, pixels
    wall = capture(args.prefix+"-wall-cache-9457", "wall", "cache", 9457)
    pixels = wall["pixels"].copy()
    flags = pixels[:, :, 3].view("<u4")
    mounts = ((flags & ACCEPTED) != 0) & (pixels[:, :, 2] > -4.8725)
    assert mounts.any() and not np.any(flags[mounts] & CACHED)
    flags[mounts] |= CACHED
    rejected("lamp mount promoted to enamel", check_projection, "wall", wall["view"], pixels,
             reason="wall lamp must fall back")
    # The floor proposal uses density 1/(2*pi) in solid angle and multiplies
    # by 2*cos(theta). Integrate constant and first-order radiance on the CPU.
    height = (np.arange(16384, dtype=np.float64)+.5)/16384
    assert (2*height).mean() == 1.
    assert abs((2*height*height).mean() - 2./3.) < 1.e-9
    print("Uniform-hemisphere normalization and linear moment passed")


if __name__ == "__main__":
    main()
