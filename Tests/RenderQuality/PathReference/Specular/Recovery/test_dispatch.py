"""Exercise the timing adapters and submission identities without a GPU or build."""
import json
from pathlib import Path
import unittest
from unittest.mock import patch

import dispatch_host as host


def series(event="cut", extra=False, backend="dx12"):
    journal = dict(schema=host.TIMESTAMPS, queuePolicy="GraphicsOnly", backend=backend,
                   frequency=1000000, validBits=32, rows=[])
    stamps = []
    # One unrelated warmup row. Include startup filtering in the journal
    # to ensure neither it nor idle presentations lower the event average.
    for n in range(143):
        scene = 3 + int(event == "object" and n >= 118) + int(extra and n >= 119)
        cut = 2 + int(event == "cut" and n >= 118)
        if n:
            stamps.append(dict(frame=n+20, mode=event, tick=n, sceneRevision=scene, cameraCutRevision=cut))
        age = min(17, max(1, n) if n < 118 else n-117-int(extra and n >= 119))
        row = dict(frame=n+20, tick=max(0,n-1), scene=scene, cut=cut, surface=4, configuration=1,
                   runtime=2, camera=88, graph=13, generation=n+1, epoch=n+3, completion=n+221,
                   age=age, query=n*6, passes=[])
        journal["rows"].append(row)
        # Active intervals take 1/2/3 ms and have 100 us gaps. Cross the
        # timestamp modulus in the first interval of the measured event.
        t = (2**32 - 500 + (n-118)*10000) % 2**32
        for i,duration in enumerate((16,8,4)):
            if age <= duration:
                control = 3 + 256*int((duration+1-age)*255/duration+.5)
                stop = (t+(i+1)*1000) % 2**32
                row["passes"].append(dict(spacing=4<<i,control=control,begin=t,end=stop))
                t = (stop+100) % 2**32
    frame = dict(frameSequence=162, sceneRevision=scene, surfaceGeneration=4, configurationRevision=1)
    view = dict(sceneRuntimeId=2, cameraEntityPacked=88)
    return journal, backend, event, stamps, frame, view


def transformed(unit):
    path = host.ROOT/unit[0]
    return host.transform(path, path.read_text("utf-8-sig"))


