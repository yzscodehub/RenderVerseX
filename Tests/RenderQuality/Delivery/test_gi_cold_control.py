"""In-memory controls for direct fallback at a private camera transition."""
from copy import deepcopy
from pathlib import Path
import struct
import unittest
from unittest.mock import patch

import numpy as np

import gi_cold_control as cold


def archived(platform):
    backend, keys = {"DX12": (3, (0x6dddc532847d7e3d, 0xd23337f1cb266e5a)),
                     "Vulkan": (4, (0x4cc4fc942fe55c6a, 0xb1fdc2d2db91186d))}[platform]
    before = {str(i):dict(asset="other", runtimeIdentity=i) for i in range(168)}
    headers = {}
    for asset, key in zip((cold.programs.COMPUTE[0], cold.programs.ADAPTIVE_PLAN), keys, strict=True):
        name = f"Tests/Fixtures/Gfx25CandidateShaders/{platform}/{platform}/{key:016x}.rvxshader"
        before[name] = dict(asset=asset, entry="CSMain", target="cs_6_0", export="CSMain", defines=[],
                            keySha256=key, codeSha256="old", reflectionSha256="reflection",
                            permutationSha256="none", runtimeIdentity=key)
        data = headers[name] = bytearray(204)
        struct.pack_into("<6I", data, 8, 2, 0x01020304, 200, backend, 32, 0)
        struct.pack_into("<QQ", data, 40, 17, key)
        for j in range(4):
            struct.pack_into("<QQ", data, 72+16*j, 200+j, 1)
    after = deepcopy(before)
    for name in headers:
        after[name].update(codeSha256="new", runtimeIdentity="updated"+name)
    return before, after, headers


def work():
    full = dict(receivers=100, tracedReceivers=100, directions=100, physicalRays=247,
                physicalHits=193, transportRays=233, lightEvaluations=32, shadowRays=14, shadowVisible=7,
                sharedReceivers=0, segmentLimit=64, transmissionSegments=None)
    probe = dict(full, activeProbes=0, plannedProbes=0, probeDirections=0, probeRays=0, gatheredReceivers=0,
                 fallbackReceivers=100, plannedFallback=100, resolvedFallback=100, physicalFallback=100,
                 fallbackRays=247, invalidPlans=0, transmissionSegments=8)
    row = dict(sceneGI=dict(sampling=dict(adaptive=dict.fromkeys(
        ("sourceFrame", "plannedQuads", "testedQuads", "safeQuads", "sharedQuads"), 0))),
        pairEvidence=dict(count=0), adaptiveResult=dict(actualOmissions=0))
    return full, probe, row


