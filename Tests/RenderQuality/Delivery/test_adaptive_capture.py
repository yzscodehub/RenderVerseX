"""Synthetic adaptive window comparisons, independent of the device and tile decoder."""
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import numpy as np

import adaptive_capture as check
from adaptive_capture import BASE, FULL, OBSERVE, REUSE
from test_gorge_gather import counters
from test_gorge_sampling import rgb, window


def synthetic(arm, cold=False):
    state = window("alpha")
    state.update(run=arm, deterministicSeed=2713)
    for row in state["frames"]:
        counters(row, check.gather.GATHER if arm != FULL else check.gather.CONTROL)
        row["sceneGISamplingFlags"] = check.FLAGS[arm]
        stats, gi = row["sceneGI"], row["diffuseGI"]
        p = stats["sampling"]
        p["flags"] = check.FLAGS[arm]
        if arm not in check.MODES:
            continue
        row["sceneGIAdaptiveMode"] = mode = check.MODES[arm]
        planned, safe = (0, 0) if cold else (4, 2)
        shared = safe if arm == REUSE else 0
        skipped = shared*2
        p["adaptive"] = dict(mode=mode, sourceFrame=0 if cold else row["frameSequence"]-1,
            fullQuads=7, surfaceRejected=1, materialRejected=1, motionRejected=1, historyRejected=4-planned,
            plannedQuads=planned, plannedMasked=safe, testedQuads=planned, contactRejected=int(not cold),
            varianceRejected=int(not cold), safeQuads=safe, safeMasked=safe//2, sharedQuads=shared,
            physicalFallback=30-skipped, failures=0)
        p.update(version=5, tracedReceivers=32-skipped, sharedReceivers=118+skipped)
        p["gather"]["fallbackRays"] -= 2*skipped
        stats.update(shadowRays=38-skipped, shadowVisible=38-skipped, lightEvaluations=38-skipped)
        gi.update(rays=76-2*skipped, hits=38-skipped)
        row["adaptiveResult"] = dict(raw=("b" if arm == REUSE else "a")*64, plan="c"*64, map="d"*64,
                                     mode=mode, exercised=not cold)
    return state


