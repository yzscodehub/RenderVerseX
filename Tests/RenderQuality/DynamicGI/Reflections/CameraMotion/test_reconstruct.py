import unittest

import numpy as np

import reconstruct as trial


class ReconstructionTests(unittest.TestCase):
    def test_history_kernel_preserves_constant_and_linear_signals(self):
        for phase in np.linspace(0., 1., 129):
            t = phase
            w = np.array([-.5*t*(1-t)**2, 1+t*t*(-2.5+1.5*t),
                          t*(.5+t*(2-1.5*t)), -.5*t*t*(1-t)])
            self.assertGreaterEqual(w[1]+w[2], 1.)
            self.assertAlmostEqual(w.sum(), 1.)
            self.assertAlmostEqual(w @ [-1., 0., 1., 2.], t)
            self.assertAlmostEqual(-w[0]+(w[1]+w[2])*(w[2]/(w[1]+w[2]))+2*w[3], t)

    def test_only_presentation_history_is_reconstructed(self):
        text = (trial.cook.SOURCE/trial.cook.PROGRAM).read_text(encoding="utf8")
        corrected = trial.shader(text, "phase")
        self.assertEqual(corrected, trial.cook.change(text, "phase"))
        out = trial.shader(text, "cubic")
        self.assertIn("!diffuseGI && !opaqueRefraction && ResolvePolicy.w == 0.0", out)
        self.assertIn("reactive < 0.001 && depthMatches", out)
        self.assertEqual(out[:out.index(trial.CUBIC)], corrected[:corrected.index("struct TAAResolveOutput")])
        self.assertEqual(out.split("const float3 historyPreExposed")[1],
                         corrected.split("const float3 historyPreExposed")[1])
        self.assertEqual(out.count("historySample = CameraHistory(previousUV);"), 1)
        with self.assertRaises(ValueError):
            trial.shader(corrected, "cubic")
        with self.assertRaises(ValueError):
            trial.shader(text, "unknown")


if __name__ == "__main__":
    unittest.main()
