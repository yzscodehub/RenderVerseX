"""Offline dual-owner and archive controls. These fixtures require no build or GPU."""

import copy
import json
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import history_parity as tool


def make_receipt(legacy, ray):
    features = []
    for number, phase in tool.LEGACY if legacy else tool.SPLIT:
        if ray and number == (9 if legacy else 13):
            names = tool.GI_PASSES.copy()
        elif number == 9 and not ray:
            names = ["SSRHiZBase", "SSRHiZTrace", "SSRProbeIBLResolve"]
        elif number in (9, 13):
            names = []
        elif number == 11:
            names = ["TransparentSortedAndAdditive"]
        else:
            names = [f"Pass{number}"]
        ready = dict(compiled=True, hardwareSupported=True, implementationSupported=True,
                     pipelineReady=True, inputsReady=True, executed=True, diagnostic="")
        features.append(dict(featureId=number, phase=phase, featureSchemaVersion=1, requirement="required",
                             selected=True, fallbackUsed=False, selectedFallbackFeatureId=0, fallbackForFeatureId=0,
                             graphPassNames=names, graphPassCount=len(names), executedGraphPassCount=len(names),
                             contractCompletedWithoutGraphWork=not names, readiness=ready, diagnostic=""))
    return dict(schemaVersion=13, features=features)


class OwnerTests(unittest.TestCase):
    def test_only_room_gi_moves(self):
        for ray in (True, False):
            old = tool.owners(make_receipt(True, ray), True, ray)
            new = tool.owners(make_receipt(False, ray), False, ray)
            self.assertNotIn(13, old)
            self.assertEqual(old[9], new[13] + new[9])
            self.assertEqual(new[13], tool.GI_PASSES if ray else [])

    def test_cannot_swap_receipt_generations(self):
        for legacy in (False, True):
            with self.assertRaises(ValueError):
                tool.owners(make_receipt(legacy, True), not legacy, True)

    def test_reject_missing_duplicate_misordered_or_unexecuted_features(self):
        for field, value in [("featureId", 9), ("featureId", 13.0), ("phase", "reflection"),
                             ("selected", False), ("fallbackUsed", True), ("graphPassCount", 1),
                             ("executedGraphPassCount", 1), ("contractCompletedWithoutGraphWork", False),
                             ("requirement", "optional"), ("readiness", {"compiled": False})]:
            receipt = make_receipt(False, False)
            receipt["features"][3][field] = value
            with self.subTest(field=field, value=value), self.assertRaises(ValueError):
                tool.owners(receipt, False, False)
        receipt = make_receipt(False, False)
        receipt["features"][3]["readiness"]["executed"] = False
        with self.assertRaises(ValueError):
            tool.owners(receipt, False, False)
        receipt = make_receipt(False, True)
        receipt["features"][3]["graphPassNames"].reverse()
        with self.assertRaises(ValueError):
            tool.owners(receipt, False, True)

    def test_reject_misplaced_ssr_and_gi_passes(self):
        for legacy in (True, False):
            for name in ("DiffuseGISpatial1", "RayTracedDiffuseGI", "SSRProbeIBLResolve"):
                receipt = make_receipt(legacy, True)
                receipt["features"][0]["graphPassNames"][0] = name
                with self.subTest(name=name, legacy=legacy), self.assertRaises(ValueError):
                    tool.owners(receipt, legacy, True)
            with self.assertRaises(ValueError):
                tool.owners(make_receipt(legacy, True), legacy, False)
            with self.assertRaises(ValueError):
                tool.owners(make_receipt(legacy, False), legacy, True)

    def test_reject_stale_history_despite_data_only_receipt(self):
        d = dict(diffuseGIRequested=False, diffuseGICompleted=False, diffuseGIHistorySampled=False,
                 diffuseGIHistoryCommitted=False, diffuseGIFrameSequence=0, diffuseGIHistoryFrameSequence=112)
        with self.assertRaisesRegex(ValueError, "diffuseGIHistoryFrameSequence"):
            tool.history_identity(dict(renderDiagnostics=d, presentedFrameSequence=120), {}, False)


