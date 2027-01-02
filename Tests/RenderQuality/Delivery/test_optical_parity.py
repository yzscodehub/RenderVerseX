"""Synthetic optical evidence controls. No capture, archived build or GPU required."""

import copy
from pathlib import Path
import sys
import unittest
from unittest.mock import patch

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
import optical_parity as tool


def features(legacy):
    result = []
    for number, phase in tool.LEGACY if legacy else tool.SPLIT:
        names = {13: tool.GI_PASSES, 9: (tool.GI_PASSES if legacy else []) + tool.REFLECTION,
                 2: ["TAAResolve"]}.get(number, [])
        result.append(dict(featureId=number, phase=phase, featureSchemaVersion=1, selected=True,
                           requirement="required", fallbackUsed=False, selectedFallbackFeatureId=0,
                           fallbackForFeatureId=0, diagnostic="", readiness=dict(compiled=True, hardwareSupported=True,
                           implementationSupported=True, pipelineReady=True, inputsReady=True, executed=True, diagnostic=""),
                           contractCompletedWithoutGraphWork=not names, graphPassNames=list(names),
                           graphPassCount=len(names), executedGraphPassCount=len(names)))
    return result


def observation(frame):
    signal = dict.fromkeys((*tool.WORK, "hits", "records", "eligible"), 10)
    signal.update(frame=frame, request=1, completion=frame+99, sequence=frame, sampled=dict(route32=0),
                  offered=True, exposure=.4)
    row = dict(name="move-120-2603", frame=frame, signal=signal, pose="move", tick=120, seed=2603,
               sceneRevision=3, cutRevision=2, historyReset=0, controls=dict(primaryRays=100, primaryHits=80),
               files={"frame.ppm": "ppm", "retrace.bin": "retrace"})
    return dict(row=row, track=[(0, 1), (1, 2)], work={"draws": 6}, passes=["TAAResolve"], path=Path(str(frame)))


def read_fixture(path, pin):
    if pin == "retrace":
        return bytes(tool.readback.HEADER.size) + np.zeros(2, dtype=tool.readback.RECORD).tobytes()
    return tool.HEADER + b"\0\0\0"


