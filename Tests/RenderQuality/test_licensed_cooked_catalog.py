"""Cooked catalog license provenance: actual cooker/publisher integration."""
import argparse
import copy
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile
import unittest


class LicensedCatalogTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory(prefix="rvx-licensed-", dir=ARGS.build_root)
        cls.root = Path(cls.temp.name)
        cls.source = cls.root / "source"
        cls.source.mkdir()
        fixture = Path(__file__).resolve().parents[1] / "Fixtures/ModelViewer/R7Triangle.gltf"
        (cls.source / "scene.gltf").write_bytes(fixture.read_bytes())
        # Inline fixture buffers only: no external binary fixtures are guessed.
        (cls.source / "license.txt").write_text("Test fixture attribution\n", encoding="utf-8")
        cls.package = cls.root / "package"
        (cls.package / "cooked").mkdir(parents=True)
        cls.cooked = cls.package / "cooked/model"
        result = subprocess.run([ARGS.cook, "--source", str(cls.source), "--output", str(cls.cooked),
            "--model-only", "--non-recursive", "--fail-on-errors"], capture_output=True, text=True)
        if result.returncode:
            raise RuntimeError(result.stdout + result.stderr)
        cls.empty = cls.package / "empty.json"
        cls.empty.write_text(json.dumps({"schemaId":"RVX.SampleAssetCatalog",
                                       "schemaVersion":4,"assets":[]}), encoding="utf-8")
        cls.entry = {"id":"fixture", "kind":"model", "path":"scene.gltf",
            "usagePolicy":"development-only", "qualificationEligible":False,
            "redistributable":True, "attribution":"Test author credit",
            "source":{"name":"Test", "uri":"https://example.invalid/test", "version":"1", "author":"Test author"},
            "license":{"spdxId":"CC-BY-4.0", "file":"license.txt", "coverage":"complete-declared-package"},
            "files":[{"path":p.name,"byteCount":p.stat().st_size,
                      "sha256":hashlib.sha256(p.read_bytes()).hexdigest()}
                     for p in (cls.source/"scene.gltf",cls.source/"license.txt")]}

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def publish(self, entry, extra=()):
        catalog = self.source / "catalog.json"
        catalog.write_text(json.dumps({"schemaId":"RVX.SampleAssetCatalog", "schemaVersion":4,
                                      "assets":[entry]}), encoding="utf-8")
        output = self.package / (self._testMethodName + ".json")
        args = [ARGS.writer, "--input-catalog", str(self.empty), "--output-catalog", str(output),
            "--source-catalog", str(catalog), "--asset-root", str(self.package),
            "--source-root", str(self.source), "--cooked-root", str(self.cooked),
            "--manifest", str(self.cooked/"CookManifest.rvxmanifest"),
            "--cooked-root-relative", "cooked/model", "--asset-path-relative", "cooked/model/scene.rva",
            "--asset-id", "fixture-cooked", "--source-path", "scene.gltf", "--derived-from", "fixture",
            "--source-name", "Ignored caller name", "--source-uri", "repo://fixture", "--source-version", "1",
            "--attribution", "Ignored caller attribution", "--modification-notice", "Cooked for tests",
            "--generation-recipe", "licensed-test-v1", "--usage-policy", "development-only",
            "--qualification-eligible", "false", *extra]
        return subprocess.run(args, capture_output=True, text=True), output

    def test_preserves_metadata_and_hashes_staged_license(self):
        result, output = self.publish(copy.deepcopy(self.entry))
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        entry = json.loads(output.read_text())["assets"][0]
        self.assertEqual(entry["source"], self.entry["source"])
        self.assertEqual(entry["attribution"], self.entry["attribution"])
        self.assertEqual(entry["license"]["spdxId"], "CC-BY-4.0")
        self.assertFalse(entry["qualificationEligible"])
        license_path = self.package / entry["license"]["file"]
        self.assertEqual(license_path.read_bytes(), (self.source/"license.txt").read_bytes())
        record = next(f for f in entry["files"] if f["path"] == entry["license"]["file"])
        self.assertEqual(record["sha256"], hashlib.sha256(license_path.read_bytes()).hexdigest())

    def test_bad_license_hash_rejected(self):
        entry = copy.deepcopy(self.entry)
        entry["files"][1]["sha256"] = "0" * 64
        result, output = self.publish(entry)
        self.assertNotEqual(result.returncode, 0)
        self.assertFalse(output.exists())

    def test_usage_promotion_rejected(self):
        result, output = self.publish(copy.deepcopy(self.entry),
            ("--usage-policy", "required-qualification", "--qualification-eligible", "true"))
        self.assertNotEqual(result.returncode, 0)
        self.assertFalse(output.exists())

    def test_source_path_substitution_rejected(self):
        entry = copy.deepcopy(self.entry)
        entry["path"] = "license.txt"
        result, _ = self.publish(entry)
        self.assertNotEqual(result.returncode, 0)

    def test_license_escape_rejected(self):
        entry = copy.deepcopy(self.entry)
        entry["license"]["file"] = "../license.txt"
        result, _ = self.publish(entry)
        self.assertNotEqual(result.returncode, 0)

    def test_missing_license_declaration_rejected(self):
        entry = copy.deepcopy(self.entry)
        del entry["license"]
        result, _ = self.publish(entry)
        self.assertNotEqual(result.returncode, 0)

    def test_runtime_only_source_inventory_still_pins_declared_license(self):
        entry = copy.deepcopy(self.entry)
        entry["files"].pop()
        result, output = self.publish(entry)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        cooked = json.loads(output.read_text())["assets"][0]
        record = next(f for f in cooked["files"] if f["purpose"] == "license")
        self.assertEqual(record["sha256"], hashlib.sha256((self.source/"license.txt").read_bytes()).hexdigest())

    def test_nonredistributable_rejected(self):
        entry = copy.deepcopy(self.entry)
        entry["redistributable"] = False
        result, _ = self.publish(entry)
        self.assertNotEqual(result.returncode, 0)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--writer", required=True)
    parser.add_argument("--cook", required=True)
    parser.add_argument("--build-root", required=True)
    ARGS, remaining = parser.parse_known_args()
    result = unittest.main(argv=[__file__, *remaining], exit=False).result
    raise SystemExit(0 if result.wasSuccessful() and result.testsRun and not result.skipped else 1)
