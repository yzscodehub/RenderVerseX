"""Offline controls for the ordinary Gather three-archive equivalence audit."""
from copy import deepcopy
import json
import struct
import unittest
from unittest.mock import patch

import numpy as np

import pack_equivalence as audit
from test_gather_rejections import line
from test_gorge_gather import counters, GATHER
from test_gorge_sampling import rgb, window


def programs(candidate=False):
    items = {}
    for i in range(170):
        changed = candidate and i < 4
        entry = sorted(audit.shaders.ENTRIES)[i] if i < 4 else str(i)
        items[str(i)] = dict(asset=audit.shaders.GATHER if i < 4 else "other", entry=entry, export=entry,
            target="lib_6_3", defines=[], keySha256=i, codeSha256="new" if changed else "old",
            runtimeIdentity=i+int(changed)*170, permutationSha256=i, reflectionSha256=i, containerSha256=i)
    return items


def pins():
    return {audit.HOST: "exe", **{"Samples/"+str(i): str(i) for i in range(8)},
            **{"Tests/"+str(i): str(i) for i in range(344)}}


class ArchiveTests(unittest.TestCase):
    def test_outer_abi_path_and_backend_bind_defines_and_entry(self):
        request = dict(asset="foo", entry="main", defines=[("AA", "1")])
        for platform, api in (("Vulkan", 4), ("DX12", 3)):
            key = 0xcbf29ce484222325
            data = b"\x03\0\0\0foo\x04\0\0\0main"+struct.pack("<III", api, 32, 1)+b"\x02\0\0\0AA\x01\0\0\x001"
            for b in data:
                key = ((key ^ b)*0x100000001b3) & 0xffffffffffffffff
            name = (audit.shaders.FIXTURES/platform/platform/f"{key:016x}.rvxshader").as_posix()
            raw = bytearray(204)
            struct.pack_into("<8s6I3Q", raw, 0, b"RVXSHD2\0", 2, 0x01020304, 200, api, 32, 0, 204, 17, key)
            for i in range(4):
                struct.pack_into("<QQ", raw, 72+16*i, 200+i, 1)
            audit.loader(name, raw, request, platform)
            for pos in (20, 24, 28, 32, 40, 48, 88, 136):
                bad = raw.copy()
                bad[pos] ^= 1
                with self.subTest(offset=pos), self.assertRaises(ValueError):
                    audit.loader(name, bad, request, platform)
            with self.assertRaises(ValueError):
                audit.loader(name, raw, dict(request, defines=[("AA", "0")]), platform)
            with self.assertRaises(ValueError):
                audit.loader("different", raw, request, platform)

    def test_resealed_stage_must_still_be_one_known_bit(self):
        request = dict(asset="foo", entry="main", defines=[])
        for stage in (0, 1, 3, 32, 1 << 13, 1 << 14, 1 << 31, 0x3fff):
            key = 0xcbf29ce484222325
            for byte in b"\x03\0\0\0foo\x04\0\0\0main"+struct.pack("<III", 4, stage, 0):
                key = ((key ^ byte)*0x100000001b3) & 0xffffffffffffffff
            name = (audit.shaders.FIXTURES/"Vulkan"/"Vulkan"/f"{key:016x}.rvxshader").as_posix()
            raw = bytearray(204)
            struct.pack_into("<8s6I3Q", raw, 0, b"RVXSHD2\0", 2, 0x01020304, 200, 4, stage, 0, 204, 17, key)
            for i in range(4):
                struct.pack_into("<QQ", raw, 72+16*i, 200+i, 1)
            with self.subTest(stage=stage):
                if stage in (1, 32, 1 << 13):
                    audit.loader(name, raw, request, "Vulkan")
                else:
                    with self.assertRaisesRegex(ValueError, "Invalid shader stage"):
                        audit.loader(name, raw, request, "Vulkan")

    def test_only_four_exports_and_one_consistent_gather_library(self):
        old, new = programs(), programs(True)
        new["12"]["containerSha256"] = -1
        delta = audit.program_delta(old, new)
        self.assertEqual((len(delta["changed"]), delta["unchanged"], delta["containerOnly"]), (4, 166, ["12"]))
        for i, field in ((0, "entry"), (0, "export"), (1, "target"), (2, "permutationSha256"),
                         (2, "keySha256"), (2, "reflectionSha256"), (3, "codeSha256"),
                         (169, "codeSha256"), (169, "runtimeIdentity")):
            bad = deepcopy(new)
            bad[str(i)][field] = "different"
            with self.subTest(i=i, field=field), self.assertRaises(ValueError):
                audit.program_delta(old, bad)
        new["1"] = old["1"]
        with self.assertRaises(ValueError):
            audit.program_delta(old, new)

    def test_control_is_byte_exact_even_if_runtime_identity_matches(self):
        a = (pins(), programs())
        b = deepcopy(a)
        self.assertTrue(audit.compare_archives(a, b, True)["byteIdentical"])
        b[0]["Tests/21"] = "different"
        with self.assertRaises(ValueError):
            audit.compare_archives(a, b, True)
        for key in (audit.HOST, "Samples/2"):
            target = pins()
            target[key] = "different"
            with self.assertRaises(ValueError):
                audit.compare_archives(a, (target, programs(True)), False)
        del b[0]["Tests/2"]
        with self.assertRaises(ValueError):
            audit.compare_archives(a, b, False)

    def test_local_publication_revision_is_not_slot_content(self):
        item = dict(materialSlot=3, materialGeneration=1, descriptorContentKey=5, descriptorRevision=1,
                    parameterLayoutHash=7, contentRevision=19, featureMask=0, textureEntryCount=1,
                    shadingModel=0, surfacePathEligibility="DeferredOpaque", fallbackUsed=False,
                    frameSequence=45, presentationSequence=45)
        def read(*items):
            d = dict(materialUsedFallback=False, opaqueMaterialFallbackBindingCount=0,
                     transparentMaterialFallbackBindingCount=0, presentedMaterialBindingsAvailable=True,
                     presentedMaterialBindingsOverflow=False, presentedMaterialBindings=list(items))
            return audit.materials(dict(presentedFrameSequence=45, renderDiagnostics=d))
        old, new = read(item), read(dict(item, contentRevision=22))
        self.assertEqual(old["orderedContentSha256"], new["orderedContentSha256"])
        self.assertNotEqual(old["fullMetadataSha256"], new["fullMetadataSha256"])
        for k in ("descriptorContentKey", "descriptorRevision", "materialSlot", "featureMask"):
            self.assertNotEqual(old["orderedContentSha256"], read(dict(item, **{k: 8}))["orderedContentSha256"])
        other = dict(item, materialSlot=4)
        self.assertNotEqual(read(item, other)["orderedContentSha256"], read(other, item)["orderedContentSha256"])
        for k, bad in (("contentRevision", 0), ("frameSequence", 44), ("presentationSequence", 46), ("fallbackUsed", True)):
            with self.assertRaises(ValueError):
                read(dict(item, **{k: bad}))


