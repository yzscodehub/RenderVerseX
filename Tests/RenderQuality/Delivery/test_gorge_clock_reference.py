"""Offline negative controls for the no-validation camera replay."""
import copy
from pathlib import Path
import unittest
from unittest.mock import patch

import numpy as np

import gorge_clock_reference as audit


def receipt():
    return dict(schema="RVX.GorgeClockReceipt.v1",runId="tag",backend="dx12",arm="full",scope=audit.SCOPE,
                nativeValidation=False,visualApproval=False,performanceQualification=False,passed=True,
                timedOut=False,exitCode=0,elapsedMs=60000,processId=33,
                startedAtUtc="2026-12-27T14:00:00+00:00",processStartedAtUtc="2026-12-27T14:00:01+00:00",
                processExitedAtUtc="2026-12-27T14:01:01+00:00",finishedAtUtc="2026-12-27T14:01:02+00:00",
                sha256={k:"a"*64 for k in audit.FILES})


def frame(tick,shared=False):
    return dict(tick=tick,requestId=tick-897,cameraIdentity=2,jitterX=0,jitterY=0,
                stationaryRasterCoverage=False,historySampled=True,historyResetReasons=0,
                visibleObjects=10,opaqueDraws=10,transparentDraws=0,shadowDraws=15,localShadowDraws=0,
                vegetationVelocityDraws=5,submission=dict(selectedTier="Direct"),
                sceneGI=dict(receivers=20,tablesReused=True,lightContentKey=5,
                             **{k:1 for k in (*audit.scene.LIGHTS,*audit.scene.TABLES)},
                             sampling=dict(tracedReceivers=10 if shared else 20,sharedReceivers=10 if shared else 0)),
                diffuseGI=dict(rays=40 if shared else 80,hits=34,reflectedRays=0,
                               historySampled=True,historyCommitted=True))


def observation(arm):
    return dict(run=arm,frames=[frame(t,arm in ("both","shared")) for t in audit.optical.TICKS],
                profileHash=8,route={},work=dict(count=6),finalViewIdentity={},passes={"13":[arm]})


class ClockTests(unittest.TestCase):
    def test_arguments_use_manifest_clock_and_no_audit(self):
        for arm in audit.timing.ORDER:
            args = ["--smoke","--no-validation","--wait-ready","--report","prior","--frames","840",
                    "--assessment-profile","benchmark","--assessment-report","file",
                    "--benchmark-frame-series","frames","--scene-gi","diffuse","--scene-gi-samples","1",
                    *audit.timing.OPTIONS[arm],"--borderless-window"]
            result = audit.control_args(args,Path("test"))
            self.assertEqual(result,["--smoke","--no-validation","--wait-ready","--report",str(Path("test")/audit.SAMPLE),
                                     "--frames","900","--capture-tick","900","--capture-window","3","--screenshot",
                                     str(Path("test")/audit.IMAGES[-1]),"--scene-gi","diffuse","--scene-gi-samples","1",
                                     *audit.timing.OPTIONS[arm],"--borderless-window"])
            for extra in ("--validation","--fixed-delta","--diagnostics","--scene-gi-mask-audit",
                          "compare","--frames","--assessment-report","--capture-window"):
                with self.subTest(extra=extra),self.assertRaises(ValueError):
                    audit.control_args(args+[extra],Path("test"))

    def test_receipts_cannot_claim_native_or_relabel_a_failure(self):
        def verify(info):
            return audit.validate_receipt(info,"tag","dx12","full")
        valid = receipt()
        verify(valid)
        for key,value in (("passed",1),("timedOut",True),("exitCode",1),("runId","other"),("arm","shared"),
                          ("nativeValidation",True),("visualApproval",True),("performanceQualification",True),
                          ("processId",False),("elapsedMs",1),("finishedAtUtc",valid["startedAtUtc"])):
            with self.subTest(key=key),self.assertRaises(ValueError):
                verify(dict(valid,**{key:value}))
        with self.assertRaises(ValueError):
            verify(dict(valid,sha256=dict(valid["sha256"],native="extra")))
        for key in audit.FILES:
            with self.subTest(key=key),self.assertRaises(ValueError):
                verify(dict(valid,sha256={k:v for k,v in valid["sha256"].items() if k!=key}))

    def test_both_rounds_must_match_without_relabeling_the_original(self):
        state = observation("full")
        actual = audit.counters(state["frames"][-1])
        work = {tick:dict(visibleObjects=10,opaqueDraws=10,directionalShadowDraws=15,localShadowDraws=0,
                          **{"submission.selectedTier":"Direct"}) for tick in audit.optical.TICKS}
        rounds = [(dict(runId=str(n),round=n,summarySha256="a"*64,
                        endpoint=dict(frameIdentity={},transport=actual.copy(),work=dict(count=6),
                                      differences=dict(transport=dict(rays=dict(delta=-70))))),copy.deepcopy(work))
                  for n in (1,2)]
        self.assertTrue(all(r["matched"] for r in audit.timing_deltas(state,rounds)))
        with self.assertRaises(ValueError):
            audit.timing_deltas(state,rounds[:1])
        rounds[1][0]["endpoint"]["transport"]["rays"] -= 1
        rounds[1][1][898]["opaqueDraws"] -= 2
        first,second = audit.timing_deltas(state,rounds)
        self.assertTrue(first["matched"])
        self.assertFalse(second["matched"])
        self.assertEqual(second["originalMismatch"]["rays"]["delta"],-70)
        self.assertEqual(second["differences"]["transport"]["rays"]["delta"],1)
        self.assertEqual(second["differences"]["raster"][0]["tick"],898)

    def test_marker_completeness_is_not_equivalence(self):
        states = {arm:dict(nativeComparison=dict(matchedRaster=True,sameCounters=True,sameImages=True),
                           timingComparisons=[dict(matched=True),dict(matched=True)]) for arm in audit.timing.ORDER}
        result = dict(observations=states,errors=[],comparisons=[dict(passed=True) for _ in range(4)])
        audit.verdict(result)
        self.assertTrue(result["passed"])
        states["both"]["timingComparisons"][1]["matched"] = False
        audit.verdict(result)
        self.assertTrue(result["markerIdentityComplete"] and result["qualityPassed"])
        self.assertFalse(result["timingEquivalent"] or result["passed"])
        del states["alpha"]
        with self.assertRaises(ValueError):
            audit.verdict(result)

    def test_same_density_and_shared_thresholds(self):
        states = {arm:observation(arm) for arm in audit.timing.ORDER}
        src = np.zeros((8,8,3),np.uint8)
        src[4:,:,:] = 180
        with patch.object(audit,"load_image",return_value=src):
            self.assertTrue(audit.compare("full","alpha",states)["passed"])
            self.assertTrue(audit.compare("full","shared",states)["passed"])
            states["alpha"]["frames"][1]["diffuseGI"]["hits"] -= 1
            self.assertFalse(audit.compare("full","alpha",states)["passed"])
        with patch.object(audit,"load_image",side_effect=[src,src+20]*3):
            self.assertFalse(audit.compare("full","shared",states)["passed"])


if __name__=="__main__":
    unittest.main()
