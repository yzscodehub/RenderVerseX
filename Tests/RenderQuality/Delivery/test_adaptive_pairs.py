"""Synthetic capture packets and independent same-frame and cross-launch controls."""
import struct
import unittest
from unittest.mock import patch

import numpy as np

import adaptive_pairs as check
from test_adaptive_capture import synthetic
from test_adaptive_map import fixture, log as tile_log, SEED
from test_gorge_sampling import rgb


HEAD = "[01:20:33] [RENDER] [info] RVX_GI_QUAD_"
ONE = 0x3c00


def record(group, values=(ONE,)*4):
    return struct.pack("<I", group) + b"".join(struct.pack("<4H", v, v, v, ONE) for v in values)


def words():
    # Opaque TL/BR in tile zero and masked TR/BL in tile one, last quad.
    data = np.zeros((2, 8), dtype="<u4")
    data[0, 4], data[0, 6] = 5, 3
    data[1, 5], data[1, 6], data[1, 7] = 6 << 28, 3 << 30, (1 << 31) | (1 << 15)
    return data


def packet(row, payload, unchanged="c"*64):
    identity = f" frame={row['frameSequence']} request={row['requestId']}"
    lines = [HEAD+"INPUTS"+identity+f" first={i//36} data="+payload[i:i+32*36].hex()
             for i in range(0, len(payload), 32*36)]
    lines.append(HEAD+"SUMMARY"+identity+f" mode={row['sceneGIAdaptiveMode']} count={len(payload)//36} "
                 f"unchanged={unchanged} pairs={check.digest(payload)}")
    return ("\n".join(lines)+"\n").encode()


def markers(row):
    identity = f" frame={row['frameSequence']} request={row['requestId']}"
    head = "[01:20:33] [RENDER] [info] RVX_GI_ADAPTIVE_"
    return (head+"TILES"+identity+" first=0 data="+"0"*4096+"\n"+head+"RESULT"+identity+
            f" tick={row['tick']-1} seed=1 mode={row['sceneGIAdaptiveMode']} previous={row['frameSequence']-1}"
            f" raw={row['adaptiveResult']['raw']} plan={'a'*64} map={'b'*64}\n").encode()