class Dispatch(unittest.TestCase):
    def test_launch_and_final_receipt(self):
        journal, backend, event, stamps, frame, view = series()
        root = Path("run")
        cmd = dict(args=["sample.exe", "--frames", "360", "--capture-tick", "360", "--backend", backend,
                         "--sample", "authored-living-room", "--width", "2560", "--height", "1440",
                         "--pipeline", "deferred", "--render-path", "direct", "--quality", "high",
                         "--view", "hero", "--smoke", "--showcase-profile", "cinematic", "--showcase-tour",
                         "--room-exposure-ev100", "1", "--room-gi-seed", "2603", "--room-gi", "--room-gi-ssr",
                         "--diagnostics", "--no-validation", "--screenshot", str(root/"frame.ppm"),
                         "--report", str(root/"sample.json")],
                   settings=dict(RVX_COAT_MODE="3", RVX_COAT_SPP="8", RVX_COAT_ADAPTIVE="1",
                                 RVX_IRRADIANCE_RECOVERY="1", RVX_COAT_EVENT=event, RVX_COAT_TIMING="1",
                                 RVX_ROOM_RETRACE="copy", RVX_HYBRID_END="142", RVX_VALIDATION_RUN_ID="test"))
        passes = ["DiffuseGITemporalResolve", "CoatTrace", "CoatFilterResolve"]
        receipt = dict(executionSucceeded=True,presented=True,frameIdentity=frame,viewIdentity=view,
                       features=[dict(graphPassNames=passes)])
        sample = {"pass":True, "visualContractReceipt":{"renderExecutionReceipt":receipt},
                  "width":2560, "height":1440, "actualRenderPath":"direct", "fallbackReasons":[],
                  "backend":backend, "requestedBackend":backend, "validationRunId":"test",
                  "presentedFrameSequence":frame["frameSequence"]}
        files = {"command.json":cmd,"sample.json":sample,"recovery-timing.json":journal}
        with patch.object(host.schedule,"verify",return_value={"frames":stamps}) as verify, \
                patch.object(Path,"read_bytes",lambda p:json.dumps(files[p.name]).encode()), \
                patch.object(Path,"read_text",return_value="clean"), patch.object(Path,"is_file",return_value=True), \
                patch.object(Path,"exists",return_value=False):
            self.assertEqual(host.validate(root,backend,event)["activeFrames"],16)
            verify.assert_called_once_with(root,162,142,2603,event)
            for option in ("--validation", "--exposure-qualification-probe", "--showcase-tour"):
                cmd["args"].append(option)
                with self.assertRaises(ValueError):
                    host.validate(root,backend,event)
                cmd["args"].pop()
            passes.append("IrradianceRecovery4")
            with self.assertRaises(ValueError):
                host.validate(root,backend,event)
            passes.pop()
            frame["configurationRevision"] += 1
            with self.assertRaises(ValueError):
                host.validate(root,backend,event)

    def test_matched_event_only_and_wrap(self):
        for backend in ("dx12","vulkan"):
            for event, extra in (("cut",False), ("object",False), ("object",True)):
                report = host._summary(*series(event,extra,backend))
                json.dumps(report, allow_nan=False)
                self.assertEqual(report["activeFrames"], 16+int(extra))
                self.assertEqual(report["ordinaryFrames"], 9-int(extra))
                self.assertEqual(report["activeMs"]["mean"], (44+6*extra)/(16+extra))
                self.assertEqual(report["frames"][0]["spanMs"], 6.2)
                self.assertEqual(report["frames"][0]["sumMs"], 6)
                self.assertEqual(report["frames"][-1]["passes"], {})
                self.assertEqual([report["byCount"][str(i)]["count"] for i in (3,2,1)], [4+extra,4,8])
                self.assertEqual([v["count"] for v in report["byPass"].values()], [16+extra,8+extra,4+extra])
                self.assertEqual(report["frames"][16+extra]["tick"], 134+extra)

    def test_reject_stale_identity_or_clock(self):
        for key, bad in (("frame",137),("tick",118),("cut",2),("scene",7),("age",2),
                         ("completion",338),("camera",87),("runtime",0),("surface",8),
                         ("generation",0),("epoch",0),("query",0),("passes",[])):
            with self.subTest(key=key):
                values = series()
                values[0]["rows"][118][key] = bad
                with self.assertRaises(ValueError):
                    host._summary(*values)
        for key,bad in (("frequency",0),("validBits",65),("backend","vulkan"),("queuePolicy","Auto")):
            values = series()
            values[0][key] = bad
            with self.assertRaises(ValueError):
                host._summary(*values)

    def test_reject_missing_reordered_and_overlapping_dispatches(self):
        for fault in ("missing","wrongStep","wrongControl","zero","overlap","reverse","extra","late"):
            with self.subTest(fault=fault):
                values = series()
                rows = values[0]["rows"]
                steps = rows[118]["passes"]
                if fault == "missing": steps.pop()
                if fault == "wrongStep": steps[1]["spacing"] = 4
                if fault == "wrongControl": steps[0]["control"] += 256
                if fault == "zero": steps[0]["end"] = steps[0]["begin"]
                if fault == "overlap": steps[1]["begin"] = steps[0]["end"]-1
                if fault == "reverse": steps[2]["end"] = steps[2]["begin"]-1
                if fault == "extra": rows[134]["passes"] = [steps[0]]
                if fault == "late": del rows[121]
                with self.assertRaises(ValueError):
                    host._summary(*values)

    def test_build_inputs(self):
        with patch.object(host.parent,"build_host") as builder:
            host.main("no-build")
        args = builder.call_args.kwargs
        self.assertEqual(args["unit_suffix"],"recovery-timing")
        self.assertEqual(args["replacements"],host.UNITS)
        self.assertEqual(len(host.UNITS),5)
        self.assertTrue(all(p.is_file() for p in host.SOURCES))
        self.assertNotIn(host.HERE/"HistoryCapture.h",host.SOURCES)
        self.assertNotIn(host.HERE.parent/"Capture.h",host.SOURCES)
        for unit in host.UNITS:
            path = host.ROOT/unit[0]
            source = path.read_text("utf-8-sig")
            changed = transformed(unit)
            self.assertNotEqual(source, changed)
            self.assertNotIn("RecoveryStudy::", changed)
            for bad in ("",source+source):
                with self.assertRaises(ValueError):
                    host.transform(path,bad)

    def test_timestamp_scope_and_shutdown(self):
        text = (host.HERE/"RecoveryTiming.h").read_text("utf-8-sig")
        markers = ["cmd.TryResetQueries(", "cmd.TryWriteTimestamp(pool, query)",
                   "cmd.Dispatch(", "cmd.TryWriteTimestamp(pool, query+1)", "cmd.TryResolveQueries("]
        self.assertEqual([text.index(k) for k in markers], sorted(text.index(k) for k in markers))
        self.assertEqual(text.count("cmd.Dispatch("), 1)
        self.assertEqual(text.count("->Map()"), 1)
        for token in ("CopyBuffer(", "WaitIdle(", "CaptureBytes(", "std::fflush", "retrace.bin", "recovery.bin"):
            self.assertNotIn(token, text)
        for token in ("token.count != 1","GPUQueueDomain::Graphics","row->frame != id.previousFrame",
                      "row->view != id.view","row->registered","started != mask","ended != mask","coat != 3",
                      "row->retired","tracker.Query(point)","ObserveExecution(row)",host.TIMESTAMPS):
            self.assertIn(token, text)
        self.assertLess(text.index("tracker.Query(point)"), text.index("->Map()"))
        self.assertLess(text.index("->Unmap()"), text.index('Write("recovery-timing.json"'))
        source = transformed(host.TRANSPORT)
        self.assertEqual(source.count("d.timing->Dispatch("),1)
        self.assertIn("IrradianceRecovery::Steps(age), timed)", source)
        self.assertIn("input, output, error, steps);", source)
        owner = transformed(host.timing.OWNER)
        markers = ["RecoveryTiming::Configure(", "config.graphicsOnlyForPassDiagnostics ||",
                   "m_context->DrainForShutdown()", "m_coatTiming->Finish(", "m_sceneRenderer->Shutdown(bypassCompletion)"]
        self.assertEqual([owner.index(k) for k in markers], sorted(owner.index(k) for k in markers))
        self.assertIn("EnableIrradianceRecovery(true)",transformed(host.parent.COMPOSITION))


if __name__ == "__main__":
    unittest.main()
