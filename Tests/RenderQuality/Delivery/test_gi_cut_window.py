"""Synthetic camera windows. No device, process launch or filesystem fixtures."""
from copy import deepcopy
import json
import unittest
from unittest.mock import patch

import numpy as np

import gi_cut_window as cut
from gi_cut_window import FULL, BASE, OBSERVE, REUSE
from test_adaptive_capture import synthetic
import test_adaptive_map as tile
from test_adaptive_pairs import packet, record, words


temporal = cut.audit.temporal


def fixture(arm):
    rows = []
    for i, tick in enumerate(cut.TICKS):
        reset = tick in cut.CUTS
        row = synthetic(arm, cold=reset)["frames"][0]
        frame = 1300 + i
        row.update(frameSequence=frame, requestId=i+1, tick=tick, cameraCutProbe="offset-v1",
                   cameraCutRevision=2 + (tick >= 109) + (tick >= 115), historySampled=not reset,
                   temporalEpoch=5+(tick >= 109)+(tick >= 115),
                   historyResetReasons=816 if reset else 0, sourceSceneRevision=3, cutViewHex="00"*232)
        row["diffuseGI"].update(frameSequence=frame, historyFrameSequence=frame, historySampled=not reset)
        if arm in cut.control.MODES:
            row["sceneGI"]["sampling"]["adaptive"]["sourceFrame"] = 0 if reset else frame-1
        rows.append(row)
    return rows


def views(rows):
    return "\n".join(f"[01:02:03] [RENDER] [info] RVX_CUT_VIEW frame={r['frameSequence']} "
                     f"request={r['requestId']} tick={r['tick']} data={r['cutViewHex']}" for r in rows).encode()


