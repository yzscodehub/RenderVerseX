"""Exercise named environment quality through the real RVXCook CLI and V2 bytes."""

import argparse
import hashlib
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest


class Reader:
    def __init__(self, data):
        self.data = data
        self.offset = 0

    def bytes(self, count):
        if count < 0 or self.offset + count > len(self.data):
            raise ValueError("truncated environment artifact")
        result = self.data[self.offset:self.offset + count]
        self.offset += count
        return result

    def unpack(self, format_string):
        return struct.unpack(format_string, self.bytes(struct.calcsize(format_string)))


def read_environment(data):
    reader = Reader(data)
    magic = b"RVX_ENVIRONMENT_ARTIFACT_V2"
    if reader.bytes(len(magic)) != magic:
        raise ValueError("unexpected environment magic")
    version, size = reader.unpack("<IQ")
    digest = reader.bytes(32)
    payload = reader.bytes(size)
    if version != 2 or reader.offset != len(data):
        raise ValueError("invalid environment envelope")
    if hashlib.sha256(payload).digest() != digest:
        raise ValueError("environment payload hash mismatch")
    reader = Reader(payload)
    source = reader.bytes(reader.unpack("<I")[0]).decode("utf-8")
    options_hash, intensity, count = reader.unpack("<QfI")
    if count != 4:
        raise ValueError("expected four IBL texture sections")
    textures = []
    for expected_role in range(count):
        role, cubemap, reserved, width, height, mips, layers, elements = reader.unpack("<BBHIIIIQ")
        section_digest = reader.bytes(32)
        section = reader.bytes(elements * 2)
        if role != expected_role or reserved != 0:
            raise ValueError("invalid environment texture metadata")
        if hashlib.sha256(section).digest() != section_digest:
            raise ValueError("environment texture hash mismatch")
        expected_elements = sum(max(1, width >> mip) * max(1, height >> mip)
                                * layers * 4 for mip in range(mips))
        if elements != expected_elements:
            raise ValueError("environment texture extent/payload mismatch")
        textures.append((width, height, mips, layers, cubemap))
    if reader.offset != len(payload):
        raise ValueError("trailing environment payload")
    return {"source": source, "options_hash": options_hash,
            "intensity": intensity, "textures": textures}


def read_manifest(path):
    return dict(line.split("=", 1) for line in path.read_text(encoding="utf-8").splitlines()
                if "=" in line)


def probe_volume(red=1.0):
    # 2x2x2 probes. Each row after the header holds two eight-texel probes.
    header = [2, 2, 2, 1, 0, 0, 0, 0, 1, 1, 1] + [0] * 53
    probe = [red, 0.5, 0.25, 2] * 6 + [4] * 6 + [1, 0]
    return b"RVXIPV01" + struct.pack("<II320e", 16, 5, *header, *(probe * 8))