class AdaptiveCaptureTests(unittest.TestCase):
    def setUp(self):
        self.runs = {arm: synthetic(arm) for arm in check.FLAGS}
        self.tiles = {arm: [np.zeros((2, 8), np.uint32) for _ in range(3)] for arm in check.MODES}

    def pair(self, left, right, read=rgb, regions=True):
        with patch.object(check.audit, "read_rgb", read), \
                patch.object(check.adaptive_map, "regions", return_value=dict(passed=regions)):
            return check.compare("window", left, right, self.runs, self.tiles)

    def test_matching_original_plan_and_omitted_physical_paths(self):
        for arm, state in self.runs.items():
            check.validate_frames(state["frames"], "window", arm)
        for a, b in check.PAIRS:
            self.assertTrue(self.pair(a, b)["passed"])
        frame = self.pair(OBSERVE, REUSE)["frames"][0]
        self.assertFalse(frame["rawExact"])
        self.assertEqual(frame["skipped"], 4)
        self.assertEqual(frame["after"]["fallbackReceivers"], 30)
        self.assertEqual(frame["after"]["physicalFallback"], 26)
        self.assertEqual(frame["after"]["directions"], 34)
        self.assertEqual(frame["saved"]["physicalRays"], 8)

    def test_matching_counts_and_hashes_do_not_replace_group_comparison(self):
        for word, shift in ((0, 31), (3, 16), (4, 0), (5, 28), (6, 30), (7, 15), (7, 31)):
            with self.subTest(word=word, shift=shift):
                self.tiles[REUSE][1][0, word] = 1 << shift
                result = self.pair(OBSERVE, REUSE)
                self.assertFalse(result["passed"])
                delta = result["frames"][1]["mapDifferences"]
                self.assertEqual(delta["planTiles"], int(word < 4))
                self.assertEqual(delta["decisionGroups"], int(word >= 4))
                self.tiles[REUSE][1].fill(0)
        record = self.runs[REUSE]["frames"][0]["adaptiveResult"]
        for key in ("plan", "map"):
            with patch.dict(record, {key: "e"*64}):
                self.assertFalse(self.pair(OBSERVE, REUSE)["passed"])

    def test_saved_rays_cannot_hide_work_or_more_hits(self):
        a, b = (check.work(self.runs[k]["frames"][0]) for k in (OBSERVE, REUSE))
        for changes, failed in ((dict(physicalRays=74, fallbackRays=58), "rayBudget"),
                                (dict(physicalRays=76, fallbackRays=60), "savedOnlyFallback"),
                                (dict(probeRays=15, fallbackRays=53), "probeWorkExact"),
                                (dict(physicalHits=39), "hitBudget"), (dict(physicalHits=38), "hitBudget"),
                                (dict(shadowRays=39), "lightBudget"),
                                (dict(transmissionSegments=1), "transmissionBudget"),
                                (dict(physicalFallback=25), "savedDirections")):
            with self.subTest(changes=changes), patch.dict(b, changes):
                checks, _ = check.saving_checks(a, b, 4)
                self.assertFalse(checks[failed])

    def test_observe_requires_exact_work_and_display(self):
        with patch.dict(self.runs[OBSERVE]["finalRasterWork"], deferredPackets=113):
            self.assertFalse(self.pair(BASE, OBSERVE)["checks"]["matchedInputs"])
        row = self.runs[OBSERVE]["frames"][0]
        g = row["sceneGI"]["sampling"]["gather"]
        with patch.dict(g, probeRays=17, fallbackRays=59):
            self.assertFalse(self.pair(BASE, OBSERVE)["checks"]["workExact"])

        def changed(state, item):
            image = rgb(state, item)
            if state["run"] == OBSERVE:
                image[1, 1, 0] += 1
            return image

        result = self.pair(BASE, OBSERVE, read=changed)
        self.assertFalse(result["checks"]["rgb8Exact"])
        self.assertTrue(result["frames"][0]["error"]["passed"])
        with patch.dict(row, jitterX=.49):
            self.assertFalse(self.pair(BASE, OBSERVE)["checks"]["matchedInputs"])

    def test_independent_cumulative_incremental_and_region_gates(self):
        def changed(state, row):
            image = rgb(state, row)
            if state["run"] == FULL:
                image[:, :, 0] += 3
            return image

        self.assertFalse(self.pair(FULL, REUSE, read=changed)["checks"]["quality"])
        self.assertTrue(self.pair(BASE, REUSE, read=changed)["passed"])
        for arm in (FULL, BASE):
            self.assertFalse(self.pair(arm, REUSE, regions=False)["passed"])

    def test_incremental_temporal_gate_catches_alternating_error(self):
        def alternating(state, row):
            image = rgb(state, row)
            if state["run"] == REUSE:
                if row["tick"] == 899:
                    image[:, :10] += 1
                    image[:, 10:] -= 1
                else:
                    image[:, :10] -= 1
                    image[:, 10:] += 1
            return image

        result = self.pair(BASE, REUSE, read=alternating)
        self.assertTrue(result["checks"]["quality"])
        self.assertFalse(result["checks"]["temporal"])
        self.assertEqual(result["frames"][1]["temporal"]["meanAbsRGB"], 2)
        self.assertTrue(self.pair(FULL, REUSE, read=alternating)["passed"])

    def test_actual_header_and_previous_frame_are_required(self):
        rows = self.runs[REUSE]["frames"]
        row = rows[1]
        p = row["sceneGI"]["sampling"]
        a = p["adaptive"]
        for obj, changes in ((row, dict(sceneGIAdaptiveMode="observe")), (p, dict(flags=65)),
                             (p, dict(version=2)), (a, dict(physicalFallback=30)), (a, dict(fullQuads=8)),
                             (a, dict(sourceFrame=0)), (a, dict(sourceFrame=row["frameSequence"]-2)),
                             (a, dict(safeMasked=3)), (a, dict(sharedQuads=1)), (a, dict(failures=1))):
            with self.subTest(changes=changes), patch.dict(obj, changes), self.assertRaises(ValueError):
                check.validate_frames(rows, "window", REUSE)

    def test_pinned_hero_and_walkthrough_commands_cannot_be_interchanged(self):
        for shot, name in check.SHOTS.items():
            view, tick = ("walkthrough", 900) if shot == "window" else ("hero", 120)
            for arm, flags in ((FULL, 1), (BASE, 65), (OBSERVE, 577), (REUSE, 577)):
                run = f"adapt56-{shot}-{arm}-vulkan"
                command = (f"& ./Samples/RenderVerseSamples/Tools/CaptureRealScenes.ps1 -RunId {run} "
                           "-BuildDir build/win_x64_release -Preset win_x64_release -Configuration Release -Backend vulkan "
                           f"-Scenes {name} -ShowcaseProfile realtime -Pipelines deferred -RenderPath direct "
                           f"-View {view} -CaptureTick {tick} -Width 2560 -Height 1440 -BorderlessWindow "
                           "-SceneGI diffuse -SceneGISamples 1 -CaptureWindow 3 -SceneGIMask alpha")
                if flags & 64:
                    command += " -SceneGIGather"
                if flags & 512:
                    command += " -SceneGIAdaptive " + arm.split("-")[1]
                task = dict(id=run, command=command)
                ledger = dict(features=[dict(id="gfx-24", verification=[task])])
                study = dict(backend="vulkan", runId=run, view=view, renderPath="direct", sceneGI="diffuse",
                             sceneGISamples=1, sceneGISamplingFlags=flags, captureTick=tick, captureWindow=3,
                             showcaseProfile="realtime", preset="win_x64_release", configuration="Release",
                             visualApproval=False, width=2560, height=1440)
                with patch.object(check.audit, "registered", return_value=(study, "a"*64)):
                    self.assertEqual(check.study_for(run, "vulkan", shot, arm, ledger)[-1], command)
                    task["command"] = command.replace(f"-CaptureTick {tick}", "-CaptureTick 8")
                    with self.assertRaises(ValueError):
                        check.study_for(run, "vulkan", shot, arm, ledger)

    def test_cold_and_missing_evidence_remain_distinct_in_written_reports(self):
        def capture(run, api, shot, arm, ledger, context):
            self.assertEqual(run, f"adapt56-window-{arm}-dx12")
            state = self.runs[arm]
            check.validate_frames(state["frames"], shot, arm)
            return state, b"map"

        words = [np.zeros((57600, 8), np.uint32)]*3
        for arm in check.MODES:
            self.runs[arm] = synthetic(arm, cold=True)
        with tempfile.TemporaryDirectory() as temp, patch.dict(check.SHOTS, {"window": check.audit.NAME}, clear=True), \
                patch.object(check, "capture", capture), patch.object(check.first, "product", return_value={}), \
                patch.object(check, "checked_bytes", return_value=b"{}"), patch.object(check.audit, "read_rgb", rgb), \
                patch.object(check.adaptive_map, "bind", return_value=words), \
                patch.object(check.adaptive_map, "regions", return_value=dict(passed=True)):
            for missing in (False, True):
                path = Path(temp) / f"{missing}.json"
                if missing:
                    del self.runs[OBSERVE]
                argv = ["audit", "--prefix", "adapt56", "--backend", "dx12", "--output", str(path)]
                with patch("sys.argv", argv), self.assertRaises(SystemExit) as exc:
                    check.main()
                self.assertEqual(exc.exception.code, 1)
                result = json.loads(path.read_text(encoding="utf8"))
                self.assertIs(result["evidenceComplete"], not missing)
                self.assertIs(bool(result["errors"]), missing)
                self.assertEqual(len(result["shots"]["window"]["comparisons"]), 3 if missing else 5)
                self.assertFalse(result["passed"] or result["visualApproval"] or result["performanceQualification"])


if __name__ == "__main__":
    unittest.main()
