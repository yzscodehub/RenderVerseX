"""In-memory source and companion counterexamples. No command launches or output files."""
import hashlib
import struct
import unittest
from unittest.mock import patch

import numpy as np

import scene_page_inputs as page


PIN = "12"*32


def mesh(n, material=3, wind=False):
    positions = np.array([[0, 0, 0], [1, 0, 0], [0, 1, 0]], dtype="<f4")
    triangles = np.tile(np.arange(3, dtype="<u4"), (n, 1))
    return page.Mesh("triangle", triangles, {"position": positions}, material, 4, wind)


def companions(meshes):
    # All source triangles have identical centroids. Their order is the original ordinal.
    entries, leaves, payload, order = [], [], [], []
    for i, source in enumerate(meshes):
        count = len(source.triangles)
        for start in range(0, count, 4096):
            ids = np.arange(start, min(count, start+4096), dtype="<u4")
            raw = np.column_stack((ids, source.triangles[ids])).astype("<u4").tobytes()
            entries.append((i, 0, source.material, len(leaves), (len(ids)+127)//128, 3, 0, count))
            payload.append(raw)
            order.append(ids.tobytes())
            for first in range(0, len(ids), 128):
                offset = sum(map(len, order))//4-len(ids)+first
                leaves.append(struct.pack("<5I6f", i, 0, source.material, offset, min(128, len(ids)-first),
                                          0, 0, 0, 1, 1, 0))
    total = sum(len(m.triangles) for m in meshes)
    v1 = bytearray(struct.pack("<8s6I32s", b"RVXVGEO\0", 1, 0, 128, len(leaves), total, 0, bytes.fromhex(PIN)))
    v1.extend(b"".join(leaves+order))
    v1.extend(hashlib.sha256(v1).digest())
    directory = 128+80*len(entries)+44*len(leaves)
    v2 = bytearray(page.HEADER.pack(b"RVXVGPG2", 2, 128, 65536, 128, len(entries), len(leaves), total,
                                     len(meshes), directory, directory+total*16, bytes.fromhex(PIN), bytes(32), bytes(8)))
    cursor = directory
    for entry, raw in zip(entries, payload, strict=True):
        v2.extend(page.PAGE.pack(*entry, cursor, len(raw), len(raw)//16, hashlib.sha256(raw).digest()))
        cursor += len(raw)
    v2.extend(b"".join(leaves+payload))
    seal(v1, v2)
    return v1, v2


def seal(v1, v2):
    v1[-32:] = hashlib.sha256(v1[:-32]).digest()
    head = page.HEADER.unpack_from(v2)
    for i in range(head[5]):
        address = 128+i*80
        record = page.PAGE.unpack_from(v2, address)
        offset, size = record[8:10]
        v2[address+48:address+80] = hashlib.sha256(v2[offset:offset+size]).digest()
    v2[88:120] = bytes(32)
    v2[88:120] = hashlib.sha256(v2[:head[9]]).digest()


def node_model():
    data = dict(nodeCount="2", animationPresent="0")
    for n in (0, 1):
        key = f"node.{n}."
        row = dict(parent=str(n-1), meshIndex="0", meshIndexCount="1", materialCount="1", active="1", skinIndex="-1")
        row.update({"meshIndex.0": "0", "material.0": str(n), "rotation.w": "1"})
        for axis in "xyz":
            row.update({"position."+axis: "1", "rotation."+axis: "0", "scale."+axis: "1"})
        data.update({key+k: v for k, v in row.items()})
    return data


def envelope(payload):
    return (b"RVX_MATERIAL_ARTIFACT_V2"+struct.pack("<IQ", 2, len(payload))+
            hashlib.sha256(payload).digest()+payload)


def definition(slots=(), *, shading=0, blend=0, workflow=0, sided=0, priority=-13, shadow=3,
               overrides=None, features=0, bad_hash=False, tail=b"", count=None, family=None,
               layout=0xc2bcc477c4ed67b3, permutation=None, phase=None, cull=None, flags=None):
    """Independent writer using the exact V2 field order and canonical texture dependency prefix."""
    def string(s):
        return struct.pack("<I", len(s))+s
    names = [b"standard-lit-v2", b"toon-lit-v2", b"unlit-v2", b"thin-transmission-v2"]
    mask = sum(1 << i for i in set(slots))
    feature = mask | (features << 32)
    blend_phase = int(blend >= 2) if phase is None else phase
    header = (string(b"RVX_MATERIAL_ARTIFACT_WRITER_ABI_V2")+string(b"fixture.gltf#material_1")+
              struct.pack("<6BiQ", 0, shading, blend, sided if cull is None else cull, shadow,
                          blend_phase, priority, feature)+string(names[shading] if family is None else family)+
              struct.pack("<QQ", layout, (feature | blend << 48 | shading << 56) if permutation is None else permutation))
    fields = [1., 1., 1., .5, 1., 1., 1., 1., 0., 0., 0., 1., 1., 1., 1., 1., 0., 0., 1.,
              mask if flags is None else flags, min(blend, 2), .625, workflow, sided,
              4., .5, 0., 0., .5, .5, .5, 0., 1.5, 0., 1., 1., 1., 0.]
    overrides = overrides or {}
    for key, value in overrides.items():
        if isinstance(key, int):
            fields[key] = value
    parameters = struct.pack("<19fIBfBB14f", *fields)
    records = struct.pack("<I", len(slots) if count is None else count)
    dependency = hashlib.sha256(records)
    for slot in slots:
        usage, srgb, fallback = {
            0: (0, 1, 0), 4: (0, 1, 2), 5: (0, 1, 0), 9: (0, 1, 0),
            1: (1, 0, 1), 12: (1, 0, 1)
        }.get(slot, (2, 0, 0))
        bind = bytes([slot])+string(overrides.get("path", f"textures/{slot}.rva".encode()))
        bind += overrides.get("pin", b"p"*32)
        bind += bytes([overrides.get("usage", usage), overrides.get("srgb", srgb), overrides.get("fallback", fallback)])
        dependency.update(bind)
        records += bind + struct.pack("<B5f4B", overrides.get("uv", slot % 2),
                                      *overrides.get("transform", [0., 0., 1., 1., -.125]),
                                      *overrides.get("sampler", [0, 1, 5, 1]))
    return header+parameters+records+(bytes(32) if bad_hash else dependency.digest())+tail


def chain(count):
    source = node_model()
    source["nodeCount"] = str(count)
    root = {k[7:]: v for k, v in source.items() if k.startswith("node.0.")}
    for i in range(2, count):
        source.update({f"node.{i}."+k: v for k, v in root.items()})
        source[f"node.{i}.parent"] = str(i-1)
    return source


class ScenePageTests(unittest.TestCase):
    def test_exact_capacity_and_shared_material_distinct_meshes(self):
        for n in (1, 127, 128, 129, 4095, 4096, 4097, 8192):
            meshes = [mesh(n), mesh(2)]
            a, b = companions(meshes)
            report = page.verify_geometry(a, b, meshes, PIN)
            self.assertEqual(report["pageCount"], (n+4095)//4096+1)
            self.assertEqual(report["leafCount"], (n+127)//128+1)
            self.assertEqual(report["uniqueTriangles"], n+2)
            self.assertEqual(report["directorySha256"], b[88:120].hex())

    def test_missing_triangle_and_duplicate_across_pages_even_with_fresh_digests(self):
        meshes = [mesh(4097)]
        a, b = companions(meshes)
        # Replace the entire second page by a repeat from the first. Page-local
        # validation sees a single unique triangle, and V1 agrees with V2.
        struct.pack_into("<I", a, len(a)-36, 42)
        struct.pack_into("<I", b, len(b)-16, 42)
        seal(a, b)
        with self.assertRaisesRegex(ValueError, "Missing or duplicate"):
            page.verify_geometry(a, b, meshes, PIN)
        with self.assertRaises(ValueError):
            page.verify_geometry(a, b[:-16], meshes, PIN)

    def test_changed_corners_directory_and_material_with_matching_digests(self):
        meshes = [mesh(4097)]
        for field, value in ((-12, 1), (128+4, 1), (128+8, 7), (128+16, 31),
                             (128+80+24, 1), (128+80+32, 0), (120, 1)):
            a, b = companions(meshes)
            struct.pack_into("<I", b, len(b)+field if field < 0 else field, value)
            seal(a, b)
            with self.subTest(field=field), self.assertRaises(ValueError):
                page.verify_geometry(a, b, meshes, PIN)

    def test_wrong_material_aabb_or_ordinal_even_when_both_tables_match(self):
        meshes = [mesh(129)]
        for offset, value in ((8, 17), (12, 1), (16, 127), (32, 0x40000000), (20, 0x7fc00000)):
            a, b = companions(meshes)
            for buffer, start in ((a, 64), (b, 208)):
                struct.pack_into("<I", buffer, start+offset, value)
            seal(a, b)
            with self.subTest(offset=offset), self.assertRaises(ValueError):
                page.verify_geometry(a, b, meshes, PIN)
        a, b = companions(meshes)
        struct.pack_into("<II", a, 64+88, 1, 0)
        struct.pack_into("<I", b, 208+88, 1)
        struct.pack_into("<I", b, 208+88+16, 0)
        seal(a, b)
        with self.assertRaisesRegex(ValueError, "Morton"):
            page.verify_geometry(a, b, meshes, PIN)

    def test_untrusted_hashes_and_lengths(self):
        meshes = [mesh(4)]
        for target, offset in ((0, -1), (1, -1), (1, 88), (1, 120)):
            parts = companions(meshes)
            parts[target][offset] ^= 1
            with self.assertRaises(ValueError):
                page.verify_geometry(*parts, meshes, PIN)
        with self.assertRaises(ValueError):
            page.verify_geometry(*companions(meshes), meshes, "ab"*32)

    def test_overrides_transforms_and_rejections(self):
        source = node_model()
        modes = [dict(alpha=0, blend=0, shading=0, transmission=0.)]*2

        def rows():
            return page.instance_rows(source, [mesh(1, 0)], modes)
        self.assertEqual([r["reason"] for r in rows()], ["eligible", "material-remap"])
        self.assertEqual(rows()[1]["world"][0][3], 2.)
        for key, value in (("material.0", "2"), ("parent", "1"), ("meshIndex.0", "4"), ("scale.x", "nan")):
            with patch.dict(source, {"node.1."+key: value}), self.assertRaises(ValueError):
                rows()
        with patch.dict(source, {"node.0.active": "0"}):
            self.assertTrue(all(r["reason"] == "inactive" for r in rows()))
        with patch.dict(source, {"node.0.scale.x": "-1"}):
            self.assertEqual(rows()[0]["reason"], "mirrored-or-singular")
        with patch.dict(modes[0], alpha=1):
            self.assertEqual(rows()[0]["reason"], "non-opaque-material")
        self.assertEqual(page.instance_rows(source, [mesh(1, 0, True)], modes)[0]["reason"], "wind-uv-marker")

    def test_material_v2_eligibility_and_legal_legacy_combinations(self):
        # Mixed UV sets, ClampToBorder, mip filters and a specular-glossiness
        # parameter carrier are legal Cook inputs even when GI excludes them.
        raw = envelope(definition((0, 1, 2, 3, 4), blend=1, sided=1, workflow=1,
                                  overrides={"sampler": [2, 3, 0, 5], 13: 2., 0: 8.}, features=1))
        material = page.material_fields(raw)
        page.expect(material, alpha=1, alphaCutoff=.625, doubleSided=True, workflow=1,
                    textureFlags=31, baseColorAlpha=.5, transmission=0., sortPriority=-13)
        self.assertEqual(list(material["bindings"]), ["0", "1", "2", "3", "4"])
        self.assertEqual(material["bindings"]["1"]["sampler"], [2, 3, 0, 5])
        self.assertEqual(material["bindings"]["1"]["uv"], 1)
        self.assertEqual(material["bindings"]["4"]["fallback"], 2)
        for options in (dict(), dict(shading=1, slots=(5,), workflow=1),
                        dict(shading=2, blend=4, workflow=2, phase=2), dict(blend=3),
                        dict(shading=3, blend=2, slots=(6, 7), features=12),
                        dict(shading=3, blend=3, workflow=1, features=20, overrides={31: .5, 32: 1.55}),
                        dict(slots=(8, 9, 10, 11, 12), features=3, overrides={16: 1.})):
            with self.subTest(options=options):
                page.material_fields(envelope(definition(**options)))

    def test_truncation_and_inner_digest_rejection_even_with_new_payload_digest(self):
        data = definition((0, 1))
        for payload in (data[:119], data[:-33], data[:-1], data+b"x", definition((0,), bad_hash=True),
                        definition((0,), count=2), definition((0,), count=0), definition(count=129),
                        data.replace(b"textures/0.rva", b"textures/9.rva"),
                        data.replace(b"p"*32, b"q"*32)):
            with self.assertRaises(ValueError):
                page.material_fields(envelope(payload))
        with self.assertRaises(ValueError):
            page.material_fields(envelope(data)[:-1]+b"x")

    def test_resigned_invalid_bindings_and_mappings(self):
        # Every case has both a new dependency digest and a new payload digest.
        for slots, bad in (((1, 0), {}), ((0, 0), {}), ((13,), {}), ((1,), dict(usage=0)),
                           ((0,), dict(srgb=0)), ((4,), dict(fallback=0)), ((2,), dict(usage=1)),
                           ((0,), dict(pin=bytes(32))), ((0,), dict(uv=2)),
                           ((0,), dict(transform=[0, 0, 1, 1, float("nan")])),
                           ((0,), dict(sampler=[0, 4, 1, 1])), ((0,), dict(sampler=[3, 3, 6, 0]))):
            with self.subTest(slots=slots, bad=bad), self.assertRaises(ValueError):
                page.material_fields(envelope(definition(slots, overrides=bad)))
        for path in (b"../a.rva", b"textures/./a.rva", b"//server/a.rva", b"D:/a.rva", b"x\\y.rva",
                     b"a//b.rva", b"invalid.rvmat", b"\0.rva"):
            with self.subTest(path=path), self.assertRaises(ValueError):
                page.material_fields(envelope(definition((0,), overrides={"path": path})))

    def test_resigned_descriptor_and_parameter_mismatches(self):
        for options in (dict(family=b"unlit-v2"), dict(shadow=4), dict(layout=1), dict(permutation=1),
                        dict(blend=1, phase=1), dict(workflow=2), dict(cull=1), dict(features=1),
                        dict(slots=(0,), flags=0), dict(slots=(5,)), dict(slots=(12,), features=2),
                        dict(shading=3, blend=2), dict(slots=(6,), features=4), dict(features=8, overrides={33: 1.}),
                        dict(shading=2, workflow=2, features=16, overrides={32: 1.7})):
            with self.subTest(options=options), self.assertRaises(ValueError):
                page.material_fields(envelope(definition(**options)))
        for key, bad in ((2, float("inf")), (6, 9.), (11, 65505.), (13, -1.), (20, 2), (21, 2.),
                         (24, 0.), (30, float("nan")), (32, .5), (33, -1.), (36, 1.1), (37, -1.)):
            with self.subTest(key=key), self.assertRaises(ValueError):
                page.material_fields(envelope(definition(overrides={key: bad})))

    def test_v3_material_reference_is_canonical_bounded_and_unique(self):
        model = {"materialArtifactCount": "2"}
        for i in range(2):
            model[f"materialArtifact.{i}.path"] = f"model.rvdeps/m{i}.rvmat".encode().hex()
            model[f"materialArtifact.{i}.contentHash"] = PIN
        page.check_material_references(model)
        for name in ("model.rvdeps/m0.rvmat", "m1.rva", "m1.RVMAT", ".rvmat", "../m1.rvmat",
                     "f//m1.rvmat", "C:/m1.rvmat", "f/./m1.rvmat", "/m1.rvmat", "f\\m1.rvmat"):
            with self.subTest(name=name), self.assertRaises(ValueError):
                page.check_material_references({**model, "materialArtifact.1.path": name.encode().hex()})
        for field, value in (("materialArtifactCount", "16385"), ("materialArtifactCount", "-1"),
                             ("materialArtifact.1.path", "0d 0a"), ("materialArtifact.0.contentHash", "0"*64)):
            with self.subTest(field=field), self.assertRaises(ValueError):
                page.check_material_references({**model, field: value})

    def test_node_order_roots_depth_skin_and_mapping_count(self):
        modes = [dict(alpha=0, blend=0, shading=0, transmission=0.)]*2
        full = page.instance_rows(chain(512), [mesh(1, 0)], modes)
        self.assertEqual(full[-1]["world"][0][3], 512.)
        with self.assertRaisesRegex(ValueError, "depth"):
            page.instance_rows(chain(513), [mesh(1, 0)], modes)
        source = chain(3)
        for change in ({"node.1.parent": "-1"}, {"node.1.parent": "2", "node.2.parent": "0"},
                       {"node.1.skinIndex": "1"}, {"node.0.parent": "-2"}, {"node.2.skinIndex": "-2"},
                       {"node.2.meshIndexCount": "65537", "node.2.materialCount": "65537"}):
            with self.subTest(change=change), patch.dict(source, change), self.assertRaises(ValueError):
                page.instance_rows(source, [mesh(1, 0)], modes)


if __name__ == "__main__":
    unittest.main()