class EnvironmentCookProfile(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.directory = tempfile.TemporaryDirectory(prefix="environment-profile-", dir=ARGS.build_root)
        cls.addClassCleanup(cls.directory.cleanup)
        cls.root = Path(cls.directory.name)
        cls.source = cls.root / "source"
        cls.source.mkdir()
        # Non-constant HDR input: changing quality must affect actual convolved bytes,
        # not only an options hash in otherwise identical fixture metadata.
        (cls.source / "sky.hdr").write_bytes(
            b"#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 2 +X 4\n"
            + bytes([128, 64, 32, 129, 64, 128, 32, 129,
                     32, 64, 128, 129, 128, 128, 128, 129]) * 2)
        cls.products = {}
        for quality in ("validation", "low", "default", "high"):
            cls.products[quality] = cls.cook(quality, f"environment.quality={quality}\n")

    @classmethod
    def invoke(cls, name, content, *, source=None, recursive=False):
        output = cls.root / name
        arguments = [ARGS.cook, "--source", str(source or cls.source), "--output", str(output),
                     "--fail-on-errors"]
        if not recursive:
            arguments.append("--non-recursive")
        if content is not None:
            profile = cls.root / f"{name}.rvxprofile"
            profile.write_text("RVX_COOK_PROFILE_V1\n" + content, encoding="utf-8")
            arguments += ["--profile", str(profile)]
        result = subprocess.run(arguments, capture_output=True, text=True, timeout=240)
        return output, result

    @classmethod
    def cook(cls, name, content):
        output, result = cls.invoke(name, content)
        if result.returncode != 0:
            raise AssertionError(result.stdout + result.stderr)
        artifact = (output / "sky.rva").read_bytes()
        manifest = read_manifest(output / "CookManifest.rvxmanifest")
        if manifest.get("successCount") != "1" or manifest.get("failureCount") != "0":
            raise AssertionError("environment cook did not produce exactly one successful asset")
        return artifact, read_environment(artifact), manifest

    def test_named_profiles_produce_exact_texture_dimensions(self):
        expected = {"validation": (8, 2, 4), "low": (32, 8, 5),
                    "default": (64, 16, 6), "high": (128, 32, 7)}
        for quality, (cube, irradiance, prefilter_mips) in expected.items():
            with self.subTest(quality=quality):
                artifact = self.products[quality][1]
                self.assertEqual(artifact["source"], "sky.hdr")
                self.assertEqual(artifact["intensity"], 1.0)
                self.assertEqual(artifact["textures"], [
                    (cube, cube, 1, 6, 1), (irradiance, irradiance, 1, 6, 1),
                    (cube, cube, prefilter_mips, 6, 1), (cube, cube, 1, 1, 0)])

    def test_profile_is_bound_to_settings_recipe_and_artifact_hashes(self):
        settings_hashes, options_hashes, recipe_hashes, artifact_hashes = set(), set(), set(), set()
        for ordinal, quality in enumerate(("validation", "low", "default", "high")):
            data, artifact, manifest = self.products[quality]
            with self.subTest(quality=quality):
                settings = manifest["entry.0.cookSettings"].replace("\\n", "\n")
                self.assertIn(f"environment.quality={ordinal}\n", settings)
                self.assertIn("environment.exposure=1\n", settings)
                self.assertIn("environment.applyGamma=0\n", settings)
                self.assertEqual(hashlib.sha256(settings.encode()).hexdigest(),
                                 manifest["entry.0.cookSettingsHash"])
                self.assertEqual(hashlib.sha256(data).hexdigest(),
                                 manifest["entry.0.artifact.0.sha256"])
                self.assertNotEqual(artifact["options_hash"], 0)
                settings_hashes.add(manifest["entry.0.cookSettingsHash"])
                options_hashes.add(artifact["options_hash"])
                recipe_hashes.add(manifest["entry.0.recipeHash"])
                artifact_hashes.add(manifest["entry.0.artifact.0.sha256"])
        for identities in (settings_hashes, options_hashes, recipe_hashes, artifact_hashes):
            self.assertEqual(len(identities), 4)

    def test_low_and_high_clean_cooks_are_byte_identical(self):
        for quality in ("low", "high"):
            with self.subTest(quality=quality):
                repeated = self.cook(quality + "-repeat", f"environment.quality={quality}\n")
                self.assertEqual(repeated, self.products[quality])

    def test_omitted_profile_preserves_existing_low_default(self):
        self.assertEqual(self.cook("implicit-low", None), self.products["low"])

    def test_local_irradiance_binds_consumed_source_without_changing_static_ibl(self):
        probes = self.source / "Sky19-world.rvxprobes"
        probes.write_bytes(probe_volume())
        self.addCleanup(probes.unlink, missing_ok=True)
        legacy = self.products["validation"]
        self.assertEqual(self.cook("ignored-probes", "environment.quality=validation\n"), legacy)

        def cook_volume(path):
            name = path.relative_to(self.source).as_posix()
            profile = f"environment.localIrradiance={name}\nenvironment.quality=validation\n"
            output, result = self.invoke("local-volume", profile)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            manifest = read_manifest(output / "CookManifest.rvxmanifest")
            self.assertEqual(manifest["entryCount"], "1")
            self.assertEqual(manifest["entry.0.sourceDependencyCount"], "1")
            self.assertEqual(manifest["entry.0.sourceDependency.0.path"], name)
            source = path.read_bytes()
            self.assertEqual(manifest["entry.0.sourceDependency.0.byteCount"], str(len(source)))
            self.assertEqual(manifest["entry.0.sourceDependency.0.sha256"], hashlib.sha256(source).hexdigest())
            self.assertIn(f"environment.localIrradiance={name}", manifest["entry.0.cookSettings"])
            self.assertFalse(list(output.rglob("*.rvxprobes")))
            data = (output / "sky.rva").read_bytes()
            magic = b"RVX_ENVIRONMENT_ARTIFACT_V3"
            reader = Reader(data)
            self.assertEqual(reader.bytes(len(magic)), magic)
            version, size = reader.unpack("<IQ")
            self.assertEqual(version, 3)
            digest = reader.bytes(32)
            payload = reader.bytes(size)
            self.assertEqual(reader.offset, len(data))
            self.assertEqual(hashlib.sha256(payload).digest(), digest)
            # Source, options, intensity and the complete four existing sections
            # must be byte-identical to the previously checked V2 product.
            static = legacy[0][len(magic) + 12 + 32:]
            count_offset = 4 + len("sky.hdr") + struct.calcsize("<Qf")
            expected = static[:count_offset] + struct.pack("<I", 5) + static[count_offset + 4:]
            atlas = source[16:]
            expected += struct.pack("<BBHIIIIQ", 4, 0, 0, 16, 5, 1, 1, len(atlas) // 2)
            expected += hashlib.sha256(atlas).digest() + atlas
            self.assertEqual(payload, expected)
            return data, manifest

        first = cook_volume(probes)
        self.assertEqual(first, cook_volume(probes))
        probes.write_bytes(probe_volume(2.0))
        changed = cook_volume(probes)
        self.assertNotEqual(first[0], changed[0])
        self.assertNotEqual(first[1]["entry.0.recipeHash"], changed[1]["entry.0.recipeHash"])
        self.assertEqual(first[1]["entry.0.cookSettingsHash"], changed[1]["entry.0.cookSettingsHash"])
        moved = self.source / "nested" / probes.name
        moved.parent.mkdir()
        probes.rename(moved)
        self.addCleanup(moved.parent.rmdir)
        self.addCleanup(moved.unlink, missing_ok=True)
        relocated = cook_volume(moved)
        self.assertEqual(changed[0], relocated[0])
        self.assertNotEqual(changed[1]["entry.0.recipeHash"], relocated[1]["entry.0.recipeHash"])
        for invalid in (None, b"bad", probe_volume()[:-1], b"badmagic" + probe_volume()[8:]):
            with self.subTest(invalid_length=None if invalid is None else len(invalid)):
                if invalid is None:
                    moved.unlink()
                else:
                    moved.write_bytes(invalid)
                output, result = self.invoke("local-volume",
                    f"environment.quality=validation\nenvironment.localIrradiance=nested/{probes.name}\n")
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("environment.localIrradiance", result.stdout + result.stderr)
                self.assertEqual((output / "sky.rva").read_bytes(), relocated[0])
                self.assertEqual(read_manifest(output / "CookManifest.rvxmanifest"), relocated[1])

    def test_local_irradiance_requires_one_sky_and_a_contained_source_closure(self):
        source = self.root / "closure-source"
        sky_dir = source / "skies"
        sky_dir.mkdir(parents=True)
        (source / "probes.rvxprobes").write_bytes(probe_volume())
        profile = "environment.quality=validation\nenvironment.localIrradiance=probes.rvxprobes\n"
        output, result = self.invoke("no-sky", profile, source=source, recursive=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("exactly one HDR/EXR", result.stdout + result.stderr)
        self.assertFalse(output.exists())
        sky = sky_dir / "sky.hdr"
        sky.write_bytes((self.source / "sky.hdr").read_bytes())
        output, result = self.invoke("outside-sky-dir", profile, source=source, recursive=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("beside the HDR/EXR or in a subdirectory", result.stdout + result.stderr)
        self.assertFalse(output.exists())
        (source / "probes.rvxprobes").rename(sky_dir / "probes.rvxprobes")
        profile = profile.replace("=probes.rvxprobes", "=skies/probes.rvxprobes")
        output, result = self.invoke("nested-sky", profile, source=source, recursive=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertTrue((output / "skies" / "sky.rva").is_file())
        (sky_dir / "second.hdr").write_bytes(sky.read_bytes())
        output, result = self.invoke("ambiguous-sky", profile, source=source, recursive=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("exactly one HDR/EXR", result.stdout + result.stderr)
        self.assertFalse(output.exists())

    def test_invalid_or_ambiguous_probe_paths_fail_before_publication(self):
        probes = self.source / "valid.rvxprobes"
        probes.write_bytes(probe_volume())
        self.addCleanup(probes.unlink, missing_ok=True)
        outside = self.root / "outside.rvxprobes"
        outside.write_bytes(probe_volume())
        paths = ["", "../outside.rvxprobes", outside.as_posix(), "./valid.rvxprobes",
                 "dir/../valid.rvxprobes", "dir//valid.rvxprobes", r"dir\valid.rvxprobes",
                 "C:valid.rvxprobes", "//host/share/valid.rvxprobes", "valid.rvxprobes:other.rvxprobes",
                 "valid.txt", "valid.RVXPROBES", "valid.rvxprobes\nEnvironment.LocalIrradiance=valid.rvxprobes"]
        for index, path in enumerate(paths):
            with self.subTest(path=path):
                output, result = self.invoke(f"bad-probes-{index}",
                    f"environment.quality=validation\nenvironment.localIrradiance={path}\n")
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("environment.localIrradiance", result.stdout + result.stderr)
                self.assertFalse(output.exists())

    def test_invalid_duplicate_and_unknown_settings_fail_before_publication(self):
        invalid = [
            ("invalid-name", "environment.quality=medium\n", "unsupported environment.quality"),
            ("invalid-numeric", "environment.quality=3\n", "unsupported environment.quality"),
            ("invalid-empty", "environment.quality=\n", "unsupported environment.quality"),
            ("duplicate", "environment.quality=low\nenvironment.quality=high\n", "duplicates environment.quality"),
            ("duplicate-case", "environment.quality=high\nEnvironment.Quality=high\n", "duplicates environment.quality"),
            ("unknown", "environment.resolution=128\n", "unsupported key"),
            ("unknown-exposure", "environment.exposure=2\n", "unsupported key"),
        ]
        for name, content, diagnostic in invalid:
            with self.subTest(profile=name):
                output, result = self.invoke(name, content)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(diagnostic, result.stdout + result.stderr)
                self.assertFalse(output.exists(), "invalid profile published output")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--cook", required=True)
    parser.add_argument("--build-root", required=True)
    ARGS, remaining = parser.parse_known_args()
    unittest.main(argv=[__file__, *remaining])
