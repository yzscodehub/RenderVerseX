"""Synthetic paired anchor plans, sparse samples and occupancy counterexamples."""
from copy import deepcopy
import json
import unittest
from unittest.mock import patch

import numpy as np

import anchor_order as audit
import adaptive_map as tiles
from test_adaptive_map import fixture, PHASE


def tag(words, phase):
    words[:,2] &= 0xfffff
    words[:,2] |= tiles.tile_tag(words, phase)
    return words


def pair(phase=0xfe543211):
    rotation = audit.probe_strata.rotation(np.arange(128, dtype=np.uint32),np.array([phase],dtype=np.uint32))
    old = np.zeros((len(rotation),8),dtype="<u4")
    old[:,2] = (64 << 13) | (64 << 6) | rotation
    old[:,3] = 42
    # Full support can come from a later original candidate.
    old[3,2] ^= 36
    new = old.copy()
    new[:,2] = (new[:,2] & 0xfffc0) | audit.alternate(rotation)
    new[5] = old[5]
    return tag(old,phase),tag(new,phase),phase


def sample():
    return {k:np.arange(3, dtype="<u2") for k in ("ids","positions","diagonal","masked","donors","held","estimate")}


def row(words, phase):
    identity = dict.fromkeys(audit.repeat.ORDER + audit.repeat.IDENTITY, 1)
    info = dict(plan=audit.digest(words[:,:4].tobytes()),map=audit.digest(words.tobytes()),seed=phase)
    sampling = dict.fromkeys((*audit.audit.CANDIDATES,"flags","version","samples"),1)
    sampling.update(gather=dict(probeRays=20,fallbackRays=18),adaptive=dict(sourceFrame=9,safeQuads=2))
    return dict(tick=118,frameSequence=10,linear=dict(raw=dict(plane="a")),imageSha256="b",
                pairEvidence=dict(pairs="d",donorSha256="e",count=2),adaptiveResult=info,
                sceneGI=dict(sampling=sampling),**identity)


