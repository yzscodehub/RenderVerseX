"""Synthetic deterministic replay checks. No GPU, build, or fixture writes."""
import importlib.util
import json
from pathlib import Path
import unittest
from unittest.mock import patch

import numpy as np

import schedule as s


def inputs():
    path = s.HERE.parents[1] / "Hybrid/host.py"
    spec = importlib.util.spec_from_file_location("recovery_hybrid",path)
    hybrid = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(hybrid)
    runner = s.ROOT / s.RUNNER
    sample = s.ROOT / s.SAMPLE
    return ((runner,hybrid.transform(runner,runner.read_text("utf-8-sig"))),
            (sample,sample.read_text("utf-8-sig")))


CAMERA = dict(id="hero",position=[5.105184, .731066, -2.317891],target=[4.143392, .805473, -2.054414],
              verticalFieldOfViewDegrees=58.715508,nearPlane=.01,farPlane=100)
TOUR = s.events.TOUR.read_bytes()
POSES = {key:s.events.pose(CAMERA,json.loads(TOUR)["tour"],key) for key in (0,120,360)}


def simulate(event, end, fault=None):
    moving = event in ("mark","cut","warmcut")
    at = 6 if event.startswith("warm") else 118
    declared = 120 if end <= 120 else 360
    lines, data = [], bytearray()
    def emit(tag,**record):
        lines.append("RVX_COAT_"+tag+" "+json.dumps(record))
    def jitter(n):
        return s.events.JITTER[(n-at if moving and n >= at else n-1) % 8]
    for n in range(1,end+1):
        cut = 2+int(moving and n >= at)
        scene = 3+int(not moving and n >= at)
        if fault == "late-settle" and n >= at+1:
            scene += 1
        if fault == "stale" and n == at:
            scene -= 1
        if not (fault=="missing" and n==15):
            emit("FRAME",mode=event,tick=n,sceneRevision=scene,cameraCutRevision=cut,frame=n+18)
        key = (360 if event=="cut" and n<118 else 120) if moving else 0
        eye,target,base = POSES[key]
        if moving:
            emit("CAMERA",mode=event,tick=n,declaredTick=declared,evaluatedTick=key,
                 position=list(eye),target=list(target),cutBefore=cut-int(n==at),cutAfter=cut)
        elif n == at:
            entities = []
            for m in range(58,65):
                a = np.float32([.634814978,0,-.151440993 if m<60 else -.195609003])
                b = a+np.float32([0,0,.8])
                entities.append(dict(entity=m+3,mesh=m,before=a.tolist(),after=b.tolist(),
                                     revisionBefore=1,revisionAfter=2))
            emit("OBJECT",tick=118 if fault=="wrong-trigger" else at,delta=[0,0,.8],entities=entities)
        vp = base.copy()
        vp[:2] -= (np.array(jitter(n))/[1280,720])[:,None]*base[3]
        if fault=="wrong-vp" and n==1:
            vp[0,1] += .005
        if fault=="wrong-phase" and n==at:
            vp[0] += base[3]/1280
        data.extend(s.events.RECORD.pack(n+18,n-1,*vp.T.flat,*np.linalg.inv(vp).T.flat,*eye,1000,2560,1440,4,
                                         ((n-1)^(2603*0x9e3779b9))&0xffffffff))
    frame = end+18
    jump = moving and end == at
    pp = dict(historyCommitted=True,historySampled=not jump,historyResetReasons=816 if jump else 0,
              currentJitterPixels=jitter(end),previousJitterPixels=jitter(end-1))
    if fault == "prior-jitter":
        pp["previousJitterPixels"] = jitter(end)
    diag = dict(renderSceneRequiredRevision=scene,renderSceneAppliedRevision=scene,activeCameraCutRevision=cut,
                diffuseGIFrameSequence=frame,diffuseGIHistoryFrameSequence=frame,diffuseGIHistoryCommitted=True,
                diffuseGIHistorySampled=fault=="stale-gi" or (end!=at and not (fault=="late-settle" and end==at+1)),
                postProcessActualExecution=pp)
    doc = dict(assetRoot="room",presentedFrameSequence=frame,renderDiagnostics=diag,
               visualContractReceipt=dict(captureTick=end,captureCarryingFrameSequence=frame,
                                          deterministicSeed=2603,captureSceneRevision=scene))
    manifest = dict(samples=[dict(id="authored-living-room",cameraBookmarks=[CAMERA])])
    files = {"sample.json":json.dumps(doc).encode(),"renderverse-samples.json":json.dumps(manifest).encode(),
             "Scene.json":TOUR,"camera.bin":bytes(data)}
    with patch.object(Path,"read_bytes",lambda p:files[p.name]), patch.object(Path,"read_text",return_value="\n".join(lines)):
        return s.verify(Path("recovery"),frame,end,2603,event)


