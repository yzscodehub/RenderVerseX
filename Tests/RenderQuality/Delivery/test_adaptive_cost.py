"""Synthetic checks for v5 motion and GraphicsOnly cost evidence."""
from copy import deepcopy
import io
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import adaptive_cost as audit
from test_scene_recording_cost import budget


def work(arm, *, cold=False):
    shared = 4 if arm == audit.REUSE and not cold else 0
    physical = 40 - 2*shared
    value = dict(receivers=1000, activeProbes=20, probeDirections=80, plannedProbes=20, plannedReceivers=1000,
                 fallbackReceivers=40, plannedFallback=40, gatheredReceivers=960, resolvedFallback=40,
                 segmentLimit=64, width=2560, height=1440, dispatchWidth=1280, dispatchHeight=180,
                 physicalFallback=physical, directions=80+physical, tracedReceivers=20+physical,
                 sharedReceivers=980-physical, physicalRays=80+physical, physicalHits=80, probeRays=80,
                 fallbackRays=physical, shadowRays=0, shadowVisible=0, lightEvaluations=0, transmissionSegments=0)
    if arm != audit.BASE:
        value["adaptive"] = dict(mode=audit.capture.MODES[arm], sourceFrame=0 if cold else 50,
                                 safeQuads=0 if cold else 4, sharedQuads=shared, physicalFallback=physical)
    return value


def launch_and_config():
    name, folder = audit.audit.NAME, Path("run")
    fixed = dict(numerator=1, denominator=60, deterministicSeed=2713)
    env = dict(RVX_SHOWCASE_PREPARE_AHEAD="0", RVX_SHOWCASE_SETUP_TIMING="0", RVX_SHOWCASE_WORKER_OBSERVATION="",
               RVX_VALIDATION_RUN_ID="round", RVX_VALIDATION_PRESET="win_x64_release", RVX_VALIDATION_SOURCE_COMMIT="c")
    args = ["--sample", name, "--backend", "dx12", "--pipeline", "deferred", "--render-path", "direct",
            "--view", "walkthrough", "--showcase-profile", "realtime", "--quality", "high", "--width", "2560",
            "--height", "1440", "--report", str(folder/"sample.json"), "--cooked-shader-root",
            str(audit.recording.SHADERS), "--smoke", "--wait-ready", "--ready-max-frames", "2400",
            "--ready-timeout-ms", "600000", "--frames", "300", "--no-validation", "--assessment-profile",
            "benchmark", "--assessment-report", str(folder/"assessment.json"), "--benchmark-frame-series",
            str(folder/"frames.json"), "--scene-gi", "diffuse", "--scene-gi-samples", "1", "--scene-gi-mask",
            "alpha", "--scene-gi-gather", "--scene-gi-adaptive", "reuse", "--borderless-window"]
    launch = dict(arguments=args, environment=env, camera=audit.matrix.camera_for(name, True),
                  executable=str(audit.scene.EXE), shaderRoot=str(audit.recording.SHADERS), sceneGI="diffuse",
                  sceneGISamples=1, sceneGISamplingFlags=577, sceneGIAdaptiveMode="reuse", measuredTickRange=[61, 360])
    config = ("fixed-time=1/60|deterministic-seed=2713|scene-gi=diffuse|scene-gi-samples=1|"
              "scene-gi-sampling=577|scene-gi-adaptive=reuse")
    return launch, config, name, folder, fixed


