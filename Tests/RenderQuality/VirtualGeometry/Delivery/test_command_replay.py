"""Small independent in-memory model, mesh and V2 witnesses for the VG reader."""
from hashlib import sha256
from io import BytesIO
from pathlib import Path
import struct
from types import SimpleNamespace
import unittest
from unittest.mock import patch

import numpy as np

import command_replay as reader


ROOT = Path(__file__).resolve().parent
MODEL = ROOT/"example.rva"
MESH = ROOT/"example.rvdeps"/"meshes.rva"
PAGES = ROOT/"geometry.rvpages"
HEADER = struct.Struct("<8s8I2Q32s32s8s")
PAGE = struct.Struct("<8IQ2I32s")
COUNT = 4099


def digest(data):
    return sha256(data).hexdigest()


def model(path=b"example.rvdeps/meshes.rva", active=1):
    data = dict(logicalAssetId=b"example".hex(), meshArtifact=path.hex(), animationPresent=0,
                boundsValid=1, materialArtifactCount=1, nodeCount=1)
    data.update({"materialArtifact.0.path": b"example.rvdeps/paint.rvmat".hex(),
                 "materialArtifact.0.contentHash": "ab"*32, "node.0.name": b"main".hex(), "node.0.parent": -1,
                 "node.0.skinIndex": -1, "node.0.active": active, "node.0.meshIndex": 0, "node.0.meshIndexCount": 2,
                 "node.0.materialCount": 2, "node.0.meshIndex.0": 0, "node.0.meshIndex.1": 1,
                 "node.0.material.0": 0, "node.0.material.1": 0, "node.0.rotation.w": 1})
    for axis in "xyz":
        data.update({"boundsMin."+axis: 0, "boundsMax."+axis: 1, "node.0.position."+axis: 0,
                     "node.0.rotation."+axis: 0, "node.0.scale."+axis: 1})
    raw = "".join(f"{k}={v}\n" for k, v in data.items()).encode()
    value = 14695981039346656037
    for b in raw:
        value = ((value ^ b)*1099511628211) % 2**64
    return (b"RVX_MODEL_ARTIFACT_V3\nschemaVersion=3\nwriterAbi=RVX_MODEL_ARTIFACT_WRITER_ABI_V3\nflags=0\n"+
            f"payloadSize={len(raw)}\ncontentHash={value:016x}\nRVX_MODEL_PAYLOAD_BEGIN\n".encode()+
            raw+b"RVX_MODEL_PAYLOAD_END\n")


