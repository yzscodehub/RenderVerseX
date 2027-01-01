"""In-memory controls for the cross-version camera program and numerical review."""
from copy import deepcopy
import json
import struct
import unittest
from unittest.mock import patch

import numpy as np

import camera_programs as audit
from test_gi_velocity_repeat import camera


def inventory(candidate=False):
    programs = {}
    for i in range(170):
        change = candidate and i == 0
        entry = "PSMain" if i == 0 else "VSMain"
        programs[str(i)] = dict(asset=audit.ASSET if i < 2 else "Other.hlsl", entry=entry, export=entry,
            target="ps_6_0" if i == 0 else "vs_6_0", defines=[], keySha256=i, permutationSha256=i,
            codeSha256="new" if change else "old", reflectionSha256=i, runtimeIdentity=i+170*change)
    pins = {audit.inventory.HOST:"host", **{"Samples/"+str(i):str(i) for i in range(8)},
            **{str(i):str(i) for i in range(344)}}
    if candidate:
        pins["0"] = "changed"
    return pins, programs, "0"


def fragment(model=4, name=b"PSMain\0\0"):
    code = struct.pack("<8I", 0x07230203, 0, 0, 2, 0, (5 << 16) | 15, model, 1)+name
    header = bytearray(200)
    struct.pack_into("<QQ", header, 104, 200, len(code))
    return bytes(header)+code


def frame(tick):
    checks = dict.fromkeys(("matchedFrame", "sceneOrder", "unchangedDepth", "surfaceDepthCopy",
                            "cameraBuffer", "currentJitteredVP", "cameraDepth", "cameraDepthSamples", "rgb8"), True)
    vector = dict(bitDifferences=0, valueDifferences=0, signedZeroOnly=0, meanAbsPixels=[0., 0.],
                  maxAbsPixels=[0., 0.], maxL2Pixels=0.)
    return dict(tick=tick, historyLinkObserved=tick != 898, cameraInputsExact=True, changedWork={},
                changedCameraConstants=[], changedConstants=[], differentPixels=0, maxChannel=0, checks=checks,
                planes={k:dict(planeExact=True, changedTiles=0) for k in audit.PLANES},
                velocitySampleChanges=dict(cameraVelocity=vector, velocity=vector, tileOverlap={}), passed=True)


def pair(cross=False):
    return dict(reference="l", trial="r", inputDifferences=list(audit.SHADER_INPUTS) if cross else [],
                previousViewAt897Exact=True, frames=[frame(tick) for tick in audit.velocity.TICKS], passed=not cross)


def sample_data():
    data = np.zeros(3600, dtype=audit.velocity.SAMPLE)
    data["cameraDepth"] = .5
    data["cameraDepth"][-1] = 1.
    data["cameraVelocity"][:-1, 0] = 1/128
    return data


def observation():
    return dict(cameraConstants=dict(data=camera(1).tobytes().hex()), ao={"cameraDepth": {"plane":"depth"}})