class AnchorOrderTests(unittest.TestCase):
    def test_density_replay_requires_explicit_nonqualification_and_pinned_inputs(self):
        label = audit.AFTER+"-density-r2"
        path = f"build/RVXBatch01/{label}.json"
        command = ("python Tests/RenderQuality/Delivery/gi_density_reference.py "
                   f"--before {audit.BEFORE} --after {audit.AFTER} --output {path}")
        record = dict(verificationId=label, artifact=path, command=command, exitCode=0,
                      artifactSha256="7"*64, result="passed")
        ledger = dict(features=[dict(id="gfx-24", evidence=[record],
                      verification=[dict(id=label, required=True, expectedArtifact=path, command=command)])])
        left = dict(prefix=audit.BEFORE, executableSha256="a"*64, archiveSha256="b"*64)
        right = dict(prefix=audit.AFTER, executableSha256="a"*64, archiveSha256="c"*64)
        doc = dict(schema="RVX.GIDensityReference.v1", before=audit.BEFORE, after=audit.AFTER, diagnosticOnly=True,
                   visualApproval=False, evidenceComplete=True, errors=[], passed=True, shots={},
                   archives={x["prefix"]:x["archiveSha256"] for x in (left,right)}, executableSha256="a"*64)
        for value in (None, True, 0, False):
            data = dict(doc) if value is None else dict(doc, performanceQualification=value)
            with self.subTest(value=value), patch.object(audit, "checked_bytes", return_value=json.dumps(data).encode()), \
                    patch.object(audit.density, "collect", side_effect=lambda r:r.update(evidenceComplete=True, passed=True)):
                if value is False:
                    self.assertTrue(audit.replay_density(ledger, left, right, label)[1]["passed"])
                else:
                    with self.assertRaises((ValueError, KeyError)):
                        audit.replay_density(ledger, left, right, label)
        with self.assertRaises(ValueError):
            audit.replay_density(ledger, left, right, "../other")

    def test_all_aligned_windows_and_bit_positions(self):
        self.assertEqual(audit.alternate(np.array([1,2,4,8,16,32],"<u4")).tolist(),[4,32,2,16,1,8])
        result = audit.ideal()
        self.assertTrue(result["passed"])
        self.assertEqual([r["before"]["maximum"] for r in result["alignedWindows"]],[1,4,64])
        for record in result["alignedWindows"]:
            self.assertEqual(record["after"]["minimum"],record["period"])
            self.assertEqual(record["after"]["full"],64*64//record["period"])

    def test_high_phase_and_unswitched_tiles(self):
        for phase in (0,63,64,0xffffffff):
            old,new,_ = pair(phase)
            info = audit.plan_delta(old,new,phase)
            self.assertTrue(info["passed"])
            self.assertGreater(info["changedFull"],0)
            self.assertEqual(info["changedFull"]+info["retainedFull"],info["full"])
            self.assertEqual(info["alreadyAlternate"]+info["retainedDifferent"],info["retainedFull"])
            self.assertEqual(audit.plan_delta(old,old,phase)["changed"],0)

    def test_original_and_trial_tag_must_be_verified_independently(self):
        old,new,phase = pair()
        for a,b,reason in ((old.copy(),new.copy(),"sourceTag"),(old.copy(),new.copy(),"trialTag")):
            target = a if reason == "sourceTag" else b
            target[7,2] ^= 1 << 24
            self.assertFalse(audit.plan_delta(a,b,phase)["checks"][reason])

    def test_recomputed_tag_does_not_hide_other_plan_changes(self):
        old,new,phase = pair()
        for word, bit in ((0,1),(1,0x80000000),(2,64),(2,8192),(3,1),(4,1),(5,1),(6,1),(7,1),(7,65536)):
            trial = new.copy()
            trial[1,word] ^= bit
            with self.subTest(word=word, bit=bit):
                self.assertFalse(audit.plan_delta(old,tag(trial,phase),phase)["passed"])
        trial = new.copy()
        trial[1,2] = (trial[1,2] & 0xfffc0) | next(i for i in range(64) if i not in
                                                   (old[1,2] & 63,new[1,2] & 63))
        self.assertFalse(audit.plan_delta(old,tag(trial,phase),phase)["checks"]["fullPermutation"])
        old[0,2] ^= 1
        self.assertFalse(audit.plan_delta(tag(old,phase),new,phase)["checks"]["oldCandidates"])

    def test_valid_real_extent_with_fallback_and_illegal_partial_switch(self):
        old,record = fixture()
        r = audit.probe_strata.rotation(np.array([1],dtype="<u4"),np.array([PHASE],dtype="<u4"))[0]
        old[1,2] |= r
        tag(old,PHASE)
        new = old.copy()
        new[1,2] = (new[1,2] & 0xfffc0) | audit.alternate(r)
        tag(new,PHASE)
        for words in (old,new):
            tiles.validate(words,PHASE,record)
        self.assertTrue(audit.plan_delta(old,new,PHASE)["passed"])
        for w in (old,new):
            w[1,2] = (w[1,2] & 63) | (60 << 6) | (60 << 13)
        new[1,2] = old[1,2] ^ 4
        self.assertFalse(audit.plan_delta(tag(old,PHASE),tag(new,PHASE),PHASE)["checks"]["partialAnchors"])

    def test_only_anchor_plan_equality_is_relaxed(self):
        a,b,phase = pair()
        work = dict(directions=20, physicalFallback=8, sharedReceivers=7, tracedReceivers=11,
                    segmentLimit=64,probeRays=20,fallbackRays=18,physicalHits=13)
        for issue in ("none","held","donors","positions","fallback","counts","phase"):
            x,y = row(a,phase),row(b,phase)
            source,trial = sample(),sample()
            other = dict(work,probeRays=24,physicalHits=17)
            if issue in trial:
                trial[issue][0] += 1
            if issue == "fallback":
                other["fallbackRays"] += 1
            if issue == "counts":
                y["sceneGI"]["sampling"]["adaptive"]["safeQuads"] += 1
            if issue == "phase":
                y["adaptiveResult"]["seed"] += 1
            with patch.object(audit.audit,"matched_frame",return_value=[]), \
                 patch.object(audit.capture,"work",side_effect=[work,other]):
                result = audit.comparison_frame(audit.capture.OBSERVE,x,y,(a,source),(b,trial))
            self.assertFalse(result["exactComparison"]["passed"])
            self.assertEqual(result["passed"],issue == "none",issue)

    def test_no_actual_switch_is_not_an_exercised_arm(self):
        old,_,phase = pair()
        rows = [row(old,phase) for _ in range(3)]
        run = dict(run="a",studySha256="s",logSha256="l",sourceCommit="commit",deterministicSeed=1,
                   finalViewIdentity={},passes={},launchSha256="a",frames=rows)
        other = dict(deepcopy(run),run="b",launchSha256="b",studySha256="b")
        work = dict(directions=20, physicalFallback=8, sharedReceivers=7, tracedReceivers=11,
                    segmentLimit=64,probeRays=20,fallbackRays=18,physicalHits=13)
        with patch.object(audit.audit,"matched_inputs",return_value=[]), \
             patch.object(audit.audit,"matched_frame",return_value=[]), \
             patch.object(audit.capture,"work",return_value=work), \
             patch.object(audit.strata,"adaptive",return_value=[(old,sample())]*3):
            result = audit.compare_arm("hero-room",audit.capture.REUSE,run,other)
        self.assertFalse(result["passed"] or result["exercised"])
        self.assertTrue(all(f["passed"] for f in result["frames"]))

    def test_density_control_mismatch_suppresses_improvement(self):
        from test_balance_compare import sample as metrics
        trials = {"1":metrics(), "4":metrics(), audit.BEFORE+"-"+audit.capture.BASE:metrics(2.),
                  audit.AFTER+"-"+audit.capture.BASE:metrics(1.)}
        source = dict(relativeToEight=trials, comparable=True, alphaEquivalence=[dict(matched=True),dict(matched=True)])
        self.assertTrue(audit.density_metrics(source,True)["trend"]["improved"])
        self.assertIsNone(audit.density_metrics(source,False)["trend"]["improved"])
        source["alphaEquivalence"][0]["matched"] = False
        with self.assertRaises(ValueError):
            audit.density_metrics(source,True)
        source["comparable"] = False
        self.assertIsNone(audit.density_metrics(source,True)["trend"]["improved"])
        del trials["4"]
        with self.assertRaises(ValueError):
            audit.density_metrics(source,True)


if __name__ == "__main__":
    unittest.main()
