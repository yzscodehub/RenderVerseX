"""CPU-only rejection controls for the V2 physical-slot evidence reader."""
import copy
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import numpy as np

import revisit_model as r


def checkpoints():
    samples = [
        (2, 10, 2, 0, 2, 0, 0, 2),
        (4, 10, 2, 2, 2, 0, 0, 2),
        (5, 10, 4, 2, 4, 2, 0, 2),
        (8, 10, 6, 2, 6, 4, 0, 2),
        (10, 11, 8, 2, 7, 4, 1, 1),
        (11, 11, 8, 2, 7, 4, 1, 1),
        (12, 12, 10, 2, 9, 4, 1, 2),
    ]
    events = [dict(zip(r.IO, (*row[:7], 0, 0, 0, 0, row[7]), strict=True)) for row in samples]
    leases = [dict(zip(r.LEASES, row, strict=True)) for row in
              [(4, 2, 213, 3, 4, 0), (4, 3, 213, 3, 4, 0), (4, 4, 213, 3, 4, 1)]]
    return events, leases


def trace():
    a = (290, 10, 1)
    b = (291, 10, 2)
    c = (288, 10, 3)
    d = (289, 10, 4)
    e = (290, 10, 5)
    f = (291, 10, 6)
    g = (290, 11, 1)
    zero = (0, 0, 0)
    owners = [(zero, zero), (a, zero), (a, b), (a, b), (c, b), (c, d), (c, d), (e, d), (e, f),
              (g, f), (g, f), ((290, 12, 1), (291, 12, 2))]
    rows = []
    for t, (first, second) in enumerate(owners, 1):
        source = 213 if t in (5, 6) else 214
        paged = t in (3, 4, 6, 9, 12)
        mask = (0, 1, 2, 0, 1, 2, 0, 1, 2, 1, 0, 3)[t-1]
        epoch = (0, 10, 10, 10, 10, 10, 10, 10, 10, 11, 11, 12)[t-1]
        rows.append(dict(zip(r.COLUMNS, (t, source, epoch, mask, int(paged), (t-1) % 2, 2*t,
                                         4 if t == 3 else t, 2 if t == 3 else 1, 1, 101, 102, *first, *second,
                                         500+t if paged else source, source, 2), strict=True)))
    return rows


def csv_bytes(fields, rows):
    return (",".join(fields)+"\n"+"".join(",".join(str(row[key]) for key in fields)+"\n" for row in rows)).encode()


