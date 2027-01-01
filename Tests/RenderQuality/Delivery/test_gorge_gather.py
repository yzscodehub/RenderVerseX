"""Small synthetic windows for compact dispatch, conservation, and RGB8 gates."""
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import gorge_gather as check
from gorge_gather import CONTROL, GATHER
from test_gorge_sampling import rgb, window
from test_scene_transport import graph


def counters(row, arm, active=2, gathered=120, receivers=150):
    flags = check.FLAGS[arm]
    row.update(sceneGISamplingFlags=flags, sourceSceneRevision=36, transparentOrderHash=789, drawPlanHash=flags)
    stats, gi = row["sceneGI"], row["diffuseGI"]
    sampling = stats["sampling"]
    sampling.update(flags=flags, maskCandidates=0, fastMaskCandidates=0, ignoredMaskCandidates=0,
                    tracedReceivers=receivers, sharedReceivers=0)
    directions = receivers
    if arm == GATHER:
        fallback = receivers - gathered
        directions = 4*active + fallback
        gi["transmissionSegments"] = 0
        sampling.update(version=2, tracedReceivers=active+fallback, sharedReceivers=gathered-active)
        sampling["gather"] = dict(width=2560, height=1440, dispatchWidth=1280, dispatchHeight=180,
            activeProbes=active, probeDirections=4*active, fallbackReceivers=fallback, plannedFallback=fallback,
            gatheredReceivers=gathered, resolvedFallback=fallback, plannedProbes=active, plannedReceivers=receivers,
            invalidPlans=0, probeRays=8*active, fallbackRays=2*fallback)
    # One path hit, one light evaluation and one visible shadow per direction.
    stats.update(receivers=receivers, lightEvaluations=directions, shadowRays=directions, shadowVisible=directions)
    gi.update(rays=2*directions, hits=directions)


