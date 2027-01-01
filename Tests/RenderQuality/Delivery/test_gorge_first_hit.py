"""Small synthetic first-hit windows. No engine artifacts or GPU are required."""
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import gorge_first_hit as check
from gorge_first_hit import CONTROL, VERIFY, TRACE
from test_gorge_sampling import rgb, window


def synthetic(arm):
    state = window("both")
    state["run"] = arm
    for row in state["frames"]:
        mask = check.FLAGS[arm]
        row.update(sceneGISamplingFlags=mask, sourceSceneRevision=36, transparentOrderHash=789, drawPlanHash=mask)
        stats, gi = row["sceneGI"], row["diffuseGI"]
        p = stats["sampling"]
        p.update(flags=mask, tracedReceivers=300, sharedReceivers=120, maskCandidates=0,
                 fastMaskCandidates=0, ignoredMaskCandidates=0)
        stats.update(receivers=420, lightEvaluations=220, shadowRays=200, shadowVisible=50)
        removed = 100 if arm == TRACE else 0
        gi.update(rays=500-removed, hits=410-removed)
        if arm != CONTROL:
            gi["transmissionSegments"] = 0
            p["screen"] = dict(attempted=300, hardwareFirst=300-removed, proposed=100, reused=removed,
                               matched=99 if arm == VERIFY else 0, differentMaterial=1 if arm == VERIFY else 0,
                               differentPosition=0, differentNormal=0, differentTransport=0,
                               eligibleSlots=456, sceneBlocked=0)
    return state


