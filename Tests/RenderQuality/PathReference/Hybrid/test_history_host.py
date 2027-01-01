"""Offline composition checks. Never compile the host or issue GPU work."""
import importlib.util
from pathlib import Path
import sys
import unittest
from unittest.mock import patch


def load():
    spec = importlib.util.spec_from_file_location("hybrid_age", Path(__file__).with_name("history_host.py"))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


h = load()


def source(unit):
    path = h.ROOT / unit[0]
    return path, path.read_text(encoding="utf-8-sig")


class HistoryHost(unittest.TestCase):
    def test_import_isolation(self):
        with patch.dict(sys.modules, {"build": object(), "host": object()}):
            before = sys.modules["host"], sys.modules["build"], sys.path.copy()
            load()
            self.assertEqual(before, (sys.modules["host"], sys.modules["build"], sys.path))

    def test_exact_build_inputs(self):
        with patch.object(h.host.stage.base, "build_host") as build:
            h.main("hybrid-age-host")
        build.assert_called_once()
        args = build.call_args.kwargs
        self.assertEqual(args["base"], h.ROOT / "build/Reference")
        self.assertEqual(args["image_stem"] + ".exe", h.host.EXE)
        self.assertEqual(args["schema"], "RVX.Room.HybridAgeHost.v1")
        self.assertEqual(len({u[0] for u in args["replacements"]}), len(h.UNITS))
        self.assertEqual(h.UNITS.count(h.OWNER), 1)
        self.assertTrue(set(h.host.SOURCES) <= set(args["source_files"]))
        self.assertIn(h.MOTION / "AgeCapture.h", args["source_files"])
        self.assertTrue(all(path.is_file() for path in args["source_files"]))
        for unit in (h.OWNER, h.TAA, h.HISTORY):
            self.assertIn(h.MOTION, args["extra_includes"][unit[0]])
        for unit in h.host.UNITS:
            if unit != h.OWNER:
                self.assertEqual(h.transform(*source(unit)), h.host.transform(*source(unit)))

    def test_same_submitted_frame(self):
        text = h.transform(*source(h.OWNER))
        markers = ["RoomRetrace::Frame retrace(", "RoomAge::Capture::OutputPath()",
                   "retrace.installed && retrace.request == captureRequest.requestId",
                   "std::make_unique<RoomAge::Capture>", "CompleteCapture(capture);",
                   "retrace.Report(submittedPoint)", "if (ageCapture) return result;",
                   "ageCapture->Complete(submittedPoint);", "RecordFirstPresent(frameSequence);"]
        indices = [text.index(m) for m in markers]
        self.assertEqual(indices, sorted(indices))
        self.assertIn("m_lastCaptureResult.requestId == captureRequest.requestId", text)
        self.assertIn("m_lastCaptureResult.frameSequence == frameSequence", text)
        self.assertIn("tracker->Query(submittedPoint) == GPUCompletionStatus::Completed", text)

    def test_only_observed_gi_is_copyable(self):
        history = h.transform(*source(h.HISTORY))
        self.assertIn("if (RoomAge::active.load())\n            desc.usage = desc.usage | RHITextureUsage::CopySrc;", history)
        self.assertLess(history.index("capture->Expect("), history.index("resolve.AddDiffuseGIToGraph("))
        taa = h.transform(*source(h.TAA))
        self.assertIn('L"RVX_ROOM_AGE_REPORT"', taa)
        self.assertIn("if (agePathLength > 1)\n            colorDesc.usage = colorDesc.usage | RHITextureUsage::CopySrc;", taa)
        self.assertIn("depthDesc.usage = initialUsage;", taa)
        self.assertIn("historyColorWrite,output,m_historyColor[writeHistoryIndex]", taa)
        self.assertLess(taa.index("m_lastResolveStats.historyCommitted = true;"), taa.index("capture->Committed("))
        self.assertIn("capture->Presented(identity,m_lastResolveStats);", taa)

    def test_changed_anchors_rejected(self):
        for unit, anchor in ((h.OWNER, "RecordFirstPresent(frameSequence);"),
                             (h.HISTORY, "const auto target = builder.CreateTexture(desc, RenderWorkClass::Lighting);"),
                             (h.TAA, "m_lastResolveStats.inputsReady = true;")):
            path, text = source(unit)
            self.assertNotIn("RoomAge::", text)
            self.assertEqual(h.transform(path, text).count('#include "AgeCapture.h"'), 1)
            for bad in ("", text + text, text.replace(anchor, "")):
                with self.subTest(path=path, length=len(bad)), self.assertRaises(ValueError):
                    h.transform(path, bad)


if __name__ == "__main__":
    unittest.main()
