"""Refuse incorrect coverage, frame identity, native lobe budgets and room for stale control data."""
import unittest

import vulkan_recovery as recovery


class Recovery(unittest.TestCase):
    def test_single_pixel_and_wrong_terminal_coverage(self):
        work = dict(receivers=8017152,diffuseGIRays=122554929,litReflectionRays=49578637,segmentLimit=64)
        anchor = dict(frame=492,width=3840,height=2160,spp=4,count=8,mask=255,rows=2160,pixels=8294400)
        recovery.optical.check_bands(anchor,492,work)
        for delta in (dict(frame=491),dict(mask=127),dict(spp=2),dict(count=7),dict(rows=2159),
                      dict(pixels=8294399),dict(rows=2161),dict(width=1920),dict(extra=True)):
            with self.subTest(delta=delta),self.assertRaises(ValueError):
                recovery.optical.check_bands(dict(anchor,**delta),492,work)

    def test_reject_unexpected_time_window(self):
        for a,b in (("2026-12-31T22:30:00","2026-12-31T22:31:00"),
                    ("2026-12-31T22:31:00Z","2026-12-31T22:30:00Z")):
            with self.assertRaises(ValueError):
                recovery.windows(a,b)

    def test_only_registered_recovery_arms_can_replay_the_high_count_case(self):
        self.assertEqual(len(recovery.RUNS),3)
        for run in recovery.RUNS:
            self.assertIn(run,recovery.optical.RECOVERY_RUNS)
        for unknown in ("gallery56-uhd-spp4-vulkan","vk56c-gorge-repeat3","vk56c-gorge-repeat1-failed"):
            self.assertNotIn(unknown,recovery.optical.RECOVERY_RUNS)


if __name__=="__main__":
    unittest.main()