class ProgramTests(unittest.TestCase):
    def test_exact_host_assets_and_single_pixel_replacement(self):
        old, candidate = inventory(), inventory(True)
        self.assertEqual(audit.isolate(old, old, "dx12")["unchangedRuntime"], 170)
        self.assertEqual(audit.isolate(old, candidate, "vulkan")["unchangedRuntime"], 169)
        for args in ((old, old, "vulkan"), (old, candidate, "dx12")):
            with self.assertRaises(ValueError):
                audit.isolate(*args)
        for name, key in (("0", "reflectionSha256"), ("0", "entry"), ("0", "keySha256"),
                          ("0", "permutationSha256"), ("0", "target"), ("1", "codeSha256"),
                          ("169", "runtimeIdentity")):
            bad = deepcopy(candidate)
            bad[1][name][key] = "wrong"
            with self.subTest(name=name, key=key), self.assertRaises(ValueError):
                audit.isolate(old, bad, "vulkan")
        for key in (audit.inventory.HOST, "Samples/5"):
            bad = deepcopy(candidate)
            bad[0][key] = "wrong"
            with self.assertRaises(ValueError):
                audit.isolate(old, bad, "vulkan")

    def test_real_spirv_entry_model_and_name_are_required(self):
        audit.pixel_entry(fragment())
        malformed = bytearray(fragment())
        struct.pack_into("<I", malformed, 220, 15)
        for blob in (fragment(0), fragment(name=b"VSMain\0\0"), fragment()[:-4],
                     fragment(name=b"PSMain!!"), malformed):
            with self.assertRaises(ValueError):
                audit.pixel_entry(blob)

    def test_header_must_be_pixel_even_if_loader_lookup_was_resealed(self):
        pins, stages, name = inventory()
        raw = bytearray(fragment())
        with patch.object(audit.inventory, "archive", return_value=(pins, stages)), \
             patch.object(audit.inventory, "loader"), patch.object(audit, "checked_bytes", return_value=raw):
            for stage in (1, 32, 17, 16):
                struct.pack_into("<I", raw, 24, stage)
                if stage == 16:
                    self.assertEqual(audit.inspect({"archive":"."}, "vulkan")[2], name)
                else:
                    with self.assertRaises(ValueError):
                        audit.inspect({"archive":"."}, "vulkan")

    def test_failed_diagnostic_must_be_complete_registered_and_replayed(self):
        python = "& 'p' -B -X utf8 Tests/RenderQuality/Delivery/"
        dest, path = "build/RVXBatch01/b-programs.json", "build/RVXBatch01/a-velocity.json"
        owner = dict(id="b-programs", required=True, expectedArtifact=dest,
                     command=python+f"camera_programs.py --before a --after b --output {dest}")
        task = dict(id="a-velocity", required=True, expectedArtifact=path,
                    command=python+f"gi_velocity_repeat.py --prefix a --count 6 --output {path}")
        record = dict(verificationId="a-velocity", result="failed", exitCode=1, command=task["command"],
                      artifact=path, artifactSha256="a"*64)
        ledger = dict(features=[dict(id="gfx-24", verification=[owner, task], evidence=[record])])
        doc = dict(schema="RVX.GorgeVelocityRepeat.v1", prefix="a", count=6, pairFrames=45, backend="vulkan",
                   passed=False, evidenceComplete=True, errors=[], diagnosticOnly=True, visualApproval=False,
                   performanceQualification=False, observations=[{}]*6, comparisons=[dict(passed=False)]*15)
        with patch.object(audit, "checked_bytes", side_effect=lambda *args: json.dumps(doc).encode()) as read:
            self.assertFalse(audit.registered(ledger, "a", "b", "a")[0]["passed"])
            read.assert_called_once_with(audit.scene.ROOT/path, record["artifactSha256"])
            for item, change in ((record, dict(exitCode=0)), (task, dict(command=task["command"]+" extra")),
                                 (doc, dict(evidenceComplete=False)), (doc, dict(count=5)), (doc, dict(passed=True))):
                with patch.dict(item, change), self.assertRaises(ValueError):
                    audit.registered(ledger, "a", "b", "a")
            with patch.object(audit.velocity, "collect", side_effect=lambda out:out.update(doc, passed=True)), \
                 self.assertRaisesRegex(ValueError, "Changed velocity audit: passed"):
                audit.replay(ledger, "a", "b", "a")


