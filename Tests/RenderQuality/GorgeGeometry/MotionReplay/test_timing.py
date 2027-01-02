"""Order, population and resource-work controls for the two walkthroughs."""
import copy
import unittest

import audit_timing as audit
import reverse


def fixture():
    return dict(tick=100, page=3, resident=3, population=[(66,211,460416)], saved=0,
                submitted=[(66,460416,0,"source")],present=10.,gpu=7.,cpu=3.,graph=1.,record=1.,
                work=dict(opaqueDraws=390,gpuSceneAllocationBytes=65536,gpuSceneUploadBytes=0))


class WalkTimingTests(unittest.TestCase):
    def test_order_and_overlap(self):
        rows = [dict(tag=f"{i}-{a}",arm=a,wallStartNs=10*i+1,wallEndNs=10*i+5)
                for i,a in enumerate(reverse.BAAB)]
        reverse.validate_order(rows,reverse.BAAB)
        with self.assertRaises(ValueError):
            reverse.validate_order(rows,reverse.ABBA)
        rows[-1]["wallStartNs"] = 23
        with self.assertRaises(ValueError):
            reverse.validate_order(rows,reverse.BAAB)

    def test_population_and_original_work(self):
        ref = [fixture()]
        for key,value in (("tick",99),("page",4),("population",[]),("saved",-1)):
            with self.subTest(key=key),self.assertRaises(ValueError):
                audit.paired(ref,[dict(fixture(),**{key:value})])
        changed = fixture()
        changed["work"]["opaqueDraws"] -= 1
        with self.assertRaises(ValueError):
            audit.paired(ref,[changed])
        with self.assertRaises(ValueError):
            audit.paired(ref,[])

    def test_matching_subset_and_guarded_order(self):
        original = [fixture(),dict(fixture(),tick=101)]
        alternative = copy.deepcopy(original)
        alternative[0]["work"]["gpuSceneUploadBytes"] = 256
        alternative[0]["present"] = 20.
        alternative[1].update(saved=128,submitted=[(66,460032,3,"selected")])
        result = audit.paired(original,alternative)
        self.assertEqual(result["differences"]["gpuSceneUploadBytes"],[100])
        self.assertEqual(result["groups"]["matchingGpuScene"]["stream"]["fps"],100.)
        self.assertEqual(result["groups"]["changedGpuScene"]["stream"]["fps"],50.)
        self.assertEqual(result["groups"]["shortened"]["stream"]["savedTriangles"],128)
        self.assertNotEqual(audit.stream_signature(original),audit.stream_signature(alternative))
        same = copy.deepcopy(alternative)
        same[1]["submitted"][0] = (66,460032,0,"selected")
        self.assertNotEqual(audit.stream_signature(same),audit.stream_signature(alternative))


if __name__ == "__main__":
    unittest.main()
