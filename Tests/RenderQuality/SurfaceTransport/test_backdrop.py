"""Offline checks against the actual packed triangles of the extended fixture."""
from collections import Counter
import hashlib
from itertools import combinations, product
import json
import math
from pathlib import Path
import struct
import tempfile
import unittest

import backdrop
import material_fixture


def difference(a, b):
    return tuple(x-y for x, y in zip(a, b, strict=True))


def screen(p):
    distance = 1.05 - p[2]
    half_y = distance * math.tan(math.pi/8)
    return (1280 * (1 + p[0]/(half_y * 16/9)), 720 * (1 - p[1]/half_y))


def contains_xy(triangle, point):
    signs = []
    for a, b in zip(triangle, triangle[1:]+triangle[:1]):
        signs.append((b[0]-a[0])*(point[1]-a[1]) - (b[1]-a[1])*(point[0]-a[0]))
    return min(signs) >= -1e-10 or max(signs) <= 1e-10


class Backdrop(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        temp = tempfile.TemporaryDirectory(prefix="rvx-optical-check-")
        cls.addClassCleanup(temp.cleanup)
        cls.parent = Path(temp.name)/"parent"
        cls.root = Path(temp.name)/"child"
        cls.original = material_fixture.generate(cls.parent)
        backdrop.generate(cls.parent, cls.root)
        cls.manifest = json.loads((cls.root/"fixture.json").read_bytes())
        cls.scene = json.loads((cls.root/cls.manifest["model"]).read_bytes())
        cls.data = (cls.root/"source/SurfaceTransport.bin").read_bytes()

    def values(self, index):
        attr = self.scene["accessors"][index]
        view = self.scene["bufferViews"][attr["bufferView"]]
        start, size = view["byteOffset"], view["byteLength"]
        self.assertEqual((view["buffer"], start % 4), (0, 0))
        fmt = {"VEC2": "<2f", "VEC3": "<3f", "VEC4": "<4f", "SCALAR": "<I"}[attr["type"]]
        self.assertEqual(size, struct.calcsize(fmt)*attr["count"])
        self.assertEqual(attr["componentType"], 5125 if fmt == "<I" else 5126)
        return list(struct.iter_unpack(fmt, self.data[start:start+size]))

    def geometry(self, index):
        node = self.scene["nodes"][index]
        prim, = self.scene["meshes"][node["mesh"]]["primitives"]
        positions = self.values(prim["attributes"]["POSITION"])
        indices = [i for i, in self.values(prim["indices"])]
        self.assertEqual(prim["mode"], 4)
        self.assertEqual(len(indices) % 3, 0)
        points = [tuple(a*s+t for a, s, t in zip(p, node.get("scale", [1]*3),
                                                 node.get("translation", [0]*3), strict=True))
                  for p in positions]
        return prim, [tuple(points[j] for j in indices[i:i+3]) for i in range(0, len(indices), 3)]

    def test_fresh_reproducible_extension_preserves_source_order_and_bytes(self):
        first = json.loads((self.parent/"fixture.json").read_bytes())
        original = json.loads((self.parent/first["model"]).read_bytes())
        self.assertEqual(first["materials"], self.manifest["materials"][:12])
        self.assertEqual((self.parent/"transport.profile").read_bytes(), (self.root/"transport.profile").read_bytes())
        self.assertTrue(self.data.startswith((self.parent/"source/SurfaceTransport.bin").read_bytes()))
        for field in ("materials", "nodes", "meshes", "accessors", "bufferViews"):
            self.assertEqual(original[field], self.scene[field][:len(original[field])])
        self.assertEqual(self.scene["buffers"], [{"uri": "SurfaceTransport.bin", "byteLength": len(self.data)}])
        self.assertEqual(self.scene["scenes"], [dict(nodes=list(range(15)))])
        self.assertEqual((len(self.scene["materials"]), len(self.scene["meshes"])), (14, 14))
        self.assertEqual(self.scene["nodes"][14], dict(name="Glass20mmMirroredZ3", mesh=10,
                                                       translation=[0.72, 0, 0], scale=[-1, 1, 3]))
        self.assertEqual(self.manifest["parentFixtureSha256"],
                         hashlib.sha256((self.parent/"fixture.json").read_bytes()).hexdigest())
        other = self.root.parent/"second"
        backdrop.generate(self.parent, other)
        for name in [*self.manifest["files"], "fixture.json"]:
            data = (self.root/name).read_bytes()
            self.assertEqual(data, (other/name).read_bytes())
            if name != "fixture.json":
                self.assertEqual(self.manifest["files"][name], hashlib.sha256(data).hexdigest())
        with self.assertRaises(FileExistsError):
            backdrop.generate(self.parent, self.root)

    def test_corrupt_parent_does_not_create_a_variant(self):
        parent = self.root.parent/"damaged"
        material_fixture.generate(parent)
        (parent/"source/SurfaceTransport.bin").write_bytes(b"invalid")
        with self.assertRaises(ValueError):
            backdrop.generate(parent, parent.parent/"unexpected")
        self.assertFalse((parent.parent/"unexpected").exists())

    def test_checker_has_two_draws_outward_winding_and_exact_coverage(self):
        cells = Counter()
        for shade in (12, 13):
            prim, triangles = self.geometry(shade)
            self.assertEqual(prim["material"], shade)
            attrs = prim["attributes"]
            self.assertEqual(set(self.values(attrs["NORMAL"])), {(0, 0, 1)})
            self.assertEqual(set(self.values(attrs["TANGENT"])), {(1, 0, 0, 1)})
            level = self.scene["materials"][shade]["emissiveFactor"][0]
            self.assertTrue(level < 0.01 if shade == 12 else level > 0.9)
            for a, b, c in triangles:
                u, v = difference(b, a), difference(c, a)
                self.assertAlmostEqual(u[0]*v[1]-u[1]*v[0], 0.01*0.025, delta=3e-9)
                for p in (a, b, c):
                    self.assertAlmostEqual(p[2], -0.21)
                x = round((min(a[0], b[0], c[0])+0.9)/0.01)
                y = round((min(a[1], b[1], c[1])+0.444)/0.025)
                self.assertEqual(shade, 12 + (x+y) % 2)
                cells[x, y] += 1
        self.assertEqual(cells, Counter({k:2 for k in product(range(180), range(12))}))

    def test_visible_disjoint_objects_at_fixed_camera(self):
        camera = self.manifest["camera"]
        self.assertEqual((camera["eye"], camera["target"], camera["up"]), ([0, 0, 1.05], [0]*3, [0, 1, 0]))
        self.assertEqual((camera["verticalFovDegrees"], camera["viewport"]), (45, [2560, 1440]))
        for row in self.manifest["nodes"]:
            prim, triangles = self.geometry(row["node"])
            self.assertEqual(prim["material"], row["material"])
            points = [p for tri in triangles for p in tri]
            self.assertEqual(row["minimum"], list(map(min, zip(*points))))
            self.assertEqual(row["maximum"], list(map(max, zip(*points))))
            x0, y0, x1, y1 = row["screenRectPixels"]
            self.assertTrue(0 < x0 < x1 < 2560 and 0 < y0 < y1 < 1440)
            for point in points:
                x, y = screen(point)
                self.assertTrue(x0-1e-6 <= x <= x1+1e-6 and y0-1e-6 <= y <= y1+1e-6)
        rects = [r["screenRectPixels"] for r in self.manifest["nodes"] if r["node"] not in (12, 13)]
        for (x, y, u, v), (a, b, c, d) in combinations(rects, 2):
            self.assertTrue(u < a or c < x or v < b or d < y)
        x, y, u, v = self.manifest["nodes"][12]["screenRectPixels"]
        for glass in self.manifest["glass"]:
            a, b, c, d = glass["screenRectPixels"]
            self.assertTrue(x < a < c < u and y < b < d < v)

    def test_measured_paths_cross_real_glass_and_hit_opposite_checker_shades(self):
        checker = {shade:self.geometry(shade)[1] for shade in (12, 13)}
        rows = self.manifest["glass"]
        self.assertEqual([row["node"] for row in rows], [8, 9, 10, 11, 14])
        for row, mm in zip(rows, (5, 10, 20, 40, 60), strict=True):
            prim, tris = self.geometry(row["node"])
            self.assertAlmostEqual(row["axisLengthsMeters"][2], mm/1000, delta=1e-8)
            authored = self.scene["materials"][prim["material"]]["extensions"]["KHR_materials_volume"]
            self.assertAlmostEqual(authored["thicknessFactor"], 0.02 if mm == 60 else mm/1000)
            ray = row["comparisonRay"]
            self.assertNotEqual(ray["straight"]["material"], ray["refracted"]["material"])
            for ray in (ray, row["centerRay"]):
                a, b = ray["entry"], ray["exit"]
                self.assertAlmostEqual(math.dist(a, b), ray["pathMeters"])
                self.assertGreater(ray["pathMeters"], mm/1000)
                for point in (a, b):
                    self.assertTrue(any(all(p[2] == point[2] for p in tri) and contains_xy(tri, point)
                                        for tri in tris))
                self.assertLess(math.dist(screen(a), ray["pixelCenter"]), 1e-8)
                incoming = difference(a, (0, 0, 1.05))
                inside = difference(b, a)
                outgoing = difference(ray["refracted"]["point"], b)
                for axis in range(2):
                    self.assertAlmostEqual(incoming[axis]/math.hypot(*incoming), 1.5*inside[axis]/math.hypot(*inside))
                    self.assertAlmostEqual(incoming[axis]/math.hypot(*incoming), outgoing[axis]/math.hypot(*outgoing))
                for target in (ray["straight"], ray["refracted"]):
                    self.assertAlmostEqual(target["point"][2], -0.21)
                    hits = [key for key, faces in checker.items() if any(contains_xy(t, target["point"]) for t in faces)]
                    self.assertEqual(hits, [target["material"]])


if __name__ == "__main__":
    unittest.main()
