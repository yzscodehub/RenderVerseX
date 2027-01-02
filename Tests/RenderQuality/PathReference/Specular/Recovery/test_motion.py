"""The two motion ablations must affect only the intended receiver calculations."""
from pathlib import Path
import tempfile
import unittest

import motion


class Motion(unittest.TestCase):
    def setUp(self):
        self.source = (motion.cook.SOURCE/motion.TAA).read_text(encoding="utf-8-sig")

    def test_crossed_settings(self):
        for k in motion.VARIANTS:
            source = motion.shader(self.source,k)
            original = self.source.split("struct CurrentColorNeighborhood",1)
            changed = source.split("struct CurrentColorNeighborhood",1)
            self.assertEqual("const precise float4 previousClip" in source,k in ("precise","both"))
            self.assertEqual("float2(pixel)+0.5" in source,k in ("center","both"))
            if k=="precise":
                self.assertEqual(original[1],changed[1])
            if k=="center":
                self.assertEqual(original[0],changed[0].split("\n",1)[1])
            for key in ("CurrentDepth.Load(int3(pixel, 0))","historyCount = min(historyCount, sampleColor.a)",
                        "historyWeight = 1.0 - 1.0 / stochasticCount","output.HistoryColorCandidate"):
                self.assertEqual(source.count(key),1)
            with self.assertRaises(RuntimeError):
                motion.shader(source,k)

    def test_stale_or_unknown(self):
        with self.assertRaises(RuntimeError):
            motion.shader(self.source,"all")
        with self.assertRaises(ValueError):
            motion.shader(self.source.replace("const float2 uv = input.TexCoord;",""),"center")
        with self.assertRaises(ValueError):
            motion.shader(self.source.replace("const float2 phase =",""),"precise")

    def test_control_uses_unmodified_installed_program(self):
        # The control runs the same four processes. It cannot silently replace
        # the measured program with the one generated for the ABI check.
        with tempfile.TemporaryDirectory() as tmp:
            installed, compiled = Path(tmp)/"installed", Path(tmp)/"fresh"
            installed.write_bytes(b"measured")
            compiled.write_bytes(b"independent")
            expected = motion.digest(installed)
            pins = {}
            program = motion.control_program(installed, compiled, expected, pins)
            self.assertEqual(program, installed)
            self.assertEqual(pins, {installed: expected, compiled: motion.digest(compiled)})
            with self.assertRaisesRegex(RuntimeError, "Changed installed"):
                motion.control_program(installed, compiled, expected, {installed: "stale"})
            installed.write_bytes(b"changed")
            with self.assertRaisesRegex(RuntimeError, "Changed installed"):
                motion.control_program(installed, compiled, expected, {})


if __name__=="__main__":
    unittest.main()
