#!/usr/bin/env python3
"""Self-tests for dependency-aware validation planning."""

from __future__ import annotations

import json
import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

from architecture_gate_common import GateInputError
from module_policy import Module, Policy, Target
from plan_validation import (
    EVIDENCE_SCHEMA, _read_evidence, build_plan, discover_changed_files, discover_git_changes,
)


def module(module_id: str, path: str, dependencies: set[str]) -> Module:
    return Module(
        id=module_id,
        path=Path(path),
        domain="tests" if module_id == "Tests" else "runtime",
        layer="validation" if module_id == "Tests" else "feature",
        public_include_prefixes=(module_id,),
        allowed_modules=frozenset({module_id, *dependencies}),
        shipping_allowed=module_id != "Tests",
        deferred=False,
        owner="test",
    )


class ValidationPlannerTests(unittest.TestCase):
    def setUp(self) -> None:
        self.temporary = tempfile.TemporaryDirectory()
        root = Path(self.temporary.name).resolve()
        modules = {
            "Core": module("Core", "Source/Runtime/Core", set()),
            "AI": module("AI", "Source/Runtime/AI", {"Core"}),
            "RHI_DX11": module("RHI_DX11", "Source/Runtime/RHI_DX11", {"Core"}),
            "RHI_DX12": module("RHI_DX12", "Source/Runtime/RHI_DX12", {"Core"}),
            "RHI_OpenGL": module("RHI_OpenGL", "Source/Runtime/RHI_OpenGL", {"Core"}),
            "Tests": module(
                "Tests", "Tests", {"AI", "Core", "RHI_DX11", "RHI_DX12", "RHI_OpenGL"}
            ),
        }
        for entry in modules.values():
            (root / entry.path).mkdir(parents=True)
        targets = tuple(
            Target(
                name=f"RVX_{module_id}", aliases=(f"RVX::{module_id}",),
                module=module_id, type="EXECUTABLE" if module_id == "Tests" else "STATIC_LIBRARY",
                source_directory=str(root / entry.path),
                binary_directory=str(root / "build" / module_id), infrastructure=False,
                sources=(f"Private/{module_id}.cpp",), link_libraries=(),
                interface_link_libraries=(), include_directories=(),
                interface_include_directories=(),
            )
            for module_id, entry in modules.items()
        )
        (root / "build").mkdir()
        self.policy = Policy(
            root=root,
            manifest_path=root / "manifest.json",
            inventory_path=root / "inventory.json",
            modules=modules,
            prefix_to_module={key.casefold(): key for key in modules},
            targets=targets,
            target_to_module={
                name: module_id
                for module_id in modules
                for name in (f"RVX_{module_id}", f"RVX::{module_id}")
            },
            disabled_modules=frozenset(),
            source_root=root,
            binary_root=root / "build",
        )
        self.unqualified = {
            "qualifiedCodePullRequests": 0,
            "qualifiedNightlies": 0,
            "plannerMisses": 0,
            "qualified": False,
        }
        self.qualified = {
            "qualifiedCodePullRequests": 10,
            "qualifiedNightlies": 3,
            "plannerMisses": 0,
            "qualified": True,
        }

    def tearDown(self) -> None:
        self.temporary.cleanup()

    def plan(self, files: list[str], mode: str = "observation", qualified: bool = False):
        return build_plan(
            self.policy,
            files,
            base_ref="base",
            head_ref="head",
            mode=mode,
            evidence=self.qualified if qualified else self.unqualified,
        )

    def test_observation_mode_never_reduces_required_matrix(self) -> None:
        plan = self.plan(["Source/Runtime/AI/Private/A.cpp"])
        self.assertTrue(plan["enforcement"]["runFullMatrix"])
        self.assertEqual(plan["enforcement"]["reason"], "observation-mode")
        self.assertIn("shipping", plan["enforcement"]["requiredJobs"])
        self.assertTrue(plan["proposedSelection"]["integrationRequired"])

    def test_reverse_closure_selects_consumers_and_compatibility_backends(self) -> None:
        plan = self.plan(["Source/Runtime/Core/Private/Core.cpp"])
        self.assertEqual(
            plan["affectedModules"],
            ["AI", "Core", "RHI_DX11", "RHI_DX12", "RHI_OpenGL", "Tests"],
        )
        self.assertEqual(plan["proposedSelection"]["compatibilityBackends"], ["DX11", "OpenGL"])
        self.assertEqual(plan["proposedSelection"]["portableUnit"]["Linux"], "full")
        self.assertEqual(
            plan["proposedSelection"]["portableUnit"]["Windows"],
            "platform-sensitive-affected",
        )
        self.assertEqual(
            plan["proposedSelection"]["portableUnit"]["macOS"],
            "platform-sensitive-affected",
        )

    def test_narrow_feature_change_proposes_linux_portable_unit_only(self) -> None:
        plan = self.plan(["Source/Runtime/AI/Private/A.cpp"])
        self.assertEqual(plan["changedModules"], ["AI"])
        self.assertEqual(plan["affectedModules"], ["AI", "Tests"])
        self.assertEqual(plan["proposedSelection"]["compatibilityBackends"], [])
        self.assertEqual(plan["proposedSelection"]["portableUnit"]["Linux"], "full")
        self.assertEqual(plan["proposedSelection"]["portableUnit"]["Windows"], "none")
        self.assertEqual(plan["proposedSelection"]["portableUnit"]["macOS"], "none")

    def test_primary_backend_change_does_not_select_compatibility_backends(self) -> None:
        plan = self.plan(["Source/Runtime/RHI_DX12/Private/DX12Device.cpp"])
        self.assertEqual(plan["changedModules"], ["RHI_DX12"])
        self.assertEqual(plan["proposedSelection"]["compatibilityBackends"], [])
        self.assertEqual(
            plan["proposedSelection"]["portableUnit"]["Windows"],
            "platform-sensitive-affected",
        )

    def test_unknown_and_global_changes_fail_open_to_full_matrix(self) -> None:
        for changed in (["new-root-file.xyz"], ["CMakeLists.txt"], [".github/workflows/ci.yml"]):
            with self.subTest(changed=changed):
                plan = self.plan(changed, mode="selective", qualified=True)
                self.assertTrue(plan["enforcement"]["runFullMatrix"])
                self.assertEqual(plan["enforcement"]["reason"], "unknown-or-global-change")
                self.assertEqual(
                    plan["proposedSelection"]["compatibilityBackends"],
                    ["DX11", "OpenGL"],
                )
                self.assertEqual(plan["proposedSelection"]["portableUnit"]["Windows"], "full")
                self.assertEqual(plan["proposedSelection"]["portableUnit"]["macOS"], "full")

    def test_selective_mode_requires_observation_threshold(self) -> None:
        unqualified = self.plan(["Source/Runtime/AI/Private/A.cpp"], mode="selective")
        qualified = self.plan(
            ["Source/Runtime/AI/Private/A.cpp"], mode="selective", qualified=True
        )
        self.assertTrue(unqualified["enforcement"]["runFullMatrix"])
        self.assertFalse(qualified["enforcement"]["runFullMatrix"])
        self.assertEqual(qualified["enforcement"]["reason"], "dependency-selection-qualified")

    def test_empty_change_set_fails_open(self) -> None:
        plan = self.plan([], mode="selective", qualified=True)
        self.assertTrue(plan["enforcement"]["runFullMatrix"])
        self.assertEqual(plan["enforcement"]["reason"], "empty-change-set")

    def test_invalid_changed_path_is_rejected(self) -> None:
        for path in (
            "", " ", ".", "..", "../outside.cpp", "/abs", r"\root", r"\\host\share",
            "C:/abs", r"C:relative", "Docs/C:relative", "Docs/a:stream", "Docs//a",
            "Docs/./a", "Docs/", r"Docs\..\a", " Docs/a", "Docs/a ", "Docs/a.",
            "Docs/NUL.txt", "Docs/a\0b", "Docs/a\nb", "Docs/\udcff",
        ):
            with self.subTest(path=path), self.assertRaises(GateInputError):
                self.plan(["README.md", path])

    def test_nested_build_logic_takes_precedence_over_ownership(self) -> None:
        for name in ("CMakeLists.txt", "Find Foo.CMAKE", "config.cmake.in",
                     "CMakePresets.json", "CMakeUserPresets.json", "vcpkg.json"):
            with self.subTest(name=name):
                path = "Source/Runtime/AI/sub/" + name
                plan = self.plan([path.replace("/", "\\")], "selective", True)
                self.assertEqual(plan["globalSensitiveFiles"], [path])
                self.assertEqual(plan["enforcement"]["reason"], "unknown-or-global-change")
                self.assertEqual(plan["proposedSelection"]["portableUnit"]["macOS"], "full")
        files = ["Docs/CMake.md", "Source/Runtime/AI/CMakeHelper.cpp", "Docs/cmake/guide.md"]
        narrow = self.plan(files, "selective", True)
        self.assertFalse(narrow["enforcement"]["runFullMatrix"])
        self.assertEqual(narrow["affectedModules"], ["AI", "Tests"])
        self.assertEqual(narrow, self.plan([files[1].replace("/", "\\"), *files],
                                           "selective", True))

    def test_git_moves_keep_both_owners_and_deleted_build_logic(self) -> None:
        root = self.policy.root
        hooks = root / "empty-hooks"
        hooks.mkdir()

        def git(*args: str) -> None:
            subprocess.run(["git", "-c", f"core.hooksPath={hooks.as_posix()}",
                            "-c", "user.name=Planner", "-c",
                            "user.email=planner@example.invalid", "-c",
                            "commit.gpgSign=false", *args], cwd=root, check=True,
                           capture_output=True)

        git("init")
        git("config", "diff.renames", "true")
        old = "Source/Runtime/Core/Old name.cpp"
        new = "Source/Runtime/AI/新 name.cpp"
        build = "Source/Runtime/AI/CMakeLists.txt"
        doc = "Docs/notes.md"
        (root / "Docs").mkdir()
        (root / old).write_bytes(b"int value;\n")
        (root / build).write_bytes(b"project(example)\n")
        git("add", "--", old, build)
        git("commit", "-m", "base")
        git("mv", old, new)
        git("commit", "-m", "move source")
        paths = discover_changed_files(root, "HEAD^", "HEAD")
        self.assertEqual(paths, sorted([old, new]))
        plan = self.plan(paths, "selective", True)
        self.assertEqual(plan["changedModules"], ["AI", "Core"])
        self.assertIn("RHI_DX11", plan["affectedModules"])
        git("mv", build, doc)
        git("commit", "-m", "move build file")
        paths = discover_changed_files(root, "HEAD^", "HEAD")
        self.assertEqual(paths, sorted([build, doc]))
        self.assertTrue(self.plan(paths, "selective", True)["enforcement"]["runFullMatrix"])
        self.assertEqual(discover_changed_files(root, "HEAD", "HEAD"), [])

        # A user's diff.ignoreSubmodules must not hide a changed gitlink.
        git("config", "diff.ignoreSubmodules", "all")
        for revision in ("HEAD^", "HEAD"):
            oid = subprocess.check_output(["git", "rev-parse", revision], cwd=root).decode().strip()
            git("update-index", "--add", "--cacheinfo", f"160000,{oid},vendor")
            git("commit", "-m", "update gitlink")
        self.assertEqual(discover_changed_files(root, "HEAD^", "HEAD"), ["vendor"])

        # Store a real symlink entry in Git without creating a Windows symlink.
        link = "Source/Runtime/AI/Linked.cpp"
        blob = subprocess.check_output(["git", "hash-object", "-w", "--stdin"], cwd=root,
                                       input=b"../Core/Private/Owner.cpp").decode().strip()
        git("update-index", "--add", "--cacheinfo", f"120000,{blob},{link}")
        git("commit", "-m", "record link without checkout")
        self.assertFalse((root / link).is_symlink())
        changes = discover_git_changes(root, "HEAD^", "HEAD")
        self.assertEqual(changes.indirect, {link})
        plan = self.plan(changes, "selective", True)
        self.assertEqual(plan["unknownFiles"], [link])
        self.assertTrue(plan["enforcement"]["runFullMatrix"])

    def test_docs_directory_does_not_exempt_policy_or_unknown_inputs(self) -> None:
        for path in ("Docs/engine-capabilities.json", "Docs/unknown/rule.json",
                     "Docs/scripts/test.py", "Docs/module-boundaries.json"):
            with self.subTest(path=path):
                plan = self.plan([path, "Docs/README.md"], "selective", True)
                self.assertEqual(plan["documentationFiles"], ["Docs/README.md"])
                self.assertTrue(plan["enforcement"]["runFullMatrix"])
                self.assertEqual(plan["enforcement"]["reason"], "unknown-or-global-change")
        for ref in ("--stat", "HEAD\0", " "):
            with self.subTest(ref=ref), self.assertRaises(GateInputError):
                discover_changed_files(self.policy.root, ref, "HEAD")

    def test_link_replacement_cannot_mask_original_ownership(self) -> None:
        source = "Source/Runtime/Core/Private/Linked.cpp"
        target = self.policy.root / "Source/Runtime/AI/Private/Changed.cpp"
        with patch.object(Path, "resolve", return_value=target):
            plan = self.plan([source], "selective", True)
        self.assertEqual(plan["changedModules"], ["AI", "Core"])
        self.assertEqual(plan["unknownFiles"], [source])
        self.assertTrue(plan["enforcement"]["runFullMatrix"])
        with patch.object(Path, "resolve", side_effect=OSError("unresolvable")):
            self.assertTrue(self.plan(["Docs/link.md"], "selective", True)["enforcement"]["runFullMatrix"])

    def test_malformed_git_output_is_rejected(self) -> None:
        for output in (b"Docs/a", b"Docs/a\0\0", b"Docs/\xff\0", b"Docs\\a\0",
                       b"Docs/../a\0", b"Docs/a\r\nb\0"):
            result = subprocess.CompletedProcess([], 0, output, b"")
            with self.subTest(output=output), patch("plan_validation.subprocess.run",
                                                    return_value=result):
                with self.assertRaises(GateInputError):
                    discover_changed_files(self.policy.root, "base", "head")

    def test_evidence_is_strict_and_thresholded(self) -> None:
        evidence_path = self.policy.root / "evidence.json"
        evidence_path.write_text(json.dumps({
            "schema": EVIDENCE_SCHEMA,
            "schemaVersion": 1,
            "qualifiedCodePullRequests": 10,
            "qualifiedNightlies": 3,
            "plannerMisses": 0,
        }), encoding="utf-8")
        self.assertTrue(_read_evidence(evidence_path)["qualified"])
        data = json.loads(evidence_path.read_text(encoding="utf-8"))
        data["plannerMisses"] = 1
        evidence_path.write_text(json.dumps(data), encoding="utf-8")
        self.assertFalse(_read_evidence(evidence_path)["qualified"])
        data["unexpected"] = True
        evidence_path.write_text(json.dumps(data), encoding="utf-8")
        with self.assertRaises(GateInputError):
            _read_evidence(evidence_path)

    def test_plan_hash_is_stable(self) -> None:
        first = self.plan(["Source/Runtime/AI/Private/A.cpp"])
        second = self.plan(["Source/Runtime/AI/Private/A.cpp"])
        self.assertEqual(first["planHash"], second["planHash"])


if __name__ == "__main__":
    unittest.main()
