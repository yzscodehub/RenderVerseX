"""CPU-only adversarial checks for live requests, page residency and draw receipts."""
from hashlib import sha256
import unittest

import numpy as np

import run_live as live


def fixture(failed=False):
    info = dict(meshSha256="a"*64,directorySha256="b"*64)
    sizes = {245:65536,246:65536}
    triangle_ids = np.arange(128,dtype="<u4")
    indices = np.column_stack((triangle_ids,triangle_ids+1,triangle_ids+2))
    boxes = np.tile([2,0,.5,3,.1,.6],(live.LEAVES,1))
    boxes[0] = [0,0,.5,.1,.1,.6]
    src = live.Source(info,sizes,np.full(live.LEAVES,245),np.zeros(128,dtype=int),indices,boxes)
    mask = bytearray([255]*150)
    mask[0] = 254
    mask[-1] = 127
    region = dict(node=74,firstIndex=0,indexCount=384,omissions=mask.hex())
    event = dict(generation=1,issueFrame=42,tick=0,epoch=1,visible=[74],settledFrame=44,status="ready",
                 demand=[245],reads=[245],hits=[],failed=[],readBytes=65536,cacheBytes=65536,
                 bytes=1536,buffer=11,bufferSha256=sha256(indices).hexdigest(),ranges=[region])
    event.update(projection=np.eye(4).ravel().tolist(),worlds=[np.eye(4).ravel().tolist()])
    if failed:
        event.update(status="failed",failed=[245],cacheBytes=0,bytes=0,buffer=0,bufferSha256="",ranges=[])
    report = dict(**info,schema="RVX.Gorge.Live.v1",valid=True,mode="stream",pageBudget=38,meshSlot=1,meshGeneration=2,
                  sourceRevision=3,contentRevision=4,uploadCompletion=7,originalBuffer=10,frames=3,draws=3,
                  uploads=int(not failed),uploadedBytes=event["bytes"],peakAllocatedBytes=0 if failed else live.CAPACITY,
                  peakCacheBytes=event["cacheBytes"],requests=[event])
    frames,draws = [],[]
    for i in range(3):
        selected = i == 2 and not failed
        f = dict(frame=42+i,tick=i,completion=50+i,qualified=1,requested=1 if i else -1,
                 resident=1 if selected else -1,buffer=11 if selected else 0,draws=1,selected=int(selected))
        d = dict(frame=42+i,completion=50+i,node=74,mesh=211,materialSlot=5,meshSlot=1,meshGeneration=2,
                 inputCount=460416,submittedCount=384 if selected else 460416,firstIndex=0,originalBuffer=10,
                 boundBuffer=11 if selected else 10,decision="selected" if selected else "missing",
                 qualified=1,tick=i,page=f["requested"])
        frames.append(f)
        draws.append(d)
    return frames,draws,report,src,"stream",245 if failed else None


