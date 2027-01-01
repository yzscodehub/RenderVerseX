"""Negative loader and shader interface controls for arithmetic-only changes."""
import struct
import unittest
from copy import deepcopy
from pathlib import Path
from unittest.mock import patch

import scene_ray_programs as audit


class SceneRayProgramsTests(unittest.TestCase):
    def setUp(self):
        self.old = {}
        for asset in sorted(audit.LIBRARIES | {audit.RESOLVE, "Other.hlsl"}):
            entries = audit.shaders.ENTRIES if asset in audit.LIBRARIES else (
                {"CSMain"} if asset == audit.RESOLVE else {str(n) for n in range(145)})
            for entry in entries:
                self.old[asset+entry] = dict(asset=asset, entry=entry, target="program", export=entry, defines=[],
                    keySha256="a", permutationSha256="b", reflectionSha256="c", codeSha256="d", runtimeIdentity="e")
        self.new = deepcopy(self.old)
        for item in self.new.values():
            if item["asset"] != "Other.hlsl":
                item.update(codeSha256="z", runtimeIdentity="y")

    def test_only_scene_libraries_and_direction_resolve_change(self):
        result = audit.check(self.old, self.new)
        self.assertEqual((result["programs"], result["unchanged"], len(result["changed"])), (170, 145, 25))

    def test_changed_programs_require_original_abi_stage_key_and_backend(self):
        def field(text):
            return struct.pack("<I", len(text)) + text.encode("ascii")

        for asset in sorted(audit.LIBRARIES | {audit.RESOLVE}):
            ray = asset in audit.LIBRARIES
            entry, stage = ("DiffuseGIRayGen", 256) if ray else ("CSMain", 32)
            data = field(asset) + field(entry) + struct.pack("<III", 4, stage, 0)
            key = 0xcbf29ce484222325
            for value in data:
                key = ((key ^ value)*0x100000001b3) & 0xffffffffffffffff
            name = (audit.shaders.FIXTURES/"Vulkan"/"Vulkan"/f"{key:016x}.rvxshader").as_posix()
            item = dict(asset=asset, entry=entry, target="lib_6_3" if ray else "cs_6_0", export=entry, defines=[])
            raw = bytearray(204)
            struct.pack_into("<8s6I4Q", raw, 0, b"RVXSHD2\0", 2, 0x01020304, 200, 4, stage, 0, 204, 17, key, 1)
            for i in range(4):
                struct.pack_into("<QQ", raw, 72+16*i, 200+i, 1)

            # Model a verified container whose four sections were not changed.
            def read(blob):
                with patch.object(audit.shaders, "adaptive_inventory", return_value={name: item}), \
                        patch.object(audit, "checked_bytes", return_value=bytes(blob)):
                    return audit.scene_inventory(Path("."), {name:"pinned"}, "Vulkan")

            self.assertEqual(read(raw)[name], item)
            for offset in (20, 24, 40, 48, 136):
                bad = bytearray(raw)
                bad[offset] ^= 1
                with self.subTest(asset=asset, offset=offset), self.assertRaises(ValueError):
                    read(bad)

    def test_matching_target_cannot_tolerate_even_an_intended_scene_program_change(self):
        self.assertEqual(audit.identical(self.old, deepcopy(self.old))["unchanged"], 170)
        with self.assertRaises(ValueError):
            audit.identical(self.old, self.new)
        copy = deepcopy(self.old)
        copy[audit.RESOLVE+"CSMain"]["reflectionSha256"] = "123"
        with self.assertRaises(ValueError):
            audit.identical(self.old, copy)

    def test_visibility_only_cannot_change_the_probe_resolve(self):
        with self.assertRaises(ValueError):
            audit.check(self.old, self.new, resolve_changed=False)
        name = audit.RESOLVE+"CSMain"
        self.new[name] = deepcopy(self.old[name])
        proof = audit.check(self.old, self.new, resolve_changed=False)
        self.assertEqual((proof["unchanged"], len(proof["changed"])), (146, 24))

    def test_reject_missing_export_interface_or_unrelated_change(self):
        key = audit.shaders.ADAPTIVE+"DiffuseGIRayGen"
        for path, field, value in ((key, "codeSha256", "a"), (key, "reflectionSha256", "x"),
                                   (key, "entry", "CSMain"), ("Other.hlsl0", "runtimeIdentity", "x"),
                                   (audit.RESOLVE+"CSMain", "codeSha256", "d")):
            trial = deepcopy(self.new)
            trial[path][field] = value
            with self.subTest(path=path, field=field), self.assertRaises(ValueError):
                audit.check(self.old, trial)
        del self.new[key]
        with self.assertRaises(ValueError):
            audit.check(self.old, self.new)


if __name__ == "__main__":
    unittest.main()
