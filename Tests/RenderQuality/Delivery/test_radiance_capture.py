"""Synthetic physical paths, rejection counts and radiance readback digests."""
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import radiance_capture as check
from test_gorge_gather import counters
from test_gorge_sampling import rgb, window


SEED = 2713


def cache(row):
    return row["sceneGI"]["sampling"]["radianceCache"]


def populate(row, mode, cold=False):
    counters(row, check.gather.GATHER)
    row.update(sceneGISamplingFlags=321, sceneGIRadianceMode=mode)
    previous = row["frameSequence"]-1 if mode in ("verify", "reuse") and not cold else 0
    queries = 20 if previous else 0
    hits = 8 if previous else 0
    reused = 6 if mode == "reuse" and hits else 0
    refreshed = 2 if reused else 0
    verified = hits if mode == "verify" else refreshed
    write = int(mode != "source")
    collisions = 2 if mode == "verify" else write
    # 38 true first hits and visible shadows. Each non-reused eligible
    # direction adds one physical miss, so only the tail changes.
    tail = 20 - reused
    table = dict(mode=mode, generation=2**42+3, sourceFrame=previous, capacity=131072, stride=32,
                 eligible=20, queries=queries, hits=hits, written=write*tail-collisions-2*write,
                 collisions=collisions, rejected=write, overflow=write, reused=reused, refreshed=refreshed,
                 verified=verified, highResiduals=verified, tailSegments=tail, keyMisses=5 if previous else 0,
                 underfilled=4 if previous else 0, poisoned=3 if previous else 0, failures=0)
    p = row["sceneGI"]["sampling"]
    p.update(flags=321, version=4, radianceCache=table)
    row["diffuseGI"]["rays"] += tail
    p["gather"]["fallbackRays"] += tail
    row["digest"] = ("def" if reused else "abc")[row["requestId"]-1]*64


def log(state):
    lines = []
    for row in state["frames"]:
        tick = row["tick"]-1
        c = cache(row)
        seed = (tick ^ (SEED * 0x9e3779b9)) & 0xffffffff
        lines.append(f"[21:04:05] [RENDER] [info] RVX_GI_RADIANCE_RESULT frame={row['frameSequence']} "
                     f"request={row['requestId']} tick={tick} seed={seed} mode={c['mode']} "
                     f"generation={c['generation']} previous={c['sourceFrame']} raw={row['digest']}")
    return "\n".join(lines).encode()


