"""Synthetic reports for the independent Graphics-only GPU pass summary."""

from contextlib import redirect_stderr
import hashlib
import io
import json
from pathlib import Path
import sys
import tempfile
import unittest


sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "Samples/RenderVerseSamples/Tools"))
import summarize_showcase_gpu as gpu


def report():
    names = ("Shadow", "树冠", "Shadow")
    schema = 0xcbf29ce484222325
    for byte in b"\xff".join(s.encode() for s in ("3", "0", names[0], "1", names[1], "2", names[2], "")):
        schema = ((schema ^ byte) * 0x100000001b3) % (2 ** 64)
    frames = []
    for i in range(300):
        # Keep timestamps above the range of exactly representable doubles.
        start = 2 ** 60 + i * 32
        first = 0 if i < 150 else 8
        passes = []
        cursor = start + 2
        for j, ticks in enumerate((first, 6, 9 - first)):
            passes.append(dict(executionIndex=j, passName=names[j], startTimestamp=cursor,
                               endTimestamp=cursor + ticks, elapsedTimestampTicks=ticks, durationMs=ticks))
            cursor += ticks + 1
        frames.append(dict(sampleIndex=i, sourceFrameSequence=i + 900, submittedFrame=i + 61,
                           completedFrame=i + 61, completionValue=1800 + 2 * i,
                           timestampFrequency=1000, timestampValidBits=64, receiptSha256=f"{i+1:064x}",
                           selectedTier="Direct", executedTier="Direct", tierFallbackReason="None",
                           directOpaqueDraws=4, indirectOpaqueBatches=0, indirectSourcePackets=0,
                           visibleObjects=5, directionalShadowDraws=3, localShadowDraws=0,
                           terminalStart=start, terminalEnd=start + 21, terminalMs=21,
                           graphStart=start + 2, graphEnd=start + 19, graphMs=17, passes=passes))
    return dict(schema="RVX.ShowcaseGpuPassReport", schemaVersion=1, diagnosticOnly=True,
                queueMode="GraphicsOnly", runId="trace", sample="bistro-showcase", view="hero",
                backend="dx12", adapterName="test", driverVersion="1", osBuild="test",
                capabilityHash="a" * 64, manifestSha256="b" * 64, sourceCommit="c" * 40,
                preset="win_x64_release", quality="high", pipeline="deferred", showcaseProfile="realtime",
                renderPath="direct", width=2560, height=1440, seed=2612, fixedNumerator=1,
                fixedDenominator=60, startTick=24, warmupFrames=60, measuredFrames=300,
                passSchemaHash=schema, frames=frames)


def encoded(data):
    return json.dumps(data, ensure_ascii=False).encode("utf-8")


def incident_report(flags=3, build=True):
    data = report()
    data.update(sceneGI="diffuse", sceneGISamples=1, sceneGISamplingFlags=flags)
    names = ["DiffuseGICounterClear", "Unrelated", "RayTracedDiffuseGI", "DiffuseGISpatial1",
             "DiffuseGISpatial2", "DiffuseGITemporalResolve", "DiffuseGIReplacement",
             "Unrelated", "DiffuseGIDiagnosticReadback"]
    if flags & 2:
        names.insert(0, "DiffuseGIProbeSelection")  # independent of clear
    if flags & 64:
        names.insert(1, "DiffuseGIProbePlan8")
        names.insert(names.index("DiffuseGISpatial1"), "DiffuseGIProbeGather8")
    if build:
        names.insert(1, "RayTracingSceneBuild")
    data["passSchemaHash"] = gpu.schema_hash(names)
    for i, frame in enumerate(data["frames"]):
        start = 2**60 + i*128
        cursor = start+1
        passes = []
        # The spatial passes peak in different frames. Their sum is always 5 ticks.
        times = {"DiffuseGISpatial1": 1 if i%2 else 4, "DiffuseGISpatial2": 4 if i%2 else 1,
                 "DiffuseGIProbePlan8": 2 if i%2 else 7, "DiffuseGIProbeGather8": 8 if i%2 else 3,
                 "DiffuseGIProbeSelection": 0, "RayTracingSceneBuild": 9, "RayTracedDiffuseGI": 6,
                 "Unrelated": 3}
        for index, name in enumerate(names):
            ticks = times.get(name, 1)
            passes.append(dict(passName=name, executionIndex=index, startTimestamp=cursor, endTimestamp=cursor+ticks,
                               elapsedTimestampTicks=ticks, durationMs=ticks))
            cursor += ticks+1
        frame.update(terminalStart=start, terminalEnd=cursor, terminalMs=cursor-start,
                     graphStart=start+1, graphEnd=cursor-1, graphMs=cursor-start-2, passes=passes,
                     sceneGIExecuted=True, surfaceGeneration=1, sceneRevision=7, configurationRevision=3)
    return data


