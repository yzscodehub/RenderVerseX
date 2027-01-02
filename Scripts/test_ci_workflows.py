#!/usr/bin/env python3
"""Self-tests for the CI workflow policy gate."""

from __future__ import annotations

import json
import shutil
import tempfile
import unittest
from pathlib import Path

from check_ci_workflows import GFX24_APPROVED_GOLDEN_CONTRACT, validate


class CIWorkflowPolicyTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.repository = Path(__file__).resolve().parents[1]

    def setUp(self) -> None:
        self.temporary = tempfile.TemporaryDirectory()
        self.root = Path(self.temporary.name)
        shutil.copytree(
            self.repository / ".github" / "workflows",
            self.root / ".github" / "workflows",
        )
        shutil.copy2(self.repository / ".gitattributes", self.root)
        shutil.copy2(self.repository / "CMakePresets.json", self.root)
        sample_manifest = self.root / "Samples" / "RenderVerseSamples" / "Manifests"
        sample_manifest.mkdir(parents=True)
        shutil.copy2(
            self.repository / "Samples" / "RenderVerseSamples" / "Manifests"
            / "renderverse-samples.json",
            sample_manifest,
        )
        qualification = self.root / "Tests" / "CMake"
        qualification.mkdir(parents=True)
        shutil.copy2(
            self.repository / "Tests" / "CMake" / "QualificationTests.cmake",
            qualification,
        )
        shutil.copy2(
            self.repository / "Tests" / "CMake" / "UnitTests.cmake",
            qualification,
        )
        shutil.copy2(
            self.repository / "Tests" / "CMake" / "TestSupport.cmake",
            qualification,
        )
        timing = self.root / "Tests" / "RenderGraphPassTimingValidation"
        timing.mkdir(parents=True)
        shutil.copy2(
            self.repository / "Tests" / "RenderGraphPassTimingValidation" / "CMakeLists.txt",
            timing,
        )

    def tearDown(self) -> None:
        self.temporary.cleanup()

    def replace(self, relative: str, old: str, new: str) -> None:
        path = self.root / relative
        text = path.read_text(encoding="utf-8")
        self.assertIn(old, text)
        path.write_text(text.replace(old, new, 1), encoding="utf-8")

    def test_runner_receipts_must_upload_from_the_current_path(self) -> None:
        self.replace(
            ".github/workflows/nightly.yml",
            "            build/Verification/RequiredSuite.*.json\n",
            "            .agent-harness/receipts/RequiredSuite.*.json\n",
        )
        self.assertTrue(any(
            "nightly.yml windows-qualification must upload only Build Truth and Required Suite verification receipts" in note
            for note in validate(self.root)
        ))

    def test_required_receipt_upload_must_reject_missing_artifacts(self) -> None:
        self.replace(
            ".github/workflows/weekly.yml",
            "build/Verification/RequiredSuite.*.json\n          if-no-files-found: error",
            "build/Verification/RequiredSuite.*.json\n          if-no-files-found: warn",
        )
        self.assertTrue(any(
            "weekly.yml soak must upload only Build Truth and Required Suite verification receipts" in note
            for note in validate(self.root)
        ))

    def test_receipt_upload_cannot_include_other_verification_inputs(self) -> None:
        self.replace(
            ".github/workflows/ci.yml",
            "            build/Verification/BuildTruth.*.json\n"
            "            build/Verification/RequiredSuite.*.json",
            "            build/Verification/*.json",
        )
        self.assertTrue(any(
            "ci.yml architecture must upload only Build Truth and Required Suite verification receipts" in note
            for note in validate(self.root)
        ))

    def replace_gfx24_candidate_function(self, old: str, new: str) -> None:
        path = self.root / "Tests" / "CMake" / "QualificationTests.cmake"
        text = path.read_text(encoding="utf-8")
        marker = "function(rvx_add_renderverse_gfx24_native_candidates)"
        prefix, remainder = text.split(marker, 1)
        body, suffix = remainder.split("\nendfunction()", 1)
        self.assertIn(old, body)
        path.write_text(
            prefix + marker + body.replace(old, new) + "\nendfunction()" + suffix,
            encoding="utf-8",
        )

    def replace_gfx24_calibration_function(self, old: str, new: str) -> None:
        path = self.root / "Tests" / "CMake" / "QualificationTests.cmake"
        text = path.read_text(encoding="utf-8")
        marker = "function(rvx_add_renderverse_gfx24_performance_calibration)"
        prefix, remainder = text.split(marker, 1)
        body, suffix = remainder.split("\nendfunction()", 1)
        self.assertIn(old, body)
        path.write_text(
            prefix + marker + body.replace(old, new) + "\nendfunction()" + suffix,
            encoding="utf-8",
        )

    def replace_windows_gfx24_hardware(self, old: str, new: str) -> None:
        path = self.root / ".github" / "workflows" / "ci.yml"
        text = path.read_text(encoding="utf-8")
        marker = "  windows-gfx24-hardware:\n"
        prefix, remainder = text.split(marker, 1)
        body, suffix = remainder.split("  linux-gfx24-vulkan-rt:\n", 1)
        self.assertIn(old, body)
        path.write_text(
            prefix + marker + body.replace(old, new, 1)
            + "  linux-gfx24-vulkan-rt:\n" + suffix,
            encoding="utf-8",
        )

    def replace_linux_gfx24_hardware(self, old: str, new: str) -> None:
        path = self.root / ".github" / "workflows" / "ci.yml"
        text = path.read_text(encoding="utf-8")
        marker = "  linux-gfx24-vulkan-rt:\n"
        prefix, remainder = text.split(marker, 1)
        body, suffix = remainder.split("  raster-cross-backend:\n", 1)
        self.assertIn(old, body)
        path.write_text(
            prefix + marker + body.replace(old, new, 1)
            + "  raster-cross-backend:\n" + suffix,
            encoding="utf-8",
        )

    def replace_gfx24_cross_backend(self, old: str, new: str) -> None:
        path = self.root / ".github" / "workflows" / "ci.yml"
        text = path.read_text(encoding="utf-8")
        marker = "  raster-cross-backend:\n"
        prefix, remainder = text.split(marker, 1)
        body, suffix = remainder.split("  pr-verdict:\n", 1)
        self.assertIn(old, body)
        path.write_text(
            prefix + marker + body.replace(old, new, 1)
            + "  pr-verdict:\n" + suffix,
            encoding="utf-8",
        )

    def test_repository_contract_passes(self) -> None:
        self.assertEqual(validate(self.root), [])

    def test_render_quality_json_must_disable_eol_conversion(self) -> None:
        self.replace(
            ".gitattributes",
            "Tests/RenderQuality/**/*.json text eol=lf",
            "Tests/RenderQuality/**/*.json text=auto",
        )
        findings = validate(self.root)
        self.assertTrue(any(
            "immutable RenderQuality rule" in item for item in findings
        ))

    def test_missing_required_job_fails_closed(self) -> None:
        self.replace(".github/workflows/ci.yml", "  linux-tsan:\n", "  linux-tsan-removed:\n")
        findings = validate(self.root)
        self.assertTrue(any("jobs must be exactly" in item for item in findings))

    def test_verdict_must_require_shipping(self) -> None:
        self.replace(
            ".github/workflows/ci.yml",
            "needs: [architecture, windows-debug, linux-debug, linux-tsan, macos-arm64, shipping, raster-correctness, windows-gfx24-hardware, linux-gfx24-vulkan-rt, raster-cross-backend]",
            "needs: [architecture, windows-debug, linux-debug, linux-tsan, macos-arm64, raster-correctness, windows-gfx24-hardware, linux-gfx24-vulkan-rt, raster-cross-backend]",
        )
        findings = validate(self.root)
        self.assertTrue(any("does not require shipping" in item for item in findings))

    def test_pr_jobs_cannot_duplicate_architecture(self) -> None:
        self.replace(
            ".github/workflows/ci.yml",
            "win_x64_debug_unit,win_x64_debug_integration,win_x64_debug_native",
            "win_x64_debug_architecture,win_x64_debug_unit,win_x64_debug_integration,win_x64_debug_native",
        )
        findings = validate(self.root)
        self.assertTrue(any("exact Unit/Integration/Native" in item for item in findings))

    def test_dependency_planner_must_remain_observation_only(self) -> None:
        self.replace(
            ".github/workflows/ci.yml",
            "--mode observation",
            "--mode selective",
        )
        findings = validate(self.root)
        self.assertTrue(any("observation" in item for item in findings))

    def test_dependency_planner_evidence_must_be_uploaded(self) -> None:
        self.replace(
            ".github/workflows/ci.yml",
            "ValidationSelectionPlan.json",
            "SelectionPlan.removed.json",
        )
        findings = validate(self.root)
        self.assertTrue(any("ValidationSelectionPlan.json" in item for item in findings))

    def test_missing_preset_fails_closed(self) -> None:
        path = self.root / "CMakePresets.json"
        data = json.loads(path.read_text(encoding="utf-8"))
        data["testPresets"] = [
            item for item in data["testPresets"] if item["name"] != "mac_arm64_pr_debug_smoke"
        ]
        path.write_text(json.dumps(data), encoding="utf-8")
        findings = validate(self.root)
        self.assertTrue(any("PR smoke preset triplet is incomplete" in item for item in findings))

    def test_weekly_duration_is_a_real_runtime_gate(self) -> None:
        path = self.root / "Tests/CMake/QualificationTests.cmake"
        text = path.read_text(encoding="utf-8")
        marker = "function(rvx_add_renderverse_weekly_soak"
        prefix, weekly = text.split(marker, 1)
        self.assertIn("--lifetime-min-duration-ms 300000", weekly)
        path.write_text(
            prefix + marker + weekly.replace(
                "--lifetime-min-duration-ms 300000",
                "--lifetime-min-duration-ms 1",
                1,
            ),
            encoding="utf-8",
        )
        findings = validate(self.root)
        self.assertTrue(any("--lifetime-min-duration-ms 300000" in item for item in findings))

    def test_rtgi_transport_selects_only_the_hardware_suite(self) -> None:
        path = self.root / "CMakePresets.json"
        presets = {p["name"]: p for p in json.loads(path.read_text(encoding="utf-8"))["testPresets"]}
        self.assertEqual(presets["win_x64_qualification_debug_qualification"]["filter"], {
            "include": {"label": r"^lane\.qualification$"},
            "exclude": {"label": r"^suite\.rtgi-transport$"},
        })
        name = "win_x64_gfx24_hardware_rt_release_rtgi_transport"
        self.assertIn(name, presets)
        self.assertEqual(presets[name]["filter"], {"include": {"label": r"^suite\.rtgi-transport$"}})
        self.assertEqual(presets[name]["execution"]["noTestsAction"], "error")

    def test_rtgi_transport_rejects_missing_or_overbroad_nightly_exclusion(self) -> None:
        path = self.root / "CMakePresets.json"
        data = json.loads(path.read_text(encoding="utf-8"))
        preset = next(p for p in data["testPresets"]
                      if p["name"] == "win_x64_qualification_debug_qualification")
        for exclusion in (None, r"^suite\..*$"):
            with self.subTest(exclusion=exclusion):
                preset["filter"].pop("exclude", None)
                if exclusion:
                    preset["filter"]["exclude"] = {"label": exclusion}
                path.write_text(json.dumps(data), encoding="utf-8")
                self.assertTrue(any("RTGI transport exclusion" in item for item in validate(self.root)))

    def test_rtgi_transport_requires_hardware_step_and_exact_count(self) -> None:
        self.replace_windows_gfx24_hardware(
            "-RequiredLabel suite.rtgi-transport\n          -ExpectedTestCount 1",
            "-RequiredLabel suite.rtgi-transport\n          -ExpectedTestCount 0",
        )
        self.assertTrue(any("RTGI transport step" in item for item in validate(self.root)))

    def test_rtgi_transport_rejects_empty_success(self) -> None:
        path = self.root / "CMakePresets.json"
        data = json.loads(path.read_text(encoding="utf-8"))
        preset = next(p for p in data["testPresets"]
                      if p["name"] == "win_x64_gfx24_hardware_rt_release_rtgi_transport")
        preset["execution"]["noTestsAction"] = "ignore"
        path.write_text(json.dumps(data), encoding="utf-8")
        self.assertTrue(any("RTGI transport preset" in item for item in validate(self.root)))

    def test_rtgi_transport_cannot_reuse_a_skipped_dxr_configuration(self) -> None:
        self.replace_windows_gfx24_hardware(
            "-Fresh\n      - name: Run fail-closed DX12 RTGI transport",
            "-SkipConfigure\n      - name: Run fail-closed DX12 RTGI transport",
        )
        self.assertTrue(any("RTGI transport step" in item for item in validate(self.root)))

    def test_rtgi_transport_cannot_reuse_a_conditionally_configured_tree(self) -> None:
        self.replace_windows_gfx24_hardware(
            "- name: Run fail-closed DX12 hardware ray tracing\n",
            "- name: Run fail-closed DX12 hardware ray tracing\n        if: false\n",
        )
        self.assertTrue(any("RTGI transport step" in item for item in validate(self.root)))

    def test_rtgi_transport_requires_an_active_suite_registration(self) -> None:
        self.replace("Tests/CMake/QualificationTests.cmake", "SUITE rtgi-transport", "# SUITE rtgi-transport")
        self.assertTrue(any("RTGI transport registration" in item for item in validate(self.root)))

    def test_rtgi_transport_cannot_reuse_a_misconfigured_dxr_tree(self) -> None:
        self.replace_windows_gfx24_hardware(
            "-ConfigurePreset win_x64_gfx24_hardware_rt_release",
            "-ConfigurePreset win_x64_release",
        )
        self.assertTrue(any("RTGI transport step" in item for item in validate(self.root)))

    def test_rtgi_transport_requires_a_buildable_suite(self) -> None:
        self.replace("Tests/CMake/QualificationTests.cmake", "SUITE rtgi-transport", "")
        self.assertTrue(any("RTGI transport registration" in item for item in validate(self.root)))

    def test_gfx15_step_requires_exact_target_label_and_count(self) -> None:
        self.replace(
            ".github/workflows/nightly.yml",
            "-BuildTarget RVXValidationSuiteGfx15Translucency",
            "-BuildTarget RVXValidationSuiteGfx15TranslucencyBroken",
        )
        findings = validate(self.root)
        self.assertTrue(any("RVXValidationSuiteGfx15Translucency" in item
                            for item in findings))

    def test_gfx15_step_rejects_missing_or_substituted_evidence(self) -> None:
        self.replace(
            ".github/workflows/nightly.yml",
            "RenderVerseSamplesDX12GFX15ForwardPlusTranslucency_640x360.ppm",
            "RenderVerseSamplesDX12GFX15ForwardPlusTranslucency_missing.ppm",
        )
        findings = validate(self.root)
        self.assertTrue(any("GFX15 RequiredEvidence" in item for item in findings))

    def test_gfx15_preset_must_select_the_exact_suite_label(self) -> None:
        path = self.root / "CMakePresets.json"
        data = json.loads(path.read_text(encoding="utf-8"))
        preset = next(
            item for item in data["testPresets"]
            if item["name"] == "win_x64_qualification_debug_gfx15_translucency"
        )
        preset["filter"] = {"include": {"label": "^suite\\.wrong$"}}
        path.write_text(json.dumps(data), encoding="utf-8")
        findings = validate(self.root)
        self.assertTrue(any("GFX15 translucency test preset" in item
                            for item in findings))

    def test_gfx18_step_requires_exact_target_label_and_count(self) -> None:
        self.replace(
            ".github/workflows/nightly.yml",
            "-BuildTarget RVXValidationSuiteGfx18Water",
            "-BuildTarget RVXValidationSuiteGfx18WaterBroken",
        )
        findings = validate(self.root)
        self.assertTrue(any("RVXValidationSuiteGfx18Water" in item
                            for item in findings))

    def test_gfx18_step_rejects_missing_or_substituted_evidence(self) -> None:
        self.replace(
            ".github/workflows/nightly.yml",
            "RenderVerseSamplesDX12GFX18ForwardPlusWaterSurface_640x360.ppm",
            "RenderVerseSamplesDX12GFX18ForwardPlusWaterSurface_missing.ppm",
        )
        findings = validate(self.root)
        self.assertTrue(any("GFX18 RequiredEvidence" in item for item in findings))

    def test_gfx18_preset_must_select_the_exact_suite_label(self) -> None:
        path = self.root / "CMakePresets.json"
        data = json.loads(path.read_text(encoding="utf-8"))
        preset = next(
            item for item in data["testPresets"]
            if item["name"] == "win_x64_qualification_debug_gfx18_water"
        )
        preset["filter"] = {"include": {"label": "^suite\\.wrong$"}}
        path.write_text(json.dumps(data), encoding="utf-8")
        findings = validate(self.root)
        self.assertTrue(any("GFX18 water test preset" in item
                            for item in findings))

    def test_gfx18_qualification_requires_runtime_only_cooked_provider(self) -> None:
        self.replace(
            "Tests/CMake/QualificationTests.cmake",
            "--require-cooked-shader-provider",
            "--require-development-shader-provider",
        )
        findings = validate(self.root)
        self.assertTrue(any("--require-cooked-shader-provider" in item
                            for item in findings))

    def test_gfx24_preset_must_enable_the_contract_suite(self) -> None:
        self.replace(
            "CMakePresets.json",
            '"RVX_ENABLE_GFX24_QUALIFICATION": "ON"',
            '"RVX_ENABLE_GFX24_QUALIFICATION": "OFF"',
        )
        findings = validate(self.root)
        self.assertTrue(any("GFX24 contract qualification must be enabled" in item
                            for item in findings))

    def test_gfx24_preset_must_keep_the_exact_contract_label(self) -> None:
        self.replace(
            "CMakePresets.json",
            "^suite\\\\.gfx24-qualification$",
            "^suite\\\\.wrong$",
        )
        findings = validate(self.root)
        self.assertTrue(any("GFX24 contract qualification test preset" in item
                            for item in findings))

    def test_gfx24_candidate_preset_must_enable_only_the_native_producers(self) -> None:
        self.replace(
            "CMakePresets.json",
            '"RVX_ENABLE_GFX24_NATIVE_CANDIDATES": "ON"',
            '"RVX_ENABLE_GFX24_NATIVE_CANDIDATES": "OFF"',
        )
        findings = validate(self.root)
        self.assertTrue(any("GFX24 native candidate configure preset" in item
                            for item in findings))

    def test_gfx24_candidate_cannot_pollute_generic_release(self) -> None:
        path = self.root / "CMakePresets.json"
        data = json.loads(path.read_text(encoding="utf-8"))
        preset = next(
            item for item in data["configurePresets"]
            if item["name"] == "win_x64_release"
        )
        preset["cacheVariables"]["RVX_ENABLE_GFX24_NATIVE_CANDIDATES"] = "ON"
        path.write_text(json.dumps(data), encoding="utf-8")
        findings = validate(self.root)
        self.assertTrue(any("must remain out of the generic" in item
                            for item in findings))

    def test_gfx24_candidate_preset_must_keep_the_exact_candidate_label(self) -> None:
        path = self.root / "CMakePresets.json"
        data = json.loads(path.read_text(encoding="utf-8"))
        preset = next(
            item for item in data["testPresets"]
            if item["name"] == "win_x64_gfx24_candidate_release_gfx24_candidate"
        )
        preset["filter"] = {"include": {"label": "^suite\\.wrong$"}}
        path.write_text(json.dumps(data), encoding="utf-8")
        findings = validate(self.root)
        self.assertTrue(any("GFX24 native candidate test preset" in item
                            for item in findings))

    def test_gfx24_candidate_test_preset_must_remain_in_its_release_tree(self) -> None:
        path = self.root / "CMakePresets.json"
        data = json.loads(path.read_text(encoding="utf-8"))
        preset = next(
            item for item in data["testPresets"]
            if item["name"] == "win_x64_gfx24_candidate_release_lane_base"
        )
        preset["configuration"] = "Debug"
        path.write_text(json.dumps(data), encoding="utf-8")
        findings = validate(self.root)
        self.assertTrue(any("fixed Release candidate configure preset" in item
                            for item in findings))

    def test_gfx24_candidate_requires_the_cooked_shader_boundary(self) -> None:
        self.replace_gfx24_candidate_function(
            "--cooked-shader-root",
            "--source-shader-root",
        )
        findings = validate(self.root)
        self.assertTrue(any("--cooked-shader-root" in item for item in findings))

    def test_gfx24_candidate_rejects_product_boundary_overrides(self) -> None:
        self.replace_gfx24_candidate_function(
            "--backend dx12",
            "--sample render-quality-lab\n                --backend dx12",
        )
        findings = validate(self.root)
        self.assertTrue(any("forbidden token --sample" in item for item in findings))

    def test_gfx24_candidate_locks_only_its_producers(self) -> None:
        self.replace_gfx24_candidate_function(
            "RESOURCE_LOCK rvx_gpu",
            "RESOURCE_LOCK rvx_gpu_missing",
        )
        findings = validate(self.root)
        self.assertTrue(any("GPU lock must be held only" in item for item in findings))

    def test_gfx24_performance_candidate_must_disable_the_api_debug_layer(self) -> None:
        self.replace_gfx24_candidate_function(
            "--no-validation",
            "--validation",
        )
        findings = validate(self.root)
        self.assertTrue(any("performance producer must disable" in item
                            for item in findings))

    def test_gfx24_contract_registration_cannot_drop_metrics_self_test(self) -> None:
        self.replace(
            "Tests/CMake/UnitTests.cmake",
            "RenderQualityMetricsValidationSelfTest",
            "MissingRenderQualityMetricsSelfTest",
        )
        findings = validate(self.root)
        self.assertTrue(any("RenderQualityMetricsValidationSelfTest" in item
                            for item in findings))

    def test_gfx24_contract_registration_cannot_drop_cross_backend_self_test(self) -> None:
        self.replace(
            "Tests/CMake/UnitTests.cmake",
            "RenderQualityCrossBackendValidationSelfTest",
            "MissingRenderQualityCrossBackendSelfTest",
        )
        findings = validate(self.root)
        self.assertTrue(any("RenderQualityCrossBackendValidationSelfTest" in item
                            for item in findings))

    def test_gfx24_contract_registration_cannot_drop_pass_timing_test(self) -> None:
        self.replace(
            "Tests/RenderGraphPassTimingValidation/CMakeLists.txt",
            "NAME RenderGraphPassTimingValidation",
            "NAME MissingRenderGraphPassTimingValidation",
        )
        findings = validate(self.root)
        self.assertTrue(any("RenderGraphPassTimingValidation" in item
                            for item in findings))

    def test_gfx24_raster_job_cannot_be_removed(self) -> None:
        self.replace(
            ".github/workflows/ci.yml",
            "  raster-correctness:\n",
            "  raster-correctness-removed:\n",
        )
        findings = validate(self.root)
        self.assertTrue(any("jobs must be exactly" in item for item in findings))

    def test_gfx24_raster_label_must_remain_exact(self) -> None:
        self.replace(
            "CMakePresets.json",
            "^suite\\\\.gfx24-raster-correctness$",
            "^suite\\\\.gfx24-raster-correctness-removed$",
        )
        findings = validate(self.root)
        self.assertTrue(any("GFX24 raster correctness" in item for item in findings))

    def test_gfx24_raster_preset_removal_fails_closed(self) -> None:
        path = self.root / "CMakePresets.json"
        document = json.loads(path.read_text(encoding="utf-8"))
        document["testPresets"] = [
            entry for entry in document["testPresets"]
            if entry["name"] != "macos_arm64_gfx24_raster_release_run"
        ]
        path.write_text(json.dumps(document), encoding="utf-8")
        findings = validate(self.root)
        self.assertTrue(any("GFX24 raster correctness preset triplet" in item
                            for item in findings))

    def test_gfx24_raster_test_preset_must_remain_internal(self) -> None:
        path = self.root / "CMakePresets.json"
        document = json.loads(path.read_text(encoding="utf-8"))
        preset = next(
            entry for entry in document["testPresets"]
            if entry["name"] == "win_x64_gfx24_raster_release_run"
        )
        preset.pop("vendor")
        path.write_text(json.dumps(document), encoding="utf-8")
        findings = validate(self.root)
        self.assertTrue(any(
            "raster correctness configure/test presets must remain internal"
            in item for item in findings
        ))

    def test_gfx24_raster_required_evidence_cannot_be_substituted(self) -> None:
        self.replace(
            ".github/workflows/ci.yml",
            "Tests/Gfx24RasterCorrectness/Release/Metal/Deferred/series-validation.json",
            "Tests/Gfx24RasterCorrectness/Release/Metal/Deferred/missing.json",
        )
        findings = validate(self.root)
        self.assertTrue(any("required macOS token" in item for item in findings))

    def test_gfx24_verdict_must_require_raster_correctness(self) -> None:
        self.replace(
            ".github/workflows/ci.yml",
            ", raster-correctness, windows-gfx24-hardware",
            ", raster-correctness-removed, windows-gfx24-hardware",
        )
        findings = validate(self.root)
        self.assertTrue(any("does not require raster-correctness" in item
                            for item in findings))

    def test_gfx24_verdict_must_require_cross_backend_aggregation(self) -> None:
        self.replace(
            ".github/workflows/ci.yml",
            ", raster-cross-backend]",
            "]",
        )
        findings = validate(self.root)
        self.assertTrue(any("does not require raster-cross-backend" in item
                            for item in findings))

    def test_gfx24_linux_hardware_must_run_raster_before_ray_tracing(self) -> None:
        self.replace_linux_gfx24_hardware(
            "Run fail-closed Vulkan hardware raster correctness",
            "Run removed Vulkan hardware raster correctness",
        )
        findings = validate(self.root)
        self.assertTrue(any("missing the Vulkan raster correctness step" in item
                            for item in findings))

    def test_gfx24_linux_hardware_raster_requires_exact_evidence(self) -> None:
        self.replace_linux_gfx24_hardware(
            "Tests/Gfx24RasterCorrectness/Release/Vulkan/Deferred/series-validation.json",
            "Tests/Gfx24RasterCorrectness/Release/Vulkan/Deferred/missing.json",
        )
        findings = validate(self.root)
        self.assertTrue(any("hardware raster RequiredEvidence" in item
                            for item in findings))

    def test_gfx24_linux_hardware_raster_requires_xvfb(self) -> None:
        self.replace_linux_gfx24_hardware(
            "xvfb-run -a pwsh",
            "pwsh",
        )
        findings = validate(self.root)
        self.assertTrue(any("xvfb-run -a" in item for item in findings))

    def test_verdict_env_mapping_must_cover_cross_backend_job(self) -> None:
        self.replace(
            ".github/workflows/ci.yml",
            "RASTER_CROSS_BACKEND: ${{ needs.raster-cross-backend.result }}",
            "RASTER_CROSS_BACKEND_MISSING: ${{ needs.raster-cross-backend.result }}",
        )
        findings = validate(self.root)
        self.assertTrue(any("env mappings must exactly cover" in item
                            for item in findings))

    def test_verdict_result_loop_must_test_each_mapping_once(self) -> None:
        self.replace(
            ".github/workflows/ci.yml",
            '"$RASTER_CROSS_BACKEND"',
            '"$RASTER_CROSS_BACKEND_MISSING"',
        )
        findings = validate(self.root)
        self.assertTrue(any("result loop must test every mapped job exactly once" in item
                            for item in findings))

    def test_gfx24_cross_backend_requires_each_hosted_artifact(self) -> None:
        self.replace_gfx24_cross_backend(
            "gfx24-raster-macOS",
            "gfx24-raster-missing",
        )
        findings = validate(self.root)
        self.assertTrue(any("gfx24-raster-macOS" in item for item in findings))

    def test_gfx24_cross_backend_requires_the_real_comparator(self) -> None:
        self.replace_gfx24_cross_backend(
            "Scripts/compare_render_quality_backends.py",
            "Scripts/check_render_quality_series.py",
        )
        findings = validate(self.root)
        self.assertTrue(any("Scripts/compare_render_quality_backends.py" in item
                            for item in findings))

    def test_gfx24_cross_backend_requires_exact_six_series_mapping(self) -> None:
        self.replace_gfx24_cross_backend(
            "linux/vulkan/deferred=artifacts/linux/Tests/Gfx24RasterCorrectness/Release/Vulkan/Deferred/series.json",
            "linux/vulkan/deferred=artifacts/linux/Tests/Gfx24RasterCorrectness/Release/Vulkan/ForwardPlus/series.json",
        )
        findings = validate(self.root)
        self.assertTrue(any("linux/vulkan/deferred=" in item for item in findings))

    def test_gfx24_approved_golden_step_cannot_be_removed(self) -> None:
        self.replace_windows_gfx24_hardware(
            "Run fail-closed DX12 approved Golden validation",
            "Run removed DX12 approved Golden validation",
        )
        findings = validate(self.root)
        self.assertTrue(any("missing the strict approved Golden step" in item
                            for item in findings))

    def test_gfx24_approved_golden_step_must_use_its_exact_preset(self) -> None:
        self.replace_windows_gfx24_hardware(
            "-ConfigurePreset win_x64_gfx24_approved_golden_release",
            "-ConfigurePreset win_x64_gfx24_raster_release",
        )
        findings = validate(self.root)
        self.assertTrue(any("approved Golden step must set -ConfigurePreset" in item
                            for item in findings))

    def test_gfx24_approved_golden_step_rejects_each_substituted_evidence(self) -> None:
        for evidence in GFX24_APPROVED_GOLDEN_CONTRACT["evidence"]:
            with self.subTest(evidence=evidence):
                self.replace_windows_gfx24_hardware(
                    evidence,
                    evidence + ".missing",
                )
                findings = validate(self.root)
                self.assertTrue(any("approved Golden RequiredEvidence" in item
                                    for item in findings))

    def test_gfx24_approved_golden_step_rejects_duplicate_evidence(self) -> None:
        first, second = GFX24_APPROVED_GOLDEN_CONTRACT["evidence"][:2]
        self.replace_windows_gfx24_hardware(second, first)
        findings = validate(self.root)
        self.assertTrue(any("approved Golden RequiredEvidence" in item
                            for item in findings))

    def test_gfx24_hosted_raster_cannot_run_approved_golden_validation(self) -> None:
        self.replace(
            ".github/workflows/ci.yml",
            "  raster-correctness:\n",
            "  raster-correctness:\n    # Tests/RenderQuality/Goldens\n",
        )
        findings = validate(self.root)
        self.assertTrue(any("hosted GFX24 raster correctness" in item
                            for item in findings))

    def test_gfx24_approved_golden_checkout_requires_lfs(self) -> None:
        self.replace_windows_gfx24_hardware(
            "with: {fetch-depth: 0, lfs: true}",
            "with: {fetch-depth: 0, lfs: false}",
        )
        findings = validate(self.root)
        self.assertTrue(any("checkout must fetch approved Golden LFS" in item
                            for item in findings))

    def test_gfx24_approved_golden_checkout_cannot_omit_lfs(self) -> None:
        self.replace_windows_gfx24_hardware(
            "with: {fetch-depth: 0, lfs: true}",
            "with: {fetch-depth: 0}",
        )
        findings = validate(self.root)
        self.assertTrue(any("checkout must fetch approved Golden LFS" in item
                            for item in findings))

    def test_gfx24_approved_golden_cannot_reuse_hosted_build_tree(self) -> None:
        self.replace_windows_gfx24_hardware(
            "-BuildDir build/win_x64_gfx24_approved_golden_release",
            "-BuildDir build/win_x64_gfx24_raster_release",
        )
        findings = validate(self.root)
        self.assertTrue(any("must not reuse a hosted raster build tree" in item
                            for item in findings))

    def test_gfx24_approved_golden_presets_must_remain_internal(self) -> None:
        path = self.root / "CMakePresets.json"
        document = json.loads(path.read_text(encoding="utf-8"))
        preset = next(
            entry for entry in document["configurePresets"]
            if entry["name"] == "win_x64_gfx24_approved_golden_release"
        )
        preset.pop("vendor")
        path.write_text(json.dumps(document), encoding="utf-8")
        findings = validate(self.root)
        self.assertTrue(any("approved Golden configure/test presets must remain internal"
                            in item for item in findings))

    def test_gfx24_approved_golden_preset_contract_fails_closed(self) -> None:
        path = self.root / "CMakePresets.json"
        source = path.read_text(encoding="utf-8")
        for field, value in (
            ("inherits", "win_x64_release"),
            ("binaryDir", "${sourceDir}/build/win_x64_gfx24_raster_release"),
            ("mode", "perceptual-hosted"),
            ("root", {"value": "${sourceDir}/Tests/OtherGoldens", "type": "PATH"}),
        ):
            with self.subTest(field=field):
                document = json.loads(source)
                preset = next(
                    entry for entry in document["configurePresets"]
                    if entry["name"] == "win_x64_gfx24_approved_golden_release"
                )
                if field == "inherits":
                    preset["inherits"] = value
                elif field == "binaryDir":
                    preset["binaryDir"] = value
                elif field == "mode":
                    preset["cacheVariables"]["RVX_GFX24_RASTER_GOLDEN_MODE"] = value
                else:
                    preset["cacheVariables"]["RVX_GFX24_RASTER_GOLDEN_ROOT"] = value
                path.write_text(json.dumps(document), encoding="utf-8")
                findings = validate(self.root)
                self.assertTrue(any("approved Golden configure preset" in item
                                    for item in findings))
        path.write_text(source, encoding="utf-8")

    def test_gfx24_approved_golden_upload_must_include_strict_tree(self) -> None:
        self.replace_windows_gfx24_hardware(
            "build/win_x64_gfx24_approved_golden_release/BuildTruth",
            "build/win_x64_gfx24_approved_golden_release/MissingBuildTruth",
        )
        findings = validate(self.root)
        self.assertTrue(any("upload is missing approved Golden evidence" in item
                            for item in findings))

    def test_gfx24_hardware_runner_labels_must_remain_exact(self) -> None:
        self.replace(
            ".github/workflows/ci.yml",
            "runs-on: [self-hosted, Windows, X64, rvx-gpu-dx12-perf, rtx4070ti]",
            "runs-on: [self-hosted, Windows, X64]",
        )
        findings = validate(self.root)
        self.assertTrue(any("windows-gfx24-hardware" in item for item in findings))

    def test_gfx24_hardware_test_preset_must_remain_internal(self) -> None:
        path = self.root / "CMakePresets.json"
        document = json.loads(path.read_text(encoding="utf-8"))
        preset = next(
            entry for entry in document["testPresets"]
            if entry["name"] == "linux_x64_gfx24_hardware_rt_release_run"
        )
        preset.pop("vendor")
        path.write_text(json.dumps(document), encoding="utf-8")
        findings = validate(self.root)
        self.assertTrue(any(
            "hardware ray-tracing configure/test presets must remain internal"
            in item for item in findings
        ))

    def test_hosted_build_truth_requires_explicit_software_adapter_permission(self) -> None:
        for workflow in ("ci", "nightly"):
            path = self.root / ".github" / "workflows" / f"{workflow}.yml"
            original = path.read_text(encoding="utf-8")
            for backend in ("DX12", "Vulkan"):
                with self.subTest(workflow=workflow, backend=backend):
                    argument = f"-RequiredNativeBackend {backend}"
                    missing = original.replace(f"{argument} -AllowSoftwareAdapter", argument, 1)
                    path.write_text(missing, encoding="utf-8")
                    self.assertTrue(any(
                        backend in item and "-AllowSoftwareAdapter" in item
                        for item in validate(self.root)
                    ))
                    self.assertNotEqual(original, missing)
            path.write_text(original, encoding="utf-8")

    def test_metal_build_truth_must_remain_hardware_only(self) -> None:
        for workflow in ("ci", "nightly"):
            with self.subTest(workflow=workflow):
                self.replace(
                    f".github/workflows/{workflow}.yml",
                    "-RequiredNativeBackend Metal",
                    "-RequiredNativeBackend Metal -AllowSoftwareAdapter",
                )
                self.assertTrue(any(
                    workflow + ".yml" in item and "Metal" in item and "-AllowSoftwareAdapter" in item
                    for item in validate(self.root)
                ))

    def test_metal_build_truth_rejects_abbreviated_software_opt_in(self) -> None:
        for workflow in ("ci", "nightly"):
            with self.subTest(workflow=workflow):
                self.replace(f".github/workflows/{workflow}.yml",
                             "-RequiredNativeBackend Metal",
                             "-RequiredNativeBackend Metal -AllowSoft")
                self.assertTrue(any("Metal" in item and "-AllowSoftwareAdapter" in item
                                    for item in validate(self.root)))

    def test_gfx24_hardware_jobs_reject_software_adapter_switch(self) -> None:
        for backend in ("dx12", "vulkan"):
            with self.subTest(backend=backend):
                argument = f"-RequiredLabel suite.gfx24-hardware-rt-{backend}"
                self.replace(".github/workflows/ci.yml", argument, argument + " -AllowSoftwareAdapter")
                self.assertTrue(any(
                    ("windows-gfx24-hardware" if backend == "dx12" else "linux-gfx24-vulkan-rt") in item
                    and "must not permit software" in item and "-AllowSoftwareAdapter" in item
                    for item in validate(self.root)
                ))

    def test_gfx24_hardware_jobs_cannot_allow_software_adapter(self) -> None:
        self.replace(
            ".github/workflows/ci.yml",
            "  windows-gfx24-hardware:\n    name: Windows DX12 GFX24 Performance and DXR\n    runs-on: [self-hosted, Windows, X64, rvx-gpu-dx12-perf, rtx4070ti]\n    env:\n      VCPKG_ROOT: C:/vcpkg",
            "  windows-gfx24-hardware:\n    name: Windows DX12 GFX24 Performance and DXR\n    runs-on: [self-hosted, Windows, X64, rvx-gpu-dx12-perf, rtx4070ti]\n    env:\n      VCPKG_ROOT: C:/vcpkg\n      RVX_NATIVE_ALLOW_SOFTWARE_ADAPTER: '1'",
        )
        findings = validate(self.root)
        self.assertTrue(any("must not permit software" in item for item in findings))

    def test_gfx24_candidate_capture_tick_must_follow_warmup(self) -> None:
        self.replace_gfx24_candidate_function(
            "--capture-tick 300",
            "--capture-tick 120",
        )
        findings = validate(self.root)
        self.assertTrue(any("--capture-tick 300" in item for item in findings))

    def test_gfx24_performance_capture_tick_must_follow_warmup(self) -> None:
        self.replace_gfx24_calibration_function(
            "--capture-tick 300",
            "--capture-tick 120",
        )
        findings = validate(self.root)
        self.assertTrue(any("300-frame warmup" in item for item in findings))

    def test_gfx24_raster_manifest_capture_ticks_must_follow_warmup(self) -> None:
        path = self.root / "Samples" / "RenderVerseSamples" / "Manifests" / "renderverse-samples.json"
        document = json.loads(path.read_text(encoding="utf-8"))
        entry = next(item for item in document["samples"]
                     if item["id"] == "render-quality-lab")
        entry["captureTicks"] = [120, 360, 361]
        path.write_text(json.dumps(document), encoding="utf-8")
        findings = validate(self.root)
        self.assertTrue(any("capture ticks 300/360/361" in item
                            for item in findings))


if __name__ == "__main__":
    unittest.main()
