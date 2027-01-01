"""Check private host composition without compiling, launching or touching a build tree."""
import importlib.util
from pathlib import Path
import unittest
from unittest.mock import patch

SPEC = importlib.util.spec_from_file_location("hybrid_host", Path(__file__).with_name("host.py"))
host = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(host)
RUNNER = host.ROOT / host.RUNNER
SOURCE = RUNNER.read_text(encoding="utf-8-sig")


class HybridHost(unittest.TestCase):
    def test_isolated_build(self):
        with patch.object(host.stage.base, "build_host") as build:
            host.main("trial")
        build.assert_called_once()
        args = build.call_args.kwargs
        self.assertEqual(args["base"], host.ROOT / "build/Reference")
        self.assertEqual(args["image_stem"] + ".exe", "RenderVerseSamplesCooked.exe")
        self.assertEqual(args["replacements"][:-1], host.stage.UNITS)
        self.assertEqual(args["replacements"][-1][0], host.RUNNER)
        self.assertTrue(set(host.stage.SOURCES) <= set(args["source_files"]))
        self.assertTrue(all(path.is_file() for path in args["source_files"]))

    def test_exact_stage_proof(self):
        for relative, *_ in host.stage.UNITS:
            with self.subTest(unit=relative):
                path = host.ROOT / relative
                text = path.read_text(encoding="utf-8-sig")
                self.assertEqual(host.transform(path, text), host.stage.transform(path, text))

    def test_effective_endpoint(self):
        generated = host.transform(RUNNER, SOURCE)
        self.assertLess(generated.index("if (!ResolveManifestContract(*manifest, options, error))"),
                        generated.index('ReadEnvironmentString("RVX_HYBRID_END")'))
        for check in ('!options.showcaseTour || options.sampleId != "authored-living-room"',
                      "hybridDeclared != 120u && hybridDeclared != 360u",
                      "hybridRequested != std::to_string(hybridEnd)",
                      "hybridEnd > hybridDeclared || hybridEnd + 7u < hybridDeclared",
                      "!hybridHold.empty() && hybridHold != std::to_string(hybridEnd)",
                      "options.captureTick = hybridEnd;", "options.common.frames = hybridEnd;",
                      "hybridHold.empty() ? hybridTick : hybridEnd",
                      "EvaluateSampleShowcaseTour(showcaseTour->tour, hybridPose)",
                      "hybridTick == 1u || hybridTick == hybridEnd", "RVX_HYBRID_CAMERA "):
            self.assertEqual(generated.count(check), 1, check)
        before = SOURCE.index("        const SampleShowcaseDefinition* showcaseTour = nullptr;")
        self.assertEqual(generated[:before], SOURCE[:before])
        self.assertEqual(generated.count("deterministicTick = "), SOURCE.count("deterministicTick = "))
        self.assertEqual(generated.count("options.deterministicSeed = "), SOURCE.count("options.deterministicSeed = "))

    def test_changed_anchors_rejected(self):
        for part in ("const SampleShowcaseDefinition* showcaseTour = nullptr;",
                     "showcaseTour->tour, deterministicEpochActive ? deterministicTick + 1u : 0u);",
                     "fixedBookmark = readBookmarkStamp();"):
            with self.subTest(anchor=part), self.assertRaises(ValueError):
                host.transform(RUNNER, SOURCE.replace(part, ""))
        for text in (SOURCE + SOURCE, host.transform(RUNNER, SOURCE)):
            with self.assertRaises(ValueError):
                host.transform(RUNNER, text)
        with self.assertRaises(ValueError):
            host.transform(Path(__file__), SOURCE)


if __name__ == "__main__":
    unittest.main()
