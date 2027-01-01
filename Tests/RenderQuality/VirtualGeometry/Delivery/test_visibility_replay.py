"""Synthetic V2 directories, matrix words and independently authored clip outcomes."""
from hashlib import sha256
from io import BytesIO
from pathlib import Path
import struct
from types import SimpleNamespace
import unittest
from unittest.mock import patch

from visibility_replay import verify_visibility


IDENTITY = (1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1)
REVERSED = IDENTITY[:8] + (0, 0, -1, 1) + IDENTITY[12:]


def bits(matrix):
    return list(struct.unpack("<16I", struct.pack("<16f", *matrix)))


def point(x=0, y=0, z=0.5):
    return x, y, z, x, y, z


def witness(boxes, visible, limit=128):
    """Prepend an unrelated mesh, then make full leaves and a final one-face tail."""
    pages, leaves, payload = [], [], bytearray()
    counts = [limit]*(len(boxes)-1) + [1]
    face_count = sum(counts)
    for mesh, bounds, lengths in ((0, [point(9)], [1]), (1, boxes, counts)):
        ordinal = 0
        step = 4096 // limit
        for start in range(0, len(bounds), step):
            group = bounds[start:start+step]
            page_count = sum(lengths[start:start+step])
            offset = len(payload)
            pages.append((mesh, 0, 4, len(leaves), len(group), 3, 0, sum(lengths),
                          offset, 16*page_count, page_count))
            for j, box in enumerate(group):
                n = lengths[start+j]
                leaves.append(struct.pack("<5I6f", mesh, 0, 4, len(payload)//16, n, *box))
                for _ in range(n):
                    payload += struct.pack("<4I", ordinal, 0, 1, 2)
                    ordinal += 1
    directory = 128 + len(pages)*80 + len(leaves)*44
    data = bytearray(struct.pack("<8s8I2Q32s32s8s", b"RVXVGPG2", 2, 128, 65536, limit,
                                 len(pages), len(leaves), face_count+1, 2, directory, directory+len(payload),
                                 b"M"*32, bytes(32), bytes(8)))
    for p in pages:
        digest = sha256(payload[p[8]:p[8]+p[9]]).digest()
        data += struct.pack("<8IQ2I32s", *p[:8], directory+p[8], *p[9:], digest)
    data += b"".join(leaves)
    data[88:120] = sha256(data).digest()
    data += payload
    flags = [int(i in visible) for i in range(len(boxes))]
    words = [sum(v << j for j, v in enumerate(flags[i:i+32])) for i in range(0, len(boxes), 32)]
    kept = [flag for flag, count in zip(flags, counts) for _ in range(count)]
    commands = [sum(kept[i:i+256]) for i in range(0, len(kept), 256)]
    args = b"".join(struct.pack("<5I", n*3, 1, i*768, 0, 0) for i, n in enumerate(commands))
    e = dict(frameSequence=211, requestId=2, objectId=3, meshAssetId=4, materialAssetId=5,
             meshContentRevision=6, streamGeneration=7, meshIndex=1, materialId=4, vertexCount=3,
             firstPage=1, pageCount=len(pages)-1, leafCount=len(boxes), sourceTriangles=face_count,
             submittedCommands=len(commands), nonEmptyCommands=sum(n > 0 for n in commands),
             visibleTriangles=sum(kept), visibleLeaves=sum(flags), visibleLeafWords=words,
             modelDigest="ab"*32, meshDigest=(b"M"*32).hex(), directoryDigest=data[88:120].hex(),
             commandDigest=sha256(args).hexdigest(),
             indexDigest=sha256(struct.pack("<3I", 0, 1, 2)*sum(kept)).hexdigest(),
             visibilityDigest=sha256(b"".join(struct.pack("<I", flag) for flag in flags)).hexdigest())
    return e, data


def check(e, data, matrix=None, **factors):
    # Use the public entry point without writing even temporary archives.
    path = Path(__file__).resolve().parent/"fixture.rvpages"
    with patch.object(Path, "resolve", lambda p, **kw: p), \
         patch.object(Path, "is_file", lambda p: p == path), \
         patch.object(Path, "stat", lambda p: SimpleNamespace(st_size=len(data))), \
         patch.object(Path, "open", lambda p, mode: BytesIO(data)):
        return verify_visibility(e, bits(IDENTITY) if matrix is None else matrix, path, **factors)


class VisibilityReplayTests(unittest.TestCase):
    def test_six_planes_and_crossings_precede_side_rejection(self):
        boxes = [point(), point(-2), point(2), point(y=-2), point(y=2), point(z=-0.1), point(z=1.2),
                 (3, 0, -0.25, 4, 1, 0.2), (3, 0, 0.75, 4, 1, 1.25), (-2, -2, 0.25, 0, 0, 0.75)]
        e, data = witness(boxes, {0, 7, 8, 9})
        for matrix in (IDENTITY, REVERSED):
            report = check(e, data, bits(matrix))
            self.assertTrue(report["passed"], report)
            self.assertEqual(report["depthBoundaryLeaves"], [7, 8])
            self.assertEqual(report["visibleLeaves"], 4)
            self.assertEqual(report["testedLeaves"], 10)
            self.assertTrue(report["distinguishesAllVisible"])

    def test_row_order_and_perspective_w(self):
        matrix = (2, 0, 0, -1, 0, -1, 0, 0, 0, 0, 0.5, 0, 0, 0, 1, 0)
        e, data = witness([point(0, z=0.25), point(0.5, z=0.25), point(1.25, z=2)], {1, 2})
        self.assertTrue(check(e, data, bits(matrix))["passed"])
        self.assertFalse(check(e, data)["passed"])

    def test_scale_tolerance_and_uncertainty_do_not_waive_mismatch(self):
        boxes = [point(1.000011), point(1.0000175), point(1.000018), point(1.00007)]
        e, data = witness(boxes, {0, 1})
        report = check(e, data)
        self.assertTrue(report["passed"], report)
        self.assertEqual(report["uncertainLeaves"], [1, 2])
        wrong = check(*witness(boxes, {0, 2}))
        self.assertFalse(wrong["passed"])
        self.assertEqual(wrong["missingLeaves"], [1])
        self.assertEqual(wrong["extraLeaves"], [2])
        translation = (1, 0, 0, -1000000) + IDENTITY[4:]
        self.assertTrue(check(*witness([point(1000002), point(1000020)], {0}), bits(translation))["passed"])

    def test_resealed_all_visible_and_empty_substitution(self):
        boxes = [point(0), point(2), point(-3), point(y=1.5)]
        for ids in (set(range(4)), set()):
            report = check(*witness(boxes, ids))
            self.assertFalse(report["passed"])
            self.assertEqual(report["failures"], ["visibility"])
            self.assertEqual(report["expectedVisibleLeaves"], 1)
        report = check(*witness([point()], {0}))
        self.assertTrue(report["passed"])
        self.assertFalse(report["distinguishesAllVisible"])
        self.assertTrue(check(*witness([point(4)], set()))["passed"])

    def test_cancelling_raster_translations_keep_partially_visible_triangle(self):
        translation = 2.0**25
        world = (1, 0, 0, translation) + IDENTITY[4:]
        view = (1, 0, 0, -translation) + IDENTITY[4:]
        factors = dict(world_bits=bits(world), view_projection_bits=bits(view))
        xs = (1.5, 3.0, 1.5)
        rounded = [struct.unpack("<f", struct.pack("<f", translation+x))[0]-translation for x in xs]
        self.assertEqual(rounded, [0.0, 4.0, 0.0])
        # At y=(-.5,0,.5), clipping the third extent at x=1 leaves
        # positive width and height. The single combined dot rejects all x.
        boxes = [(min(xs), -.5, .5, max(xs), .5, .5), point(z=1.25)]
        e, data = witness(boxes, {0})
        self.assertFalse(check(e, data)["passed"])
        self.assertTrue(check(e, data, **factors)["passed"])
        dropped = check(*witness(boxes, set()), **factors)
        self.assertEqual(dropped["missingLeaves"], [0])
        added = check(*witness(boxes, {0, 1}), **factors)
        self.assertEqual(added["extraLeaves"], [1])
        with self.assertRaises(ValueError):
            check(e, data, world_bits=bits(world), view_projection_bits=bits(IDENTITY))

    def test_page_and_visibility_word_boundaries(self):
        ids = {0, 31, 32, 63, 64}
        for limit in (64, 128):
            e, data = witness([point(0 if i in ids else 2) for i in range(65)], ids, limit)
            self.assertEqual(e["visibleLeafWords"], [0x80000001, 0x80000001, 1])
            self.assertTrue(check(e, data)["passed"])

    def test_malformed_matrix_and_evidence(self):
        e, data = witness([point()], {0})
        words = bits(IDENTITY)
        for malformed in (words[:-1], tuple(words), words+[0],
                          *([bad]+words[1:] for bad in (False, -1, 2**32, 0.0, 0x7fc00000, 0x7f800000))):
            with self.assertRaises(ValueError):
                check(e, data, malformed)
        for edit in (dict(spurious=0), dict(objectId=True), dict(frameSequence=0),
                     dict(visibleLeafWords=[False]), dict(visibleLeafWords=[3]), dict(meshDigest="ABC")):
            with self.assertRaises(ValueError):
                check(e | edit, data)

    def test_identity_counts_and_digest_are_failed_evidence(self):
        e, data = witness([point(), point(3)], {0})
        for key, value in (("firstPage", 0), ("pageCount", 2), ("vertexCount", 5), ("meshIndex", 20),
                           ("materialId", 1), ("sourceTriangles", 4), ("visibleTriangles", 2),
                           ("visibleLeaves", 0), ("submittedCommands", 7), ("nonEmptyCommands", 0),
                           ("directoryDigest", "12"*32), ("meshDigest", "34"*32), ("visibilityDigest", "56"*32)):
            with self.subTest(key=key):
                report = check(e | {key: value}, data)
                self.assertFalse(report["passed"])
                self.assertIn(key, report["failures"])
        data[88] ^= 1
        self.assertIn("directoryDigest", check(e, data)["failures"])

    def test_invalid_v2_bounds_and_offsets(self):
        e, data = witness([point()], {0})
        leaf = 128 + 2*80 + 44
        for offset, value in ((0, 0), (128+80+12, 0), (leaf+12, 999), (leaf+16, 0),
                              (leaf+20, 0x7fc00000), (leaf+20, 0x40000000)):
            damaged = bytearray(data)
            struct.pack_into("<I", damaged, offset, value)
            with self.assertRaises(ValueError):
                check(e, damaged)
        with self.assertRaises(ValueError):
            check(e, data[:-1])


if __name__ == "__main__":
    unittest.main()
