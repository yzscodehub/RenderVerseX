"""Verify the exact loader inventory and Vulkan program change policy."""
import copy
import struct
import unittest

import gallery_bands as bands


def registry():
    records = {
        str(i): dict(asset=f"Utility/{i}.hlsl", entry="Main", target="ps_6_0", export="Main",
                     defines=[], keySha256="6"*64, permutationSha256="1"*64,
                     reflectionSha256="2"*64, codeSha256="3"*64, runtimeIdentity="4"*64)
        for i in range(166)
    }
    for entry in sorted(bands.programs.shaders.ENTRIES):
        records[entry] = dict(records["0"], asset=bands.TARGET, entry=entry, export=entry, target="lib_6_3")
    return records


class BandsTests(unittest.TestCase):
    def setUp(self):
        self.before = registry()
        self.after = copy.deepcopy(self.before)
        self.after[bands.ENTRY].update(codeSha256="5"*64, runtimeIdentity="7"*64)

    def test_only_known_vulkan_exports_can_change(self):
        result = bands.compare_platform(self.before, self.after, "Vulkan")
        self.assertEqual(result["programs"], 170)
        self.assertEqual(result["unchanged"], 169)
        self.assertEqual(set(result["checkedExports"]), bands.programs.shaders.ENTRIES)
        self.assertEqual(set(result["changed"]), {bands.ENTRY})
        for entry in bands.programs.shaders.ENTRIES:
            self.after[entry].update(codeSha256="5"*64, runtimeIdentity="7"*64)
        self.assertEqual(bands.compare_platform(self.before, self.after, "Vulkan")["unchanged"], 166)

    def test_launch_size_is_the_only_new_system_input(self):
        system = struct.pack("<5I",0,0,0xffffffff,31,1)
        def sample(numbers, bindings=b"unchanged", *, wrong_entry=False, wrong_type=False):
            def instruction(op, *args):
                return struct.pack(f"<{len(args)+1}I",((1+len(args))<<16)|op,*args)
            code = struct.pack("<5I",0x07230203,0x10000,0,64,0)
            for stage,name in ((5313,bands.ENTRY),(5315,"DiffuseGIAnyHit"),
                               (5316,"DiffuseGIClosestHit"),(5317,"DiffuseGIMiss")):
                raw = name.encode()+bytes(4-len(name)%4)
                ids = list(range(1,1+len(numbers))) if stage==5313 else []
                if wrong_entry:
                    ids = [1] if stage==5313 else [2] if stage==5316 else []
                code += instruction(15,stage,stage-5300,*struct.unpack(f"<{len(raw)//4}I",raw),*ids)
            for n,kind in enumerate(numbers,1):
                code += instruction(71,n,11,kind)+instruction(59,44,n,2 if wrong_type else 1)
            return code,bindings+struct.pack("<2I",0,len(numbers))+system*len(numbers)+bytes(4)
        old,new = sample([5319]),sample([5320,5319])
        a,b = bands.launch_size_transition(old,new)
        self.before[bands.ENTRY]["reflectionSha256"] = a
        self.after[bands.ENTRY]["reflectionSha256"] = b
        bands.compare_platform(self.before,self.after,"Vulkan",[old,new])
        for other in (old,sample([5319,5320],wrong_type=True),sample([5319,5320],wrong_entry=True),
                      sample([5319,5321]),sample([5320,5320]),sample([5319,5320],b"moved"),
                      (new[0][:-4],new[1]),(new[0],new[1]+b"x")):
            with self.assertRaises(ValueError):
                bands.launch_size_transition(old,other)

    def test_ray_generation_must_change_and_dx12_stays_identical(self):
        for platform, after in (("Vulkan", self.before), ("DX12", self.after), ("Metal", self.before)):
            with self.subTest(platform=platform), self.assertRaises(ValueError):
                bands.compare_platform(self.before, after, platform)
        self.assertEqual(bands.compare_platform(self.before, self.before, "DX12")["unchanged"], 170)

    def test_changed_keys_and_unrelated_bytes_are_rejected(self):
        for key, field, replacement in (("0", "codeSha256", "a"*64), ("0", "runtimeIdentity", "a"*64),
                (bands.ENTRY,"reflectionSha256","a"*64), (bands.ENTRY,"keySha256","a"*64),
                (bands.ENTRY,"permutationSha256","a"*64), (bands.ENTRY,"defines",[("BAND", "1")]),
                (bands.ENTRY,"asset","Utility/1.hlsl"), (bands.ENTRY,"export","DiffuseGIMiss"),
                (bands.ENTRY,"runtimeIdentity",self.before[bands.ENTRY]["runtimeIdentity"])):
            candidate = copy.deepcopy(self.after)
            candidate[key][field] = replacement
            with self.subTest(field=field), self.assertRaises(ValueError):
                bands.compare_platform(self.before, candidate, "Vulkan")
        for key in ("0", bands.ENTRY):
            candidate = dict(self.after)
            candidate["other"] = candidate.pop(key)
            with self.assertRaises(ValueError):
                bands.compare_platform(self.before, candidate, "Vulkan")

    def test_missing_or_duplicate_exports_fail_on_both_sides(self):
        for key in ("0", "DiffuseGIMiss"):
            before, after = (copy.deepcopy(table) for table in (self.before, self.after))
            for table in (before, after):
                table[key].update(table["DiffuseGIAnyHit"])
            with self.assertRaises(ValueError):
                bands.compare_platform(before, after, "Vulkan")


if __name__ == "__main__":
    unittest.main()
