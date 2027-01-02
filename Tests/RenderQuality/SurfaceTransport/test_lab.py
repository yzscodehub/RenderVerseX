"""Offline checks for private-stage identity, actual material counts and projected dark regions."""

import copy
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
import check_lab as check
import stage_lab as lab


def fixture(extended):
    materials, receipts = [], []
    for index, name in enumerate(lab.products.NAMES):
        mode = lab.products.MODES[index]
        version = 3 if extended and mode else 2
        flags = lab.products.FLAGS[mode] if version == 3 else 0
        thin = index == 2 or index >= 8
        mask = (flags << 37) | ((index == 1) << 33) | (thin << 34) | ((index >= 8) << 35)
        signature = dict(featureMask=mask, parameterLayoutHash=lab.products.LAYOUT[version],
                         shadingModel=3 if thin else 0, surfacePathEligibility="ForwardTranslucency" if thin
                         else "ForwardSpecialOpaque" if flags else "DeferredOpaque")
        materials.append(dict(signature, name=name, version=version))
        receipts.append(dict(signature, materialSlot=32+index, materialGeneration=1, contentRevision=1,
                             descriptorContentKey=9000+index, descriptorRevision=1, textureEntryCount=0,
                             fallbackUsed=False, frameSequence=121, presentationSequence=121))
    return dict(presentedMaterialBindingsAvailable=True, presentedMaterialBindingsOverflow=False,
                presentedMaterialBindings=receipts), dict(materials=materials)


