"""Pure CPU tests for paired timestamp ordering and qualified attachment identity."""
from copy import deepcopy
from io import StringIO
import unittest

import benchmark as b


def timeline(bits=16,start=65525):
    rows = []
    for i in range(136):
        first = i%4 in (1,2)
        row = dict(tick=i+1,completion=440+i,frequency=1000000,bits=bits,visibilityFirst=int(first))
        order = ("id","resolve","forward") if first else ("forward","id","resolve")
        for key in order:
            row[key+"Begin"] = start%(1<<bits)
            start += {"forward":1000 if i<16 else 20 if first else 10,"id":5,"resolve":7}[key]
            row[key+"End"] = start%(1<<bits)
            start += 1
        rows.append(row)
    return rows


def identity():
    return dict(view="hero",mode="motion",adapter="test",files={"view.bin":"v"},
                audit=dict(width=2560,height=1440,covered=123,visible=123,triangles=456,materials={"11":123},
                           sha256=dict.fromkeys(b.study.HASHES,"a"*64)),
                correction=dict(packed="b"*64,corrected=12,uncertain=1,clipped=2,
                                nonuniformTriangles=1,badByCode=[0]*4))


class BenchmarkTests(unittest.TestCase):
    def test_order_gap_and_warmup(self):
        report = b.summarize(timeline())
        a,c = (report["orders"][k] for k in b.ORDERS)
        self.assertEqual((a["count"],c["count"]),(60,60))
        self.assertEqual((a["faster"],c["faster"]),(0,60))
        for key in ("mean","p50","p95"):
            self.assertAlmostEqual(a["delta"][key],.003)
            self.assertAlmostEqual(c["delta"][key],-.007)
            self.assertAlmostEqual(c["idToResolve"][key],.013)
            self.assertAlmostEqual(a["idResolveGap"][key],.001)

    def test_counter_wrap_and_unused_high_bits(self):
        for bits in (16,32,64):
            rows = timeline(bits,(1<<bits)-200)
            if bits<64:
                rows[40]["forwardEnd"] |= 1<<bits
            self.assertEqual(b.summarize(rows)["bits"],bits)

    def test_reversed_and_zero(self):
        for i in (16,17):
            for start,end in (("idBegin","idEnd"),("forwardBegin","forwardEnd"),("resolveBegin","resolveEnd")):
                rows = timeline()
                rows[i][start],rows[i][end] = rows[i][end],rows[i][start]
                with self.assertRaises(ValueError):
                    b.summarize(rows)
                rows[i][start] = rows[i][end]
                with self.assertRaises(ValueError):
                    b.summarize(rows)
        rows = timeline()
        rows[16]["resolveBegin"] = rows[16]["idEnd"]-1
        with self.assertRaises(ValueError):
            b.summarize(rows)

    def test_half_period_span(self):
        rows = timeline()
        row = rows[-1]
        for i,k in enumerate(b.COLUMNS[5:]):
            row[k] = (row["forwardBegin"]+i*7000)%65536
        with self.assertRaises(ValueError):
            b.summarize(rows)

    def test_missing_frame_or_foreign_schedule(self):
        with self.assertRaises(ValueError):
            b.summarize(timeline()[1:])
        for key,value in (("completion",450),("frequency",99),("bits",0),("visibilityFirst",1),("tick",16)):
            rows = timeline()
            rows[16][key] = value
            with self.subTest(key=key),self.assertRaises(ValueError):
                b.summarize(rows)

    def test_parse(self):
        header = ",".join(b.COLUMNS)+"\n"
        row = timeline()[0]
        raw = header+",".join(str(row[k]) for k in b.COLUMNS)+"\n"
        self.assertEqual(b.parse(StringIO(raw)),timeline()[:1])
        for invalid in (raw[1:],raw+",1",header+"a,b",raw.replace("440","-1")):
            with self.assertRaises(ValueError):
                b.parse(StringIO(invalid))

    def test_every_identity(self):
        old = identity()
        self.assertFalse(b.differences(old,deepcopy(old)))
        for key in b.study.HASHES:
            changed = deepcopy(old)
            changed["audit"]["sha256"][key] = "f"*64
            self.assertEqual(b.differences(old,changed),[key])
        changed = deepcopy(old)
        changed["correction"]["packed"]="x"
        changed["adapter"]="another"
        changed["files"]["view.bin"]="foreign"
        changed["audit"]["triangles"]+=1
        self.assertEqual(set(b.differences(old,changed)),{"grid.packed","adapter","view.bin","triangles"})


class BackgroundChecks(unittest.TestCase):
    def test_only_equal_view_and_reversed_pairs(self):
        series = []
        for i,mode in enumerate(("write","discard","discard","write")):
            trial = dict(background=mode,view="hero",trial=i,adapter="test",files={"view.bin":"same"})
            group = dict(count=60,resolve=dict(mean=i),forward=dict(mean=2),id=dict(mean=1),
                         idToResolve=dict(mean=i+1),delta=dict(mean=i-1))
            trial["timing"] = dict(orders=dict(forwardFirst=group,visibilityFirst=group))
            series.append(trial)
        pairs = b.background_pairs(series)
        self.assertEqual([r["orders"]["forwardFirst"]["resolve"] for r in pairs],[1,-1])
        for key in ("view","adapter","background","trial"):
            changed = deepcopy(series)
            changed[2][key] = "different"
            with self.assertRaises(ValueError):
                b.background_pairs(changed)


if __name__=="__main__":
    unittest.main()
