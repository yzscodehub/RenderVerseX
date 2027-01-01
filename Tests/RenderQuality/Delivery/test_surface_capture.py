"""Synthetic surface cache counters and post-presentation log evidence."""
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import surface_capture as check
from test_gorge_gather import counters
from test_gorge_sampling import rgb, window


SEED = 2713


def cache(row):
    return row["sceneGI"]["sampling"]["surfaceCache"]


def observation(mode):
    state = window("alpha")
    state["run"] = mode
    for i, row in enumerate(state["frames"]):
        counters(row, check.gather.GATHER)
        row.update(sceneGISamplingFlags=193, sceneGISurfaceMode=mode)
        previous = row["frameSequence"]-1 if mode in ("verify", "reuse") else 0
        hits = (6 if mode == "verify" else 8) if previous else 0
        written = 0 if mode == "source" else 10 + check.MODES.index(mode)
        table = dict(mode=mode, generation=2**48+9, sourceFrame=previous, capacity=65536, stride=48,
                     eligible=20, queries=20 if previous else 0, hits=hits, written=written,
                     contended=20-written if written else 0, reused=7 if mode == "reuse" else 0,
                     refreshed=1 if mode == "reuse" else 0, verified=hits if mode == "verify" else int(mode == "reuse"),
                     mismatches=0, failures=0)
        row["sceneGI"]["sampling"].update(flags=193, version=3, surfaceCache=table)
        row["digest"] = "abc"[i]*64
    return state


def log(state):
    lines = []
    for row in state["frames"]:
        tick = row["tick"]-1
        c = cache(row)
        seed = (tick ^ (SEED * 0x9e3779b9)) & 0xffffffff
        lines.append(f"[21:04:05] [RENDER] [info] RVX_GI_SURFACE_RESULT frame={row['frameSequence']} "
                     f"request={row['requestId']} tick={tick} seed={seed} mode={c['mode']} "
                     f"generation={c['generation']} previous={c['sourceFrame']} raw={row['digest']}")
    return "\n".join(lines).encode()


