#!/usr/bin/env python3
"""Tests for the parts of rvx.py that decide whether a result is a regression."""
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import rvx  # noqa: E402


def image(path: Path, pixels: bytes, width: int = 2, height: int = 1) -> Path:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(b"P6\n# comment\n%d %d\n255\n" % (width, height) + pixels)
    return path


class CompareImagesTests(unittest.TestCase):
    def setUp(self) -> None:
        self.folder = tempfile.TemporaryDirectory()
        self.addCleanup(self.folder.cleanup)
        root = Path(self.folder.name)
        self.base = image(root / "a.ppm", bytes(6))
        self.near = image(root / "b.ppm", bytes([0, 0, 2, 0, 0, 0]))
        self.wide = image(root / "c.ppm", bytes(9), width=3)

    def test_identical_images_match(self) -> None:
        self.assertEqual(rvx.compare_images(self.base, self.base, None), "")

    def test_any_difference_fails_without_tolerance(self) -> None:
        self.assertIn("largest 2", rvx.compare_images(self.base, self.near, None))

    def test_both_limits_apply(self) -> None:
        self.assertEqual(rvx.compare_images(self.base, self.near, {"max": 2, "mean": 1}), "")
        self.assertTrue(rvx.compare_images(self.base, self.near, {"max": 1, "mean": 1}))
        self.assertTrue(rvx.compare_images(self.base, self.near, {"max": 2, "mean": 0.1}))

    def test_size_change_fails_even_with_tolerance(self) -> None:
        self.assertIn("size changed", rvx.compare_images(self.base, self.wide, {"max": 255, "mean": 255}))


class CompareResultsTests(unittest.TestCase):
    def problems(self, before: dict, after: dict) -> list[str]:
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            image(root / "baseline/images/room.ppm", bytes(6))
            image(root / "latest/images/room.ppm", bytes([9, 0, 0, 0, 0, 0]))
            (root / "baseline/result.json").write_text(
                json.dumps({"commit": "0" * 40, **before}), encoding="utf-8")
            with mock.patch.object(rvx, "BASELINE", root / "baseline"), \
                    mock.patch.object(rvx, "LATEST", root / "latest"), \
                    mock.patch.object(rvx, "load_captures", lambda: [{"id": "room"}]):
                return rvx.compare(after)

    def test_only_new_failures_count(self) -> None:
        before = {"tests": {"unit": {"total": 2, "failed": ["old"], "notRun": []}}}
        after = {"tests": {"unit": {"total": 2, "failed": ["new", "old"], "notRun": ["gone"]}}}
        self.assertEqual(self.problems(before, after),
                         ["test now fails: new", "test no longer runs: gone"])

    def test_changed_and_missing_captures_count(self) -> None:
        before = {"captures": {"room": "ok"}}
        self.assertIn("changed", self.problems(before, {"captures": {"room": "ok"}})[0])
        self.assertIn("no longer renders", self.problems(before, {"captures": {"room": "crash"}})[0])

    def test_failures_count_when_there_is_no_baseline(self) -> None:
        with tempfile.TemporaryDirectory() as folder, \
                mock.patch.object(rvx, "BASELINE", Path(folder) / "missing"):
            after = {"tests": {"unit": {"total": 1, "failed": ["a"], "notRun": ["b"]}},
                     "captures": {"room": "crash", "water": "ok"}}
            self.assertEqual(rvx.compare(after), ["test fails: a", "capture room: crash"])

    def test_capture_that_never_worked_is_not_a_regression(self) -> None:
        self.assertEqual(self.problems({"captures": {"room": "crash"}},
                                       {"captures": {"room": "crash"}}), [])


class AcceptBaselineTests(unittest.TestCase):
    def accept(self, failed: list[str], allow: bool) -> bool:
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            (root / "latest").mkdir()
            (root / "latest/result.json").write_text(json.dumps({
                "commit": "0" * 40, "modified": False,
                "tests": {"unit": {"total": 1, "failed": failed, "notRun": []}}}), encoding="utf-8")
            with mock.patch.object(rvx, "BASELINE", root / "baseline"), \
                    mock.patch.object(rvx, "LATEST", root / "latest"):
                try:
                    rvx.accept_baseline(allow)
                except SystemExit:
                    pass
                return (root / "baseline/result.json").is_file()

    def test_failures_need_an_explicit_flag(self) -> None:
        self.assertTrue(self.accept([], False))
        self.assertFalse(self.accept(["broken"], False))
        self.assertTrue(self.accept(["broken"], True))


if __name__ == "__main__":
    unittest.main()
