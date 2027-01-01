"""Offline controls for the registered 8x8 probe motion comparison."""
from copy import deepcopy
from pathlib import Path
import tempfile
import unittest

import gather_cost as audit
from test_scene_recording_cost import budget, series


class GatherCostTests(unittest.TestCase):
    def test_command_and_fingerprint_are_bound_to_the_same_arm(self):
        name = "rainfall-gorge"
        camera = audit.matrix.camera_for(name, True)
        folder = Path("run")
        fixed = dict(numerator=1, denominator=60, deterministicSeed=2713)
        env = dict(RVX_SHOWCASE_PREPARE_AHEAD="0", RVX_SHOWCASE_SETUP_TIMING="0", RVX_SHOWCASE_WORKER_OBSERVATION="",
                   RVX_VALIDATION_RUN_ID="round", RVX_VALIDATION_PRESET="win_x64_release", RVX_VALIDATION_SOURCE_COMMIT="c")
        for arm, flags in audit.FLAGS.items():
            args = ["--sample", name, "--backend", "dx12", "--pipeline", "deferred", "--render-path", "direct",
                    "--view", "walkthrough", "--showcase-profile", "realtime", "--quality", "high", "--width", "2560",
                    "--height", "1440", "--report", str(folder/"sample.json"), "--cooked-shader-root",
                    str(audit.recording.SHADERS), "--smoke", "--wait-ready", "--ready-max-frames", "2400",
                    "--ready-timeout-ms", "600000", "--frames", "300", "--no-validation", "--assessment-profile",
                    "benchmark", "--assessment-report", str(folder/"assessment.json"), "--benchmark-frame-series",
                    str(folder/"frames.json"), "--scene-gi", "diffuse", "--scene-gi-samples", "1", "--scene-gi-mask",
                    "alpha"] + (["--scene-gi-gather"] if arm == "gather" else []) + ["--borderless-window"]
            launch = dict(arguments=args, environment=env, camera=camera, executable=str(audit.scene.EXE),
                          shaderRoot=str(audit.recording.SHADERS), sceneGI="diffuse", sceneGISamples=1,
                          sceneGISamplingFlags=flags, measuredTickRange=[61, 360])
            config = f"fixed-time=1/60|deterministic-seed=2713|scene-gi=diffuse|scene-gi-samples=1|scene-gi-sampling={flags}"
            audit.check_launch(launch, config, name, arm, folder, fixed)
            for extra in ("--scene-gi-gather", "--scene-gi-probes", "--scene-gi-mask-audit", "--showcase-tour"):
                with self.subTest(arm=arm, option=extra), self.assertRaises(ValueError):
                    audit.check_launch(dict(launch, arguments=args+[extra]), config, name, arm, folder, fixed)
            with self.assertRaises(ValueError):
                audit.check_launch(launch, config+"|scene-gi-sampling=1", name, arm, folder, fixed)
            with self.assertRaises(ValueError):
                audit.check_launch(dict(launch, camera=audit.matrix.camera_for(name, False)), config, name, arm, folder, fixed)

    def test_unmatched_tick_and_final_input_drift(self):
        a = dict(endpoint=dict(receivers=319, lightContentKey=4), observedState=dict(frameSequence=405),
                 finalSceneGI=dict(physicalRays=400), meanFps=18)
        b = dict(a, observedState=dict(frameSequence=620), finalSceneGI=dict(physicalRays=200), meanFps=22)
        work = {i: {"opaqueDraws": i, "submission.directOpaqueDraws": i} for i in range(61, 361)}
        self.assertTrue(audit.compare(a, b, work, work)["matched"])
        altered = deepcopy(work)
        altered[61], altered[72] = altered[72], altered[61]
        delta = audit.compare(a, b, work, altered)
        self.assertEqual(delta["changedTickCount"], 2)
        self.assertFalse(delta["matched"])
        altered[100]["submission.directOpaqueDraws"] += 1
        self.assertEqual(audit.compare(a, b, work, altered)["changedTickCount"], 3)
        altered.pop(63)
        with self.assertRaises(ValueError):
            audit.compare(a, b, work, altered)
        b["endpoint"] = dict(a["endpoint"], lightContentKey=9)
        self.assertFalse(audit.compare(a, b, work, work)["matched"])

    def test_clock_and_budget_failures_remain_failures(self):
        report = budget()
        audit.timing.check_policy(report, dict(result="failed", exitCode=1), "dx12")
        with self.assertRaises(ValueError):
            audit.timing.check_policy(report, dict(result="passed", exitCode=0), "dx12")
        for key in ("tick", "sourceFrameSequence", "presentIntervalNs"):
            rows = series()
            rows[123][key] = 0
            with self.assertRaises(ValueError):
                audit.recording.metrics(rows)
        metrics = audit.recording.metrics(series())
        self.assertEqual(metrics["presentInterval"]["p99"], 29.7)
        self.assertEqual(metrics["activeProxy"]["median"], 8)

    def test_all_six_hashes_are_required(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            pins = {}
            for file in audit.cost.FILES:
                raw = b"Selected GPU: NVIDIA GeForce RTX 4070 Ti\n" if file == "stdout.log" else b"{}"
                (root/file).write_bytes(raw)
                pins[file] = audit.digest(raw)
            run = dict(evidenceSha256=pins, launchSha256=pins["launch.json"], reportSha256=pins["sample.json"],
                       frameSeriesSha256=pins["frames.json"], assessmentSha256=pins["assessment.json"])
            audit.cost.proof_files(root, run)
            for file in pins:
                path = root/file
                original = path.read_bytes()
                path.write_bytes(b"drift")
                with self.subTest(file=file), self.assertRaises(ValueError):
                    audit.cost.proof_files(root, run)
                path.write_bytes(original)


if __name__ == "__main__":
    unittest.main()