class RecoveryTests(unittest.TestCase):
    def test_private_transform(self):
        runner,sample = inputs()
        app = s.transform(*runner)
        scene = s.transform(*sample)
        self.assertEqual(app.count("cameras->MarkCut(camera)"),1)
        self.assertIn('RecoveryKey(coatEvent == "cut", hybridTick)',app)
        self.assertIn("RecoveryEndpoint(hybridDeclared,hybridEnd)",app)
        self.assertIn("++CoatEvent::objectTick == CoatEvent::trigger",scene)
        self.assertIn('<< objectTick << R"(,"delta":',scene)
        self.assertNotIn('{"tick":118,"delta"',scene)
        self.assertIn("!d.diffuseGIHistorySampled && d.diffuseGIHistoryCommitted",app)
        self.assertIn('if (!resetCapture)',app)
        for path,text in (runner,sample):
            for bad in ("",text+text,s.transform(path,text)):
                with self.assertRaises(ValueError):
                    s.transform(path,bad)
        with self.assertRaises(ValueError):
            s.transform(runner[0],runner[0].read_text("utf-8-sig"))

    def test_matched_sensors(self):
        self.assertEqual(s.ENDPOINTS,(117,118,119,120,122,126,130,134,142))
        self.assertEqual(set(s.EVENTS),{"mark","cut","object","warmcut","warmobject"})
        for end in s.ENDPOINTS:
            rows = {event:simulate(event,end) for event in s.EVENTS}
            self.assertEqual(rows["object"]["vp"],rows["warmobject"]["vp"])
            self.assertEqual(len(rows["warmobject"]["frames"]),end)
            self.assertEqual(rows["warmobject"]["objects"][0]["tick"],6)
            self.assertEqual(rows["warmcut"]["stamps"][-1]["evaluatedTick"],120)
            if end >= 118:
                self.assertEqual(rows["cut"]["vp"],rows["warmcut"]["vp"])
                self.assertEqual(rows["mark"]["vp"],rows["warmcut"]["vp"])
                self.assertEqual(rows["object"]["objects"][0]["entities"],
                                 rows["warmobject"]["objects"][0]["entities"])
            else:
                self.assertNotEqual(rows["cut"]["vp"],rows["warmcut"]["vp"])
                self.assertFalse(rows["object"]["objects"])
        self.assertNotEqual(s.phase("cut",117),s.phase("warmcut",117))
        self.assertEqual(s.phase("cut",118),s.phase("warmcut",118))

    def test_followup_scene_update(self):
        row = simulate("object",119,"late-settle")
        self.assertEqual([r["sceneRevision"] for r in row["frames"][-3:]],[3,4,5])

    def test_reject_stale_evidence(self):
        for event,end,fault in (("cut",118,"stale-gi"),("object",118,"stale-gi"),("warmcut",122,"wrong-phase"),
                                ("warmobject",134,"stale"),("cut",142,"wrong-vp"),("object",120,"missing"),
                                ("warmobject",126,"wrong-trigger"),("mark",118,"prior-jitter"),
                                ("object",121,None),("unknown",120,None)):
            with self.subTest(event=event,end=end,fault=fault), self.assertRaises(ValueError):
                simulate(event,end,fault)


if __name__ == "__main__":
    unittest.main()
