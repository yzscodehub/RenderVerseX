"""Offline contract checks. No sample process or GPU required."""
from pathlib import Path
import subprocess
import sys
import unittest
from unittest.mock import patch

import observe as study

lab = study.lab


class InventoryTests(unittest.TestCase):
    def setUp(self):
        self.frame = dict(frameSequence=100, requestId=3, tick=120)
        self.limits = lab.limits()

    def line(self, *, count=128, masked_streams=0, missing=0, matches=1, lights=(0,0,0,0),
             rejected=(0,0,0), reasons=(), **kw):
        data = dict.fromkeys(lab.FIELDS, 0)
        data.update(sequence=100, request=3, completion=110, objects=301, candidates=301, coarse=101,
                    instances=301, represented=301, draws=301, outside=200, blas=200, complete=1,
                    supported=1, prepared=1, ready=1, trackedBytes=4096, textures=256)
        data.update(kw)
        stream = [count, masked_streams, 2048, matches, missing, 0]
        values = [data[k] for k in lab.FIELDS] + stream * len(lab.STREAMS) + [*lights, *rejected, *reasons]
        return lab.MARKER + " ".join(map(str,values))

    def decode(self, **kw):
        return study.decode(self.line(**kw), self.frame, 109, self.limits)

    def test_unmasked_unlit_and_exact_capacity(self):
        result = self.decode()
        self.assertTrue(result["fitsTables"] and result["enumeratedInputsAccounted"])
        self.assertEqual((result["lights"]["total"], result["masked"], result["maskedObjects"]), (0,0,0))
        self.assertEqual(result["materialRecordsPassingCpuPolicy"], 301)

    def test_capacity_is_independent_of_material_policy(self):
        row = self.decode(count=130, masked=180, maskedObjects=145, masked_streams=129,
                          lights=(4,1,1,2), textures=260)
        self.assertEqual(row["overLimit"], dict(index=2, uv=2, normal=2, tangent=2, textures=4))
        self.assertEqual(row["maskedAloneOverLimit"], list(lab.STREAMS))
        self.assertTrue(row["metadataChecksPassed"])
        row = self.decode(rejectedMaterial=3, rejected=(1,1,2))
        self.assertTrue(row["fitsTables"])
        self.assertFalse(row["metadataChecksPassed"])
        self.assertEqual(row["materialRecordsPassingCpuPolicy"], 298)

    def test_skip_reasons_and_unavailable_inputs(self):
        row = self.decode(skipped=3, draws=304, reasons=(5,5,6))
        self.assertEqual(row["skips"], {"MissingMeshResource":2, "MeshNotGPUReady":1})
        for sample in (row,self.decode(missing=1),self.decode(unavailableTextures=1),self.decode(represented=300)):
            self.assertFalse(sample["enumeratedInputsAccounted"])

    def test_reject_bad_capture_plan_or_unexpected_execution(self):
        for changes in (dict(sequence=99),dict(request=4),dict(completion=109),dict(objects=302),
                        dict(matches=0),dict(masked=1),dict(masked_streams=1),dict(lights=(3,1,1,0)),
                        dict(rejectedMaterial=1),dict(skipped=1,draws=302,reasons=(len(lab.REASONS),)),
                        dict(skipped=1,draws=302),dict(built=1),dict(topBuilt=1),dict(submitted=1),
                        dict(fallback=1),dict(overflow=1),dict(prepared=0),dict(trackedBytes=0)):
            with self.subTest(changes=changes), self.assertRaises(ValueError):
                self.decode(**changes)
        for line in ("", self.line()+" 3", self.line()+" -1", self.line()+" 0.5"):
            with self.assertRaises(ValueError):
                study.decode(line,self.frame,0,self.limits)

    def test_overlay_is_exact_and_shared_helpers_are_isolated(self):
        before = sys.path[:]
        sentinel = object()
        with patch.dict(sys.modules, {"run":sentinel, "build":sentinel}):
            module, _ = study.host.load_inventory()
            self.assertIs(sys.modules["run"], sentinel)
            self.assertIs(sys.modules["build"], sentinel)
            self.assertEqual(module.ROOT, study.ROOT)
        self.assertEqual(sys.path, before)
        for unit in lab.UNITS_RT:
            path = study.ROOT / unit[0]
            source = path.read_text(encoding="utf-8-sig")
            result = study.host.transform(path, source)
            self.assertEqual(result.count('#include "SceneCounts.inl"'), 1)
            self.assertIn("lab.Prepare(plan)", result)
            with self.assertRaises((RuntimeError, ValueError)):
                study.host.transform(path, source+source)

    def test_all_gallery_arms_use_the_same_fixed_camera_and_paths(self):
        self.assertEqual({s.name for s in study.SCENES},
                         {"rainfall-gorge", "roadside-station", "authored-living-room", "bistro-showcase"})
        for scene in study.SCENES:
            for directory in ("control", "observer"):
                args = study.arguments(scene,Path(directory))
                self.assertEqual(Path(args[0]), study.STOCK)
                self.assertNotIn("--showcase-tour",args)
                for flag,value in (("view","hero"),("showcase-profile","realtime"),("quality","high"),
                                   ("capture-window","3"),("backend","dx12"),("pipeline","deferred"),
                                   ("render-path","direct"),("width","2560"),("height","1440"),
                                   ("cooked-shader-root",str(study.SHADERS))):
                    self.assertEqual(args[args.index("--"+flag)+1],value)

    @unittest.skipUnless(sys.platform == "win32", "Windows child image proof")
    def test_process_image_does_not_trust_argv_zero(self):
        with subprocess.Popen(["nominal.exe", "-c", "input()"], executable=sys.executable,
                              stdin=subprocess.PIPE, creationflags=subprocess.CREATE_NO_WINDOW) as child:
            try:
                self.assertEqual(study.process_image(child), Path(sys.executable).resolve())
            finally:
                child.communicate(input=b"\n",timeout=10)
            self.assertEqual(child.returncode,0)

    def test_reject_changed_pixels_or_draws(self):
        frame = dict.fromkeys(study.stock.WINDOW_FIELDS,1)
        frame.update(imageSha256="a"*64,image="frame.ppm",frameSequence=1,
                     executedObjectIdHash=1,transparentOrderHash=1)
        for change in (dict(imageSha256="b"*64),dict(opaqueDraws=2)):
            with self.assertRaises(AssertionError):
                study.stock.compare(study.SCENES[0], [frame], [frame|change])

    def test_native_errors_or_actual_gi_are_not_inventory_evidence(self):
        data = dict(nativeValidationAvailable=True, nativeValidationEnabled=True, nativeValidationReadComplete=True,
                    nativeValidationWarningCount=0, nativeValidationErrorCount=0, nativeValidationCorruptionCount=0,
                    diffuseGIRequested=False, diffuseGICompleted=False, diffuseGIFrameSequence=0,
                    diffuseGIRays=0, diffuseGIHits=0, diffuseGIInvalidSamples=0, diffuseGIHistoryFrameSequence=0,
                    diffuseGIHistorySampled=False, diffuseGIHistoryCommitted=False, litReflectionRays=0, renderSceneLightCount=0,
                    renderSceneValueLightCount=0, renderSceneObjectCount=5)
        study.validate_diagnostics(data)
        for k in data:
            with self.subTest(key=k), self.assertRaises(ValueError):
                study.validate_diagnostics(data | {k: int(not data[k])})
        for k in ("diffuseGIEnvironmentHistoryFrameSequence", "pointLightsEnabled", "pointLightRays"):
            with self.subTest(key=k), self.assertRaises(ValueError):
                study.validate_diagnostics(data | {k: 1})

    def test_same_total_does_not_hide_swapped_light_types(self):
        row = self.decode(lights=(5,1,3,1))
        final = dict(objects=301,lights=5,primaryDirectional=True,requestedPoint=3,requestedSpot=1)
        study.validate_scene(row, final)
        for change in (dict(requestedPoint=1,requestedSpot=3), dict(primaryDirectional=False,requestedSpot=2),
                       dict(objects=302), dict(lights=4)):
            with self.subTest(change=change), self.assertRaises(ValueError):
                study.validate_scene(row, final | change)

    def test_matching_empty_images_are_insufficient(self):
        work = dict(tick=22, visibleObjects=12, opaqueDraws=15, taaExecuted=True, aoExecuted=True,
                    aoConsumed=True, iblExecuted=True, vegetationVelocityDraws=0)
        for scene in study.SCENES:
            if scene.name == "rainfall-gorge":
                with self.assertRaises(ValueError):
                    study.validate_work(scene, work)
            else:
                study.validate_work(scene, work)
            valid = work | dict(vegetationVelocityDraws=4)
            study.validate_work(scene, valid)
            for key in ("opaqueDraws", "visibleObjects", "taaExecuted", "aoExecuted", "aoConsumed", "iblExecuted"):
                with self.subTest(scene=scene.name,key=key), self.assertRaises(ValueError):
                    study.validate_work(scene, valid | {key:0})

    def test_reject_mismatched_or_missing_cmake_receipt(self):
        self.assertIn("-DRVX_FIXTURE_MODE=Verify",study.VERIFY_COMMAND)
        for output in ("", "-- RVX_SHADER_FIXTURE_SHA256="+"b"*64):
            with patch.object(study, "digest", return_value="a"*64), \
                    patch.object(subprocess, "check_output", return_value=output), self.assertRaises(ValueError):
                study.shader_pins()


if __name__ == "__main__":
    unittest.main()
