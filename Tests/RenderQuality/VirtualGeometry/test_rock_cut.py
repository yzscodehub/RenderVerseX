"""Read-only controls for the pinned Gorge replacement cuts."""

from dataclasses import replace
import hashlib
import struct
import unittest
from unittest.mock import patch

import numpy as np

import gorge
import rock_cut as cut


class GorgeRockCutTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.meshes = gorge.inputs()[0]
        cls.groups = cut.build(cls.meshes)

    def test_partitions_follow_v1_leaves(self):
        for index, count in ((211, 75), (212, 10)):
            mesh, groups = self.meshes[index], self.groups[index]
            self.assertEqual(len(groups), count)
            self.assertTrue(np.array_equal(
                np.sort(np.concatenate([g.ordinals for g in groups])), np.arange(len(mesh.triangles))))
            self.assertTrue(all(g.ordinals.dtype == np.uint32 for g in groups))
            self.assertTrue(all(len(g.ordinals) == 2048 for g in groups[:-1]))
        self.assertTrue(all(g.fine is None and g.coarse is None and g.fine_error == g.coarse_error == 0
                            for g in self.groups[212]))

    def test_active_cuts_preserve_directed_boundaries(self):
        original = self.meshes[211].triangles
        self.assertEqual(sum(len(g.fine) for g in self.groups[211]), 150550)
        self.assertEqual(sum(len(g.coarse) for g in self.groups[211]), 149444)
        for group in self.groups[211]:
            self.assertGreaterEqual(len(group.fine), len(group.coarse))
            self.assertLessEqual(group.fine_error, group.coarse_error)
            self.assertLessEqual(group.coarse_error, 0.04)
            before = cut.directed_boundary(original[group.ordinals])
            for after in (group.fine, group.coarse):
                self.assertTrue(np.array_equal(before, cut.directed_boundary(after)))
                self.assertTrue(np.isin(after, original[group.ordinals]).all())

    def test_source_position_and_index_changes_are_rejected(self):
        mesh = self.meshes[211]
        for key in ("positions", "triangles"):
            with self.subTest(key=key):
                new = getattr(mesh, key).copy()
                new[[0, 1]] = new[[1, 0]]
                changed = self.meshes | {211: replace(mesh, **{key: new})}
                with self.assertRaisesRegex(ValueError, "hash changed"):
                    cut.build(changed)

    def test_missing_archive_admission(self):
        with patch.object(cut, "COMPANION_SHA256", "0"*64):
            with self.assertRaisesRegex(ValueError, "Unpinned input"):
                cut.build(self.meshes)
        with patch.object(cut, "COLLAPSES_SHA256", "0"*64):
            with self.assertRaisesRegex(ValueError, "Unpinned input"):
                cut.build(self.meshes)

    def test_resealed_duplicate_ordinal_is_rejected(self):
        body = bytearray(cut.COMPANION.read_bytes())
        leaves, = struct.unpack_from("<I", body, 20)
        table = np.frombuffer(body, "<u4", leaves*11, 64).reshape(leaves, 11)
        first = int(table[table[:, 0] == 211, 3][0])
        offset = 64 + leaves*44 + first*4
        body[offset:offset+4] = body[offset+4:offset+8]
        body[-32:] = hashlib.sha256(body[:-32]).digest()
        with self.assertRaisesRegex(ValueError, "do not partition"):
            cut.leaf_groups(self.meshes, bytes(body))

    def test_missing_collapsed_segment_is_rejected(self):
        dying = np.array([[1, 1, 2]])
        cut.segment_survives(dying, np.array([[2, 1, 3]]))
        with self.assertRaisesRegex(ValueError, "no surviving segment"):
            cut.segment_survives(dying, np.array([[2, 3, 4]]))


if __name__ == "__main__":
    unittest.main()
