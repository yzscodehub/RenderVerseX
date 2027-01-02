"""Synthetic offline controls for the SceneGI capture audit."""
import copy
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

import numpy as np

import scene_transport as audit


def counters_for(scene="bistro-showcase", mode="diffuse", spp=1):
    _, (sun, point, spot), tables, _ = audit.SCENES[scene]
    stats = dict(directionalCount=sun, pointCount=point, spotCount=spot, tablesReused=True,
                 lightContentKey=2**63 + 13, litReflections=mode == "lit", receivers=150,
                 lightEvaluations=120 if sun else 0, shadowRays=40 if sun else 0,
                 shadowVisible=30 if sun else 0, shadowTruncated=0,
                 **dict(zip(audit.TABLES,tables,strict=True)))
    item = dict(sceneGIRequest=mode, sceneGISamples=spp, sceneGI=stats.copy(), diffuseGIFeatureId=13,
                presentedFrameSequence=77)
    diagnostics = dict(sceneGIRequest=mode, sceneGISamples=spp, sceneGI=stats, diffuseGICompleted=True,
                       diffuseGIFrameSequence=77, diffuseGIHistoryFrameSequence=77, diffuseGIHistorySampled=True,
                       diffuseGIHistoryCommitted=True, diffuseGIRequested=True, diffuseGIRays=1500,
                       diffuseGIHits=1400, diffuseGIInvalidSamples=0, diffuseGIFailureMask=0,
                       litReflectionRays=500 if mode=="lit" else 0, renderSceneObjectCount=tables[0],
                       renderSceneLightCount=sun+point+spot, renderSceneValueLightCount=sun+point+spot,
                       pointLightAdmittedCount=point, spotLightAdmittedCount=spot)
    plan = dict(pointLightRequestedCount=point,pointLightAdmittedCount=point,spotLightRequestedCount=spot,
                spotLightAdmittedCount=spot,pointLightOverflowCount=0,spotLightOverflowCount=0,
                pointLightCapacity=256,spotLightCapacity=128,iblRequested=True,iblInputsReady=True,
                iblExecutionReady=True,csmExecutionReady=bool(sun),primaryDirectionalLightId=10 if sun else 0,
                lightingPlanIdentity=66,sceneLightStateHash=3)
    return diagnostics,item,scene,mode,spp,77,plan


def graph(screen):
    trace = dict(frameSequence=77,presented=True,graphExecutionFinalized=True,executed=True,
                 hiZBuilt=True,traceScheduled=True,hiZMipCount=12,hiZPassCount=12,tracePassCount=1,resolvePassCount=1)
    names = {4:["GBufferPass","CameraVelocityPass"],7:["GTAOTemporalResolve"],5:["DeferredLightingPass"],
             2:["ExposureAdaptation","TAAResolve","ToneMapping"],13:audit.history.GI_PASSES.copy(),
             9:["SSRHiZBase"] + ["SSRHiZReduce"] * 11 + ["SSRHiZTrace","SSRProbeIBLResolve"] if screen else []}
    features = []
    for owner,phase in audit.history.SPLIT:
        passes = names.get(owner,[])
        features.append(dict(featureId=owner, phase=phase, featureSchemaVersion=1, requirement="required",
               selected=True,fallbackUsed=False,fallbackForFeatureId=0,selectedFallbackFeatureId=0,diagnostic="",
               contractCompletedWithoutGraphWork=not passes,graphPassCount=len(passes),
               executedGraphPassCount=len(passes),graphPassNames=passes,
               readiness=dict(compiled=True,hardwareSupported=True,implementationSupported=True,
                              pipelineReady=True,inputsReady=True,executed=True,diagnostic="")))
    receipt = dict(schemaVersion=13,available=True,graphComposed=True,executionSucceeded=True,presented=True,
                   succeeded=True,requestedRecipe="deferred",resolvedRecipe="deferred",quality="high",features=features)
    return receipt, {"presentedSSRTrace":trace} if screen else {}, 77,screen


