"""Synthetic controls for independent native Observe launches."""
from copy import deepcopy
import hashlib
import json
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

import numpy as np

import station_repeat as repeat
from test_adaptive_capture import OBSERVE, synthetic
from test_gorge_sampling import rgb


class PrelaunchRetryTests(unittest.TestCase):
    def setUp(self):
        directory = TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        root = Path(directory.name).resolve()
        self.captures = root/"build/win_x64_release/RealScene/Captures"
        self.enterContext(patch.multiple(repeat.scene, ROOT=root, CAPTURES=self.captures))
        self.run = "original-r3-window-adaptive-observe-vulkan"
        self.retry = self.run.replace("-r3-", "-r3-retry1-")
        folder = root/"build/RVXBatch01"
        folder.mkdir(parents=True)
        self.error, self.receipt = (folder/(self.run+suffix) for suffix in (".err", ".json"))
        self.log = folder/(self.run+".log")
        self.log.write_bytes(b"")
        self.error.write_bytes(b"Unverified Vulkan shader inputs. Missing, incomplete or stale shader fixture")
        tasks = [dict(id=name, command=f"& capture -RunId {name} -CaptureWindow 3", required=True,
                      expectedArtifact=(self.captures/name/"study.json").relative_to(root).as_posix())
                 for name in (self.run, self.retry)]
        self.proof = dict(verificationId=self.run, result="failed", command=tasks[0]["command"], exitCode=1,
                          artifact=self.error.relative_to(root).as_posix(), recordedAt="2026-01-01T00:00:00Z",
                          artifactSha256=hashlib.sha256(self.error.read_bytes()).hexdigest())
        self.receipt.write_text(json.dumps(dict(command=tasks[0]["command"], exitCode=1, start="2025-12-31T23:59:59Z",
                                               end=self.proof["recordedAt"])), encoding="utf8")
        success = dict(verificationId=self.retry, result="passed", command=tasks[1]["command"], exitCode=0,
                       artifact=tasks[1]["expectedArtifact"], recordedAt="2026-01-01T00:02:00Z", artifactSha256="1"*64)
        self.resumed = folder/(self.retry+".json")
        self.resumed.write_text(json.dumps(dict(command=success["command"], exitCode=0, sha256="1"*64,
                                               start="2026-01-01T00:01:00Z", end=success["recordedAt"])), encoding="utf8")
        self.ledger = dict(features=[dict(id="gfx-24", verification=tasks, evidence=[self.proof, success])])
        self.tasks = tasks

    def resolve(self):
        return repeat.registered_window(self.run, self.ledger)

    def test_no_substitution_without_a_registered_retry(self):
        self.assertEqual(self.resolve(), self.retry)
        self.tasks.pop()
        self.assertEqual(self.resolve(), self.run)

    def test_partial_capture_or_completed_study_cannot_be_replaced(self):
        (self.captures/self.run).mkdir(parents=True)
        with self.assertRaises(ValueError):
            self.resolve()
        (self.captures/self.run).rmdir()
        data = json.loads(self.receipt.read_bytes())
        self.receipt.write_text(json.dumps(dict(data, sha256="1"*64)), encoding="utf8")
        with self.assertRaises(ValueError):
            self.resolve()

    def test_post_launch_verification_or_earlier_retry_is_not_a_prelaunch_retry(self):
        self.log.write_bytes(b"rendering and native diagnostics passed")
        with self.assertRaises(ValueError):
            self.resolve()
        self.log.write_bytes(b"")
        original = json.loads(self.resumed.read_bytes())
        for change in (dict(start="2025-12-31T23:59:58Z"), dict(start="2026-01-01T00:01:00"),
                       dict(sha256="0"*64), dict(exitCode=1)):
            self.resumed.write_text(json.dumps(dict(original, **change)), encoding="utf8")
            with self.subTest(change=change), self.assertRaises(ValueError):
                self.resolve()

    def test_only_exact_failure_and_identical_retry_arguments(self):
        for target, field, bad in ((self.proof, "result", "passed"), (self.proof, "exitCode", 0),
                                   (self.proof, "artifactSha256", "0"*64),
                                   (self.tasks[1], "command", self.tasks[1]["command"].replace("Window 3", "Window 5"))):
            old = target[field]
            target[field] = bad
            with self.subTest(field=field), self.assertRaises(ValueError):
                self.resolve()
            target[field] = old
        self.error.write_bytes(b"timeout")
        self.proof["artifactSha256"] = hashlib.sha256(self.error.read_bytes()).hexdigest()
        with self.assertRaises(ValueError):
            self.resolve()


