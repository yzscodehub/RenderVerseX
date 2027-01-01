"""In-memory camera packet, RG16F and AO comparison controls."""
from copy import deepcopy
import json
import unittest
from unittest.mock import patch

import numpy as np

import gi_velocity_repeat as audit
import test_gi_ao_repeat as base


PREFIX = "[12:01:02] [RENDER] [info] RVX_CAM_"


def vp(t):
    m = np.eye(4, dtype="<f4")
    m[0, 3] = t/128
    return m.T.ravel()


def camera(t):
    return np.concatenate((vp(-t), vp(t-1), [2560, 1440, 1/2560, 1/1440, 1, 0, 1, 1e-6],
                           vp(t))).astype("<f4")


def constants(t):
    return PREFIX+f"FRAME frame={979+t} data="+camera(t).tobytes().hex()


def observation(t):
    number = 979+t
    values = np.frombuffer(bytes.fromhex(base.constants()), "<f4").copy()
    values[32:48], values[48:] = vp(-t), vp(1-t)
    old = [line.replace("frame=980", "frame="+str(number)).replace("request=1", "request="+str(t))
           for line in base.packets()]
    old[0] = old[0].split(" data=")[0]+" data="+values.tobytes().hex()
    lines = old.copy()
    ids = f" frame={number} request={t}"
    for i, source in enumerate((12, 0)):
        raw = (np.arange(3600, dtype="<u8")+source).tobytes()
        for first in range(0, 3600, 180):
            lines.append(PREFIX+"TILES"+ids+f" stage={i} first={first} data="+raw[first*8:first*8+1440].hex())
        lines.append(PREFIX+"RESULT"+ids+f" stage={i} bytes=4 plane="+audit.digest(bytes([source]))+
                     " grid="+audit.digest(raw))
    data = np.zeros(3600, dtype=audit.SAMPLE)
    data["cameraDepth"] = .5
    data["cameraVelocity"][:, 0] = 1/128
    data["velocity"] = data["cameraVelocity"]
    data["velocity"][0, 0] = -.125
    data["cameraDepth"][-1] = 1
    data["cameraVelocity"][-1] = 0
    data["velocity"][-1] = 0
    for first in range(0, 3600, 120):
        lines.append(PREFIX+"SAMPLES"+ids+f" first={first} data="+data[first:first+120].tobytes().hex())
    return lines


def rows():
    return [dict(tick=897+i, requestId=i, frameSequence=979+i) for i in (1, 2, 3)]


class CameraTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.lines = [constants(i) for i in (3, 0, 2, 1, -1)]
        cls.packets = sum((observation(t) for t in (1, 2, 3)), [])
        cls.log = "\n".join(cls.lines+cls.packets).encode()
        cls.rows = rows()
        cls.grids = audit.ao.decode(cls.log, cls.rows)
        audit.ao.history(cls.rows)
        for row in cls.rows:
            row["linear"] = {k: dict(plane=k, grid=k) for k in audit.ao.PLANES}
        cls.boundary, cls.samples = audit.decode(cls.log, cls.rows, cls.grids)

    def test_private_snapshot_requires_exact_owner_and_adjacency(self):
        names = ["ShadowPass", *audit.CHAIN]
        audit.passes({4: names})
        for passes in ({4: names[::-1]}, {4: names[:2]+["Other"]+names[2:]}, {4: names[:2]+names[3:]},
                       {4: names, 7: [audit.CHAIN[1]]}, {4: names+names[2:]}):
            with self.assertRaises(ValueError):
                audit.passes(passes)

    def test_constants_are_bound_by_absolute_frame_and_include_predecessor(self):
        self.assertEqual(self.boundary["frameSequence"], 979)
        self.assertEqual(self.boundary["earlierFrames"], 1)
        self.assertIsNone(self.rows[0]["aoHistory"]["passed"])
        for lines in (self.lines[:1]+self.lines[2:], self.lines[:-2], self.lines+[self.lines[0]],
                      self.lines+[constants(4)], self.lines+[self.lines[0]+"0"]):
            with self.assertRaises(ValueError):
                audit.bind_constants(lines, deepcopy(self.rows))
        for field in (0, 16, 32, 34, 36, 37, 38, 39, 40):
            modified = camera(1)
            modified[field] += 1
            lines = [s.replace(camera(1).tobytes().hex(), modified.tobytes().hex()) for s in self.lines]
            with self.subTest(word=field), self.assertRaises(ValueError):
                audit.bind_constants(lines, deepcopy(self.rows))
        for word in (np.nan, np.inf):
            m = camera(2)
            m[8] = word
            with self.assertRaises(ValueError):
                audit.matrices(m.tobytes().hex())
        m = camera(3)
        m[:16] = 0
        with self.assertRaises(ValueError):
            audit.matrices(m.tobytes().hex())

    def test_invertible_but_unrelated_boundary_and_terminal_matrices_fail(self):
        for t in (0, 3):
            m = camera(t)
            m[40] += 1
            lines = [s.replace(camera(t).tobytes().hex(), m.tobytes().hex()) for s in self.lines]
            with self.subTest(tick=897+t), self.assertRaisesRegex(ValueError, "VP and inverse disagree"):
                audit.bind_constants(lines, deepcopy(self.rows))
        m = camera(3)
        m[40] = np.nextafter(m[40], np.float32(2))
        close = audit.matrices(m.tobytes().hex())
        self.assertGreater(close["inverseResidualMax"], 0)
        self.assertGreater(close["inverseMaxAbsError"], 0)
        self.assertNotEqual(close["currentVPSha256"], self.rows[-1]["cameraConstants"]["currentVPSha256"])

    def test_zero_including_signed_zero_cannot_prove_surface_motion(self):
        for row, data, grids in zip(self.rows, self.samples, self.grids, strict=True):
            values = data.copy()
            values["cameraVelocity"][:] = [0., -0.]
            with self.subTest(tick=row["tick"]), self.assertRaisesRegex(ValueError, "No nonzero Gorge"):
                audit.sample_stats(row, values, grids)
            values["cameraVelocity"][0, 1] = .125
            proof = audit.sample_stats(row, values, grids)
            self.assertTrue(proof["cameraMotionObserved"])
            self.assertEqual((proof["nonBackground"], proof["movingNonBackground"]), (3599, 1))

    def test_tile_and_sample_order_sizes_and_identity(self):
        self.assertEqual(audit.SAMPLE.itemsize, 12)
        self.assertEqual(self.grids[0]["cameraVelocity"][2, 3], 175)
        self.assertEqual(audit.coordinates(3599), [2544, 1424])
        self.assertEqual(audit.coordinates(80), [16, 48])
        for row in self.rows:
            self.assertTrue(row["cameraDepthCopy"]["planeExact"])
            sample = row["velocitySamples"]
            self.assertEqual((sample["clear"], sample["cameraZero"], sample["finalZero"]), (1, 1, 1))
            self.assertEqual(sample["overlay"]["bitDifferences"], 1)
            self.assertEqual(sample["overlay"]["firstBitDifference"]["pixel"], [16, 16])
            self.assertLess(sample["reference"]["maxL2Pixels"], 1e-10)

    def test_malformed_camera_packets_and_mixed_frame_identity_are_rejected(self):
        lines = self.packets
        first = next(i for i, line in enumerate(lines) if "RVX_CAM_TILES" in line)
        sample = next(i for i, line in enumerate(lines) if "RVX_CAM_SAMPLES" in line)
        def check(records):
            with self.assertRaises(ValueError):
                audit.decode("\n".join(self.lines+records).encode(), deepcopy(self.rows), deepcopy(self.grids))
        for bad in (lines[:-1], lines+[lines[-1]], lines[:first]+lines[first+1:],
                    lines[:sample]+[lines[sample+1], lines[sample]]+lines[sample+2:]):
            check(bad)
        for offset, old, new in ((first, "stage=0", "stage=1"), (first, "data=0c", "data=0d"),
                                 (first+20, "bytes=4", "bytes=8"), (first+20, "grid=", "grid=a"),
                                 (sample, "frame=980", "frame=979"), (sample, "request=1", "request=3"),
                                 (sample, "first=0", "first=120"), (sample, "data=", "data=A")):
            bad = lines.copy()
            bad[offset] = bad[offset].replace(old, new)
            with self.subTest(offset=offset, key=old):
                check(bad)

    def test_camera_reference_respects_ndc_sign_depth_and_clear_pixels(self):
        m = camera(1)
        m[16:32] = vp(0)
        m[16:32].reshape(4, 4)[2, 1] = .25
        ref = audit.reference(m.tobytes().hex(), self.samples[0]["cameraDepth"])
        np.testing.assert_allclose(ref[0], [1/128, -.125], atol=1e-14)
        np.testing.assert_array_equal(ref[-1], [0., 0.])
        values = self.samples[0].copy()
        values["cameraVelocity"][7, 0] += 1
        result = audit.sample_stats(self.rows[0], values, self.grids[0])
        self.assertAlmostEqual(result["reference"]["maxAbsPixels"][0], 1280., places=7)
        for k, value in (("cameraDepth", np.inf), ("cameraDepth", -1), ("cameraVelocity", np.nan),
                         ("velocity", np.inf), ("cameraVelocity", 1)):
            values = self.samples[0].copy()
            values[k][-1] = value
            with self.subTest(field=k), self.assertRaises(ValueError):
                audit.sample_stats(self.rows[0], values, self.grids[0])

    def test_signed_zero_is_a_bit_difference_without_velocity_error(self):
        a = np.zeros((3600, 2), "<f2")
        b = a.copy()
        b[1, 1] = -0.
        mask, change = audit.compare_vectors(a, b)
        self.assertTrue(mask[0, 1])
        self.assertEqual((change["bitDifferences"], change["signedZeroOnly"], change["valueDifferences"]), (1, 1, 0))
        self.assertEqual(change["maxL2Pixels"], 0)
        self.assertEqual(change["firstBitDifference"]["bits"], [[0, 0], [0, 32768]])
        b[5, 0], a[10, 0] = .25, -.25
        _, change = audit.compare_vectors(a, b)
        self.assertEqual((change["zeroToNonzero"], change["nonzeroToZero"]), (1, 1))

    def test_changed_sample_in_unchanged_tile_is_rejected(self):
        data = self.samples[0].copy()
        data["cameraVelocity"][0, 1] = 1
        f = dict(checks={"rgb8": True}, planes={"velocity": dict(planeExact=True)})
        row, grid = self.rows[0], self.grids[0]
        with self.assertRaisesRegex(ValueError, "fingerprint"):
            audit.enrich(f, row, row, grid, grid, self.samples[0], data)

    def test_geometry_and_camera_plane_fail_independently_of_final_velocity(self):
        row, grid = self.rows[0], self.grids[0]
        other, new = deepcopy(row), deepcopy(grid)
        f = dict(checks={"rgb8": True}, planes={"velocity": dict(planeExact=True)})
        new["cameraVelocity"][0, 1] += 1
        other["ao"]["cameraVelocity"].update(plane="other", grid="other")
        audit.enrich(f, row, other, grid, new, self.samples[0], self.samples[0])
        self.assertTrue(f["cameraInputsExact"])
        self.assertFalse(f["passed"])
        self.assertEqual(f["velocitySampleChanges"]["cameraVelocity"]["bitDifferences"], 0)
        self.assertEqual(f["planes"]["cameraVelocity"]["changedTiles"], 1)
        other["cameraDepthCopy"]["planeExact"] = False
        audit.enrich(f, row, other, grid, new, self.samples[0], self.samples[0])
        self.assertFalse(f["checks"]["unchangedDepth"])
        f["checks"]["rgb8"] = False
        audit.enrich(f, row, row, grid, grid, self.samples[0], self.samples[0])
        self.assertFalse(f["passed"])
        json.dumps(f, allow_nan=False)

    def test_all_fifteen_pairs_keep_predecessors_and_unobserved_ao_sources(self):
        def read(_, i, *args):
            state = dict(run=i, launchSha256=i, studySha256=i, frames=self.rows, predecessor=self.boundary)
            return (state, [], self.grids), self.samples
        def original(a, b):
            ok = (a[0]["run"], b[0]["run"]) != (5, 6)
            planes = {str(i): dict(planeExact=True) for i in range(18)}
            planes["velocity"] = dict(planeExact=True)
            return dict(passed=ok, frames=[dict(checks=dict(rgb8=ok), planes=deepcopy(planes)) for _ in range(3)])
        host = dict(archiveSha256="a", executableSha256="b")
        result = dict(prefix="example", count=6, comparisons=[])
        with patch.object(audit, "checked_bytes", return_value=b"{}"), \
             patch.object(audit.ao.capture.first, "product", return_value=host), \
             patch.object(audit, "read", side_effect=read), patch.object(audit.ao, "compare", side_effect=original):
            audit.collect(result)
        self.assertTrue(result["evidenceComplete"])
        self.assertFalse(result["passed"])
        self.assertEqual(result["failedChecks"]["rgb8"], 3)
        self.assertEqual((result["pairFrames"], result["history"]["observedLinks"]), (45, 12))
        self.assertEqual((result["history"]["outsideWindow"], result["history"]["cameraDepthMatches"]), (6, 18))
        self.assertEqual(result["history"]["cameraMotionObservedFrames"], 18)
        self.assertTrue(all(p["previousViewAt897Exact"] for p in result["comparisons"]))
        json.dumps(result, allow_nan=False)


if __name__ == "__main__":
    unittest.main()
