import unittest
import numpy as np

import precision
import precision_host


def sample():
    current = np.eye(4, dtype="f4")
    current[0,3] = .125
    previous = current.copy()
    previous[1,3] += .002
    inverse = np.linalg.inv(current)
    result = previous @ inverse
    flat = lambda x: x.flatten(order="F").tolist()
    return dict(previous=flat(previous), current=flat(current), inverse=flat(inverse), ordinary=flat(result),
                wide=flat(result), used=flat(result), frame=120, policy="ordinary",
                previousDepthProjection=[-1.00010001, -.010001, -1., 0.])


class PrecisionTests(unittest.TestCase):
    def test_preserves_original_gpu_and_camera_hooks(self):
        path = precision.ROOT/precision_host.UNITS[1][0]
        generated = precision_host.transform(path, path.read_text(encoding="utf8"))
        self.assertIn("glm::inverse(glm::dmat4(candidate.jitteredViewProjection))", generated)
        self.assertIn("committed.jitteredViewProjection * inverseCurrentJitteredViewProjection", generated)
        self.assertIn("s_roomWideProjection ? wide : ordinary", generated)
        self.assertIn("RVX_ROOM_PROJECTION", generated)
        self.assertIn("capture->Expect(", generated)
        with self.assertRaises(ValueError):
            precision_host.transform(path, "changed")

    def test_identity_depth_survives_lateral_translation(self):
        stamp = sample()
        metrics = precision.matrices(stamp, "ordinary", 120)
        for row in metrics.values():
            for values in row.values():
                self.assertEqual(values["points"], 117)
                self.assertLess(values["peakRelative"], 1.e-7)

    def test_transposition_invalid_numbers_and_stale_frames(self):
        stamp = sample()
        for key, wrong in (("policy", "wide"), ("frame", 118), ("current", []), ("wide", [np.nan]*16),
                           ("used", stamp["current"]), ("inverse", np.array(stamp["inverse"]).reshape(4,4).T.ravel())):
            with self.subTest(key=key), self.assertRaises(ValueError):
                precision.matrices(dict(stamp, **{key:wrong}), "ordinary", 120)

    def test_depth_gate_increases_sensitivity_with_distance(self):
        noisy = np.eye(4)
        noisy[2,3] = .00005
        projection = sample()["previousDepthProjection"]
        at_one = precision.depth_error(noisy, np.eye(4), projection, 1.)
        at_five = precision.depth_error(noisy, np.eye(4), projection, 5.)
        self.assertEqual(at_one["overOnePercent"], 0)
        self.assertEqual(at_five["overOnePercent"], at_five["points"])
        self.assertEqual(at_five["peakXYpixels"], 0.)

    def test_shader_tolerance_uses_the_projected_depth(self):
        a, b, c, d = projection = sample()["previousDepthProjection"]
        ndc = lambda z: (b-a*z)/(d-c*z)
        shifted = np.eye(4)
        shifted[2,3] = ndc(1.01005)-ndc(1.)
        result = precision.depth_error(shifted, np.eye(4), projection, 1.)
        self.assertEqual(result["overOnePercent"], result["points"])
        self.assertEqual(result["outsidePlaneTolerance"], 0)


if __name__ == "__main__":
    unittest.main()
