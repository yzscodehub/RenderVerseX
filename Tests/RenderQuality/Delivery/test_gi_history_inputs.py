"""Synthetic GI temporal readback, handoff and conditioning checks."""
from copy import deepcopy
import json
import struct
import unittest
from unittest.mock import patch

import numpy as np

import gi_history_inputs as audit
import test_gi_refraction_repeat as base


CAMERA = dict(base.CAMERA, verticalFieldOfViewDegrees=50)
NONCE = 0x7fe00000ffa00001
CONFIG = 0x085f209a9e13cdcb


def exposure(nonce):
    return base.EXPOSURE + struct.pack("<fQIQII", 1.15, nonce, 0, CONFIG, 0, 1).hex()


def constant_packet(i):
    ids = (1, 2, 3, 4) if i % 2 == 0 else (3, 4, 1, 2)
    return (f"[12:01:02] [RENDER] [info] RVX_GIH_CONSTANTS frame={1512+i} request={i+1}"
            f" data={constants().tobytes().hex()} exposure={exposure(NONCE+i)}"
            f" candidateExposure={exposure(NONCE+i+1)} historyColor={ids[0]} historyDepth={ids[1]}"
            f" candidateColor={ids[2]} candidateDepth={ids[3]}")


def constants():
    f = base.constants()
    f[18:20] = [1, 2]
    f[40:] = f[20:24]

    def projection(jitter):
        p = np.zeros((4, 4))
        p[1, 1] = 1/np.tan(np.radians(25))
        p[0, 0] = p[1, 1]*9/16
        p[:2, 2] = jitter/[1280., 720.]
        p[2:, 2:] = f[20:24].reshape(2, 2)
        return p

    transform = np.eye(4)
    transform[:3, 3] = [-.015, .008, -.064]
    clip = projection(f[14:16]) @ transform @ np.linalg.inv(projection(f[12:14]))
    f[24:40] = clip.T.ravel()
    return f


def packets():
    header = "[12:01:02] [RENDER] [info] RVX_GIH_"
    ids = " frame=1512 request=1"
    lines = [constant_packet(0)]
    for i, source in enumerate((50, 1, 2, 46, 54, 55, 56, 44, 58)):
        raw = (np.arange(3600, dtype="<u8")+source).tobytes()
        fields = ids+f" stage={i}"
        for first in range(0, 3600, 180):
            lines.append(header+"TILES"+fields+f" first={first} data="+raw[first*8:first*8+1440].hex())
        width = (8, 4, 4, 1, 8, 4, 8, 4, 8)[i]
        lines.append(header+"RESULT"+fields+
                     f" bytes={width} plane={audit.digest(bytes([source]))} grid={audit.digest(raw)}")
    return lines


def pair_frame(row):
    f = dict(base.pair_frame(), tick=row["tick"], passed=True, differentPixels=0)
    f["planes"].update({k: dict(planeExact=True) for k in audit.mid.NAMES})
    f.update(eightLinearExact=True, firstChangedAfterEight=None, controlsExact=True, changedCurrentTaps=[])
    return f


class HistoryTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        post = base.base.packets()
        cls.row, cls.grid = base.base.decode(post)
        cls.row["diffuseGI"] = dict(exposureStateContentHash=NONCE+1)
        cls.row["linear"] = {k: dict(plane=k, grid=k) for k in audit.post.PLANES}
        for name, code in (("spatial2", 50), ("temporal", 58)):
            cls.row["linear"][name]["plane"] = audit.digest(bytes([code]))
        cls.prefix, cls.lines = post+base.packets(), packets()
        data = "\n".join(cls.prefix+cls.lines).encode()
        cls.grid.update(audit.mid.decode(data, [cls.row], CAMERA)[0])
        cls.grid.update(audit.decode(data, [cls.row], CAMERA)[0])
        cls.rows = base.base.linked(cls.row)
        for i, row in enumerate(cls.rows):
            row["diffuseGI"] = dict(completed=True, historySampled=True, historyCommitted=True,
                                    frameSequence=1512+i, historyFrameSequence=1512+i, exposureStateContentHash=NONCE+i+1)
            audit.bindings(audit.CONSTANTS.fullmatch(constant_packet(i)), row)
            row["postConstants"]["jitter"] = list(map(float, row["postConstants"]["jitter"]))
            row["midConstants"]["jitter"] = row["postConstants"]["jitter"]
            f = constants()
            f[12:16] = row["postConstants"]["jitter"]
            row["giConstants"]["data"] = f.tobytes().hex()
            if i:
                for field, mod in (("mid", audit.mid), ("giResolve", audit)):
                    for src, dst in zip(mod.WRITES, audit.PRIOR if mod == audit else mod.PREVIOUS, strict=True):
                        row[field][dst] = deepcopy(cls.rows[i-1][field][src])
        audit.mid.history(cls.rows)
        audit.history(cls.rows)

    def test_real_layout_and_separate_alpha_domains(self):
        row = self.row
        self.assertTrue(all(row["giCrossChecks"].values()))
        self.assertEqual(self.grid["giVelocity"][1, 1], 83)
        self.assertEqual(len(row["giConstants"]["fields"]), 8)
        self.assertNotEqual(row["giResolve"]["giCandidateColor"]["plane"], row["giResolve"]["giOutput"]["plane"])
        self.assertTrue(np.allclose(row["giConstants"]["translation"], [-.015, .008, -.064]))

    def test_reject_incomplete_reordered_corrupted_or_mixed_packets(self):
        p, g = self.prefix, self.lines

        def decode(lines):
            audit.decode("\n".join(lines).encode(), [deepcopy(self.row)], CAMERA)

        for bad in (g+p, p+g[:-1], p+g[1:], p+g+g[:1], p[:-1]+g+p[-1:], p+g[:1]+g[2:]):
            with self.assertRaises(ValueError):
                decode(bad)
        for i, old, new in ((0, "frame=1512", "frame=1511"), (1, "request=1", "request=2"),
                            (1, "first=0", "first=180"), (1, "stage=0", "stage=2"),
                            (1, "data=32", "data=31"), (21, "bytes=8", "bytes=4"),
                            (21, "plane="+audit.digest(bytes([50])), "plane="+"a"*64),
                            (-1, "plane="+audit.digest(bytes([58])), "plane="+"b"*64),
                            (-1, "grid=", "grid=0"), (-1, "stage=8", "stage=7")):
            bad = g.copy()
            bad[i] = bad[i].replace(old, new)
            with self.subTest(i=i, field=old), self.assertRaises(ValueError):
                decode(p+bad)

    def test_wrong_gi_settings_or_non_camera_transform(self):
        for idx in (0, 4, 10, 11, 13, 15, 16, 17, 18, 19, 20, 24, 32, 41):
            f = constants()
            f[idx] += .25
            with self.subTest(offset=idx), self.assertRaises(ValueError):
                audit.constants(f.tobytes().hex(), self.row, CAMERA)
        for bad in (np.eye(4), np.zeros((4, 4)), np.full((4, 4), np.nan)):
            f = constants()
            f[24:40] = bad.ravel()
            with self.assertRaises(ValueError):
                audit.constants(f.tobytes().hex(), self.row, CAMERA)

    def test_complete_exposure_state_validates_integer_nonce_and_old_readbacks(self):
        self.assertEqual(self.row["giProducerExposure"]["nonce"], NONCE)
        self.assertEqual(self.row["giCandidateExposure"]["nonce"], NONCE+1)
        self.assertEqual(self.row["giProducerExposure"]["configuration"], CONFIG)
        p, g = self.prefix, self.lines

        def check(old, new):
            line = g[0].replace(old, new)
            with self.subTest(old=old, new=new), self.assertRaises(ValueError):
                audit.decode("\n".join(p+[line]+g[1:]).encode(), [deepcopy(self.row)], CAMERA)

        for source in (exposure(NONCE), exposure(NONCE+1)):
            check(source, base.EXPOSURE)
            check(source, exposure(0))
            for value in (np.nan, np.inf, -1., 0., .7):
                data = struct.pack("<f", value).hex()+source[8:]
                with self.assertRaises(ValueError):
                    audit.exposure_state(data, data[:32])
            for offset in (0, 15, 16, 28, 32, 39, 40, 44):
                data = bytearray.fromhex(source)
                data[offset] ^= 1
                check(source, data.hex())
        check(exposure(NONCE+1), exposure(NONCE))
        check(exposure(NONCE+1), exposure(NONCE+2))
        check(exposure(NONCE+1), exposure(NONCE+1+(1 << 32)))
        for invalid in ("-1", "0", "01", "3", str(1 << 64)):
            check("historyColor=1", "historyColor="+invalid)
        check(" candidateDepth=4", "")

    def test_handoffs_include_both_planes_and_true_previous_exposure(self):
        self.assertEqual([r["giHistory"]["passed"] for r in self.rows], [None, True, True])
        for name in audit.PRIOR:
            rows = deepcopy(self.rows)
            rows[1]["giResolve"][name]["plane"] = "other"
            audit.history(rows)
            self.assertFalse(rows[1]["giHistory"]["checks"][name])
            self.assertFalse(rows[1]["giHistory"]["passed"])
        rows = deepcopy(self.rows)
        rows[2]["giProducerExposure"] = audit.exposure_state(exposure(NONCE+11), base.EXPOSURE)
        audit.history(rows)
        self.assertTrue(rows[1]["giHistory"]["passed"])
        self.assertFalse(rows[2]["giHistory"]["checks"]["previousExposure"])
        for field in ("historyCommitted", "historySampled", "historyFrameSequence"):
            rows = deepcopy(self.rows)
            rows[1]["diffuseGI"][field] = False
            with self.assertRaises(ValueError):
                audit.history(rows)

    def test_identical_texture_bytes_cannot_substitute_for_same_resource(self):
        for idx, field in enumerate(("historyColorId", "historyDepthId")):
            rows = deepcopy(self.rows)
            rows[1]["giResourceIds"][audit.PRIOR[idx]] = 12345
            audit.history(rows)
            link = rows[1]["giHistory"]
            self.assertTrue(link["checks"][audit.PRIOR[idx]])
            self.assertFalse(link["checks"][field] or link["passed"])
            f = pair_frame(rows[1])
            audit.enrich(f, rows[1], rows[1], self.grid, self.grid, True)
            self.assertTrue(f["giInputsAndWorkExact"])
            self.assertFalse(f["passed"] or f["giInputsAndWorkVerified"] or f["giShaderInputsAndWorkVerified"])

    def test_incoming_state_nonce_is_strict_but_not_a_shader_field(self):
        trial = deepcopy(self.rows)
        for row in trial:
            row["giResourceIds"] = {k: v+100 for k, v in row["giResourceIds"].items()}
        audit.history(trial)
        f = pair_frame(trial[1])
        audit.enrich(f, self.rows[1], trial[1], self.grid, self.grid, True)
        self.assertTrue(f["passed"] and f["giInputsAndWorkVerified"])
        changed = audit.exposure_state(exposure(NONCE+17), base.EXPOSURE)
        trial[0]["giCandidateExposure"] = trial[1]["giProducerExposure"] = changed
        trial[0]["diffuseGI"]["exposureStateContentHash"] = changed["nonce"]
        audit.history(trial)
        f = pair_frame(trial[1])
        audit.enrich(f, self.rows[1], trial[1], self.grid, self.grid, True)
        self.assertTrue(f["giShaderInputsAndWorkVerified"])
        self.assertFalse(f["passed"] or f["giInputsExact"] or f["giInputsAndWorkVerified"])

    def test_verification_excludes_unknown_predecessor_and_wrong_source_only(self):
        for key in (*audit.INPUT_SOURCES, "refractionDepth"):
            row = deepcopy(self.rows[1])
            row["giCrossChecks"][key] = False
            f = pair_frame(row)
            f["checks"]["rgb8"] = False
            audit.enrich(f, row, row, self.grid, self.grid, True)
            self.assertEqual(f["giInputsAndWorkVerified"], key == "refractionDepth")
            self.assertFalse(f["passed"])
        row = self.rows[0]
        f = pair_frame(row)
        audit.enrich(f, row, row, self.grid, self.grid, True)
        self.assertTrue(f["giInputsAndWorkExact"])
        self.assertTrue(f["giInputsAndWorkUnknownPredecessor"])
        self.assertFalse(f["giInputsAndWorkVerified"] or f["giShaderInputsAndWorkVerified"])

    def test_verified_subset_does_not_filter_on_current_candidates_or_output(self):
        row = self.rows[2]
        trial = deepcopy(row)
        trial["giCandidateExposure"] = audit.exposure_state(exposure(NONCE+20), base.EXPOSURE)
        trial["diffuseGI"]["exposureStateContentHash"] = NONCE+20
        for name in (*audit.WRITES, audit.OUTPUT):
            trial["giResolve"][name]["plane"] = "different"
        f = pair_frame(row)
        f["checks"]["rgb8"] = False
        audit.enrich(f, row, trial, self.grid, self.grid, True)
        self.assertTrue(f["giInputsAndWorkVerified"] and f["giShaderInputsAndWorkVerified"])
        self.assertFalse(f["passed"] or f["checks"]["giCandidateExposure"] or f["checks"]["giCandidates"])

    def test_outside_window_and_inconsistent_grids_cannot_qualify(self):
        row = deepcopy(self.rows[0])
        row["giHistory"]["passed"] = True
        with self.assertRaises(ValueError):
            audit.enrich(pair_frame(row), row, row, self.grid, self.grid, True)
        row["giResolve"]["giVelocity"]["grid"] = "other"
        with self.assertRaises(ValueError):
            audit.validate_digests([dict(frames=[row])])

    def test_same_inputs_subset_does_not_select_on_outputs_or_rgb(self):
        row = self.rows[0]
        for key in audit.NAMES:
            f, trial = pair_frame(row), deepcopy(row)
            trial["giResolve"][key]["plane"] = "different"
            audit.enrich(f, row, trial, self.grid, self.grid, True)
            self.assertEqual(f["giInputsExact"], key in (*audit.WRITES, audit.OUTPUT))
            self.assertFalse(f["passed"])
            self.assertEqual(f["planes"][key]["changedTiles"], 0)
        f = pair_frame(row)
        f["checks"]["rgb8"] = f["checks"]["physicalWork"] = False
        audit.enrich(f, row, row, self.grid, self.grid, True)
        self.assertTrue(f["giInputsExact"])
        self.assertFalse(f["giInputsAndWorkExact"] or f["passed"])

    def test_full_coverage_keeps_a_terminal_failure(self):
        def read(_, i, *args):
            return dict(run=i, studySha256=i, launchSha256=i, frames=self.rows), [], [self.grid]*3

        def compare(a, b):
            frames = [pair_frame(r) for r in self.rows]
            if (a[0]["run"], b[0]["run"]) == (5, 6):
                frames[-1]["checks"]["rgb8"] = False
                frames[-1]["differentPixels"] = 1
            return dict(reference=a[0]["run"], trial=b[0]["run"], frames=frames, passed=True, inputDifferences=[])

        result = dict(prefix="example", count=6, comparisons=[])
        with patch.object(audit, "checked_bytes", return_value=b"{}"), \
             patch.object(audit.post.capture.first, "product", return_value=dict(archiveSha256="a", executableSha256="b")), \
             patch.object(audit, "read", side_effect=read), patch.object(audit.mid, "compare", side_effect=compare):
            audit.collect(result)
        self.assertTrue(result["evidenceComplete"])
        self.assertFalse(result["passed"])
        self.assertEqual((len(result["comparisons"]), result["pairFrames"]), (15, 45))
        self.assertEqual((result["giHistory"]["observedLinks"], result["giHistory"]["outsideWindow"]), (12, 6))
        self.assertEqual(len(result["changedPairFrames"]), 35)
        self.assertEqual(result["giInputsExact"]["differentPixels"], 1)
        self.assertEqual(result["giInputsAndWorkVerified"]["pairFrames"], 30)
        self.assertEqual(result["giShaderInputsAndWorkVerified"]["differentPixels"], 1)
        self.assertEqual(result["giShaderInputsAndWorkUnknownPredecessor"]["pairFrames"], 15)
        self.assertEqual(result["unobservedPredecessor"]["pairFrames"], 15)
        json.dumps(result, allow_nan=False)


if __name__ == "__main__":
    unittest.main()
