"""Adversarial checks for the A/B/A acceptance gate. Never mutate raw captures."""
import argparse
import re

import numpy as np

from coverage_audit import capture
from coverage_compare import flags
from coverage_projection import CACHED
from motion_audit import check_generations
from return_study import compare_fields


def reject(label, expected, check, *args):
    try:
        check(*args)
    except AssertionError as e:
        if expected not in str(e):
            raise AssertionError(f"{label}: unexpected rejection {e}") from e
        print("Rejected", label)
        return
    raise AssertionError("Missing rejection for "+label)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("prefix")
    args = parser.parse_args()
    if not __debug__ or not re.fullmatch("[a-z0-9-]+", args.prefix):
        raise ValueError("Use assertions and an existing paired prefix")
    rebuild, restored, refused = [
        capture(f"{args.prefix}-floor-{arm}-2603", "floor", arm, 2603, motion=True)
        for arm in ("settled", "restore", "reject")
    ]
    compare_fields("floor", rebuild, restored)
    compare_fields("floor", rebuild, refused)
    meta, words, grid = (restored[k] for k in ("meta", "words", "grid"))
    for j, column, msg in ((48, 123, "unexpected return decision"),
                           (96, 126, "different saved GPU buffer"),
                           (4, 124, "unconfirmed saved field")):
        bad = words.copy()
        bad[j, column] ^= 1
        reject(msg, msg, check_generations, meta, bad, grid, "restore")
    bad = words.copy()
    bad[24, 18] = 1
    reject("stale pose in motion", "stale cache", check_generations, meta, bad, grid, "restore")
    old_b = grid.copy()
    old_b[96] = grid[70]
    reject("reading B on return", "unfinished field", check_generations, meta, words, old_b, "restore")
    wrong = refused["words"].copy()
    wrong[96, 123] ^= 8
    reject("admitting an inexact pose", "unexpected return decision",
           check_generations, refused["meta"], wrong, refused["grid"], "reject")

    original = restored["pixels"]
    changed = original.copy()
    hit = np.flatnonzero(flags(original[96]) & CACHED)[0]
    changed[96, hit, 12] += .001
    reject("corrupt radiance", "reused radiance", compare_fields,
           "floor", rebuild, dict(restored, pixels=changed))
    changed[96] = original[96]
    sample = np.flatnonzero(flags(original[32]) >> 30 == 2)[0]
    changed[32, sample, 12] += .001
    reject("wrong fallback", "fallback changed", compare_fields,
           "floor", rebuild, dict(restored, pixels=changed))


if __name__ == "__main__":
    main()
