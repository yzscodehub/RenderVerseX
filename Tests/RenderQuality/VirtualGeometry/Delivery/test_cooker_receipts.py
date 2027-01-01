"""Negative controls for the exact ordered DX12 and Vulkan republication."""
from pathlib import Path
import tempfile
import unittest

import cooker_receipts as issue


class CookPublication(unittest.TestCase):
    def test_only_direct_shared_libraries_include_versioned_sonames(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            expected = ["a.dylib", "b.so.1.2", "c.dll", "driver.so", "x.so.module"]
            for name in [*expected,"static.a","rvxcook.exe","also","data.soX1"]:
                (root / name).write_bytes(b"local")
            (root / "special.so.1").mkdir()
            (root / "special.so.1" / "ignored.dll").write_bytes(b"nested")
            self.assertEqual(issue.shared_libraries(root), expected)

    def test_exact_354_unchanged_files_and_three_explicit_changes(self):
        host = issue.EXECUTABLE
        old = {str(i):"a"*64 for i in range(354)}
        old.update({k:"b"*64 for k in (host, issue.FIXTURES+"DX12.sha256",issue.FIXTURES+"Vulkan.sha256")})
        new = {k:("c"*64 if value == "b"*64 else value) for k, value in old.items()}
        issue.check_files(old,new,host)
        for key in ("0",host,issue.FIXTURES+"DX12.sha256",issue.FIXTURES+"Vulkan.sha256"):
            bad = dict(new)
            bad[key] = "d"*64 if key == "0" else old[key]
            with self.subTest(key=key), self.assertRaises(ValueError):
                issue.check_files(old,bad,host)
        with self.assertRaises(ValueError):
            issue.check_files(old,dict(new,unknown="e"*64),host)

    def test_recipe_cooker_names_and_all_program_bytes_must_match(self):
        for api in ("DX12","Vulkan"):
            root = issue.FIXTURES+api+"/"
            lines = [(f".rvx-gfx25-candidate-{api.lower()}-shaders",issue.digest(b""))]
            lines += [(f"{api}/{i:016x}.rvxshader", f"{i:064x}") for i in range(172)]
            inventory = {root+k:v for k,v in lines}
            shared, tool = "source sample\n", "d"*64
            token = issue.digest((f"recipe {issue.RECIPE}\nbackend {api}\nRVXCook {tool}\n"+shared).encode())
            raw = (f"RVX.ShowcaseShaderFixture.v2 {api} 0123456789abcdeffedc\n{token}\n"+
                   "".join(f"{v}  {k}\n" for k,v in lines)).encode()
            self.assertEqual(issue.verify_text(api,tool,shared,inventory,raw)["programs"],172)
            for changes in (("x"*64,shared,raw),(tool,shared+"extra",raw),(tool,shared,raw[:-1]),
                            (tool,shared,raw.replace(b"v2 ",b"v3 ")),(tool,shared,raw.replace(b"\n",b"\r\n")),
                            (tool,shared,raw.replace(b"0000000000000000.rvxshader",b"0000000000000001.rvxshader"))):
                with self.assertRaises(ValueError):
                    issue.verify_text(api,changes[0],changes[1],inventory,changes[2])
            with self.assertRaises(ValueError):
                issue.verify_text(api,tool,shared,dict(list(inventory.items())[:-1]),raw)
            with self.assertRaises(ValueError):
                issue.verify_text(api,tool,shared,{**inventory,root+lines[1][0]:"f"*64},raw)


if __name__ == "__main__":
    unittest.main()