class RadianceTests(unittest.TestCase):
    def setUp(self):
        self.runs = {mode: window("alpha") for mode in check.MODES}
        for mode, state in self.runs.items():
            state["run"] = mode
            for row in state["frames"]:
                populate(row, mode)
        self.reuse = self.runs["reuse"]
        self.rows = self.reuse["frames"]

    def report(self, success=False, read=rgb, *, full=False):
        suffix = "-full" if full else ""

        def capture(run, api, mode, ledger, context, *, full):
            self.assertEqual(run, f"radiance55-window-radiance-{mode}{suffix}-vulkan")
            self.assertEqual(full, bool(suffix))
            state = self.runs[mode]
            return state, log(state)

        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "report.json"
            args = ["audit", "--prefix", "radiance55", "--backend", "vulkan", "--output", str(path)]
            if full:
                args.append("--full")
            context = {"fixedTime": {"deterministicSeed": SEED}}
            with patch("sys.argv", args), patch.object(check, "checked_bytes", return_value=b"{}"), \
                    patch.object(check.first, "product", return_value=context), patch.object(check, "capture", capture), \
                    patch.object(check.audit, "read_rgb", read):
                if success:
                    check.main()
                else:
                    with self.assertRaises(SystemExit) as caught:
                        check.main()
                    self.assertEqual(caught.exception.code, 1)
            report = json.loads(path.read_text(encoding="utf8"))
            self.assertIs(report["passed"], success)
            self.assertEqual(report["sceneGISamplingFlags"], 320 if full else 321)
            self.assertFalse(report["visualApproval"] or report["performanceQualification"])
            return report

    def test_tail_savings_and_high_residuals_are_independent(self):
        report = self.report(True)
        self.assertTrue(report["evidenceComplete"])
        self.assertEqual(report["limits"], check.audit.LIMITS)
        self.assertTrue(report["checks"]["verify"]["workExact"])
        self.assertEqual(self.rows[0]["radianceResult"]["highResidualFraction"], 1)
        self.assertEqual([r["radianceResult"]["sourceEvidence"] for r in self.rows],
                         ["beforeWindow", "inWindow", "inWindow"])
        for f in report["comparisons"][2]["frames"]:
            self.assertEqual((f["savedTailSegments"], f["savedPhysicalRays"]), (6, 6))
            self.assertFalse(f["exact"]["raw"])
            self.assertTrue(f["checks"]["quality"])

    def test_full_arms_exclude_alpha_and_mixed_masks_are_incomplete(self):
        for state in self.runs.values():
            for row in state["frames"]:
                row["sceneGISamplingFlags"] = row["sceneGI"]["sampling"]["flags"] = 320
        self.assertTrue(self.report(True, full=True)["evidenceComplete"])
        self.assertFalse(self.report()["evidenceComplete"])
        row = self.rows[1]
        row["sceneGISamplingFlags"] = row["sceneGI"]["sampling"]["flags"] = 321
        mixed = self.report(full=True)
        self.assertFalse(mixed["evidenceComplete"])
        self.assertEqual([p["trial"] for p in mixed["comparisons"]], ["fill", "verify"])
        with self.assertRaisesRegex(ValueError, "capture selection"):
            check.capture("radiance55-window-radiance-reuse-vulkan", "vulkan", "reuse", {}, {}, full=True)

    def test_single_cold_frame_is_complete_without_proving_savings(self):
        populate(self.rows[0], "reuse", cold=True)
        report = self.report()
        self.assertTrue(report["evidenceComplete"])
        self.assertFalse(report["checks"]["reuse"]["exercised"])
        self.assertFalse(report["checks"]["reuse"]["fewerPhysicalRays"])
        self.assertIsNone(self.rows[0]["radianceResult"]["hitFraction"])

    def test_controls_have_three_independent_exact_gates(self):
        def altered(state, row):
            image = rgb(state, row)
            if state["run"] == "verify" and row["tick"] == 900:
                image[0, 0, 0] += 1
            return image

        rows = self.runs["fill"]["frames"]
        rows[0]["digest"] = "f"*64
        g = rows[1]["sceneGI"]["sampling"]["gather"]
        g["probeRays"] += 1
        g["fallbackRays"] -= 1
        report = self.report(read=altered)
        self.assertTrue(report["evidenceComplete"])
        failed = [(p["trial"], f["tick"], k) for p in report["comparisons"] for f in p["frames"]
                  for k, ok in f["checks"].items() if not ok]
        self.assertEqual(failed, [("fill", 898, "rawExact"), ("fill", 899, "workExact"),
                                  ("verify", 900, "rgb8Exact")])

    def test_per_frame_rgb8_tolerance_and_temporal_residual(self):
        def altered(state, row):
            image = rgb(state, row)
            if state["run"] == "reuse" and row["tick"] == 899:
                image[:, :, 0] += 2
            return image

        report = self.report(read=altered)
        self.assertTrue(report["evidenceComplete"])
        first, middle, last = report["comparisons"][2]["frames"]
        self.assertTrue(first["passed"] and last["passed"])
        self.assertFalse(middle["error"]["gates"]["maxBias"])
        self.assertEqual(last["temporal"]["maxChannel"], 2)

    def test_reuse_requires_matching_first_work_direct_visibility_and_non_tail_work(self):
        cache(self.rows[0]).update(eligible=19, queries=19, written=10, keyMisses=4)
        self.rows[1]["sceneGI"].update(shadowRays=37, shadowVisible=37, lightEvaluations=37)
        self.rows[1]["diffuseGI"]["hits"] += 1
        self.rows[2]["sceneGI"]["sampling"]["gather"]["probeRays"] += 1
        self.rows[2]["diffuseGI"]["rays"] += 1
        report = self.report()
        self.assertTrue(report["evidenceComplete"])
        checks = report["checks"]["reuse"]
        for field in ("sameFirstWork", "sameDirectAndVisibility", "unchangedNonTailRays"):
            self.assertFalse(checks[field])
        self.assertTrue(checks["fewerTailSegments"] and checks["fewerPhysicalRays"])

    def test_generation_and_known_source_must_qualify(self):
        for changes in (dict(generation=3), dict(sourceFrame=self.rows[1]["frameSequence"]),
                        dict(sourceFrame=self.rows[1]["frameSequence"]-9)):
            with patch.dict(cache(self.rows[1]), changes), self.assertRaises(ValueError):
                check.bind(log(self.reuse), self.rows, "reuse", SEED)
        cache(self.rows[0]).update(written=3, collisions=9)
        with self.assertRaises(ValueError):
            check.bind(log(self.reuse), self.rows, "reuse", SEED)

    def test_positive_savings_can_still_be_too_small_for_six_reused_tails(self):
        row = self.rows[1]
        cache(row)["tailSegments"] += 5
        row["diffuseGI"]["rays"] += 5
        row["sceneGI"]["sampling"]["gather"]["fallbackRays"] += 5
        report = self.report()
        self.assertTrue(report["evidenceComplete"])
        frame = report["comparisons"][2]["frames"][1]
        self.assertEqual(frame["expectedSavedTailRange"], [6, 378])
        self.assertEqual((frame["savedTailSegments"], frame["savedPhysicalRays"]), (1, 1))
        self.assertEqual([k for k, ok in frame["checks"].items() if not ok], ["tailSavingsBounded"])

    def test_savings_cannot_exceed_remaining_path_budget(self):
        # Source and exact controls trace longer transmissive tails. The
        # individual frames are valid on both sides of the paired limit.
        for extra in (372, 1):
            for mode in ("source", "fill", "verify"):
                row = self.runs[mode]["frames"][0]
                cache(row)["tailSegments"] += extra
                row["sceneGI"]["sampling"]["gather"]["fallbackRays"] += extra
                for key in ("hits", "rays", "transmissionSegments"):
                    row["diffuseGI"][key] += extra
            report = self.report(success=extra == 372)
            self.assertTrue(report["evidenceComplete"])
            self.assertIs(report["checks"]["reuse"]["tailSavingsBounded"], extra == 372)

    def test_hit_and_transmission_drift_despite_equal_ray_and_tail_savings(self):
        self.rows[0]["diffuseGI"]["hits"] += 1
        for mode, run in self.runs.items():
            if mode != "reuse":
                run["frames"][1]["diffuseGI"]["hits"] += 7
            run["frames"][2]["diffuseGI"]["hits"] += 1
        self.rows[2]["diffuseGI"]["transmissionSegments"] = 1
        report = self.report()
        self.assertTrue(report["evidenceComplete"])
        frames = report["comparisons"][2]["frames"]
        self.assertEqual([f["savedPhysicalHits"] for f in frames], [-1, 7, 0])
        self.assertEqual([f["checks"]["hitSavingsBounded"] for f in frames], [False, False, True])
        self.assertFalse(frames[2]["checks"]["transmissionNotIncreased"])

    def test_branch_increases_cannot_cancel_in_the_total(self):
        for row, delta in zip(self.rows, (1, -7, 0), strict=True):
            g = row["sceneGI"]["sampling"]["gather"]
            g["probeRays"] += delta
            g["fallbackRays"] -= delta
        report = self.report()
        self.assertTrue(report["evidenceComplete"])
        first, second, last = report["comparisons"][2]["frames"]
        self.assertFalse(first["checks"]["probeRaysNotIncreased"])
        self.assertFalse(second["checks"]["fallbackRaysNotIncreased"])
        self.assertTrue(last["passed"])

    def test_too_many_saved_misses_or_transmissions_are_rejected(self):
        for mode, run in self.runs.items():
            first, second, _ = run["frames"]
            second["diffuseGI"]["hits"] += 1
            if mode != "reuse":
                # Seven deleted misses for six terminated directions.
                cache(first)["tailSegments"] += 1
                first["diffuseGI"]["rays"] += 1
                first["sceneGI"]["sampling"]["gather"]["fallbackRays"] += 1
                # One deleted transmission despite no deleted hit.
                second["diffuseGI"]["transmissionSegments"] += 1
        report = self.report()
        self.assertTrue(report["evidenceComplete"])
        first, second, _ = report["comparisons"][2]["frames"]
        self.assertEqual(first["savedTailMisses"], 7)
        self.assertEqual(second["savedTransmissionSegments"], 1)
        self.assertEqual([k for k, ok in first["checks"].items() if not ok], ["missSavingsBounded"])
        self.assertEqual([k for k, ok in second["checks"].items() if not ok], ["transmissionSavingsBounded"])

    def test_query_write_and_tail_conservation(self):
        for changes in (dict(highResiduals=3), dict(underfilled=3), dict(collisions=7), dict(verified=1),
                        dict(written=17), dict(failures=1), dict(tailSegments=13), dict(tailSegments=15)):
            with self.subTest(changes=changes), patch.dict(cache(self.rows[1]), changes), self.assertRaises(ValueError):
                check.bind(log(self.reuse), self.rows, "reuse", SEED)

    def test_invalid_evidence_retains_the_other_comparisons(self):
        raw = log(self.reuse)
        for bad in (raw.splitlines()[0], raw+b"\n"+raw, raw.replace(b"seed=", b"seed=1"),
                    raw.replace(b"RADIANCE", b"SURFACE"), raw.replace(b"reuse", b"verify"),
                    raw.replace(b"previous=", b"previous=1"), raw.replace(b"tick=897", b"tick=898")):
            with self.assertRaises(ValueError):
                check.bind(bad, self.rows, "reuse", SEED)
        self.rows[0]["digest"] = "0"*64
        report = self.report()
        self.assertFalse(report["evidenceComplete"])
        self.assertTrue(report["errors"])
        self.assertEqual(report["checks"], {})
        self.assertEqual([p["trial"] for p in report["comparisons"]], ["fill", "verify"])


if __name__ == "__main__":
    unittest.main()
