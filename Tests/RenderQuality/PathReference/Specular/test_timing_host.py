"""Offline checks for timing-only composition and query lifetime boundaries."""
from pathlib import Path
import unittest
from unittest.mock import patch

import timing_host as timing


def source(unit):
    path = timing.ROOT / unit[0]
    return path, path.read_text(encoding="utf-8-sig")


HEADER = (timing.HERE / "CoatTiming.h").read_text(encoding="utf8")


class TimingHost(unittest.TestCase):
    def test_exact_isolated_units(self):
        with patch.object(timing.host, "build_host") as build:
            timing.main("spec-timing-host")
        build.assert_called_once()
        args = build.call_args.kwargs
        self.assertEqual(args["base"], timing.ROOT / "build/Reference")
        self.assertEqual(args["image_stem"]+".exe", "RenderVerseSamplesCooked.exe")
        self.assertEqual(args["schema"], "RVX.Specular.TimingHost.v1")
        self.assertEqual([Path(unit[0]).name for unit in args["replacements"]],
                         ["DefaultForwardComposition.cpp", "RenderSubsystem.cpp"])
        self.assertEqual(set(args["extra_includes"]), {s[0] for s in timing.UNITS})
        self.assertTrue(all(p.is_file() for p in args["source_files"]))
        self.assertIn(timing.HERE / "CoatTiming.h", args["source_files"])
        self.assertNotIn(timing.HERE / "Capture.h", args["source_files"])
        self.assertNotIn(timing.HERE / "ObjectEvent.h", args["source_files"])

    def test_normal_mode_has_no_measurement_work(self):
        composition = timing.transform(*source(timing.host.COMPOSITION))
        self.assertIn("CoatStudy::Install(m_coat", composition)
        self.assertIn("CoatTiming::Lookup(dependencies.device)", composition)
        self.assertIn("if (!length) return 0;", HEADER)
        self.assertLess(HEADER.index("if (Mode() == 0) return true;"), HEADER.index("std::make_shared<Session>"))
        for unsupported in ("CaptureBytes(", "camera.bin", "retrace.bin", "CopyBuffer(", "WaitIdle(",
                            "thread_local", "RVX_ROOM_RETRACE", "RVX_HYBRID_END", "RVX_COAT_EVENT"):
            self.assertNotIn(unsupported, HEADER + composition)
        self.assertIn("buffer->size != 256", HEADER)

    def test_policy_and_drain_order(self):
        path, original = source(timing.OWNER)
        changed = timing.transform(path, original)
        markers = ["CoatTiming::Configure(", "m_sceneRenderer->Initialize(",
                   "config.graphicsOnlyForPassDiagnostics || static_cast<bool>(m_coatTiming)",
                   "m_context->DrainForShutdown()", "m_coatTiming->Finish(submissionTracker, !bypassCompletion)",
                   "m_sceneRenderer->Shutdown(bypassCompletion)"]
        order = [changed.index(key) for key in markers]
        self.assertEqual(order, sorted(order))
        for name in ("WaitIdle(", "DrainForShutdown(", "RecordFirstPresent(", "CompleteCapture("):
            self.assertEqual(original.count(name), changed.count(name))
        self.assertIn("drained && tracker && !m_failed && !m_pending.load() && Publish", HEADER)
        self.assertEqual(HEADER.count("->Map()"), 1)
        self.assertLess(HEADER.index("tracker.Query(point)"), HEADER.index("->Map()"))
        self.assertLess(HEADER.index("->Unmap()"), HEADER.index('fopen_s(&out,"coat-timing.json","wbx")'))

    def test_graph_and_presentation_binding(self):
        for anchor in ("ctx.identity.graph->ObserveExecution(row)", "row->store = m_storage",
                       "token.count != 1", "token.points[0].domain != GPUQueueDomain::Graphics",
                       "row->frame != id.previousFrame", "row->view != id.view", "started != 3 || ended != 3",
                       "OnRenderGraphAborted() noexcept override { failed = true; }",
                       "OnRenderGraphDeviceLost() noexcept override { failed = true; }",
                       "if (!row->retired || row->failed || !row->presented", "point.value <= prior",
                       "tracker.Query(point) != GPUCompletionStatus::Completed", "m_rows.size() >= Capacity",
                       "cmd.TryResetQueries(", "cmd.TryResolveQueries(", "CalculateRHITimestampElapsedDelta("):
            self.assertIn(anchor, HEADER)
        self.assertEqual(HEADER.count("row->frame.frameSequence == sequence"), 2)
        self.assertIn(timing.TIMESTAMPS, HEADER)
        self.assertIn("gap != span-ray-filter", HEADER)

    def test_actual_runtime_brackets(self):
        for file, stage, call in (("IncidentTrace.cpp", "Trace", "DispatchRays("),
                                  ("CoatFilter.cpp", "Resolve", "Dispatch(")):
            text = (timing.host.RUNTIME / "RayTracing" / file).read_text(encoding="utf-8-sig")
            begin, end = text.split("->Begin(commands,")
            middle, tail = end.split("->End(commands,")
            self.assertIn("IncidentStage::"+stage, middle)
            self.assertIn("IncidentStage::"+stage, tail)
            self.assertEqual(middle.count("commands."+call), 1)
            self.assertIn("commands.SetDescriptorSet(", begin)

    def test_anchors_fail_closed(self):
        for unit in timing.UNITS:
            path, text = source(unit)
            for bad in ("", text + text, timing.transform(path, text)):
                with self.subTest(unit=unit[0]), self.assertRaises(ValueError):
                    timing.transform(path, bad)
        with self.assertRaises(ValueError):
            timing.transform(timing.ROOT / timing.host.events.RUNNER, "unrelated")


if __name__ == "__main__":
    unittest.main()