class RevisitModel(unittest.TestCase):
    def test_pair_permutation_preserves_each_corner(self):
        indices = np.array([[4, 2, 1], [2, 4, 3], [4, 1, 5]], "<u4")
        records = np.column_stack((np.arange(3, dtype="<u4"), indices))[[2, 0, 1]]
        self.assertEqual(r.writer_map(records.tobytes(), indices), np.array([2, 3, 1], "<u4").tobytes())
        for row, col, value in ((0, 0, 0), (0, 0, 3), (0, 3, 4)):
            broken = records.copy()
            broken[row, col] = value
            with self.assertRaises(ValueError):
                r.writer_map(broken.tobytes(), indices)
        with self.assertRaises(ValueError):
            r.writer_map(records.tobytes()[:-1], indices)

    def test_actual_cold_hits_and_quarantine(self):
        events, leases = checkpoints()
        self.assertEqual(r.audit_io(events, leases), [0, 10, 11, 12])
        for k, field, value in [(1, "hits", 0), (2, "evicted", 0), (3, "submitted", 4), (4, "corrupt", 0),
                                (5, "submitted", 9), (6, "epoch", 11), (6, "inFlight", 1)]:
            wrong = copy.deepcopy(events)
            wrong[k][field] = value
            with self.subTest(field=field), self.assertRaises(ValueError):
                r.audit_io(wrong, leases)

    def test_refuse_overwrite_until_last_reader(self):
        events, leases = checkpoints()
        for k, field, value in [(0, "submitted", 3), (1, "admitted", 1), (1, "nextMesh", 214),
                                (1, "request1", 7), (2, "collected", 3), (2, "admitted", 0)]:
            bad = copy.deepcopy(leases)
            bad[k][field] = value
            with self.assertRaises(ValueError):
                r.audit_io(events, bad)

    def test_order_and_physical_generations(self):
        rows = trace()
        epochs = r.audit_io(*checkpoints())
        observed = r.replay_owners(rows, epochs)
        self.assertEqual(observed[9], ((290, 11, 1), (291, 10, 6)))
        for tick, field, value in [(2, "paged", 1), (3, "pending", 1), (4, "indexId", 503),
                                   (5, "completion", 8), (5, "page1", 289), (6, "pool0", 103),
                                   (7, "paged", 1), (8, "request0", 1), (9, "indexId", 214),
                                   (10, "epoch1", 11), (11, "paged", 1), (12, "uploads", 1),
                                   (12, "epoch", 11), (12, "slot", 0)]:
            bad = copy.deepcopy(rows)
            bad[tick-1][field] = value
            with self.subTest(tick=tick, field=field), self.assertRaises(ValueError):
                r.replay_owners(bad, epochs)
        with self.assertRaises(ValueError):
            r.replay_owners(rows[:-1], epochs)

    def test_csv_is_bounded_and_unambiguous(self):
        self.assertEqual(r.numeric_csv(b"a,b\n0,3\n", ["a", "b"]), [dict(a=0, b=3)])
        for data in (b"a,a\n0,1", b"a,b\n-2,0", b"a,b\n01,0", b"a,b\n1,2,3",
                     b"a,b\n18446744073709551616,0"):
            with self.assertRaises(ValueError):
                r.numeric_csv(data, ["a", "b"])

    def test_depth_rejects_clears_nonfinite_and_foreign_projection(self):
        bounds = dict(minDepth=.4, maxDepth=.8)
        for data in ([1,1,1,1], [1,.6,.6,1], [1,.6,float("nan"),1], [1,.39,.57,1]):
            with self.assertRaises(ValueError):
                r.depth_check(np.array(data, "<f4").tobytes(), bounds, 2, (2, 2))
        with self.assertRaises(ValueError):
            r.depth_check(bytes(15), bounds, 2, (2, 2))

    def test_replay_raw_stale_residue_writers_and_d32(self):
        events, leases = checkpoints()
        controls = {i:dict(indices=bytes([i]), writers=bytes([i+1]), minDepth=.4, maxDepth=.9)
                    for i in (213, 214)}
        pages = {i:bytes([i-256]) for i in (288, 289, 290, 291)}
        inputs = dict(controls=controls, pages=pages)
        rows = trace()
        with tempfile.TemporaryDirectory() as work:
            base = Path(work).resolve()
            (base/"io.csv").write_bytes(csv_bytes(r.IO, events))
            (base/"leases.csv").write_bytes(csv_bytes(r.LEASES, leases))
            (base/"frames.csv").write_bytes(csv_bytes(r.COLUMNS, rows))
            for row in rows:
                name = str(row["tick"])
                i = row["mesh"]
                (base/(name+".r32")).write_bytes(controls[i]["indices"])
                (base/(name+".d32")).write_bytes(np.array([1., .45, .66 if i==214 else .75, 1.], "<f4").tobytes())
                if row["paged"]:
                    (base/(name+".writers")).write_bytes(controls[i]["writers"])
                for slot in (0, 1):
                    page = row["page"+str(slot)]
                    if page:
                        (base/f"{name}.{slot}.page").write_bytes(pages[page].ljust(r.SIZE, b"\0"))
            real = r.depth_check
            with patch.object(r, "depth_check", side_effect=lambda raw, control, n: real(raw, control, n, (2, 2))):
                self.assertEqual(r.validate_files(base, inputs)["selected"], [3, 4, 6, 9, 12])
                for filename, other in (("3.writers", "6.writers"), ("7.r32", "6.r32"),
                                        ("8.1.page", "9.1.page"), ("10.d32", "5.d32")):
                    item = base/filename
                    original = item.read_bytes()
                    item.write_bytes((base/other).read_bytes())
                    with self.subTest(filename=filename), self.assertRaises(ValueError):
                        r.validate_files(base, inputs)
                    item.write_bytes(original)
                (base/"11.writers").write_bytes(b"spurious")
                with self.assertRaises(ValueError):
                    r.validate_files(base, inputs)


if __name__ == "__main__":
    unittest.main()
