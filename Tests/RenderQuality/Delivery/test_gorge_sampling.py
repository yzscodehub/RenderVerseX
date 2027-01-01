"""Small synthetic readbacks for the six-arm sampling contract."""
from copy import deepcopy
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import numpy as np

import gorge_sampling as audit


def window(arm):
    mask = audit.ARMS[arm]
    shared = bool(mask & 2)
    rows = []
    for i,tick in enumerate(audit.TICKS):
        frame = tick+mask*10
        rays = 190 if shared else 400
        sampling = dict(version=1,flags=mask,samples=1,segmentLimit=64,tracedReceivers=60 if shared else 150,
                        sharedReceivers=90 if shared else 0,maskCandidates=100+mask,
                        fastMaskCandidates=70 if mask & 1 else 0,ignoredMaskCandidates=15+mask)
        scene = dict(materials=887,textures=42,indexBuffers=267,uvBuffers=267,normalBuffers=267,tangentBuffers=264,
                     tablesReused=True,directionalCount=1,pointCount=0,spotCount=0,lightContentKey=2**63+7,
                     receivers=150,lightEvaluations=30,shadowRays=20,shadowVisible=15,shadowTruncated=0,
                     litReflections=False,sampling=sampling)
        gi = dict(featureId=13,requested=True,completed=True,frameSequence=frame,historyFrameSequence=frame,
                  historySampled=True,historyCommitted=True,rays=rays,hits=rays-45,reflectedRays=0,
                  invalidSamples=0,failureMask=0,exposureStateContentHash=12345+i)
        rows.append(dict(tick=tick,requestId=i+1,frameSequence=frame,cameraIdentity=1,jitterX=.125*i,jitterY=-.25,
                         historySampled=True,historyCommitted=True,historyResetReasons=0,stationaryRasterCoverage=False,
                         submission={"executedTier":"Direct"},visibleObjects=301,opaqueDraws=301,shadowDraws=778,
                         localShadowDraws=0,transparentDraws=0,vegetationVelocityDraws=120,taaExecuted=True,
                         aoExecuted=True,aoConsumed=True,iblExecuted=True,fallbackUsed=False,sceneGIRequest="diffuse",
                         sceneGISamples=1,sceneGISamplingFlags=mask,sceneGI=scene,diffuseGI=gi,
                         drawPlanHash=mask,executedObjectIdHash=frame))
    return dict(run=arm,frames=rows,sourceCommit="a"*40,shaderFixtureSha256="b"*64,shaderInventorySha256="c"*64,
                assets={"rainfall-gorge":"d"*64},route={"elapsedSeconds":15},profileHash=444,
                finalRasterWork={"vegetationVelocityDraws":120},passes={4:["GBufferPass"],13:[str(mask)]})


def rgb(state, row):
    image = np.full((10,20,3),row["tick"]-890,np.uint8)
    image[:,:5] += 100
    return image


