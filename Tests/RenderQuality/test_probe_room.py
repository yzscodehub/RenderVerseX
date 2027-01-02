"""Tests for the G2.1 hardware fixture inputs and reference binary layout."""

import json
from pathlib import Path
import struct
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "ProbeVisibilityValidation"))
import generate_room as room


class ProbeRoomTests(unittest.TestCase):
    def test_accessor_rejects_truncated_or_out_of_bounds_data(self):
        model = {"accessors": [{"bufferView": 0, "count": 1, "componentType": 5126, "type": "VEC3"}],
                 "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 12}]}
        data = room.POSITION.pack(1, 2, 3)
        self.assertEqual(room.read_accessor(model, data, 0, 5126, "VEC3", room.POSITION), [(1, 2, 3)])
        for truncated, index in [(data[:-1], 0), (data, -1)]:
            with self.assertRaises(ValueError):
                room.read_accessor(model, truncated, index, 5126, "VEC3", room.POSITION)

    def test_alpha_mask_and_transmission_are_excluded(self):
        self.assertTrue(room.is_opaque({}))
        self.assertFalse(room.is_opaque({"alphaMode": "MASK"}))
        self.assertFalse(room.is_opaque({"alphaMode": "BLEND"}))
        self.assertFalse(room.is_opaque({"extensions": {"KHR_materials_transmission": {"transmissionFactor": 1}}}))

    def test_table_uses_authored_world_positions(self):
        model = json.loads(room.pinned_input(room.ROOM_ASSETS, room.MODEL))
        data = room.pinned_input(room.ROOM_ASSETS, room.BUFFER)
        mesh = next((vertices, indices) for node, vertices, indices in room.opaque_meshes(model, data)
                    if node == 62)
        vertices, indices = mesh
        self.assertEqual(len(indices), 4980)

        # Intersect the two noted source triangles with the vertical test ray
        # to independently check the baked translation and indexing convention.
        px, pz = 2.57, -1.91
        for triangle, expected_height in ((154, 0.6284850), (1629, 0.5914130)):
            a, b, c = [vertices[i] for i, in indices[3*triangle:3*triangle + 3]]
            bx, bz = b[0] - a[0], b[2] - a[2]
            cx, cz = c[0] - a[0], c[2] - a[2]
            dx, dz = px - a[0], pz - a[2]
            determinant = bx * cz - bz * cx
            u = (dx * cz - dz * cx) / determinant
            v = (bx * dz - bz * dx) / determinant
            self.assertGreater(min(u, v, 1 - u - v), 0)
            height = a[1] + u * (b[1] - a[1]) + v * (c[1] - a[1])
            self.assertAlmostEqual(height, expected_height, places=6)

    def test_replay_binary_layout_and_replacement(self):
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "build/room.bin"
            room.write_fixture(path)
            contents = path.read_bytes()
            room.write_fixture(path)
            self.assertEqual(contents, path.read_bytes())
            self.assertEqual(list(path.parent.iterdir()), [path])

        magic, vertices, cases, samples = room.HEADER.unpack_from(contents)
        self.assertEqual((magic, vertices, cases, samples), (b"G2R1", 386199, 30, 289))
        case_layout = struct.Struct(f"<{3 + samples}f")
        base = room.HEADER.size + vertices * room.POSITION.size
        self.assertEqual(len(contents), base + cases * case_layout.size)

        def get_case(index):
            return case_layout.unpack_from(contents, base + index * case_layout.size)

        for index, plane in enumerate(room.DIVIDERS):
            for lamp_index, lamp in enumerate((1.05, 2.05)):
                row = get_case(2 * index + lamp_index)
                self.assertAlmostEqual(row[0], -1 if plane is None else plane, places=6)
                self.assertAlmostEqual(row[1], lamp, places=6)
                self.assertAlmostEqual(row[2], room.reference.CLEAR_MEAN[lamp], places=7)
        self.assertGreater(min(get_case(0)[3:]), 0)
        self.assertEqual(max(get_case(9)[3:]), 0)

    def test_failed_validation_preserves_existing_fixture(self):
        with tempfile.TemporaryDirectory() as temp:
            directory = Path(temp)
            path = directory / "fixture.bin"
            path.write_bytes(b"original fixture")
            (directory / room.MODEL).write_text("{}", encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "Room asset changed"):
                room.write_fixture(path, directory)
            self.assertEqual(path.read_bytes(), b"original fixture")


if __name__ == "__main__":
    unittest.main()