class NumericTests(unittest.TestCase):
    def test_large_error_zero_and_reversed_vectors_fail_independently(self):
        data = sample_data()
        clean = audit.accuracy(observation(), data)
        self.assertTrue(clean["summary"]["passed"])
        data["cameraVelocity"][8, 0] += 1.
        bad = audit.accuracy(observation(), data)["summary"]
        self.assertFalse(bad["passed"])
        self.assertEqual(bad["outsideLimit"], 1)
        self.assertAlmostEqual(bad["errorPixels"]["max"], 1280.)
        self.assertLess(bad["errorPixels"]["mean"], .5)
        for value in (0., -1/128):
            data["cameraVelocity"][:-1, 0] = value
            self.assertFalse(audit.accuracy(observation(), data)["summary"]["passed"])

    def test_half_pixel_is_exclusive_and_anti_alignment_cannot_hide_below_limit(self):
        data = sample_data()
        data["cameraVelocity"][:] = 0.
        with patch.object(audit.velocity, "reference", return_value=np.tile([1/2560., 0], (3600, 1))):
            result = audit.accuracy(observation(), data)["summary"]
            self.assertEqual(result["outsideLimit"], 3599)
            self.assertFalse(result["passed"])
        data["cameraVelocity"][:-1, 0] = -1/8192
        with patch.object(audit.velocity, "reference", return_value=np.tile([1/8192., 0], (3600, 1))):
            result = audit.accuracy(observation(), data)["summary"]
            self.assertEqual((result["outsideLimit"], result["oppositeToReference"]), (0, 3599))
            self.assertFalse(result["passed"])

    def test_coordinatewise_comparison_preserves_signed_zero_and_split_sites(self):
        data = sample_data()
        a = audit.accuracy(observation(), data)
        data["cameraVelocity"][1, 0] = 0
        data["cameraVelocity"][2, 0] = -1/128
        data["cameraVelocity"][3, 1] = -0.
        b = audit.accuracy(observation(), data)
        d = audit.paired_accuracy(a, b)
        self.assertEqual((d["reversed"], d["nonzeroToZero"], d["zeroToNonzero"]), (1, 1, 0))
        self.assertEqual((d["bitsEqual"], d["equal"], d["worse"], d["newlyOutside"]), (3596, 3597, 2, 2))
        self.assertEqual(audit.paired_accuracy(b, a)["improved"], 2)
        self.assertEqual(audit.paired_accuracy(b, a)["zeroToNonzero"], 1)
        data["cameraVelocity"][1, 0] = 1/256
        data["cameraVelocity"][4, 0] = 1/256
        c = audit.accuracy(observation(), data)
        detail = audit.novelty([a]*5+[b], c)
        self.assertEqual(detail["values"], dict(previouslySplit=2, unseen=2, unseenAtSplitSites=1, unseenAtStableSites=1))
        self.assertEqual(detail["bits"]["previouslySplit"], 3)
        self.assertIsNone(audit.paired_accuracy(a, dict(c, depth="new")))
        self.assertIsNone(audit.novelty([a], dict(c, data="new")))
        json.dumps(detail, allow_nan=False)

    def test_only_program_inputs_may_differ_and_rgb8_cannot_be_dropped(self):
        x = pair(True)
        self.assertTrue(audit.compact(x, True)["passed"])
        x["frames"][0].update(passed=False, differentPixels=1)
        x["frames"][0]["checks"]["rgb8"] = False
        result = audit.compact(x, True)
        self.assertFalse(result["passed"])
        info = audit.summarize([result])
        self.assertEqual(info["rgb8Only"], 1)
        self.assertEqual(info["rgb8WithExactVelocity"], 1)
        x["inputDifferences"].append("assets")
        self.assertIsNone(audit.summarize([audit.compact(x, True)])["sameInputDivergenceObserved"])
        x["inputDifferences"].remove("shaderFixtureSha256")
        with self.assertRaises(ValueError):
            audit.compact(x, True)

    def test_mismatch_is_not_constant_repetition_and_zero_tiles_are_not_equality(self):
        p = pair()
        p["passed"] = p["frames"][0]["passed"] = False
        p["frames"][0]["planes"]["cameraVelocity"].update(planeExact=False, changedTiles=0)
        s = audit.summarize([audit.compact(p, False)])
        self.assertTrue(s["sameInputDivergenceObserved"])
        self.assertFalse(s["cameraRepeatableOnAllPairs"])
        p["frames"][1]["historyLinkObserved"] = False
        with self.assertRaises(ValueError):
            audit.compact(p, False)

    def test_all_cross_pairs_keep_original_failures_and_accuracy_separate(self):
        def replay(_, before, after, label):
            runs = []
            for i in range(6):
                state = dict(run=label+str(i), launchSha256=label+str(i), studySha256=label+str(i),
                             frames=[observation() for _ in range(3)])
                runs.append(((state, [], []), [sample_data() for _ in range(3)]))
            return {}, runs, dict(passed=label == after), {}
        def study(report, _, scores):
            return dict(passed=report["passed"], accuracyPassed=True, runs=[dict(frames=[{}, {}, {}]) for _ in scores])
        result = dict(before="first", after="second", studies={}, programs={}, crossPairs=[])
        with patch.object(audit, "checked_bytes", return_value=b"{}"), \
             patch.object(audit, "replay", side_effect=replay), patch.object(audit, "study", side_effect=study), \
             patch.object(audit, "inspect", return_value={}), patch.object(audit, "isolate", return_value={}), \
             patch.object(audit.velocity.ao.capture.first, "product", return_value={}), \
             patch.object(audit.velocity.ao, "validate_digests"), \
             patch.object(audit.velocity, "compare", side_effect=lambda x,y: pair(True)):
            audit.collect(result)
        self.assertEqual((len(result["crossPairs"]), result["cross"]["pairFrames"]), (36, 108))
        self.assertTrue(result["crossExact"] and result["accuracy"]["allCrossInputsMatched"])
        self.assertTrue(result["afterPassed"] and result["evidenceComplete"])
        self.assertFalse(result["beforePassed"] or result["passed"])
        json.dumps(result, allow_nan=False)


if __name__ == "__main__":
    unittest.main()
