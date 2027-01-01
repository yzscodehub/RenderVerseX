"""Pure offline checks for the four independent hybrid packages."""
import importlib.util
import json
from pathlib import Path
import struct
import unittest


spec = importlib.util.spec_from_file_location("hybrid_cook", Path(__file__).with_name("cook.py"))
cook = importlib.util.module_from_spec(spec)
spec.loader.exec_module(cook)


def reflection(descriptors, signature=b"stage"):
    data = struct.pack("<II", 1, len(descriptors))
    for (space, slot), (name, kind, count) in descriptors.items():
        data += struct.pack("<I", len(name))+name.encode("ascii")+struct.pack("<4I", space, slot, kind, count)
    return data+signature


class HybridCook(unittest.TestCase):
    def test_catalog(self):
        catalog = json.loads((cook.SOURCE/"Programs.rvxshadercatalog.json").read_bytes())
        for target in ("DX12", "Vulkan"):
            a, b, c = cook.selection(catalog, target)
            ray, = a["programs"]
            producer, resolve = b["programs"]
            self.assertEqual(c["programs"], [dict(ray, asset="RayTracing/RoomRetrace.hlsl")])
            self.assertEqual(producer["defines"], [{"name": "RVX_DIFFUSE_GI_SURFACE_EXPORTS", "value": "1"}])
            self.assertEqual(resolve["entry"], "PSResolve")
            self.assertEqual(resolve["defines"], [{"name": cook.CLIP, "value": "$backend.clipY"}])
            rows = [ray, producer, resolve]
            for invalid in (rows+[resolve], rows+c["programs"], rows[:2],
                            [ray, producer, dict(resolve, defines=[{"name": cook.CLIP, "value": "1"}])]):
                with self.assertRaises(ValueError):
                    cook.selection({"programs": invalid}, target)

    def test_source_changes(self):
        primary = (cook.SOURCE/cook.RAY).read_text(encoding="utf-8-sig")
        for mode, arm in enumerate(("ssr", "hybrid", "full", "off")):
            text = cook.shader(primary, arm)
            self.assertIn(f'#define RVX_HYBRID_MODE {mode}\n#include "HybridClearcoat.hlsli"\n'+cook.ENTRY, text)
            self.assertIn(cook.ENTRY+"\n    [branch] if (GIEnvironmentAndBias.w == 2.0)", text)
            self.assertEqual(text.count("RVX_HybridClearcoat(pixel);"), 1)
            self.assertTrue(text.endswith(primary.split(cook.ENTRY)[1]))
            with self.assertRaises(ValueError):
                cook.shader(text, arm)
        original = (cook.SOURCE/cook.SSR).read_bytes()
        enabled = cook.route(original)
        self.assertEqual([(a, b) for a, b in zip(original, enabled, strict=True) if a != b], [(48, 49)])
        with self.assertRaises(ValueError):
            cook.route(enabled)

    def test_stock_permutations(self):
        for target in ("DX12", "Vulkan"):
            pair = {}
            fixture = cook.TREE/"Tests/Fixtures/Gfx25CandidateShaders"/target/target
            for path in fixture.glob("*.rvxshader"):
                item = cook.parts(path, target)
                if ((cook.SSR.encode() in item[0] and b"PSResolve" in item[0]) or
                        (cook.DEFERRED.encode() in item[0] and cook.engine.EXPORT.encode() in item[1])):
                    pair[path.name] = item
                    resources, signature = cook.bindings(item[3])
                    self.assertEqual(reflection(resources, signature), item[3])
                    reduced = dict(resources)
                    reduced.pop(next(iter(reduced)))
                    with self.assertRaises(ValueError):
                        cook.compatible(item, (*item[:2], b"new", reflection(reduced, signature)))
            self.assertEqual(set(cook.roles(pair, target)), {"producer", "resolve"})
            with self.assertRaises(ValueError):
                cook.roles(pair, "Vulkan" if target == "DX12" else "DX12")

    def test_layout(self):
        active = {(0, 6): ("GIConstants", 0, 1), (0, 1): ("GIOutput", 5, 1), (0, 778): ("GIDiagnostics", 1, 1)}
        full = {**active, (0, 2): ("GIDepth", 4, 1)}
        opt = {**active, (0, 10): ("GITextures", 4, 256)}
        original = [b"key", b"perm", b"primary", reflection(full)]
        candidate = [b"key", b"perm", b"secondary", reflection(opt)]
        cook.compatible(original, candidate, True)
        with self.assertRaises(ValueError):
            cook.compatible(original, candidate, False)
        for bad in (active, {**opt, (0, 10): ("GITextures", 4, 255)}, {**opt, (0, 1): ("GIOutput", 4, 1)},
                    {**opt, (1, 4): ("Unknown", 4, 1)}):
            with self.assertRaises(ValueError):
                cook.compatible(original, candidate[:3]+[reflection(bad)], True)
        for index in range(4):
            bad = list(candidate)
            bad[index] = original[index] if index == 2 else bad[index]+b"bad"
            with self.assertRaises(ValueError):
                cook.compatible(original, bad, True)

    def test_package(self):
        original = dict(ray="a", producer="b", resolve="c", other="d")
        changed = dict(producer="e", resolve="f", secondary="g")
        packaged = {**original, **changed}
        names = ("ray", "producer", "resolve", "secondary")
        cook.check_package(original, packaged, changed, *names)
        for bad in (original, changed, dict(packaged, ray="z"), dict(packaged, other="y"),
                    dict(packaged, extra="h"), dict(packaged, resolve="c")):
            with self.assertRaises(ValueError):
                cook.check_package(original, bad, changed, *names)


if __name__ == "__main__":
    unittest.main()