class OpticalControls(unittest.TestCase):
    def test_registration_binds_command_and_artifact(self):
        label = "spec-link-fast-vk"
        artifact = f"build/Reference/{label}/result.json"
        invocation = "capture.py " + label
        cmd = "& 'D:/Python/python.exe' -B -X utf8 Tests/RenderQuality/PathReference/Specular/" + invocation
        task = dict(id=label, command=cmd, expectedArtifact=artifact, required=True)
        receipt = dict(verificationId=label, command=cmd, artifact=artifact, exitCode=0, result="passed",
                       artifactSha256=tool.digest(b"{}"))
        feature = dict(verification=[task], evidence=[receipt])
        with patch.object(Path, "resolve", lambda p, **kwargs: p), patch.object(Path, "read_bytes", return_value=b"{}"):
            self.assertEqual(tool.bind(feature, label, invocation)[0], {})
            for change in (dict(exitCode=False), dict(result="failed"), dict(artifact="other/result.json"),
                           dict(command=cmd+" --adaptive"), dict(artifactSha256="f"*64)):
                with self.assertRaises(ValueError):
                    tool.bind(dict(feature, evidence=[dict(receipt, **change)]), label, invocation)
            with self.assertRaises(ValueError):
                tool.bind(dict(feature, evidence=[receipt, receipt]), label, invocation)
            with self.assertRaises(ValueError):
                tool.bind(feature, label, invocation+" --different-launch")

    def test_identical_flattened_passes_cannot_hide_wrong_owner(self):
        self.assertEqual(tool.owners(features(True), True), tool.owners(features(False), False))
        for legacy in (True, False):
            with self.assertRaises(ValueError):
                tool.owners(features(legacy), not legacy)
        items = features(False)
        gi, reflection = items[3:5]
        reflection["graphPassNames"].insert(0, gi["graphPassNames"].pop())
        for item in (gi, reflection):
            item["graphPassCount"] = item["executedGraphPassCount"] = len(item["graphPassNames"])
        with self.assertRaisesRegex(ValueError, "GI work"):
            tool.owners(items, False)
        for field, value in [("phase", "lighting"), ("featureId", 9.0), ("selected", 1),
                             ("fallbackUsed", True), ("executedGraphPassCount", 0), ("diagnostic", "error"),
                             ("fallbackForFeatureId", 13), ("selectedFallbackFeatureId", 9)]:
            items = features(False)
            items[4][field] = value
            with self.assertRaises(ValueError):
                tool.owners(items, False)
        for key in features(True)[3]["readiness"]:
            items = features(True)
            items[3]["readiness"][key] = "error" if key == "diagnostic" else False
            with self.subTest(readiness=key), self.assertRaises(ValueError):
                tool.owners(items, True)

    def test_receipt_and_both_history_commit_records(self):
        post = dict(taaExecuted=True, fallbackUsed=False, historyAvailableBefore=True, historySampled=True,
                    historyCandidateProduced=True, historyCommitted=True, historyAbandoned=False, historyResetReasons=0,
                    exposureExecuted=True, exposureHistoryAvailableBefore=True, exposureHistorySampled=True,
                    exposureHistoryCandidateProduced=True, exposureHistoryCommitted=True, exposureHistoryAbandoned=False,
                    exposureHistoryResetReasons=0, diagnostic="")
        receipt = dict(schemaVersion=13, available=True, graphComposed=True, backend="dx12", presented=True,
                       executionSucceeded=True, succeeded=True, requestedRecipe="deferred", resolvedRecipe="deferred",
                       quality="high", diagnostic="", postProcess=post,
                       ambientOcclusion=dict(executed=True, lightingConsumerExecuted=True, fallbackUsed=False,
                                             historyAvailableBefore=True, historySampled=True,
                                             historyCandidateProduced=True, historyCommitted=True,
                                             historyAbandoned=False, historyResetReasons=0))
        tool.verify_receipt(receipt, "dx12", post)
        for failure in (dict(historyCommitted=False), dict(historySampled=False), dict(historyAbandoned=True),
                        dict(historyResetReasons=1)):
            with self.assertRaises(ValueError):
                tool.verify_receipt(dict(receipt, ambientOcclusion={**receipt["ambientOcclusion"], **failure}),
                                    "dx12", post)
        for change in (dict(schemaVersion=12), dict(available=False), dict(graphComposed=False), dict(quality="low")):
            with self.assertRaises(ValueError):
                tool.verify_receipt(dict(receipt, **change), "dx12", post)
        for change in (dict(historyCommitted=False), dict(historyAbandoned=True), dict(exposureHistoryAbandoned=True),
                       dict(exposureHistoryCommitted=False), dict(historyResetReasons=1)):
            with self.assertRaises(ValueError):
                tool.verify_receipt(dict(receipt, postProcess=dict(post, **change)), "dx12", post)
            with self.assertRaises(ValueError):
                tool.verify_receipt(receipt, "dx12", dict(post, **change))

    def test_demo_contract_requires_both_unique_asset_identities(self):
        assets = []
        stage = {}
        for role, name, file in [("model", "grey-white-room-v1", "living_room_extended.rva"),
                                 ("environment", "grey-white-room-environment-v1", "Sky19-world.rva")]:
            key = f"Assets/AuthoredLivingRoomCooked/cooked/{name}/{file}"
            stage[key] = role
            assets.append(dict(role=role, kind=role, id=name, verified=True, loaded=True, path=str(Path("sensor") / key),
                               observedContentIdentity=dict(digest=role), expectedContentIdentity=dict(digest=role)))
        view = dict(domain="rendering", intent="demonstration", deterministicQualification=False,
                    quality="high", fixedTimeNumerator=1, fixedTimeDenominator=60)
        def verify(objects, settings):
            tool.verify_room(dict(visualContractReceipt=settings, assets=objects), Path("sensor"), stage)
        verify(assets, view)
        for indices in ((0, 0), (1, 0)):
            swapped = [dict(assets[index], **{k: assets[src][k] for k in
                            ("path", "expectedContentIdentity", "observedContentIdentity")})
                       for index, src in enumerate(indices)]
            with self.assertRaises(ValueError):
                verify(swapped, view)
        for invalid in ([assets[0]]*2, [assets[0], dict(assets[1], role="model")],
                        [dict(assets[0], kind="texture"), assets[1]], [dict(assets[0], id="other"), assets[1]]):
            with self.assertRaises(ValueError):
                verify(invalid, view)
        for change in (dict(fixedTimeDenominator=30), dict(deterministicQualification=True),
                       dict(quality="medium"), dict(intent="qualification")):
            with self.assertRaises(ValueError):
                verify(assets, dict(view, **change))

    def test_no_experimental_overrides_or_conflicting_archived_dependencies(self):
        for key in ("box", "glass", "recovery", "other"):
            doc = dict.fromkeys(tool.CAPTURE_KEYS | {key})
            with patch.object(tool, "bind", return_value=(doc, "hash")), self.assertRaisesRegex(ValueError, "overrides"):
                tool.group({}, "link", "fast", "vk")
        pin = {"source": "a"*64}
        capture = dict(pins={str(tool.ROOT / "source"): "a"*64})
        tool.check_pins(capture, dict(sources=pin, inputs=pin), dict(pins=pin))
        for index in range(3):
            tables = [pin]*3
            tables[index] = {"source": "b"*64}
            with self.assertRaises(ValueError):
                tool.check_pins(capture, dict(sources=tables[0], inputs=tables[1]), dict(pins=tables[2]))

    @patch.object(tool, "checked_bytes", side_effect=read_fixture)
    def test_geometry_route_and_optical_changes_classified_separately(self, _):
        for key in tool.readback.RECORD.names:
            with self.subTest(key=key), patch.object(tool, "record_delta", return_value={key: {"changedRecords": 1}}):
                result = tool.compare_frame(observation(20), observation(21))
                receiver = key in {"depth", "guide", "material", "weight", "route", "tag"}
                self.assertIs(result["sampledGeometry"], not receiver)
                self.assertIs(result["sameSampledInputs"], not receiver)
                self.assertIs(result["comparable"], not receiver)
                self.assertIs(result["sameSampledHistory"], key not in tool.HISTORY_FIELDS)
                self.assertIs(result["sameSampledOptics"], key not in tool.OPTICAL_FIELDS)
                self.assertFalse(result["sameSignal"])

    def test_verify_all_header_identities_before_comparison(self):
        row = observation(135)["row"]
        doc = dict(mode=3, samples=8, adaptive=True)
        with patch.object(tool.readback, "validate", return_value=copy.deepcopy(row["signal"])) as validate:
            tool.verify_signal(Path("fake"), row, doc, .4)
            validate.assert_called_once_with(Path("fake"), 135, 3, 8, True)
            for field in ("request", "sequence", "completion", "frame", "eligible", "reuse"):
                mutated = copy.deepcopy(row)
                mutated["signal"][field] += 1
                with self.assertRaises(ValueError):
                    tool.verify_signal(Path("fake"), mutated, doc, .4)

    @patch.object(tool, "checked_bytes", side_effect=read_fixture)
    def test_only_local_clocks_are_ignored(self, _):
        a, b = observation(135), observation(137)
        result = tool.compare_frame(a, b)
        self.assertTrue(result["sameSignal"] and result["sameImage"] and result["comparable"])
        self.assertNotEqual(result["before"]["completion"], result["after"]["completion"])
        for key in ("request", "hits", "active", "rays"):
            changed = copy.deepcopy(b)
            changed["row"]["signal"][key] += 1
            result = tool.compare_frame(a, changed)
            self.assertFalse(result["sameSignal"] or result["sameFullFrameCounters"])
            self.assertTrue(result["sameImage"])
        b["track"][0] = (0, 3)
        self.assertFalse(tool.compare_frame(a, b)["comparable"])
        b["row"]["seed"] += 1
        with self.assertRaises(ValueError):
            tool.compare_frame(a, b)

    def test_typed_sample_differences_including_signed_zero(self):
        records = np.zeros(3, dtype=tool.readback.RECORD)
        original = records.tobytes()
        records["scene"][0, :3] = [0, 2, -4]
        records["output"][1, 1] = -0.
        records["material"][2] = 17
        result = tool.record_delta(original, records.tobytes())
        self.assertEqual(set(result), {"scene", "output", "material"})
        self.assertEqual(result["scene"], dict(changedRecords=1, changedComponents=2, peak=4))
        self.assertEqual(result["output"]["changedComponents"], 1)
        self.assertEqual(result["material"]["peak"], 17)
        with self.assertRaises(ValueError):
            tool.record_delta(original, records.tobytes()[:-1])

    def test_image_difference_even_if_sparse_records_are_equal(self):
        a, b = observation(1), observation(2)
        def read(path, pin):
            if path == b["path"] / "frame.ppm":
                return tool.HEADER + b"\0\2\1"
            return read_fixture(path, pin)
        with patch.object(tool, "checked_bytes", side_effect=read):
            result = tool.compare_frame(a, b)
            self.assertTrue(result["sameSignal"])
            self.assertFalse(result["sameImage"])
            self.assertEqual(result["rgb8"]["differentPixels"], 1)
            self.assertEqual(result["rgb8"]["peakAbsoluteChannelError"], 2)

    def test_same_host_replay_rejects_changed_binary(self):
        doc = dict(commit="revision", backend="vulkan", mode=3, samples=8, adaptive=True, suite="quality",
                   sensor="sensor", build="spec-link-host", package="spec-link-cook-vk", stage={"program": "old"})
        with self.assertRaisesRegex(ValueError, "stage"):
            tool.compare_group(dict(doc=doc), dict(doc=dict(doc, stage={"program": "changed"})), repeat=True)

    def test_reject_forged_or_missing_quality_verdict(self):
        actual = dict(checks={f"check{i}": i != 5 for i in range(57)}, passed=False, exceptions=["check5"])
        with patch.object(tool.score, "grade", return_value=actual):
            self.assertEqual(tool.grade(actual, {}, {}, {})["passedCount"], 56)
            with self.assertRaises(ValueError):
                tool.grade(dict(actual, passed=True), {}, {}, {})
            del actual["checks"]["check2"]
            with self.assertRaises(ValueError):
                tool.grade(actual, {}, {}, {})


if __name__ == "__main__":
    unittest.main()