class AdaptiveCostTests(unittest.TestCase):
    def test_timing_never_accepts_color_only_witnesses(self):
        audit.check_timing_log(b"ordinary trace")
        for marker in ("ADAPTIVE_TILES", "ADAPTIVE_RESULT", "QUAD_INPUTS", "QUAD_SUMMARY"):
            with self.subTest(marker=marker), self.assertRaises(ValueError):
                audit.check_timing_log(f"[RENDER] [info] RVX_GI_{marker} frame=99".encode())

    def test_motion_launch_requires_exact_non_diagnostic_fingerprint(self):
        launch, config, name, folder, fixed = launch_and_config()

        def check(record=launch, fingerprint=config, arm=audit.REUSE):
            return audit.motion_configuration(record, fingerprint, name, arm, folder, fixed)

        normalized = check()
        self.assertEqual(normalized, config.split("|")[:-2])
        args = launch["arguments"]
        baseline = dict(launch, sceneGISamplingFlags=65, arguments=args[:-3]+args[-1:])
        del baseline["sceneGIAdaptiveMode"]
        self.assertEqual(check(baseline, "|".join(normalized+["scene-gi-sampling=65"]), audit.BASE), normalized)
        for bad in (args[:-3], args+["--scene-gi-adaptive", "reuse"], args+["--scene-gi-probes"],
                    args+["--scene-gi-radiance", "reuse"], args+["--scene-gi-mask-audit"],
                    args[:-4]+["--scene-gi-adaptive", "reuse", "--scene-gi-gather", "--borderless-window"],
                    ["observe" if x == "reuse" else x for x in args]):
            with self.assertRaises(ValueError):
                check(dict(launch, arguments=bad))
        for bad in (config.replace("577", "65"), config.replace("reuse", "observe"),
                    config+"|scene-gi-adaptive=reuse", config.replace("|scene-gi-adaptive", "|extra|scene-gi-adaptive")):
            with self.assertRaises(ValueError):
                check(fingerprint=bad)
        with self.assertRaises(ValueError):
            check(dict(launch, sceneGIAdaptiveMode="observe"), arm=audit.OBSERVE)

    def test_modes_cannot_alias_each_other(self):
        for arm in audit.PROFILE:
            data = dict(sceneGISamplingFlags=audit.capture.FLAGS[arm])
            if arm != audit.BASE:
                data["sceneGIAdaptiveMode"] = audit.capture.MODES[arm]
            audit.check_mode(data, arm)
            for other in set(audit.PROFILE)-{arm}:
                with self.assertRaises(ValueError):
                    audit.check_mode(data, other)
            with self.assertRaises(ValueError):
                audit.check_mode(dict(data, sceneGISurfaceMode=None), arm)
        with self.assertRaises(ValueError):
            audit.check_mode(dict(sceneGISamplingFlags=65, sceneGIAdaptiveMode=None), audit.BASE)

    def test_gather_observe_reuse_conservation_and_cold_control(self):
        baseline, observe, reuse = map(work, audit.PROFILE)
        self.assertTrue(audit.physical_delta(baseline, observe)["matched"])
        for reference in (baseline, observe):
            result = audit.physical_delta(reference, reuse)
            self.assertTrue(result["matched"])
            self.assertEqual(result["skippedDirections"], 8)
            self.assertEqual(result["drop"]["physicalRays"], 8)
        cold = work(audit.REUSE, cold=True)
        result = audit.physical_delta(baseline, cold)
        self.assertTrue(result["matched"])
        self.assertFalse(result["guideAvailable"])
        for field in ("physicalRays", "physicalHits", "fallbackRays", "shadowRays", "lightEvaluations",
                      "probeRays", "tracedReceivers", "sharedReceivers", "plannedReceivers", "activeProbes"):
            for ref, trial in ((baseline, observe), (baseline, cold), (observe, reuse)):
                bad = dict(trial, **{field:trial[field]+1})
                with self.subTest(field=field, arm=trial["adaptive"]["mode"]):
                    self.assertFalse(audit.physical_delta(ref, bad)["matched"])
        for change in (dict(safeQuads=5), dict(sourceFrame=0)):
            self.assertFalse(audit.physical_delta(observe, dict(reuse, adaptive=dict(reuse["adaptive"], **change)))["matched"])

    def test_profile_guide_requires_the_actual_preceding_frame_and_revision(self):
        frames = [dict(sourceFrameSequence=50, sceneRevision=7), dict(sourceFrameSequence=51, sceneRevision=7)]
        audit.check_profile_history(frames, dict(sourceFrame=50))
        for index, change in ((0, dict(sourceFrameSequence=49)), (0, dict(sceneRevision=6)),
                              (1, dict(sourceFrameSequence=52)), (1, dict(sceneRevision=8))):
            with self.subTest(index=index, change=change), patch.dict(frames[index], change):
                with self.assertRaises(ValueError):
                    audit.check_profile_history(frames, dict(sourceFrame=50))
                audit.check_profile_history(frames, dict(sourceFrame=0))
        with self.assertRaises(ValueError):
            audit.check_profile_history(frames[-1:], dict(sourceFrame=50))

    def test_profile_pairs_compare_every_frame_and_keep_host_identities_separate(self):
        phases = {k:dict(p50Ms=8, p95Ms=10) for k in ("selection", "trace", "gather", "total", "terminal")}
        left = dict(endpoint=dict(receivers=1000), observedState=dict(frameSequence=700), timing=phases,
                    finalSceneGI=work(audit.OBSERVE))
        right = dict(left, observedState=dict(frameSequence=1100), finalSceneGI=work(audit.REUSE))
        right["timing"] = dict(phases, trace=dict(p50Ms=7, p95Ms=12))
        a = {i:dict(directOpaqueDraws=400+i) for i in range(300)}
        b = deepcopy(a)
        result = audit.compare_profiles(left, right, a, b)
        self.assertTrue(result["matched"])
        self.assertEqual(result["elapsedDelta"]["trace"], dict(p50Ms=-1, p95Ms=2))
        b[25], b[26] = b[26], b[25]
        result = audit.compare_profiles(left, right, a, b)
        self.assertFalse(result["matched"])
        self.assertEqual([d["tick"] for d in result["changedFrames"]], [25, 26])
        del b[1]
        with self.assertRaises(ValueError):
            audit.compare_profiles(left, right, a, b)

    def test_missing_evidence_drift_and_budget_have_separate_verdicts(self):
        report = dict(intervalCount=2400, profileFrameCount=1800, errors=[], budgetMisses=[],
                      scenes={scene:dict(comparison=dict(matched=True)) for scene in audit.matrix.PACKAGES},
                      profiles={api:{audit.REUSE:dict(finalSceneGI=work(audit.REUSE)),
                                     "comparisons":{i:dict(matched=True) for i in range(3)}} for api in audit.scene.APIS})
        audit.finish(report)
        self.assertTrue(report["passed"])
        baseline = deepcopy(report)
        audit.timing.check_policy(budget(), dict(exitCode=1, result="failed"), "dx12")
        with self.assertRaises(ValueError):
            audit.timing.check_policy(budget(), dict(exitCode=0, result="passed"), "dx12")
        report["budgetMisses"].append("motion-gather")
        audit.finish(report)
        self.assertTrue(report["evidenceComplete"] and report["evidenceMatched"])
        self.assertFalse(report["passed"])
        report = deepcopy(baseline)
        report["scenes"]["rainfall-gorge"]["comparison"]["matched"] = False
        audit.finish(report)
        self.assertTrue(report["evidenceComplete"])
        self.assertFalse(report["evidenceMatched"] or report["passed"])
        report = deepcopy(baseline)
        report["profiles"]["dx12"][audit.REUSE]["finalSceneGI"] = work(audit.REUSE, cold=True)
        audit.finish(report)
        self.assertFalse(report["reuseExercised"] or report["passed"])
        for change in (dict(intervalCount=2399), dict(profileFrameCount=1799), dict(errors=["missing program"])):
            report = dict(baseline, **change)
            audit.finish(report)
            self.assertFalse(report["evidenceComplete"] or report["passed"])

    def test_registered_programs_reject_changes_to_either_native_inventory(self):
        info = dict(indexSha256="a"*64, programSha256="f"*64)
        record = dict(existingPrograms=165, existingPayloadsIdentical=True, existingRuntimeIdentitiesIdentical=True,
                      runtimeIdentities={str(i):"0"*64 for i in range(165)}, added={str(i):{} for i in range(5)})
        replay = dict(before={}, after=dict(index=info["indexSha256"], host=info["programSha256"]),
                      platforms={api:deepcopy(record) for api in ("DX12", "Vulkan")}, passed=True)
        proof = dict(deepcopy(replay), schema="RVX.ScreenGIPrograms.v1", variant="adaptive", errors=[])
        with patch.object(audit.audit, "registered", return_value=(proof, "c"*64)), \
                patch.object(audit.programs, "collect", side_effect=lambda a,b,p,v: p.update(replay)):
            result = audit.registered_programs("adapt56", {}, info)
            self.assertEqual(result["programCounts"], dict(DX12=170, Vulkan=170))
            for api in ("DX12", "Vulkan"):
                with patch.dict(proof["platforms"][api], added={}), self.assertRaises(ValueError):
                    audit.registered_programs("adapt56", {}, info)

    def test_cli_preserves_complete_failed_evidence(self):
        def missed(prefix, result):
            result.update(evidenceComplete=True, intervalCount=2400, budgetMisses=[prefix+"-motion-adaptive"])
        with tempfile.TemporaryDirectory() as temp:
            output = Path(temp)/"cost.json"
            argv = ["adaptive_cost.py", "--prefix", "adapt56", "--output", str(output)]
            with patch("sys.argv", argv), patch.object(audit, "collect", side_effect=missed), patch("sys.stdout", io.StringIO()):
                with self.assertRaises(SystemExit) as caught:
                    audit.main()
            self.assertEqual(caught.exception.code, 1)
            saved = json.loads(output.read_bytes())
            self.assertTrue(saved["evidenceComplete"])
            self.assertEqual(saved["intervalCount"], 2400)
            self.assertFalse(saved["passed"] or saved["performanceQualification"] or saved["visualApproval"])


if __name__ == "__main__":
    unittest.main()
