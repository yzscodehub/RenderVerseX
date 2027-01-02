"""In-memory controls for the private camera-cut depth audit."""
from copy import deepcopy
from pathlib import Path
import unittest
from unittest.mock import patch

import numpy as np

import gi_cut_depth as cut


def camera(dx, jitter=(.25, -.125), dz=0.):
    projection = np.array([[9/16, 0, 0, 0], [0, 1, 0, 0], [0, 0, -10/9, -10/9], [0, 0, -1, 0.]])
    view = np.eye(4)
    view[0, 3] = -dx
    view[2, 3] = -dz
    plain = projection @ view
    projection[0, 2] = jitter[0]/1280
    projection[1, 2] = jitter[1]/720
    vp = projection @ view
    return np.concatenate(([dx, 0, dz, 0, 0, -1], plain.T.ravel(), vp.T.ravel(),
                           np.linalg.inv(vp).T.ravel(), [-10/9, -10/9, -1, 0])).astype("<f4")


class BindingTests(unittest.TestCase):
    def setUp(self):
        self.rows = []
        self.lines = []
        prefix = "[11:01:58] [RENDER] [info] RVX_CUT_"
        for i, t in enumerate(cut.TICKS):
            row = dict(tick=t, requestId=i+1, frameSequence=700+i, jitterX=.25, jitterY=-.125,
                       cameraCutProbe="offset-v1")
            self.rows.append(row)
            key = f" frame={700+i} request={i+1} tick={t}"
            self.lines.append(prefix+"VIEW"+key+" data="+camera(cut.offset(t, "offset-v1")[0]).tobytes().hex())
            if t in cut.GRIDS:
                self.lines.append(prefix+"GRID"+key+" depth="+"a"*64+" age="+"b"*64)

    def test_records_require_full_identity_and_strict_size_order_and_case(self):
        def read(lines):
            return cut.packets("\n".join(lines).encode(), self.rows)
        views, grids = read(self.lines)
        self.assertEqual((len(views), len(grids), len(views[108])), (16, 9, 232))
        self.assertEqual(grids[110]["age"], "b"*64)
        g = self.lines[4]
        for bad in (g.replace("703", "702"), g.replace("request=4", "request=2"),
                    g.replace("108", "109"), g[:-1], g[:-1]+"A", g+"0", g.replace("GRID", "OTHER")):
            with self.subTest(line=bad), self.assertRaises(ValueError):
                read(self.lines[:4]+[bad]+self.lines[5:])
        for lines in (self.lines[::-1], self.lines[1:], self.lines+[g], self.lines[:4]+self.lines[5:]):
            with self.assertRaises(ValueError):
                read(lines)
        reversed_pair = self.lines.copy()
        reversed_pair[3], reversed_pair[4] = reversed_pair[4], reversed_pair[3]
        with self.assertRaisesRegex(ValueError, "precedes the matching view"):
            read(reversed_pair)

    def test_offset_jitter_inverse_and_projection_are_independent(self):
        bookmark = dict(position=[0, 0, 0], target=[0, 0, -1], verticalFieldOfViewDegrees=90,
                        nearPlane=1, farPlane=10)
        schedule = [0]*4+[.375, .375, .37890625]+[.3828125]*3+[0]*6
        for row, delta in zip(self.rows, schedule, strict=True):
            self.assertEqual(cut.pose(camera(delta).tobytes(), row, bookmark)["eye"][0], delta)
        for index in (0, 4, 6, 22, 38, 54):
            bad = camera(.375)
            bad[index] += .125
            with self.subTest(index=index), self.assertRaises(ValueError):
                cut.pose(bad.tobytes(), self.rows[4], bookmark)
        with self.assertRaises(ValueError):
            cut.pose(camera(.375, (0., 0.)).tobytes(), self.rows[4], bookmark)
        with self.assertRaises(ValueError):
            cut.pose(camera(.375).tobytes(), self.rows[6], bookmark)

    def test_cut_masks_epoch_and_revisions_are_bound_to_window(self):
        receipt = dict(captureSceneRuntimeId=1, captureCameraEntityPacked=2, captureSceneRevision=9,
                       captureSurfaceGeneration=3, captureConfigurationRevision=4)
        report = dict(presentedFrameSequence=715, visualContractReceipt=receipt,
                      renderDiagnostics=dict(activeCameraCutRevision=8, temporalEpoch=5, temporalResetCount=4))
        for row in self.rows:
            t, seq = row["tick"], row["frameSequence"]
            reset = t in (109, 115)
            row.update(cameraCutRevision=6+(t >= 109)+(t >= 115), cameraCutProbe="offset-v1", cameraIdentity=2,
                       sceneRuntimeId=1, surfaceGeneration=3, configurationRevision=4,
                       temporalEpoch=3+(t >= 109)+(t >= 115),
                       image="hero.ppm" if t == 120 else f"hero-frame-{t}.ppm", imageSha256="1"*64,
                       sourceSceneRevision=9, executedObjectIdHash=99, opaqueDraws=1, visibleObjects=1,
                       sceneGISamplingFlags=577, sceneGIAdaptiveMode="reuse", sceneGIRequest="diffuse", sceneGISamples=1,
                       taaExecuted=True, aoExecuted=True, aoConsumed=True, iblExecuted=True, fallbackUsed=False,
                       historyCommitted=True, historySampled=not reset, historyResetReasons=816 if reset else 0,
                       stationaryRasterCoverage=False, diffuseGI=dict(historyCommitted=True, historySampled=not reset),
                       sceneGI=dict(sampling=dict(adaptive=dict(sourceFrame=0 if reset else seq-1))))
        def verify(rows):
            cut.validate_rows(rows, report, dict(imageSha256="1"*64), "hero", Path("."))
        with patch.object(cut.scene, "image_bytes"):
            verify(self.rows)
            with patch.dict(report["renderDiagnostics"], temporalResetCount=0), self.assertRaises(ValueError):
                verify(self.rows)
            for i, key, value in ((4, "historyResetReasons", 0), (5, "historySampled", False),
                                  (10, "cameraCutRevision", 7), (1, "temporalEpoch", 4),
                                  (4, "temporalEpoch", 3), (10, "temporalEpoch", 4), (4, "historyResetReasons", 544),
                                  (4, "sourceSceneRevision", 8), (4, "sceneGISurfaceMode", "reuse"),
                                  (10, "sceneGIRadianceMode", "reuse"),
                                  (1, "image", "hero.ppm"), (15, "imageSha256", "f"*64)):
                rows = deepcopy(self.rows)
                rows[i][key] = value
                with self.subTest(key=key), self.assertRaises(ValueError):
                    verify(rows)

    def test_lateral_motion_requires_both_coordinates_and_correct_epoch(self):
        bookmark = dict(position=[0, 0, 0], target=[0, 0, -1], verticalFieldOfViewDegrees=90,
                        nearPlane=1, farPlane=10)
        for row in self.rows:
            tick = row["tick"]
            row["cameraCutProbe"] = "offset-v2"
            x = -.25 if 109 <= tick < 115 else 0.
            z = 0. if not x else -.25 if tick <= 110 else -.2578125 if tick == 111 else -.265625
            actual = cut.pose(camera(x, dz=z).tobytes(), row, bookmark)
            self.assertEqual(actual["eye"], [x, 0., z])
            if x:
                with self.assertRaises(ValueError):
                    cut.pose(camera(x).tobytes(), row, bookmark)

    def test_dedicated_reader_must_accept_identical_pinned_study_and_rows(self):
        root, study = Path("memory"), dict(runId="memory")
        with patch.object(cut.audit.temporal, "read_gi_camera_cuts") as read:
            read.return_value = deepcopy(study), deepcopy(self.rows)
            cut.check_window_reader(root, study, self.rows)
            read.assert_called_once_with(root, "adaptive-reuse")
            for evidence in ((dict(runId="wrong"), self.rows), (study, self.rows[:-1])):
                read.return_value = evidence
                with self.assertRaises(ValueError):
                    cut.check_window_reader(root, study, self.rows)
            read.side_effect = ValueError("cut rejected")
            with self.assertRaisesRegex(ValueError, "cut rejected"):
                cut.check_window_reader(root, study, self.rows)


