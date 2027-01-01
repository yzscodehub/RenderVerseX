"""Small numeric controls only. No renderer, executable, installed LUT or external I/O."""
import itertools
import struct
import unittest

import numpy as np

import display_reference as ref


def sample():
    words = list(struct.unpack("<12I", struct.pack("<5fQIQII", 1/2.4, 1/2.4, 1/2.4, 1., 1.,
                                                 0x7fc0000112345678, 0, 0xabcdeffedcba1234, 0, 1)))
    meta = dict(schema="RVX.DisplayReadback.v1", requestId=1, width=2560, height=1440, frameSequence=151,
                exposureWords=words, exposureIdentity=0x7fc0000112345678, mode="reference", operator="aces",
                exposureMode="manual-ev100", localStrength=0., coneGains=[0., 0., 0.], gamma=2.2,
                outputFormat="bgra8-unorm", hdrSha256="a"*64, toneSha256="b"*64)
    report = dict(sampleName="authored-living-room", requestedBackend="dx12", backend="dx12",
                  submittedFrameSequence=151, presentedFrameSequence=151, width=2560, height=1440)
    report["pass"] = True
    state = dict(frame=151, frameIdentity=dict(frameSequence=151), metadata=meta.copy(), exposure=ref.exposure(meta))
    return state, report, meta, dict(hdr=meta["hdrSha256"], tone=meta["toneSha256"])


def lattice(size):
    b, g, r = np.indices((size,)*3, dtype=np.float64)
    return np.column_stack((r.ravel(), g.ravel(), b.ravel()))/(size-1)


