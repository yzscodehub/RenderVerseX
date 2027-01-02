"""Offline tests for the Northline material audit using the cooked scene inventory."""

from hashlib import sha256
import json
from pathlib import Path
from shutil import copyfile
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

import numpy as np

import layer_materials as layer


COAT = "courtyard-porsche-v1/scene.rvdeps/material_9.rvmat"
GLASS = "roadside-station-v1/scene.rvdeps/material_21.rvmat"
PORSCHE = "courtyard-porsche-v1/scene.rvdeps/material_12.rvmat"
LAMP = "workshop-industrial-wall-lamp-cooked-v1/industrial_wall_lamp_2k.rvdeps/material_1.rvmat"


class LayerMaterialTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cooked = layer.PACKAGE / "cooked"
        materials, references = layer._cooked_materials(cooked)
        rows = []
        cls.indices = {}
        for slot, path in enumerate(sorted(materials), start=1):
            row = materials[path].record.copy()
            # Allocate artificial run-local handles and texture descriptors.
            row[13:15] = slot, 9
            for channel in range(4):
                if int(row[12]) & (1 << (3 + channel)):
                    row[16 + channel] = (slot + channel) % 64
            start = len(rows)
            rows.extend([row] * references[path])
            cls.indices[path] = list(range(start, len(rows)))
        cls.records = np.stack(rows)
        cls.sequences = np.arange(91, 211, dtype="<u8")

    def setUp(self):
        temp = TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.directory = Path(temp.name)
        self.path = self.directory / "layers.bin"
        self.capture = np.empty(120, dtype=[
            ("seq", "<u8"), ("table", "<u4", (160, 72))])
        self.capture["seq"] = self.sequences
        self.capture["table"] = self.records

    def check(self):
        self.path.write_bytes(self.capture.tobytes())
        return layer.check_materials(self.directory, self.sequences)

    def test_real_inventory_and_effective_metadata(self):
        kinds, summary = self.check()
        table = layer.read_table(self.directory)
        self.assertEqual(table.shape, (120, 160, 72))
        self.assertEqual(table.dtype, np.dtype("<u4"))
        self.assertFalse(table.flags.writeable)
        np.testing.assert_array_equal(table, self.capture["table"])
        self.assertEqual(kinds.dtype, np.dtype("uint32"))
        np.testing.assert_array_equal(np.bincount(kinds, minlength=6), [0, 132, 2, 24, 2, 0])
        self.assertEqual(summary["cooked_counts"]["ordinary_opaque"], 49)
        self.assertEqual(sum(summary["cooked_counts"].values()), 58)
        self.assertEqual(summary["layers_sha256"], sha256(self.path.read_bytes()).hexdigest())
        for path, kind in ((COAT, 2), (GLASS, 3), (PORSCHE, 4), (LAMP, 4)):
            self.assertEqual(summary["special_indices"][path], self.indices[path])
            np.testing.assert_array_equal(kinds[self.indices[path]], kind)
        glass = self.records[self.indices[GLASS][0]].view("<f4")
        np.testing.assert_array_equal(glass[:4], np.array([.50, .66, .70, .16], dtype="<f4"))
        self.assertEqual(glass[59], 0.)
        self.assertEqual(self.records[self.indices[COAT][0], 68], 0x1c0c)
        for path in (PORSCHE, LAMP):
            thin = self.records[self.indices[path][0]].view("<f4")
            np.testing.assert_array_equal(thin[59:63], [1., 1.5, 0., 0.])
        self.assertEqual(json.loads(json.dumps(summary)), summary)

    def test_independent_instance_order_and_resource_handles(self):
        kinds, _ = self.check()
        reversed_table = self.records[::-1].copy()
        reversed_table[:, 13] += 1701
        reversed_table[:, 14] += 3
        self.capture["table"] = reversed_table
        new_kinds, summary = self.check()
        np.testing.assert_array_equal(new_kinds, kinds[::-1])
        self.assertEqual(summary["special_indices"][LAMP], [159 - self.indices[LAMP][0]])

    def test_bad_lengths(self):
        data = self.capture.tobytes()
        for malformed in (data[:-8], data + bytes(8)):
            self.path.write_bytes(malformed)
            with self.assertRaisesRegex(ValueError, "length"):
                layer.read_table(self.directory)

    def test_frame_identity_must_match_physical_sequence(self):
        for index, sequence in ((0, 0), (17, 107), (119, 211)):
            with self.subTest(index=index):
                self.capture["seq"] = self.sequences
                self.capture["seq"][index] = sequence
                with self.assertRaisesRegex(ValueError, "physical frame identity"):
                    self.check()

    def test_static_row_change_is_rejected(self):
        self.capture["table"][48, self.indices[LAMP][0], 13] += 1
        with self.assertRaisesRegex(ValueError, "changed during the static capture"):
            self.check()

    def test_consistent_corruption_cannot_become_a_cooked_match(self):
        lamp = self.indices[LAMP][0]
        for word, value in ((59, 0), (61, 0x3f800000), (68, 0x80), (70, 0)):
            with self.subTest(word=word):
                self.capture["table"] = self.records
                self.capture["table"][:, lamp, word] = value
                with self.assertRaisesRegex(ValueError, "does not match a pinned cooked material"):
                    self.check()

    def test_classifier_leaves_out_of_contract_surfaces_unsupported(self):
        for path, word, value in ((GLASS, 12, 1), (LAMP, 61, 0x3f800000),
                                  (LAMP, 68, 0x40), (COAT, 68, 0x1d0c)):
            with self.subTest(path=path, word=word):
                row = self.records[self.indices[path][0]].copy()
                row[word] = value
                self.assertEqual(layer._kind(row), 5)

    def test_valid_replacement_cannot_change_multiplicity(self):
        self.capture["table"][:, self.indices[LAMP][0]] = self.records[self.indices[PORSCHE][0]]
        with self.assertRaisesRegex(ValueError, "instance counts"):
            self.check()

    def test_bad_run_local_identity_and_texture_descriptor(self):
        lamp = self.indices[LAMP][0]
        for word, value, error in ((13, 0, "material handle"), (18, 65, "texture binding")):
            with self.subTest(word=word):
                self.capture["table"] = self.records
                self.capture["table"][:, lamp, word] = value
                with self.assertRaisesRegex(ValueError, error):
                    self.check()

    def test_non_projected_material_bytes_cannot_change(self):
        cooked = layer.PACKAGE / "cooked"
        changed = self.directory / "cooked"
        for source in cooked.rglob("*.rvmat"):
            target = changed / source.relative_to(cooked)
            target.parent.mkdir(parents=True, exist_ok=True)
            copyfile(source, target)
        target = changed / LAMP
        original = target.read_bytes()
        target.write_bytes(original[:-1] + bytes([original[-1] ^ 1]))
        with patch.object(layer, "PACKAGE", self.directory):
            with self.assertRaisesRegex(ValueError, "cooked material inventory changed"):
                self.check()


if __name__ == "__main__":
    unittest.main()
