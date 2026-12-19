"""Exercise the showcase pairing boundary with generated CPU and GPU traces."""

from contextlib import redirect_stderr, redirect_stdout
import io
import json
from pathlib import Path
import sys
import tempfile
import unittest


HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE.parents[1] / "Samples/RenderVerseSamples/Tools"))
from test_showcase_gpu import report as gpu_report
import diagnose_showcase as tool


def encode(value):
    return json.dumps(value, ensure_ascii=False, separators=(",", ":")).encode()


def cpu_series(run_id):
    rows = []
    for index in range(300):
        source = 501 + index
        events = [dict(name=name, scope=scope, ns=ns, create={}) for name, scope, ns in (
            ("RenderAcceptedFrame", "phase", 8_000_000), ("BuildRenderGraph", "phase", 4_000_000),
            ("GBuffer.Direct.Bindings", "phase", 1_000_000), ("GBufferPass", "record", 2_000_000))]
        rows.append(dict(tick=61 + index, sourceFrameSequence=source, presentIntervalNs=22_000_000,
                         cpuNs={**dict.fromkeys(tool.CPU_PHASES, 100), "accepted": 9_000_000,
                                "graphBuild": 4_500_000, "graphRecord": 2_500_000},
                         hostNs=dict(engineTick=1_000_000, extractionWithinTick=500_000,
                                     sampleUpdate=100_000, frameWait=20_000_000, toMeasurement=22_000_000),
                         gpu=dict(timestampFrequency=1000, timestampValidBits=64, completionValue=source,
                                  elapsedTimestampTicks=12, terminalCriticalPathMs=12,
                                  startTimestamp=source * 30, endTimestamp=source * 30 + 12),
                         graphSetup=dict(sequence=source, events=events),
                         submission=dict(selectedTier="Direct", executedTier="Direct", tierFallbackReason="None",
                                         directOpaqueDraws=4, indirectOpaqueBatches=0, indirectSourcePackets=0),
                         work=dict(visibleObjects=5, opaqueDraws=4, directionalShadowDraws=3,
                                   localShadowDraws=0, gpuSceneAllocationBytes=4096, gpuSceneUploadBytes=0)))
    return dict(schema="RVX.SampleBenchmarkFrameSeries", schemaVersion=1, runId=run_id,
                sample="bistro-showcase", view="hero", showcaseProfile="realtime", renderPath="direct",
                warmupFrames=60, requestedMeasuredFrames=300, cpuSampleCount=300, gpuSampleCount=300,
                presentIntervalClock="render-steady-clock-present-return", surfaceGeneration=1, rows=rows)


LABEL = "bistro-showcase-pair-1-dx12"