class DisplayReference(unittest.TestCase):
    def test_all_six_tetrahedra_with_nonlinear_corner_values(self):
        coords = np.array(list(itertools.permutations([.13, .39, .84])) + [(.3, .3, .3)])
        # One cube vertex with all three coordinates active has barycentric
        # weight min(r,g,b). Trilinear interpolation would assign r*g*b.
        cube = np.zeros((8, 3))
        cube[7, 0] = 1.
        cube[0, 1] = 1.
        cube[[3, 7], 2] = 1.
        expected = np.column_stack((coords.min(axis=1), 1.-coords.max(axis=1), coords[:, :2].min(axis=1)))
        np.testing.assert_allclose(ref.tetrahedral(coords, cube, 2), expected, atol=1e-14)

    def test_red_fastest_boundaries_clamp_and_cell_index(self):
        coords = np.array([[.13, .89, .44], [1., 1., 1.], [0., 0., 0.],
                           [.5, 1., 0.], [1., -.2, 1.3], [.7, .7, .04]])
        np.testing.assert_allclose(ref.tetrahedral(coords, lattice(4), 4), np.clip(coords, 0, 1), atol=1e-14)
        with self.assertRaises(ValueError):
            ref.tetrahedral(np.array([[np.nan, 0, 0]]), lattice(2), 2)
        with self.assertRaises(ValueError):
            ref.tetrahedral(coords, lattice(2), 3)

    def test_ocio_linear_join_and_gamma_direction(self):
        join = .055/1.4
        toe = ((join+.055)/1.055)**2.4
        decoded = np.array([0., toe/2, toe, .5**2.4, 1.])
        np.testing.assert_allclose(ref.display_srgb(decoded), [0., join/2, join, .4725, 1.], atol=1e-13)

    def test_log_input_and_rec1886_output(self):
        view = dict(gamut=np.eye(3), limits=(-1., 1.), cube=lattice(57))
        source = np.array([[-1., .5, 0.], [1., 2., 4.]])
        np.testing.assert_allclose(ref.agx(source, view), [[0., 0., 0.], [.4725, 1., 1.]], atol=1e-13)

    def test_matrix_convention_and_invalid_resource(self):
        config = ("    name: Input\n    - !<MatrixTransform> "
                  "{matrix: [1, 2, 0, 0, 0, 3, 0, 0, 4, 0, 5, 0, 0, 0, 0, 1]}\n  - !<ColorSpace>\n")
        np.testing.assert_array_equal(ref.extract_matrix(config, "Input") @ [1, 0, 0], [1, 0, 4])
        with self.assertRaises(ValueError):
            ref.extract_matrix(config.replace("5, 0, 0", "5, 1, 0"), "Input")
        with self.assertRaises(ValueError):
            ref.read_cube(b"LUT_3D_SIZE 2\n")

    def test_raw_nonce_config_and_current_pre_exposure(self):
        _, _, meta, _ = sample()
        words = meta["exposureWords"]
        words[1] = struct.unpack("<I", struct.pack("<f", 1/4.8))[0]
        decoded = ref.exposure(meta)
        self.assertAlmostEqual(decoded["ratio"], 2.)
        self.assertEqual(decoded["config"], 0xabcdeffedcba1234)
        self.assertEqual(decoded["identity"], 0x7fc0000112345678)
        for field, value in [(0, True), (0, 0x7fc00000), (1, 0), (2, 0), (3, 0x7f800000),
                             (4, 0xff800000), (5, 0), (6, -1), (7, 9), (8, 1 << 32), (10, 1), (11, 0)]:
            bad = words.copy()
            bad[field] = value
            with self.subTest(field=field), self.assertRaises(ValueError):
                ref.exposure(dict(meta, exposureWords=bad))

    def test_same_frame_evidence_and_rejections(self):
        state, report, meta, pins = sample()
        ref.frame_inputs(state, report, meta, pins, "room", "dx12")
        for key, value in [("submittedFrameSequence", 152), ("presentedFrameSequence", 150),
                           ("pass", False), ("backend", "vulkan"), ("sampleName", "rainfall-gorge")]:
            with self.subTest(key=key), self.assertRaises(ValueError):
                ref.frame_inputs(state, {**report, key:value}, meta, pins, "room", "dx12")
        for key, value in [("requestId", 2), ("mode", "auto"), ("operator", "neutral"),
                           ("gamma", 2.4), ("localStrength", .5), ("coneGains", [.1, 0, 0]),
                           ("toneSha256", "d"*64), ("outputFormat", "rgba8-srgb")]:
            wrong = {**meta, key:value}
            with self.subTest(key=key), self.assertRaises(ValueError):
                ref.frame_inputs(dict(state, metadata=wrong), report, wrong, pins, "room", "dx12")
        with self.assertRaises(ValueError):
            ref.frame_inputs(dict(state, exposure=dict(state["exposure"], config=9)), report, meta, pins, "room", "dx12")

    def test_common_display_lab_neutrals(self):
        values = np.array([[0, 0, 0], [255, 255, 255]], dtype=np.uint8)
        np.testing.assert_allclose(ref.lab(values, np.diag([.95, 1., 1.09])), [[0., 0., 0.], [100., 0., 0.]], atol=1.e-11)

    def test_control_and_region_coverage(self):
        hdr = np.array([[[0., 0., 0., 1.], [.25, .25, .25, 1.], [1.25, 1.25, 1.25, 1.], [12., 20., 10., 1.]]],
                       dtype="<f2")
        view = dict(cube=lattice(57), limits=(-1., 2.), gamut=np.eye(3), xyz=np.eye(3))
        tone = ref.quantize(ref.aces22(hdr[..., :3]))
        self.assertEqual(tone[0, 0].tolist(), [0, 0, 0])
        self.assertEqual(tone[0, 3].tolist(), [255, 255, 255])
        result = ref.compare(hdr, tone, 1., view)
        self.assertTrue(result["acesWithinOneCode"])
        self.assertEqual([result["regions"][k]["pixels"] for k in
                          ("all", "dark", "middle", "highlight", "peak", "lowChromaHighlight")],
                         [4, 1, 1, 2, 1, 1])
        tone[0, 0, 0] = 2
        result = ref.compare(hdr, tone, 1., view)
        self.assertFalse(result["acesWithinOneCode"])
        self.assertEqual(result["regions"]["dark"]["aces22VsRecorded"]["pixelsOverOneCode"], 1)
        self.assertIsNone(ref.distribution(np.array([], dtype=float)))
        with self.assertRaises(ValueError):
            ref.compare(hdr, tone[:, :-1], 1., view)
        hdr[0, 0, 0] = np.nan
        with self.assertRaises(ValueError):
            ref.compare(hdr, tone, 1., view)


if __name__ == "__main__":
    unittest.main()
