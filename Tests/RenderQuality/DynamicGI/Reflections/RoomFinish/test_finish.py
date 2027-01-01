from pathlib import Path
import tempfile
import unittest

import numpy as np

import light_host
import study_finish as probe


class FinishTests(unittest.TestCase):
    def test_local_visibility_must_be_presented_in_the_requested_frame(self):
        volume = dict(requested=True, inputsReady=True, executedFrame=51, presentedFrame=51)
        probe.check_local(dict(localIrradiance=volume), 51, True)
        for field in volume:
            with self.assertRaises(ValueError):
                probe.check_local(dict(localIrradiance=dict(volume, **{field:0})), 51, True)
        with self.assertRaises(ValueError):
            probe.check_local(dict(localIrradiance=volume), 51, False)
        probe.check_local({}, 51, False)

    def test_fixed_regions_are_disjoint_and_have_real_variation(self):
        checked = np.zeros((1440,2560), bool)
        rgb = np.full((1440,2560,3), 120, np.uint8)
        for x, y, r, b in probe.ROIS.values():
            self.assertEqual(checked[y:b,x:r].shape, (b-y,r-x))
            self.assertFalse(checked[y:b,x:r].any())
            checked[y:b,x:r] = True
        roi = probe.ROIS["floor"]
        rgb[roi[1]:roi[3],roi[0]:roi[2]:2] = 180
        result = probe.scores(rgb)
        self.assertAlmostEqual(result["floor"]["mean"],150.,places=3)
        self.assertAlmostEqual(result["floor"]["std"],30.,places=3)
        self.assertAlmostEqual(result["mirror"]["std"],0.,places=3)

    def test_historical_global_arm_can_still_be_isolated(self):
        sample = probe.ROOT/"Samples/RenderVerseSamples/Scenes/AuthoredLivingRoomSample.cpp"
        controlled = light_host.transform(sample, sample.read_text(encoding="utf-8-sig"))
        self.assertEqual(controlled.count("s_roomLocalSpecular && m_roomGI"), 1)
        self.assertIn("m_roomGISsr || context.options.roomGILayers", controlled)
        self.assertIn("context.options.roomGIView == RenderDiffuseGIDiagnosticView::Beauty", controlled)
        self.assertIn("style.localIrradiance && !m_roomGI", controlled)
        self.assertIn("environment.hasLocalIrradiance", controlled)

    def test_control_uses_the_same_motion_mode_switch(self):
        owner = probe.ROOT/"Source/Runtime/Render/Private/Features/DiffuseGIHistory.cpp"
        controlled = light_host.transform(owner, owner.read_text(encoding="utf-8-sig"))
        self.assertIn("s_roomWideProjection ? wide : ordinary", controlled)
        self.assertIn("glm::inverse(glm::dmat4(candidate.jitteredViewProjection))", controlled)

    def test_small_or_non_rgb_files_are_rejected(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp)/"image.ppm"
            path.write_bytes(probe.HEADER+bytes(10))
            with self.assertRaises(ValueError):
                probe.pixels(path)


if __name__ == "__main__":
    unittest.main()