class LabTest(unittest.TestCase):
    def test_only_scene_and_host_overrides_allowed_by_cooked_host(self):
        a = lab.launch(lab.HOME/"example-v2", "dx12", "a"*40)
        b = lab.launch(lab.HOME/"example-v3", "vulkan", "a"*40)
        for plan in (a,b):
            self.assertEqual(Path(plan["executable"]).name, lab.EXE)
            args = plan["arguments"]
            self.assertEqual(args[args.index("--sample")+1], "model-viewer")
            self.assertEqual(args[args.index("--view")+1], "hero")
            self.assertEqual(args[args.index("--capture-tick")+1], "120")
            self.assertFalse(set(args) & {"--catalog","--asset","--asset-root","--model","--showcase-tour"})
        self.assertNotEqual(a["environment"]["RVX_VALIDATION_RUN_ID"],b["environment"]["RVX_VALIDATION_RUN_ID"])
        self.assertIn("RVX_DX12_DEBUG_QUEUE_REPORT_PATH",a["environment"])
        self.assertIn("RVX_VULKAN_VALIDATION_REPORT_PATH",b["environment"])

    def test_alias_has_generated_provenance(self):
        args = lab.catalog_args(Path("private"),Path("source"))
        self.assertEqual(args[args.index("--asset-id")+1], lab.ALIAS)
        self.assertTrue(args[args.index("--asset-path-relative")+1].endswith("SurfaceTransport.rva"))
        self.assertIn("generated",args[args.index("--source-uri")+1])
        self.assertEqual(args[args.index("--qualification-eligible")+1], "false")
        self.assertIn("lookup alias",args[args.index("--modification-notice")+1])

    def test_existing_output_and_public_tree_fail_before_writer(self):
        with patch.object(lab.subprocess, "run") as process:
            for path in (lab.HOME,lab.BIN/"unexpected-private-folder"):
                with self.assertRaises(ValueError):
                    lab.run("v2",path,Path("unused"),Path("unused"))
            process.assert_not_called()

    def test_receipt_hash_and_backend(self):
        with tempfile.TemporaryDirectory() as temp:
            folder = Path(temp).resolve()
            files = ("host.log","sample.json","native.json","frame.ppm")
            for name in files:
                (folder/name).write_bytes(b"sample")
            proof = dict(schema="RVX.SurfaceTransport.Run.v1",stageSha256="a"*64,backend="dx12",exitCode=0,
                         start="2026-12-27T10:01:00+00:00",end="2026-12-27T10:01:01+00:00",
                         artifacts={name:lab.sha(folder/name) for name in files})
            lab.save(folder/"receipt.json",proof)
            check.verify_run(folder,"dx12","a"*64)
            with self.assertRaises(ValueError):
                check.verify_run(folder,"vulkan","a"*64)
            with self.assertRaises(ValueError):
                check.verify_run(folder,"dx12","b"*64)
            (folder/"frame.ppm").write_bytes(b"changed")
            with self.assertRaises(ValueError):
                check.verify_run(folder,"dx12","a"*64)
            with self.assertRaises(FileExistsError):
                lab.save(folder/"receipt.json",proof)

    def test_mixed_v3_cannot_be_satisfied_by_v2_or_material_order(self):
        legacy,base = fixture(False)
        extended,model = fixture(True)
        extended["presentedMaterialBindings"].reverse()
        check.bindings(legacy,base,121)
        candidates = check.bindings(extended,model,121)
        self.assertEqual(sum(v["version"] == 3 for v in candidates),9)
        self.assertEqual(len(candidates[8]["candidates"]),4)
        with self.assertRaises(ValueError):
            check.bindings(legacy,model,121)
        with self.assertRaises(ValueError):
            check.bindings(extended,base,121)

    def test_duplicate_missing_or_fallback_receipt_fails(self):
        data,model = fixture(True)
        for changes in (dict(materialSlot=41),dict(presentationSequence=100),dict(fallbackUsed=True),
                        dict(descriptorContentKey=0),dict(featureMask=False),dict(textureEntryCount=1)):
            mutated = copy.deepcopy(data)
            mutated["presentedMaterialBindings"][8].update(changes)
            with self.assertRaises(ValueError):
                check.bindings(mutated,model,121)
        data["presentedMaterialBindings"].pop()
        with self.assertRaises(ValueError):
            check.bindings(data,model,121)

    def test_dark_area_counts_do_not_hide_one_backend_failure(self):
        reference = np.full((100,3),190,dtype=np.uint8)
        changed = reference.copy()
        changed[:10] = [30,32,36]
        region = check.region_statistics(reference,changed)
        self.assertEqual(region["vulkan"]["nearBlackPixels"],10)
        self.assertEqual(region["over32Fraction"],.1)
        self.assertTrue(region["obviousMismatch"])
        unchanged = check.region_statistics(changed,changed)
        self.assertEqual(unchanged["dx12"]["nearBlackPixels"],10)
        self.assertFalse(unchanged["obviousMismatch"])

    def test_projection_selects_bottom_row_and_separate_mirrored_instance(self):
        scene = dict(nodes=[], meshes=[], accessors=[])
        for i,x in enumerate((-.36,-.12,.12,.36)):
            scene["nodes"].append(dict(name=lab.products.NAMES[8+i],mesh=i))
            scene["meshes"].append(dict(primitives=[dict(material=8+i,attributes=dict(POSITION=i))]))
            scene["accessors"].append(dict(min=[x-.09,-.33,-.01],max=[x+.09,-.15,.01]))
        scene["nodes"].append(dict(name="mirror",mesh=2,translation=[.72,0,0],scale=[-1,1,3]))
        dx = np.full((1440,2560,3),200,dtype=np.uint8)
        vk = dx.copy()
        vk[1000:1240,540:830] = [30,32,36]
        with patch.object(check, "read", return_value=scene):
            regions = check.glass_regions(Path("unused"),dx.tobytes(),vk.tobytes())
        self.assertEqual(regions["Glass05mm"]["center"]["vulkan"]["nearBlackFraction"],1.0)
        self.assertFalse(regions["Glass20mm"]["whole"]["obviousMismatch"])
        self.assertFalse(regions["mirror"]["center"]["obviousMismatch"])
        self.assertGreater(regions["mirror"]["centerPixel"][0],regions["Glass40mm"]["centerPixel"][0])


if __name__ == "__main__":
    unittest.main()
