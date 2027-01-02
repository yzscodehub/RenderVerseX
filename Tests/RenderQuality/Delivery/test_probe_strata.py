"""CPU-only controls for the first-direction stratification experiment."""
import unittest
from unittest.mock import patch

import numpy as np

import probe_strata as audit


class ProbeStrataTests(unittest.TestCase):
    def test_uint32_wrap_and_high_direction_number(self):
        phases = np.array([0, 1 << 30, 1 << 29], dtype=np.uint32)
        u, v = audit.sobol_bins(phases)
        self.assertEqual(u.tolist(), [0, 8, 4, 12]*3)
        self.assertEqual(v.tolist(), [0, 8, 12, 4]*2 + [15, 7, 3, 11])

    def test_fold_preserves_blocks_and_lanes(self):
        low = np.arange(64, dtype=np.uint32)
        for base in (0, 64, 0xabcdef00, 0xffffffc0):
            phases = low + np.uint32(base)
            folded = audit.fold(phases)
            self.assertEqual(folded.dtype, np.uint32)
            np.testing.assert_array_equal(np.sort(folded), phases)
            np.testing.assert_array_equal(audit.fold(folded), phases)
            self.assertEqual(int(folded[8]), base + 9)
            u, _ = audit.sobol_bins(folded)
            np.testing.assert_array_equal(u >> 2, np.tile([0, 2, 1, 3], 64))

    def test_occupancy_does_not_pool_aligned_windows(self):
        x = np.array([[0, 0, 8, 8, 0, 8, 8, 0]])
        occupied = audit.occupancy(x, np.zeros_like(x), 2, 1)
        self.assertEqual(occupied.tolist(), [1, 1, 2, 2])

    def test_nested_swaps_use_original_prefix(self):
        def mix(x):
            x = ((x ^ (x >> 16))*0x7feb352d) & 0xffffffff
            x = ((x ^ (x >> 15))*0x846ca68b) & 0xffffffff
            return x ^ (x >> 16)

        keys = [mix(tile ^ 0x51ed270b) for tile in (0, 771, 57599)]
        phases = np.arange(64, dtype=np.uint32) + np.uint32(0xffffffc0)
        new = audit.nested(phases, np.array(keys, dtype=np.uint32)[:, None])
        self.assertEqual(new.dtype, np.uint32)
        for key, row in zip(keys, new, strict=True):
            expected = [p ^ sum(mix((p >> i) ^ key) & (1 << (i-1)) for i in (1, 2, 3))
                        for p in phases.tolist()]
            self.assertEqual(row.tolist(), expected)
            # A permuted aligned prefix stays contiguous after sorting, possibly
            # in another sub-block of the original eight-frame window.
            np.testing.assert_array_equal(row >> 3, phases >> 3)
            for n in (2, 4, 8, 64):
                blocks = np.sort(row.reshape(-1, n))
                self.assertTrue(np.all(blocks[:, 0] % n == 0))
                self.assertTrue(np.all(np.diff(blocks, axis=1) == 1))

    def test_phase_rotation_and_partial_support(self):
        phases = np.arange(3, dtype=np.uint32)
        words = np.zeros((3, audit.tiles.TILES, 8), dtype=np.uint32)
        with self.assertRaisesRegex(ValueError, "continuously full"):
            audit.motion(words, phases)
        words[:, 0, 2] = (64 << 6) | phases
        words[:, 1, 2] = (4 << 6) | (audit.rotation(np.uint32(1), phases) ^ 36)
        info = audit.motion(words, phases)
        self.assertEqual(info["activeAll"], 2)
        self.assertEqual(info["fullAll"], 1)
        self.assertEqual(info["threeAnchors"], 2)
        self.assertEqual(info["gatheredPixels"], [68]*3)
        words[1, 0, 2] ^= 1
        with self.assertRaisesRegex(ValueError, "candidate"):
            audit.motion(words, phases)
        with self.assertRaisesRegex(ValueError, "Incomplete"):
            audit.motion(words[:2], phases[:2])

    def test_aligned_block_and_counterexample(self):
        for seed in (2603, 2612):
            result = audit.compare(seed, 1031)  # exercise a partial final batch
            self.assertTrue(result["passed"])
            fixed = result["fixedKey"]
            self.assertEqual(fixed["occupied"]["mean"], 256)
            self.assertEqual(fixed["window"]["std"], 0)
            self.assertEqual(fixed["coupled"]["minimum"], 0)
            self.assertEqual(fixed["coupled"]["maximum"], 32)
            self.assertGreater(result["anchorKey"]["window"]["missed"], 0)
            folded = result["foldedKey"]
            self.assertEqual(folded["coupled"]["mean"], 16)
            self.assertEqual(folded["coupled"]["std"], 0)
            self.assertEqual(folded["checker"]["minimum"], 0)
            self.assertEqual(folded["checker"]["maximum"], 32)
            for n in (2, 4, 8, 16, 32, 256):
                block = folded["alignedSamples"][str(n)]
                self.assertEqual(block, fixed["alignedSamples"][str(n)])
                self.assertEqual(block, result["nestedKey"]["alignedSamples"][str(n)])
                self.assertEqual(block["full"]*n, 1031*256)
            for case in ("coupled", "checker"):
                stats = result["nestedKey"][case]
                self.assertLess(stats["minimum"], 16)
                self.assertGreater(stats["maximum"], 16)
                self.assertEqual(stats["missed"], 0)

    def test_identical_arms_fail(self):
        old = audit.replay(2603, "anchor", 128)
        with patch.object(audit, "replay", return_value=old):
            self.assertFalse(audit.compare(2603, 128)["passed"])

    def test_missing_log_cannot_pass_using_synthetic_data(self):
        result = dict(prefix="example", shots={}, passed=False, evidenceComplete=False)
        with patch.object(audit, "checked_bytes", return_value=b"{}"), \
             patch.object(audit.capture.first, "product", return_value=dict(archiveSha256="", executableSha256="")), \
             patch.object(audit.capture, "capture", side_effect=FileNotFoundError("log")), \
             patch.object(audit, "compare") as synthetic:
            with self.assertRaises(FileNotFoundError):
                audit.collect(result)
            synthetic.assert_not_called()
        self.assertFalse(result["passed"] or result["evidenceComplete"])


if __name__ == "__main__":
    unittest.main()
