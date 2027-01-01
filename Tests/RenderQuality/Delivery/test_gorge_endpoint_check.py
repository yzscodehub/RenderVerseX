"""Synthetic endpoint controls. No renderer, assets, or existing results are needed."""
import copy
from pathlib import Path
import unittest
from unittest.mock import patch

import numpy as np

import gorge_endpoint_check as audit


def launch(mode="single",arm="alpha"):
    name = audit.endpoint_name(arm,mode)
    root = Path(name)
    common = ["--no-validation","--frames","900","--report"]
    before = common+["original","--capture-tick","900","--capture-window","3","--screenshot","before"]
    after = common+[str(root/audit.clock.SAMPLE)]
    files = {"stdout.log":"a","stderr.log":"b",audit.clock.SAMPLE:"c"}
    if mode=="single":
        after += ["--capture-tick","900","--screenshot",str(root/audit.IMAGE)]
        files[audit.IMAGE] = "d"
    base = dict(arguments=before,environment={"RVX_VALIDATION_RUN_ID":"source"},runId="source",
                executableSha256="a"*64)
    info = dict(schema="RVX.GorgeEndpoint.v1",mode=mode,source="source",program="a"*64,arguments=after,
                files=files,environment={"RVX_VALIDATION_RUN_ID":name},passed=True,exitCode=0,
                visualApproval=False,performanceQualification=False,started="2026-12-27T13:00:00+00:00",
                finished="2026-12-27T13:02:00+00:00")
    if mode=="single":
        info["image"] = "d"
    return info,base,root,arm,mode


def point(arm):
    shared = arm in ("shared","both")
    trace = dict(receivers=100,tracedReceivers=70 if shared else 100,sharedReceivers=30 if shared else 0,
                 rays=150 if shared else 200,historySampled=True,historyCommitted=True,
                 tablesReused=True,lightContentKey=1,**{k:1 for k in (*audit.scene.TABLES,*audit.scene.LIGHTS)})
    return dict(transport=trace,work=dict(draws=10),camera=dict(entity=1,cut=3),route=dict(chunks=64),
                raster=dict(opaqueDraws=10))