class ParityTests(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name).resolve()

    def frame(self, legacy, rgb=b"\0\0\0"):
        image = self.root / ("before.ppm" if legacy else "after.ppm")
        data = tool.matrix.HEADER + rgb
        image.write_bytes(data)
        passes = tool.owners(make_receipt(legacy, True), legacy, True)
        frame = dict(scene="authored-living-room", profile="cinematic", backend="dx12", runId=image.stem,
                     image=str(image), imageSha256=tool.digest(data), execution=dict(roomDiffuseGICompleted=True),
                     executedPasses=[p for group in passes.values() for p in group])
        draws = dict.fromkeys((*tool.STAGED, *tool.EXECUTED, "transparentMaterialBindingCount"), 3)
        draws.update(dict.fromkeys(tool.NO_LOSS, 0))
        draws.update(transparentOrderHash=678, transparentPriorityBucketCount=1, materialUsedFallback=False)
        return dict(frame=frame, assets={"model": "same"}, arguments=["--borderless-window"], profileHash="42",
                    passes=passes, history=dict(roomDiffuseGIHistory=True), draws=draws)

    def test_exact_pixel_count_including_block_boundary(self):
        old = bytes(3*512)
        new = bytearray(old)
        new[3*255:3*257] = bytes([1, 2, 3, 0, 255, 0])
        result = tool.rgb_difference(old, new)
        self.assertEqual(result["differentPixels"], 2)
        self.assertEqual(result["peakAbsoluteChannelError"], 255)
        self.assertEqual(result["meanAbsoluteChannelError"], 261/len(old))
        with self.assertRaises(ValueError):
            tool.rgb_difference(old, new[:-3])

    def test_strict_verdict_and_valid_differences(self):
        old, new = self.frame(True), self.frame(False)
        self.assertTrue(tool.compare(old, new)["strictEquivalent"])
        for changes in (dict(draws=dict(new["draws"], transparentOrderHash=679)), dict(history=dict(roomDiffuseGIHistory=False)),
                        dict(passes={**new["passes"], 2: ["Changed"]})):
            result = tool.compare(old, dict(new, **changes))
            self.assertFalse(result["strictEquivalent"])
        reordered = copy.deepcopy(new)
        reordered["frame"]["executedPasses"].reverse()
        self.assertFalse(tool.compare(old, reordered)["samePassOrder"])
        changed = self.frame(False, b"\0\0\1")
        result = tool.compare(old, changed)
        self.assertFalse(result["strictEquivalent"])
        self.assertEqual(result["rgb8"]["differentPixels"], 1)
        with self.assertRaisesRegex(ValueError, "SHA-256"):
            tool.compare(old, new)

    def test_staged_corrections_keep_all_raw_differences(self):
        old, new = self.frame(True), self.frame(False)
        old["draws"].update(dict.fromkeys(tool.STAGED, 0))
        row = tool.compare(old, new)
        self.assertEqual(set(row["countCorrections"]), set(tool.STAGED))
        self.assertTrue(row["sameTransparentOrder"])
        self.assertTrue(row["sameExecutionWork"])
        self.assertTrue(row["sameImage"])
        self.assertTrue(row["sameStructure"])
        self.assertTrue(row["stagedCountsAccepted"])
        self.assertFalse(row["strictEquivalent"])
        new["draws"]["transparentOrderHash"] += 1
        changed = tool.compare(old, new)
        self.assertEqual(set(changed["drawChanges"]), {*tool.STAGED, "transparentOrderHash"})
        self.assertEqual(changed["orderHashChange"], dict(before=678, after=679))
        self.assertTrue(changed["stagedCountsAccepted"])
        self.assertFalse(changed["sameTransparentOrder"])
        self.assertFalse(changed["strictEquivalent"])
        self.assertFalse(changed["unexpectedDrawChanges"])

    def test_staged_rejects_missing_lossy_or_changed_work(self):
        old, new = self.frame(True), self.frame(False)
        for key in (*tool.STAGED, *tool.EXECUTED, *tool.NO_LOSS, "transparentMaterialBindingCount",
                    "materialUsedFallback"):
            invalid = copy.deepcopy(new)
            invalid["draws"][key] = True if key == "materialUsedFallback" else 1
            with self.subTest(key=key):
                row = tool.compare(old, invalid)
                self.assertFalse(row["stagedCountsAccepted"])
                # Mismatches are reported relative to the executed draw count.
                self.assertIn(key, row["unexpectedDrawChanges"])
                self.assertTrue(row["stagedCountErrors"])
        new["draws"].update(dict.fromkeys((*tool.STAGED, *tool.EXECUTED, "transparentMaterialBindingCount"), 4))
        row = tool.compare(old, new)
        self.assertTrue(row["stagedCountsValid"])
        self.assertFalse(row["sameExecutionWork"])
        self.assertIn("transparentExecutedDrawCount", row["unexpectedDrawChanges"])
        self.assertFalse(row["stagedCountsAccepted"])
        del new["draws"][tool.EXECUTED[0]]
        with self.assertRaises(KeyError):
            tool.compare(old, new)

    def test_dual_stage_priority_correction_is_required_and_traced(self):
        old, new = self.frame(True), self.frame(False)
        for frame in (old, new):
            frame["passes"][11] = list(tool.DRAW_STAGES)
            frame["frame"]["executedPasses"] = [name for group in frame["passes"].values() for name in group]
        old["draws"][tool.PRIORITY] = 2
        row = tool.compare(old, new)
        self.assertTrue(row["stagedCountsAccepted"])
        self.assertTrue(row["sameExecutionWork"])
        self.assertFalse(row["strictEquivalent"])
        self.assertEqual(row["drawChanges"], {tool.PRIORITY: dict(before=2, after=1)})
        self.assertEqual(row["countCorrections"], row["drawChanges"])
        for prior, current in [(0, 0), (3, 1), (2, 0), (4, 1), (2, 2)]:
            old["draws"][tool.PRIORITY] = prior
            new["draws"][tool.PRIORITY] = current
            with self.subTest(prior=prior, current=current):
                row = tool.compare(old, new)
                self.assertFalse(row["priorityBucketsValid"])
                self.assertFalse(row["stagedCountsAccepted"])
                self.assertIn(tool.PRIORITY, row["stagedCountErrors"])
                self.assertNotIn(tool.PRIORITY, row["countCorrections"])

    def test_priority_requires_matching_unique_stages_and_positive_draws(self):
        old, new = self.frame(True), self.frame(False)
        old["draws"][tool.PRIORITY] = 2
        dual = list(tool.DRAW_STAGES)
        for before, after in [(dual, dual[:1]), (dual[1:], dual), (dual[:1], dual[1:]),
                              (dual + dual[:1], dual + dual[:1]), (dual[1:]*2, dual[1:]*2)]:
            old["passes"][11], new["passes"][11] = before, after
            self.assertFalse(tool.priority_valid(old, new))
        for frame in (old, new):
            frame["passes"][11] = dual
        new["passes"][6].append(dual[0])
        self.assertFalse(tool.priority_valid(old, new))
        new["passes"][6].pop()
        for frame in (old, new):
            frame["draws"]["transparentExecutedDrawCount"] = 0
        self.assertFalse(tool.priority_valid(old, new))

    def test_single_stage_keeps_priority_and_empty_requires_zero(self):
        old, new = self.frame(True), self.frame(False)
        for stage in tool.DRAW_STAGES:
            old["passes"][11] = new["passes"][11] = [stage]
            old["draws"][tool.PRIORITY] = 1
            self.assertTrue(tool.priority_valid(old, new))
            old["draws"][tool.PRIORITY] = 2
            self.assertFalse(tool.priority_valid(old, new))
        for frame in (old, new):
            frame["passes"][11] = []
            frame["draws"]["transparentExecutedDrawCount"] = 0
            frame["draws"][tool.PRIORITY] = 0
        self.assertTrue(tool.priority_valid(old, new))
        new["draws"][tool.PRIORITY] = 1
        self.assertFalse(tool.priority_valid(old, new))

    def test_staged_rejects_unrelated_history_pass_or_image_changes(self):
        old, new = self.frame(True), self.frame(False)
        for key, value in [("history", {"roomDiffuseGIHistory": False}),
                           ("passes", {**new["passes"], 2: ["Changed"]})]:
            row = tool.compare(old, dict(new, **{key: value}))
            self.assertFalse(row["sameStructure"])
            self.assertFalse(row["stagedCountsAccepted"])
        row = tool.compare(old, self.frame(False, b"\0\1\0"))
        self.assertFalse(row["sameImage"])
        self.assertFalse(row["stagedCountsAccepted"])

    def test_every_pair_is_required_for_staged_acceptance(self):
        old, new = self.frame(True), self.frame(False)
        base = tool.compare(old, new)
        pairs = [dict(base, scene=s, backend=b, profile=p)
                 for s in tool.matrix.PACKAGES for b in tool.BACKENDS for p in tool.PROFILES]
        self.assertTrue(tool.verdict(pairs, True)["passed"])
        pairs[-1]["stagedCountsAccepted"] = False
        self.assertFalse(tool.verdict(pairs, True)["passed"])
        self.assertTrue(tool.verdict(pairs, False)["passed"])
        with self.assertRaises(ValueError):
            tool.verdict(pairs[:-1], True)
        with self.assertRaises(ValueError):
            tool.verdict(pairs[:-1] + pairs[:1], True)

    def test_study_pin_requires_single_passed_matching_path_and_bytes(self):
        run = "history03-capture-realtime-dx12"
        path = self.root / "study.json"
        path.write_bytes(b"{}")
        record = dict(verificationId=run, result="passed", exitCode=0, artifact=str(path),
                      artifactSha256=tool.digest(path.read_bytes()))

        def read(records):
            ledger = dict(features=[dict(id="gfx-24", evidence=records)])
            return tool.checked_bytes(path, tool.registered_hash(path, ledger, run))

        self.assertEqual(read([record]), b"{}")
        for records in ([], [record, record], [dict(record, verificationId="other")], [dict(record, exitCode=1)],
                        [dict(record, exitCode=False)], [dict(record, result="failed")],
                        [dict(record, artifact="wrong.json")], [dict(record, artifactSha256="f"*64)]):
            with self.assertRaises(ValueError):
                read(records)
        path.write_bytes(b"{ }")
        with self.assertRaisesRegex(ValueError, "SHA-256"):
            read([record])

    def test_wrong_asset_profile_or_launch_is_not_a_comparison(self):
        old, new = self.frame(True), self.frame(False)
        for change in ({"assets": {}}, {"profileHash": "changed"}, {"arguments": []}):
            with self.assertRaises(ValueError):
                tool.compare(old, dict(new, **change))

    def test_registered_matrix_hash_and_unique_record(self):
        path = self.root / "matrix.json"
        data = dict(schema="RVX.DeliveryBaseline", schemaVersion=1, passed=True, prefix="delivery01",
                    visualApproval=False, build=str(tool.ROOT / "build" / tool.matrix.PRESET))
        raw = json.dumps(data).encode()
        path.write_bytes(raw)
        entry = dict(verificationId="delivery-matrix", result="passed", exitCode=0,
                     artifact=str(path), artifactSha256=tool.digest(raw))
        records = [entry]
        ledger = dict(features=[dict(id="gfx-24", evidence=records)])
        self.assertEqual(tool.registered_matrix(path, ledger)[0], data)
        path.write_bytes(raw+b" ")
        with self.assertRaisesRegex(ValueError, "SHA-256"):
            tool.registered_matrix(path, ledger)
        records.append(entry)
        with self.assertRaisesRegex(ValueError, "single"):
            tool.registered_matrix(path, ledger)

    def test_new_fixture_generation_must_bind_same_program_bytes(self):
        root = self.root / "DX12"
        (root / "DX12").mkdir(parents=True)
        stamp = root / ".rvx-gfx25-candidate-dx12-shaders"
        program = root / "DX12/123.rvxshader"
        stamp.touch()
        program.write_bytes(b"compiled")
        entries = [dict(path=str(f.relative_to(root)), sha256=tool.digest(f.read_bytes()).upper())
                   for f in (stamp, program)]
        inventory = tool.digest(json.dumps(entries, separators=(",", ":")).encode())
        old = dict(inventorySha256=inventory, fixtureSha256="f"*64)
        study = dict(cookedShaderRoot=str(root), shaders=entries, shaderFixtureSha256="f"*64)
        tool.check_shaders(study, root, old, True)
        proof = ("RVX.ShowcaseShaderFixture.v2 DX12 " + "a"*20 + "\n" + "b"*64 + "\n" +
                 "".join(f"{e['sha256'].lower()}  {Path(e['path']).as_posix()}\n" for e in entries)).encode()
        root.with_suffix(".sha256").write_bytes(proof)
        study["shaderFixtureSha256"] = tool.digest(proof)
        tool.check_shaders(study, root, old, False)
        with self.assertRaisesRegex(ValueError, "archived shader"):
            tool.check_shaders(study, root, old, True)
        program.write_bytes(b"replacement")
        with self.assertRaisesRegex(ValueError, "shader bytes"):
            tool.check_shaders(study, root, old, False)


if __name__ == "__main__":
    unittest.main()