class PairTests(unittest.TestCase):
    def test_real_map_decoder_and_byte_order(self):
        data, row = fixture()
        raw = packet(row, record(0)) + tile_log(data)
        state = dict(frames=[row], deterministicSeed=SEED)
        _, samples = check.analyze_arm(raw, state, "reuse")
        self.assertTrue(state["sameFramePassed"])
        self.assertEqual(samples[0]["ids"].tolist(), [0])
        self.assertEqual(row["pairEvidence"]["storage"]["pixels"], 2)
        self.assertEqual(row["pairEvidence"]["pairs"], check.digest(record(0)))

    def test_both_diagonals_and_nearest_even(self):
        self.assertEqual(check.RECORD.itemsize, 36)
        for a, b, expected in ((0, 1, 0), (1, 2, 2), (0x03ff, 0x0400, 0x0400),
                               (ONE, ONE+1, ONE), (ONE+1, ONE+2, ONE+2), (0x3fff, 0x4000, 0x4000),
                               (0x7bff, 0x7bff, 0x7bff)):
            with self.subTest(a=a, b=b):
                payload = record(0, (a, expected, expected, b)) + record(31, (expected, a, b, expected))
                sample = check.extract(payload, words())
                self.assertTrue(check.verify_estimates(sample)["passed"])
                self.assertEqual(sample["positions"].tolist(), [[1, 2], [0, 3]])
        # Numerical equality is insufficient for reuse, including the zero sign bit.
        sample = check.extract(record(0, (0, 0x8000, 0, 0)) + record(31), words())
        report = check.verify_estimates(sample)
        self.assertEqual(report["unequalPixels"], 1)
        self.assertEqual(report["unequalChannels"], 3)
        self.assertEqual(report["firstDifference"]["pixelInQuad"], 1)

    def test_held_out_errors_include_both_sites_and_zeros(self):
        payload = record(0, (ONE, 0, 0x4000, ONE)) + record(31, (0, ONE, ONE, 0))
        sample = check.extract(payload, words())
        result = check.held_out([sample])
        self.assertEqual(result["opaque"]["biasRGB"], [0, 0, 0])
        self.assertEqual(result["masked"]["biasRGB"], [1, 1, 1])
        total = result["all"]
        self.assertEqual((total["pixels"], total["zeroActualPixels"]), (4, 3))
        self.assertEqual((total["actualEnergy"], total["predictedEnergy"]), (6, 12))
        self.assertEqual(total["relativeEnergyChange"], 1)
        self.assertIsNone(result["masked"]["relativeEnergyChange"])
        self.assertEqual(total["biasRGB"], [.5]*3)
        self.assertEqual(total["meanAbsolute"], 1)
        self.assertEqual(total["overFractionRGB"], [.75]*3)
        self.assertEqual(total["underFractionRGB"], [.25]*3)

    def test_invalid_id_pixel_or_extent(self):
        a, b = record(0), record(31)
        for bad in (b+a, a, a+a, a+record(30), a+b+b, (a+b)[:-1],
                    a[:10]+b"\0\0"+a[12:]+b, record(0, (ONE, 0x7c00, ONE, ONE))+b,
                    record(0, (0x8001, ONE, ONE, ONE))+b, a+record(31, (0x7e00, ONE, ONE, ONE))):
            with self.assertRaises(ValueError):
                check.extract(bad, words())

    def test_packet_boundaries_identity_and_exact_order(self):
        rows = synthetic(check.capture.REUSE)["frames"]
        payload = b"".join(record(i) for i in range(33))
        for row in rows:
            row["sceneGI"]["sampling"]["adaptive"]["safeQuads"] = 33
        raw = b"".join(packet(row, payload)+markers(row) for row in rows)
        self.assertEqual([p for _, p in check.packets(raw, rows, "reuse")], [payload]*3)
        first, last, summary, tile, result, *rest = raw.splitlines(keepends=True)
        for bad in (raw.replace(b"first=32", b"first=31", 1), raw.replace(b"first=32", b"first=0", 1),
                    raw.replace(b"mode=reuse", b"mode=observe", 1), raw.replace(b" count=33", b" count=32", 1),
                    raw.replace(b"frame=", b"frame=1", 1), raw.replace(b"request=1", b"request=2", 1),
                    raw.replace(b"QUAD_INPUTS", b"QUAD_BAD", 1), raw.replace(b"data=00", b"data=FF", 1),
                    raw.replace(b"data=00", b"data=01", 1), raw.replace(b"c"*64, b"0"*64, 1),
                    first+raw, last+first+summary+tile+result, raw+summary, raw[:-170],
                    first+last+tile+summary+result+b"".join(rest), first+last+summary+summary+tile+result):
            with self.assertRaises(ValueError):
                check.packets(bad, rows, "reuse")

    def test_empty_is_observed_but_never_earns_a_pass(self):
        state = synthetic(check.capture.REUSE, cold=True)
        rows = state["frames"]
        raw = b"".join(packet(r, b"", r["adaptiveResult"]["raw"])+markers(r) for r in rows)
        with patch.object(check.tiles, "bind", return_value=[np.zeros_like(words())]*3):
            _, samples = check.analyze_arm(raw, state, "reuse")
        self.assertFalse(state["sameFramePassed"])
        self.assertFalse(check.held_out(samples)["all"]["observed"])
        self.assertIsNone(rows[0]["pairEvidence"]["storage"]["firstDifference"])

    def test_measurement_survives_drift_or_missing_reuse_evidence(self):
        def run(changed, missing=False):
            def capture(label, api, shot, arm, ledger, context):
                state = synthetic(arm)
                if missing and arm == check.capture.REUSE:
                    raise ValueError("Missing reuse")
                blocks = []
                for row in state["frames"]:
                    payload = record(0)+record(31)
                    if arm == check.capture.OBSERVE and changed != "raw":
                        payload = record(0, (ONE, ONE+2, ONE, ONE))+record(31)
                    if arm == check.capture.REUSE and changed == "donors":
                        payload = record(0, (ONE+1,)*4)+record(31)
                    if arm == check.capture.REUSE and changed == "storage":
                        payload = record(0, (ONE, ONE+1, ONE, ONE))+record(31)
                    unchanged = "f"*64 if changed in ("donors", "other") and arm == check.capture.REUSE else "c"*64
                    blocks.append(packet(row, payload, unchanged)+markers(row))
                return state, b"".join(blocks)

            with patch.object(check.tiles, "bind", return_value=[words()]*3), \
                    patch.object(check.capture, "capture", capture), patch.object(check.capture.audit, "read_rgb", rgb):
                return check.inspect_shot("adapt56raw", "dx12", "window", {}, {})

        self.assertTrue(run(None)["passed"])
        for reason in ("donors", "other", "storage", "raw"):
            report = run(reason)
            self.assertTrue(report["evidenceComplete"])
            self.assertFalse(report["passed"])
            self.assertIs(report["sameFramePassed"], reason != "storage")
            self.assertIs(report["independentLaunchPassed"], reason == "storage")
            self.assertIs(report["drift"][0]["checks"]["donorsExact"], reason != "donors")
            self.assertIs(report["drift"][0]["checks"]["rawConsistent"], reason != "raw")
        incomplete = run(None, True)
        self.assertFalse(incomplete["evidenceComplete"])
        self.assertTrue(incomplete["errors"])
        self.assertEqual(incomplete["observations"][check.capture.OBSERVE]["heldOut"]["all"]["pixels"], 12)


if __name__ == "__main__":
    unittest.main()
