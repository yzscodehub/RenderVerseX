"""Check gallery input provenance without running a graphics device."""
import hashlib
import importlib.util
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

SOURCE = Path(__file__).resolve().parents[2] / "Samples/RenderVerseSamples/Tools/stage_showcase_previews.py"
SPEC = importlib.util.spec_from_file_location("previews", SOURCE)
previews = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(previews)


class ShowcasePreviewTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name).resolve()
        self.stem = "bistro-showcase-deferred"
        self.scene = "bistro-showcase"
        run = f"{self.root.name}-{self.stem}"
        self.launch = dict(runId=run, exitCode=0, executableSha256="A"*64,
                           arguments=["--sample", self.scene, "--cooked-shader-root", "Shaders/DX12"])
        self.result = dict(runId=run, scene=self.scene, pipeline="deferred", catalogSha256="b"*64)
        self.study = dict(schema="RVX.RealSceneStudy", schemaVersion=1, runId=self.root.name,
                          view="hero", showcaseProfile="cinematic", probe="none", backend="dx12",
                          executableSha256="a"*64, cookedShaderRoot="Shaders/DX12",
                          width=2560, height=1440, captureTick=24, results=[self.result])
        self.native = dict(schema="RVX.DX12DebugQueue", schemaVersion=1, debugLayerEnabled=True,
                           available=True, passed=True, warningCount=0, errorCount=0, readComplete=True)
        self.execution = dict(resolvedRecipe="deferred", backend="dx12", executionSucceeded=True,
                              presented=True, succeeded=True, viewIdentity=dict(role="main", subViewIndex=0),
                              frameIdentity=dict(frameSequence=110))
        self.report = dict(sampleName=self.scene, validationRunId=run, fallbackReasons=[], backend="dx12",
                           width=2560, height=1440, actualRenderPath="direct", showcaseProfile="cinematic",
                           renderDiagnostics={}, presentedFrameSequence=110, visualContractReceipt=dict(
                               satisfied=True, cameraBookmarkId="hero", captureCarryingFrameSequence=110,
                               captureTick=24, observedPipeline="deferred", renderExecutionReceipt=self.execution))
        self.report["pass"] = True
        image = self.root / f"{self.stem}.ppm"
        image.write_bytes(b"P6\n1 1\n255\nabc")
        self.result["imageSha256"] = previews.sha256(image)
        self.seal()

    def seal(self):
        for suffix, key, data in [("", "reportSha256", self.report), ("-native", "nativeSha256", self.native),
                                  ("-launch", None, self.launch)]:
            raw = json.dumps(data).encode()
            (self.root / f"{self.stem}{suffix}.json").write_bytes(raw)
            if key:
                self.result[key] = hashlib.sha256(raw).hexdigest()
        (self.root / "study.json").write_text(json.dumps(self.study), encoding="utf-8")

    def validate(self):
        studies = list(previews.read_study(self.root, {self.scene}))
        previews.require_gallery_capture(self.root, self.study)
        return studies[0][2]

    def test_records_provenance_and_checks_actual_execution(self):
        evidence = self.validate()
        self.assertEqual(evidence["catalogSha256"], self.result["catalogSha256"])
        self.assertEqual(evidence["executableSha256"], self.study["executableSha256"])
        for obj, key, value in [(self.native, "warningCount", 1), (self.execution, "executionSucceeded", False),
                                (self.execution, "presented", False), (self.report, "presentedFrameSequence", 109),
                                (self.launch, "executableSha256", "c"*64), (self.study, "cookedShaderRoot", "Other")]:
            with self.subTest(key=key), patch.dict(obj, {key: value}):
                self.seal()
                with self.assertRaises(ValueError):
                    self.validate()

    def test_rejects_experimental_settings_even_with_valid_images(self):
        for key in ("shaderRootOverride", "roomSettingsOverride", "roomGlobalIBL", "roomGISsr",
                    "deferredInstancing", "instancingDisabled", "captureWindow"):
            with self.subTest(key=key), patch.dict(self.study, {key: True}):
                self.seal()
                with self.assertRaises(ValueError):
                    self.validate()
        for switch in ("--instancing", "--deferred-instancing", "--room-global-ibl", "--capture-window"):
            with self.subTest(switch=switch), patch.dict(self.launch, {"arguments": self.launch["arguments"]+[switch]}):
                self.seal()
                with self.assertRaises(ValueError):
                    self.validate()

    def test_rejects_hidden_override_and_changed_pixels(self):
        with patch.dict(self.report["renderDiagnostics"], {"deferredInstancing": {"requested": True}}):
            self.seal()
            with self.assertRaises(ValueError):
                self.validate()
        self.seal()
        (self.root / f"{self.stem}.ppm").write_bytes(b"other")
        with self.assertRaises(ValueError):
            self.validate()


if __name__ == "__main__":
    unittest.main()
