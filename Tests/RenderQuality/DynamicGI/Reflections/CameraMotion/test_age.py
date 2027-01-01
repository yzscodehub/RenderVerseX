from copy import deepcopy
import unittest

import numpy as np

import ages


def controls():
    identity = dict(frameSequence=151, sceneRevision=3, surfaceGeneration=1, configurationRevision=3)
    view = dict(role="main", sceneRuntimeId=1, cameraEntityPacked=1, subViewIndex=0)
    pp = dict(presentedFrameAligned=True, mainView=True, frameFeatureSequence=151, receiptFrameSequence=151,
              lastPresentedFrameSequence=151, currentJitterPixels=[-.4375, .388889],
              previousJitterPixels=[.375, .0555556], exposureStateContentHash=6382)
    report = dict(presentedFrameSequence=151, renderDiagnostics=dict(postProcessActualExecution=pp),
                  visualContractReceipt=dict(deterministicSeed=2603, captureTick=120, captureCarryingFrameSequence=151,
                                            renderExecutionReceipt=dict(frameIdentity=identity, viewIdentity=view)))
    stamp = dict(schema="RVX.RoomAge.Capture.v1", backend="dx12", frame=151, tick=119, seed=2603, mode="CameraMotion",
                 width=2560, height=1440, rowBytes=10240, bytes=14745600, format="RG16_FLOAT", request=7,
                 historySampled=True, historyCommitted=True, presented=True, completed=True, domain="graphics",
                 graph=1, recordingGeneration=2, completion=8, writeIndex=0, committedIndex=0, **identity, **view,
                 exposureStateContentHash=751, producerExposureHash=751,
                 presentationExposureHash=pp["exposureStateContentHash"],
                 **{k:pp[k] for k in ("currentJitterPixels","previousJitterPixels")})
    return stamp, report


class AgeTests(unittest.TestCase):
    def test_uncovered_samples_do_not_count_as_history_failures(self):
        age = np.array([1, 1, 4, 8, 8, 1], np.float32)
        cover = np.array([0, 1, 1, 1, 1, .5], np.float32)
        r = ages.distribution(age, cover, 8)
        self.assertEqual((r["full"], r["partial"], r["atOne"]), (4, 2, 1))
        self.assertEqual((r["overOne"], r["atLeastFour"], r["atLeastEight"], r["overEight"]), (3, 3, 2, 0))
        self.assertEqual(sum(r["histogram"].values()), 4)

    def test_invalid_samples_are_rejected_before_masking(self):
        for bad in (np.nan, np.inf, -1., 0., 9.):
            with self.assertRaises(ValueError):
                ages.distribution(np.array([4, bad]), np.array([1., 0.]), 8)
        for value in (np.nan, np.inf, -.5, 2., 0.):
            with self.assertRaises(ValueError):
                ages.distribution(np.array([8]), np.array([value]), 8)

    def test_fractional_age_is_not_rounded_in_the_histogram(self):
        r = ages.distribution(np.array([1., 4.5, 8., 16.5, 32.]), np.ones(5), 32)
        self.assertEqual(r["overEight"], 2)
        self.assertEqual(r["histogram"]["4.5"], 1)

    def test_only_presented_committed_view_is_eligible(self):
        stamp, report = controls()
        ages.check_stamp(stamp, report, "move", "dx12", 120)
        for key, bad in (("frame", 150), ("request", 0), ("graph", 0), ("recordingGeneration", 0),
                         ("seed", 2609), ("role", "other"), ("mode", "StaticGrid"), ("committedIndex", 1),
                         ("completion", 0), ("domain", "copy"), ("completed", False), ("tick", 120),
                         ("sceneRevision", 4), ("historyCommitted", False), ("presented", False),
                         ("producerExposureHash", 6382), ("presentationExposureHash", 751),
                         ("historySampled", False), ("exposureStateContentHash", 1), ("surfaceGeneration", 2),
                         ("currentJitterPixels", [0., 0.]), ("previousJitterPixels", [0., 0.])):
            with self.subTest(key=key), self.assertRaises(ValueError):
                ages.check_stamp(dict(stamp, **{key:bad}), report, "move", "dx12", 120)

    def test_pp_from_a_nearby_frame_cannot_supply_jitter(self):
        stamp, report = controls()
        stale = deepcopy(report)
        stale["renderDiagnostics"]["postProcessActualExecution"]["frameFeatureSequence"] -= 1
        with self.assertRaises(ValueError):
            ages.check_stamp(stamp, stale, "move", "dx12", 120)


if __name__ == "__main__":
    unittest.main()
