"""The final release must not inherit a prior shadow comparison verdict."""
import copy
import unittest
from unittest.mock import patch

import shadow_revisit as revisit


def sequence():
    return [dict(tick=353+i,frameSequence=731+i,requestId=i+1,
                 atlas=dict(pages=0,recorded=0,reused=0,draws=0,receivers=0),
                 diffuseGI=dict(requested=True,completed=True,historySampled=i<7,
                                invalidSamples=0,failureMask=0)) for i in range(8)]


class GorgeRevisit(unittest.TestCase):
    def test_batch_selects_the_correct_live_and_archived_qualification(self):
        for batch, prefix in (("gorge09a", "joint09"), ("gorge09b", "joint09b"), ("gorge09c", "joint09c")):
            key, args, _, _ = revisit.task(batch, 1)
            self.assertEqual(key, batch+"-1-gorge-lod-demand-vulkan")
            self.assertEqual(args[:2], ["--batch", batch])
            with patch.object(revisit.lab, "product", return_value={}) as live:
                self.assertEqual(revisit.product({}, batch, live=True), {})
                live.assert_called_once_with({}, prefix, revisit.joint)
            frozen = dict(commit="a", verifiedFixtures={"vulkan": "b"})
            with patch.object(revisit.joint, "registered_archive") as archive, \
                 patch.object(revisit.joint, "product", return_value={}) as identity, \
                 patch.object(revisit.joint, "verify_product", return_value=(frozen, {}, {})) as verify:
                self.assertEqual(revisit.product({}, batch, live=False), frozen)
                archive.assert_called_once_with({}, prefix)
                identity.assert_called_once_with({}, prefix, "gallery56d", live=False)
                verify.assert_called_once_with({}, prefix, {}, "gorge", "vulkan", live=False)
        with self.assertRaises(ValueError):
            revisit.task("gorge09d", 1)

    def test_ordinal_and_ledger_binding(self):
        batch = "gorge09a"
        keys = []
        for i,mode in enumerate(("demand","cache","cache","demand"),1):
            key,argv,out,cmd = revisit.task(batch,i)
            keys.append(key)
            self.assertTrue(key.endswith("-gorge-lod-"+mode+"-vulkan"))
            self.assertEqual(key,revisit.lab.paths(f"{batch}-{i}","gorge-lod",mode,"vulkan")[0])
            plan = dict(id=key,command=cmd,required=True,expectedArtifact=out)
            ledger = dict(features=[dict(id="gfx-24",verification=[plan])])
            self.assertEqual(revisit.bind(ledger,batch,i,fresh=False),(key,revisit.ROOT/out))
            plan["command"] = cmd+" --override"
            with self.assertRaises(ValueError):
                revisit.bind(ledger,batch,i,fresh=False)
        self.assertEqual(len(set(keys)),4)
        for bad in (0,5,True):
            with self.assertRaises(ValueError):
                revisit.task(batch,bad)
        with self.assertRaises(ValueError):
            revisit.task("../gorge09",2)

    def test_reject_stale_requests_nonzero_pages_and_bad_history(self):
        valid = sequence()
        revisit.check_rows(valid)
        for field,value in (("tick",358),("frameSequence",1),("requestId",1)):
            changed = copy.deepcopy(valid)
            changed[1][field] = value
            with self.assertRaises(ValueError):
                revisit.check_rows(changed)
        for field in ("pages","draws","reused","receivers","recorded"):
            changed = sequence()
            changed[0]["atlas"][field] = 1
            with self.assertRaises(ValueError):
                revisit.check_rows(changed)
        changed = sequence()
        changed[-1]["diffuseGI"]["historySampled"] = True
        with self.assertRaises(ValueError):
            revisit.check_rows(changed)
        with self.assertRaises(ValueError):
            revisit.check_rows(valid[1:])

    def test_zero_page_readback_binds_each_original_path(self):
        row = dict.fromkeys(revisit.FIELDS,1)
        row.update(diffuseGI=dict(rays=4),frameSequence=413,image="frame.ppm",imageSha256="a"*64,tick=353)
        a = dict(runId="one",mode="cache",scene="rainfall-gorge",case="gorge-lod",
                 backend="vulkan",camera="walkthrough",profileHash=3,fixedTime={},materials=[],
                 assets={},geometryPasses=[],frames=[row])
        b = dict(a,runId="two")
        p = revisit.np.zeros((2,3),dtype=revisit.np.uint8)
        with patch.object(revisit.lab.scene,"image_bytes",return_value=p) as read:
            self.assertTrue(revisit.diff_pair(a,b)["passed"])
            for i,name in enumerate(("one","two")):
                self.assertEqual(read.call_args_list[i].args,
                                 (revisit.lab.scene.CAPTURES/name/"frame.ppm","a"*64))
        q = p.copy()
        q[1,2]=1
        b = copy.deepcopy(b)
        b["frames"][0]["imageSha256"]="b"*64
        with patch.object(revisit.lab.scene,"image_bytes",side_effect=[p,q]):
            result = revisit.diff_pair(a,b)
            self.assertFalse(result["passed"])
            self.assertEqual(result["frames"][0]["differentPixels"],1)

    def test_separate_local_sequence_from_real_work(self):
        row = dict.fromkeys(revisit.FIELDS,1)
        row["diffuseGI"] = dict(frameSequence=7,historyFrameSequence=7,rays=200)
        other = copy.deepcopy(row)
        other["diffuseGI"]["frameSequence"] = 8
        other["diffuseGI"]["historyFrameSequence"] = 8
        self.assertEqual(revisit.controls(row,other),[])
        other["diffuseGI"]["rays"] -= 1
        self.assertEqual(revisit.controls(row,other),["diffuseGI.rays"])
        other["transparentOrderHash"] = 2
        self.assertIn("transparentOrderHash",revisit.controls(row,other))


if __name__=="__main__":
    unittest.main()
