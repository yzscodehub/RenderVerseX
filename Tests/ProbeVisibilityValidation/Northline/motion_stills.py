"""Check the optional B-pose pictures against measured, jitter-matched tick 64."""
import argparse
import re

import numpy as np

from analyze import cart_records, read_capture
from coverage_compare import flags
from coverage_projection import ACCEPTED, CACHED
from run import MOTION_HOME, digest, read, write


def check(prefix, panel):
    measured = f"{prefix}-{panel}-settled-2603"
    parked = f"{prefix}-{panel}-" + ("parked" if panel == "floor" else "hold")
    views = []
    for tag, held in ((measured, False), (parked, True)):
        raw, meta, view, words, launch, _ = read_capture(
            MOTION_HOME, tag, "settled", 2603, 128, 1970848, panel, motion=True, parked=held)
        folder = MOTION_HOME/tag
        rows = [s.split() for s in cart_records(folder/"stdout.log").splitlines() if s.startswith("G292Pose ")]
        assert len(rows) == 120
        end = 119 if held else 63
        pose = rows[end]
        assert int(pose[1]) == meta[end, 0] and int(pose[2]) == end+1
        assert (np.array([row[7:] for row in rows[47:end+1]], float) == np.array(pose[7:], float)).all()
        assert words[end, 18] == 1 and words[end, 68] == int(pose[5])
        assert int(words[end, 69])+(int(words[end, 70])<<32) == int(pose[6])
        assert words[end, 75] == int(panel == "floor")
        # TLAS instance indices are process-local. Bind them to each actor
        # before comparing ray intersections and visible receiver masks.
        if panel == "floor":
            assert words[end, 76] == int(pose[5])
        native = read(folder/"native.json")
        assert native["passed"] and not native["messageCount"] and native["readComplete"]
        cfg = launch["args"]
        views.append((view[end], words[end], raw[end, 4768:].view("<f4").reshape(30720, 16),
                      np.array(pose[7:], float), cfg[cfg.index("--cooked-shader-root")+1]))
    (va, wa, a, xa, ca), (vb, wb, b, xb, cb) = views
    assert ca == cb and np.array_equal(va, vb) and np.array_equal(xa, xb)
    for selector in (slice(20, 32), slice(48, 54), slice(64, 68), slice(72, 76), slice(80, 91), slice(92, 104)):
        assert np.array_equal(wa[selector], wb[selector])
    assert np.array_equal(a[:, :3], b[:, :3]) and np.array_equal(a[:, 4:12], b[:, 4:12])
    assert np.array_equal(flags(a) & (ACCEPTED | CACHED), flags(b) & (ACCEPTED | CACHED))
    cached = (flags(a) & CACHED) != 0
    equal = np.all(a[:, 12:16] == b[:, 12:16], axis=1)
    assert equal[cached].all()
    return dict(name=parked, shot=digest(MOTION_HOME/parked/"bay.ppm"),
                reference=digest(MOTION_HOME/measured/"result.json"),
                parked=digest(MOTION_HOME/parked/"result.json"),
                pairedCached=int(cached.sum()), directDifferences=int((~equal).sum()))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("prefix")
    parser.add_argument("output")
    args = parser.parse_args()
    if not __debug__ or not all(re.fullmatch("[a-z0-9-]+", s) for s in (args.prefix, args.output)):
        raise ValueError("Use assertions and local capture tags")
    paired = {p: check(args.prefix, p) for p in ("floor", "seam")}
    write(MOTION_HOME/(args.output+".json"), dict(schema="RVX.BayMotion.Stills.v1", panels=paired))
    print("Both parked frames match the measured transform, view, GBuffer, cache and ray tests.")