def synthetic(role):
    state = window("alpha")
    state.update(run=role, studySha256=role, launchSha256=role, finalViewIdentity=dict(role="main"),
                 deterministicSeed=2713, finalMaterials=dict(count=1, orderedContentSha256="a",
                 contentRevisions=[9], fullMetadataSha256="b"))
    grids = []
    for row in state["frames"]:
        counters(row, GATHER)
        row.update(sceneRuntimeId=1, configurationRevision=2, surfaceGeneration=3, temporalEpoch=1,
                   effectTick=row["tick"]-1, samplingPhase=row["tick"], imageSha256="ppm",
                   linear={k: dict(plane="plane", grid="grid") for k in audit.linear.STAGES})
        grids.append({k: np.zeros(audit.linear.GRID, np.int64) for k in audit.linear.STAGES})
    log = "\n".join(map(line, state["frames"])).encode()
    bound = audit.rejections.bind(log, state["frames"], state["deterministicSeed"], audit.audit.TICKS)
    for row, event in zip(state["frames"], bound, strict=True):
        row.update(fallbackReasons=event["reasons"], samplingPhase=event["seed"])
    return state, grids


class EquivalenceTests(unittest.TestCase):
    def setUp(self):
        self.left, self.right = synthetic("a"), synthetic("b")
        self.row = self.right[0]["frames"][1]

    def compare(self, control=False, reader=rgb):
        with patch.object(audit.audit, "read_rgb", reader):
            return audit.compare(self.left, self.right, control)

    def test_material_and_optical_gates_are_independent(self):
        self.right[0]["finalMaterials"].update(fullMetadataSha256="other", contentRevisions=[10])
        result = self.compare()
        self.assertTrue(result["passed"])
        self.assertFalse(result["contentRevisionsExact"] or result["fullMaterialMetadataExact"])
        self.right[0]["finalMaterials"]["orderedContentSha256"] = "changed"
        result = self.compare()
        self.assertFalse(result["passed"] or result["comparable"])
        self.assertEqual(result["inputDifferences"], ["finalMaterials.orderedContentSha256"])

    def test_phase_order_history_mask_reason_and_submission_drift_fail(self):
        row = self.row
        for obj, key, gate in ((row, "samplingPhase", "phase"), (row, "temporalEpoch", "frame"),
                               (row, "jitterX", "frame"), (row, "transparentOrderHash", "order"),
                               (row, "executedObjectIdHash", "order"), (row, "sourceSceneRevision", "order"),
                               (row["sceneGI"]["sampling"], "ignoredMaskCandidates", "masks"),
                               (row["fallbackReasons"]["material"], "count", "reasons")):
            with self.subTest(key=key), patch.dict(obj, {key: obj[key]+1}):
                result = self.compare()
                self.assertFalse(result["passed"] or result["frames"][1]["checks"][gate])
        row["submission"]["executedTier"] = "Other"
        self.assertFalse(self.compare()["passed"])

    def test_compensating_work_does_not_mask_reassignment_or_missing_counters(self):
        stats, gi = self.row["sceneGI"], self.row["diffuseGI"]
        g = stats["sampling"]["gather"]
        g["probeRays"] += 1
        g["fallbackRays"] -= 1
        gi["transmissionSegments"] += 3
        stats["lightEvaluations"] -= 1
        stats["shadowVisible"] -= 1
        delta = self.compare()["frames"][1]
        self.assertFalse(delta["passed"])
        self.assertEqual(set(delta["changedWork"]), {"probeRays", "fallbackRays", "transmissionSegments",
                                                     "lightEvaluations", "shadowVisible"})
        self.assertEqual(delta["changedWork"]["transmissionSegments"], [0, 3])
        del gi["transmissionSegments"]
        with self.assertRaises(ValueError):
            self.compare()

    def test_equal_tile_sums_do_not_prove_equal_pixels(self):
        self.row["linear"]["spatial2"]["plane"] = "other"
        result = self.compare()
        self.assertEqual(result["firstDifference"], dict(tick=899, field="spatial2"))
        self.assertFalse(result["passed"])
        self.assertEqual(result["frames"][1]["stages"]["spatial2"]["changedTiles"], 0)
        self.right[1][1]["temporal"][1, 2, 0] = 1
        with self.assertRaises(ValueError):
            self.compare()

    def test_single_channel_display_change_and_repeated_launch(self):
        self.row["imageSha256"] = "other"
        def change(state, row):
            data = rgb(state, row)
            if row is self.row:
                data[3, 4, 0] += 1
            return data
        f = self.compare(reader=change)["frames"][1]
        self.assertFalse(f["passed"])
        self.assertEqual((f["differentPixels"], f["firstPixel"], f["maxChannel"]), (1, [4, 3], 1))
        self.right[0]["launchSha256"] = self.left[0]["launchSha256"]
        with self.assertRaises(ValueError):
            self.compare(reader=change)

    def test_launch_local_clock_is_not_a_cross_process_input(self):
        for row in self.right[0]["frames"]:
            row["frameSequence"] += 12
            row["diffuseGI"].update(frameSequence=row["frameSequence"], historyFrameSequence=row["frameSequence"])
        self.row["drawPlanHash"] += 1
        self.row["diffuseGI"]["exposureStateContentHash"] += 3
        self.right[0]["shaderFixtureSha256"] = "new"
        self.assertTrue(self.compare()["passed"])
        self.assertFalse(self.compare(control=True)["passed"])

    def test_identical_missing_or_stale_history_fails_even_on_matching_arms(self):
        for i in range(3):
            a, b = (s[0]["frames"][i]["diffuseGI"] for s in (self.left, self.right))
            for key, value in (("historySampled", False), ("historyCommitted", False),
                               ("historyFrameSequence", a["frameSequence"]-1), ("frameSequence", a["frameSequence"]+1)):
                with self.subTest(index=i, field=key), patch.dict(a, {key: value}), patch.dict(b, {key: value}):
                    with self.assertRaises(ValueError):
                        self.compare()

    def test_all_three_pairs_remain_and_missing_repeat_cannot_hide_trial(self):
        def read(prefix, api, shot, ledger, product):
            if prefix == "R" and shot == "hero-room":
                raise ValueError("missing window")
            return synthetic(prefix+shot)
        result = dict(reference="A", repeat="R", trial="B", backend="dx12", archives={}, isolation={},
                      shots={}, summary={}, errors=[], passed=False)
        with patch.object(audit, "checked_bytes", return_value=b"{}"), \
             patch.object(audit.capture.first, "product", return_value={}), \
             patch.object(audit, "archive", return_value=({}, {})), \
             patch.object(audit, "compare_archives", return_value=dict(passed=True)), \
             patch.object(audit, "read", side_effect=read), patch.object(audit.audit, "read_rgb", rgb):
            audit.collect(result)
        self.assertFalse(result["passed"] or result["evidenceComplete"])
        self.assertEqual([s["comparedFrames"] for s in result["summary"].values()], [12, 15, 12])
        pairs = result["shots"]["hero-room"]["comparisons"]
        self.assertTrue(pairs["reference-trial"]["passed"])
        self.assertFalse(pairs["reference-repeat"]["passed"] or pairs["repeat-trial"]["passed"])
        json.dumps(result, allow_nan=False)


if __name__ == "__main__":
    unittest.main()