class CameraWindowTests(unittest.TestCase):
    def test_only_registered_arms_and_commands(self):
        for arm in cut.control.FLAGS:
            run = f"cut56a-hero-room-{arm}-dx12"
            command = cut.command_for(run, "dx12", "hero-room", arm)
            self.assertEqual(command.startswith(f"$env:RVX_CUT_RUN_ID='{run}'; "), arm == REUSE)
            self.assertIn("-SceneGISamples 1 -CaptureWindow 16 -SceneGIMask alpha", command)
            entry = dict(verificationId=run, command=command, exitCode=0, result="passed")
            ledger = dict(features=[dict(id="gfx-24", verification=[dict(id=run, command=command)], evidence=[entry])])
            cut.registered_command(ledger, run, command)
            with patch.dict(entry, command=command.replace("Window 16", "Window 3")), self.assertRaises(ValueError):
                cut.registered_command(ledger, run, command)
            with self.assertRaises(ValueError):
                cut.command_for(run, "vulkan", "hero-room", arm)
        with self.assertRaises(ValueError):
            temporal.read_gi_camera_cuts(None, "adaptive-reuse-full")

    def test_two_cuts_and_strict_normal_reader(self):
        for arm in cut.control.FLAGS:
            rows = fixture(arm)
            for i, row in enumerate(rows):
                temporal._validate_window_history(rows, i, True)
                with self.assertRaises(ValueError):
                    temporal._validate_window_history(rows, i, False)
                row = dict(row)
                del row["cameraCutProbe"], row["cameraCutRevision"]
                if row["tick"] in cut.CUTS:
                    with self.assertRaises(ValueError):
                        temporal.validate_history(row, i)
                else:
                    temporal.validate_history(row, i)
            self.assertTrue(cut.recovery(rows, arm)["passed"])

    def test_wrong_revision_missing_reset_and_delayed_recovery(self):
        rows = fixture(REUSE)
        for i, changes in ((4, dict(cameraCutRevision=2)), (5, dict(cameraCutRevision=4)),
                           (10, dict(historyResetReasons=32)), (10, dict(historyResetReasons=544+256)),
                           (4, dict(historyResetReasons=544)), (4, dict(temporalEpoch=5)),
                           (10, dict(temporalEpoch=6)), (8, dict(temporalEpoch=7)),
                           (10, dict(historySampled=True)), (0, dict(historyResetReasons=544, historySampled=False)),
                           (4, dict(historyCommitted=False)), (11, dict(cameraCutProbe="another-probe")),
                           (12, dict(cameraCutRevision=True)), (8, dict(historySampled=False))):
            with self.subTest(i=i, changes=changes), patch.dict(rows[i], changes), self.assertRaises(ValueError):
                temporal._validate_window_history(rows, i, True)
        for i in (4, 5, 10, 11):
            gi = rows[i]["diffuseGI"]
            with patch.dict(gi, historySampled=not gi["historySampled"]), self.assertRaises(ValueError):
                temporal._validate_window_history(rows, i, True)

    def test_guide_must_restart_each_time_and_recover_with_real_work(self):
        rows = fixture(REUSE)
        temporal.validate_adaptive_history(rows)
        for i, changes in ((4, dict(sourceFrame=1303)), (10, dict(safeQuads=2)), (10, dict(physicalFallback=29)),
                           (11, dict(sourceFrame=1309)), (5, dict(sourceFrame=0))):
            with self.subTest(i=i), patch.dict(rows[i]["sceneGI"]["sampling"]["adaptive"], changes), \
                    self.assertRaises(ValueError):
                cut.recovery(rows, REUSE)
        rows[-1]["adaptiveResult"]["exercised"] = False
        self.assertTrue(cut.recovery(rows, REUSE)["passed"])
        for row in rows[11:]:
            row["adaptiveResult"]["exercised"] = False
        self.assertFalse(cut.recovery(rows, REUSE)["passed"])

    def test_no_receiver_does_not_cover_a_fallback_cut(self):
        rows = fixture(REUSE)
        sampling = rows[4]["sceneGI"]["sampling"]
        sampling["gather"]["fallbackReceivers"] = 0
        sampling["adaptive"]["physicalFallback"] = 0
        state = cut.recovery(rows, REUSE)
        self.assertFalse(state["passed"])
        self.assertFalse(state["fallbackObservedAtCut"][109])

    def test_cut_trajectory_must_be_registered_and_constant(self):
        self.assertEqual(temporal.camera_cut_track("cut56b-hero-room-adaptive-observe-dx12"), "offset-v1")
        self.assertEqual(temporal.camera_cut_track("cut56c-hero-bistro-gather-alpha-vulkan"), "offset-v2")
        self.assertEqual(temporal.camera_cut_track("cut56c2-hero-room-adaptive-reuse-vulkan"), "offset-v2")
        self.assertEqual(temporal.camera_cut_track("cut56b3-hero-bistro-control-alpha-dx12"), "offset-v1")
        for suffix in ("d", "e"):
            for name in ("room", "bistro"):
                for arm in ("control-alpha", "gather-alpha", "adaptive-observe", "adaptive-reuse"):
                    for api in ("dx12", "vulkan"):
                        run = f"cut56{suffix}-hero-{name}-{arm}-{api}"
                        self.assertEqual(temporal.camera_cut_track(run), "offset-v2")
        for run in ("cut56d1-hero-room-gather-alpha-dx12", "cut56e2-hero-room-control-alpha-vulkan",
                    "cut56f-hero-bistro-adaptive-reuse-vulkan", "cut56d-hero-gorge-gather-alpha-dx12",
                    "cut56e-hero-room-gather-alpha-dx11", "cut56e-hero-bistro-unknown-vulkan"):
            with self.subTest(run=run), self.assertRaises(ValueError):
                temporal.camera_cut_track(run)
        with self.assertRaises(ValueError):
            temporal.camera_cut_track("other-hero-bistro-gather-alpha-vulkan")
        rows = fixture(OBSERVE)
        rows[5]["cameraCutProbe"] = "offset-v2"
        with self.assertRaises(ValueError):
            temporal._validate_window_history(rows, 5, True)

    def test_real_empty_pair_summary_and_complete_tile_map(self):
        words, row = tile.fixture()
        words[:, 4:] = 0
        words[0, 4] = 4
        words[-1, 5] = 4 << 28
        a = row["sceneGI"]["sampling"]["adaptive"]
        a.update(sourceFrame=0, historyRejected=2, plannedQuads=0, plannedMasked=0, testedQuads=0, contactRejected=0,
                 safeQuads=0, safeMasked=0, sharedQuads=0, physicalFallback=8)
        raw = packet(row, b"", "a"*64) + tile.log(words).replace(b"previous=940", b"previous=0")
        state = dict(frames=[row], deterministicSeed=tile.SEED)
        _, sample = cut.pairs.analyze_arm(raw, state, "reuse")
        self.assertEqual(len(sample[0]["ids"]), 0)
        self.assertEqual(row["pairEvidence"]["unchanged"], row["adaptiveResult"]["raw"])
        for bad in (raw.replace(b"previous=0", b"previous=940"), raw.replace(b"unchanged=a", b"unchanged=b"),
                    raw.replace(b" first=64 ", b" first=65 ")):
            with self.assertRaises(ValueError):
                cut.pairs.analyze_arm(bad, state, "reuse")

    def test_signed_view_bytes_and_exact_alignment(self):
        runs = {arm: dict(frames=fixture(arm)) for arm in cut.control.FLAGS}
        rows = runs[REUSE]["frames"]
        raw = views(rows)
        cut.bind_views(raw, rows)
        cut.verify_views(runs)
        for bad in (raw+raw, raw.replace(b"frame=1304", b"frame=1305"), raw.replace(b"tick=109", b"tick=108"),
                    raw.replace(b"request=2 ", b"request=1 "), raw.replace(b"data=0", b"data=A"),
                    raw.replace(b"data=00000000", b"data=0000807f"), raw.replace(b"data=0", b"data=")):
            with self.assertRaises(ValueError):
                cut.bind_views(bad, deepcopy(rows))
        rows[7]["cutViewHex"] = "00000080"+"00"*228
        with self.assertRaises(ValueError):
            cut.verify_views(runs)

    def test_empty_omission_requires_unchanged_counts_and_all_observed_regions(self):
        a, b = (cut.control.work(fixture(arm)[4]) for arm in (OBSERVE, REUSE))
        self.assertTrue(cut.paired_transport(a, b, 0)["passed"])
        for k in ("physicalRays", "probeRays", "fallbackRays", "physicalHits", "transmissionSegments"):
            with patch.dict(b, {k:b[k]+1}):
                self.assertFalse(cut.paired_transport(a, b, 0)["passed"])
        for ok in (True, False):
            groups = dict(omitted=dict(pixels=0, passed=None), edge=dict(pixels=12, passed=ok))
            report = dict(passed=False, checks=dict(regions=False), frames=[dict(checks=dict(regions=False),
                          error=dict(passed=True), passed=False,
                          regions=dict(groups=groups, passed=False))])
            runs = {REUSE: dict(frames=[fixture(REUSE)[4]])}
            with patch.object(cut.control, "compare", return_value=report):
                result = cut.display_comparison("hero-room", BASE, REUSE, runs, {})
                frame, = result["frames"]
                self.assertFalse(result["passed"] or result["checks"]["regions"] or frame["checks"]["regions"])
                self.assertFalse(frame["regions"]["passed"] or frame["omittedObserved"])
                self.assertEqual(frame["observedRegionsPassed"], ok)

    def synthetic_shot(self, changed_epoch_arm=None, changed_tick=None):
        def capture(run, api, shot, arm, ledger, context):
            state = synthetic(arm)
            state.update(frames=fixture(arm), studySha256=arm, launchSha256=arm, finalViewIdentity={})
            for row in state["frames"]:
                row.update(sceneRuntimeId=1, surfaceGeneration=1, configurationRevision=2,
                           historyCommitted=True)
                if arm == changed_epoch_arm and (changed_tick is None or row["tick"] == changed_tick):
                    row["temporalEpoch"] += 1
            return state, b""

        def arm_samples(log, state, mode):
            state["sameFramePassed"] = False
            samples, maps = [], []
            for row in state["frames"]:
                empty = row["tick"] in cut.CUTS
                sites = np.zeros_like(words()) if empty else words()
                sample = cut.pairs.extract(b"" if empty else record(0)+record(31), sites)
                row["adaptiveResult"]["raw"] = "a"*64
                row["pairEvidence"] = dict(unchanged=("a" if empty else "d")*64,
                                           donorSha256=sample["donorSha256"], storage=cut.pairs.verify_estimates(sample))
                maps.append(sites)
                samples.append(sample)
            return maps, samples

        def decode(log, rows):
            for row in rows:
                row["linear"] = {k: dict(plane="a"*64) for k in cut.gi_stages.STAGES}
            grid = np.ones(cut.gi_stages.GRID, dtype=np.int64)
            return [dict.fromkeys(cut.gi_stages.STAGES, grid) for _ in rows]

        def read_rgb(state, row):
            rgb = np.zeros((4, 8, 3), dtype=np.uint8)
            rgb[0] = 128
            return rgb + (32 if state["run"] == FULL else 0)

        def regions(sites, *args):
            pixels = 4 if sites.any() else 0
            return dict(groups=dict(omitted=dict(pixels=pixels, passed=True if pixels else None)), passed=bool(pixels))

        with patch.object(cut, "capture", capture), patch.object(cut.pairs, "analyze_arm", arm_samples), \
                patch.object(cut.gi_stages, "decode", decode), patch.object(cut.audit, "read_rgb", read_rgb), \
                patch.object(cut.control.adaptive_map, "regions", regions):
            return cut.read_shot("sample", "dx12", "hero-room", {}, {})

    def test_unpaired_reuse_epoch_blocks_entire_attribution_including_empty_cuts(self):
        for changed_tick in (None, 109, 112):
            with self.subTest(changed_tick=changed_tick):
                report = self.synthetic_shot(REUSE, changed_tick)
                pair, = [c for c in report["linear"] if (c["before"], c["after"]) == (OBSERVE, REUSE)]
                self.assertFalse(pair["paired"])
                self.assertFalse(report["checks"]["observedTransport"])
                self.assertTrue(report["checks"]["recovered"])
                self.assertEqual(len(report["attribution"]), 16)
                for row in report["attribution"]:
                    self.assertFalse(row["inputsPaired"] or row["passed"])
                    self.assertNotIn("explained", row)
                    self.assertTrue(row["physical"]["passed"])
                    if row["tick"] not in cut.CUTS:
                        self.assertTrue(row["pairing"]["passed"])

    def test_unrelated_control_mismatch_does_not_invalidate_observe_reuse(self):
        report = self.synthetic_shot(FULL)
        self.assertFalse(report["checks"]["inputsAndWork"])
        self.assertTrue(report["checks"]["observedTransport"])
        self.assertTrue(all(row["inputsPaired"] and "explained" in row for row in report["attribution"]))

    def test_quality_failure_does_not_erase_valid_recovery_or_no_work_frames(self):
        report = self.synthetic_shot()
        self.assertFalse(report["passed"])
        self.assertEqual(report["checks"], dict(inputsAndWork=True, recovered=True,
                         gatherObserveLinearExact=True, observedTransport=True, originalComparisons=False, rgb8=False))
        self.assertEqual(len(report["linear"]), 5)
        self.assertEqual(len(report["display"]), 5)
        comparison, = [d for d in report["display"] if d["reference"] == OBSERVE]
        self.assertFalse(comparison["passed"])
        self.assertTrue(comparison["allFramesWithinRGB8Limits"])
        for frame in comparison["frames"]:
            self.assertEqual(frame["omittedObserved"], frame["tick"] not in cut.CUTS)
            self.assertEqual(frame["checks"]["exercised"], frame["omittedObserved"])
            self.assertEqual(frame["checks"]["savedDirections"], frame["omittedObserved"])
            self.assertTrue(frame["checks"]["planExact"] and frame["checks"]["decisionsExact"])
            self.assertIn("error", frame)
            self.assertIn("regions", frame)
            self.assertEqual("temporal" in frame, frame["tick"] != 105)
        self.assertEqual([row["tick"] for row in report["attribution"] if not row["physical"]["skipped"]],
                         list(cut.CUTS))
        json.dumps(report, allow_nan=False)


if __name__ == "__main__":
    unittest.main()