def incident_launch(path, flags, surface_mode=None, radiance_mode=None, adaptive_mode=None):
    options = ["--scene-gi-mask", "alpha"] if flags & 1 else []
    if flags & 2:
        options.append("--scene-gi-probes")
    if flags & 16:
        options.extend(("--scene-gi-screen", "trace"))
    if flags & 64:
        options.append("--scene-gi-gather")
    if surface_mode:
        options.extend(("--scene-gi-surface", surface_mode))
    if radiance_mode:
        options.extend(("--scene-gi-radiance", radiance_mode))
    if adaptive_mode:
        options.extend(("--scene-gi-adaptive", adaptive_mode))
    args = ["--sample","bistro-showcase","--backend","dx12","--pipeline","deferred",
            "--showcase-profile","realtime","--quality","high","--render-path","direct",
            "--width","2560","--height","1440","--view","hero","--cooked-shader-root","shaders",
            "--smoke","--no-validation","--wait-ready","--report",str(path.with_name("sample.json")),
            "--ready-timeout-ms","600000","--ready-max-frames","2400","--capture-tick","24","--frames","24",
            "--showcase-gpu-pass-report",str(path),"--scene-gi","diffuse","--scene-gi-samples","1",
            *options,"--borderless-window"]
    env = dict(RVX_VALIDATION_RUN_ID="trace",RVX_VALIDATION_SOURCE_COMMIT="c"*40,
               RVX_VALIDATION_PRESET="win_x64_release",RVX_SHOWCASE_PREPARE_AHEAD="0",
               RVX_SHOWCASE_SETUP_TIMING="0",RVX_SHOWCASE_WORKER_OBSERVATION="")
    launch = dict(sceneGI="diffuse",sceneGISamples=1,exitCode=0,timedOut=False,traceSetup=False,
                  scene="bistro-showcase",backend="dx12",pipeline="deferred",showcaseProfile="realtime",
                  renderPath="direct",manifestSha256="B"*64,shaderRoot="shaders",measuredTickRange=[85,384],
                  camera=dict(view="hero",mode="static",showcaseTour=False),environment=env,arguments=args)
    if flags:
        launch["sceneGISamplingFlags"] = flags
    if surface_mode:
        launch["sceneGISurfaceMode"] = surface_mode
    if radiance_mode:
        launch["sceneGIRadianceMode"] = radiance_mode
    if adaptive_mode:
        launch["sceneGIAdaptiveMode"] = adaptive_mode
    return launch


