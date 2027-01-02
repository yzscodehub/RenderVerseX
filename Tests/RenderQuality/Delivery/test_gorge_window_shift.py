"""Five-frame boundary, unaltered controls, real synthetic packet and same-tick pairing tests."""
from copy import deepcopy
from itertools import combinations, product
import json
from pathlib import Path
import tempfile
import unittest

import numpy as np

import gorge_ray_source
import gorge_window_shift as shift
from matrix import HEADER, digest
from test_adaptive_capture import OBSERVE, synthetic
import test_gi_velocity_repeat as camera


def make_log():
    records = [camera.constants(i) for i in range(6)]
    for i in range(1, 6):
        records.extend(camera.observation(i))
    return "\n".join(records).encode()


def make_observation(log, root, label):
    state = synthetic(OBSERVE)
    state.update(run=label, studySha256=digest(label.encode()), launchSha256=digest(("launch"+label).encode()),
                 finalViewIdentity=dict(cameraEntityPacked=1))
    rows = state["frames"]
    rows[:0] = [deepcopy(rows[0]), deepcopy(rows[0])]
    for i, row in enumerate(rows, 1):
        row.update(tick=895+i, requestId=i, frameSequence=979+i, sceneRuntimeId=1, surfaceGeneration=1,
                   configurationRevision=2, temporalEpoch=5, pairEvidence=dict(pairs="a"*64, unchanged="b"*64),
                   image=str(root/"control.ppm"), imageSha256=digest((root/"control.ppm").read_bytes()))
        row["adaptiveResult"].update(seed=10+i, tick=894+i)
    grids = shift.ao.decode(log, rows)
    state["predecessor"], samples = shift.velocity.decode_shift(log, rows, grids)
    for row, grid in zip(rows, grids, strict=True):
        for src, dst in zip(("preparedDepth", "temporalVisibility"), shift.ao.PREVIOUS, strict=True):
            row["ao"][dst] = row["ao"][src].copy()
            grid[dst] = grid[src]
        row["linear"] = {k:dict(plane=k, grid=k) for k in shift.ao.PLANES}
        grid.update({k:np.zeros((45, 80, 3), dtype="<i8") for k in shift.ao.PLANES})
    shift.ao.history(rows)
    maps = [np.zeros((2, 8), np.uint32) for _ in rows]
    return (state, maps, grids), samples


def short_observation(item):
    (state, maps, grids), samples = deepcopy(item)
    rows = state["frames"]
    state.update(run="short", studySha256="e"*64, launchSha256="f"*64,
                 predecessor=dict(tick=897, frameSequence=981, constants=rows[1]["cameraConstants"]))
    del rows[:2]
    for i, row in enumerate(rows, 1):
        row["requestId"] = i
    shift.ao.history(rows)
    return (state, maps[2:], grids[2:]), samples[2:]


def pair_matrix(example, overlap, group="left"):
    ids = range(6)
    labels = product(ids, ids) if overlap else combinations(ids, 2)
    return [dict(example, reference=f"{group}-{a}", trial=f"{'right' if overlap else group}-{b}") for a, b in labels]


class WindowShiftTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        folder = tempfile.TemporaryDirectory()
        cls.addClassCleanup(folder.cleanup)
        cls.root = Path(folder.name).resolve()
        image = HEADER + bytes([0, 80, 255])*(2560*1440)
        (cls.root/"control.ppm").write_bytes(image)
        (cls.root/"changed.ppm").write_bytes(image[:-1]+b"\x80")
        cls.log = make_log()
        cls.long = make_observation(cls.log, cls.root, "long")
        cls.short = short_observation(cls.long)

    def test_true_predecessor_and_complete_five_camera_requests(self):
        (state, _, grids), _ = self.long
        rows = state["frames"]
        self.assertEqual((state["predecessor"]["tick"], state["predecessor"]["frameSequence"]), (895, 979))
        bad = (self.log.split(b"\n", 1)[1], self.log+b"\n"+camera.constants(0).encode(),
               self.log.replace(camera.camera(0).tobytes().hex().encode(), camera.camera(-1).tobytes().hex().encode()),
               self.log.replace(b"RVX_CAM_SAMPLES frame=984 request=5", b"RVX_CAM_SAMPLES frame=984 request=4"),
               self.log.rsplit(b"\n", 1)[0])
        for i, raw in enumerate(bad):
            with self.subTest(case=i), self.assertRaises(ValueError):
                shift.velocity.decode_shift(raw, deepcopy(rows), deepcopy(grids))
        for length in (3, 4):
            with self.assertRaises(ValueError):
                shift.velocity.decode_shift(self.log, deepcopy(rows[:length]), deepcopy(grids[:length]))

    def test_original_three_and_thirty_two_readers_reject_five(self):
        (state, _, grids), _ = self.long
        rows = state["frames"]
        with self.assertRaises(ValueError):
            shift.velocity.decode(self.log, deepcopy(rows), deepcopy(grids))
        with self.assertRaises(ValueError):
            shift.capture.validate_frames(rows, "window", OBSERVE)
        for length in (3, 5, 32):
            with self.assertRaises(ValueError):
                gorge_ray_source.check_window(rows, {}, {}, length)
        temporal = shift.capture.audit.temporal
        folder = self.root/"fixture-r1-window-adaptive-observe-vulkan"
        folder.mkdir()
        study = dict(schema="RVX.RealSceneStudy", schemaVersion=1, probe="none", runId=folder.name,
                     results=[dict(scene="rainfall-gorge")], captureTick=900, captureWindow=5,
                     backend="vulkan", view="walkthrough", sceneGI="diffuse", sceneGISamples=1,
                     showcaseProfile="realtime", renderPath="direct")
        for length in (3, 5, 32):
            study["captureWindow"] = length
            (folder/"study.json").write_text(json.dumps(study), encoding="utf8")
            if length != 3:
                with self.assertRaisesRegex(ValueError, "Expected a gorge-sampling"):
                    temporal.read_gorge_sampling(folder, OBSERVE)
            if length != 5:
                with self.assertRaisesRegex(ValueError, "Expected a gorge-shift"):
                    temporal.read_gorge_shift(folder)
        study.update(captureWindow=5, backend="dx12")
        (folder/"study.json").write_text(json.dumps(study), encoding="utf8")
        with self.assertRaisesRegex(ValueError, "Unexpected Gorge shift run"):
            temporal.read_gorge_shift(folder)

    def test_archives_require_exact_inventory_not_just_count(self):
        files = {str(i):str(i) for i in range(353)}
        shift.check_archives(files, files.copy())
        with self.assertRaises(ValueError):
            shift.check_archives(files, dict(files, **{"352":"changed"}))
        files.pop("0")
        with self.assertRaises(ValueError):
            shift.check_archives(files, files.copy())

    def test_independence_history_coverage_and_digest_consistency(self):
        state = self.long[0][0]
        runs = [dict(state, run=i, studySha256=i, launchSha256=i) for i in range(6)]
        shift.check_digests(runs)
        proof = shift.check_windows(runs, shift.LONG)
        self.assertEqual((proof["frames"], proof["observedLinks"], proof["outsideWindow"]), (30, 24, 6))
        self.assertEqual(proof["mismatches"], dict(previousVisibility=0, previousDepth=0))
        with self.assertRaises(ValueError):
            shift.check_windows(runs[:-1], shift.LONG)
        for key in ("launchSha256", "studySha256", "run"):
            with self.subTest(field=key), self.assertRaises(ValueError):
                shift.check_digests(runs[:-1]+[dict(runs[-1], **{key:0})])
        bad = deepcopy(runs[-1])
        bad["frames"][1]["aoHistory"]["observed"] = False
        with self.assertRaises(ValueError):
            shift.check_windows(runs[:-1]+[bad], shift.LONG)
        bad["frames"][1]["velocitySamples"]["velocitySha256"] = "f"*64
        with self.assertRaises(ValueError):
            shift.check_digests(runs[:-1]+[bad])

    def test_shifted_overlap_keeps_both_request_ids_and_unobserved_short_history(self):
        pair = shift.compare(self.short, self.long, overlap=True)
        self.assertTrue(pair["passed"])
        self.assertEqual(pair["predecessorTick"], 897)
        self.assertEqual([r["requestIds"] for r in pair["frames"]], [[1,3], [2,4], [3,5]])
        links = pair["frames"][0]["historyLinksByRun"]
        self.assertEqual([r["passed"] for r in links], [None, True])
        pairs = pair_matrix(pair, True)
        summary = shift.summarize(pairs, shift.SHORT, overlap=True)
        self.assertEqual((summary["sameObservedInputs"], summary["pairFrames"]), (108, 108))
        with self.assertRaises(ValueError):
            shift.summarize(pairs[:-1]+pairs[:1], shift.SHORT, overlap=True)
        json.dumps(summary, allow_nan=False)

    def test_overlap_keeps_a_failed_897_to_898_link_on_the_long_side(self):
        longer = deepcopy(self.long)
        rows = longer[0][0]["frames"]
        rows[1]["ao"]["temporalVisibility"]["plane"] = "changed candidate"
        shift.ao.history(rows)
        pair = shift.compare(self.short, longer, overlap=True)
        frame = pair["frames"][0]
        shift.classify(frame, True)
        self.assertEqual([link["passed"] for link in frame["historyLinksByRun"]], [None, False])
        self.assertFalse(frame["checks"]["historyLinks"])
        self.assertTrue(frame["priorAOExact"])
        self.assertFalse(frame["sameObservedInputs"] or pair["passed"])

    def test_local_filter_inputs_do_not_excuse_changed_physical_work(self):
        pair = shift.compare(self.short, self.long, overlap=True)
        row = pair["frames"][0]
        row["checks"]["physicalWork"] = False
        row["passed"] = False
        shift.classify(row, True)
        result = shift.counts([row])
        self.assertEqual(result["sameHorizontalInputs"], 1)
        self.assertEqual(result["sameObservedInputs"], 0)
        self.assertEqual(result["sameAllObservedInputsAndHorizon"], 0)
        self.assertEqual(result["sameAllObservedInputsHorizonAndHorizontal"], 0)

    def test_only_expected_request_offset_is_allowed(self):
        other = deepcopy(self.long)
        x, y = self.short[0][0]["frames"][0], other[0][0]["frames"][2]
        with self.assertRaises(ValueError):
            shift.repeat.compare_frame({}, {}, x, y, None, None)
        y["requestId"] = 1
        with self.assertRaises(ValueError):
            shift.compare(self.short, other, overlap=True)
        y["requestId"] = 3
        y["aoHistory"].update(observed=False, passed=None)
        with self.assertRaises(ValueError):
            shift.compare(self.short, other, overlap=True)

    def test_work_prior_camera_and_rgb8_are_independent_gates(self):
        other = deepcopy(self.long)
        rows = other[0][0]["frames"]
        rows[1]["cameraConstants"]["data"] = "different predecessor"
        rows[2]["sceneGI"]["shadowVisible"] += 1
        rows[3]["ao"]["previousVisibility"]["plane"] = "different prior"
        shift.ao.history(rows)
        changed = self.root/"changed.ppm"
        rows[4].update(image=str(changed), imageSha256=digest(changed.read_bytes()))
        pair = shift.compare(self.short, other, overlap=True)
        self.assertFalse(pair["passed"] or pair["predecessorCameraExact"])
        frames = pair["frames"]
        self.assertFalse(frames[0]["checks"]["physicalWork"])
        self.assertFalse(frames[1]["checks"]["priorAO"] or frames[1]["checks"]["historyLinks"])
        self.assertEqual(frames[2]["differentPixels"], 1)
        summary = shift.summarize(pair_matrix(pair, True), shift.SHORT, overlap=True)
        self.assertFalse(summary["passed"])
        self.assertEqual(summary["sameObservedInputs"], 0)
        self.assertEqual(summary["firstDifference"]["rgb8"], 900)

    def test_all_five_ticks_and_exact_hash_despite_equal_tiles(self):
        other = deepcopy(self.long)
        state = other[0][0]
        state.update(run="another", studySha256="a"*64, launchSha256="b"*64)
        state["frames"][0]["ao"]["horizontal"]["plane"] = "other"
        state["frames"][2]["linear"]["replacement"]["plane"] = "another"
        pair = shift.compare(self.long, other, overlap=False)
        self.assertFalse(pair["passed"])
        self.assertEqual(pair["predecessorTick"], 895)
        self.assertEqual(pair["frames"][0]["planes"]["horizontal"]["changedTiles"], 0)
        pairs = pair_matrix(pair, False)
        summary = shift.summarize(pairs, shift.LONG)
        self.assertEqual((summary["pairFrames"], summary["sameObservedInputs"]), (75, 75))
        self.assertEqual(summary["firstDifferenceWithSameObservedInputs"]["horizontal"], 896)
        self.assertEqual(summary["firstDifference"]["replacement"], 898)
        self.assertEqual(summary["byTick"]["896"]["horizontalChangedWithSameInputs"], 15)
        self.assertEqual(summary["failedChecks"]["rgb8"], 0)
        del pair["frames"][-1]["planes"]["replacement"]
        with self.assertRaises(ValueError):
            shift.summarize(pairs, shift.LONG)

    def test_complete_but_different_is_distinct_from_missing_evidence(self):
        short, long = deepcopy(self.short), deepcopy(self.long)
        for item in (short, long):
            item[0][0].update(run="peer", studySha256="a"*64, launchSha256="b"*64)
        baseline = shift.velocity.compare(self.short, short)
        internal = shift.compare(self.long, long, overlap=False)
        long[0][0]["frames"][3]["ao"]["horizon"]["plane"] = "different horizon"
        cross = shift.compare(self.short, long, overlap=True)
        result = dict(beforeObservations=[dict(run=f"left-{i}") for i in range(6)],
                      observations=[dict(run=f"right-{i}") for i in range(6)],
                      beforePairs=pair_matrix(baseline, False), comparisons=pair_matrix(internal, False, "right"),
                      crossPairs=pair_matrix(cross, True), passed=False, evidenceComplete=False)
        for changed in (result["crossPairs"][:-1], [*result["crossPairs"][:-1], dict(cross, trial="wrong")]):
            incomplete = dict(result, crossPairs=changed)
            with self.assertRaises(ValueError):
                shift.finish(incomplete)
            self.assertFalse(incomplete["evidenceComplete"] or incomplete["passed"])
        shift.finish(result)
        self.assertEqual([result[k]["pairFrames"] for k in ("beforeSummary", "summary", "cross")], [45, 75, 108])
        self.assertTrue(result["evidenceComplete"] and result["beforeSummary"]["passed"] and result["summary"]["passed"])
        self.assertFalse(result["passed"] or result["cross"]["passed"])
        self.assertEqual(result["cross"]["byTick"]["899"]["changedWithSameObservedInputs"]["horizon"], 36)
        json.dumps(result, allow_nan=False)


if __name__ == "__main__":
    unittest.main()