class GatherTests(unittest.TestCase):
    def setUp(self):
        self.runs = {arm: window("alpha") for arm in check.FLAGS}
        for arm, state in self.runs.items():
            state["run"] = arm
            for row in state["frames"]:
                counters(row, arm)
        self.rows = self.runs[GATHER]["frames"]
        self.row = self.rows[1]

    def report(self, success=False, read=rgb):
        def capture(run, api, arm, ledger, context):
            self.assertEqual(run, f"gather53-window-{arm}-dx12")
            state = self.runs[arm]
            check.validate_frames(state["frames"], arm)
            return state

        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "report.json"
            args = ["audit", "--prefix", "gather53", "--backend", "dx12", "--output", str(path)]
            with patch("sys.argv", args), patch.object(check, "checked_bytes", return_value=b"{}"), \
                    patch.object(check.first, "product", return_value={}), patch.object(check, "capture", capture), \
                    patch.object(check.audit, "read_rgb", read):
                if success:
                    check.main()
                else:
                    with self.assertRaises(SystemExit) as caught:
                        check.main()
                    self.assertEqual(caught.exception.code, 1)
            report = json.loads(path.read_text(encoding="utf8"))
            self.assertIs(report["passed"], success)
            self.assertFalse(report["visualApproval"] or report["performanceQualification"])
            return report

    def test_four_directions_and_no_v1_sharing_cap(self):
        for arm, state in self.runs.items():
            counters(state["frames"][0], arm, active=1, gathered=64, receivers=64)
        result = self.report(True)
        self.assertTrue(result["evidenceComplete"] and result["qualityPassed"] and result["workReduced"])
        first, second, last = result["comparisons"][0]["frames"]
        self.assertEqual(first["coverage"]["fallbackRays"], 0)
        self.assertEqual(first["gather"]["directions"], 4)
        self.assertEqual(second["gather"]["tracedReceivers"], 32)
        self.assertEqual(second["gather"]["directions"], 38)
        self.assertEqual(second["coverage"]["rayDispatch"], [1280, 180])
        self.assertEqual(second["coverage"]["logicalStorageBytes"]["atlas"], 2560*1530*8)
        self.assertIsNone(second["control"]["transmissionSegments"])
        self.assertEqual(second["gather"]["transmissionSegments"], 0)
        self.assertEqual(last["temporal"]["maxChannel"], 0)

    def test_fallback_and_four_receivers_are_valid_but_not_savings(self):
        for active in (0, 1):
            counters(self.row, GATHER, active=active, gathered=4*active)
            result = self.report()
            self.assertTrue(result["evidenceComplete"] and result["qualityPassed"])
            self.assertFalse(result["workReduced"])
            frame = result["comparisons"][0]["frames"][1]
            self.assertIs(frame["coverage"]["allFallback"], active == 0)
            self.assertFalse(frame["checks"]["fewerDirections"])

    def test_fewer_directions_but_no_physical_ray_reduction(self):
        self.row["sceneGI"]["sampling"]["gather"]["fallbackRays"] += 224
        self.row["diffuseGI"].update(rays=300, hits=262, transmissionSegments=224)
        result = self.report()
        self.assertTrue(result["evidenceComplete"])
        checks = result["comparisons"][0]["frames"][1]["checks"]
        self.assertTrue(checks["fewerDirections"])
        self.assertFalse(checks["fewerPhysicalRays"])

    def test_frame_quality_cannot_be_averaged(self):
        def changed(state, row):
            image = rgb(state, row)
            if state["run"] == GATHER and row["tick"] == 899:
                image[:, :, 0] += 2
            return image

        result = self.report(read=changed)
        self.assertTrue(result["evidenceComplete"] and result["workReduced"])
        self.assertFalse(result["qualityPassed"])
        self.assertEqual(result["limits"], check.audit.LIMITS)
        first, middle, last = result["comparisons"][0]["frames"]
        self.assertTrue(first["passed"] and last["passed"])
        self.assertFalse(middle["error"]["gates"]["maxBias"])
        self.assertEqual([f["temporal"]["maxChannel"] for f in (middle, last)], [2, 2])

    def test_mismatched_inputs_have_no_joint_verdict(self):
        for obj, mutation in ((self.row, dict(jitterX=.45)), (self.row, dict(executedObjectIdHash=121)),
                              (self.runs[GATHER], dict(profileHash=123)), (self.row, dict(opaqueDraws=302))):
            with self.subTest(mutation=mutation), patch.dict(obj, mutation):
                result = self.report()
                self.assertTrue(result["evidenceComplete"])
                self.assertFalse(result["sameWork"] or result["qualityPassed"] or result["workReduced"])

    def test_physical_partition_and_v2_shape(self):
        s, gi = self.row["sceneGI"], self.row["diffuseGI"]
        p = s["sampling"]
        g = p["gather"]
        for obj, mutation in ((s, dict(textures=99)), (s, dict(directionalCount=0)), (s, dict(shadowVisible=0)),
                              (p, dict(version=1)), (p, dict(screen={})), (p, dict(tracedReceivers=38)),
                              (p, dict(flags=64)), (p, dict(maskCandidates=1)), (p, dict(sharedReceivers=1)),
                              (g, dict(plannedProbes=1)), (g, dict(plannedReceivers=149)), (g, dict(invalidPlans=1)),
                              (g, dict(plannedFallback=31)), (g, dict(resolvedFallback=29)),
                              (g, dict(probeDirections=2)), (g, dict(dispatchWidth=2560)), (g, dict(dispatchHeight=181)),
                              (g, dict(width=2559)), (g, dict(invalidPlans=False)), (g, dict(probeRays=17)),
                              (gi, dict(transmissionSegments=1)), (gi, dict(invalidSamples=1))):
            with self.subTest(mutation=mutation), patch.dict(obj, mutation), self.assertRaises(ValueError):
                check.validate_frames(self.rows, GATHER)
        del gi["transmissionSegments"]
        result = self.report()
        self.assertFalse(result["evidenceComplete"])
        self.assertTrue(result["errors"])
        self.assertIn(CONTROL, result["observations"])
        control = self.runs[CONTROL]["frames"]
        control[0]["diffuseGI"]["transmissionSegments"] = 0
        with self.assertRaises(ValueError):
            check.validate_frames(control, CONTROL)

    def test_branch_limits_are_independent_of_total(self):
        # At limit 64 the respective bounds are 4*64+90, 1*64+9 and
        # min(2*64, 64+65). The other branch has unused capacity in each case.
        for key, active, gathered, receivers, maximum in (
                ("probeRays", 1, 64, 150, 346), ("fallbackRays", 2, 128, 129, 73),
                ("fallbackRays", 16, 1024, 1025, 128)):
            counters(self.row, GATHER, active, gathered, receivers)
            g = self.row["sceneGI"]["sampling"]["gather"]
            gi = self.row["diffuseGI"]
            self.assertEqual(check.coverage(self.row)[key[:-1] + "UpperBound"], maximum)
            for extra in (0, 1):
                delta = maximum + extra - g[key]
                g[key] += delta
                for field in ("rays", "hits", "transmissionSegments"):
                    gi[field] += delta
                if not extra:
                    check.validate_frames(self.rows, GATHER)
                else:
                    with self.assertRaises(ValueError):
                        check.validate_frames(self.rows, GATHER)

    def test_gather_pass_order_and_actual_execution(self):
        execution, *_ = graph(False)
        owners = {r["featureId"]: r for r in execution["features"]}

        def install(owner, names):
            owners[owner].update(graphPassNames=names, graphPassCount=len(names),
                                 executedGraphPassCount=len(names), contractCompletedWithoutGraphWork=not names)

        install(4, owners[4]["graphPassNames"] + ["ShadowPass", "ObjectVelocityPass"])
        install(6, ["RiverSurface"])
        check.graph(execution, CONTROL)
        with self.assertRaises(ValueError):
            check.graph(execution, GATHER)
        install(13, list(check.ORDER))
        check.graph(execution, GATHER)
        with self.assertRaises(ValueError):
            check.graph(execution, CONTROL)
        with patch.dict(owners[13], executedGraphPassCount=8), self.assertRaises(ValueError):
            check.graph(execution, GATHER)
        names = owners[13]["graphPassNames"]
        names[1], names[3] = names[3], names[1]
        with self.assertRaises(ValueError):
            check.graph(execution, GATHER)

    def test_exact_control_and_gather_commands(self):
        for arm, flags in check.FLAGS.items():
            run = f"gather53-window-{arm}-vulkan"
            command = (f"& ./Samples/RenderVerseSamples/Tools/CaptureRealScenes.ps1 -RunId {run} "
                       "-BuildDir build/win_x64_release -Preset win_x64_release -Configuration Release -Backend vulkan "
                       "-Scenes rainfall-gorge -ShowcaseProfile realtime -Pipelines deferred -RenderPath direct "
                       "-View walkthrough -CaptureTick 900 -Width 2560 -Height 1440 -BorderlessWindow "
                       "-SceneGI diffuse -SceneGISamples 1 -CaptureWindow 3 -SceneGIMask alpha")
            task = dict(id=run, command=command + (" -SceneGIGather" if arm == GATHER else ""))
            ledger = dict(features=[dict(id="gfx-24", verification=[task])])
            study = dict(backend="vulkan", runId=run, view="walkthrough", renderPath="direct", sceneGI="diffuse",
                         sceneGISamples=1, sceneGISamplingFlags=flags, captureTick=900, captureWindow=3,
                         showcaseProfile="realtime", preset="win_x64_release", configuration="Release",
                         visualApproval=False, width=2560, height=1440)
            with patch.object(check.audit, "registered", return_value=(study, "a"*64)):
                self.assertEqual(check.study_for(run, "vulkan", arm, ledger)[-1], task["command"])
                task["command"] += " -SceneGIMaskAudit"
                with self.assertRaises(ValueError):
                    check.study_for(run, "vulkan", arm, ledger)


if __name__ == "__main__":
    unittest.main()
