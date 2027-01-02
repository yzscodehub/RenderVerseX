"""Negative controls for moving visibility accounting and empty depth layers."""
import csv
import hashlib
from pathlib import Path
import struct
import tempfile
import unittest

from audit_walk import check_pair, check_counts
from run_order import cascades


class WalkProofTests(unittest.TestCase):
    def test_one_rejection_and_one_shadow_preserved(self):
        base = dict(before=2, after=2, tested=0, rejected=0, members=3, shadows=[(1, 1)])
        candidate = dict(before=2, after=1, tested=1, rejected=1, members=2, shadows=[(1, 1)])
        check_pair(base, candidate)
        for mutation in (dict(members=1), dict(shadows=[(0, 0)]), dict(tested=3),
                         dict(after=2), dict(rejected=2), dict(before=3)):
            with self.subTest(mutation=mutation), self.assertRaises(ValueError):
                check_pair(base, {**candidate, **mutation})

    def test_hidden_draw_substitution_still_fails(self):
        work = dict(opaqueDraws=12, visibleObjects=12, directionalShadowDraws=24, localShadowDraws=0)
        guard = dict(valid=1, opaque=12, wall=1, control=0, wallIndices=460416, controlIndices=0,
                     wallSlot=453, controlSlot=0)
        layers = [dict(draws=12, members=1)] + [dict(draws=8, members=1)]*3
        check_counts(work, guard, layers)
        with self.assertRaises(ValueError):
            check_counts(work, {**guard, "wallIndices": 449034}, layers)
        with self.assertRaises(ValueError):
            check_counts({**work, "localShadowDraws": 1}, guard, layers)

    def test_only_a_verified_near_clear_can_be_empty(self):
        blank = hashlib.sha256(struct.pack("<f", 1.0)*2048**2).hexdigest()
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp)/"csm.csv"
            def emit(empty, image):
                with path.open("w", newline="", encoding="ascii") as stream:
                    writer = csv.writer(stream)
                    writer.writerow(["layer", "width", "height", "sha256", "covered"])
                    for k in range(3):
                        writer.writerow([k, 2048, 2048, image if k == empty else "2"*64, int(k != empty)])
            emit(0, blank)
            cascades(path, allow_clear_first=True)
            with self.assertRaises(ValueError):
                cascades(path)
            for layer, hash_value in ((0, "0"*64), (1, blank), (2, blank)):
                emit(layer, hash_value)
                with self.assertRaises(ValueError):
                    cascades(path, allow_clear_first=True)


if __name__ == "__main__":
    unittest.main()
