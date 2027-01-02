"""In-memory phase coverage, binding and rejection checks."""
import json
from pathlib import Path
import unittest
from unittest.mock import patch

import verify_coverage as proof


def item(name, arm="edge", mode="both", workload=None):
    length = 240 if workload else 120
    result = dict(directory=name, arm=arm, policy="adaptive" if arm=="edge" else "fixed",
                  mode=mode, seed=2603, frame=length+90,
                  trajectory=dict(first=91,last=90+length,firstTick=0,lastTick=length-1))
    if workload:
        result["workload"] = workload
    return result


def ledgers(record,policy=1):
    adaptive = record["arm"] == "edge"
    trajectory = record["trajectory"]
    moving = {"jump":(119,), "sweep":range(60,100), "settle":range(20,60)}.get(record["mode"],())
    if record.get("workload") == "sweep":
        moving = range(100,140)
    present,edges,coverage = {},{},{}
    mass = 0
    for tick in range(trajectory["lastTick"]+1):
        frame = tick+91
        if tick in moving:
            mass = 0
        n = 1 if mass>=256 and adaptive else 4
        present[frame] = [tick,2603,int(adaptive),int(tick>0),int(tick>0 and tick not in moving),
                          int(tick in moving),mass,n,mass+n,10000+tick]
        mass += n
        receivers = 800+tick%8
        left,right = (9,0xfffffffe,0x55),(11,4,0x99)
        whole = (20,2,0xcc) if n==1 else (0,0,0)
        subset = (left if tick//8%2 else right) if n==1 and policy==1 else whole
        edges[frame] = [n,receivers,subset[0],n*receivers+subset[0],10000,9000,140,0]
        coverage[frame] = [policy,n,whole[0],subset[0],whole[1],subset[1],whole[2],subset[2]]
    return present,edges,coverage


def scenario():
    reference = item("full")
    report = dict(backend="vulkan",pilot=True,
                  evidence=[item(a+"-"+m,a,m) for a in proof.ARMS for m in proof.MODES],
                  timing=[item(w+str(i),a,workload=w) for w in ("static","sweep")
                          for i,a in enumerate(("fixed","edge","edge","fixed"))])
    return reference,report


class CoverageTests(unittest.TestCase):
    def setUp(self):
        self.row = item("both")
        self.ref = proof.join(self.row,0,*ledgers(self.row,0))
        self.phases,errors = proof.reference_by_phase(self.ref)
        self.assertFalse(errors)
        self.active = proof.join(self.row,1,*ledgers(self.row))

    def test_wrapped_sum_and_complements(self):
        row = proof.compare(self.active,self.phases,True)
        self.assertTrue(row["passed"])
        self.assertEqual((row["activeTicks"],row["matchedPairs"]),(56,48))
        self.assertEqual(set(row["phasePairs"].values()),{6})

    def test_corrupt_fingerprints_and_receiver(self):
        r,w,s = self.active[64]
        for replacement in ((r+1,w,s),(r,(w[0]+1,*w[1:]),s),(r,w,(s[0],s[1]^1,s[2])),
                            (r,w,(s[0],s[1],s[2]^1)),self.active[72]):
            modified = dict(self.active)
            modified[64] = replacement
            self.assertFalse(proof.compare(modified,self.phases,True)["passed"])
        self.ref[64] = (r+1,w,w)
        self.assertTrue(proof.reference_by_phase(self.ref)[1])

    def test_inactive_and_partial_schedule(self):
        self.assertFalse(proof.compare({},self.phases,True)["passed"])
        self.assertTrue(proof.compare({},self.phases,False)["passed"])
        partial = {t:v for t,v in self.active.items() if t%8}
        self.assertFalse(proof.compare(partial,self.phases,True)["passed"])
        with self.assertRaises(ValueError):
            proof.reference_by_phase(partial)

    def test_bad_binding(self):
        for index,frame,column in ((0,91,0),(0,155,7),(1,155,2),(1,155,3),(2,155,0),(2,155,1),
                                   (2,91,4),(2,155,3)):
            ledgers_in = ledgers(self.row)
            ledgers_in[index][frame][column] += 1
            with self.subTest(index=index,frame=frame,column=column),self.assertRaises(ValueError):
                proof.join(self.row,1,*ledgers_in)

    def test_timing_tail_is_mandatory(self):
        r = item("timing",workload="sweep")
        logs = ledgers(r)
        self.assertGreater(len(proof.join(r,1,*logs)),0)
        del logs[2][330]
        with self.assertRaisesRegex(ValueError,"Missing deterministic"):
            proof.join(r,1,*logs)

    def test_strict_csv(self):
        row = b"91,1,4,0,0,0,0,0,0\n"
        self.assertEqual(proof.decode(row,"coverage.csv",9)[91][0],1)
        for data in (row+row,b"",b"0,2\n",row.replace(b"91",b"-3"),row.replace(b",4,",b",4294967296,")):
            with self.assertRaises(ValueError):
                proof.decode(data,"coverage.csv",9)

    def test_inventory(self):
        reference,report = scenario()
        self.assertEqual(len(proof.runs(report)),18)
        report["evidence"][1] = dict(report["evidence"][0])
        with self.assertRaises(ValueError):
            proof.runs(report)

    def test_audit_and_cross_run_diagnostics(self):
        reference,report = scenario()
        def fake(root,r,name,width):
            logs = ledgers(r,int(r["directory"]!="full"))
            return logs[("present.csv","edge.csv","coverage.csv").index(name)]
        with patch.object(proof,"records",fake):
            result = proof.audit(Path(__file__).parent,report,reference)
            self.assertTrue(result["passed"],result["errors"])
            self.assertEqual(len(result["runs"]),18)
            self.assertFalse(result["crossProgram"]["gating"])
            json.dumps(result,allow_nan=False)
            report["timing"][1]["trajectory"]["last"] -= 1
            result = proof.audit(Path(__file__).parent,report,reference)
            self.assertFalse(result["passed"])
            self.assertIn("static1",result["errors"][0])


if __name__ == "__main__":
    unittest.main()
