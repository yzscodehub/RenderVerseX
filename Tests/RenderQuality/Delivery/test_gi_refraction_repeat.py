"""In-memory controls for the combined opaque-refraction and primary post-process audit."""
from copy import deepcopy
import json
import unittest
from unittest.mock import patch

import numpy as np

import gi_refraction_repeat as audit
import test_gi_post_repeat as base


CAMERA = dict(nearPlane=.07, farPlane=400.)
EXPOSURE = base.packet_data()[1].tobytes().hex()


def constants():
    f, _ = base.packet_data()
    f[10] = 0
    f[16:20] = [1, 1, 0, 0]
    f[20:24] = [400/(.07-400), 28/(.07-400), -1, 0]
    return f


def packets():
    header = "[12:01:02] [RENDER] [info] RVX_MID_"
    ids = " frame=1512 request=1"
    lines = [header+"CONSTANTS"+ids+" data="+constants().tobytes().hex()+" exposure="+EXPOSURE]
    for i, width in enumerate((8, 8, 4, 8, 4, 8, 1)):
        source = (3 if i == 5 else i)+40
        raw = (np.arange(3600, dtype="<u8")+source).tobytes()
        fields = ids+f" stage={i}"
        for first in range(0, 3600, 180):
            lines.append(header+"TILES"+fields+f" first={first} data="+raw[first*8:first*8+1440].hex())
        lines.append(header+"RESULT"+fields+
                     f" bytes={width} plane={audit.digest(bytes([source]))} grid={audit.digest(raw)}")
    return lines


def pair_frame():
    checks = dict.fromkeys(("matchedFrame", "sceneOrder", "originalPlan", "physicalWork", "adaptiveMap",
                            "rawIrradiance", "heldOut", "unchangedIrradiance", "maskCounts",
                            "constants", "exposure", "historyEnabled", "historyLinks", "rgb8"), True)
    names = [*audit.post.PLANES, *dict(audit.post.LAYOUT)]
    return dict(tick=898, checks=checks, planes={k: dict(planeExact=True) for k in names})


class RefractionTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.primary = base.packets()
        cls.middle = packets()
        cls.row, cls.grid = base.decode(cls.primary)
        cls.row["linear"] = {k: dict(plane=k, grid=k) for k in audit.post.PLANES}
        cls.grid.update({k: np.zeros((45, 80, 3), dtype="<i8") for k in audit.post.PLANES})
        combined = "\n".join(cls.primary+cls.middle).encode()
        cls.grid.update(audit.decode(combined, [cls.row], CAMERA)[0])
        cls.rows = base.linked(cls.row)
        for i, row in enumerate(cls.rows):
            row["midConstants"]["jitter"] = list(map(float, row["postConstants"]["jitter"]))
            row["postConstants"]["jitter"] = list(map(float, row["postConstants"]["jitter"]))
            if i:
                for src, dst in zip(audit.WRITES, audit.PREVIOUS, strict=True):
                    row["mid"][dst] = deepcopy(cls.rows[i-1]["mid"][src])
        audit.history(cls.rows)
        cls.counts = np.zeros((45, 80), int)

    def test_full_packet_order_and_refraction_layout(self):
        self.assertEqual([v["bytes"] for v in self.row["mid"].values()], [8, 8, 4, 8, 4, 8, 1])
        self.assertEqual(self.grid[audit.MASK][0, 0], 46)
        self.assertFalse(self.row["reactiveBeforeAfter"]["planeExact"])
        self.assertEqual(self.grid["refractionOutput"][2, 3], 206)
        self.assertTrue(self.row["refractionColorCopy"])
        self.assertTrue(self.row["midConstants"]["historyEnabled"])
        self.assertEqual(len(self.row["midConstants"]["fields"]), 8)
        self.assertEqual(self.row["midConstants"]["jitter"], self.row["postConstants"]["jitter"])

    def test_combined_stream_rejects_wrong_association_offsets_and_digests(self):
        p, m = self.primary, self.middle
        def read(lines):
            audit.decode("\n".join(lines).encode(), [deepcopy(self.row)], CAMERA)
        for bad in (p+m[:-1], p+m[:-21], p+m+m[:1], p[:-1]+m+p[-1:], m+p, p+[m[0], m[2], m[1]]+m[3:],
                    p+[m[0].split(" exposure=")[0]]+m[1:]):
            with self.assertRaises(ValueError):
                read(bad)
        for i, old, new in ((0, "data=", "data=0"), (0, "request=1", "request=2"),
                            (1, "stage=0", "stage=1"), (1, "frame=1512", "frame=1511"),
                            (1, "first=0", "first=180"), (1, "data=28", "data=29"),
                            (0, "exposure=", "exposure=A"), (-1, "stage=6", "stage=5"),
                            (-1, "bytes=1", "bytes=4"), (21, "bytes=8", "bytes=4"), (-1, "grid=", "grid=A")):
            bad = m.copy()
            bad[i] = bad[i].replace(old, new)
            with self.subTest(index=i, field=old), self.assertRaises(ValueError):
                read(p+bad)

    def test_wrong_policy_matrix_camera_or_primary_jitter_are_rejected(self):
        for index in (0, 4, 10, 11, 12, 15, 16, 17, 18, 19, 20, 21, 24, 40):
            f = constants()
            f[index] += .25
            with self.subTest(offset=index), self.assertRaises(ValueError):
                audit.constants(f.tobytes().hex(), EXPOSURE, self.row, CAMERA)
        with self.assertRaises(ValueError):
            audit.constants(constants().tobytes().hex(), EXPOSURE, self.row, dict(CAMERA, nearPlane=.15))
        f = constants()
        f[41] = np.nan
        with self.assertRaises(ValueError):
            audit.constants(f.tobytes().hex(), EXPOSURE, self.row, CAMERA)

    def test_snapshot_must_immediately_precede_river(self):
        passes = ["OpaqueSceneTemporalResolve", "OpaqueSceneColorPyramidBase", "OpaqueSceneColorPyramidMip1",
                  "SceneDepthSnapshotCopy", "RiverSurface"]
        audit.validate_passes(passes)
        for bad in (passes[:-1]+["Water", "RiverSurface"], passes+["RiverSurface"], passes[1:], passes[::-1]):
            with self.assertRaises(ValueError):
                audit.validate_passes(bad)

    def test_committed_exposure_is_not_the_same_frame_candidate(self):
        rows = deepcopy(self.rows)
        changed = base.packet_data()[1]
        changed[2] = np.nextafter(changed[2], np.float32(1))
        new = changed.tobytes().hex()
        rows[0]["postConstants"]["exposure"] = new
        rows[1]["midConstants"]["exposure"] = new
        audit.history(rows)
        self.assertIsNone(rows[0]["producerExposure"]["passed"])
        self.assertTrue(rows[1]["producerExposure"]["passed"])
        self.assertTrue(rows[1]["producerExposure"]["producerXYMatchesCandidateYZ"])
        self.assertFalse(rows[1]["producerExposure"]["sameFrameValuesExact"])
        rows[1]["midConstants"]["exposure"] = EXPOSURE
        audit.history(rows)
        self.assertFalse(rows[1]["producerExposure"]["passed"])
        f = dict(pair_frame(), tick=899)
        audit.enrich(f, rows[1], rows[1], self.grid, self.grid, self.counts, True)
        self.assertFalse(f["checks"]["producerExposureLink"] or f["controlsExact"] or f["passed"])
        for v in (np.nan, np.inf, 0., -1.):
            changed[0] = v
            with self.assertRaises(ValueError):
                audit.constants(constants().tobytes().hex(), changed.tobytes().hex(), self.row, CAMERA)

    def test_distinct_refraction_binding_checks_survive_identical_post(self):
        for key in ("producer", "mask"):
            trial = deepcopy(self.rows)
            if key == "producer":
                e = base.packet_data()[1]
                e[0] = np.nextafter(e[0], np.float32(1))
                trial[0]["midConstants"]["exposure"] = e.tobytes().hex()
            else:
                trial[0]["mid"][audit.MASK]["plane"] = "different"
            audit.history(trial)
            f = pair_frame()
            audit.enrich(f, self.rows[0], trial[0], self.grid, self.grid, self.counts, True)
            self.assertTrue(f["checks"]["exposure"] and f["planes"]["reactiveMask"]["planeExact"])
            self.assertFalse(f["passed"] or f["controlsExact"])
            self.assertNotIn("producerExposureLink", f["checks"])
            self.assertEqual(f["checks"]["refractionMask"], key != "mask")
            self.assertEqual(f["checks"]["refractionExposure"], key != "producer")
            self.assertEqual(f["checks"]["producerExposureCarry"], key != "producer")

    def test_prior_color_and_depth_are_independent_and_first_source_is_not_a_pass(self):
        self.assertEqual([r["midHistory"]["passed"] for r in self.rows], [None, True, True])
        for name in audit.PREVIOUS:
            rows = deepcopy(self.rows)
            rows[1]["mid"][name]["plane"] = "other"
            audit.history(rows)
            self.assertFalse(rows[1]["midHistory"]["checks"][name] or rows[1]["midHistory"]["passed"])
            rows = deepcopy(self.rows)
            rows[2]["mid"][name]["grid"] = "wrong"
            with self.assertRaises(ValueError):
                audit.history(rows)
        rows = deepcopy(self.rows)
        rows[0]["midHistory"]["passed"] = True
        with self.assertRaises(ValueError):
            audit.enrich(pair_frame(), rows[0], rows[0], self.grid, self.grid, self.counts, True)
        rows[1]["frameSequence"] += 1
        with self.assertRaises(ValueError):
            audit.history(rows)

    def test_disabled_read_is_not_an_observed_link_even_when_both_sides_match(self):
        rows = deepcopy(self.rows)
        rows[1]["midConstants"]["historyEnabled"] = False
        audit.history(rows)
        f = dict(pair_frame(), tick=899)
        audit.enrich(f, rows[1], rows[1], self.grid, self.grid, self.counts, True)
        self.assertFalse(f["refractionLinkObserved"] or f["passed"] or f["checks"]["refractionHistoryEnabled"])
        self.assertIsNone(rows[1]["midHistory"]["passed"])
        self.assertFalse(f["checks"]["refractionLinks"])

    def test_linear_passes_stay_separate_from_refraction_and_main_history(self):
        row = self.rows[0]
        for k in ("beforeRiver", "refractionOutput", "taaInput", "taaOutput", "rgb8", "previousColor",
                  "refractionPreviousColor", "raw"):
            f, trial, rhs = pair_frame(), deepcopy(row), deepcopy(self.grid)
            if k in audit.NAMES:
                trial["mid"][k].update(grid="changed", plane="changed")
                rhs[k][0, 0] += 1
            elif k == "rgb8":
                f["checks"]["rgb8"] = False
            else:
                f["checks"]["primary"] = f["planes"][k]["planeExact"] = False
                rhs[k][0, 0] += 1
            audit.enrich(f, row, trial, self.grid, rhs, self.counts, True)
            with self.subTest(changed=k):
                self.assertFalse(f["passed"])
                self.assertEqual(f["eightLinearExact"], k != "raw")
                self.assertEqual(f["firstChangedAfterEight"], k if k in audit.ROUTE else None)
                self.assertNotIn("refractionLinks", f["checks"])
                self.assertEqual(len(f["planes"]), 26)

    def test_different_planes_with_identical_grids_fail_and_intersections_use_real_pixels(self):
        row, trial = self.rows[0], deepcopy(self.rows[0])
        trial["mid"]["beforeRiver"]["plane"] = "different"
        trial["mid"]["refractionOutput"].update(plane="new", grid="new")
        rhs, counts, f = deepcopy(self.grid), self.counts.copy(), pair_frame()
        rhs["refractionOutput"][1, :2] += 1
        rhs["taaInput"][1, 1:3] += 1
        counts[1, 1:3] = [3, 2]
        f["planes"]["taaInput"]["planeExact"] = False
        f["checks"]["rgb8"] = False
        audit.enrich(f, row, trial, self.grid, rhs, counts, True)
        self.assertEqual(f["firstChangedAfterEight"], "beforeRiver")
        self.assertFalse(f["passed"])
        self.assertEqual(f["planes"]["beforeRiver"]["changedTiles"], 0)
        info = f["planes"]["refractionOutput"]
        self.assertEqual(info["overlap"]["taaInput"], dict(both=1, sourceOnly=1, targetOnly=1))
        self.assertEqual(info["differentDisplayPixelsInChangedTiles"], 3)
        self.assertEqual(info["firstTilesXY"], [[0, 1], [1, 1]])
        trial["mid"]["beforeRiver"] = dict(row["post"]["taaInput"], grid="mismatch")
        with self.assertRaises(ValueError):
            audit.validate_digests([dict(frames=[trial])])

    def test_conditioned_summary_keeps_incoming_history_separate_from_current_taps(self):
        frames = []
        for changed in ("beforeRiver", "refractionOutput", "refractionPreviousColor", "raw"):
            row, trial, f = self.rows[0], deepcopy(self.rows[0]), pair_frame()
            f["planes"]["taaInput"]["planeExact"] = False
            f["checks"]["taaInputs"] = False
            if changed == "raw":
                f["planes"]["raw"]["planeExact"] = False
            else:
                trial["mid"][changed]["plane"] = "different"
            audit.enrich(f, row, trial, self.grid, self.grid, self.counts, True)
            frames.append(f)
        summary = audit.summarize(frames)
        self.assertEqual(summary["eightLinearExact"], 3)
        self.assertEqual(summary["changedTaaInputWithEightExact"],
                         dict(count=3, matchedControls=3, changedBeforeRiver=1,
                              changedPresentationMask=0, changedRefractionMask=0,
                              changedRefractionOutput=1, changedPriorColor=1, bothUpstreamTapsExact=1))

    def test_six_launch_summary_keeps_all_pair_frames_and_terminal_failures(self):
        def read(_, i, *args):
            return dict(run=i, studySha256=i, launchSha256=i, frames=self.rows), [], []
        def compare(a, b):
            ok = (a[0]["run"], b[0]["run"]) != (5, 6)
            frames = []
            for row in self.rows:
                f = dict(pair_frame(), tick=row["tick"])
                f["checks"]["rgb8"] = ok
                audit.enrich(f, row, row, self.grid, self.grid, self.counts, True)
                frames.append(f)
            return dict(passed=ok, frames=frames)
        result = dict(prefix="example", count=6, comparisons=[])
        with patch.object(audit, "checked_bytes", return_value=b"{}"), \
             patch.object(audit.post.capture.first, "product", return_value=dict(archiveSha256="a", executableSha256="b")), \
             patch.object(audit, "read", side_effect=read), patch.object(audit, "compare", side_effect=compare):
            audit.collect(result)
        self.assertTrue(result["evidenceComplete"])
        self.assertFalse(result["passed"])
        self.assertEqual((len(result["comparisons"]), result["pairFrames"]), (15, 45))
        for k in ("postHistory", "midHistory"):
            self.assertEqual((result[k]["observedLinks"], result[k]["outsideWindow"]), (12, 6))
        self.assertEqual(result["producerExposure"]["observedLinks"], 12)
        self.assertEqual(result["producerExposure"]["outsideWindow"], 6)
        self.assertEqual(result["reactiveBeforeAfterChangedFrames"], 18)
        self.assertEqual(result["firstChangedAfterEight"]["rgb8"], 3)
        self.assertEqual(result["failedChecks"]["rgb8"], 3)
        json.dumps(result, allow_nan=False)


if __name__ == "__main__":
    unittest.main()
