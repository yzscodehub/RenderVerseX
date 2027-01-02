"""Tests for lint.py. Run: python Tools/test_lint.py"""
from __future__ import annotations

import unittest

import lint


class LintTests(unittest.TestCase):
    def test_reads_changed_lines_per_file(self) -> None:
        diff = ("--- a/One.cpp\n+++ b/One.cpp\n@@ -3 +3,2 @@ void A()\n+x\n+y\n@@ -9,4 +10,0 @@\n-gone\n"
                "--- /dev/null\n+++ b/Two.h\n@@ -0,0 +1 @@\n+z\n--- a/Old.cpp\n+++ /dev/null\n@@ -1,5 +0,0 @@\n")
        self.assertEqual(lint.parse_changed_lines(diff), {"One.cpp": [(3, 4)], "Two.h": [(1, 1)]})

    def test_keeps_the_namespace_indentation_of_a_file(self) -> None:
        self.assertEqual(lint.namespace_style("#pragma once\nnamespace RVX\n{\n    struct A;\n}\n"), "All")
        self.assertEqual(lint.namespace_style("namespace RVX::Viewer\n{\nnamespace\n{\n    int a;\n}\n}\n"), "Inner")

    def test_limits_the_size_of_files(self) -> None:
        self.assertEqual(lint.check_size("Source/A.cpp", 1500, None), "")
        self.assertIn("limit", lint.check_size("Source/A.cpp", 1501, None))
        self.assertIn("limit", lint.check_size("Source/A.cpp", 1501, 1400))
        self.assertEqual(lint.check_size("Source/A.cpp", 3020, 3000), "")
        self.assertIn("grew", lint.check_size("Source/A.cpp", 3021, 3000))
        self.assertEqual(lint.check_size("Tests/main.cpp", 9000, 100), "")

    def test_checks_commit_subjects(self) -> None:
        good = ["fix(render): keep depth", "docs: plan", "feat(asset-import, render): glass", "Merge branch 'x'"]
        self.assertEqual(lint.check_subjects([good[0], good[1], good[3]]), [])
        self.assertEqual(len(lint.check_subjects(["Add a viewer", "fix(render) missing colon", "fix: "])), 3)


if __name__ == "__main__":
    unittest.main()
