"""In-memory controls for the terminal TAA, exposure, texture and RGB8 audit."""
from copy import deepcopy
import json
import unittest
from unittest.mock import patch

import numpy as np

import gi_post_repeat as reader


def packet_data():
    f = np.zeros(44, "<f4")
    f[:16] = [2560, 1440, 1/2560, 1/1440, .88, .97, 1, 1000, .01, 1, .25, 1,
              -.25, .1666666865348816, 0., -.1666666567325592]
    f[24:40] = np.eye(4).ravel()
    return f, np.asarray([2**-1.15 / 1.2]*3+[1.15], "<f4")


def packets():
    header = "[12:01:02] [RENDER] [info] RVX_POST_"
    ids = " frame=1512 request=1"
    f, e = packet_data()
    lines = [header+"CONSTANTS"+ids+" data="+f.tobytes().hex()+" exposure="+e.tobytes().hex()]
    for i, width in enumerate((8, 4, 4, 1, 8, 4, 8, 4, 8, 8, 4)):
        source = 1 if i == 7 else i
        raw = (np.arange(3600, dtype="<u8")+source).tobytes()
        fields = ids+f" stage={i}"
        for first in range(0, 3600, 180):
            block = raw[first*8:first*8+1440]
            lines.append(header+"TILES"+fields+f" first={first} data={block.hex()}")
        lines.append(header+"RESULT"+fields+
                     f" bytes={width} plane={reader.digest(bytes([source]))} grid={reader.digest(raw)}")
    return lines


def decode(lines):
    row = dict(frameSequence=1512, requestId=1, tick=898, jitterX=-.25, jitterY=.1666666865348816)
    grid, = reader.decode("\n".join(lines).encode(), [row])
    return row, grid


def linked(first):
    rows = [deepcopy(first) for _ in range(3)]
    for j, row in enumerate(rows):
        row.update(tick=898+j, frameSequence=1512+j, requestId=j+1)
        row["postConstants"]["jitter"] = reader.jitter(j+1)+reader.jitter(j)
        if j:
            for s, t in zip(reader.WRITES, reader.PREVIOUS, strict=True):
                row["post"][t] = deepcopy(rows[j-1]["post"][s])
    reader.history(rows)
    return rows


class TerminalTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.lines = packets()
        cls.row, cls.grid = decode(cls.lines)
        cls.row.update(sceneGI=dict(sampling=dict.fromkeys(reader.capture.audit.CANDIDATES, 0)),
                       postHistory=dict(observed=False, fromTick=897, passed=None),
                       linear={k: dict(plane=k, grid=k) for k in reader.PLANES})
        cls.grid.update({k: np.zeros((45, 80, 3), dtype="<i8") for k in reader.PLANES})

    def test_exact_layout_and_real_halton_phase(self):
        row, grid = decode(self.lines)
        self.assertEqual(len(row["postConstants"]["fields"]), 8)
        self.assertTrue(row["depthCopy"] and row["postConstants"]["historyEnabled"])
        self.assertEqual(grid["colorGradingInput"][2, 3], 173)
        self.assertEqual(row["postConstants"]["jitter"][1], row["jitterY"])
        self.assertEqual([v["bytes"] for v in row["post"].values()], [8, 4, 4, 1, 8, 4, 8, 4, 8, 8, 4])
        self.assertEqual(reader.jitter(2), [.25, -.3888888955116272])
        self.assertEqual(reader.jitter(3), [-.375, -.0555555522441864])

    def test_incomplete_extra_mixed_reordered_or_damaged_stream(self):
        lines = self.lines
        for bad in (lines[1:], lines[:-1], lines+lines[:1], lines[:1]+[lines[2], lines[1]]+lines[3:]):
            with self.assertRaises(ValueError):
                decode(bad)
        for index, old, new in ((0, "request=1", "request=2"), (0, "exposure=", "exposure=F"),
                                (1, "first=0", "first=180"), (1, "data=00", "data=01"),
                                (1, "stage=0", "stage=1"), (1, "frame=1512", "frame=1511"),
                                (21, "bytes=8", "bytes=4"), (-1, "stage=10", "stage=9"),
                                (-1, "grid=", "grid=0"), (-1, "plane=", "plane=B")):
            bad = lines.copy()
            bad[index] = bad[index].replace(old, new)
            with self.subTest(index=index, field=old), self.assertRaises(ValueError):
                decode(bad)

    def test_wrong_resolve_purpose_jitter_and_invalid_exposure_fail(self):
        f, e = packet_data()
        for i in (0, 2, 4, 8, 11, 12, 14, 16, 17, 18, 19, 20, 24, 40):
            wrong = f.copy()
            wrong[i] += .125
            with self.subTest(offset=i), self.assertRaises(ValueError):
                reader.constants(wrong.tobytes().hex(), e.tobytes().hex(), self.row)
        for i, v in enumerate((np.nan, 0., 1., -1.15)):
            wrong = e.copy()
            wrong[i] = v
            with self.subTest(exposureOffset=i), self.assertRaises(ValueError):
                reader.constants(f.tobytes().hex(), wrong.tobytes().hex(), self.row)
        with self.assertRaises(ValueError):
            reader.constants(f.tobytes().hex(), e.tobytes().hex(), dict(self.row, jitterX=.25))

    def test_only_two_history_links_and_all_four_fields_required(self):
        rows = linked(self.row)
        self.assertEqual([r["postHistory"]["passed"] for r in rows], [None, True, True])
        for field in (*reader.PREVIOUS, "previousExposure", "previousJitter"):
            attempt = deepcopy(rows)
            if field in reader.PREVIOUS:
                attempt[1]["post"][field]["plane"] = "wrong"
            elif field == "previousJitter":
                attempt[1]["postConstants"]["jitter"][3] = .45
            else:
                attempt[1]["postConstants"]["exposureValues"][1] += 1e-8
            reader.history(attempt)
            self.assertFalse(attempt[1]["postHistory"]["checks"][field] or attempt[1]["postHistory"]["passed"])
        rows[2]["post"]["previousColor"]["grid"] = "wrong"
        with self.assertRaises(ValueError):
            reader.history(rows)
        rows[2]["frameSequence"] += 1
        with self.assertRaises(ValueError):
            reader.history(rows)
        with self.assertRaises(ValueError):
            reader.history(rows[1:])

    def test_first_link_does_not_pass_even_when_planes_match(self):
        frame = dict(checks={"rgb8": True})
        reader.enrich(frame, self.row, self.row, self.grid, self.grid, np.zeros((45, 80)))
        self.assertTrue(frame["passed"])
        self.assertFalse(frame["historyLinkObserved"])
        self.assertNotIn("historyLinks", frame["checks"])
        bad = deepcopy(self.row)
        bad["postHistory"]["passed"] = True
        with self.assertRaises(ValueError):
            reader.enrich(frame, self.row, bad, self.grid, self.grid, np.zeros((45, 80)))
        bad["tick"] = 899
        with self.assertRaises(ValueError):
            reader.enrich(frame, bad, bad, self.grid, self.grid, np.zeros((45, 80)))

    def test_disabled_history_and_depth_copy_are_independent_of_pair_identity(self):
        f, e = packet_data()
        f[11] = 0
        a = deepcopy(self.row)
        a["postConstants"] = reader.constants(f.tobytes().hex(), e.tobytes().hex(), a)
        a["depthCopy"] = False
        frame = dict(checks={"rgb8": True})
        reader.enrich(frame, a, a, self.grid, self.grid, np.zeros((45, 80)))
        self.assertTrue(frame["checks"]["constants"])
        self.assertFalse(frame["checks"]["historyEnabled"] or frame["checks"]["depthCopy"] or frame["passed"])
        bad = self.lines.copy()
        bad[8*21] = bad[8*21].replace(reader.digest(bytes([1])), "b"*64)
        self.assertFalse(decode(bad)[0]["depthCopy"])

    def test_grid_equality_does_not_replace_whole_plane_or_exposure(self):
        b = deepcopy(self.row)
        b["post"]["taaOutput"]["plane"] = "other"
        f, e = packet_data()
        e[0] = np.nextafter(e[0], np.float32(1))
        b["postConstants"] = reader.constants(f.tobytes().hex(), e.tobytes().hex(), b)
        frame = dict(checks={"rgb8": True})
        reader.enrich(frame, self.row, b, self.grid, self.grid, np.zeros((45, 80)))
        self.assertEqual(frame["planes"]["taaOutput"]["changedTiles"], 0)
        self.assertEqual(frame["firstChangedOutput"], "taaOutput")
        self.assertFalse(frame["checks"]["exposure"] or frame["checks"]["postOutputs"] or frame["passed"])
        b["post"]["velocity"]["grid"] = "other"
        with self.assertRaises(ValueError):
            reader.validate_digests([dict(frames=[self.row, b])])

    def test_final_ppm_positions_and_multiple_pixels_in_one_tile(self):
        a = np.zeros((1440, 2560, 3), np.uint8)
        b = a.copy()
        b[31, 31] = 127
        b[32, 32, 1] = b[33, 32, 1] = 1
        b[-1, -1, 2] = 255
        frame = dict(differentPixels=4, checks={"rgb8": False})
        counts = reader.rgb_tiles(a, b, frame)
        self.assertEqual(frame["display"], dict(changedTiles=3, maximumPixelsPerTile=2, firstPixel=[31, 31]))
        self.assertEqual([counts[0, 0], counts[1, 1], counts[44, 79]], [1, 2, 1])
        state, grid = deepcopy(self.row), deepcopy(self.grid)
        for name in ("sceneColor", "reactiveMask", "toneMappingInput"):
            grid[name][1, 1] += 1
            grid[name][2, 2] += 1
            state["linear" if name in reader.PLANES else "post"][name].update(plane="new", grid="new")
        reader.enrich(frame, self.row, state, self.grid, grid, counts)
        self.assertFalse(frame["passed"])
        self.assertEqual(frame["firstChangedOutput"], "toneMappingInput")
        info = frame["planes"]["reactiveMask"]
        self.assertEqual(info["differentDisplayPixelsInChangedTiles"], 2)
        self.assertEqual(info["overlap"]["rgb8"], dict(both=1, sourceOnly=1, targetOnly=2))
        with self.assertRaises(ValueError):
            reader.rgb_tiles(a, b, dict(frame, differentPixels=5))

    def test_six_runs_all_fifteen_pairs_keep_failures_between_non_reference_runs(self):
        result = dict(prefix="example", count=6, comparisons=[])
        host = dict(archiveSha256="archive", executableSha256="exe")
        def read(_, i, *args):
            rows = linked(self.row)
            for row in rows:
                row["postConstants"]["jitter"] = [float(v) for v in row["postConstants"]["jitter"]]
            return dict(run=i, studySha256=i, launchSha256=i, frames=rows), [], []
        def compare(a, b):
            ok = (a[0]["run"], b[0]["run"]) != (5, 6)
            frame = dict(checks=dict(rgb8=ok), planes=dict(taaInput=dict(planeExact=ok)))
            return dict(passed=ok, frames=[frame]*3)
        with patch.object(reader, "checked_bytes", return_value=b"{}"), \
             patch.object(reader.capture.first, "product", return_value=host), \
             patch.object(reader, "read", side_effect=read), patch.object(reader, "compare", side_effect=compare):
            reader.collect(result)
        self.assertTrue(result["evidenceComplete"])
        self.assertFalse(result["passed"])
        self.assertEqual(result["changedPairFrames"]["taaInput"], 3)
        self.assertEqual((len(result["comparisons"]), result["pairFrames"]), (15, 45))
        self.assertEqual(result["history"]["outsideWindow"], 6)
        self.assertEqual(result["history"]["observedLinks"], 12)
        self.assertEqual(result["history"]["depthCopies"], 18)
        json.dumps(result, allow_nan=False)


if __name__ == "__main__":
    unittest.main()
