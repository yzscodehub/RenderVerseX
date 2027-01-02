#!/usr/bin/env python3
"""Fail-closed fixtures for the renderer feature ownership gate."""

from __future__ import annotations

import subprocess
import sys
import tempfile
import unittest
from pathlib import Path


REPO_ROOT = Path(__file__).resolve().parents[1]
CHECKER = REPO_ROOT / "Scripts/check_renderer_feature_ownership.py"
FEATURE_ROOT = "Source/Runtime/Render/Private/Features"
SCENE_RENDERER = "Source/Runtime/Render/Include/Render/Renderer/SceneRenderer.h"
PRIVATE_RENDERER_ROOT = "Source/Runtime/Render/Private/Renderer"
COMPOSITION = "Source/Runtime/Render/Private/Features/DefaultForwardComposition.cpp"


def write_fixture(
    root: Path,
    *,
    adapter_header: str = "class CleanFeatureAdapter { int m_state = 0; };\n",
    adapter_source: str = "void CleanFeatureAdapter::Prepare() {}\n",
    scene_renderer: str = "class SceneRenderer { int m_frame = 0; };\n",
    composition: str = (
        "void DefaultRenderComposition::InitializeDefaultFeatures() {\n"
        "    auto bundle = CreateDefaultRenderPassBundle(); (void)bundle;\n"
        "}\n"
    ),
    extra_sources: dict[str, str] | None = None,
) -> None:
    (root / "CMakeLists.txt").write_text("cmake_minimum_required(VERSION 3.25)\n")
    feature_root = root / FEATURE_ROOT
    feature_root.mkdir(parents=True)
    # Both production adapter roots are required by the checker.  The public
    # root intentionally contains no adapter in this fixture.
    (root / "Source/Runtime/Render/Include/Render/Features").mkdir(parents=True)
    (feature_root / "CleanFeatureAdapter.h").write_text(adapter_header, encoding="utf-8")
    (feature_root / "CleanFeatureAdapter.cpp").write_text(adapter_source, encoding="utf-8")
    scene_path = root / SCENE_RENDERER
    scene_path.parent.mkdir(parents=True)
    scene_path.write_text(scene_renderer, encoding="utf-8")
    (root / PRIVATE_RENDERER_ROOT).mkdir(parents=True)
    (root / PRIVATE_RENDERER_ROOT / "SceneRenderer.cpp").write_text(
        "void SceneRenderer::RenderFrame() {}\n", encoding="utf-8"
    )
    (root / COMPOSITION).write_text(composition, encoding="utf-8")
    for raw_path, content in (extra_sources or {}).items():
        path = root / raw_path
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(content, encoding="utf-8")


def run_checker(root: Path) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, str(CHECKER), "--root", str(root)],
        cwd=REPO_ROOT,
        text=True,
        capture_output=True,
        check=False,
    )


