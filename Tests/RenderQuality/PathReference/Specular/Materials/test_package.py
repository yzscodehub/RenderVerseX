"""Offline checks against the issued model. Never invoke either native tool."""
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import struct
import tempfile
import unittest
from unittest.mock import patch

spec = importlib.util.spec_from_file_location("study_package", Path(__file__).with_name("package.py"))
room = importlib.util.module_from_spec(spec)
spec.loader.exec_module(room)
COOKED = room.STOCK/"cooked"/room.MODEL


def original(i):
    return (COOKED/"living_room_extended.rvdeps"/f"material_{i}.rvmat").read_bytes()


def edit(data, pos, value):
    out = bytearray(data)
    struct.pack_into("<f", out, pos, value)
    out[36:68] = hashlib.sha256(out[68:]).digest()
    return bytes(out)


class Materials(unittest.TestCase):
    def test_issued_inputs_and_credits(self):
        pins = room.baseline()
        self.assertEqual(len([p for p in pins if p.is_relative_to(room.STOCK/"cooked")]), 31)
        data = room.source_files()
        old = json.loads((room.SOURCE/room.GLTF).read_bytes())
        for i, value in [(1, .5), (2, .25)]:
            old["materials"][i]["extensions"]["KHR_materials_clearcoat"]["clearcoatFactor"] = value
        self.assertEqual(json.loads(data[room.GLTF]), old)
        entry, = json.loads(data["catalog.json"])["assets"]
        issued = room.read(room.SOURCE/"catalog.json")["assets"][0]
        for key in ("source", "attribution", "license", "redistributable"):
            self.assertEqual(entry[key], issued[key])
        self.assertEqual(entry["modificationNotice"], room.NOTICE)
        self.assertNotEqual(entry["contentIdentity"], issued["contentIdentity"])
        for name in ("LICENSE.txt","living_room.bin"):
            self.assertEqual(data[name], (room.SOURCE/name).read_bytes())
        with patch.dict(room.LOCKS, {room.SOURCE/"catalog.json": "0"*64}):
            with self.assertRaises(ValueError):
                room.baseline()

    def test_foreign_glass_or_floor(self):
        data = (room.SOURCE/room.GLTF).read_bytes()
        for pattern in (b'"Floor"', b'"Glass"', b'"clearcoatFactor": 1.0'):
            self.assertIn(pattern, data)
            with self.assertRaises(ValueError):
                room.derive(data.replace(pattern, b'"Other"'))

    def test_exact_material_delta(self):
        for i in range(19):
            old = original(i)
            pos, _ = room.material(old, i)
            value = {1:.5, 2:.25, 6:1.}.get(i,0.)
            new = edit(old,pos,value)
            self.assertEqual(room.check_material(old,new,i)["factor"],value)
            with self.assertRaises(ValueError):
                room.check_material(old,edit(new,pos+4,.125),i)
            with self.assertRaises(ValueError):
                room.material(old[:-1],i)
        with self.assertRaises(ValueError):
            room.check_material(original(1), original(1),1)
        with self.assertRaises(ValueError):
            room.material(original(1),2)
        glass = original(12)
        pos, params = room.material(glass,12)
        self.assertEqual((params["transmission"],params["ior"]), (1,1.5))
        with self.assertRaises(ValueError):
            room.check_material(glass,edit(glass,pos+51,.5),12)

    def test_hierarchy_and_manifest(self):
        model = (COOKED/room.RVA).read_bytes()
        room.check_model(model,model,{})
        with self.assertRaises(ValueError):
            room.check_model(model,model.replace(b"node.66.scale",b"node.65.scale"),{})
        manifest = (COOKED/room.MANIFEST).read_text(encoding="utf8")
        cook = room.read(room.STOCK/"catalog.json")["assets"][0]["cook"]
        self.assertEqual(room.identities(manifest), (cook["recipeHash"],cook["cookedContentIdentity"]["digest"]))
        mutated = manifest.replace("source.byteCount=119278","source.byteCount=119279")
        self.assertTrue(all(a!=b for a,b in zip(room.identities(manifest),room.identities(mutated))))

    def test_model_only_private_commands(self):
        root, work, package = room.locations("test-materials")
        first, second = room.commands(work,package)
        self.assertIn("--model-only",first)
        self.assertIn("--fail-on-errors",first)
        self.assertEqual(Path(first[first.index("--output")+1]),package/"cooked"/room.MODEL)
        self.assertEqual(Path(second[second.index("--output-catalog")+1]),package/"catalog.json")
        self.assertEqual(package.parent,root)
        self.assertNotEqual(package,room.STOCK)
        self.assertIn(room.NOTICE,second)
        self.assertIn(room.RECIPE,second)

    def test_paths_and_existing_receipts(self):
        for tag in ("", ".", "..", "../ab", "a/b", "d:bad", "con", "nul", "x"*38):
            with self.assertRaises(ValueError):
                room.locations(tag)
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp).resolve()
            with patch.multiple(room, ROOT=folder, HOME=folder/"home", WORK=folder/"work"):
                root, work, _ = room.locations("trial",fresh=True)
                work.mkdir(parents=True)
                with self.assertRaises(ValueError):
                    room.locations("trial",fresh=True)
                root.mkdir(parents=True)
                room.write(root/"result.json", b"{}")
                with self.assertRaises(FileExistsError):
                    room.write(root/"result.json", b"changed")
                with patch.object(room,"evidence",return_value=({"passed":True},{})):
                    with self.assertRaises(ValueError):
                        room.validate("trial")
                os.link(root/"result.json", work/"alias")
                with self.assertRaises(ValueError):
                    room.inventory(work)
                with patch.object(Path,"resolve",return_value=folder/"foreign"):
                    with self.assertRaises(ValueError):
                        room.locations("redirected")


if __name__ == "__main__":
    unittest.main()
