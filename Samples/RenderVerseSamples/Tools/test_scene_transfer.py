"""Local transfer-integrity tests. The fixture binaries contain inert bytes."""
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


ENTRY = Path(__file__).resolve().with_name("TestScenePackage.ps1")
SHELL = shutil.which("pwsh")
SAMPLE = "authored-living-room"


def digest(data):
    return hashlib.sha256(data).hexdigest()


class TransferIntegrity(unittest.TestCase):
    def setUp(self):
        self.assertTrue(SHELL and ENTRY.is_file())
        scratch = tempfile.TemporaryDirectory(prefix="RVX transfer test ")
        self.addCleanup(scratch.cleanup)
        self.directory = Path(scratch.name)
        self.scene = self.directory / "local" / "Scene [external] 空间"
        self.manifest = self.scene / "package.json"
        self.files = {}
        for name in ("Launch.ps1", "RenderVerseSamplesCooked.exe", "Shaders/DX12.sha256",
                     "Shaders/Vulkan.sha256", "Assets/数据 [1]/part.rva"):
            path = self.scene / name
            path.parent.mkdir(parents=True, exist_ok=True)
            payload = ("inert fixture " + name).encode()
            path.write_bytes(payload)
            self.files[name] = dict(path=name, bytes=len(payload), sha256=digest(payload))
        self.write_manifest(list(self.files.values()))

    def write_manifest(self, rows):
        raw = json.dumps(dict(schema="RVX.LocalCookedScene", schemaVersion=1, platform="windows-x64",
                              scene=SAMPLE, launcher="Launch.ps1", version="local-test", files=rows),
                         ensure_ascii=False).encode()
        self.pin = digest(raw)
        self.manifest.write_bytes(raw)

    def verify(self, accepted, marker, package=None):
        result = subprocess.run([SHELL, "-NoProfile", "-File", str(ENTRY), "-Package", str(package or self.scene),
                                 "-ManifestSha256", self.pin], capture_output=True, cwd=self.directory, timeout=40)
        text = (result.stdout + result.stderr).decode("utf8", "replace")
        self.assertEqual(result.returncode == 0, accepted, text)
        self.assertIn(marker, text)

    def test_transfer_with_unicode_and_literal_brackets(self):
        self.verify(True, SAMPLE)

    def test_device_syntax_is_rejected_before_directory_lookup(self):
        # A device alias for our own local fixture exercises the leading
        # double-separator guard without attempting to open a network path.
        self.verify(False, "local filesystem path", "\\\\?\\" + str(self.scene))

    def test_parent_junction_is_not_a_local_inventory(self):
        alias = self.directory / "alias"
        command = ("$ErrorActionPreference = 'Stop'; "
                   "New-Item -ItemType Junction -Path ./alias -Target (Resolve-Path -LiteralPath ./local).Path "
                   "| Out-Null")
        subprocess.run([SHELL, "-NoProfile", "-Command", command],
                       cwd=self.directory, check=True, capture_output=True, timeout=30)
        self.assertTrue(alias.is_junction())
        self.assertEqual(alias.resolve(strict=True), self.scene.parent.resolve(strict=True))
        try:
            self.verify(False, "Links and junctions", alias / self.scene.name)
        finally:
            # Remove just the scratch link, leaving the fixture intact.
            self.assertTrue(alias.is_junction() and alias.parent == self.directory)
            alias.rmdir()
        self.assertTrue(self.manifest.is_file())

    def test_extra_file(self):
        (self.scene / "side.dll").write_bytes(b"")
        self.verify(False, "Unexpected file")

    def test_missing_file(self):
        (self.scene / "Launch.ps1").rename(self.directory / "not-in-scene")
        self.verify(False, "Missing file")

    def test_same_length_replacement(self):
        path = self.scene / "Launch.ps1"
        path.write_bytes(b"x" * len(path.read_bytes()))
        self.verify(False, "Size or SHA-256 mismatch")

    def test_manifest_substitution(self):
        self.manifest.write_bytes(self.manifest.read_bytes() + b"\n")
        self.verify(False, "differs from the supplied digest")

    def test_parent_components_not_consumed(self):
        entry = self.files["Launch.ps1"]
        self.write_manifest([*self.files.values(), dict(entry, path="../escape")])
        self.verify(False, "Invalid or repeated inventory entry")

    def test_case_colliding_inventory(self):
        self.write_manifest([*self.files.values(), dict(self.files["Launch.ps1"], path="LAUNCH.PS1")])
        self.verify(False, "Invalid or repeated inventory entry")


if __name__ == "__main__":
    unittest.main()
