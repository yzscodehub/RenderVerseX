"""No GPU. Verify the overlay, packed byte layout, and same-frame receipt checks."""
import importlib.util
from io import BytesIO
import json
from pathlib import Path
import re
import unittest
from unittest.mock import patch

import numpy as np

SPEC = importlib.util.spec_from_file_location("routes_host", Path(__file__).with_name("host.py"))
h = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(h)
HEADER = (h.HERE / "StageCapture.h").read_text("utf8")


def unit_input(unit):
    path = h.ROOT / unit[0]
    return path, path.read_text("utf-8-sig")


class RouteTests(unittest.TestCase):
    def test_build_isolated(self):
        with patch.object(h.parent, "build_host") as build:
            h.main("spec-routes-host")
        args = build.call_args.kwargs
        self.assertEqual(args["schema"], "RVX.Specular.RoutesHost.v1")
        self.assertEqual(args["image_stem"] + ".exe", h.parent.EXE)
        self.assertEqual(args["replacements"], (*h.parent.UNITS,h.SSR,h.DEFERRED,h.COAT))
        self.assertTrue(set(h.parent.SOURCES) <= set(args["source_files"]))
        self.assertTrue(all(p.is_file() for p in args["source_files"]))
        for unit in h.parent.UNITS:
            self.assertEqual(h.parent.transform(*unit_input(unit)), h.transform(*unit_input(unit)))

    def test_private_overlays(self):
        ssr = h.transform(*unit_input(h.SSR))
        self.assertEqual(ssr.count("RHITextureUsage::CopySrc"),
                         unit_input(h.SSR)[1].count("RHITextureUsage::CopySrc")+3)
        self.assertLess(ssr.index("RouteStudy::RecordUpload("), ssr.index("context.UploadConstants("))
        self.assertIn("SSRStage::HiZReduce ? sourceMip + 1u", ssr)
        self.assertIn("SSRStage::Trace ? 12u : 13u", ssr)
        deferred = h.transform(*unit_input(h.DEFERRED))
        self.assertIn("copiedGuide.usage | RHITextureUsage::CopySrc", deferred)
        self.assertIn("auto diffuseDesc = reflectionGuideDesc;", deferred)
        coat = h.transform(*unit_input(h.COAT))
        self.assertLess(coat.index("m_observer->Register("), coat.index("RouteStudy::Record("))
        self.assertLess(coat.index("RouteStudy::Record("), coat.index("const auto last ="))
        self.assertLess(coat.index("m_filter.Commit(identity)"), coat.index("routes->Present(identity)"))
        self.assertIn("routes->Cancel()", coat)
        for unit in (h.SSR,h.DEFERRED,h.COAT):
            path,text = unit_input(unit)
            for bad in ("", text+text, h.transform(path,text)):
                with self.subTest(unit=unit[0]), self.assertRaises(ValueError):
                    h.transform(path,bad)

    def test_packed_file_and_copy_footprints(self):
        planes = [tuple(map(int, values)) for values in
                  re.findall(r"\{(\d+),(\d+),(\d+),(\d+),(\d+)\}", HEADER)]
        compact, planes = planes[:2], planes[2:]
        self.assertEqual(compact, [(4,0,1280,720,1),(5,0,2560,1440,1)])
        self.assertEqual(len(planes), 11)
        self.assertEqual(planes[-2:], compact)
        self.assertEqual([m for i,m,*_ in planes if i == 2], list(range(6)))
        gpu, file = 0, h.HEADER.size
        for (_,mip,w,height,bpp),(name,fmt,shape) in zip(planes,h.LAYOUT[:-1],strict=True):
            self.assertEqual(shape[:2], (height,w), name)
            self.assertEqual(np.dtype(fmt).itemsize * int(np.prod(shape[2:])), bpp, name)
            self.assertEqual(gpu % 512, 0)
            pitch = (w*bpp+255)&~255
            gpu = (gpu+pitch*height+511)&~511
            file += w*height*bpp
        self.assertGreater(gpu, file-h.HEADER.size)
        self.assertEqual(h.SIZE, file+14*1968)
        self.assertEqual(h.SIZE, 75901176)

    def test_capture_binding(self):
        raw = bytearray(h.SIZE)
        h.HEADER.pack_into(raw,0,375,7,812)
        raw[-1] = 53
        names = ["CoatReadback",h.PASS]
        execution = dict(presented=True,executionSucceeded=True,frameIdentity=dict(frameSequence=375),
                         features=[dict(graphPassNames=names)])
        receipt = dict(satisfied=True,captureCarryingFrameSequence=375,renderExecutionReceipt=execution)
        doc = {"pass":True,"presentedFrameSequence":375,"visualContractReceipt":receipt}
        def payload(p):
            return raw if p.name == "routes.bin" else json.dumps(doc).encode()
        folder = Path("stage")
        with patch.object(Path,"stat") as stat, patch.object(Path,"read_bytes",payload), \
             patch.object(Path,"read_text",return_value="RVX_ROUTES 375 7 812\n"), \
             patch.object(Path,"open",side_effect=lambda *_:BytesIO(h.HEADER.pack(375,7,812))):
            stat.return_value.st_size = len(raw)
            values = h.read(folder,375)
            self.assertEqual(values["constants"][-1,-1],53)
            self.assertEqual(values["hiz5"].shape,(45,80))
            with self.assertRaises(ValueError):
                h.read(folder,375,weights_only=True)
            original = raw
            raw = raw[:h.HEADER.size]+raw[-(1280*720+2560*1440+14*1968):]
            stat.return_value.st_size = len(raw)
            short = h.read(folder,375,weights_only=True)
            self.assertEqual(list(short),["confidence","route","constants"])
            self.assertEqual(short["constants"][-1,-1],53)
            with self.assertRaises(ValueError):
                h.read(folder,375)
            raw = original
            stat.return_value.st_size = len(raw)
            with self.assertRaises(ValueError):
                h.read(folder,374)
            names.reverse()
            with self.assertRaises(ValueError):
                h.read(folder,375)
            names.reverse()
            h.HEADER.pack_into(raw,0,375,7,813)
            with self.assertRaises(ValueError):
                h.read(folder,375)


if __name__ == "__main__":
    unittest.main()
