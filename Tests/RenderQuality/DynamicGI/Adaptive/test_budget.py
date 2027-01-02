"""CPU-only checks. No build, shader cook or device is needed."""
from pathlib import Path
import unittest
from unittest.mock import mock_open, patch

from budget import COLUMNS, epoch, validate, RAY, TAA, shader
from build_adaptive import ROOT, UNITS, transform


def records(count=68, change=None, adaptive=True):
    result = []
    mass = 0
    for i in range(count):
        if i == change:
            mass = 0
        n = 1 if adaptive and mass >= 256 else 4
        result.append(dict(frame=8101+i, tick=201+i, seed=41, adaptive=int(adaptive),
                           environment=int(i>0), point=int(i>0 and i!=change), motion=int(i==change),
                           before=mass, n=n, after=min(1024,mass+n), ns=500+i))
        mass = result[-1]["after"]
    return result


class BudgetTests(unittest.TestCase):
    def test_reset_tick_does_not_authorize_carrying_history_from_preroll(self):
        pre, first, second = records(3)
        pre["tick"] = 800
        first.update(tick=0, before=0, after=4)
        second.update(tick=1, before=4, after=8)
        def run():
            data = "".join(",".join(str(row[key]) for key in COLUMNS)+"\n" for row in (pre, first, second))
            with patch.object(Path, "open", mock_open(read_data=data)):
                return epoch(Path("."), second["frame"], 2, 41, True, [])
        with self.assertRaisesRegex(ValueError, "history carried"):
            run()
        first.update(environment=0, point=0)
        self.assertEqual(run()[1]["firstTick"], 0)
        first["tick"], second["tick"] = 1, 2
        with self.assertRaisesRegex(ValueError, "Unbound deterministic epoch"):
            run()

    def test_inputs(self):
        for name, *_ in UNITS:
            path = ROOT/name
            text = path.read_text(encoding="utf-8-sig")
            self.assertNotEqual(transform(path, text), text)
        for name in (RAY,TAA):
            text = (ROOT/"Source/Runtime/Render/Shaders"/name).read_text(encoding="utf-8-sig")
            self.assertNotEqual(shader(name,text),text)
            with self.assertRaises(ValueError):
                shader(name,text+text)

    def test_boundary_and_motion(self):
        rows = records(140,65)
        validate(rows,True)
        self.assertEqual([rows[i]["n"] for i in (63,64,65,128,129)],[4,1,4,4,1])
        validate(records(1200),True)
        validate(records(400,adaptive=False),False)

    def test_bad_evidence(self):
        for index,key,value in [(64,"frame",8180),(64,"ns",3),(23,"tick",4),(64,"seed",42),
                                (64,"before",252),(64,"n",4),(64,"motion",1),(64,"environment",0),
                                (63,"after",255),(64,"adaptive",0),(0,"point",1),(8,"point",0)]:
            rows = records()
            rows[index][key] = value
            with self.subTest(key=key), self.assertRaises(ValueError):
                validate(rows,True)
        with self.assertRaises(ValueError):
            validate([],False)

    def test_no_replacement(self):
        for n in (1,2,4):
            for i in range(n):
                lanes = [i if n==4 else (i*(1+2*((s>>2)&1))+(s&3))&3 for s in range(8)]
                if n<4:
                    self.assertEqual([lanes.count(x) for x in range(4)],[2]*4)
            for s in range(8):
                self.assertEqual(len({(i*(1+2*((s>>2)&1))+(s&3))&3 for i in range(n)}),n)

    def test_mass(self):
        values = [(4,3),(4,2),(1,11),(1,8)]
        total = mean = 0
        for n,value in values:
            old = min(total,1024-n)
            total = old+n
            mean = mean*(old/total) + value*(n/total)
        self.assertAlmostEqual(mean,sum(n*v for n,v in values)/sum(n for n,_ in values))


if __name__ == "__main__":
    unittest.main()