class ColdTests(unittest.TestCase):
    def test_both_plan_loaders_and_only_two_code_sections(self):
        for platform in ("DX12", "Vulkan"):
            old, new, headers = archived(platform)
            archive = Path(), headers
            def delta():
                with patch.object(cold.programs, "adaptive_inventory", side_effect=(old, new)), \
                     patch.object(cold, "checked_bytes", side_effect=lambda path, data: data):
                    return cold.program_delta(archive, archive, platform)["passed"]
            self.assertTrue(delta())
            name = next(iter(headers))
            new["0"]["runtimeIdentity"] += 1
            self.assertFalse(delta())
            new["0"] = old["0"]
            new[name]["reflectionSha256"] = "other"
            self.assertFalse(delta())
            struct.pack_into("<Q", headers[name], 40, 16)
            with self.assertRaises(ValueError):
                delta()

    def test_cold_fallback_is_exact_not_similarity(self):
        full, trial, row = work()
        with patch.object(cold.capture, "work", side_effect=(trial, full)):
            self.assertTrue(cold.cold_work(cold.REUSE, row, {})["passed"])
        self.assertIsNone(full["transmissionSegments"])
        with patch.object(cold.capture, "work", side_effect=(dict(trial, transmissionSegments=None), full)):
            self.assertFalse(cold.cold_work(cold.REUSE, row, {})["passed"])
        for key in (*cold.PHYSICAL, "activeProbes", "probeDirections", "probeRays", "physicalFallback",
                    "resolvedFallback", "fallbackRays", "invalidPlans"):
            bad = dict(trial)
            bad[key] += 1
            with patch.object(cold.capture, "work", side_effect=(bad, full)):
                self.assertFalse(cold.cold_work(cold.BASE, row, {})["passed"], key)
        row["adaptiveResult"]["actualOmissions"] = 2
        with patch.object(cold.capture, "work", side_effect=(trial, full)):
            self.assertFalse(cold.cold_work(cold.REUSE, row, {})["passed"])

    def test_missing_transmissions_are_not_zero(self):
        def check(values):
            frames = {arm:dict(after=dict(transmissionSegments=n), cold=dict(checks={}, passed=True))
                      for arm,n in zip((cold.BASE, cold.OBSERVE, cold.REUSE), values, strict=True)}
            return cold.transmission_check(frames)["passed"]
        self.assertTrue(check([0, 0, 0]))
        self.assertFalse(check([None, None, None]))
        self.assertFalse(check([8, 8, None]))
        self.assertFalse(check([False, 0, 0]))
        self.assertFalse(check([8, 8, 9]))

    def test_identical_grid_sums_and_small_rgb_error_do_not_prove_equality(self):
        x = dict(imageSha256="a", linear={k:dict(plane=k) for k in cold.stages.STAGES})
        y = deepcopy(x)
        y.update(imageSha256="b")
        y["linear"]["raw"]["plane"] = "changed"
        grids = {k:np.ones(cold.stages.GRID, dtype="<i8") for k in cold.stages.STAGES}
        src = np.zeros((32,32,3), np.uint8)
        dst = src.copy()
        dst[0,0,0] = 1
        value = cold.optics(x, y, grids, grids, src, dst)
        self.assertFalse(value["rawExact"] or value["rgb8Exact"])
        self.assertTrue(value["rgb8"]["passed"])
        self.assertEqual(value["planes"]["raw"]["changedTiles"], 0)
        self.assertTrue(value["planes"]["spatial1"]["planeExact"])

    def test_noncut_must_preserve_sources_even_if_temporal_differs(self):
        row = dict(tick=116, cutViewHex="view", cameraCutRevision=2, cameraCutProbe="offset-v2",
                   linear=dict(raw="raw", temporal="old"))
        state = dict(runs={cold.BASE:dict(frames=[row])}, quads={})
        trial = deepcopy(state)
        y = trial["runs"][cold.BASE]["frames"][0]
        y["linear"]["temporal"] = "new"
        _, counts, _ = work()
        for expected in (True, False):
            with patch.object(cold.strata, "match_frame", return_value=dict(before=counts, after=counts, checks={})):
                checks = cold.matches(cold.BASE, 0, state, trial)["checks"]
                self.assertEqual(checks["raw"], expected)
            y["linear"]["raw"] = "different"

    def test_registered_data_compares_json_keys_and_values(self):
        cold.same_record({109: {"age":1}}, {"109":{"age":1}}, "depth")
        with self.assertRaises(ValueError):
            cold.same_record({109: {"age":1}}, {"109":{"age":True}}, "depth")

    def test_scripted_window_keeps_old_gates_and_post_cut_regressions(self):
        def side(version):
            runs = {}
            for arm in cold.strata.ARMS:
                rows = [dict(tick=t, cutViewHex=str(t % 10), value=int(arm != cold.FULL) *
                             ((0 if version else 9) if t in cold.window.CUTS else
                              (2 if version and t == 116 else 1))) for t in cold.window.TICKS]
                runs[arm] = dict(frames=rows, passes={}, deterministicSeed=7, finalViewIdentity=1)
            return dict(runs=runs, planes={k:[None]*16 for k in runs},
                        status=dict(grids={t:dict(depth=t, age=t) for t in cold.depth.GRIDS},
                                    checks=dict(inputsAndWork=True), windowPassed=False, depthPassed=True))

        overrides = {}
        def matched(arm, index, *args):
            tick = cold.window.TICKS[index]
            changed = arm != cold.FULL and tick in cold.window.CUTS
            count, valid = overrides.get((arm, tick), (8, True))
            return dict(tick=tick, checks={"frame":True}, cold=dict(passed=valid, wasActive=True, checks=dict(physical=valid)),
                        after=dict(transmissionSegments=count if arm != cold.FULL else None),
                        additional=dict(physicalRays=80 if changed else 0, directions=32 if changed else 0))

        def optics(x, y, *_):
            error = abs(x["value"]-y["value"])
            raw = not error or x["tick"] == 116
            return dict(planes={k: dict(planeExact=raw if j < 3 else not error)
                               for j,k in enumerate(cold.stages.STAGES)},
                        rgb8=dict(values=dict.fromkeys(cold.audit.LIMITS, error), passed=not error),
                        rgb8Exact=not error, allPlanesExact=not error, rawExact=raw)

        with patch.object(cold.repeat, "independent"), patch.object(cold.audit, "matched_inputs", return_value=[]), \
             patch.object(cold.audit, "read_rgb"), patch.object(cold, "matches", side_effect=matched), \
             patch.object(cold, "optics", side_effect=optics):
            a, b = side(False), side(True)
            result = cold.compare_shot(a, b, True)
            self.assertTrue(result["experimentPassed"])
            self.assertFalse(result["passed"])
            arm = result["arms"][cold.REUSE]
            self.assertTrue(arm["improved"])
            self.assertEqual(arm["extraCutRays"], 160)
            self.assertEqual(arm["regressions"]["mae"], [116])
            self.assertEqual(arm["changedAfterCut"]["temporal"], [116])
            # Only one candidate transmission count drifts at the first cut.
            overrides[cold.REUSE, 109] = (9, True)
            mismatch = cold.compare_shot(a, b, True)
            self.assertFalse(mismatch["experimentPassed"])
            self.assertTrue(mismatch["comparable"])
            self.assertFalse(mismatch["transmissionAgreement"][109]["passed"])
            self.assertTrue(mismatch["transmissionAgreement"][115]["passed"])
            self.assertEqual(mismatch["transmissionAgreement"][109]["counts"][cold.REUSE], 9)
            for k in (cold.BASE, cold.OBSERVE, cold.REUSE):
                group = mismatch["arms"][k]
                self.assertFalse(group["coldWork"])
                self.assertTrue(group["maeReduced"])
                self.assertIsNone(group["improved"])
            overrides.clear()
            overrides[cold.BASE, 115] = (8, False)
            failed = cold.compare_shot(a, b, True)
            self.assertFalse(failed["experimentPassed"])
            self.assertTrue(failed["arms"][cold.BASE]["maeReduced"])
            self.assertIsNone(failed["arms"][cold.BASE]["improved"])
            self.assertIsNone(failed["arms"][cold.REUSE]["improved"])
            overrides.clear()
            # A lower RGB8 error still cannot substitute for exact raw irradiance.
            b["runs"][cold.REUSE]["frames"][4]["value"] = 1
            nonexact = cold.compare_shot(a, b, True)
            self.assertFalse(nonexact["experimentPassed"])
            self.assertTrue(nonexact["arms"][cold.REUSE]["maeReduced"])
            self.assertIsNone(nonexact["arms"][cold.REUSE]["improved"])
            b["runs"][cold.REUSE]["frames"][4]["value"] = 0
            b["runs"][cold.FULL]["frames"][1]["value"] += 1
            drift = cold.compare_shot(a, b, True)
            self.assertFalse(drift["comparable"])
            self.assertTrue(drift["arms"][cold.BASE]["maeReduced"])
            self.assertIsNone(drift["arms"][cold.BASE]["improved"])


if __name__ == "__main__":
    unittest.main()