class GeometryTests(unittest.TestCase):
    def setUp(self):
        self.z = np.full((7, 12), .75)
        self.age = np.ones_like(self.z)
        self.matrix = np.eye(4)
        self.proj = np.array([-1., -.1, -1., 0.])
        self.target = dict(vp=self.matrix, jitter=np.zeros(2), projection=self.proj)
        self.poses = dict.fromkeys((109, 110, 111), self.target)

    def test_malformed_d32_and_half_counts(self):
        for kind, dtype, value, bad in (("age", "<f2", 2., (0, 1.5, 257, np.inf, np.nan)),
                                       ("depth", "<f4", .5, (-.1, 1.01, np.inf, np.nan))):
            data = np.full((3, 4), value, dtype=dtype)
            np.testing.assert_equal(cut.plane(data.tobytes(), kind, data.shape), data)
            for blob in (data.tobytes()[:-1], data.tobytes()+bytes(4)):
                with self.assertRaises(ValueError):
                    cut.plane(blob, kind, data.shape)
            for v in bad:
                data.flat[0] = v
                with self.assertRaises(ValueError):
                    cut.plane(data.tobytes(), kind, data.shape)

    def test_four_nearer_surface_samples_required(self):
        d = np.full((3, 3), .5)
        coord = np.array([.5])
        expected = np.array([1.])
        def classify():
            return [bool(a[0]) for a in cut.footprint(d, coord, coord, expected)]
        self.assertEqual(classify(), [True, True, False])
        for value in (1., .995, 1.2, 0):
            d[1, 1] = value
            self.assertEqual(classify(), [value != 0, False, False])
        d.fill(.995)
        self.assertEqual(classify(), [True, False, True])
        coord[0] = -.01
        self.assertEqual(classify(), [False, False, False])

    def test_previous_jitter_is_removed_once_only_on_history_grid(self):
        d = np.full_like(self.z, .4)
        d[2:4, 4:6] = .2
        m = np.eye(4)
        m[0, 3], m[1, 3] = .5/12, -.5/7
        for jitter in ((-.4, 0.), (0., .4)):
            result = cut.project(self.z, 0, m, dict(self.target, jitter=jitter), d)
            self.assertTrue(result["rawHidden"][2, 4])
            self.assertFalse(result["historyHidden"][2, 4] or result["conservative"][2, 4])
        self.assertTrue(cut.project(self.z, 0, m, self.target, d)["conservative"][2, 4])

    def test_entries_clear_depth_invalid_projection_and_fast_motion_are_not_witnesses(self):
        m = np.eye(4)
        m[0, 3] = 10/12
        self.z[1, 1] = 1.
        d = np.full_like(self.z, .2)
        result = cut.project(self.z, 0, m, self.target, d)
        self.assertEqual(result["enteredFrame"].sum(), 35)
        self.assertEqual(result["invalidProjection"].sum(), 1)
        self.assertGreater(result["rawHidden"].sum(), 0)
        self.assertFalse(result["conservative"].any())
        m[3, 3] = -1.
        result = cut.project(self.z, 0, m, self.target, d)
        self.assertTrue(result["invalidProjection"].all())
        self.assertFalse(result["enteredFrame"].any())

    def test_projected_depth_uses_previous_projection_and_receiver_not_current_z(self):
        m = np.eye(4)
        m[2, 3] = -.25
        target = dict(self.target, projection=np.array([-1., -.15, -1., 0.]))
        result = cut.project(self.z, 0, m, target, np.full_like(self.z, .3))
        self.assertTrue(result["visible"][2, 3])
        self.assertFalse(result["rawHidden"].any())

    def test_temporal_intersection_and_stale_history_are_counted_separately(self):
        near = self.z.copy()
        near[:, :6] = .5
        self.age[2, 2] = 2
        self.age[3, 9] = 3
        def observe(older, strip):
            return cut.movement((self.z, self.age), near, older, self.poses, 111, strip)
        result = observe(self.z, 2)
        self.assertEqual(result, observe(self.z, 8))
        self.assertGreater(result["conservative"], 0)
        self.assertEqual(result["conservativeReused"], 1)
        self.assertEqual(result["visibleReused"], 1)
        self.assertEqual(result["firstSuspect"], dict(x=2, y=2, age=2))
        self.assertEqual(result["bothPreviousHidden"], 0)
        self.assertEqual(observe(near, 3)["bothPreviousReused"], 1)

    def test_cut_visibility_has_no_four_pixel_motion_limit_and_excludes_entries(self):
        old = np.eye(4)
        old[0, 3] = 10/12
        poses = {108: dict(self.target, vp=old), 109: self.target}
        self.age[2, 2] = 2
        self.age[2, 11] = 2
        stats = cut.movement((self.z, self.age), self.z*.5, None, poses, 109)
        self.assertEqual(stats["enteredFrame"], 35)
        self.assertGreater(stats["confirmedHidden"], 0)
        self.assertEqual(stats["confirmedHiddenReused"], 1)
        self.assertNotIn("conservative", stats)

    def test_float_boundary_rejects_a_double_only_witness(self):
        depth = np.full_like(self.z, .2)
        depth[:, 6:] = .4
        m = np.eye(4)
        m[0, 3] = -1e-9
        inputs = [(m.astype(dt), self.target, depth.astype(dt)) for dt in (np.float64, np.float32)]
        flags = cut.classify(self.z, 0, inputs)
        self.assertTrue(flags["rawHidden"][2, 5])
        self.assertFalse(flags["confirmedHidden"][2, 5] or flags["conservative"][2, 5])

    def measurements(self):
        frames = {t: dict(reused=int(age > 1), receiverReused=int(age > 1), maximumAge=age)
                  for t, age in zip(cut.GRIDS, (106, 1, 2, 3, 4, 5, 6, 1, 2), strict=True)}
        moves = {t: dict(conservative=1, conservativeReused=0, visibleReused=1) for t in cut.MOVES}
        return frames, moves

    def test_age_cannot_jump_or_hide_later_failures(self):
        frames, moves = self.measurements()
        self.assertTrue(all(cut.evaluate(frames, moves).values()))
        self.assertEqual([frames[t]["maximumAgeLimit"] for t in range(109, 117)], [1, 2, 3, 4, 5, 6, 1, 2])
        frames[111]["maximumAge"] = 256
        frames[112]["maximumAge"] = 9
        frames[114]["maximumAge"] = 7
        frames[115]["maximumAge"] = 2
        checks = cut.evaluate(frames, moves)
        self.assertEqual([t for t in range(109, 117) if not checks[f"ageBound{t}"]], [111, 112, 114, 115])
        self.assertFalse(checks["reset115"])
        self.assertEqual(frames[111]["maximumAge"], 256)
        self.assertEqual(frames[112]["maximumAgeLimit"], 4)

    def test_actual_maximum_may_drop_and_bounds_the_following_frame(self):
        frames, moves = self.measurements()
        frames[112]["maximumAge"] = 2
        frames[113]["maximumAge"] = 3
        frames[114]["maximumAge"] = 4
        self.assertTrue(all(cut.evaluate(frames, moves).values()))
        frames[113]["maximumAge"] = 4
        checks = cut.evaluate(frames, moves)
        self.assertFalse(checks["ageBound113"])
        self.assertEqual(frames[113]["maximumAgeLimit"], 3)
        self.assertTrue(checks["ageBound114"])

    def test_empty_observation_is_never_a_success(self):
        frames, moves = self.measurements()
        self.assertTrue(all(cut.evaluate(frames, moves).values()))
        frames[109]["reused"] = 1
        frames[110]["maximumAge"] = 3
        frames[116]["receiverReused"] = 0
        moves[111]["conservative"] = 0
        moves[112]["conservativeReused"] = 1
        checks = cut.evaluate(frames, moves)
        self.assertIsNone(checks["oldHistoryRejected111"])
        for key in ("reset109", "recovered110", "recovered116", "exposureObserved111", "oldHistoryRejected112"):
            self.assertFalse(checks[key])


if __name__ == "__main__":
    unittest.main()
