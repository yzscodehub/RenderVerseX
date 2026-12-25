"""Reject broken index identities, valid-looking substitutions, and stale proofs."""
import copy
import unittest

import numpy as np

from audit_order import check_permutation
from run_order import HASHES, LAYERS, check_upload, masks, verify_members


def frame(sequence, done):
    return [list(map(str, (sequence, done, i, draws, *masks(nodes, i, "shadow"), 1)))
            for i, (draws, nodes) in enumerate(LAYERS["forest"])]


class ProofTests(unittest.TestCase):
    def test_same_count_different_members(self):
        rows = frame(6, 101)
        self.assertEqual(verify_members(rows, "forest", [6], "shadow"), {6: 101})
        rows[0][4] = str(int(rows[0][4]) ^ (1 << 14) ^ (1 << 12))
        with self.assertRaises(ValueError):
            verify_members(rows, "forest", [6], "shadow")

    def test_scope_and_completion(self):
        rows = frame(6, 101)
        cases = [rows[:-1], rows + [rows[-1]], rows + frame(7, 101)]
        for column in (1, 3, 5, 6):
            sample = copy.deepcopy(rows)
            sample[3][column] = "0"
            cases.append(sample)
        for sample in cases:
            with self.subTest(last=sample[-1]), self.assertRaises(ValueError):
                verify_members(sample, "forest", [6, 7] if len(sample) == 8 else [6], "shadow")
        with self.assertRaises(ValueError):
            verify_members(rows, "forest", [6], "all")

    def test_repeated_triangle_is_not_a_permutation(self):
        triangles = np.array([[3, 2, 0], [3, 1, 2]], dtype=np.uint32)
        reversed_order = np.array([1, 0])
        check_permutation(triangles, triangles[reversed_order], reversed_order)
        bad = np.array([1, 1])
        with self.assertRaises(ValueError):
            check_permutation(triangles, triangles[bad], bad)

    def test_wrong_upload_domain_or_duplicate_buffer(self):
        proof = dict(schema="RVX.GorgeIndex.v1", valid=True, error="", assetId=8982253321145511132,
                     sourceRevision=112, revision=42, bytes=1841664, sourceSha256=HASHES["original.bin"],
                     selectedSha256=HASHES["morton.bin"], originalBuffer="A", selectedBuffer="B",
                     distinctBuffers=True, handle=dict(slot=258, generation=1), completion=dict(domain=0, value=12))
        check_upload(proof, "morton")
        for override in (dict(completion=dict(domain=1, value=12)), dict(selectedBuffer="A"),
                         dict(selectedSha256=proof["sourceSha256"]), dict(handle=dict(slot=258, generation=0))):
            with self.subTest(case=override), self.assertRaises(ValueError):
                check_upload({**proof, **override}, "morton")


if __name__ == "__main__":
    unittest.main()
