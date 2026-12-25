"""Reject corrupt segment counts and prove the continuation bookkeeping independently."""
import argparse
import re

import numpy as np

from analyze import read_capture
from coverage_audit import RECORD_BYTES
from layer_compare import validate_counts
from layer_materials import check_materials
from run import LAYER_HOME


def reject(check, message, *args):
    try:
        check(*args)
    except AssertionError as exc:
        if message not in str(exc):
            raise
        print("Rejected", message)
        return
    raise AssertionError("Missing rejection for "+message)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("prefix")
    p.add_argument("--opacity-prefix")
    args = p.parse_args()
    if not __debug__ or not re.fullmatch("[a-z0-9-]+", args.prefix):
        raise ValueError("Use assertions and an existing capture prefix")
    name = args.prefix+"-wall-single-9457"
    raw, meta, _, words, _, _ = read_capture(
        LAYER_HOME, name, "reference", 9457, 128, RECORD_BYTES, "wall", layers=True)
    histogram = raw[:, 2208:4768].view("<u4").reshape(120, 160, 4)
    kinds, _ = check_materials(LAYER_HOME/name, meta[:, 0])
    validate_counts(words, kinds, histogram, "single")
    bad = histogram.copy()
    bad[0, np.flatnonzero(kinds == 1)[0], 0] = 1
    reject(validate_counts, "opaque diffuse", words, kinds, bad, "single")
    for column, reason in ((108, "sampled alpha does not match"), (111, "invalid sampled alpha"),
                           (0, "ray accounting mismatch"), (116, "missing first-leg continuation"),
                           (120, "lamp continuation mismatch")):
        corrupt = words.copy()
        corrupt[0, column] += 1
        reject(validate_counts, reason, corrupt, kinds, histogram, "single")
    panel = (args.opacity_prefix or args.prefix)+"-wall-opacity-9457"
    observed, tm, _, counter, _, _ = read_capture(
        LAYER_HOME, panel, "reference", 9457, 128, RECORD_BYTES, "wall", layers=True)
    blend = observed[:, 2208:4768].view("<u4").reshape(120, 160, 4)
    roles, _ = check_materials(LAYER_HOME/panel, tm[:, 0])
    validate_counts(counter, roles, blend, "opacity")
    bad = counter.copy()
    bad[0, 127] += 1
    reject(validate_counts, "fully covered count mismatch", bad, roles, blend, "opacity")
    bad = counter.copy()
    bad[0, 116] += 1
    reject(validate_counts, "coverage changed a primary leg", bad, roles, blend, "opacity")

    # Controlled counter vectors, separate from all scene measurements.
    # Supply one first-leg exit and one open lamp crossing to exercise
    # the nonzero branches even if the tested receiver misses thin layers.
    control = words.copy()
    counts = histogram.copy()
    thin = int(np.flatnonzero(kinds == 4)[0])
    counts[0, thin, [0, 2]] += 1
    control[0, [106, 107, 116, 120]] += 1
    control[0, 0] += 2
    assert validate_counts(control, kinds, counts, "single")["beyondFirstLayer"][0] > 0
    control[:, 105] = 0
    reject(validate_counts, "stop policy continued", control, kinds, counts, "stop")


if __name__ == "__main__":
    main()
