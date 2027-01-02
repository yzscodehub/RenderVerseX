"""Failure controls for the rebooted matched-source C7 study."""
from copy import deepcopy
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import current_pair as pair


class CurrentPair(unittest.TestCase):
    def test_instrumented_controls_differ_only_in_recording_owner(self):
        source = pair.VELOCITY.read_text(encoding="utf-8-sig")
        changed = pair.control_unit(pair.VELOCITY, source)
        self.assertNotEqual(source, changed)
        self.assertEqual(pair.separate(pair.builder.transform(pair.VELOCITY, source)),
                         pair.capture_unit(pair.VELOCITY, source))
        self.assertEqual(changed.replace("false, nullptr);", "false, &cache);"), source)

    def test_rejects_wrong_or_ambiguous_translation_unit(self):
        source = pair.VELOCITY.read_text(encoding="utf-8-sig")
        with self.assertRaises(ValueError):
            pair.control_unit(Path("wrong.cpp"), source)
        for data in ("", source+source):
            with self.assertRaises((ValueError, RuntimeError)):
                pair.separate(data)

    def test_preserves_original_shader_pins(self):
        _, original = pair.measurement.shader_inputs(False)
        _, adjusted = pair.measurement.shader_inputs(True)
        self.assertEqual(original.keys(), adjusted.keys())
        self.assertIn(sum(adjusted[k] != v for k, v in original.items()), (4, 5))
        mixed = dict(adjusted)
        name = pair.measurement.gorge.STOCK_SHADERS/"DX12/768f05c95d1c1ace.rvxshader"
        old, new = ("112567868967e4cefa1a0d847c8ae1e3e2e2f26254958eb1fb681a336111a0c2",
                    "ebb97079a98f4fec2b6c1c75756e0814f79e07eb61892b06cbf079949a8ec85d")
        mixed[name] = new if adjusted[name] == old else old
        with patch.object(pair.measurement.gorge, "digest", side_effect=mixed.__getitem__):
            with self.assertRaises(ValueError):
                pair.measurement.current_shaders(original)
        with patch.object(pair.measurement.gorge, "digest", return_value="0"*64):
            with self.assertRaises(ValueError):
                pair.measurement.current_shaders(original)

    def test_unsafe_arms_rejected(self):
        for arm in ("pair-../-off", "../before", "pair-unnamed", "pair-boot-active"):
            with self.assertRaises(ValueError):
                pair.measurement.identity_for(arm)

    def test_dirty_checkout_or_wrong_receipt_rejected_even_at_same_commit(self):
        expected = dict(digest="d"*64, algorithm="sha256:path-state-content-v1", fileCount=7)
        proof = dict(source=dict(fingerprintBefore=expected, fingerprintAfter=expected))
        with patch.object(pair, "current_fingerprint", return_value=expected):
            pair.require_snapshot(proof)
        for row in (dict(expected, fileCount=8), dict(expected, digest="a"*64), dict(expected, algorithm="other")):
            with patch.object(pair, "current_fingerprint", return_value=row):
                with self.assertRaises(ValueError):
                    pair.require_snapshot(proof)
        with patch.object(pair, "current_fingerprint", return_value=expected):
            changed = dict(source=dict(fingerprintBefore=expected, fingerprintAfter=dict(expected, digest="0"*64)))
            with self.assertRaises(ValueError):
                pair.require_snapshot(changed)

    def test_release_architecture_receipt_binds_current_source_and_successful_suite(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory).resolve()
            tree = root / "build/win_x64_release"
            run_id = "7" * 32
            commit = "1" * 40
            fingerprint = dict(digest="d"*64, algorithm="sha256:path-state-content-v1", fileCount=7)
            path = root / f"build/Verification/RequiredSuite.{run_id}.json"
            path.parent.mkdir(parents=True)
            report = tree / "BuildTruth/RequiredSuite.lane.architecture.json"
            junit = report.with_name("JUnit.lane.architecture.xml")
            report.parent.mkdir(parents=True)
            clean_xml = ('<testsuite tests="1" failures="0" disabled="0" skipped="0">'
                         '<testcase name="Architecture.Contract" status="run">'
                         '<properties><property name="cmake_labels" value="lane.architecture;fixture"/></properties>'
                         '</testcase></testsuite>')

            def evidence(file):
                return dict(path=file.relative_to(root).as_posix(), sha256=pair.digest(file))

            prototype = dict(
                schema="RVX.Verification.RequiredSuiteReceipt", schemaVersion=3, runId=run_id,
                immutableReceiptPath=path.relative_to(root).as_posix(), requiredLabel="lane.architecture",
                request=dict(baseRef="master", configurePreset="win_x64_release", buildPreset="win_x64_release",
                             testPreset="win_x64_release_architecture", buildDir="build/win_x64_release",
                             configuration="Release", buildTargets=["RVXValidationArchitecture"],
                             requiredLabel="lane.architecture", expectedTestCount=None),
                source=dict(commit=commit, fingerprintBefore=fingerprint, fingerprintAfter=fingerprint),
                selectedTests=["Architecture.Contract"])
            outcome = dict(testCaseCount=1, failureCount=0, errorCount=0, skippedCount=0,
                           notRunCount=0, disabledSuiteCount=0)

            def publish_fixture(xml=clean_xml, **report_changes):
                junit.write_text(xml, encoding="utf-8")
                receipt = deepcopy(prototype)
                receipt["junit"] = dict(**evidence(junit), outcome=outcome)
                summary = dict(
                    receipt["request"], schema="RVX.RequiredSuite.Report", schemaVersion=1, runId=run_id,
                    sourceCommit=commit, sourceFingerprintBefore=fingerprint, sourceFingerprintAfter=fingerprint,
                    buildDir=str(tree), selectedTests=receipt["selectedTests"], status="passed",
                    failureCategory=None, failure=None, junitPath=str(junit),
                    junitSha256=receipt["junit"]["sha256"],
                    junit=dict(receipt["junit"], path=str(junit)))
                summary.update(report_changes)
                report.write_text(json.dumps(summary), encoding="utf-8")
                receipt["report"] = evidence(report)
                path.write_text(json.dumps(receipt), encoding="utf-8")
                return receipt

            with patch.multiple(pair, ROOT=root, TREE=tree), \
                    patch.object(pair, "current_fingerprint", return_value=fingerprint):
                original = publish_fixture()
                self.assertEqual(pair.read_architecture_receipt(run_id, commit),
                                 (fingerprint["digest"], {path: pair.digest(path)}))
                invalid_changes = (
                    ("runId", "8"*32), ("schema", "RVX.AgentHarness.RequiredSuiteReceipt"),
                    ("schemaVersion", 2), ("immutableReceiptPath", path.name), ("requiredLabel", "lane.unit"),
                    ("request.testPreset", "win_x64_debug_architecture"),
                    ("request.configurePreset", "win_x64_debug"), ("request.buildPreset", "win_x64_debug"),
                    ("request.buildDir", "build/win_x64_debug"), ("request.configuration", "Debug"),
                    ("request.buildTargets", ["RVXValidationUnit"]), ("request.requiredLabel", "lane.unit"),
                    ("request.expectedTestCount", True), ("source.commit", "2"*40),
                    ("source.fingerprintAfter", dict(fingerprint, fileCount=8)),
                    ("selectedTests", []), ("selectedTests", ["Architecture.Contract"]*2),
                    ("junit.outcome.testCaseCount", 2), ("junit.outcome.skippedCount", 1),
                    ("junit.outcome.errorCount", None), ("junit.path", "../JUnit.xml"),
                    ("report.sha256", "0"*64),
                )
                for key, value in invalid_changes:
                    with self.subTest(key=key, value=value):
                        fixture = deepcopy(original)
                        target = fixture
                        fields = key.split(".")
                        for field in fields[:-1]:
                            target = target[field]
                        target[fields[-1]] = value
                        path.write_text(json.dumps(fixture), encoding="utf-8")
                        with self.assertRaises(ValueError):
                            pair.read_architecture_receipt(run_id, commit)

                path.write_text(json.dumps(original), encoding="utf-8")
                junit.write_text("<testsuite/>", encoding="utf-8")
                with self.assertRaisesRegex(ValueError, "Input changed"):
                    pair.read_architecture_receipt(run_id, commit)

                for changes in (dict(status="failed"), dict(failureCategory="TestFailure"),
                                dict(runId="8"*32), dict(sourceCommit="2"*40),
                                dict(sourceFingerprintAfter=dict(fingerprint, fileCount=9)),
                                dict(buildDir=str(root / "build/win_x64_debug")),
                                dict(testPreset="win_x64_debug_architecture"),
                                dict(buildTargets=["RVXValidationUnit"]), dict(requiredLabel="lane.unit"),
                                dict(selectedTests=["Architecture.Reassigned"]),
                                dict(junitPath=str(junit.with_name("another.xml")))):
                    with self.subTest(report=changes):
                        publish_fixture(**changes)
                        with self.assertRaisesRegex(ValueError, "Architecture report"):
                            pair.read_architecture_receipt(run_id, commit)

                for xml in (clean_xml.replace("</testcase>", "<failure/></testcase>"),
                            clean_xml.replace("</testcase>", "<error/></testcase>"),
                            clean_xml.replace("</testcase>", "<skipped/></testcase>"),
                            clean_xml.replace('status="run"', 'status="notrun"'),
                            clean_xml.replace("Architecture.Contract", "Architecture.Reassigned"),
                            clean_xml.replace("lane.architecture", "lane.unit"),
                            clean_xml.replace('disabled="0"', 'disabled="1"'),
                            "<testsuite/>"):
                    with self.subTest(xml=xml):
                        publish_fixture(xml)
                        with self.assertRaisesRegex(ValueError, "Architecture JUnit"):
                            pair.read_architecture_receipt(run_id, commit)


if __name__ == "__main__":
    unittest.main()
