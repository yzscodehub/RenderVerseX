"""Offline checks only. No capture, build, temporary file or native tool is needed."""
import sys
import unittest
from types import ModuleType
from unittest.mock import patch

import numpy as np

import stages as s


class ReferenceStages(unittest.TestCase):
    def test_imports_are_local_and_restored(self):
        originals = {k: ModuleType(k) for k in ("compare", "build", "run", "replay")}
        path = sys.path.copy()
        with patch.dict(sys.modules, originals):
            reference, replay, _ = s.dependencies()
            self.assertEqual(s.HERE/"run.py", s.Path(reference.__file__))
            self.assertEqual(s.GI/"Reflections/compare.py", s.Path(replay.finish.compare.__file__))
            self.assertEqual(s.PROOF/"replay.py", s.Path(replay.__file__))
            self.assertEqual(sys.path, path)
            for name in originals:
                self.assertIs(sys.modules[name], originals[name])

    def test_camera_binding(self):
        hero = dict(position=[0., 0., 0.], target=[0., 0., -1.], nearPlane=.01, farPlane=100.,
                    verticalFieldOfViewDegrees=90.)
        rows = []
        for tick in range(120):
            x, y = s.JITTER[tick % 8]
            vp = np.array([[9/16, 0, x/1280, 0], [0, 1, y/720, 0], [0, 0, -100/99.99, -1/99.99], [0, 0, -1, 0]])
            rows.append(s.replay.CAMERA.pack(tick+15, tick, *vp.T.flat, *np.linalg.inv(vp).T.flat,
                                             0, 0, 0, 1000, 2560, 1440, 4, (2603*0x9e3779b9 ^ tick) & 0xffffffff))
        raw = b"".join(rows)
        controls = dict(jitter=s.JITTER[-1], previousJitter=s.JITTER[-2])
        self.assertEqual(s.cameras(raw, 134, hero, controls)["simulationTick"], 119)
        for bad in (raw[:-1], b"".join(rows[:54]+rows[55:]), raw+rows[-1]):
            with self.assertRaises(ValueError):
                s.cameras(bad, 134, hero, controls)
        with self.assertRaises(ValueError):
            s.cameras(raw, 133, hero, controls)
        with self.assertRaises(ValueError):
            s.cameras(raw, 134, {**hero, "verticalFieldOfViewDegrees": 88.}, controls)
        with self.assertRaises(ValueError):
            s.cameras(raw, 134, hero, {**controls, "jitter": [0., 0.]})
        for field in (2, 18, 34, 40, 41):
            row = list(s.replay.CAMERA.unpack(rows[50]))
            row[field] += 1
            with self.assertRaises(ValueError):
                s.cameras(b"".join(rows[:50]+[s.replay.CAMERA.pack(*row)]+rows[51:]), 134, hero, controls)

    def test_grid_and_linear_domain(self):
        depth = np.full((360, 640, 1), .25, dtype=np.float32)
        depth[1, 1] = 1
        post = np.full((360, 640, 4), 2, dtype=np.float16)
        post[3, 10] = (1, 2, 4, 0)
        journal = dict(eye=[1., -2., .5], inverseVP=np.eye(4))
        planes = dict(depth=depth, postSSR=post)
        out = s.arrays(planes, journal, 1/2.4)
        self.assertTrue(all(a.dtype == np.float32 and np.isfinite(a).all() for a in out.values()))
        np.testing.assert_allclose(out["postSSR"][3, 10], [2.4, 4.8, 9.6])
        np.testing.assert_array_equal(out["depth"], depth[:, :, 0])
        self.assertEqual(out["distance"][1, 1], 0.)
        y, x = np.ogrid[:1440, :2560]
        expected = np.sqrt(((x+.5)/1280-2)**2 + (3-(y+.5)/720)**2 + .25**2)[2::4, 2::4]
        expected[1, 1] = 0.
        np.testing.assert_allclose(out["distance"], expected, rtol=1.e-6)
        journal["inverseVP"][3] = 0
        self.assertFalse(s.arrays(planes, journal, 1/2.4)["distance"].any())
        with self.assertRaises(ValueError):
            s.arrays(planes, journal, 1.)
        depth[4, 5] = np.nan
        with self.assertRaises(ValueError):
            s.arrays(planes, journal, 1/2.4)


if __name__ == "__main__":
    unittest.main()