class Sampling(unittest.TestCase):
    def setUp(self):
        self.runs = {arm:window(arm) for arm in audit.ARMS}

    def test_exact_labels_and_explicit_registered_reruns(self):
        self.assertEqual(audit.ARMS,dict(full=4,compare=13,alpha=5,shared=6,both=7,**{"compare-shared":15}))
        default = audit.selected_runs("sample05","dx12",[])
        option = "full=sample05-window-full-dx12-r2"
        explicit = audit.selected_runs("sample05","dx12",[option])
        self.assertEqual(explicit,default | {"full":default["full"]+"-r2"})
        self.assertEqual(default["compare-shared"],"sample05-window-compare-shared-dx12")
        for wrong in ([option,option],["missing=tag"],["full=../sample05-window-full-dx12"],
                      ["shared=sample05-window-compare-shared-dx12"],["both=sample05-window-both-vulkan"],
                      ["full=sample05-window-full-dx12-r0"]):
            with self.subTest(wrong=wrong), self.assertRaises(ValueError):
                audit.selected_runs("sample05","dx12",wrong)

    def test_registered_command_and_receipt_must_match_the_selected_arm(self):
        run = "sample05-window-compare-shared-vulkan-r1"
        command = (f"& ./Samples/RenderVerseSamples/Tools/CaptureRealScenes.ps1 -RunId {run} "
                   "-BuildDir build/win_x64_release -Preset win_x64_release -Configuration Release -Backend vulkan "
                   "-Scenes rainfall-gorge -ShowcaseProfile realtime -Pipelines deferred -RenderPath direct "
                   "-View walkthrough -CaptureTick 900 -Width 2560 -Height 1440 -BorderlessWindow "
                   "-SceneGI diffuse -SceneGISamples 1 -CaptureWindow 3 -SceneGIMask compare -SceneGIProbes")
        study = dict(backend="vulkan",runId=run,view="walkthrough",renderPath="direct",sceneGI="diffuse",
                     sceneGISamples=1,sceneGISamplingFlags=15,captureTick=900,captureWindow=3,
                     showcaseProfile="realtime",preset=audit.matrix.PRESET,configuration="Release",
                     visualApproval=False,width=2560,height=1440)
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp).resolve()
            folder = root/run
            folder.mkdir()
            path = folder/"study.json"
            path.write_text(json.dumps(study),encoding="utf8")
            artifact = path.relative_to(root).as_posix()
            task = dict(id=run,required=True,command=command,expectedArtifact=artifact)
            receipt = dict(verificationId=run,command=command,artifact=artifact,result="passed",exitCode=0,
                           artifactSha256=audit.digest(path.read_bytes()))
            ledger = dict(features=[dict(id="gfx-24",verification=[task],evidence=[receipt])])
            with patch.object(audit.scene,"CAPTURES",root), patch.object(audit.scene,"ROOT",root), \
                    patch.object(audit.history,"ROOT",root):
                def read():
                    return audit.study_for(run,"vulkan","compare-shared",ledger)
                self.assertEqual(read(),(folder,study,receipt["artifactSha256"]))
                for updates in (dict(exitCode=1),dict(result="failed"),dict(artifactSha256="a"*64)):
                    with patch.dict(receipt,updates), self.assertRaises(ValueError):
                        read()
                wrong = command+" -SceneGIMaskAudit"
                with patch.dict(task,command=wrong), patch.dict(receipt,command=wrong), self.assertRaises(ValueError):
                    read()
                path.write_text("{}",encoding="utf8")
                with self.assertRaises(ValueError):
                    read()

    def test_per_frame_dispatch_and_light_evidence(self):
        for arm,run in self.runs.items():
            audit.validate_frames(run["frames"],arm)
        rows = self.runs["both"]["frames"]
        row = rows[1]
        stats = row["sceneGI"]
        for owner,changes in ((row,dict(tick=900)),(row,dict(vegetationVelocityDraws=0)),
                (row,dict(historySampled=1)),(row,dict(sceneGISamplingFlags=15)),
                (stats,dict(textures=43)),(stats,dict(lightContentKey=8)),(stats,dict(shadowVisible=0)),
                (stats["sampling"],dict(flags=15)),(stats["sampling"],dict(fastMaskCandidates=999)),
                (stats["sampling"],dict(ignoredMaskCandidates=True)),(stats["sampling"],dict(sharedReceivers=91)),
                (stats["sampling"],dict(segmentLimit=63)),(row["diffuseGI"],dict(hits=114)),
                (row["diffuseGI"],dict(frameSequence=10)),(row["diffuseGI"],dict(failureMask=1))):
            with self.subTest(changes=changes), patch.dict(owner,changes), self.assertRaises(ValueError):
                audit.validate_frames(rows,"both")
        with self.assertRaises(ValueError):
            audit.validate_frames(rows[:2],"both")

    @patch.object(audit,"read_rgb",rgb)
    def test_both_densities_and_all_comparisons_are_exercised(self):
        for left,right in audit.EXACT+audit.DENSITY:
            pair = audit.compare(left,right,self.runs)
            self.assertTrue(pair["passed"],pair)
            rows = pair["frames"]
            self.assertEqual([r["tick"] for r in rows],list(audit.TICKS))
            self.assertNotEqual(rows[0]["candidateDelta"]["maskCandidates"],0)
            if pair["sameDensity"]:
                self.assertEqual(rows[0]["counterDifferences"],[])
            else:
                self.assertLess(rows[0]["rayDelta"],0)
                self.assertNotIn("temporal",rows[0])
                self.assertEqual([r["temporal"]["p99"] for r in rows[1:]],[0,0])

    def test_stored_owner_keys_preserve_exact_non_gi_checks(self):
        live = {4:["GBufferPass"], 13:["RayTracedDiffuseGI"]}
        stored = json.loads(json.dumps(live))
        stored["13"].insert(0, "DiffuseGIProbeSelection")
        self.assertEqual(audit.non_gi_passes(live), audit.non_gi_passes(stored))
        stored["4"].clear()
        self.assertNotEqual(audit.non_gi_passes(live), audit.non_gi_passes(stored))
        for bad in ({13:[], "13":[]}, {"013":[]}, {"4":[]}):
            with self.assertRaises(ValueError):
                audit.non_gi_passes(bad)

    @patch.object(audit,"read_rgb",rgb)
    def test_matching_proxies_and_actual_work_are_required(self):
        data = self.runs["alpha"]
        row = data["frames"][1]
        for owner,changes in ((data,dict(sourceCommit="b"*40)),(data,dict(profileHash=100)),
                (data,dict(shaderFixtureSha256="a"*64)),(data,dict(finalRasterWork={})),(data,dict(assets={})),
                (row,dict(cameraIdentity=2)),(row,dict(jitterX=.35)),(row,dict(shadowDraws=600)),
                (row,dict(vegetationVelocityDraws=119)),(row["sceneGI"],dict(receivers=140)),
                (row["sceneGI"],dict(shadowVisible=14)),(row["sceneGI"],dict(lightEvaluations=31)),
                (row["sceneGI"]["sampling"],dict(fastMaskCandidates=0)),(row["diffuseGI"],dict(rays=401)),
                (row["diffuseGI"],dict(hits=356)),(row["diffuseGI"],dict(historySampled=False))):
            with self.subTest(changes=changes),patch.dict(owner,changes):
                self.assertFalse(audit.compare("full","alpha",self.runs)["passed"])
        row = self.runs["shared"]["frames"][0]
        for owner,changes in ((row["diffuseGI"],dict(rays=400)),
                (row["sceneGI"]["sampling"],dict(sharedReceivers=0,tracedReceivers=150))):
            with patch.dict(owner,changes):
                self.assertFalse(audit.compare("full","shared",self.runs)["passed"])

    def test_exact_pixel_gate_is_stricter_than_the_shared_window(self):
        def changed(state,row):
            image = rgb(state,row)
            if state["run"] != "full" and row["tick"] == 899:
                image[0,0,1] += 1
            return image
        with patch.object(audit,"read_rgb",changed):
            pair = audit.compare("full","alpha",self.runs)
            self.assertFalse(pair["passed"])
            self.assertEqual([f["differentPixels"] for f in pair["frames"]],[0,1,0])
            pair = audit.compare("full","shared",self.runs)
            self.assertTrue(pair["passed"])
            self.assertEqual([f["temporal"]["maxChannel"] for f in pair["frames"][1:]],[1,1])

    def test_limits_edge_mask_and_signed_temporal_range(self):
        self.assertEqual(audit.LIMITS,dict(mae=1.0,maxBias=0.5,p95=4,p99=12,largeFraction=.001))
        base = np.full((20,50,3),100,np.uint8)
        base[:,25:] += 12
        trial = base.copy()
        trial[:,24:26] += 4
        result,_ = audit.errors(base,trial)
        self.assertEqual(result["edgePixels"],40)
        self.assertEqual(result["edgeMae"],4)
        self.assertEqual(result["smoothMae"],0)
        self.assertTrue(result["passed"])
        trial = base.copy()
        trial[0,:2,0] += 32
        trial[0,0,0] += 1
        result,_ = audit.errors(base,trial)
        self.assertEqual(result["outliers"],1)
        self.assertTrue(result["passed"])
        trial[0,1,0] += 1
        self.assertFalse(audit.errors(base,trial)[0]["gates"]["largeFraction"])
        self.assertFalse(audit.errors(base,base+1)[0]["gates"]["maxBias"])
        self.assertFalse(audit.errors(base,base+13)[0]["gates"]["p99"])
        previous = np.full_like(base,-255,dtype=np.int16)
        self.assertEqual(audit.residual(previous,-previous)["maxChannel"],510)
        with self.assertRaises(ValueError):
            audit.errors(base,base.astype(np.int16))

    def test_failed_quality_preserves_complete_quantitative_evidence(self):
        def changed(state,row):
            return rgb(state,row)+(20 if state["run"] == "shared" else 0)
        result = dict(backend="dx12",selection={k:k for k in audit.ARMS},observations={},comparisons=[],errors=[])
        inputs = deepcopy(self.runs)
        with patch.object(audit,"read_rgb",changed), patch.object(audit,"product",return_value={}), \
                patch.object(audit,"checked_bytes",return_value=b"{}"), \
                patch.object(audit,"capture",side_effect=lambda run,*unused:inputs[run]):
            audit.collect(result)
        self.assertTrue(result["evidenceComplete"])
        self.assertFalse(result["qualityPassed"])
        self.assertFalse(result["passed"])
        self.assertEqual(len(result["comparisons"]),7)
        self.assertIn("error",result["comparisons"][4]["frames"][1])


if __name__ == "__main__":
    unittest.main()