class StationRepeatTests(unittest.TestCase):
    def setUp(self):
        self.left = synthetic(OBSERVE)
        self.left.update(studySha256="1"*64, launchSha256="2"*64, finalViewIdentity=dict(cameraEntityPacked=1))
        for row in self.left["frames"]:
            row.update(sceneRuntimeId=1, surfaceGeneration=1, configurationRevision=3, sourceSceneRevision=7,
                       temporalEpoch=5, transparentOrderHash=333,
                       pairEvidence=dict(pairs="a"*64, unchanged="b"*64), imageSha256="7"*64)
            row["adaptiveResult"].update(seed=112, tick=row["tick"]-1)
        self.right = deepcopy(self.left)
        self.right.update(run="second", studySha256="3"*64, launchSha256="4"*64)
        self.maps = [np.zeros((4, 8), np.uint32) for _ in range(3)]
        self.trial = deepcopy(self.maps)

    def compare(self, reader=rgb):
        with patch.object(repeat.audit, "read_rgb", reader):
            return repeat.compare(self.left, self.right, self.maps, self.trial)

    def test_independent_runs_need_distinct_proofs(self):
        self.assertEqual(len(repeat.run_names("trial", "vulkan", "window", "prior")), 3)
        self.assertEqual(len(repeat.run_names("trial", "dx12", "hero-station", None)), 3)
        with self.assertRaises(ValueError):
            repeat.run_names("trial", "dx12", "hero-station", "trial-r2")
        for key in ("launchSha256", "run", "studySha256"):
            old = self.right[key]
            self.right[key] = self.left[key]
            with self.subTest(key=key), self.assertRaises(ValueError):
                self.compare()
            self.right[key] = old
        third = dict(run="third", studySha256="9"*64, launchSha256=self.right["launchSha256"])
        with self.assertRaises(ValueError):
            repeat.independent((self.left, self.right, third))

    def test_loading_frame_count_is_local_but_camera_and_history_must_match(self):
        for row in self.right["frames"]:
            row["frameSequence"] += 9
            row["drawPlanHash"] += 9
            row["diffuseGI"]["exposureStateContentHash"] += 9
        self.assertTrue(self.compare()["passed"])
        for key in ("cameraIdentity", "historyResetReasons", "jitterX", "configurationRevision",
                    "surfaceGeneration", "temporalEpoch"):
            row = self.right["frames"][1]
            old = row[key]
            row[key] += 1
            with self.subTest(key=key):
                self.assertFalse(self.compare()["passed"])
            row[key] = old
        self.right["deterministicSeed"] += 1
        self.assertFalse(self.compare()["passed"])

    def test_identical_pixels_cannot_excuse_revision_or_order_drift(self):
        for key in repeat.ORDER:
            self.right["frames"][2][key] += 1
            with self.subTest(key=key):
                result = self.compare()
                self.assertFalse(result["passed"])
                self.assertEqual(result["frames"][2]["changedOrder"], [key])
                self.assertTrue(result["frames"][2]["checks"]["rgb8"])
            self.right["frames"][2][key] -= 1

    def test_material_renumbering_alone_still_fails_original_plan(self):
        self.trial[0][:, 3] = 9
        self.trial[0][:, 2] = 1 << 21
        row = self.right["frames"][0]
        with self.assertRaises(ValueError):
            self.compare()
        row["adaptiveResult"].update(plan="f"*64, map="9"*64)
        frame = self.compare()["frames"][0]
        self.assertFalse(frame["checks"]["originalPlan"])
        self.assertTrue(frame["tiles"]["oneToOneMaterialMapping"])
        self.assertEqual(frame["tiles"]["materialTiles"], 4)
        self.assertEqual(frame["tiles"]["fallbackTiles"], 0)
        self.assertEqual(frame["tiles"]["anchorOrCountTiles"], 0)
        self.trial[0][1, 3] += 1
        self.trial[0][2, 1] = 1
        self.trial[0][3, 2] |= 1
        delta = self.compare()["frames"][0]["tiles"]
        self.assertFalse(delta["oneToOneMaterialMapping"])
        self.assertEqual((delta["fallbackTiles"], delta["anchorOrCountTiles"]), (1, 1))

    def test_probe_and_fallback_work_do_not_cancel_each_other(self):
        work = self.right["frames"][0]["sceneGI"]["sampling"]["gather"]
        work["probeRays"] += 1
        work["fallbackRays"] -= 1
        frame = self.compare()["frames"][0]
        self.assertFalse(frame["passed"])
        self.assertTrue(frame["checks"]["originalPlan"])
        self.assertEqual(set(frame["changedWork"]), {"probeRays", "fallbackRays"})

    def test_raw_and_rgb8_drift_are_independent_gates(self):
        row = self.right["frames"][0]
        row["pairEvidence"]["unchanged"] = "0"*64
        self.assertFalse(self.compare()["frames"][0]["checks"]["unchangedIrradiance"])
        row["pairEvidence"]["unchanged"] = "b"*64
        row["adaptiveResult"]["raw"] = "e"*64
        frame = self.compare()["frames"][0]
        self.assertFalse(frame["passed"])
        self.assertTrue(frame["checks"]["rgb8"])
        row["adaptiveResult"]["raw"] = self.left["frames"][0]["adaptiveResult"]["raw"]
        row["imageSha256"] = "e"*64

        def altered(state, current):
            image = rgb(state, current)
            if current is row:
                image[0, 0, 0] += 1
            return image

        frame = self.compare(altered)["frames"][0]
        self.assertFalse(frame["passed"])
        self.assertTrue(frame["checks"]["rawIrradiance"])
        self.assertEqual((frame["differentPixels"], frame["maxChannel"]), (1, 1))

    def test_missing_tick_and_extra_tile_are_not_partial_success(self):
        self.trial[0] = self.trial[0][:-1]
        with self.assertRaises(ValueError):
            self.compare()
        self.trial = self.maps
        self.right["frames"].pop()
        with self.assertRaises(ValueError):
            self.compare()


if __name__ == "__main__":
    unittest.main()