class LiveTests(unittest.TestCase):
    def test_request_must_use_the_exact_submitted_projection(self):
        raw = np.zeros(1,dtype=live.CAMERA)
        raw["frame"] = 30
        raw["tick"] = 27
        raw["values"][:] = np.eye(4)
        frames = {30:dict(tick=27)}
        args = [dict(issueFrame=30,projection=np.eye(4).ravel().tolist())]
        live.bind_views(raw.tobytes(),frames,args)
        self.assertEqual(len(frames[30]["viewHash"]),64)
        raw["values"][0,1,1,2] = .01
        with self.assertRaisesRegex(ValueError,"submitted"):
            live.bind_views(raw.tobytes(),frames,args)
        with self.assertRaisesRegex(ValueError,"Truncated"):
            live.bind_views(raw.tobytes()[:-1],frames,args)

    def test_ready_generation(self):
        args = fixture()
        frames,draws = live.trace(*args)
        summary = live.stats(frames,draws,args[2]["requests"])
        self.assertEqual(summary["activatedFrames"],1)
        self.assertEqual(summary["savedMainTriangles"],153344)
        control = dict(window=[dict(tick=1800)],evidence=[dict(telemetry=frames[44])],upload=args[2])
        self.assertEqual(live.fault_target(control),245)

    def test_pending_last_frame_does_not_supply_the_fault_page(self):
        args = fixture()
        frames,_ = live.trace(*args)
        ready = frames[44]
        pending = dict(ready,requested=2,resident=-1,selected=0)
        control = dict(window=[dict(tick=t) for t in (1798,1799,1800)],
                       evidence=[dict(telemetry=f) for f in (ready,ready,pending)],upload=args[2])
        self.assertEqual(live.fault_target(control),245)
        control["evidence"] = [dict(telemetry=pending)]*3
        with self.assertRaisesRegex(ValueError,"No active frames"):
            live.fault_target(control)

    def test_actual_projection_binds_both_success_and_failure(self):
        for failed in (True,False):
            args = fixture(failed)
            event = args[2]["requests"][0]
            event["projection"][0] = .1
            with self.assertRaisesRegex(ValueError,"projection"):
                live.trace(*args)

    def test_upload_attributed_to_publication(self):
        frames,draws,report,*_ = fixture()
        by_id = {f["frame"]:f for f in frames}
        subset = {44:by_id[44]}
        result = live.stats(subset,{44:{74:draws[-1]}},report["requests"])
        self.assertEqual(result["readBytes"],0)
        self.assertEqual(result["uploadedBytes"],1536)

    def test_source_no_reads(self):
        frames,draws,report,src,*_ = fixture()
        for f,d in zip(frames,draws,strict=True):
            f.update(requested=-1,resident=-1,buffer=0,selected=0)
            d.update(page=-1,boundBuffer=10,submittedCount=460416,decision="source")
        report.update(mode="source",pageBudget=0,requests=[],uploads=0,uploadedBytes=0,peakAllocatedBytes=0,peakCacheBytes=0)
        live.trace(frames,draws,report,src,"source")
        report["peakCacheBytes"] = 1
        with self.assertRaises(ValueError):
            live.trace(frames,draws,report,src,"source")

    def test_budget_binds_full_candidate_or_original(self):
        frames,draws,report,src,*_ = fixture()
        src.budget = 12
        with self.assertRaisesRegex(ValueError,"budget"):
            live.trace(frames,draws,report,src,"stream")
        report["pageBudget"] = 12
        live.trace(frames,draws,report,src,"stream")
        r = report["requests"][0]
        src.leaf_pages = np.arange(live.LEAVES)//32+245
        src.boxes[:400] = [0,0,.5,.1,.1,.6]
        r.update(demand=[],ranges=[],bytes=0,buffer=0,bufferSha256=sha256(b"").hexdigest())
        live.check_payload(r,src)
        src.budget = 38
        with self.assertRaisesRegex(ValueError,"projection"):
            live.check_payload(r,src)

    def test_fault_and_quarantine(self):
        args = fixture(True)
        frames,draws = live.trace(*args)
        item = dict(upload=args[2], evidence=[dict(telemetry=f,draws=list(draws[k].values())) for k,f in frames.items()])
        self.assertEqual(live.fallback_frames(item,245),[44])
        first = args[2]["requests"][0]
        next_request = dict(first,reads=[],readBytes=0)
        self.assertEqual(live.check_io([first,next_request],args[3],245),0)
        with self.assertRaisesRegex(ValueError,"retry"):
            live.check_io([first,first],args[3],245)
        draws[44][74]["boundBuffer"] = 11
        with self.assertRaises(ValueError):
            live.fallback_frames(item,245)

    def test_generation_fences(self):
        for i,k,v in ((0,"requested",1),(1,"resident",1),(2,"buffer",10),(2,"requested",2),
                      (2,"tick",0),(2,"selected",0),(2,"completion",51)):
            args = fixture()
            args[0][i][k] = v
            with self.subTest(i=i,k=k),self.assertRaises(ValueError):
                live.trace(*args)
        for k,v in (("generation",2),("issueFrame",43),("settledFrame",43),("epoch",0),
                    ("visible",[72]),("demand",[246]),("bufferSha256","0"*64),("reads",[])):
            args = fixture()
            args[2]["requests"][0][k] = v
            with self.subTest(k=k),self.assertRaises(ValueError):
                live.trace(*args)

    def test_stale_after_restart(self):
        frames,draws,report,src,mode,_ = fixture(True)
        frames[2].update(requested=-1,tick=0)
        draws[2].update(page=-1,tick=0)
        req = report["requests"][0]
        req.update(status="stale",failed=[],cacheBytes=65536)
        report.update(peakCacheBytes=65536)
        live.trace(frames,draws,report,src,mode)
        req["status"]="failed"
        with self.assertRaises(ValueError):
            live.trace(frames,draws,report,src,mode)

    def test_mask_range_and_bound_buffer(self):
        for k,v in (("node",72),("firstIndex",1),("indexCount",383),("omissions","ff"*150),
                    ("omissions","00"*150),("omissions","0"*299),("omissions","fe"+"ff"*149)):
            args = fixture()
            args[2]["requests"][0]["ranges"][0][k] = v
            with self.subTest(k=k),self.assertRaises(ValueError):
                live.trace(*args)
        for k,v in (("boundBuffer",10),("firstIndex",1),("submittedCount",460416),("meshGeneration",3)):
            args = fixture()
            args[1][-1][k] = v
            with self.subTest(k=k),self.assertRaises(ValueError):
                live.trace(*args)

    def test_lru_consumes_hits_before_misses(self):
        src = fixture()[3]
        src.sizes = {p:65536 for p in range(13)}
        first = dict(demand=list(range(12)),reads=list(range(12)),hits=[],failed=[],readBytes=12*65536,
                     cacheBytes=12*65536)
        second = dict(demand=[0,12],hits=[0],reads=[12],failed=[],readBytes=65536,cacheBytes=12*65536)
        last = dict(second,demand=[0,1],hits=[0],reads=[1])
        self.assertEqual(live.check_io([first,second,last],src,None),12*65536)
        with self.assertRaises(ValueError):
            live.check_io([first,second,dict(last,hits=[1],reads=[0])],src,None)


if __name__ == "__main__":
    unittest.main()