class SceneTransportTests(unittest.TestCase):
    def test_all_scene_tables_and_modes(self):
        for scene in audit.SCENES:
            for short in (True,False):
                for mode in audit.MODES:
                    tick,profile,spp = audit.settings(short,mode)
                    self.assertEqual(tick,8 if short else 120)
                    self.assertEqual(profile,"realtime" if short or mode=="diffuse" else "cinematic")
                    result=audit.counters(*counters_for(scene,mode,spp))
                    self.assertGreater(result["diffuseGIHits"],0)
                    self.assertEqual(result["litReflections"],mode=="lit")

    def test_even_resealed_table_or_shadow_failures_are_rejected(self):
        for key,bad in (("lightContentKey",0),("lightContentKey",True),("lightContentKey",2**64),
                        ("directionalCount",True),("pointCount",13),("spotCount",4),("materials",256),
                        ("textures",256),("textures",641),("indexBuffers",128),("tangentBuffers",0),
                        ("normalBuffers",550),("uvBuffers",0),("receivers",0),("receivers",audit.PIXELS+1),
                        ("shadowTruncated",1),("shadowRays",0),("shadowVisible",41),("lightEvaluations",151),
                        ("lightEvaluations",0),("tablesReused",False),("litReflections",True)):
            args=counters_for()
            for obj in args[:2]:
                obj["sceneGI"][key]=bad
            with self.subTest(key=key,bad=bad), self.assertRaises(ValueError):
                audit.counters(*args)

    def test_zero_light_scene_must_not_fabricate_direct_work(self):
        args=counters_for("authored-living-room")
        for obj in args[:2]:
            obj["sceneGI"]["lightEvaluations"]=1
        with self.assertRaises(ValueError):
            audit.counters(*args)

    def test_hit_and_visibility_conservation(self):
        for rays,hits,evaluations,shadows,visible in (
                (1500,1500,120,40,30),   # visible rays must miss
                (1500,1319,120,40,30),   # 151 non-shadow misses on 150 directions
                (1500,1400,29,40,30),    # one visible connection per evaluation
                (1500,1400,120,1311,30), # not enough non-shadow hits to evaluate
                (189,150,120,40,30),     # only 149 transport segments
                (9641,9600,120,40,30)):  # 9601 transport segments exceed 150 * 64
            args=counters_for()
            args[0].update(diffuseGIRays=rays,diffuseGIHits=hits)
            for source in args[:2]:
                source["sceneGI"].update(lightEvaluations=evaluations,shadowRays=shadows,shadowVisible=visible)
            with self.subTest(rays=rays,hits=hits,evaluations=evaluations), self.assertRaises(ValueError):
                audit.counters(*args)

    def test_dynamic_segment_limit_and_skipped_reflections(self):
        stats=dict(receivers=1,lightEvaluations=1,shadowRays=36,shadowVisible=1,shadowTruncated=0,
                   litReflections=True)
        # 2K lit at 8 spp permits 36 segments. One reflected direction hits
        # a lit surface, crosses 35 blockers and misses. Eight diffuse misses.
        audit.check_paths(stats,45,36,37,8)
        with self.assertRaises(ValueError):
            audit.check_paths(stats,44,36,1,8)
        stats["shadowRays"]=37
        with self.assertRaises(ValueError):
            audit.check_paths(stats,46,37,38,8)
        audit.check_paths(stats,45,37,38,7)
        stats.update(lightEvaluations=0,shadowRays=0,shadowVisible=0)
        audit.check_paths(stats,8,0,0,8)
        audit.check_paths(stats,65,63,64,1)
        for lobe in (1,65):
            with self.assertRaises(ValueError):
                audit.check_paths(stats,66,64,lobe,1)
        with self.assertRaises(ValueError):
            audit.check_paths(stats,9,0,0,8)
        with self.assertRaises(ValueError):
            audit.check_paths(stats,8,0,0,0)

    def test_readback_identity_and_qualification(self):
        for key,value in (("diffuseGIRequested",False),("diffuseGICompleted",False),("diffuseGIHistoryCommitted",False),
                          ("diffuseGIHistorySampled",False),("diffuseGIHistoryFrameSequence",76),("diffuseGIFrameSequence",78),
                          ("diffuseGIRays",False),("diffuseGIRays",2**32),("diffuseGIHits",0),("diffuseGIHits",1501),
                          ("diffuseGIInvalidSamples",1),("diffuseGIFailureMask",1),("litReflectionRays",0),
                          ("sceneGIRequest","diffuse"),("sceneGISamples",True)):
            args=counters_for(mode="lit")
            args[0][key]=value
            with self.subTest(key=key), self.assertRaises(ValueError):
                audit.counters(*args)
        for index,key,value in ((1,"diffuseGIFeatureId",9),(1,"presentedFrameSequence",1),
                                (-1,"pointLightOverflowCount",1),(-1,"primaryDirectionalLightId",0),
                                (-1,"spotLightRequestedCount",4),(-1,"lightingPlanIdentity",0)):
            args=counters_for()
            args[index][key]=value
            with self.subTest(key=key), self.assertRaises(ValueError):
                audit.counters(*args)

    def test_feature_ownership_and_data_only_reflection(self):
        for screen in (True,False):
            audit.owners(*graph(screen))
            for owner,key,value in ((13,"featureId",9),(13,"executedGraphPassCount",6),
                                  (13,"graphPassNames",audit.history.GI_PASSES[::-1]),
                                  (13,"contractCompletedWithoutGraphWork",True),(9,"phase","lighting"),
                                  (9,"contractCompletedWithoutGraphWork",screen),(9,"fallbackUsed",True)):
                args=graph(screen)
                next(x for x in args[0]["features"] if x["featureId"]==owner)[key]=value
                with self.subTest(owner=owner,key=key), self.assertRaises(ValueError):
                    audit.owners(*args)
            receipt,d,frame,_=graph(screen)
            with self.assertRaises(ValueError):
                audit.owners(receipt,d,frame,not screen)
        for key,bad in (("frameSequence",76),("executed",False),("hiZMipCount",3),("tracePassCount",2)):
            args=graph(True)
            args[1]["presentedSSRTrace"][key]=bad
            with self.subTest(key=key), self.assertRaises(ValueError):
                audit.owners(*args)

    def test_self_consistent_but_shortened_ssr_chain_fails(self):
        execution, diag, frame, screen = graph(True)
        diag["presentedSSRTrace"].update(hiZMipCount=1, hiZPassCount=1)
        owner = next(r for r in execution["features"] if r["featureId"] == 9)
        owner.update(graphPassNames=["SSRHiZBase", "SSRHiZTrace", "SSRProbeIBLResolve"],
                     graphPassCount=3, executedGraphPassCount=3)
        with self.assertRaisesRegex(ValueError, "Hi-Z"):
            audit.owners(execution, diag, frame, screen)

    def test_banded_graph_requires_exactly_eight_ordered_dispatches(self):
        execution, diag, frame, screen = graph(False)
        execution["backend"] = "vulkan"
        owner = next(r for r in execution["features"] if r["featureId"] == 13)

        def set_passes(names):
            owner.update(graphPassNames=names, graphPassCount=len(names),
                         executedGraphPassCount=len(names))

        expected = audit.history.GI_PASSES[:2] + [f"RayTracedDiffuseGIBand{i}" for i in range(1,8)] + audit.history.GI_PASSES[2:]
        set_passes(expected)
        self.assertEqual(audit.owners(execution, diag, frame, screen, banded=True)[13], expected)
        with self.assertRaises(ValueError):
            audit.owners(execution, diag, frame, screen)
        with self.assertRaises(ValueError):
            audit.owners(dict(execution, backend="dx12"), diag, frame, screen, banded=True)
        for bad in (audit.history.GI_PASSES, expected[:2]+expected[3:], expected[:2]+expected[2:9][::-1]+expected[9:],
                    expected[:2]+[expected[2]]+expected[2:], expected[:8]+["RayTracedDiffuseGIBand8"]+expected[9:]):
            set_passes(bad)
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                audit.owners(execution, diag, frame, screen, banded=True)

    def test_visibility_and_reflection_work_cannot_replace_diffuse_rays(self):
        args = counters_for(mode="lit", spp=2)
        args[0].update(diffuseGIRays=1050, diffuseGIHits=950, litReflectionRays=751)
        with self.assertRaisesRegex(ValueError, "ray evidence"):
            audit.counters(*args)
        args = counters_for()
        args[0]["diffuseGIHits"] = 119
        with self.assertRaises(ValueError):
            audit.counters(*args)

    def test_missing_temporal_commit_or_stale_preexposure(self):
        flags=dict(historyAvailableBefore=True, historySampled=True, historyCandidateProduced=True,
                   historyCommitted=True, historyAbandoned=False, historyResetReasons=0, fallbackUsed=False)
        post=dict(**flags,taaExecuted=True,exposureExecuted=True,exposureStateContentHash=120,
                  toneMapExposureStateHash=120,taaExposureStateHash=120)
        post.update({"exposureHistory"+k[7:]:v for k,v in flags.items() if k.startswith("history")})
        ao=dict(**flags,executed=True,lightingConsumerExecuted=True,outputPublished=True,
                lightingAOFieldContentHash=1,aoFieldContentHash=1)
        e=dict(postProcess=post,ambientOcclusion=ao)
        identity=dict(receiptFrameSequence=77,presentedFrameAligned=True,executionReceiptSucceeded=True)
        d=dict(postProcessActualExecution=post|identity,ambientOcclusionActualExecution=ao|identity)
        self.assertEqual(audit.check_history(e,d,77),120)
        for obj,key,value in ((post,"taaExposureStateHash",121),(post,"historyCommitted",False),
                              (post,"exposureHistorySampled",False),(ao,"historyResetReasons",4),
                              (d["postProcessActualExecution"],"receiptFrameSequence",78)):
            with patch.dict(obj,{key:value}), self.assertRaises(ValueError):
                audit.check_history(e,d,77)

    def test_shutdown_is_not_just_a_clean_log(self):
        log="Selected GPU: "+audit.matrix.GPU+"\nVulkan Device shutdown complete\nRenderContext shutdown complete\n" \
            "JobSystem shutdown complete\n=== RenderVerseX Engine Shutdown Complete ===\nRenderVerseX Logger Shutdown\n"
        audit.check_log(log,"vulkan")
        for text in ("",log[:-15],log.replace("JobSystem shutdown complete",""),log.replace("4070","3090")):
            with self.assertRaises(ValueError):
                audit.check_log(text,"vulkan")

    def test_unique_coverage_by_actual_identity_including_retry_labels(self):
        rows=[dict(scene=s,backend=a,mode=m,work=counters_for(s,m)[0]["sceneGI"],runId=f"retry-{i}")
              for i,(s,a,m) in enumerate((s,a,m) for s in audit.SCENES for a in audit.APIS for m in audit.MODES)]
        self.assertEqual(len(audit.validate_matrix(rows)),16)
        for bad in (rows[:-1],rows[:-1]+[rows[0]],rows+[rows[0]]):
            with self.assertRaises(ValueError):
                audit.validate_matrix(bad)
        tampered=copy.deepcopy(rows)
        tampered[0]["work"]["lightContentKey"]+=1
        with self.assertRaises(ValueError):
            audit.validate_matrix(tampered)

    def test_rgb8_bands_use_max_channel_and_signed_math(self):
        values=[0,1,2,4,5,8,9,16,17,32,33,64,65,255]
        a=np.array([[v,0,0] for v in values],dtype=np.uint8)
        b=np.zeros_like(a)
        delta=audit.rgb_difference(b,a)
        self.assertEqual(delta["peakAbsoluteChannelError"],255)
        self.assertAlmostEqual(delta["meanAbsoluteChannelError"],sum(values)/a.size)
        self.assertEqual(list(delta["maxChannelErrorBands"].values()),[1,1,2,2,2,2,2,2])
        self.assertEqual(delta,audit.rgb_difference(a,b))

    def test_failure_is_preserved_without_overwrite(self):
        with tempfile.TemporaryDirectory() as root:
            path=Path(root)/"failed.json"
            with patch.object(sys,"argv",["audit","--short","--runs","invalid","--output",str(path)]):
                with self.assertRaises(ValueError):
                    audit.main()
                raw=path.read_bytes()
                result=json.loads(raw)
                self.assertFalse(result["passed"])
                self.assertTrue(result["errors"])
                with self.assertRaises(FileExistsError):
                    audit.main()
                self.assertEqual(raw,path.read_bytes())


if __name__ == "__main__":
    unittest.main()
