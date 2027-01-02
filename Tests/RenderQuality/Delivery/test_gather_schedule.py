"""Synthetic same-work and sealed shader controls for compact GI fallback scheduling."""
from copy import deepcopy
import json
from pathlib import Path
import struct
import tempfile
import unittest
from unittest.mock import patch

import gather_schedule as check
from test_gorge_sampling import rgb, window
from test_gorge_gather import counters
from test_radiance_capture import populate


def programs():
    def entry(asset, name):
        return dict(asset=asset, entry=name, runtimeIdentity="same", **{key:"old" for key in check.FIELDS})

    before = {str(k):entry("legacy","other") for k in range(153)}
    for asset in check.STAGES:
        for name in check.ENTRIES:
            before[asset+name] = entry(asset, name)
    after = deepcopy(before)
    for item in after.values():
        if item["asset"] in check.STAGES:
            item["codeSha256"] = "changed"
    return before, after


def observations(variant):
    left = window("alpha")
    for row in left["frames"]:
        if variant == "gather-alpha":
            counters(row, check.gather.GATHER)
        else:
            populate(row, "source")
            row["radianceResult"] = dict(raw=row["digest"])
    timing = {k:dict(p50Ms=12.0) for k in ("trace","total","terminal")}
    base = dict(environment=dict(seed=2713), finalWork={"rays":123}, timing=timing)
    right, trial = deepcopy(left), deepcopy(base)
    right.update(shaderFixtureSha256="changed", shaderInventorySha256="changed")
    trial["timing"]["trace"]["p50Ms"] = 11.0
    return (left, base), (right, trial)


class TestSchedule(unittest.TestCase):
    def test_standard_release_retains_every_prior_program(self):
        original, alternate = programs()
        self.assertEqual(check.original_code(original, deepcopy(original)), 165)
        with self.assertRaises(ValueError):
            check.original_code(original, alternate)
        with self.assertRaises(ValueError):
            check.bytecode(original, original)
        for field in (*check.FIELDS, "asset", "entry", "runtimeIdentity"):
            case = deepcopy(original)
            case["0"][field] = "other-program"
            with self.subTest(field=field), self.assertRaises(ValueError):
                check.original_code(original, case)

    def test_identity_covers_the_entire_runtime_header(self):
        data = bytearray(216)
        struct.pack_into("<8s", data, 0, b"RVXSHD2\0")
        struct.pack_into("<I", data, 16, 200)
        struct.pack_into("<Q", data, 32, len(data))

        def sealed(buffer):
            struct.pack_into("<Q", buffer, 64, check.payload_hash(buffer))
            return check.runtime_identity(buffer)

        data[56] = 1
        original = sealed(data)
        data[56] = 2
        self.assertEqual(original, sealed(data))
        for offset in (8, 12, 20, 24, 28, 40, 48, 72, 136, 199, 200):
            with self.subTest(offset=offset):
                changed = bytearray(data)
                changed[offset] ^= 1
                self.assertNotEqual(original, sealed(changed))
        data[64] ^= 1
        with self.assertRaises(ValueError):
            check.runtime_identity(data)

    def test_invalid_defaults_keep_the_dedicated_report(self):
        with tempfile.TemporaryDirectory() as root:
            path = Path(root) / "result.json"
            args = ["check", "--before", "same", "--after", "same", "--backend", "dx12",
                    "--verify-original", "--output", str(path)]
            with patch("sys.argv", args), self.assertRaises(SystemExit):
                check.main()
            report = json.loads(path.read_text(encoding="utf8"))
            self.assertEqual(report["schema"], "RVX.GatherDefaultPrograms.v1")
            self.assertEqual(report["programsVerified"], 0)
            self.assertFalse(report["passed"] or report["evidenceComplete"])

    def test_only_twelve_stage_payloads_can_change(self):
        before, after = programs()
        self.assertEqual(len(check.bytecode(before, after)), 12)
        for key in check.FIELDS:
            for name in ("0", check.RADIANCE+"DiffuseGIRayGen"):
                edit = "old" if name != "0" and key == "codeSha256" else "unexpected"
                with self.subTest(name=name,key=key), patch.dict(after[name], {key:edit}), self.assertRaises(ValueError):
                    check.bytecode(before, after)
        del before["0"], after["0"]
        with self.assertRaises(ValueError):
            check.bytecode(before, after)

    @patch.object(check.audit, "read_rgb", rgb)
    def test_work_has_to_match_even_if_the_trace_is_faster(self):
        for arm in check.VARIANTS:
            earlier, later = observations(arm)
            measured = check.clocks(earlier[1], later[1])
            self.assertTrue(measured["finalTimedWorkMatched"])
            self.assertTrue(check.compare(arm, earlier[0], later[0])["opticalPassed"])
            self.assertEqual(measured["observedP50DeltaMs"]["trace"], -1.0)
            row = later[0]["frames"][2]
            for obj, key in ((row["diffuseGI"], "rays"), (row["sceneGI"]["sampling"]["gather"], "probeRays"),
                             (row, "sourceSceneRevision")):
                with self.subTest(arm=arm,key=key), patch.dict(obj, {key:obj[key]+1}):
                    self.assertFalse(check.compare(arm, earlier[0], later[0])["opticalPassed"])
            for field in ("rays", "lighting", "raster", "finalDraws", "lightContentKey"):
                with self.subTest(arm=arm,field=field), patch.dict(later[1]["finalWork"], {field:17}):
                    self.assertFalse(check.clocks(earlier[1], later[1])["finalTimedWorkMatched"])
            later[1]["environment"]["seed"] += 1
            with self.assertRaises(ValueError):
                check.clocks(earlier[1], later[1])

    def test_reject_a_different_last_submission_or_presentation(self):
        detail = dict(firstSourceFrameSequence=501, lastSourceFrameSequence=800)
        for values in ((799,800), (800,799), (801,801)):
            with self.subTest(values=values), self.assertRaises(ValueError):
                check.final_work(dict(submittedFrameSequence=values[0], presentedFrameSequence=values[1]),
                                 detail, {}, "gather-alpha")

    def test_raw_and_display_are_independent(self):
        arm = "radiance-source"
        (a, _), (b, _) = observations(arm)
        with patch.object(check.audit, "read_rgb", rgb), patch.dict(b["frames"][1]["radianceResult"], raw="b"*63+"f"):
            checks = check.compare(arm,a,b)["frames"][1]["checks"]
            self.assertTrue(checks["rgb8Exact"])
            self.assertFalse(checks["rawExact"])

        def changed(state, row):
            image = rgb(state, row)
            if state is b:
                image[0,0,1] += 1
            return image

        with patch.object(check.audit, "read_rgb", changed):
            checks = check.compare(arm,a,b)["frames"][1]["checks"]
            self.assertFalse(checks["rgb8Exact"])
            self.assertTrue(checks["rawExact"])


if __name__ == "__main__":
    unittest.main()