def corners(face):
    # Alternating planes at x=1 and x=0. All odd faces sort before all
    # even faces in the companion. Vary winding to reveal ordering errors.
    start = 0 if face % 2 else 3
    return tuple(start + (k+face//2) % 3 for k in range(3))


def meshes(short=False):
    raw = bytearray(b"RVX_MESH_PREBAKE_V1\nmeshCount=2\nwrittenLODCount=1\n")
    for i, n in enumerate((1, COUNT)):
        mark = f"RVX_MESH_{i}"
        indices = b"".join(struct.pack("<3H" if short else "<3I", *corners(j)) for j in range(n))
        fields = dict(name="Static", indexType="UInt16" if short else "UInt32", primitive="Triangles",
                      vertexCount=6, indexCount=n*3, attributeCount=1, subMeshCount=1, writtenLODCount=1,
                      indexDataSize=len(indices))
        fields.update({"attribute.0.name": "position", "attribute.0.type": "Float", "attribute.0.normalized": 0,
                       "attribute.0.components": 3, "attribute.0.byteSize": 72, "subMesh.0.indexOffset": 0,
                       "subMesh.0.indexCount": n*3, "subMesh.0.baseVertex": 0, "subMesh.0.materialId": 0})
        raw.extend((mark+"_BEGIN\n").encode())
        raw.extend("".join(f"mesh.{i}.{k}={v}\n" for k, v in fields.items()).encode())
        raw.extend((mark+"_INDEX_DATA_BEGIN\n").encode()+indices)
        raw.extend(f"\n{mark}_INDEX_DATA_END\n{mark}_ATTRIBUTE_0_DATA_BEGIN name=position\n".encode())
        raw.extend(struct.pack("<18f", 0,0,0, 0,1,0, 0,0,1, 1,0,0, 1,1,0, 1,0,1))
        raw.extend(f"\n{mark}_ATTRIBUTE_0_DATA_END\n{mark}_END\n".encode())
    return bytes(raw)+b"RVX_MESH_PREBAKE_END\n"


def reseal(raw):
    for i in range(3):
        start = HEADER.size+PAGE.size*i
        offset, length = PAGE.unpack_from(raw, start)[8:10]
        raw[start+48:start+80] = sha256(raw[offset:offset+length]).digest()
    raw[88:120] = bytes(32)
    raw[88:120] = sha256(raw[:HEADER.unpack_from(raw)[9]]).digest()


def fixture(limit=128, visible=(0, 31, 32), short=False):
    mesh = meshes(short)
    root = model()
    entries, leaves, payload = [], [], bytearray()
    order = list(range(1, COUNT, 2))+list(range(0, COUNT, 2))
    selected = set()
    for i, ids in enumerate(([0], order)):
        for start in range(0, len(ids), 4096):
            page = ids[start:start+4096]
            groups = (len(page)+limit-1)//limit
            entries.append((i, 0, 0, len(leaves), groups, 6, 0, len(ids), len(payload), len(page)*16, len(page)))
            for j in range(0, len(page), limit):
                group = page[j:j+limit]
                if i and len(leaves)-1 in visible:
                    selected.update(group)
                xs = [int(not k % 2) for k in group]
                leaves.append(struct.pack("<5I6f", i, 0, 0, len(payload)//16, len(group), min(xs), 0, 0, max(xs), 1, 1))
                for number in group:
                    payload.extend(struct.pack("<4I", number, *corners(number)))
    size = 128+80*len(entries)+44*len(leaves)
    raw = bytearray(HEADER.pack(b"RVXVGPG2", 2, 128, 65536, limit, len(entries), len(leaves), COUNT+1, 2,
                                size, size+len(payload), sha256(mesh).digest(), bytes(32), bytes(8)))
    for row in entries:
        raw.extend(PAGE.pack(*row[:8], size+row[8], *row[9:], bytes(32)))
    raw.extend(b"".join(leaves))
    raw.extend(payload)
    reseal(raw)
    commands, indices = bytearray(), bytearray()
    nonempty = 0
    for block in range(17):
        valid = [k for k in sorted(selected) if k//256 == block]
        nonempty += bool(valid)
        commands.extend(struct.pack("<5I", 3*len(valid), 1, block*768, 0, 0))
        for number in valid:
            indices.extend(struct.pack("<3I", *corners(number)))
    n = len(leaves)-1
    flags = b"".join(struct.pack("<I", int(i in visible)) for i in range(n))
    words = [sum(1 << (i % 32) for i in visible if i//32 == w) for w in range((n+31)//32)]
    evidence = dict(frameSequence=512, requestId=1, objectId=7, meshAssetId=2**63+7, materialAssetId=49,
                    meshContentRevision=2, streamGeneration=3, meshIndex=1, materialId=0, firstPage=1,
                    pageCount=2, leafCount=n, sourceTriangles=COUNT, vertexCount=6, submittedCommands=17,
                    visibleLeaves=len(visible), nonEmptyCommands=nonempty, visibleTriangles=len(selected),
                    modelDigest=digest(root), meshDigest=digest(mesh), directoryDigest=raw[88:120].hex(),
                    visibilityDigest=digest(flags), commandDigest=digest(commands), indexDigest=digest(indices),
                    visibleLeafWords=words)
    return evidence, {MODEL: root, MESH: mesh, PAGES: bytes(raw)}, commands, indices


def replay(evidence, data, **args):
    # No files are created. Exercise path containment, length checks and the real
    # binary parsers with a small virtual filesystem for these three products.
    with patch.object(Path, "resolve", lambda path, **_: path), \
         patch.object(Path, "is_file", lambda path: path in data), \
         patch.object(Path, "stat", lambda path: SimpleNamespace(st_size=len(data[path]))), \
         patch.object(Path, "open", lambda path, *_: BytesIO(data[path])):
        return reader.replay(evidence, PAGES, MODEL, MESH, **dict({"mesh_index": 1}, **args))


class ReplayTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.e, cls.data, cls.commands, cls.indices = fixture()

    def test_scattered_global_pages_local_leaf_words_and_partial_last_block(self):
        result = replay(self.e, self.data)
        self.assertTrue(result["passed"] and result["hasVisibleWork"])
        self.assertEqual(result["visibleLeafWords"], [0x80000001, 1])
        self.assertEqual(result["visibleTriangles"], 259)
        self.assertEqual(result["validIndexBytes"], len(self.indices))
        self.assertEqual(result["pagesSha256"], digest(self.data[PAGES]))
        self.assertEqual(struct.unpack_from("<5I", self.commands, 20), (0, 1, 768, 0, 0))
        self.assertEqual(struct.unpack_from("<5I", self.commands, 320), (6, 1, 12288, 0, 0))
        e, data, _, _ = fixture(64, (0, 32, 64))
        self.assertEqual(replay(e, data)["visibleTriangles"], 131)

    def test_empty_requires_explicit_observation_and_valid_empty_command(self):
        e, data, commands, _ = fixture(visible=())
        with self.assertRaises(ValueError):
            replay(e, data)
        result = replay(e, data, require_visible=False)
        self.assertFalse(result["hasVisibleWork"])
        self.assertEqual(result["validIndexBytes"], 0)
        self.assertEqual(result["indexDigest"], digest(b""))
        commands[:20] = bytes(20)
        with self.assertRaises(ValueError):
            replay(dict(e, commandDigest=digest(commands)), data, require_visible=False)

    def test_reject_wrong_types_extra_keys_ranges_and_padding(self):
        for key in self.e:
            missing = self.e.copy()
            del missing[key]
            for bad in (missing, dict(self.e, **{key: True})):
                with self.subTest(key=key), self.assertRaises(ValueError):
                    replay(bad, self.data)
        for changes in (dict(spoof=True), dict(meshAssetId=1 << 64), dict(frameSequence=0), dict(requestId=1.0),
                        dict(firstPage=-1), dict(materialId=0xffffffff), dict(leafCount=1 << 32),
                        dict(visibleLeafWords=[True, 1]), dict(visibleLeafWords=[0x80000001, 2]),
                        dict(visibleLeafWords=[-1, 1]), dict(visibleLeafWords=[2**32, 1]),
                        dict(visibleLeafWords=[0x80000001]), dict(visibleLeafWords=[0x80000001, 1, 0]),
                        dict(modelDigest=self.e["modelDigest"].upper()), dict(indexDigest="f"*63)):
            with self.subTest(changes=changes), self.assertRaises(ValueError):
                replay(dict(self.e, **changes), self.data)
        for args in (dict(mesh_index=True), dict(mesh_index=0), dict(require_visible=0)):
            with self.assertRaises(ValueError):
                replay(self.e, self.data, **args)

    def test_hashes_counts_and_exact_binding(self):
        for key in reader.COUNTS+reader.HASHES:
            value = self.e[key]+1 if key in reader.COUNTS else "b"*64
            with self.subTest(key=key), self.assertRaises(ValueError):
                replay(dict(self.e, **{key: value}), self.data)
        for path, raw in self.data.items():
            for bad in (raw[:-1], raw+b"\0"):
                with self.assertRaises(ValueError):
                    replay(self.e, {**self.data, path: bad})
        for raw in (model(b"elsewhere.rva"), model(b"../example.rvdeps/meshes.rva"), model(active=0)):
            with self.assertRaises(ValueError):
                replay(dict(self.e, modelDigest=digest(raw)), {**self.data, MODEL: raw})
        e, data, _, _ = fixture(short=True)
        with self.assertRaises(ValueError):
            replay(e, data)

    def test_zero_weight_marker_and_unreferenced_positive_wind_vertex(self):
        uv = np.array([[0., 0.], [-32768., 0.]], dtype="<f4")
        for key in ("uv0", "texcoord", "uv1", "TEXCOORD_1"):
            reader.check_static_uv({key: uv})
            with self.assertRaises(ValueError):
                reader.check_static_uv({key: uv + [0., .1]})

    def test_same_popcount_different_bits_and_noncanonical_padding(self):
        words = [0x80000002, 1]
        flags = struct.pack("<33I", *(int(i in (1, 31, 32)) for i in range(33)))
        with self.assertRaises(ValueError):
            replay(dict(self.e, visibleLeafWords=words, visibilityDigest=digest(flags)), self.data)
        with self.assertRaises(ValueError):
            replay(dict(self.e, visibleLeafWords=[0x80000001, 3], visibleLeaves=4), self.data)

    def test_sealed_but_unrelated_leaf_material_corner_or_duplicate_ordinal(self):
        start = HEADER.size+3*PAGE.size
        payload = HEADER.unpack_from(self.data[PAGES])[9]
        for address in (128+8, 128+80+8, start+44+12, start+44+20, payload+4, payload+16+8, payload+4097*16):
            raw = bytearray(self.data[PAGES])
            if address == payload+4097*16:
                raw[address:address+16] = raw[payload+16:payload+32]
            else:
                raw[address] ^= 1
            reseal(raw)
            with self.subTest(address=address), self.assertRaises(ValueError):
                replay(dict(self.e, directoryDigest=raw[88:120].hex()), {**self.data, PAGES: bytes(raw)})

    def test_no_hash_of_padding_companion_order_or_short_commands(self):
        for bad in (self.indices+bytes(12), self.indices[:-12], self.indices[12:]+self.indices[:12]):
            with self.assertRaises(ValueError):
                replay(dict(self.e, indexDigest=digest(bad)), self.data)
        for bad in (self.commands[:20]+self.commands[40:], self.commands+bytes(20)):
            with self.assertRaises(ValueError):
                replay(dict(self.e, commandDigest=digest(bad)), self.data)
        for word in range(5):
            corrupt = self.commands.copy()
            corrupt[20+4*word] ^= 1
            with self.assertRaises(ValueError):
                replay(dict(self.e, commandDigest=digest(corrupt)), self.data)


if __name__ == "__main__":
    unittest.main()
