"""In-memory checks for the private authored-room event hooks and journal."""
import importlib.util
import json
from pathlib import Path
import unittest
from unittest.mock import patch

import numpy as np

import events as e


def hybrid():
    path = e.HERE.parent / "Hybrid/host.py"
    spec = importlib.util.spec_from_file_location("events_hybrid", path)
    host = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(host)
    return host


class EventTests(unittest.TestCase):
    def test_replay_overlays(self):
        host = hybrid()
        runner = e.ROOT / e.RUNNER
        scene = e.ROOT / e.SAMPLE
        text = runner.read_text("utf-8-sig")
        with self.assertRaises(ValueError):
            e.transform(runner, text)
        changed = e.transform(runner, host.transform(runner, text))
        self.assertEqual(changed.count("cameras->MarkCut(camera)"), 1)
        self.assertLess(changed.index("if (coatJump) markCut = true;"), changed.index("cameras->MarkCut(camera)"))
        self.assertIn("id.sceneRevision != accepted.requiredSceneRevision", changed)
        self.assertIn("!d.diffuseGIHistorySampled && d.diffuseGIHistoryCommitted", changed)
        self.assertIn("if (!resetCapture)", changed)
        self.assertIn("RVX_HYBRID_CAMERA ", changed)
        authored = e.transform(scene, scene.read_text("utf-8-sig"))
        self.assertIn("++CoatEvent::objectTick == 118u", authored)
        self.assertEqual(authored.count("CoatEvent::MoveTable("), 1)
        for path, result in ((scene, authored), (runner, changed), (scene, ""), (runner, "")):
            with self.assertRaises(ValueError):
                e.transform(path, result)

    def fixture(self, event, tick, fault=None):
        camera = dict(id="hero",position=[5.105184, .731066, -2.317891],target=[4.143392, .805473, -2.054414],
                      verticalFieldOfViewDegrees=58.715508, nearPlane=.01, farPlane=100)
        tour = json.loads(e.TOUR.read_bytes())["tour"]
        poses = {n:e.pose(camera,tour,n) for n in (0,120,360)}
        lines, raw = [], bytearray()
        def emit(kind, **values):
            lines.append("RVX_COAT_"+kind+" "+json.dumps(values))
        declared = 360 if tick == 360 else 120
        for n in range(1,tick+1):
            cut = event != "object" and n >= 118
            revision = 3 + int(event == "object" and n >= 118) + int(event == "object" and n >= 119)
            if fault == "staleScene":
                revision = 3
            key = 0 if event == "object" else 480-declared if event == "cut" and n < 118 else declared
            eye, target, matrix = poses[key]
            if n in (1,117,118,119,tick):
                emit("FRAME",tick=n,frame=n+20,mode=event,cameraCutRevision=2+cut,sceneRevision=revision)
                if event != "object":
                    emit("CAMERA",tick=n,declaredTick=declared,mode=event,evaluatedTick=key,position=list(eye),
                         target=list(target),cutBefore=2+int(n>118),cutAfter=2+cut)
            vp = matrix.copy()
            phase = (n-(118 if cut else 1)) % 8
            if fault == "wrongPhase" and n == 118:
                phase = 5
            vp[:2] -= (np.array(e.JITTER[phase])/[1280,720])[:,None]*matrix[3]
            if fault == "wrongFirstVP" and n == 1:
                vp[0,0] += .008
            raw.extend(e.RECORD.pack(n+20,n-1,*vp.T.flat,*np.linalg.inv(vp).T.flat,*eye,1000,2560,1440,4,
                                     ((n-1)^(2603*0x9e3779b9))&0xffffffff))
        if event == "object" and tick >= 118:
            emit("OBJECT",tick=118,delta=[0,0,.8],entities=[
                dict(mesh=m,entity=m,before=[1,0,0],after=[1,0,.8],revisionBefore=1,revisionAfter=2)
                for m in range(58,65)])
        doc = dict(assetRoot="room",presentedFrameSequence=tick+20,
                   visualContractReceipt=dict(captureTick=tick,deterministicSeed=2603,
                                              captureCarryingFrameSequence=tick+20,captureSceneRevision=revision),
                   renderDiagnostics=dict(activeCameraCutRevision=2+cut,renderSceneAppliedRevision=revision,
                                          renderSceneRequiredRevision=revision))
        manifest = dict(samples=[dict(id="authored-living-room",cameraBookmarks=[camera])])
        files = {"camera.bin":bytes(raw), "sample.json":json.dumps(doc).encode(),
                 "renderverse-samples.json":json.dumps(manifest).encode(), "Scene.json":e.TOUR.read_bytes()}
        with patch.object(Path, "read_bytes", lambda p:files[p.name]), patch.object(Path, "read_text", return_value="\n".join(lines)):
            return e.verify(Path("case"),tick+20,tick,2603,event)

    def test_jump_mark_and_settle(self):
        for tick in (118,119,120,360):
            self.assertGreater(self.fixture("cut",tick)["travel"], .1)
            self.assertEqual(self.fixture("mark",tick)["travel"], 0)
        for tick in (117,118,119,120):
            self.assertEqual(len(self.fixture("object",tick)["objects"]), int(tick >= 118))

    def test_reject_bad_first_frame_wrong_reset_and_unpublished_object(self):
        for event,fault in (("cut","wrongFirstVP"),("mark","wrongPhase"),("object","staleScene")):
            with self.assertRaises(ValueError):
                self.fixture(event,120,fault)


if __name__ == "__main__":
    unittest.main()