class EndpointTests(unittest.TestCase):
    def test_label_and_single_capture_protocol(self):
        self.assertEqual(audit.endpoint_name("alpha","single"),"sample05-endpoint-single")
        self.assertEqual(audit.endpoint_name("full","single"),"sample05-endpoint-single-full")
        self.assertEqual(audit.endpoint_name("alpha","finite"),"sample05-endpoint-finite")
        with self.assertRaises(ValueError):
            audit.endpoint_name("both","finite")
        for mode in ("single","finite"):
            args = launch(mode)
            audit.validate_launch(*args)
            for k,v in (("program","b"*64),("passed",1),("performanceQualification",True),("exitCode",False),
                        ("source","other"),("environment",{}),("finished",args[0]["started"])):
                with self.subTest(mode=mode,key=k), self.assertRaises(ValueError):
                    audit.validate_launch(dict(args[0],**{k:v}),*args[1:])
            for option in ("--diagnostics","--validation","--capture-window","--scene-gi-mask-audit","--screenshot"):
                bad = dict(args[0],arguments=args[0]["arguments"]+[option])
                with self.subTest(option=option), self.assertRaises(ValueError):
                    audit.validate_launch(bad,*args[1:])
            bad = dict(args[0],files=dict(args[0]["files"],native="x"))
            with self.assertRaises(ValueError):
                audit.validate_launch(bad,*args[1:])

    def test_no_relaxation_of_same_density_or_raster_checks(self):
        states = {arm:point(arm) for arm in audit.timing.ORDER}
        images = {arm:np.zeros((20,20,3),np.uint8) for arm in states}
        for left,right in audit.PAIRS:
            self.assertTrue(audit.compare(left,right,states,images)["passed"])
        images["alpha"][0,0,0] = 1
        self.assertFalse(audit.compare("full","alpha",states,images)["passed"])
        images["alpha"][0,0,0] = 0
        states["alpha"]["transport"]["rays"] -= 1
        self.assertFalse(audit.compare("full","alpha",states,images)["passed"])
        for key in ("raster","work","camera","route"):
            altered = copy.deepcopy(states)
            altered["shared"][key]["mismatch"] = 1
            self.assertFalse(audit.compare("full","shared",altered,images)["passed"])
        images["shared"] += 20
        self.assertFalse(audit.compare("full","shared",states,images)["passed"])

    def test_both_measured_endpoints_are_required(self):
        state = point("alpha")
        timed = dict(renderDiagnostics=dict(postProcessActualExecution={},activeCameraIdentity=1,activeCameraCutRevision=3))
        rounds = [(dict(round=n,study=str(n),runId=f"run{n}",summarySha256="s",
                        endpoint=dict(frameIdentity={"frameSequence":900+n},work=state["work"].copy(),
                                      transport=state["transport"].copy()),evidenceSha256={"sample.json":"x"}),
                   {900:state["raster"].copy()}) for n in (1,2)]
        with patch.object(audit,"checked_bytes",return_value=b""),patch.object(audit,"parse",return_value=timed), \
                patch.object(audit.optical.event,"route",return_value=state["route"]):
            self.assertTrue(all(r["matched"] for r in audit.compare_rounds(state,rounds)))
            with self.assertRaises(ValueError):
                audit.compare_rounds(state,rounds[:1])
            rounds[1][0]["endpoint"]["transport"]["rays"] += 70
            rounds[1][1][900]["opaqueDraws"] += 2
            before,after = audit.compare_rounds(state,rounds)
            self.assertTrue(before["matched"])
            self.assertFalse(after["matched"])
            self.assertEqual(after["differences"]["transport"]["rays"]["delta"],-70)
            self.assertEqual(after["differences"]["raster"]["opaqueDraws"]["delta"],-2)

    def test_finite_is_reported_separately_and_does_not_rescue_an_endpoint(self):
        result = dict(single={arm:dict(timingEquivalent=True) for arm in audit.timing.ORDER},
                      normalWorkMatched=True,errors=[],finiteAlpha=dict(timingEquivalent=False),
                      comparisons=[dict(reference=a,trial=b,passed=True) for a,b in audit.PAIRS])
        audit.finish(result)
        self.assertTrue(result["passed"] and result["evidenceComplete"])
        self.assertFalse(result["finiteAlphaEquivalent"])
        result["finiteAlpha"]["timingEquivalent"] = True
        result["single"]["shared"]["timingEquivalent"] = False
        audit.finish(result)
        self.assertFalse(result["passed"] or result["endpointCostComparisonEligible"])
        self.assertTrue(result["qualityPassed"] and result["evidenceComplete"])
        result["single"]["shared"]["timingEquivalent"] = True
        result["normalWorkMatched"] = False
        audit.finish(result)
        self.assertFalse(result["passed"])
        result["comparisons"].pop()
        with self.assertRaises(ValueError):
            audit.finish(result)

    def test_cost_deltas_not_pooled_across_rounds(self):
        records = []
        for n in (1,2):
            for arm,ms in zip(audit.timing.ORDER,(100,80,60,70),strict=True):
                records.append(dict(round=n,arm=arm,phaseMs={"gpu":dict(mean=ms*n,median=ms*n)},
                                    timings=dict(meanFps=1000/(ms*n),presentReturnIntervalMs=dict(mean=ms*n,p95=ms*n,p99=ms*n))))
        a,b = audit.cost_changes(records)
        self.assertEqual(a["relativeToFull"]["both"]["deltaMs"]["intervalMean"],-40)
        self.assertEqual(b["relativeToFull"]["both"]["deltaMs"]["intervalMean"],-80)
        self.assertEqual(b["relativeToFull"]["both"]["percent"]["gpuMean"],-40)


if __name__=="__main__":
    unittest.main()