class RendererFeatureOwnershipTests(unittest.TestCase):
    def test_compliant_composition_fixture_passes(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            write_fixture(root)
            result = run_checker(root)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_feature_adapter_registry_member_fails_closed(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            write_fixture(
                root,
                adapter_header=(
                    "class RegistryFeatureAdapter { RenderPassRegistry* m_registry = nullptr; };\n"
                ),
            )
            result = run_checker(root)
            self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
            self.assertIn("forbidden pass ownership", result.stdout)

    def test_feature_adapter_implementation_member_fails_closed(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            write_fixture(
                root,
                adapter_source=(
                    "class HiddenFeatureAdapter { IRenderPass* m_hidden = nullptr; };\n"
                ),
            )
            result = run_checker(root)
            self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
            self.assertIn("forbidden pass ownership", result.stdout)

    def test_feature_adapter_pass_constructor_injection_fails_closed(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            write_fixture(
                root,
                adapter_header=(
                    "class DeferredFeatureAdapter {\n"
                    "public:\n"
                    "    DeferredFeatureAdapter(const OpaquePass& pass);\n"
                    "};\n"
                ),
            )
            result = run_checker(root)
            self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
            self.assertIn("constructor injects a pass implementation", result.stdout)

    def test_scene_renderer_adapter_and_pass_pointer_caches_fail_closed(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            write_fixture(
                root,
                scene_renderer=(
                    "class SceneRenderer {\n"
                    "    DeferredFeatureAdapter* m_deferred = nullptr;\n"
                    "    OpaquePass* m_opaque = nullptr;\n"
                    "};\n"
                ),
            )
            result = run_checker(root)
            self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
            self.assertIn("caches built-in feature adapter", result.stdout)
            self.assertIn("caches concrete pass pointer", result.stdout)

    def test_central_direct_pass_construction_fails_closed(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            write_fixture(
                root,
                composition=(
                    "void DefaultRenderComposition::InitializeDefaultFeatures() {\n"
                    "    auto pass = std::make_unique<OpaquePass>();\n"
                    "    auto bundle = CreateDefaultRenderPassBundle();\n"
                    "}\n"
                ),
            )
            result = run_checker(root)
            self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
            self.assertIn("must not construct a concrete render pass directly", result.stdout)

    def test_missing_or_multiple_bundle_factory_calls_fail_closed(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            write_fixture(root, composition="void Compose() {}\n")
            result = run_checker(root)
            self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
            self.assertIn("exactly once, found 0", result.stdout)

        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            write_fixture(
                root,
                composition=(
                    "void DefaultRenderComposition::InitializeDefaultFeatures() { "
                    "CreateDefaultRenderPassBundle(); "
                    "CreateDefaultRenderPassBundle(); }\n"
                ),
            )
            result = run_checker(root)
            self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
            self.assertIn("exactly once, found 2", result.stdout)

    def test_bundle_factory_cannot_remain_owned_by_scene_renderer(self) -> None:
        for owner in ("SceneRenderer::SetupDefaultRenderFeatures", "ComposeHelper"):
            with self.subTest(owner=owner), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary)
                write_fixture(
                    root,
                    composition=(
                        f"void {owner}() {{ CreateDefaultRenderPassBundle(); }}\n"
                    ),
                )
                result = run_checker(root)
                self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
                self.assertIn(
                    "must be owned by a DefaultRenderComposition member function",
                    result.stdout,
                )

    def test_renderer_adapter_includes_fail_in_header_and_split_sources(self) -> None:
        for raw_path in (
            SCENE_RENDERER,
            f"{PRIVATE_RENDERER_ROOT}/SceneRenderer.cpp",
            f"{PRIVATE_RENDERER_ROOT}/SceneRendererLighting.cpp",
            f"{PRIVATE_RENDERER_ROOT}/Internal/FrameHelper.h",
        ):
            with self.subTest(path=raw_path), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary)
                write_fixture(
                    root,
                    extra_sources={
                        raw_path: '#include "Features/DeferredRecipeFeatureAdapter.h"\n'
                    },
                )
                result = run_checker(root)
                self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
                self.assertIn("must not include a concrete FeatureAdapter header", result.stdout)
                self.assertIn(raw_path, result.stdout)

    def test_renderer_typed_lookups_fail_without_adapter_includes(self) -> None:
        for expression in (
            "FindCompositionFeature<DeferredGeometryFeatureAdapter>()",
            "composition.FindFeature<DeferredGeometryFeatureAdapter>()",
            "composition->FindFeature<ForwardFeatureAdapter>()",
            "composition->FindFeature<IRenderFeature>()",
        ):
            with self.subTest(expression=expression), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary)
                write_fixture(
                    root,
                    extra_sources={
                        f"{PRIVATE_RENDERER_ROOT}/SceneRendererRecord.cpp":
                            f"void SceneRenderer::Record() {{ {expression}; }}\n"
                    },
                )
                result = run_checker(root)
                self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
                self.assertIn("must not perform typed feature lookup", result.stdout)

    def test_renderer_cannot_use_concrete_adapter_through_an_untyped_lookup(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            write_fixture(
                root,
                extra_sources={
                    f"{PRIVATE_RENDERER_ROOT}/SceneRendererRecord.cpp":
                        "void SceneRenderer::Record() {\n"
                        "    auto* feature = dynamic_cast<DeferredGeometryFeatureAdapter*>(Lookup());\n"
                        "}\n"
                },
            )
            result = run_checker(root)
            self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
            self.assertIn("must not depend on concrete FeatureAdapter", result.stdout)

    def test_arbitrary_render_helpers_cannot_cache_concrete_adapters(self) -> None:
        declarations = (
            "DeferredGeometryFeatureAdapter* m_feature = nullptr;",
            "const RVX::DeferredGeometryFeatureAdapter& m_feature;",
            "std::unique_ptr<DeferredGeometryFeatureAdapter> m_feature;",
            "std::vector<std::shared_ptr<DeferredGeometryFeatureAdapter>> m_feature;",
            "std::array<DeferredGeometryFeatureAdapter*, 2> m_feature;",
            "DeferredGeometryFeatureAdapter* m_feature{};",
        )
        for declaration in declarations:
            with self.subTest(declaration=declaration), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary)
                write_fixture(
                    root,
                    extra_sources={
                        "Source/Runtime/Render/Private/Helpers/HiddenFeatureState.h":
                            f"class HiddenFeatureState {{ {declaration} }};\n"
                    },
                )
                result = run_checker(root)
                self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
                self.assertIn("caches built-in feature adapter m_feature", result.stdout)

    def test_split_renderer_helper_cannot_cache_concrete_pass(self) -> None:
        for declaration in (
            "OpaquePass* m_opaque = nullptr;",
            "OpaquePass* m_opaque{};",
            "std::unique_ptr<OpaquePass> m_opaque;",
            "std::vector<OpaquePass*> m_opaque;",
            "RenderPassRegistry m_opaque;",
        ):
            with self.subTest(declaration=declaration), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary)
                write_fixture(
                    root,
                    extra_sources={
                        f"{PRIVATE_RENDERER_ROOT}/FrameHelper.h":
                            f"class FrameHelper {{ {declaration} }};\n"
                    },
                )
                result = run_checker(root)
                self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
                self.assertIn("caches concrete pass pointer m_opaque", result.stdout)

    def test_renderer_state_owners_cannot_include_or_borrow_the_whole_facade(self) -> None:
        for source in (
            '#include "Render/Renderer/SceneRenderer.h"\n',
            "class GPUDrivenFrameOwner { SceneRenderer* m_renderer; };\n",
            "void GPUDrivenFrameOwner::Prepare(SceneRenderer& renderer) {}\n",
            "class GPUDrivenFrameOwner { std::shared_ptr<SceneRenderer> m_renderer; };\n",
        ):
            with self.subTest(source=source), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary)
                write_fixture(
                    root,
                    extra_sources={f"{PRIVATE_RENDERER_ROOT}/GPUDrivenFrameOwner.h": source},
                )
                result = run_checker(root)
                self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
                self.assertIn("SceneRenderer facade", result.stdout)

    def test_renderer_state_owners_may_consume_shared_value_types(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            write_fixture(
                root,
                extra_sources={
                    f"{PRIVATE_RENDERER_ROOT}/GPUDrivenFrameOwner.h":
                        '#include "Render/Renderer/SceneRendererTypes.h"\n'
                        "class GPUDrivenFrameOwner { SceneRendererFrameStats m_stats; };\n"
                },
            )
            result = run_checker(root)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_renamed_adapter_source_cannot_hide_pass_ownership(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            write_fixture(
                root,
                extra_sources={
                    f"{FEATURE_ROOT}/HiddenState.h":
                        "class RenamedFeatureAdapter final { IRenderPass* m_pass; };\n"
                },
            )
            result = run_checker(root)
            self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
            self.assertIn("forbidden pass ownership", result.stdout)

    def test_composition_transient_lookup_and_forward_declarations_remain_legal(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            write_fixture(
                root,
                extra_sources={
                    f"{FEATURE_ROOT}/FeatureOperation.cpp":
                        "class DeferredGeometryFeatureAdapter;\n"
                        "void DefaultRenderComposition::Prepare() {\n"
                        "    auto* feature = FindFeature<DeferredGeometryFeatureAdapter>();\n"
                        "    feature->Prepare();\n"
                        "    FindFeature<PostProcessFeatureAdapter>()->SetStack(m_stack.get());\n"
                        "}\n",
                    f"{PRIVATE_RENDERER_ROOT}/SceneRenderer.cpp":
                        "class DeferredGeometryFeatureAdapter;\n"
                        "void SceneRenderer::Prepare() { composition.Prepare(); }\n",
                },
            )
            result = run_checker(root)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_comments_and_literals_do_not_create_false_ownership_or_factory_calls(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            write_fixture(
                root,
                composition=(
                    "// CreateDefaultRenderPassBundle();\n"
                    "void DefaultRenderComposition::InitializeDefaultFeatures() {\n"
                    '    const char* label = "CreateDefaultRenderPassBundle()";\n'
                    "    CreateDefaultRenderPassBundle();\n"
                    "}\n"
                ),
                extra_sources={
                    f"{PRIVATE_RENDERER_ROOT}/SceneRenderer.cpp":
                        '// #include "Features/HiddenFeatureAdapter.h"\n'
                        "/* HiddenFeatureAdapter* m_hidden;\n"
                        "   FindCompositionFeature<HiddenFeatureAdapter>(); */\n"
                        'const char* label = "HiddenFeatureAdapter m_hidden";\n'
                },
            )
            result = run_checker(root)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_missing_renderer_source_directory_fails_closed(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            write_fixture(root)
            source = root / PRIVATE_RENDERER_ROOT / "SceneRenderer.cpp"
            source.unlink()
            source.parent.rmdir()
            result = run_checker(root)
            self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
            self.assertIn("required renderer directory is missing", result.stdout)

    def test_missing_required_source_fails_closed(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            write_fixture(root)
            (root / COMPOSITION).unlink()
            result = run_checker(root)
            self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
            self.assertIn("required DefaultForwardComposition source is missing", result.stdout)


if __name__ == "__main__":
    unittest.main()
