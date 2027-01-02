"""Synthetic rejections for the independent Shipping World test. Never launches an executable."""
from copy import deepcopy
import json
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch
from xml.etree import ElementTree

import verify_world_draw as check


def shipping_junit(smoke_output, *, other_output=None):
    suite = ElementTree.Element("testsuite", disabled="0")
    for name in sorted(check.SHIPPING_TESTS):
        case = ElementTree.SubElement(suite, "testcase", name=name, status="run")
        ElementTree.SubElement(case, "system-out").text = (
            smoke_output if name == check.SMOKE_TEST else other_output
        )
    return suite


class SuiteReceipt(unittest.TestCase):
    def setUp(self):
        self.root = Path(self.enterContext(TemporaryDirectory())).resolve()
        self.tree = self.root / "build" / check.PRESET
        self.fixture = self.tree / "Tests/Shipping/ShippingFixtures/Release"
        self.program = self.tree / "Tests/ShippingConsumer/Release/RVXShippingConsumer.exe"
        self.enterContext(patch.multiple(check, ROOT=self.root, TREE=self.tree,
                                         FIXTURE=self.fixture, PROGRAM=self.program))
        self.head = "1" * 40
        self.fingerprint = dict(algorithm="sha256:path-state-content-v1", digest="a" * 64, fileCount=10)
        self.source = self.enterContext(patch.object(check, "working_source_fingerprint",
                                                     return_value=self.fingerprint.copy()))
        self.enterContext(patch.object(subprocess, "check_output", return_value=self.head + "\n"))
        self.run_id = "2" * 32
        directory = self.root / "build/Verification"
        self.pointer_path = directory / "RequiredSuite.lane.shipping.latest.json"
        self.receipt_path = directory / f"RequiredSuite.{self.run_id}.json"
        self.report_path = self.tree / "BuildTruth/RequiredSuite.lane.shipping.json"
        self.junit_path = self.tree / "BuildTruth/JUnit.lane.shipping.xml"
        self.write(self.program, b"shipping consumer")
        self.binary = check.digest(self.program.read_bytes())
        self.junit = shipping_junit(check.SMOKE_BINARY_MARKER + self.binary)
        self.artifacts = [self.fixture / name for name in (
            "shipping-fixture-receipt.json", "shipping-smoke.json"
        )]
        for path in self.artifacts:
            self.write(path, b"{}")
        self.request = dict(configuration="Release", configurePreset=check.PRESET, buildPreset=check.PRESET,
                            testPreset=check.PRESET+"_shipping", buildTargets=["RVXValidationShipping"],
                            requiredLabel=check.SUITE, expectedTestCount=5)
        self.selected = sorted(check.SHIPPING_TESTS)
        self.report = dict(schema="RVX.RequiredSuite.Report", schemaVersion=1, status="passed",
                           runId=self.run_id, buildDir=str(self.tree), sourceCommit=self.head,
                           sourceFingerprintBefore=self.fingerprint, sourceFingerprintAfter=self.fingerprint,
                           selectedTests=self.selected, junitPath=str(self.junit_path), **self.request)
        self.receipt = dict(
            schema="RVX.Verification.RequiredSuiteReceipt", schemaVersion=3, runId=self.run_id,
            immutableReceiptPath=self.relative(self.receipt_path), requiredLabel=check.SUITE,
            request=dict(self.request, buildDir=self.relative(self.tree)), selectedTests=self.selected,
            source=dict(commit=self.head, fingerprintBefore=self.fingerprint, fingerprintAfter=self.fingerprint),
            semanticArtifacts=[self.evidence(path) for path in self.artifacts],
            junit=dict(outcome=dict(testCaseCount=5, failureCount=0, errorCount=0, skippedCount=0,
                                    notRunCount=0, disabledSuiteCount=0)),
        )
        self.pointer = dict(schema="RVX.Verification.ImmutableReceiptPointer", schemaVersion=1,
                            receiptKind="RequiredSuite", runId=self.run_id,
                            immutableReceiptPath=self.relative(self.receipt_path))
        self.publish()

    def relative(self, path):
        return path.relative_to(self.root).as_posix()

    def evidence(self, path):
        return dict(path=self.relative(path), sha256=check.digest(path.read_bytes()))

    @staticmethod
    def write(path, data):
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data if isinstance(data, bytes) else json.dumps(data).encode())

    def publish(self):
        self.write(self.junit_path, ElementTree.tostring(self.junit))
        self.receipt["junit"].update(self.evidence(self.junit_path))
        self.report["junitSha256"] = self.receipt["junit"]["sha256"]
        self.write(self.report_path, self.report)
        self.receipt["report"] = self.evidence(self.report_path)
        self.publish_receipt()

    def publish_receipt(self):
        self.write(self.receipt_path, self.receipt)
        self.pointer["immutableReceiptSha256"] = check.digest(self.receipt_path.read_bytes())
        self.write(self.pointer_path, self.pointer)

    def test_current_required_suite_can_be_verified_without_a_task_ledger(self):
        self.assertEqual(check.suite_context(), (self.head, self.pointer["immutableReceiptSha256"], self.binary))

    def test_invalid_pointer_identity_fails(self):
        for key, value in (("runId", "../outside"), ("schemaVersion", True), ("receiptKind", "BuildTruth"),
                           ("immutableReceiptPath", "build/Verification/RequiredSuite.other.json"),
                           ("immutableReceiptSha256", None)):
            with self.subTest(key=key):
                self.write(self.pointer_path, dict(self.pointer, **{key:value}))
                with self.assertRaises(ValueError):
                    check.suite_context()

    def test_changed_receipt_or_suite_artifacts_fail(self):
        for path in (self.receipt_path, self.report_path, self.junit_path, *self.artifacts):
            with self.subTest(path=path):
                original = path.read_bytes()
                self.write(path, original + b" ")
                with self.assertRaisesRegex(ValueError, "Different bytes"):
                    check.suite_context()
                self.write(path, original)
        with self.subTest("missing pointer"):
            self.pointer_path.unlink()
            with self.assertRaises(FileNotFoundError):
                check.suite_context()

    def test_receipt_request_revision_and_fingerprint_must_match(self):
        original = deepcopy(self.receipt)
        for key, value in (("testPreset", "test"), ("buildPreset", "wrong"), ("configuration", "Debug"),
                           ("buildDir", "other"), ("expectedTestCount", 4),
                           ("buildTargets", ["other"]), ("requiredLabel", "suite.other")):
            with self.subTest(key=key):
                self.receipt = deepcopy(original)
                self.receipt["request"][key] = value
                self.publish_receipt()
                with self.assertRaises(ValueError):
                    check.suite_context()
        for key, value in (("commit", "3" * 40), ("fingerprintAfter", dict(self.fingerprint, fileCount=99))):
            with self.subTest(key=key):
                self.receipt = deepcopy(original)
                self.receipt["source"][key] = value
                self.publish_receipt()
                with self.assertRaises(ValueError):
                    check.suite_context()
        self.receipt = original
        self.publish_receipt()
        self.source.return_value = dict(self.fingerprint, digest="b" * 64)
        with self.assertRaisesRegex(ValueError, "Current product source differs"):
            check.suite_context()

    def test_receipt_does_not_authorize_wrong_report_or_junit(self):
        self.report["status"] = "failed"
        self.publish()
        with self.assertRaisesRegex(ValueError, "Unexpected status"):
            check.suite_context()
        self.report["status"] = "passed"
        other = next(item for item in self.junit.iter("testcase") if item.get("name") != check.SMOKE_TEST)
        ElementTree.SubElement(other, "skipped")
        self.publish()
        with self.assertRaisesRegex(ValueError, "JUnit did not pass"):
            check.suite_context()

    def test_noncanonical_evidence_paths_and_null_hashes_fail(self):
        original = deepcopy(self.receipt)
        for key in ("report", "junit"):
            for field, value in (("path", f"somewhere-else/{key}"), ("sha256", None)):
                with self.subTest(key=key, field=field):
                    self.receipt = deepcopy(original)
                    self.receipt[key][field] = value
                    self.publish_receipt()
                    with self.assertRaises(ValueError):
                        check.suite_context()

    def test_world_inputs_keep_their_registered_command_and_bytes(self):
        path = self.root / "build/RVXBatch01/world.json"
        self.write(path, {"passed":True})
        plan = dict(id="ship09-world", required=True, command="world",
                    expectedArtifact=self.relative(path))
        entry = dict(verificationId=plan["id"], command=plan["command"], artifact=plan["expectedArtifact"],
                     artifactSha256=check.digest(path.read_bytes()), result="passed", exitCode=0)
        index = dict(schema="RVX.RenderEvidence", schemaVersion=1, verification=[plan], evidence=[entry])
        self.write(self.root / "build/Verification/RenderEvidence.json", index)
        scripts = Path(__file__).resolve().parents[2] / "Scripts"
        with patch.object(sys, "path", [str(scripts), *sys.path]), self.assertRaisesRegex(
            ValueError, "Unexpected model report path"
        ):
            check.verify({}, path.with_name("unexpected.json"))
        self.assertEqual(check.registered(index, plan["id"]), (entry, {"passed":True}))
        with self.assertRaisesRegex(ValueError, "Unexpected command"):
            check.registered(dict(index, evidence=[dict(entry, command="different")]), plan["id"])
        self.write(path, {"passed":False})
        with self.assertRaisesRegex(ValueError, "Different bytes"):
            check.registered(index, plan["id"])


