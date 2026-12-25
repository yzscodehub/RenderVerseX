"""Synthetic depth and material controls for the CPU projection audit."""

import unittest

import numpy as np

from coverage_projection import ACCEPTED, PANELS, RESOLUTION, SLOT_MASK, check_projection
from coverage_projection import _check_frame, _coordinates, _validate_window


def make_view(jitter=(0., 0.)):
    eye = np.array([-2.4, 1.43, 4.32])
    fwd = np.array([-.1, .73, -.12]) - eye
    fwd /= np.linalg.norm(fwd)
    right = np.cross(fwd, [0., 1., 0.])
    right /= np.linalg.norm(right)
    up = np.cross(right, fwd)
    scale = 1. / np.tan(np.radians(16.))
    near, far = .05, 100.
    linear = np.column_stack((
        right * scale * RESOLUTION[1] / RESOLUTION[0] + fwd * jitter[0],
        up * scale + fwd * jitter[1],
        fwd * far / (far - near),
        fwd,
    ))
    matrix = np.vstack((linear, -eye @ linear + [0., 0., -far * near / (far - near), 0.]))
    return eye, matrix.astype("<f4")


def make_panel(name, matrix, eye, slot_base=10):
    panel = PANELS[name]
    _, ndc = _coordinates(panel)
    direction = np.column_stack((ndc, np.full(len(ndc), .95), np.ones(len(ndc)))) @ np.linalg.inv(matrix.astype(float))
    direction = direction[:, :3] / direction[:, 3, None] - eye
    normal = panel.normal
    height = panel.center[normal]
    points = eye + direction * ((height - eye[normal]) / direction[:, normal])[:, None]
    slots = np.full(len(points), slot_base + 1, dtype="<u4")
    if name == "seam":
        raised = eye + direction * ((.003 - eye[normal]) / direction[:, normal])[:, None]
        joint = (raised[:, 0] >= -2.16) & (raised[:, 0] <= -2.11)
        slots[(points[:, 0] < -2.16) & ~joint] = slot_base + 2
        slots[joint] = slot_base + 3
        points[joint] = raised[joint]
    clip = np.column_stack((points, np.ones(len(points)))) @ matrix
    pixels = np.zeros((len(points), 16), dtype="<f4")
    pixels[:, :3] = points
    pixels[:, 4 + normal] = 1.
    pixels[:, 7] = clip[:, 2] / clip[:, 3]
    pixels[:, 8:11] = [.58, .55, .46]
    pixels[:, 11] = 1.
    delta = np.abs(pixels[:, :3] - np.asarray(panel.center, dtype="<f4"))
    inside = (delta[:, panel.tangents] <= panel.half_extent).all(axis=1)
    inside &= delta[:, normal] <= .004
    pixels[:, 3].view("<u4")[:] = slots | np.where(inside, ACCEPTED | 0x40000000, 0).astype("<u4")
    return pixels


class CoverageTests(unittest.TestCase):
    def test_window_geometry_and_local_material_mapping(self):
        for phase in ((0., 0.), (.0003, -.0006)):
            for name, panel in PANELS.items():
                with self.subTest(panel=name, jitter=phase):
                    eye, matrix = make_view(phase)
                    a = make_panel(name, matrix, eye)
                    b = make_panel(name, matrix, eye, slot_base=137)
                    roles_a, counts_a, _, _, _ = _check_frame(panel, matrix, a)
                    roles_b, counts_b, _, _, _ = _check_frame(panel, matrix, b)
                    self.assertNotEqual(roles_a, roles_b)
                    self.assertEqual(counts_a, counts_b)
                    expected_roles = {key for key, _ in panel.witnesses}
                    if name == "wall":
                        self.assertEqual(counts_a.pop("wall_lamp_mount"), 0)
                    self.assertEqual(set(counts_a), expected_roles)
                    self.assertTrue(all(count > 0 for count in counts_a.values()))

    def test_rejects_wrong_eligibility(self):
        eye, matrix = make_view()
        a = make_panel("wall", matrix, eye)
        flags = a[:, 3].view("<u4")
        i = np.flatnonzero((flags & ACCEPTED) != 0)[0]
        flags[i] ^= np.uint32(ACCEPTED)
        with self.assertRaisesRegex(AssertionError, "eligibility"):
            _check_frame(PANELS["wall"], matrix, a)

    def test_rejects_wrong_depth_for_accepted_receiver(self):
        eye, matrix = make_view()
        a = make_panel("floor", matrix, eye)
        indices = np.flatnonzero((a[:, 3].view("<u4") & ACCEPTED) != 0)
        a[indices[len(indices) // 2], 7] -= .0001
        with self.assertRaisesRegex(AssertionError, "world/depth"):
            _check_frame(PANELS["floor"], matrix, a)

    def test_rejects_seam_material_alias(self):
        eye, matrix = make_view()
        a = make_panel("seam", matrix, eye)
        flags = a[:, 3].view("<u4")
        candidates = np.flatnonzero(((flags & SLOT_MASK) == 13) & ((flags & ACCEPTED) != 0))
        i = candidates[0]
        flags[i] = (int(flags[i]) & ~SLOT_MASK) | 12
        with self.assertRaisesRegex(AssertionError, "deck height"):
            _check_frame(PANELS["seam"], matrix, a)

    def test_rejects_clipped_panel(self):
        _, matrix = make_view(jitter=(-.25, 0.))
        with self.assertRaisesRegex(AssertionError, "clips panel"):
            _validate_window(PANELS["wall"], matrix)

    def test_requires_120_frames(self):
        eye, matrix = make_view()
        a = make_panel("wall", matrix, eye)
        with self.assertRaises(AssertionError):
            check_projection("wall", matrix.reshape(1, 16), a[None, :])
        summary = check_projection("wall", np.broadcast_to(matrix.reshape(1, 16), (120, 16)),
                                   np.broadcast_to(a[None, :], (120, len(a), 16)))
        self.assertEqual(summary["frames"], 120)
        self.assertEqual(summary["view_phase_counts"], [120])
        self.assertEqual(summary["slot_remap_changes"], 0)


if __name__ == "__main__":
    unittest.main()