class ShowcaseGpuTests(unittest.TestCase):
    def test_sampled_totals_are_per_frame_and_exclude_build_and_gaps(self):
        for flags in (0, 1, 2, 3, 16, 17, 18, 19):
            data = incident_report(flags,build=bool(flags & 1))
            summary = gpu.summarize(encoded(data))
            phases = summary["sceneGITimings"]
            self.assertEqual(summary["sceneGISamplingFlags"],flags)
            self.assertEqual(phases["trace"]["meanMs"],6)
            self.assertEqual(phases["spatial"]["executionsPerFrame"],2)
            self.assertEqual(phases["spatial"]["p95Ms"],5)
            self.assertEqual(phases["total"]["p95Ms"],15)
            self.assertNotIn("gather", phases)
            self.assertEqual(phases["terminal"]["meanMs"],summary["terminal"]["meanMs"])
            self.assertEqual(phases["selection"]["measured"],bool(flags & 2))
            self.assertEqual(phases["selection"]["meanMs"],0 if flags & 2 else None)
            self.assertEqual(phases["selection"]["zeroTickFrames"],300 if flags & 2 else None)
            self.assertEqual(phases["rtBuild"]["p50Ms"],9 if flags & 1 else None)
            path = Path("gpu-passes.json")
            gpu.validate_scene_gi_launch(summary,incident_launch(path,flags),path)

    def test_screen_timing_requires_trace_without_audits(self):
        data = incident_report(19)
        summary = gpu.summarize(encoded(data))
        path = Path("gpu-passes.json")
        launch = incident_launch(path, 19)
        args = launch["arguments"]
        for flags in (16.0, 20, 24, 29, 32, 35, 48, 49, 50, 51, 52, 63, 64.0, 66, 68, 80, 112, 2**32):
            with self.subTest(flags=flags), self.assertRaises(ValueError):
                gpu.header(dict(data, sceneGISamplingFlags=flags))
        for bad in (args[:-3], args+["--scene-gi-screen", "trace"], args+["--scene-gi-mask-audit"],
                    ["compare" if a == "alpha" else a for a in args],
                    ["verify" if a == "trace" else a for a in args],
                    args[:-4]+args[-3:-1]+["--scene-gi-probes", "--borderless-window"]):
            with self.subTest(arguments=bad), self.assertRaises(ValueError):
                gpu.validate_scene_gi_launch(summary, dict(launch, arguments=bad), path)
        with self.assertRaises(ValueError):
            gpu.validate_scene_gi_launch(summary, dict(launch, sceneGISamplingFlags=3), path)
        with self.assertRaises(ValueError):
            gpu.validate_scene_gi_launch(dict(summary, sceneGISamplingFlags=3),
                                         dict(launch, sceneGISamplingFlags=3), path)

    def test_gather_plan_and_resolve_are_separately_timed_and_totaled_per_frame(self):
        path = Path("gpu-passes.json")
        for flags in (64, 65):
            summary = gpu.summarize(encoded(incident_report(flags, build=flags == 65)))
            self.assertEqual(summary["sceneGISamplingFlags"], flags)
            gpu.validate_scene_gi_launch(summary, incident_launch(path, flags), path)
            phases = summary["sceneGITimings"]
            for key, peak, mean in (("selection", 7, 4.5), ("gather", 8, 5.5)):
                self.assertTrue(phases[key]["measured"])
                self.assertEqual(phases[key]["executionsPerFrame"], 1)
                self.assertEqual(phases[key]["p95Ms"], peak)
                self.assertEqual(phases[key]["meanMs"], mean)
            self.assertEqual(phases["total"]["executionsPerFrame"], 9)
            self.assertEqual(phases["total"]["p95Ms"], 25)
        launch = incident_launch(path, 65)
        args = launch["arguments"]
        for bad in (args[:-2], args+["--scene-gi-gather"], args+["--scene-gi-probes"],
                    args+["--scene-gi-mask-audit"], args+["--scene-gi-screen", "trace"],
                    ["compare" if a == "alpha" else a for a in args],
                    args[:-4]+["--scene-gi-gather", "--scene-gi-mask", "alpha", "--borderless-window"]):
            with self.subTest(arguments=bad), self.assertRaises(ValueError):
                gpu.validate_scene_gi_launch(summary, dict(launch, arguments=bad), path)

    def test_surface_profiles_preserve_gather_timings_and_bind_requested_mode(self):
        path = Path("gpu-passes.json")
        data = incident_report(193)
        for flags in (192, 193):
            for mode in ("source", "fill", "verify", "reuse"):
                with self.subTest(flags=flags, mode=mode):
                    raw = dict(data, sceneGISamplingFlags=flags, sceneGISurfaceMode=mode)
                    summary = gpu.summarize(encoded(raw))
                    self.assertEqual(summary["sceneGISurfaceMode"], mode)
                    self.assertEqual(summary["sceneGITimings"]["total"]["executionsPerFrame"], 9)
                    self.assertEqual(summary["sceneGITimings"]["gather"]["meanMs"], 5.5)
                    gpu.validate_scene_gi_launch(summary, incident_launch(path, flags, mode), path)
        with self.assertRaises(ValueError):
            gpu.header(data)
        for flags in (0, 1, 3, 16, 19, 64, 65, 128, 129, 191, 194, 208):
            with self.subTest(flags=flags), self.assertRaises(ValueError):
                gpu.header(dict(data, sceneGISamplingFlags=flags, sceneGISurfaceMode="reuse"))
        for mode in (None, False, 3, "disabled", "Verify", "trace"):
            with self.subTest(mode=mode), self.assertRaises(ValueError):
                gpu.header(dict(data, sceneGISurfaceMode=mode))
        with self.assertRaises(ValueError):
            gpu.header(dict(data, sceneGISurfaceMode="verify", queueMode="Normal"))
        with self.assertRaises(ValueError):
            gpu.validate_scene_gi_launch(dict(summary, sceneGISurfaceMode="verify", diagnosticOnly=False),
                                         incident_launch(path, 193, "verify"), path)
        launch = incident_launch(path, 193, "reuse")
        args = launch["arguments"]
        for bad in (args[:-3], args+["--scene-gi-surface", "reuse"], args+["--scene-gi-screen", "trace"],
                    args[:-4]+["--scene-gi-surface", "reuse", "--scene-gi-gather", "--borderless-window"],
                    ["fill" if a == "reuse" else a for a in args]):
            with self.subTest(args=bad), self.assertRaises(ValueError):
                gpu.validate_scene_gi_launch(summary, dict(launch, arguments=bad), path)
        with self.assertRaises(ValueError):
            gpu.validate_scene_gi_launch(summary, dict(launch, sceneGISurfaceMode="fill"), path)
        del launch["sceneGISurfaceMode"]
        with self.assertRaises(ValueError):
            gpu.validate_scene_gi_launch(summary, launch, path)
        with self.assertRaises(ValueError):
            gpu.validate_scene_gi_launch(gpu.summarize(encoded(incident_report(65))),
                                         dict(incident_launch(path, 65), sceneGISurfaceMode=None), path)

    def test_radiance_profiles_require_full_flags_and_exclusive_mode(self):
        path = Path("gpu-passes.json")
        data = incident_report(321)
        for flags in (320, 321):
            for mode in ("source", "fill", "reuse", "verify"):
                with self.subTest(flags=flags, mode=mode):
                    raw = dict(data, sceneGISamplingFlags=flags, sceneGIRadianceMode=mode)
                    summary = gpu.summarize(encoded(raw))
                    self.assertEqual(summary["sceneGISamplingFlags"], flags)
                    self.assertEqual(summary["sceneGIRadianceMode"], mode)
                    self.assertNotIn("sceneGISurfaceMode", summary)
                    self.assertEqual(summary["sceneGITimings"]["total"]["executionsPerFrame"], 9)
                    gpu.validate_scene_gi_launch(summary, incident_launch(path, flags, radiance_mode=mode), path)
        for bad in (data, dict(data, sceneGISurfaceMode="verify"), dict(raw, sceneGISurfaceMode=None),
                    dict(raw, sceneGISurfaceMode="reuse"), dict(raw, queueMode="Normal"),
                    dict(raw, diagnosticOnly=False), dict(raw, sceneGIRadianceMode="Verify"),
                    dict(raw, sceneGIRadianceMode=3), dict(raw, sceneGIRadianceMode=None)):
            with self.assertRaises(ValueError):
                gpu.header(bad)
        for flags in (65, 193, 256, 257, 319, 321.0, 322, 337, 449):
            with self.subTest(flags=flags), self.assertRaises(ValueError):
                gpu.header(dict(raw, sceneGISamplingFlags=flags))
        launch = incident_launch(path, 321, radiance_mode="verify")
        args = launch["arguments"]
        for bad in (args[:-3], args+["--scene-gi-radiance", "verify"], args+["--scene-gi-surface", "verify"],
                    args[:-4]+["--scene-gi-radiance", "verify", "--scene-gi-gather", "--borderless-window"],
                    ["reuse" if a == "verify" else a for a in args]):
            with self.subTest(args=bad), self.assertRaises(ValueError):
                gpu.validate_scene_gi_launch(summary, dict(launch, arguments=bad), path)
        for changes in (dict(sceneGIRadianceMode="fill"), dict(sceneGISurfaceMode="verify"),
                        dict(sceneGISamplingFlags=65)):
            with self.assertRaises(ValueError):
                gpu.validate_scene_gi_launch(summary, dict(launch, **changes), path)
        with self.assertRaises(ValueError):
            gpu.validate_scene_gi_launch(dict(summary, diagnosticOnly=False), launch, path)

    def test_adaptive_profiles_bind_the_exclusive_mode_and_keep_all_nine_passes(self):
        path = Path("gpu-passes.json")
        data = incident_report(577)
        for flags in (576, 577):
            for mode in ("reuse", "observe"):
                with self.subTest(flags=flags, mode=mode):
                    raw = dict(data, sceneGISamplingFlags=flags, sceneGIAdaptiveMode=mode)
                    summary = gpu.summarize(encoded(raw))
                    self.assertEqual(summary["sceneGISamplingFlags"], flags)
                    self.assertEqual(summary["sceneGIAdaptiveMode"], mode)
                    self.assertNotIn("sceneGISurfaceMode", summary)
                    self.assertNotIn("sceneGIRadianceMode", summary)
                    self.assertEqual(summary["sceneGITimings"]["total"]["executionsPerFrame"], 9)
                    launch = incident_launch(path, flags, adaptive_mode=mode)
                    gpu.validate_scene_gi_launch(summary, launch, path)
        for bad in (data, dict(raw, sceneGIAdaptiveMode="verify"), dict(raw, sceneGIAdaptiveMode="Observe"),
                    dict(raw, sceneGIAdaptiveMode=True), dict(raw, sceneGIAdaptiveMode=None),
                    dict(raw, sceneGISurfaceMode=None), dict(raw, sceneGIRadianceMode="reuse"),
                    dict(raw, diagnosticOnly=False), dict(raw, queueMode="Normal")):
            with self.assertRaises(ValueError):
                gpu.header(bad)
        for flags in (65, 193, 321, 512, 513, 575, 577.0, 578, 593, 705, 833):
            with self.subTest(flags=flags), self.assertRaises(ValueError):
                gpu.header(dict(raw, sceneGISamplingFlags=flags))
        args = launch["arguments"]
        for bad in (args[:-3], args+["--scene-gi-adaptive", "observe"], args+["--scene-gi-screen", "trace"],
                    args+["--scene-gi-radiance", "reuse"], args+["--scene-gi-probes"], args+["--scene-gi-mask-audit"],
                    args[:-4]+["--scene-gi-adaptive", "observe", "--scene-gi-gather", "--borderless-window"],
                    ["reuse" if a == "observe" else a for a in args]):
            with self.subTest(args=bad), self.assertRaises(ValueError):
                gpu.validate_scene_gi_launch(summary, dict(launch, arguments=bad), path)
        for changes in (dict(sceneGIAdaptiveMode="reuse"), dict(sceneGISurfaceMode="reuse"),
                        dict(sceneGISamplingFlags=65)):
            with self.assertRaises(ValueError):
                gpu.validate_scene_gi_launch(summary, dict(launch, **changes), path)
        with self.assertRaises(ValueError):
            gpu.validate_scene_gi_launch(dict(summary, diagnosticOnly=False), launch, path)

    def test_gather_profile_requires_both_passes_and_their_dependencies(self):
        data = incident_report(64)
        names = [p["passName"] for p in data["frames"][0]["passes"]]
        for name in ("DiffuseGIProbePlan8", "DiffuseGIProbeGather8"):
            for bad in (names+[name], [p for p in names if p != name],
                        ["DiffuseGIProbeSelection" if p == name else p for p in names]):
                with self.subTest(passes=bad), self.assertRaises(ValueError):
                    gpu.validate_scene_gi_passes(bad, 64)
        for a, b in (("DiffuseGICounterClear", "DiffuseGIProbePlan8"), ("DiffuseGIProbePlan8", "RayTracedDiffuseGI"),
                     ("RayTracedDiffuseGI", "DiffuseGIProbeGather8"), ("DiffuseGIProbeGather8", "DiffuseGISpatial1")):
            bad = names.copy()
            bad[names.index(a)], bad[names.index(b)] = b, a
            with self.subTest(a=a, b=b), self.assertRaises(ValueError):
                gpu.validate_scene_gi_passes(bad, 65)
        for flags in (0, 1, 3, 16, 19):
            with self.assertRaises(ValueError):
                gpu.validate_scene_gi_passes(names, flags)
        for field in gpu.GI_FIELDS:
            del data[field]
        for frame in data["frames"]:
            del frame["sceneGIExecuted"]
        with self.assertRaisesRegex(ValueError, "Undeclared"):
            gpu.summarize(encoded(data))

    def test_profile_legacy_room_retains_original_summary(self):
        data = incident_report(0)
        data.update(sample="authored-living-room",showcaseProfile="cinematic")
        for field in gpu.GI_FIELDS:
            del data[field]
        for frame in data["frames"]:
            del frame["sceneGIExecuted"]
        summary = gpu.summarize(encoded(data))
        self.assertFalse(any(name.startswith("sceneGI") for name in summary))
        data["frames"][2]["sceneGIExecuted"] = False
        with self.assertRaises(ValueError):
            gpu.summarize(encoded(data))

    def test_rejects_invalid_scene_gi_identity_and_frame(self):
        data = incident_report()
        for field,value in (("sceneGI","lit"),("sceneGISamples",True),("sceneGISamples",2),
                            ("sceneGISamplingFlags",False),("sceneGISamplingFlags",4),("sceneGISamplingFlags",13),
                            ("sceneGISamplingFlags",-1),("showcaseProfile","cinematic"),("view","walkthrough"),
                            ("pipeline","forward-plus"),("renderPath","gpu-driven")):
            with self.subTest(field=field,value=value), self.assertRaises(ValueError):
                gpu.header(dict(data,**{field:value}))
        for field in gpu.GI_FIELDS:
            with self.subTest(field=field), self.assertRaises(ValueError):
                gpu.header({k:v for k,v in data.items() if k != field})
        for field, value in (("sceneGIExecuted",False),("sceneGIExecuted",1),("surfaceGeneration",0),
                             ("configurationRevision",-1),("sceneRevision",False),("sceneRevision",None)):
            frame = data["frames"][189]
            prior = frame[field]
            if value is None:
                del frame[field]
            else:
                frame[field] = value
            with self.subTest(field=field,value=value), self.assertRaises(ValueError):
                gpu.summarize(encoded(data))
            frame[field] = prior

    def test_middle_of_the_measured_window_cannot_switch_surfaces_or_configuration(self):
        for key in ("surfaceGeneration", "configurationRevision"):
            with self.subTest(key=key):
                data = incident_report()
                data["frames"][146][key] += 1
                with self.assertRaisesRegex(ValueError, key):
                    gpu.summarize(encoded(data))

    def test_only_real_gi_dependencies_constrain_pass_order(self):
        names = [p["passName"] for p in incident_report()["frames"][0]["passes"]]
        gpu.validate_scene_gi_passes(names,3)
        gpu.validate_scene_gi_passes(names[1:3]+names[:1]+names[3:],3)
        with self.assertRaises(ValueError):
            gpu.validate_scene_gi_passes(["RayTracingSceneBuild"] + names,3)
        for name in ("DiffuseGICounterClear","DiffuseGIProbeSelection","RayTracedDiffuseGI",
                     "DiffuseGISpatial1","DiffuseGISpatial2","DiffuseGITemporalResolve",
                     "DiffuseGIReplacement","DiffuseGIDiagnosticReadback"):
            for bad in ([p for p in names if p != name],names+[name]):
                with self.subTest(name=name), self.assertRaises(ValueError):
                    gpu.validate_scene_gi_passes(bad,3)
        for a,b in (("RayTracingSceneBuild","RayTracedDiffuseGI"),("DiffuseGICounterClear","RayTracedDiffuseGI"),
                    ("DiffuseGIProbeSelection","RayTracedDiffuseGI"),("DiffuseGISpatial1","DiffuseGISpatial2"),
                    ("DiffuseGIReplacement","DiffuseGIDiagnosticReadback")):
            bad = names.copy()
            bad[names.index(a)],bad[names.index(b)] = b,a
            with self.subTest(before=a,after=b),self.assertRaises(ValueError):
                gpu.validate_scene_gi_passes(bad,3)
        with self.assertRaises(ValueError):
            gpu.validate_scene_gi_passes(names,1)
        data = incident_report()
        for frame in data["frames"]:
            frame["passes"][0]["passName"] = "Unrelated"
        data["passSchemaHash"] = gpu.schema_hash([p["passName"] for p in data["frames"][0]["passes"]])
        with self.assertRaises(ValueError):
            gpu.summarize(encoded(data))

    def test_scene_gi_cli_checks_sibling_launch_and_rejects_spoofed_options(self):
        with tempfile.TemporaryDirectory() as tmp, redirect_stderr(io.StringIO()):
            source = Path(tmp).absolute() / "gpu-passes.json"
            output = source.with_name("gpu-summary.json")
            argv = [str(source),"--output",str(output)]
            source.write_bytes(encoded(incident_report()))
            with self.assertRaises(SystemExit):
                gpu.main(argv)
            launch = incident_launch(source,3)
            source.with_name("launch.json").write_bytes(encoded(launch))
            gpu.main(argv)
            summary = json.loads(output.read_bytes())
            for option in ("--scene-gi-mask-audit","--scene-gi-probes","--showcase-tour","--validation"):
                with self.subTest(option=option), self.assertRaises(ValueError):
                    gpu.validate_scene_gi_launch(summary,dict(launch,arguments=launch["arguments"]+[option]),source)
            for old,new in (("alpha","compare"),("diffuse","lit"),("1","2"),("hero","play")):
                bad = launch["arguments"].copy()
                bad[bad.index(old)] = new
                with self.subTest(old=old,new=new), self.assertRaises(ValueError):
                    gpu.validate_scene_gi_launch(summary,dict(launch,arguments=bad),source)
            for field,value in (("exitCode",True),("sceneGISamplingFlags",1),("timedOut",True),
                                ("sceneGI","lit"),("measuredTickRange",[84,383])):
                with self.subTest(field=field), self.assertRaises(ValueError):
                    gpu.validate_scene_gi_launch(summary,dict(launch,**{field:value}),source)
            full = incident_launch(source,0)
            with self.assertRaises(ValueError):
                gpu.validate_scene_gi_launch(dict(summary,sceneGISamplingFlags=0),dict(full,sceneGISamplingFlags=0),source)

    def test_individual_occurrences_and_per_frame_totals(self):
        raw = encoded(report())
        summary = gpu.summarize(raw)
        self.assertEqual(summary["schema"], "RVX.ShowcaseGpuPassSummary")
        self.assertIs(summary["diagnosticOnly"], True)
        self.assertEqual(summary["sourceSha256"], hashlib.sha256(raw).hexdigest())
        self.assertEqual(summary["firstSourceFrameSequence"], 900)
        self.assertEqual(summary["lastSourceFrameSequence"], 1199)
        self.assertEqual(summary["terminal"]["meanMs"], 21)
        self.assertEqual(summary["graph"]["meanMs"], 17)
        self.assertEqual([p["executionIndex"] for p in summary["passes"]], [1, 2, 0])
        self.assertEqual([p["meanMs"] for p in summary["passes"]], [6, 5, 4])
        self.assertEqual([p["p95Ms"] for p in summary["passes"]], [6, 9, 8])
        self.assertEqual(summary["passes"][2]["p50Ms"], 4)
        self.assertEqual(summary["perFrameTotalsByName"][0],
                         dict(passName="Shadow", executionsPerFrame=2, meanMs=9, p50Ms=9, p95Ms=9))

    def test_gpu_driven_requires_stable_tier(self):
        data = report()
        data.update(renderPath="gpu-driven", backend="vulkan", pipeline="forward-plus")
        for frame in data["frames"]:
            frame.update(selectedTier="GPUResidentScene", executedTier="GPUResidentScene",
                         directOpaqueDraws=0, indirectOpaqueBatches=2, indirectSourcePackets=9)
        self.assertEqual(gpu.summarize(encoded(data))["executedTier"], "GPUResidentScene")
        data["frames"][17].update(selectedTier="IndirectGrouped", executedTier="IndirectGrouped")
        with self.assertRaises(ValueError):
            gpu.summarize(encoded(data))

    def test_rejects_missing_fields_and_untrusted_metadata(self):
        for key, value in (("schemaVersion", True), ("queueMode", "MultiQueue"),
                           ("diagnosticOnly", 1), ("measuredFrames", 299), ("warmupFrames", 0),
                           ("capabilityHash", "x" * 64), ("manifestSha256", ""), ("sourceCommit", "main"),
                           ("adapterName", None), ("passSchemaHash", 1), ("fixedDenominator", 0),
                           ("view", " "), ("renderPath", "auto"), ("quality", "medium")):
            with self.subTest(key=key), self.assertRaises(ValueError):
                data = report()
                if value is None:
                    del data[key]
                else:
                    data[key] = value
                gpu.summarize(encoded(data))
        data = report()
        data["frames"].pop()
        with self.assertRaises(ValueError):
            gpu.summarize(encoded(data))
        with self.assertRaises(ValueError):
            gpu.summarize(b'{"queueMode":"MultiQueue",' + encoded(report())[1:])

    def test_rejects_misaligned_frames_and_timestamps(self):
        for key, value in (("sourceFrameSequence", 900), ("submittedFrame", 61),
                           ("completedFrame", 63), ("sampleIndex", 0), ("completionValue", 1800),
                           ("timestampFrequency", 0), ("timestampValidBits", 32),
                           ("receiptSha256", f"{1:064x}"), ("receiptSha256", "0" * 64),
                           ("selectedTier", "IndirectGrouped"), ("tierFallbackReason", "Failure"),
                           ("indirectSourcePackets", 1), ("visibleObjects", True),
                           ("localShadowDraws", -1), ("directionalShadowDraws", 2 ** 32),
                           ("terminalMs", float("nan")), ("graphMs", 16), ("passes", [])):
            with self.subTest(key=key, value=value), self.assertRaises(ValueError):
                data = report()
                data["frames"][1][key] = value
                gpu.summarize(encoded(data))
        for key, value in (("executionIndex", 2), ("passName", "Changed"), ("durationMs", 7),
                           ("elapsedTimestampTicks", 5), ("endTimestamp", 0)):
            with self.subTest(key=key), self.assertRaises(ValueError):
                data = report()
                data["frames"][1]["passes"][1][key] = value
                gpu.summarize(encoded(data))
        for kind in ("overlap", "outside", "graph", "clock", "zero"):
            with self.subTest(kind=kind), self.assertRaises(ValueError):
                data = report()
                frame = data["frames"][1]
                start = frame["terminalStart"]
                if kind == "overlap":
                    frame["passes"][2].update(startTimestamp=start + 7, elapsedTimestampTicks=12,
                                              durationMs=12)
                elif kind == "outside":
                    frame.update(terminalEnd=start + 18, terminalMs=18)
                elif kind == "graph":
                    frame.update(graphStart=start + 1, graphMs=18)
                elif kind == "clock":
                    frame.update(terminalStart=start - 16, terminalMs=37)
                else:
                    frame["passes"][0].update(startTimestamp=0, endTimestamp=0)
                gpu.summarize(encoded(data))

    def test_cli_writes_only_new_files_after_validation(self):
        with tempfile.TemporaryDirectory() as temp, redirect_stderr(io.StringIO()):
            source = Path(temp) / "gpu-passes.json"
            output = Path(temp) / "summary.json"
            args = [str(source), "--output", str(output)]
            source.write_bytes(b"{}")
            with self.assertRaises(SystemExit):
                gpu.main(args)
            self.assertFalse(output.exists())
            source.write_bytes(encoded(report()))
            gpu.main(args)
            self.assertEqual(json.loads(output.read_bytes())["queueMode"], "GraphicsOnly")
            output.write_bytes(b"preserve")
            with self.assertRaises(SystemExit):
                gpu.main(args)
            self.assertEqual(output.read_bytes(), b"preserve")


if __name__ == "__main__":
    unittest.main()
