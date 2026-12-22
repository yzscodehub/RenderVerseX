"""Exercise Bistro manifest publication using only a temporary, already cooked package."""

import hashlib
import importlib.util
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

SCRIPT = Path(__file__).resolve().parents[2] / "Samples/RenderVerseSamples/Tools/stage_bistro.py"
SPEC = importlib.util.spec_from_file_location("stage_bistro", SCRIPT)
tool = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(tool)


def write_json(path, data):
    path.write_bytes(json.dumps(data, indent=2).encode())


def snapshot(root):
    return {path.relative_to(root).as_posix(): path.read_bytes()
            for path in root.rglob("*") if path.is_file()}


class BistroManifestRefreshTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.build = Path(directory.name).resolve()
        (self.build / "CMakeCache.txt").touch()
        self.assets = self.build / "Samples/RenderVerseSamples/Release/Assets"
        self.target = self.assets / "BistroCooked"
        self.target.mkdir(parents=True)
        self.source = self.build / "source-manifest.json"
        manifest_patch = patch.object(tool, "MANIFEST", self.source)
        manifest_patch.start()
        self.addCleanup(manifest_patch.stop)
        self.scenario = {"id": "bistro-showcase", "cookedAssetIds": sorted(tool.ASSET_IDS),
                         "cameraBookmarks": [{"id": "hero"}], "captureTicks": [1, 42]}
        self.manifest = {"schema": "RVX.SampleManifest", "schemaVersion": 1, "samples": [self.scenario]}
        write_json(self.target / tool.SAMPLE_MANIFEST, self.manifest)
        self.scenario["cameraBookmarks"].append({"id": "interior"})
        write_json(self.source, self.manifest)
        self.catalog = {"schemaId": "RVX.SampleAssetCatalog", "schemaVersion": 4, "assets": []}
        for asset, kind in [(tool.MODEL_ID, "model"), (tool.ENVIRONMENT_ID, "environment")]:
            root = f"cooked/{asset}"
            (self.target / root).mkdir(parents=True)
            records = []
            for filename in ("data.rva", "CookManifest.rvxmanifest", "LICENSE.source.txt"):
                name = f"{root}/{filename}"
                file = self.target / name
                file.write_bytes(name.encode())
                records.append({"path": name, "byteCount": file.stat().st_size, "sha256": tool.digest(file)})
            self.catalog["assets"].append({
                "id": asset, "kind": kind, "path": records[0]["path"], "files": records,
                "cook": {"packageOnly": True, "cookedRoot": root, "manifestPath": records[1]["path"]},
            })
        self.inputs = {key: hashlib.sha256(key.encode()).hexdigest() for key in tool.INPUT_KEYS}
        self.inputs["sampleManifest"] = tool.digest(self.target / tool.SAMPLE_MANIFEST)
        self.seal()

    def seal(self):
        catalog = self.target / "catalog.json"
        write_json(catalog, self.catalog)
        write_json(self.target / tool.MARKER, {"inputs": self.inputs, "catalogSha256": tool.digest(catalog)})

    def refresh(self):
        with patch.object(tool.subprocess, "run", side_effect=AssertionError("unexpected cook")):
            tool.refresh_manifest(self.build, "Release")

    def assert_rejected(self, error=ValueError):
        before = snapshot(self.target)
        with self.assertRaises(error):
            self.refresh()
        self.assertEqual(snapshot(self.target), before)
        self.assertEqual(list(self.assets.glob("BistroCooked.previous-*")), [])
        self.assertEqual(list(self.assets.glob(".bi-*")), [])

    def test_refresh_preserves_inventory_provenance_and_previous_package(self):
        before = snapshot(self.target)
        self.refresh()
        backup, = self.assets.glob("BistroCooked.previous-*")
        self.assertEqual(snapshot(backup), before)
        published = snapshot(self.target)
        expected = json.loads(before[tool.MARKER])
        expected["inputs"]["sampleManifest"] = tool.digest(self.source)
        self.assertEqual(json.loads(published[tool.MARKER]), expected)
        self.assertEqual(published[tool.SAMPLE_MANIFEST], self.source.read_bytes())
        for name in (tool.SAMPLE_MANIFEST, tool.MARKER):
            del before[name], published[name]
        self.assertEqual(published, before)

    def test_unchanged_still_checks_all_hashes_without_publishing(self):
        self.source.write_bytes((self.target / tool.SAMPLE_MANIFEST).read_bytes())
        with patch.object(tool, "staging_package", side_effect=AssertionError("unexpected staging")):
            self.refresh()
            (self.target / self.catalog["assets"][1]["files"][-1]["path"]).write_bytes(b"bad")
            self.assert_rejected()

    def test_rejects_modified_published_metadata_and_artifacts(self):
        for name in ("catalog.json", tool.SAMPLE_MANIFEST, self.catalog["assets"][0]["path"]):
            with self.subTest(name=name):
                path = self.target / name
                original = path.read_bytes()
                path.write_bytes(original + b" ")
                self.assert_rejected()
                path.write_bytes(original)
        self.inputs["recipe"] = "unknown"
        self.seal()
        self.assert_rejected()

    def test_rejects_incompatible_source_and_old_manifest(self):
        self.scenario["cookedAssetIds"] = [tool.MODEL_ID]
        write_json(self.source, self.manifest)
        self.assert_rejected()
        write_json(self.target / tool.SAMPLE_MANIFEST, self.manifest)
        self.inputs["sampleManifest"] = tool.digest(self.target / tool.SAMPLE_MANIFEST)
        self.seal()
        self.scenario["cookedAssetIds"] = sorted(tool.ASSET_IDS)
        write_json(self.source, self.manifest)
        self.assert_rejected()

    def test_rejects_invalid_capture_ticks_in_either_manifest(self):
        published = self.target / tool.SAMPLE_MANIFEST
        original = published.read_bytes()
        valid_source = self.source.read_bytes()
        invalid = [None, [], 42, [True], [1.0], ["1"], [0], [-1], [3, 3], [3, 2],
                   [10_000_001], list(range(1, 4098))]
        for location in (self.source, published):
            for index, ticks in enumerate(invalid):
                with self.subTest(location=location.name, case=index):
                    published.write_bytes(original)
                    self.source.write_bytes(valid_source)
                    manifest = json.loads(location.read_bytes())
                    scenario = manifest["samples"][0]
                    if ticks is None:
                        del scenario["captureTicks"]
                    else:
                        scenario["captureTicks"] = ticks
                    write_json(location, manifest)
                    self.inputs["sampleManifest"] = tool.digest(published)
                    self.seal()
                    self.assert_rejected()

    def test_accepts_capture_tick_limits_and_ignores_other_scenarios(self):
        self.scenario["captureTicks"] = [*range(1, 4096), 10_000_000]
        self.manifest["samples"].append({"id": "other-scene", "captureTicks": []})
        write_json(self.source, self.manifest)
        self.refresh()
        self.assertEqual((self.target / tool.SAMPLE_MANIFEST).read_bytes(), self.source.read_bytes())

    def test_rejects_wrong_asset_non_package_and_escaping_inventory(self):
        entry = self.catalog["assets"][0]
        for obj, key, value in [(entry, "id", tool.ENVIRONMENT_ID), (entry["cook"], "packageOnly", False),
                                (entry["files"][-1], "path", f"cooked/{tool.MODEL_ID}/../../catalog.json")]:
            with self.subTest(key=key):
                original = obj[key]
                obj[key] = value
                self.seal()
                self.assert_rejected()
                obj[key] = original

    def test_rejects_corruption_during_copy(self):
        copy = tool.shutil.copyfile

        def corrupt(source, destination):
            copy(source, destination)
            if destination.name == "data.rva":
                destination.write_bytes(b"invalid")

        with patch.object(tool.shutil, "copyfile", side_effect=corrupt):
            self.assert_rejected()

    def test_rejects_changed_source_manifest_during_copy(self):
        copy = tool.shutil.copyfile

        def change_manifest(source, destination):
            copy(source, destination)
            self.source.write_bytes(b"changed during staging")

        with patch.object(tool.shutil, "copyfile", side_effect=change_manifest):
            self.assert_rejected()

    def test_failed_publish_restores_previous_directory(self):
        rename = Path.rename

        def fail_publish(path, destination):
            if path.name.startswith(".bi-") and destination == self.target:
                raise OSError("injected publication failure")
            return rename(path, destination)

        with patch.object(Path, "rename", fail_publish):
            self.assert_rejected(OSError)


if __name__ == "__main__":
    unittest.main()