class SurfaceTests(unittest.TestCase):
    def setUp(self):
        self.runs = {mode: observation(mode) for mode in check.MODES}
        self.reuse = self.runs["reuse"]
        self.rows = self.reuse["frames"]

    def report(self, success=False, read=rgb, repeat=False):
        def capture(run, api, mode, ledger, context):
            label = "sourceRepeat" if run.endswith("-r1") else mode
            suffix = "-r1" if label == "sourceRepeat" else ""
            self.assertEqual(run, f"surface54-window-surface-{mode}-dx12{suffix}")
            if repeat:
                self.assertEqual(mode, "source")
            state = self.runs[label]
            return state, log(state)

        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "report.json"
            args = ["audit", "--prefix", "surface54", "--backend", "dx12", "--output", str(path)]
            if repeat:
                args.append("--repeat-source")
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
            result = json.loads(path.read_text(encoding="utf8"))
            self.assertIs(result["passed"], success)
            self.assertFalse(result["visualApproval"] or result["performanceQualification"])
            return result

    def test_source_repeat_keeps_both_launches_and_all_original_limits(self):
        other = self.runs["sourceRepeat"] = observation("source")
        result = self.report(True, repeat=True)
        self.assertEqual(result["schema"], "RVX.SurfaceSourceRepeat.v1")
        self.assertEqual(list(result["observations"]), ["source", "sourceRepeat"])
        self.assertEqual(len(result["comparisons"]), 1)
        other["frames"][1]["digest"] = "f"*64
        changed = self.report(repeat=True)
        self.assertTrue(changed["evidenceComplete"])
        self.assertFalse(changed["checks"]["rawExact"])
        self.assertTrue(changed["checks"]["rgb8Exact"])

    def test_contested_writes_and_distinct_hit_counts_do_not_change_work(self):
        result = self.report(True)
        self.assertTrue(result["evidenceComplete"] and all(result["checks"].values()))
        self.assertEqual(len(result["comparisons"]), 3)
        frames = result["observations"]["reuse"]["frames"]
        self.assertEqual([r["surfaceResult"]["sourceEvidence"] for r in frames],
                         ["beforeWindow", "inWindow", "inWindow"])

    def test_same_completed_source_can_be_repeated_up_to_age_eight(self):
        for row in self.rows:
            cache(row)["sourceFrame"] = self.rows[-1]["frameSequence"]-8
        check.bind(log(self.reuse), self.rows, "reuse", SEED)
        self.assertEqual([r["surfaceResult"]["sourceAge"] for r in self.rows], [6, 7, 8])
        self.assertTrue(all(r["surfaceResult"]["sourceEvidence"] == "beforeWindow" for r in self.rows))
        for row in self.rows:
            cache(row)["sourceFrame"] -= 1
        with self.assertRaises(ValueError):
            check.bind(log(self.reuse), self.rows, "reuse", SEED)

    def test_regression_wrong_generation_or_self_reference(self):
        first = self.rows[0]["frameSequence"]
        for changes in (dict(sourceFrame=first-2), dict(sourceFrame=first+1), dict(generation=99)):
            with patch.dict(cache(self.rows[1]), changes), self.assertRaises(ValueError):
                check.bind(log(self.reuse), self.rows, "reuse", SEED)

    def test_new_generation_must_start_cold_and_cannot_revive_unseen_old_frames(self):
        first, second, third = map(cache, self.rows)
        boundary = self.rows[1]["frameSequence"]
        first["sourceFrame"] = boundary-4
        second["generation"] += 1
        third["generation"] = second["generation"]
        second["sourceFrame"] = boundary-2  # Earlier than the window, newer than the prior source.
        with self.assertRaisesRegex(ValueError, "generation transition"):
            check.bind(log(self.reuse), self.rows, "reuse", SEED)
        second.update(sourceFrame=0, queries=0, hits=0, refreshed=0, verified=0, reused=0)
        for old in (boundary-2, boundary-1):
            with patch.dict(third, sourceFrame=old), self.assertRaisesRegex(ValueError, "predates"):
                check.bind(log(self.reuse), self.rows, "reuse", SEED)
        result = self.report()
        self.assertTrue(result["evidenceComplete"])
        self.assertFalse(result["checks"]["exercised"])
        self.assertEqual(self.rows[2]["surfaceResult"]["sourceEvidence"], "inWindow")
        third.update(generation=first["generation"], sourceFrame=0, queries=0, hits=0, refreshed=0, verified=0, reused=0)
        with self.assertRaisesRegex(ValueError, "generation transition"):
            check.bind(log(self.reuse), self.rows, "reuse", SEED)

    def test_same_generation_source_can_expire_but_cannot_disappear_early(self):
        cache(self.rows[1]).update(sourceFrame=0, queries=0, hits=0, refreshed=0, verified=0, reused=0)
        with self.assertRaisesRegex(ValueError, "unexpired"):
            check.bind(log(self.reuse), self.rows, "reuse", SEED)
        cache(self.rows[0])["sourceFrame"] = self.rows[0]["frameSequence"]-8
        check.bind(log(self.reuse), self.rows, "reuse", SEED)

    def test_identical_zero_hashes_are_missing_evidence(self):
        for run in self.runs.values():
            run["frames"][0]["digest"] = "0"*64
        with self.assertRaisesRegex(ValueError, "surface irradiance"):
            check.parse_log(log(self.reuse))
        result = self.report()
        self.assertFalse(result["evidenceComplete"])
        self.assertEqual(len(result["errors"]), len(check.MODES))
        self.assertEqual(result["comparisons"], [])

    def test_cold_or_refresh_only_frames_are_not_proof_of_adoption(self):
        for changes in (dict(sourceFrame=0, queries=0, hits=0, reused=0, refreshed=0, verified=0),
                        dict(reused=0, refreshed=8, verified=8), dict(reused=8, refreshed=0, verified=0)):
            with patch.dict(cache(self.rows[0]), changes):
                result = self.report()
                self.assertTrue(result["evidenceComplete"] and result["checks"]["workExact"])
                self.assertFalse(result["checks"]["exercised"])

    def test_physical_work_raw_and_display_have_independent_failures(self):
        def altered(state, row):
            image = rgb(state, row)
            if state["run"] == "reuse" and row["tick"] == 899:
                image[0, 0, 1] += 1
            return image

        self.runs["fill"]["frames"][0]["digest"] = "f"*64
        g = self.runs["verify"]["frames"][2]["sceneGI"]["sampling"]["gather"]
        g["probeRays"] += 1
        g["fallbackRays"] -= 1
        result = self.report(read=altered)
        self.assertTrue(result["evidenceComplete"])
        for pair, key in zip(result["comparisons"], ("rawExact", "workExact", "rgb8Exact"), strict=True):
            failed = [k for f in pair["frames"] for k, ok in f["checks"].items() if not ok]
            self.assertEqual(failed, [key])

    def test_counter_contract_and_missing_evidence(self):
        for changes in (dict(mismatches=1), dict(failures=1), dict(contended=8), dict(verified=7),
                        dict(eligible=39, queries=39, contended=26), dict(mode="source"), dict(generation=True)):
            with patch.dict(cache(self.rows[1]), changes), self.assertRaises(ValueError):
                check.bind(log(self.reuse), self.rows, "reuse", SEED)
        self.rows[1]["digest"] = ""
        result = self.report()
        self.assertFalse(result["evidenceComplete"])
        self.assertTrue(result["errors"])
        self.assertEqual([p["trial"] for p in result["comparisons"]], ["fill", "verify"])

    def test_pinned_identity_and_log_schema(self):
        raw = log(self.reuse)
        first = raw.splitlines()[0]
        for bad in (first, raw+b"\n"+first, raw.replace(b"request=1", b"request=4"),
                    raw.replace(b"tick=897", b"tick=898"), raw.replace(b"frame=", b"frame=1"),
                    raw.replace(b"seed=", b"seed=1"), raw.replace(b"reuse", b"verify"),
                    raw.replace(b"generation=", b"generation=1"), raw.replace(b"previous=", b"previous=1"),
                    raw.replace(b"a"*64, b"A"*64), raw+b" extra"):
            with self.assertRaises(ValueError):
                check.bind(bad, self.rows, "reuse", SEED)


if __name__ == "__main__":
    unittest.main()
