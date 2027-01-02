import struct
import tempfile
import unittest
from pathlib import Path

import measure as lab


def example(mode):
    data = [0]*64
    trace = mode == "trace"
    if trace:
        data[:4] = [270,0,147,3]
    for n,region in enumerate(lab.ROIS):
        x,y,r,b = lab.contact.ROIS[region]
        hits = (95,12,50,0,0)[n]
        misses = 5 if n == 0 else 1
        data[8+n*4:12+n*4] = [(r-x)*(b-y),hits+misses,hits if trace else 0,misses if trace else 0]
    return data


def row(mode,**changes):
    data = example(mode)
    for k,v in changes.items():
        data[int(k)] = v
    return "RVX_RETRACE 180 1 240 " + " ".join(str(v) for v in data)


class RetraceChecks(unittest.TestCase):
    def test_staging_refuses_a_non_lab_path(self):
        with tempfile.TemporaryDirectory() as folder:
            with self.assertRaises(ValueError):
                lab.stage_independent(Path(folder).resolve(),{},Path(),Path(),{})

    def test_ordinary_host(self):
        self.assertIsNone(lab.check_counters("ready",10,"private"))
        with self.assertRaises(ValueError):
            lab.check_counters(row("trace"),180,"stock")

    def test_eligibility_and_workload(self):
        copy = lab.check_counters(row("copy"),180,"copy")
        trace = lab.check_counters(row("trace"),180,"trace")
        self.assertEqual(copy["rays"],0)
        self.assertEqual(trace["rays"],270)
        self.assertEqual(trace["regions"]["hearth"]["eligible"],copy["regions"]["hearth"]["eligible"])
        self.assertEqual(trace["regions"]["mirror"]["applied"],50)

    def test_invalid_gpu_evidence(self):
        for key,value in ((0,0),(1,1),(2,1024),(3,400),(3,147),(4,2),(7,1),(8,1),(9,23),
                          (10,99),(11,0),(12,12),(14,0),(28,1),(63,1),(30,2**32)):
            with self.subTest(key=key),self.assertRaises(ValueError):
                lab.check_counters(row("trace",**{str(key):value}),180,"trace")
        with self.assertRaises(ValueError):
            lab.check_counters(row("copy",**{"0":1}),180,"copy")

    def test_bound_mask_and_nonlaunch(self):
        data = [0]*64
        data[:4] = [2,0,1,0]
        for i,key in enumerate(lab.ROIS):
            x,y,r,b = lab.contact.ROIS[key]
            data[8+i*4] = (r-x)*(b-y)
        data[9:12] = [3,1,1]
        data[28] = 1
        meta = lab.check_counters("RVX_RETRACE 180 1 240 "+" ".join(map(str,data)),180,"trace")
        prefix = struct.pack("<3Q64I",180,1,240,*data)
        raw = prefix+bytes([0x32,4])+bytes(1843198)
        self.assertEqual(lab.unpack_mask(raw,meta,"trace")[0,:4].tolist(),[2,3,4,0])
        for wrong in (raw[1:],raw[:-1]+bytes([2]),bytes(len(raw)),prefix+bytes([0x32,1])+bytes(1843198)):
            with self.assertRaises(ValueError):
                lab.unpack_mask(wrong,meta,"trace")

    def test_incomplete_or_replayed_capture(self):
        line = row("trace")
        for log in ("",line[:-2],line+" 0",line+"\n"+line,line.replace(" 180 "," 179 "),
                    line.replace(" 240 "," 0 "),line.replace(" 1 "," -1 ",1)):
            with self.assertRaises(ValueError):
                lab.check_counters(log,180,"trace")

    def test_launcher_rejects_mode_or_view_drift_before_staging(self):
        for arm,moving in (("other",False),("trace",True)):
            with self.assertRaises(ValueError):
                lab.finish.launch(Path(),Path(),"dx12",120,moving,True,True,label="-"+arm,
                                  production=True,retrace=arm)

    def test_gate_cannot_trade_mirror_for_hearth(self):
        runs = {a:dict(receipt=dict(rays=2,hits=1),fromPrivate=dict(mae=0),fromStock=dict(mae=0),
                       telemetry=lab.check_counters(row(a),180,a) if a in ("trace","copy") else None)
                for a in lab.ARMS}
        regions = {k:dict(deltaMae=-2) for k in lab.contact.ROIS}
        self.assertTrue(lab.qualify(runs,regions)["passed"])
        regions["mirror"]["deltaMae"] = 10
        self.assertFalse(lab.qualify(runs,regions)["passed"])
        runs["copy"]["telemetry"]["regions"]["floor"]["eligible"] += 1
        with self.assertRaises(ValueError):
            lab.qualify(runs,regions)


if __name__ == "__main__":
    unittest.main()
