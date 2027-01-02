"""Offline verification of the packed geometry, paired controls and evidence directory."""
from collections import Counter
import hashlib
import json
import math
from pathlib import Path
import struct
import tempfile
import unittest

import material_fixture


def sub(a, b):
    return tuple(x-y for x, y in zip(a, b, strict=True))


def dot(a, b):
    return sum(x*y for x, y in zip(a, b, strict=True))


def cross(a, b):
    return (a[1]*b[2]-a[2]*b[1], a[2]*b[0]-a[0]*b[2], a[0]*b[1]-a[1]*b[0])


def intersections(triangles, origin):
    # Orthographic ray directed along -Z. A ray through a seam or a face
    # diagonal has several triangle hits but only one crossing per side.
    hits = []
    for a, b, c in triangles:
        e, f, p = sub(b, a), sub(c, a), sub(origin, a)
        normal_z = e[0]*f[1] - e[1]*f[0]
        if abs(normal_z) < 1e-14:
            continue
        u = (p[0]*f[1]-p[1]*f[0]) / normal_z
        v = (e[0]*p[1]-e[1]*p[0]) / normal_z
        if min(u, v, 1-u-v) < -1e-5:
            continue
        distance = p[2]-u*e[2]-v*f[2]
        if distance > 0:
            hits.append((distance, normal_z > 0))
    unique = []
    for hit in sorted(hits):
        if not unique or abs(unique[-1][0]-hit[0]) > 1e-6 or unique[-1][1] != hit[1]:
            unique.append(hit)
    return unique