def model():
    def frame(n, capture):
        row = dict.fromkeys(check.FIELDS, 1)
        return dict(row, frameSequence=n, submitted=n, presented=n, captureId=capture)
    warmup = dict(frame(1, 0), directDraws=0, executedDraws=0, objectCount=0)
    empty = dict(frame(2, 1), directDraws=0, executedDraws=0, objectCount=0)
    draws = [frame(i, 2 if i == 12 else 0) for i in range(5, 13)]
    return dict(schema="RVX_SHIPPING_WORLD_DRAW", schemaVersion=2, mode="model", preset=check.PRESET,
                frames=8, width=320, height=180, quality="Low", renderPath="Direct",
                requestedBackend="DX12", actualBackend="DX12", fallbackUsed=False, softwareAdapter=False,
                softwareAdapterAllowed=False, cookedLoadSucceeded=True, sourceLoadRejected=True, shutdownClean=True,
                model="cooked://R7Triangle.rva", shaderProvider="CookedShaderArtifactV2",
                adapterName="hardware", shaderLoads=3, shaderPixelLoads=1, shaderVertexLoads=1,
                adoption=dict(dict.fromkeys(check.ADOPTION, 1), firstPresented=4), warmup=warmup, empty=empty, draws=draws)


class DrawProof(unittest.TestCase):
    def test_shipping_smoke_junit_must_bind_the_current_executable(self):
        def junit(*cases):
            suite = shipping_junit(None)
            smoke_case, = [case for case in suite if case.get("name") == check.SMOKE_TEST]
            suite.remove(smoke_case)
            for name, output in cases:
                case = ElementTree.SubElement(suite, "testcase", name=name, status="run")
                ElementTree.SubElement(case, "system-out").text = output
            return ElementTree.tostring(suite)

        binary = "a" * 64
        marker = check.SMOKE_BINARY_MARKER + binary
        smoke = check.SMOKE_TEST
        valid = junit((smoke, "startup\n" + marker + "\n"))
        self.assertEqual(check.verify_smoke_consumer(valid, binary), binary)
        with self.assertRaisesRegex(ValueError, "differs from the original smoke executable"):
            check.verify_smoke_consumer(valid, "b" * 64)
        for substitute in (
            junit((smoke, "startup only\n")),
            junit((smoke, marker + "\n" + marker + "\n")),
            junit(("Shipping.ProxySmoke", marker)),
            junit((smoke, "startup only\n"), ("Shipping.ProxySmoke", marker)),
            junit((smoke, marker), ("Shipping.ProxySmoke", marker)),
        ):
            with self.subTest(junit=substitute), self.assertRaises(ValueError):
                check.verify_smoke_consumer(substitute, binary)

    def test_shipping_source_must_match_the_frozen_fingerprint(self):
        frozen = dict(algorithm="sha256:path-state-content-v1", digest="a" * 64, fileCount=100)
        with patch.object(check, "working_source_fingerprint", return_value=frozen.copy()):
            check.verify_source_fingerprint(frozen)
        for changed in (dict(frozen, digest="b" * 64), dict(frozen, fileCount=101)):
            with self.subTest(fingerprint=changed), patch.object(
                check, "working_source_fingerprint", return_value=changed
            ), self.assertRaisesRegex(ValueError, "Current product source differs"):
                check.verify_source_fingerprint(frozen)

    def test_world_and_frame_identity(self):
        sample = model()
        check.presentation(sample)
        for k, v in (("sourceLoadRejected", False), ("shutdownClean", False), ("renderPath", "Auto"),
                     ("adapterName", ""), ("actualBackend", "Vulkan"), ("shaderLoads", 1),
                     ("fallbackUsed", 0), ("shaderVertexLoads", True), ("softwareAdapter", True),
                     ("cookedLoadSucceeded", False), ("quality", "High"), ("draws", sample["draws"][:-1])):
            with self.subTest(k=k), self.assertRaises(ValueError):
                check.presentation(dict(sample, **{k:v}))

    def test_wrong_world_camera_and_skipped_orders(self):
        sample = model()
        for k, bad in (("sceneRuntimeId", 2), ("cameraEntity", 2), ("configurationRevision", 2),
                       ("surfaceGeneration", 3), ("captureId", 2), ("executedDraws", 0),
                       ("objectCount", 0), ("directDraws", 2), ("submitted", 91), ("presented", 92)):
            trial = deepcopy(sample)
            trial["draws"][4][k] = bad
            with self.subTest(key=k), self.assertRaises(ValueError):
                check.presentation(trial)
        sample["draws"][3] = sample["draws"][2].copy()
        with self.assertRaises(ValueError):
            check.presentation(sample)

    def test_identical_empty_view_has_one_prior_presentation(self):
        doc = model()
        for key, value in (("captureId", 1), ("objectCount", 1), ("directDraws", 1), ("executedDraws", 1),
                           ("sceneRuntimeId", 9), ("cameraEntity", 8), ("configurationRevision", 7),
                           ("surfaceGeneration", 6), ("submitted", 2), ("presented", 2)):
            with self.subTest(key=key), self.assertRaises(ValueError):
                check.presentation(dict(doc, warmup=dict(doc["warmup"], **{key:value})))
        with self.assertRaises(ValueError):
            check.presentation(dict(doc, warmup=None))
        with self.assertRaises(ValueError):
            check.presentation(dict(doc, empty=dict(doc["empty"], frameSequence=3, submitted=3, presented=3)))

    def test_adoption_and_empty_control(self):
        doc = model()
        for key in check.ADOPTION:
            with self.subTest(key=key), self.assertRaises(ValueError):
                changed = dict(doc["adoption"], **{key:0})
                check.presentation(dict(doc, adoption=changed))
        with self.assertRaises(ValueError):
            check.presentation(dict(doc, empty=dict(doc["empty"], directDraws=1)))
        with self.assertRaises(ValueError):
            check.presentation(dict(doc, adoption=dict(doc["adoption"], firstPresented=8)))

    def test_nonzero_draw_alone_does_not_establish_visible_geometry(self):
        blank = check.HEADER + bytes(320*180*3)
        corner = bytearray(blank)
        corner[len(check.HEADER):len(check.HEADER)+1200] = bytes([255])*1200
        for image in (blank, blank[:-1], blank+b"\n", corner):
            with self.assertRaises(ValueError):
                check.image_delta(blank, image)
        visible = bytearray(blank)
        with self.assertRaises(ValueError):
            check.image_delta(blank, check.HEADER + bytes([110])*(320*180*3))
        for y in range(60,111):
            for x in range(160-(y-59),161+(y-59)):
                visible[len(check.HEADER)+(y*320+x)*3] = 110
        self.assertEqual(check.image_delta(blank, visible),
                         dict(changedPixels=2703, centerChangedPixels=576, maxChannelDelta=110,
                              interiorPixels=1496, interiorChangedPixels=1496, backgroundPixels=47616,
                              backgroundChangedPixels=0))

    def test_negative_must_reach_the_intended_failure_and_publish_nothing(self):
        check.reject_empty(1, "", check.BAD, False)
        for args in ((0, "", check.BAD, False), (1, "", "missing device", False), (1, "", check.BAD, True),
                     (1, check.BAD, "", False), (1, "", check.BAD+"\n"+check.BAD, False)):
            with self.assertRaises(ValueError):
                check.reject_empty(*args)
        with self.assertRaises(ValueError):
            check.parse('{"frames":8,"frames":8}')


if __name__ == "__main__":
    unittest.main()
