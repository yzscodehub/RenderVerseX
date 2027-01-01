"""In-memory AO transport, temporal binding and independent-pair controls."""
from copy import deepcopy
import unittest
from unittest.mock import patch

import numpy as np

import gi_ao_repeat as reader


def constants():
    f = np.zeros(64, "<f4")
    f[:2] = 2560, 1440
    f[19] = 1
    return f.tobytes().hex()


def packets():
    header = "[12:01:02] [RENDER] [info] RVX_AO_"
    ids = " frame=980 request=1"
    lines = [header + "CONSTANTS" + ids + " data=" + constants()]
    for i, (_, width) in enumerate(reader.LAYOUT):
        source = 0 if i == 6 else i
        raw = (np.arange(3600, dtype="<u8") + source).tobytes()
        fields = ids + f" stage={i}"
        for first in range(0, 3600, 180):
            tile = raw[first*8:first*8+1440]
            lines.append(header + "TILES" + fields + f" first={first} data={tile.hex()}")
        lines.append(header + "RESULT" + fields +
                     f" bytes={width} plane={reader.digest(bytes([source]))} grid={reader.digest(raw)}")
    return lines


def decode(lines):
    row = dict(frameSequence=980, requestId=1)
    grid, = reader.decode("\n".join(lines).encode(), [row])
    return row, grid


class AmbientTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.lines = packets()

    def test_little_endian_order_and_constants(self):
        row, grid = decode(self.lines)
        self.assertEqual(grid["temporalVisibility"][2, 3], 173)
        self.assertTrue(row["aoConstants"]["historyEnabled"])
        self.assertTrue(all(row["aoDepthCopy"].values()))
        self.assertEqual([v["bytes"] for v in row["ao"].values()], [4,4,4,4,4,1,4,1,1,1,1])
        raw = bytearray.fromhex(constants())
        raw[192] = 1
        fields = reader.constants(raw.hex())["fields"]
        self.assertEqual([k for k in fields if fields[k] != row["aoConstants"]["fields"][k]],
                         ["previousInverseViewProjection"])

    def test_missing_extra_swapped_or_misattributed_packet(self):
        lines = self.lines
        for bad in (lines[:-1], lines + lines[:1], lines[:1]+lines[2:3]+lines[1:2]+lines[3:]):
            with self.assertRaises(ValueError):
                decode(bad)
        for index, old, new in ((0,"request=1","request=2"), (0,"data=","data=0"), (1,"stage=0","stage=1"),
                                (1,"frame=980","frame=979"), (1,"data=00","data=01"), (1,"first=0","first=180"),
                                (21,"bytes=4","bytes=1"), (21,"grid=","grid=A")):
            bad = lines.copy()
            bad[index] = bad[index].replace(old, new)
            with self.subTest(index=index, old=old), self.assertRaises(ValueError):
                decode(bad)

    def test_history_uses_prepared_depth_and_temporal_visibility(self):
        old, _ = decode(self.lines)
        old["tick"] = 898
        new = deepcopy(old)
        new.update(tick=899, frameSequence=981, requestId=2)
        for src, dst in (("preparedDepth","previousDepth"), ("temporalVisibility","previousVisibility")):
            new["ao"][dst] = old["ao"][src].copy()
        reader.history([old,new])
        self.assertIsNone(old["aoHistory"]["passed"])
        self.assertTrue(new["aoHistory"]["passed"])
        for name in reader.PREVIOUS:
            wrong = deepcopy(new)
            wrong["ao"][name]["plane"] = "changed"
            reader.history([old,wrong])
            self.assertFalse(wrong["aoHistory"]["checks"][name])
            wrong = deepcopy(new)
            wrong["ao"][name]["grid"] = "changed"
            with self.assertRaises(ValueError):
                reader.history([old,wrong])

    def test_matching_but_disabled_history_is_a_failure(self):
        a, grids = decode(self.lines)
        a.update(aoHistory=dict(observed=True, passed=True), sceneGI=dict(sampling=dict.fromkeys(reader.capture.audit.CANDIDATES, 0)),
                 linear={k: dict(plane=k, grid=k) for k in reader.PLANES})
        grids.update({k:np.zeros((45,80,3), dtype="<i8") for k in reader.PLANES})
        raw = bytearray.fromhex(constants())
        raw[76:80] = bytes(4)
        a["aoConstants"] = reader.constants(raw.hex())
        frame = dict(checks={"rgb8": True})
        reader.enrich(frame, a, a, grids, grids)
        self.assertTrue(frame["checks"]["constants"])
        self.assertFalse(frame["checks"]["historyEnabled"] or frame["passed"])
        raw[76:80] = np.float32(.5).tobytes()
        with self.assertRaises(ValueError):
            reader.constants(raw.hex())

    def test_surface_depth_requires_full_sha_even_for_matching_tiles(self):
        lines = self.lines.copy()
        lines[7*21] = lines[7*21].replace(reader.digest(bytes([0])), "b"*64)
        a, grids = decode(lines)
        self.assertEqual(a["aoDepthCopy"], dict(planeExact=False, gridExact=True))
        a.update(aoHistory=dict(observed=True, passed=True), sceneGI=dict(sampling=dict.fromkeys(reader.capture.audit.CANDIDATES, 0)),
                 linear={k: dict(plane=k, grid=k) for k in reader.PLANES})
        grids.update({k:np.zeros((45,80,3), dtype="<i8") for k in reader.PLANES})
        frame = dict(checks={"rgb8": True})
        reader.enrich(frame, a, a, grids, grids)
        self.assertFalse(frame["checks"]["surfaceDepthCopy"] or frame["passed"])

    def test_grid_does_not_establish_whole_plane_equivalence(self):
        a, grids = decode(self.lines)
        b = deepcopy(a)
        b["ao"]["horizon"]["plane"] = "different"
        _, info = reader.plane_delta("horizon", a, b, grids["horizon"], grids["horizon"])
        self.assertFalse(info["planeExact"])
        self.assertEqual(info["changedTiles"], 0)
        b["ao"]["deviceDepth"]["grid"] = "different"
        for row in (a,b):
            row["linear"] = {}
        with self.assertRaises(ValueError):
            reader.validate_digests([dict(frames=[a,b])])

    def test_diagnostic_layers_and_tile_intersection(self):
        a, grids = decode(self.lines)
        a.update(aoHistory=dict(observed=True, passed=True), sceneGI=dict(sampling=dict.fromkeys(reader.capture.audit.CANDIDATES, 0)),
                 linear={k: dict(plane=k, grid=k) for k in reader.PLANES})
        grids.update({k:np.zeros((45,80,3), dtype="<i8") for k in reader.PLANES})
        b, trial = deepcopy(a), deepcopy(grids)
        for name, cells in (("horizon",[0,1]), ("diffuseBaseline",[1,2]), ("sceneColor",[0,1,2])):
            trial[name][0,cells] += 1
            b["ao" if name == "horizon" else "linear"][name].update(plane="p"+name, grid="g"+name)
        frame = dict(checks={"rgb8":True})
        reader.enrich(frame, a, b, grids, trial)
        self.assertFalse(frame["passed"])
        self.assertEqual(frame["firstChangedAO"], "horizon")
        self.assertIsNone(frame["firstChangedGI"])
        overlap = frame["planes"]["horizon"]["overlap"]
        self.assertEqual(overlap["diffuseBaseline"], dict(both=1,sourceOnly=1,targetOnly=1))
        self.assertEqual(overlap["sceneColor"], dict(both=2,sourceOnly=0,targetOnly=1))
        frame = dict(checks={"rgb8":False})
        reader.enrich(frame, a, a, grids, grids)
        self.assertFalse(frame["passed"])

    def test_first_link_is_unobserved_and_cannot_mask_a_later_gap(self):
        a, grids = decode(self.lines)
        a.update(tick=898, aoHistory=dict(observed=False, passed=None),
                 sceneGI=dict(sampling=dict.fromkeys(reader.capture.audit.CANDIDATES, 0)),
                 linear={k: dict(plane=k, grid=k) for k in reader.PLANES})
        grids.update({k:np.zeros((45,80,3), dtype="<i8") for k in reader.PLANES})
        frame = dict(checks={"rgb8":True})
        reader.enrich(frame, a, a, grids, grids)
        self.assertFalse(frame["historyLinkObserved"])
        self.assertNotIn("historyLinks", frame["checks"])
        a["tick"] = 899
        with self.assertRaisesRegex(ValueError, "missing history links"):
            reader.enrich(dict(checks={}), a, a, grids, grids)
        a["aoHistory"] = dict(observed=True, passed=False)
        frame = dict(checks={})
        reader.enrich(frame, a, a, grids, grids)
        self.assertFalse(frame["checks"]["historyLinks"])
        self.assertFalse(frame["passed"])

    def test_all_pairs_including_sixth_against_fifth(self):
        result = dict(prefix="example", count=6, comparisons=[])
        host = dict(archiveSha256="archive",executableSha256="exe")
        def read(_, i, *args):
            rows = [dict(ao={}, linear={}, aoConstants=dict(historyEnabled=True), aoDepthCopy=dict(planeExact=True, gridExact=True),
                         aoHistory=dict(observed=j > 0, checks=dict.fromkeys(reader.PREVIOUS, True)))
                    for j in range(3)]
            return dict(run=i,studySha256=i,launchSha256=i,frames=rows), [], []
        def compare(a, b):
            ok = (a[0]["run"], b[0]["run"]) != (5,6)
            frame = dict(checks=dict(rgb8=ok), planes=dict(horizon=dict(planeExact=ok)))
            return dict(passed=ok,frames=[frame]*3)
        with patch.object(reader, "checked_bytes", return_value=b"{}"), \
             patch.object(reader.capture.first, "product", return_value=host), \
             patch.object(reader, "read", side_effect=read), patch.object(reader, "compare", side_effect=compare):
            reader.collect(result)
        self.assertTrue(result["evidenceComplete"])
        self.assertFalse(result["passed"])
        self.assertEqual(result["changedPairFrames"]["horizon"], 3)
        self.assertEqual(len(result["comparisons"]), 15)
        self.assertEqual(result["pairFrames"], 45)
        self.assertEqual(result["history"]["observedLinks"], 12)
        self.assertEqual(result["history"]["enabledFrames"], 18)
        self.assertEqual(result["history"]["depthCopies"], 18)


if __name__ == "__main__":
    unittest.main()