class FirstHitTests(unittest.TestCase):
    def setUp(self):
        self.runs = {arm: synthetic(arm) for arm in check.FLAGS}

    def report(self, success=False, read=rgb):
        def capture(run, api, arm, ledger, context):
            self.assertEqual(run, f"screen52-window-{arm}-vulkan")
            state = self.runs[arm]
            check.validate_frames(state["frames"], arm)
            return state

        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "report.json"
            args = ["audit", "--prefix", "screen52", "--backend", "vulkan", "--output", str(path)]
            with patch("sys.argv", args), patch.object(check, "checked_bytes", return_value=b"{}"), \
                    patch.object(check, "product", return_value={}), patch.object(check, "capture", capture), \
                    patch.object(check.audit, "read_rgb", read):
                if success:
                    check.main()
                else:
                    with self.assertRaises(SystemExit) as caught:
                        check.main()
                    self.assertEqual(caught.exception.code, 1)
            result = json.loads(path.read_text(encoding="utf8"))
            self.assertIs(result["passed"], success)
            self.assertFalse(result["visualApproval"] or result["performanceQualification"])
            return result

    def test_exact_boundary_and_physical_work(self):
        result = self.report(True)
        self.assertTrue(result["evidenceComplete"] and result["sameWork"] and result["reproducible"])
        self.assertEqual(result["limits"]["traceRGB8"], check.audit.LIMITS)
        for frame in result["comparisons"][VERIFY]["frames"]:
            self.assertEqual(frame["outcomeFractions"]["matched"], .99)
            self.assertEqual(frame["outcomeFractions"]["differentMaterial"], .01)
            self.assertTrue(frame["checks"]["transportExact"] and frame["checks"]["rgb8Exact"])
        for frame in result["comparisons"][TRACE]["frames"]:
            self.assertIsNone(frame["hardware"]["transmissionSegments"])
            self.assertEqual(frame["trial"]["transmissionSegments"], 0)
            self.assertEqual(frame["trial"]["hardwareFirst"], 200)
            self.assertEqual(frame["delta"]["logicalRays"], 0)
            self.assertEqual(frame["delta"]["physicalRays"], -100)

    def test_no_window_average_or_double_counting(self):
        rows = self.runs[VERIFY]["frames"]
        for row in rows:
            row["sceneGI"]["sampling"]["screen"].update(matched=100, differentMaterial=0)
        screen = rows[1]["sceneGI"]["sampling"]["screen"]
        screen.update(matched=98, differentNormal=1, differentTransport=1)
        result = self.report()
        self.assertTrue(result["evidenceComplete"] and result["reproducible"])
        self.assertFalse(result["qualityPassed"])
        self.assertEqual([f["passed"] for f in result["comparisons"][VERIFY]["frames"]], [True, False, True])
        screen.update(differentPosition=1)
        result = self.report()
        self.assertFalse(result["evidenceComplete"])
        self.assertTrue(result["errors"])
        self.assertIn(TRACE, result["comparisons"])

    def test_blocked_scene_is_valid_fallback_but_cannot_pass(self):
        for arm in (VERIFY, TRACE):
            row = self.runs[arm]["frames"][0]
            row["sceneGI"]["sampling"]["screen"].update(eligibleSlots=0, sceneBlocked=1, proposed=0,
                reused=0, matched=0, differentMaterial=0, hardwareFirst=300)
            row["diffuseGI"].update(rays=500, hits=410)
        result = self.report()
        self.assertTrue(result["evidenceComplete"])
        frame = result["comparisons"][VERIFY]["frames"][0]
        self.assertIsNone(frame["outcomeFractions"]["matched"])
        self.assertFalse(frame["checks"]["agreement"])
        self.assertFalse(result["comparisons"][TRACE]["frames"][0]["checks"]["firstRaysSaved"])

    def test_independent_reproduction_and_rgb8_limits(self):
        def altered(state, row):
            image = rgb(state, row)
            if state["run"] == VERIFY:
                image[0, 0, 0] += 1
            if state["run"] == TRACE:
                image[:, :, 0] += 2
            return image

        self.runs[VERIFY]["frames"][1]["sceneGI"]["lightEvaluations"] -= 1
        result = self.report(read=altered)
        self.assertTrue(result["evidenceComplete"] and result["sameWork"])
        self.assertFalse(result["reproducible"])
        frames = result["comparisons"][VERIFY]["frames"]
        self.assertTrue(frames[0]["checks"]["transportExact"])
        self.assertFalse(frames[0]["checks"]["rgb8Exact"])
        self.assertEqual(frames[1]["counterDifferences"], ["lightEvaluations"])
        error = result["comparisons"][TRACE]["frames"][0]["error"]
        self.assertTrue(error["gates"]["mae"])
        self.assertFalse(error["gates"]["maxBias"])

    def test_count_drift_does_not_erase_independent_quality(self):
        self.runs[VERIFY]["frames"][1]["sceneGI"]["lightEvaluations"] -= 1
        result = self.report()
        self.assertTrue(result["qualityPassed"])
        self.assertFalse(result["reproducible"])

    def test_reuse_must_lower_total_hardware_work(self):
        row = self.runs[TRACE]["frames"][2]
        row["sceneGI"].update(shadowRays=300)
        row["diffuseGI"].update(rays=500, hits=410, transmissionSegments=100)
        result = self.report()
        self.assertTrue(result["evidenceComplete"])
        gates = result["comparisons"][TRACE]["frames"][2]["checks"]
        self.assertTrue(gates["firstRaysSaved"])
        self.assertFalse(gates["fewerPhysicalRays"])

    def test_no_cross_workload_conclusion(self):
        trace = self.runs[TRACE]
        row = trace["frames"][0]
        p = row["sceneGI"]["sampling"]
        for obj, changes in ((trace, dict(profileHash=123)), (trace, dict(sourceCommit="f"*40)),
                             (row, dict(opaqueDraws=302)), (row, dict(jitterX=.25)),
                             (row, dict(executedObjectIdHash=72)), (row, dict(transparentOrderHash=122)),
                             (row, dict(sourceSceneRevision=37)),
                             (p["screen"], dict(eligibleSlots=455)),
                             (p["screen"], dict(reused=99, proposed=99, hardwareFirst=201))):
            with self.subTest(changes=changes), patch.dict(obj, changes):
                if "reused" in changes:
                    row["diffuseGI"].update(rays=401, hits=311)
                result = self.report()
                self.assertTrue(result["evidenceComplete"])
                self.assertFalse(result["sameWork"] or result["qualityPassed"])

    def test_counter_schema_and_physical_bounds(self):
        rows = self.runs[VERIFY]["frames"]
        row = rows[0]
        gi, p = row["diffuseGI"], row["sceneGI"]["sampling"]
        screen = p["screen"]
        for obj, changes in ((row, dict(sceneGISamplingFlags=7)), (p, dict(maskCandidates=1)),
                             (p, dict(sharedReceivers=121)), (screen, dict(sceneBlocked=1)),
                             (screen, dict(hardwareFirst=299)), (screen, dict(eligibleSlots=888)),
                             (screen, dict(reused=1, hardwareFirst=299)), (screen, dict(matched=True)),
                             (gi, dict(transmissionSegments=191)), (gi, dict(transmissionSegments=False)),
                             (gi, dict(rays=499)), (gi, dict(historyFrameSequence=5))):
            with self.subTest(changes=changes), patch.dict(obj, changes), self.assertRaises(ValueError):
                check.validate_frames(rows, VERIFY)
        del gi["transmissionSegments"]
        with self.assertRaises(ValueError):
            check.validate_frames(rows, VERIFY)
        control = self.runs[CONTROL]["frames"]
        control[0]["diffuseGI"]["transmissionSegments"] = 0
        with self.assertRaises(ValueError):
            check.validate_frames(control, CONTROL)
        trace = self.runs[TRACE]["frames"]
        trace[1]["sceneGI"]["sampling"]["screen"]["differentPosition"] = 1
        with self.assertRaises(ValueError):
            check.validate_frames(trace, TRACE)

    def test_registered_command_excludes_mask_audit(self):
        for arm in check.FLAGS:
            run = f"screen52-window-{arm}-dx12"
            command = (f"& ./Samples/RenderVerseSamples/Tools/CaptureRealScenes.ps1 -RunId {run} "
                       "-BuildDir build/win_x64_release -Preset win_x64_release -Configuration Release -Backend dx12 "
                       "-Scenes rainfall-gorge -ShowcaseProfile realtime -Pipelines deferred -RenderPath direct "
                       "-View walkthrough -CaptureTick 900 -Width 2560 -Height 1440 -BorderlessWindow "
                       "-SceneGI diffuse -SceneGISamples 1 -CaptureWindow 3 -SceneGIMask alpha -SceneGIProbes")
            if arm != CONTROL:
                command += " -SceneGIScreen " + arm.split("-")[0]
            task = dict(id=run, command=command)
            ledger = dict(features=[dict(id="gfx-24", verification=[task])])
            study = dict(backend="dx12", runId=run, view="walkthrough", renderPath="direct", sceneGI="diffuse",
                         sceneGISamples=1, sceneGISamplingFlags=check.FLAGS[arm], captureTick=900, captureWindow=3,
                         showcaseProfile="realtime", preset="win_x64_release", configuration="Release",
                         visualApproval=False, width=2560, height=1440)
            with patch.object(check.audit, "registered", return_value=(study, "a"*64)):
                self.assertEqual(check.study_for(run, "dx12", arm, ledger)[-1], command)
                task["command"] += " -SceneGIMaskAudit"
                with self.assertRaises(ValueError):
                    check.study_for(run, "dx12", arm, ledger)


if __name__ == "__main__":
    unittest.main()
