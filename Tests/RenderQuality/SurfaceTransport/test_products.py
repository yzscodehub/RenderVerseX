"""Exercise product readback against the archived dual cook, with in-memory mutations."""
import hashlib
import json
from pathlib import Path
import struct
import tempfile
import unittest

import check_products as probe


BASE = Path(__file__).resolve().parents[3]/"build/RVXBatch01"
FIXTURE, LEGACY, TRANSPORT = (BASE/name for name in ("surface-fixture","surface-v2","surface-v3"))


class ProductChecks(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.rows, cls.source, cls.inputs, _ = probe.fixture_inputs(FIXTURE)
        cls.old, cls.new = probe.product_files(LEGACY), probe.product_files(TRANSPORT)

    def test_archived_cooks_and_protected_output(self):
        with tempfile.TemporaryDirectory(prefix="rvx-product-audit-") as tmp:
            output = Path(tmp)/"report.json"
            probe.run(FIXTURE,LEGACY,TRANSPORT,output)
            saved = output.read_bytes()
            report = json.loads(saved)
            self.assertTrue(report["passed"] and report["geometryIdentical"])
            self.assertEqual((report["unchanged"],report["upgraded"]), (3,9))
            self.assertNotEqual(report["legacy"]["recipe"],report["transport"]["recipe"])
            self.assertEqual([r["version"] for r in report["materials"]], [2]*3+[3]*9)
            with self.assertRaises(FileExistsError):
                probe.run(FIXTURE,TRANSPORT,LEGACY,output)
            self.assertEqual(output.read_bytes(),saved)
            missing = Path(tmp)/"bad.json"
            with self.assertRaises(ValueError):
                probe.run(FIXTURE,TRANSPORT,LEGACY,missing)
            self.assertFalse(missing.exists())

    def test_resealed_binary_still_requires_exact_parameters_and_layout(self):
        i = 3
        source = self.new[probe.MATERIALS[i]]
        # Payload ends with a 16-byte header, 80-byte block and dependency digest.
        for offset,what in ((-112,"flags"),(-108,"anisotropy"),(-100,"disabled sheen"),
                            (-120,"layout"),(-124,"block length"),(-128,"block version"),
                            (-1,"binding digest"),(74,"writer ABI"),(-128-147,"base factor")):
            with self.subTest(what=what),self.assertRaises(ValueError):
                edited = bytearray(source)
                edited[offset] ^= 1
                edited[36:68] = hashlib.sha256(edited[68:]).digest()
                probe.check_material(edited,self.rows[i],self.source["materials"][i],3)
        with self.assertRaisesRegex(ValueError,"envelope"):
            probe.check_material(source[:-1],self.rows[i],self.source["materials"][i],3)
        with self.assertRaisesRegex(ValueError,"magic"):
            probe.check_material(self.old[probe.MATERIALS[i]],self.rows[i],self.source["materials"][i],3)

    def test_model_digest_order_and_node_slots_are_all_verified(self):
        model = self.new[probe.MODEL]
        a,b = probe.MATERIALS[8:10]
        swapped = self.new | {a:self.new[b],b:self.new[a]}
        with self.assertRaisesRegex(ValueError,"model reference"):
            probe.check_model(model,swapped)
        for old,new,cause in ((b"node.9.material.0=8",b"node.9.material.0=9","mapping"),
                              (a.encode().hex().encode(),b.encode().hex().encode(),"reference")):
            with self.subTest(cause=cause):
                head,marker,body = model.partition(b"RVX_MODEL_PAYLOAD_BEGIN\n")
                payload = body.removesuffix(b"RVX_MODEL_PAYLOAD_END\n")
                changed = payload.replace(old,new)
                self.assertNotEqual(payload,changed)
                with self.assertRaisesRegex(ValueError,"FNV"):
                    probe.check_model(head+marker+changed+b"RVX_MODEL_PAYLOAD_END\n",self.new)
                head = head.replace(probe.fnv64(payload).encode(),probe.fnv64(changed).encode())
                with self.assertRaisesRegex(ValueError,cause):
                    probe.check_model(head+marker+changed+b"RVX_MODEL_PAYLOAD_END\n",self.new)

    def test_two_equal_but_wrong_meshes_cannot_pass_source_check(self):
        mesh = self.new[probe.MESH]
        tangent = bytearray(mesh)
        offset = tangent.index(b"\n",tangent.index(b"RVX_MESH_7_ATTRIBUTE_2_DATA_BEGIN"))+1
        struct.pack_into("<f",tangent,offset+12,-1)
        for damaged in (bytes(tangent),mesh.replace(b"mesh.3.subMesh.0.materialId=3",
                                                   b"mesh.3.subMesh.0.materialId=4"),mesh+b"\0"):
            with self.assertRaises(ValueError):
                probe.check_mesh(damaged,self.rows,self.source,self.inputs["source/"+probe.BIN])

    def test_manifest_references_profile_values_and_recipe(self):
        manifest = self.new[probe.MANIFEST]
        for old,new in ((b"entry.0.recipeHash=",b"entry.0.recipeHash=0"),
                        (b"entry.0.dependency.0.sha256=",b"entry.0.dependency.0.sha256=0"),
                        (b"entry.0.sourceDependency.0.byteCount=",b"entry.0.sourceDependency.0.byteCount=0"),
                        (b"entry.0.artifact.0.path=SurfaceTransport.rva",b"entry.0.artifact.0.path=Other.rva"),
                        (b"entry.0.warningCount=0",b"entry.0.warningCount=1"),
                        (b".transport.flags=1\\n",b".transport.flags=2\\n")):
            with self.subTest(old=old),self.assertRaises(ValueError):
                changed = manifest.replace(old,new,1)
                self.assertNotEqual(changed,manifest)
                probe.check_manifest(self.new | {probe.MANIFEST:changed},self.inputs,self.rows,True)


if __name__ == "__main__":
    unittest.main()