def write_run(root, cpu):
    folder = root / LABEL
    folder.mkdir(parents=True)
    run_id = root.name + "-" + LABEL
    camera = dict(view="hero", mode="static", showcaseTour=False)
    ticks = [61, 360] if cpu else [85, 384]
    run = dict(scene="bistro-showcase", backend="dx12", pipeline="deferred", renderPath="direct",
               camera=camera, measuredTickRange=ticks, artifacts=LABEL, pair=1, runId=run_id,
               executedTier="Direct", device="test|1")
    inventory = [dict(path="shader.rvxshader", sha256="1" * 64)]
    inventory_hash = tool.digest(encode(inventory))
    catalog = dict(root="assets", path="assets/catalog.json", sha256="2" * 64, manifestSha256="b" * 64)
    summary = dict(schema="RVX.ShowcasePerformance" if cpu else "RVX.ShowcaseGpuPassStudy",
                   schemaVersion=1, passed=True, errors=[], pairs=1, traceSetup=cpu,
                   sourceCommit="c" * 40, preset="win_x64_release", configuration="Release",
                   executableSha256="3" * 64, runId=root.name, showcaseProfile="realtime", motion=False,
                   view="hero", renderPath="direct", pipeline="deferred", backends=["dx12"],
                   extent=[2560, 1440], cameras={"bistro-showcase": camera}, deferredInstancing=False,
                   catalogs={"bistro-showcase": catalog}, shaderInventoryHashes={"dx12": inventory_hash},
                   shaderHashes={"dx12": inventory}, warmupFrames=60, measuredFrames=300, runs=[run])
    args = ["--sample", "bistro-showcase", "--backend", "dx12", "--pipeline", "deferred",
            "--showcase-profile", "realtime", "--render-path", "direct", "--quality", "high",
            "--view", "hero", "--width", "2560", "--height", "1440", "--no-validation",
            "--cooked-shader-root", "shaders"]
    args += (["--frames", "300", "--benchmark-frame-series", "frames.json"] if cpu else
             ["--frames", "24", "--capture-tick", "24", "--showcase-gpu-pass-report", "gpu-passes.json"])
    launch = dict(scene=run["scene"], camera=camera, backend="dx12", pipeline="deferred",
                  showcaseProfile="realtime", renderPath="direct", timedOut=False, exitCode=0,
                  traceSetup=cpu, measuredTickRange=ticks, arguments=args, shaderRoot="shaders",
                  executableSha256=summary["executableSha256"], shaderInventorySha256=inventory_hash,
                  catalogSha256=catalog["sha256"], manifestSha256=catalog["manifestSha256"],
                  environment=dict(RVX_SHOWCASE_SETUP_TIMING=str(int(cpu)), RVX_VALIDATION_RUN_ID=run_id,
                                   RVX_VALIDATION_PRESET=summary["preset"], RVX_VALIDATION_SOURCE_COMMIT="c" * 40))
    sample = dict(schemaId="RVX.SampleReport", sampleName=run["scene"], validationRunId=run_id,
                  requestedBackend="dx12", backend="dx12", requestedRenderPath="direct", actualRenderPath="direct",
                  width=2560, height=1440, quality="high", showcaseProfile="realtime", catalogPath=catalog["path"],
                  readiness={"ready": True}, assessment={"pass": True}, fallbackReasons=[],
                  presentedFrameSequence=800 if cpu else 1199,
                  runtimeComposition=dict(runtimeOnlyComposition=True, qualifiedCookedShaderProvider=True,
                                          cookedResourcePolicy=True, sourceShaderFallbackEnabled=False,
                                          cookedShaderRoot="shaders", cookedResourceRoot="assets"),
                  renderDiagnostics=dict(opaqueExecutionCompleted=True, renderPolicySelectedTier="Direct",
                                         renderPolicyExecutedTier="Direct", renderPolicyTierFallbackReason="None",
                                         gpuDrivenOpaqueDirectDrawCount=4, gpuDrivenOpaqueIndirectBatchCount=0,
                                         gpuDrivenOpaqueSubmittedSourcePacketCount=0))
    sample["pass"] = True

    def write(name, value, key):
        data = encode(value)
        (folder / name).write_bytes(data)
        run[key] = tool.digest(data)

    write("sample.json", sample, "reportSha256")
    write("launch.json", launch, "launchSha256")
    if cpu:
        summary["measuredTickRange"] = ticks
        fp = dict(sampleId=run["scene"], backend="dx12", device=run["device"],
                  renderConfiguration="deferred|direct|high|2560x1440|validation=off|view=hero|"
                                      "fixed-time=1/60|deterministic-seed=2612|assessment-profile=benchmark|"
                                      "sample-manifest-sha256=" + "b" * 64)
        assessment = dict(schema="RVX.FrameworkAssessmentReport", schemaVersion=2,
                          metadata={"fingerprint": fp}, blocked=False)
        write("assessment.json", assessment, "assessmentSha256")
        write("frames.json", cpu_series(run_id), "frameSeriesSha256")
    else:
        summary.update(diagnosticOnly=True, queueMode="GraphicsOnly")
        report = gpu_report()
        report["runId"] = run_id
        write("gpu-passes.json", report, "passReportSha256")
        write("gpu-summary.json", tool.gpu.summarize(encode(report)), "passSummarySha256")
    (root / "summary.json").write_bytes(encode(summary))


class DiagnosisTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.cpu, self.gpu = Path(temp.name) / "cpu", Path(temp.name) / "gpu"
        write_run(self.cpu, True)
        write_run(self.gpu, False)

    def test_different_windows_and_nested_costs_stay_separate(self):
        result = tool.diagnose(self.cpu, self.gpu)
        self.assertTrue(result["diagnosticOnly"])
        self.assertEqual(result["cpu"]["measuredTickRange"], [61, 360])
        self.assertEqual(result["gpu"]["measuredTickRange"], [85, 384])
        self.assertEqual(result["cpu"]["renderThread"]["graphBuild"]["meanMs"], 4.5)
        self.assertEqual(result["cpu"]["mainThread"]["frameWait"]["p95Ms"], 20)
        self.assertEqual(result["gpu"]["terminal"]["meanMs"], 21)
        self.assertEqual(result["gpu"]["perFrameTotalsByName"][0]["p95Ms"], 9)
        self.assertEqual(result["cpu"]["work"]["visibleObjects"]["samples"], 300)
        self.assertIn("GBuffer.Direct.Bindings", [item["name"] for item in result["checks"]])
        self.assertIn("Shadow", [item["name"] for item in result["checks"]])
        self.assertNotIn("fps", json.dumps(result).lower())

    def test_motion_is_explicit_and_requires_per_tick_proof(self):
        root = self.cpu
        summary = json.loads((root / "summary.json").read_bytes())
        run = summary["runs"][0]
        summary.update(motion=True, prepareAhead=True)
        camera = dict(view="hero", mode="showcase-tour", showcaseTour=True)
        summary["cameras"]["bistro-showcase"] = run["camera"] = camera

        def store(name, value, key):
            path = root / LABEL / name
            path.write_bytes(encode(value))
            run[key] = tool.digest(path.read_bytes())
            (root / "summary.json").write_bytes(encode(summary))

        launch = json.loads((root / LABEL / "launch.json").read_bytes())
        launch["environment"]["RVX_SHOWCASE_PREPARE_AHEAD"] = "1"
        launch["arguments"].append("--showcase-tour")
        launch["camera"] = camera
        store("launch.json", launch, "launchSha256")
        sample = json.loads((root / LABEL / "sample.json").read_bytes())
        sample["showcaseTour"] = True
        store("sample.json", sample, "reportSha256")
        with self.assertRaises(ValueError):
            tool.study(root, True)
        with self.assertRaisesRegex(ValueError, "preparation mode"):
            tool.study(root, True, motion=True)
        series = json.loads((root / LABEL / "frames.json").read_bytes())
        for row in series["rows"]:
            row["preparedAhead"] = True
        store("frames.json", series, "frameSeriesSha256")
        identity = tool.study(root, True, motion=True)[0]
        self.assertEqual(len(identity["motionWorkSha256"]), 64)
        series["rows"][70]["work"]["visibleObjects"] += 1
        store("frames.json", series, "frameSeriesSha256")
        updated = tool.study(root, True, motion=True)[0]
        self.assertNotEqual(identity["motionWorkSha256"], updated["motionWorkSha256"])
        series["rows"][70]["preparedAhead"] = False
        store("frames.json", series, "frameSeriesSha256")
        with self.assertRaisesRegex(ValueError, "preparation mode"):
            tool.study(root, True, motion=True)

    def test_file_tampering_is_rejected(self):
        for root, name in ((self.cpu, "frames.json"), (self.cpu, "assessment.json"),
                           (self.gpu, "gpu-passes.json"), (self.gpu, "gpu-summary.json"),
                           (self.gpu, "launch.json"), (self.cpu, "sample.json")):
            path = root / LABEL / name
            original = path.read_bytes()
            try:
                path.write_bytes(original + b" ")
                with self.subTest(name=name), self.assertRaisesRegex(ValueError, "SHA-256"):
                    tool.diagnose(self.cpu, self.gpu)
            finally:
                path.write_bytes(original)

    def test_rehashed_different_executable_is_not_a_match(self):
        root = self.gpu
        path = root / LABEL / "launch.json"
        summary = json.loads((root / "summary.json").read_bytes())
        launch = json.loads(path.read_bytes())
        launch["executableSha256"] = summary["executableSha256"] = "e" * 64
        path.write_bytes(encode(launch))
        summary["runs"][0]["launchSha256"] = tool.digest(path.read_bytes())
        (root / "summary.json").write_bytes(encode(summary))
        with self.assertRaisesRegex(ValueError, "executableSha256"):
            tool.diagnose(self.cpu, self.gpu)

    def test_rehashed_frame_fallback_rejected(self):
        path = self.cpu / LABEL / "frames.json"
        series = json.loads(path.read_bytes())
        series["rows"][3]["submission"]["tierFallbackReason"] = "Rejected"
        path.write_bytes(encode(series))
        summary = json.loads((self.cpu / "summary.json").read_bytes())
        summary["runs"][0]["frameSeriesSha256"] = tool.digest(path.read_bytes())
        (self.cpu / "summary.json").write_bytes(encode(summary))
        with self.assertRaisesRegex(ValueError, "fallback"):
            tool.diagnose(self.cpu, self.gpu)

    def test_bad_identity_and_multiple_runs(self):
        path = self.cpu / "summary.json"
        for field, value in (("view", "street"), ("pairs", 2), ("passed", False),
                             ("shaderInventoryHashes", {"dx12": "0" * 64})):
            summary = json.loads(path.read_bytes())
            original = path.read_bytes()
            try:
                summary[field] = value
                path.write_bytes(encode(summary))
                with self.subTest(field=field), self.assertRaises(ValueError):
                    tool.diagnose(self.cpu, self.gpu)
            finally:
                path.write_bytes(original)

    def test_cli_exclusive_output(self):
        output = self.cpu.parent / "diagnosis.json"
        args = ["--cpu", str(self.cpu), "--gpu", str(self.gpu), "--output", str(output)]
        with redirect_stdout(io.StringIO()) as console, redirect_stderr(io.StringIO()):
            tool.main(args)
            self.assertIn("GraphicsOnly", console.getvalue())
            data = output.read_bytes()
            with self.assertRaises(SystemExit):
                tool.main(args)
            self.assertEqual(data, output.read_bytes())


if __name__ == "__main__":
    unittest.main()