class MaterialFixture(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        temporary = tempfile.TemporaryDirectory(prefix="rvx-surface-fixture-")
        cls.addClassCleanup(temporary.cleanup)
        cls.root = Path(temporary.name) / "first"
        material_fixture.generate(cls.root)
        cls.manifest = json.loads((cls.root/"fixture.json").read_bytes())
        cls.gltf = json.loads((cls.root/cls.manifest["model"]).read_bytes())
        cls.blob = (cls.root/"source"/cls.gltf["buffers"][0]["uri"]).read_bytes()

    def unpack(self, accessor_id):
        accessor = self.gltf["accessors"][accessor_id]
        view = self.gltf["bufferViews"][accessor["bufferView"]]
        start, length = view["byteOffset"], view["byteLength"]
        self.assertEqual(view["buffer"], 0)
        self.assertEqual(start % 4, 0)
        self.assertLessEqual(start + length, len(self.blob))
        width = {"SCALAR":1, "VEC2":2, "VEC3":3, "VEC4":4}[accessor["type"]]
        self.assertEqual(accessor["componentType"], 5125 if width == 1 else 5126)
        self.assertEqual(length, accessor["count"] * width * 4)
        return list(struct.iter_unpack(f"<{width}{'I' if width == 1 else 'f'}",
                                       self.blob[start:start+length]))

    def mesh(self, index):
        primitive, = self.gltf["meshes"][index]["primitives"]
        self.assertEqual((primitive["material"], primitive["mode"]), (index, 4))
        attributes = primitive["attributes"]
        self.assertEqual(set(attributes), {"POSITION", "NORMAL", "TANGENT", "TEXCOORD_0"})
        p, n, t, uv = (self.unpack(attributes[k]) for k in ("POSITION","NORMAL","TANGENT","TEXCOORD_0"))
        indices = [i for i, in self.unpack(primitive["indices"])]
        self.assertEqual(set(indices), set(range(len(p))))
        self.assertEqual(len(indices) % 3, 0)
        pos = self.gltf["accessors"][attributes["POSITION"]]
        self.assertEqual(pos["min"], list(map(min, zip(*p))))
        self.assertEqual(pos["max"], list(map(max, zip(*p))))
        return p, n, t, uv, list(zip(indices[::3], indices[1::3], indices[2::3], strict=True))

    def test_deterministic_self_contained_inputs_and_no_overwrite(self):
        second = self.root.parent/"second"
        material_fixture.generate(second)
        expected = {"source/SurfaceTransport.gltf", "source/SurfaceTransport.bin", "transport.profile"}
        self.assertEqual(set(self.manifest["files"]), expected)
        self.assertEqual({p.relative_to(self.root).as_posix() for p in self.root.rglob("*") if p.is_file()},
                         expected | {"fixture.json"})
        with self.assertRaises(FileExistsError):
            material_fixture.generate(self.root)
        for name in expected | {"fixture.json"}:
            data = (self.root/name).read_bytes()
            self.assertEqual(data, (second/name).read_bytes())
            if name in expected:
                self.assertEqual(hashlib.sha256(data).hexdigest(), self.manifest["files"][name])
        self.assertEqual(self.gltf["buffers"], [dict(uri="SurfaceTransport.bin", byteLength=len(self.blob))])
        self.assertNotIn("images", self.gltf)
        self.assertEqual(self.manifest["units"], "metres")
        self.assertEqual(self.manifest["controlVersion"], 2)

    def test_exact_names_profile_and_legacy_materials(self):
        names = ["Base", "Clearcoat", "Thin", "Anisotropy", "Cloth", "Leaf", "Subsurface", "Fiber",
                 "Glass05mm", "Glass10mm", "Glass20mm", "Glass40mm"]
        modes = [None]*3 + ["anisotropy", "sheen", "leaf", "subsurface", "fiber"] + ["solid"]*4
        materials = self.gltf["materials"]
        self.assertEqual([m["name"] for m in materials], names)
        self.assertEqual([m["name"] for m in self.manifest["materials"]], names)
        self.assertEqual(self.gltf["scenes"], [dict(nodes=list(range(len(names))))])
        self.assertEqual(self.gltf["nodes"], [dict(mesh=i,name=n) for i,n in enumerate(names)])
        self.assertEqual(self.gltf["extensionsUsed"],
                         ["KHR_materials_clearcoat","KHR_materials_ior","KHR_materials_transmission",
                          "KHR_materials_volume"])
        self.assertEqual(materials[0]["pbrMetallicRoughness"], materials[1]["pbrMetallicRoughness"])
        self.assertNotIn("extensions",materials[0])
        self.assertGreater(materials[1]["extensions"]["KHR_materials_clearcoat"]["clearcoatFactor"], 0)
        self.assertNotIn("KHR_materials_volume", materials[2]["extensions"])
        self.assertTrue(materials[5]["doubleSided"])
        lines = (self.root/"transport.profile").read_text(encoding="ascii").splitlines()
        self.assertEqual(lines[0], "RVX_COOK_PROFILE_V1")
        fields = dict(line.split("=", 1) for line in lines[1:])
        self.assertEqual(len(fields), len(lines)-1)
        for i, (name, mode, row) in enumerate(zip(names, modes, self.manifest["materials"], strict=True)):
            self.assertEqual((row["index"], row["node"], row["mesh"], row["mode"]), (i,i,i,mode))
            self.assertEqual(row["expectedVersion"], 3 if mode else 2)
            if mode:
                self.assertEqual(fields.pop(f"model.material.{name}.transport"), mode)
        parameters = {
            "Anisotropy": ["anisotropyStrength", "anisotropyRotation"],
            "Cloth": ["sheenColor", "sheenRoughness"],
            "Leaf": ["leafColor", "leafWeight"],
            "Subsurface": ["meanFreePathMeters", "subsurfaceWeight"],
            "Fiber": ["fiberAbsorption", "longitudinalRoughness", "azimuthalRoughness"]}
        for name, keys in parameters.items():
            for key in keys:
                k = f"model.material.{name}.transport.{key}"
                value = self.manifest["materials"][names.index(name)]["parameters"][key]
                if isinstance(value, list):
                    self.assertEqual([float(fields.pop(k+"."+c)) for c in ("red","green","blue")], value)
                else:
                    self.assertEqual(float(fields.pop(k)), value)
        self.assertEqual(fields, {})

    def test_closed_outward_smooth_surfaces_and_explicit_tangent_frame(self):
        for row in self.manifest["materials"]:
            with self.subTest(name=row["name"]):
                p, n, t, uv, triangles = self.mesh(row["index"])
                self.assertEqual((len(p),len(triangles)), (row["vertexCount"],row["triangleCount"]))
                for point, normal, tangent, texcoord in zip(p,n,t,uv,strict=True):
                    self.assertTrue(all(math.isfinite(x) for x in (*point,*normal,*tangent,*texcoord)))
                    self.assertTrue(all(0 <= x <= 1 for x in texcoord))
                    self.assertAlmostEqual(dot(normal,normal), 1, delta=2e-6)
                    self.assertAlmostEqual(dot(tangent[:3],tangent[:3]), 1, delta=2e-6)
                    self.assertAlmostEqual(dot(normal,tangent[:3]), 0, delta=2e-6)
                    self.assertEqual(tangent[3], 1)
                    if row["shape"] != "slab":
                        local = sub(point,row["center"])
                        gradient = [d/(r*r) for d,r in zip(local,row["radii"])]
                        self.assertAlmostEqual(dot(local,gradient), 1, delta=2e-6)
                        self.assertAlmostEqual(dot(normal,gradient)/math.hypot(*gradient), 1, delta=2e-6)
                # Weld only positions for topology. Tangent and UV seams are intentional.
                edges = Counter()
                for i,j,k in triangles:
                    a,b,c = p[i],p[j],p[k]
                    face = cross(sub(b,a),sub(c,a))
                    self.assertGreater(dot(face, sub(a,row["center"])), 1e-12)
                    self.assertTrue(all(dot(face,n[q]) > 0 for q in (i,j,k)))
                    u,v = sub(uv[j],uv[i]),sub(uv[k],uv[i])
                    self.assertGreater(u[0]*v[1]-u[1]*v[0], 0)
                    edges.update(((a,b),(b,c),(c,a)))
                self.assertTrue(all(count == edges[(b,a)] == 1 for (a,b),count in edges.items()))
                self.assertEqual(len(set(p)) - len(edges)//2 + len(triangles), 2)
                # At a slab corner the front and side share position but have
                # separate normals and tangents. Select the actual +Z chart.
                front = [q for q,normal in enumerate(n) if normal == (0,0,1)]
                self.assertTrue(front)
                for q in front:
                    self.assertEqual(list(t[q][:3]), row["frontTangent"])
                self.assertEqual(row["frontTangent"], [0,1,0] if row["name"] == "Fiber" else [1,0,0])

    def test_entry_exit_and_glass_step_lengths_from_packed_triangles(self):
        depths = []
        for row in self.manifest["materials"]:
            p, _, _, _, triangles = self.mesh(row["index"])
            faces = [(p[a],p[b],p[c]) for a,b,c in triangles]
            ray = row["ray"]
            self.assertEqual(ray["direction"], [0,0,-1])
            hits = intersections(faces, ray["origin"])
            self.assertEqual([front for _,front in hits], [True,False], row["name"])
            self.assertAlmostEqual(hits[0][0], ray["entry"], delta=1e-6)
            self.assertAlmostEqual(hits[1][0], ray["exit"], delta=1e-6)
            self.assertAlmostEqual(hits[1][0]-hits[0][0], ray["pathLength"], delta=1e-6)
            if row["mode"] == "solid":
                ext = self.gltf["materials"][row["index"]]["extensions"]
                depth = ext["KHR_materials_volume"]["thicknessFactor"]
                depths.append(depth)
                self.assertEqual(ray["pathLength"], depth)
                self.assertEqual(ext["KHR_materials_transmission"]["transmissionFactor"], 1)
                x,y,z = ray["origin"]
                entry, exit_ = intersections(faces,(x+0.027,y-0.014,z))
                self.assertAlmostEqual(exit_[0]-entry[0], depth, delta=1e-7)
        self.assertEqual(depths,[0.005,0.01,0.02,0.04])


if __name__ == "__main__":
    unittest.main()
