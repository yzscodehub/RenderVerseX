"""Offline controls for paired raw ray and compute recipes."""
import importlib.util
import json
from pathlib import Path
import struct
import sys
from types import ModuleType
import unittest
from unittest.mock import patch


spec = importlib.util.spec_from_file_location("specular_cook", Path(__file__).with_name("cook.py"))
cook = importlib.util.module_from_spec(spec)
spec.loader.exec_module(cook)


def reflection(rows):
    data = struct.pack("<II", 1, len(rows))
    for space, slot, kind, count in rows:
        data += cook.field("Binding"+str(slot))+struct.pack("<4I", space, slot, kind, count)
    return data+bytes(12)


class Cook(unittest.TestCase):
    def test_dependencies(self):
        modules = {k: ModuleType(k) for k in ("cook", "confidence", "ray", "run", "build")}
        old = sys.path.copy()
        with patch.dict(sys.modules, modules):
            hybrid, confidence, ray, _ = cook.dependencies()
            self.assertEqual(Path(hybrid.__file__), cook.HYBRID/"cook.py")
            self.assertIs(confidence.cook, hybrid)
            self.assertEqual(Path(ray.__file__), cook.HERE/"ray.py")
            self.assertEqual(sys.path, old)
            for k in modules:
                self.assertIs(sys.modules[k], modules[k])

    def test_catalog(self):
        source = json.loads((cook.SOURCE/"Programs.rvxshadercatalog.json").read_bytes())
        for target in ("DX12", "Vulkan"):
            a, b, c = cook.selection(source, target)
            self.assertEqual([[(r["asset"], r["entry"]) for r in s["programs"]] for s in (a, b, c)],
                             [[(cook.RAY, "DiffuseGIRayGen")], [(cook.DEFERRED, "CSMain"), (cook.SSR, "PSResolve")],
                              [("RayTracing/CoatTrace.hlsl", "DiffuseGIRayGen"), (cook.FILTER, "CSMain")]])
            self.assertEqual(c["programs"][0], dict(a["programs"][0], asset=cook.SECONDARY))
            self.assertEqual(c["programs"][1]["stage"], "Compute")
            self.assertTrue(all(target in r["backends"] for r in c["programs"]))
            for row in c["programs"]:
                with self.assertRaises(ValueError):
                    cook.selection({"programs": source["programs"]+[row]}, target)
        text = cook.hybrid.route((cook.SOURCE/cook.SSR).read_bytes()).decode("utf-8-sig").replace("\r\n", "\n")
        policy = cook.confidence.enable(text)
        self.assertLess(policy.index("confidence = RVX_CoatScreenConfidence("), policy.index("const float3 routed ="))
        self.assertEqual(cook.filter_source(True).replace("DIAGNOSTICS 1", "DIAGNOSTICS 0"), cook.filter_source(False))

    def test_compute_layout(self):
        key = b"".join(cook.field(s) for s in (cook.FILTER, "CSMain", "cs_6_0", "CSMain"))
        kinds = (0, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 8, 5, 5, 5, 1)
        rows = [(0, slot, kind, 1) for slot, kind in enumerate(kinds)]
        identity = [key, bytes(4), b"code"]
        cook.filter_abi([*identity, reflection(rows[::-1])])
        for wrong in (rows[:-1], rows+[rows[1]], rows[1:], rows[:11]+[(0, 11, 4, 1)]+rows[12:],
                      rows[:-1]+[(0, 15, 5, 1)], rows[:-1]+[(0, 15, 1, 2)], rows[:-1]+[(1, 15, 1, 1)]):
            with self.assertRaises(ValueError):
                cook.filter_abi([*identity, reflection(wrong)])
        with self.assertRaises(ValueError):
            cook.filter_abi([key.replace(b"cs_6_0", b"ps_6_0"), bytes(4), b"code", reflection(rows)])

    def test_raw_layout(self):
        for target in ("DX12", "Vulkan"):
            fixture = cook.TREE/"Tests/Fixtures/Gfx25CandidateShaders"/target/target
            control, = [p for file in fixture.glob("*.rvxshader") if
                        (p := cook.parts(file, target))[0].startswith(cook.field(cook.RAY)+cook.field("DiffuseGIRayGen"))]
            candidate = [cook.field(cook.SECONDARY)+control[0][len(cook.field(cook.RAY)):],
                         control[1], b"new", control[3]]
            cook.ray_abi(control, candidate)
            legacy = [cook.field(cook.hybrid.SECONDARY)+control[0][len(cook.field(cook.RAY)):], *candidate[1:]]
            for bad in (control, legacy, candidate[:2]+control[2:], candidate[:3]+[control[3]+b"extra"]):
                with self.assertRaises(ValueError):
                    cook.ray_abi(control, bad)

    def test_recovery_requires_a_distinct_native_program(self):
        stock = dict(a="1", b="2", c="3", trace="4", spatial="5")
        changed = dict(b="B", c="C", d="D", e="E", trace="T", spatial="S")
        bundle = {**stock, **changed}
        cook.check_package(stock, bundle, changed, *tuple("abcde"), trace="trace", recovery="spatial")
        for trace, recovery in ((None, "spatial"), ("trace", "trace"), ("trace", "b"),
                                ("trace", None), ("trace", "missing")):
            with self.assertRaises(ValueError):
                cook.check_package(stock, bundle, changed, *tuple("abcde"), trace=trace, recovery=recovery)

    def test_package(self):
        stock = dict(a="1", b="2", c="3", other="0")
        changed = dict(b="B", c="C", d="D", e="E")
        bundle = {**stock, **changed}
        keys = tuple("abcde")
        cook.check_package(stock, bundle, changed, *keys)
        cook.check_package(stock,dict(bundle,other="Z"),dict(changed,other="Z"),*keys,trace="other")
        for trace in ("a","b","foreign","other"):
            with self.assertRaises(ValueError):
                cook.check_package(stock,bundle,changed,*keys,trace=trace)
        for bad in (dict(bundle, a="A"), dict(bundle, other="Y"), stock, changed, dict(bundle, extra="X")):
            with self.assertRaises(ValueError):
                cook.check_package(stock, bad, changed, *keys)


if __name__ == "__main__":
    unittest.main()
