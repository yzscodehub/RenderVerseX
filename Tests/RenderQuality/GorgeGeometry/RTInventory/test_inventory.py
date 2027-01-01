import unittest

import inventory as lab


class CheckDemand(unittest.TestCase):
    def setUp(self):
        self.frame = dict(frameSequence=22,requestId=5)
        self.base = dict(sequence=22,request=5,completion=40,objects=500,coarse=170,candidates=500,draws=500,
                         represented=500,instances=500,blas=258,outside=330,masked=230,maskedObjects=230,
                         complete=1,skipped=0,supported=1,prepared=1,ready=1,fallback=0,built=0,topBuilt=0,
                         submitted=0,trackedBytes=17000,overflow=0,textures=256,alphaTextures=10,unavailableTextures=0)

    def observation(self,*,counts=(128,128,128,128),matches=1,skips=(),missing=0,**kw):
        values = dict.fromkeys(lab.CHECKS,0)|self.base|kw
        words = [values[k] for k in lab.FIELDS]
        for n in counts:
            words.extend((n,min(n,140),2048,matches,missing,0))
        return lab.decode(lab.MARKER+" ".join(map(str,words+list(skips))),self.frame,39)

    def test_exact_boundary(self):
        entry = lab.classify(self.observation(),lab.limits())
        self.assertTrue(entry["fitsTables"] and entry["enumeratedInputsAccounted"] and entry["metadataChecksPassed"])

    def test_enumerated_buffers_can_still_lack_required_material_data(self):
        for name in lab.CHECKS:
            entry = lab.classify(self.observation(**{name:1}),lab.limits())
            self.assertTrue(entry["fitsTables"] and entry["enumeratedInputsAccounted"])
            self.assertFalse(entry["metadataChecksPassed"])

    def test_each_table_and_texture(self):
        for i in range(4):
            counts = [128]*4
            counts[i] = 140
            entry = lab.classify(self.observation(counts=counts,textures=257),lab.limits())
            self.assertFalse(entry["fitsTables"])
            self.assertEqual(entry["overLimit"],{lab.STREAMS[i]:12,"textures":1})
            self.assertEqual(entry["maskedAloneOverLimit"],[lab.STREAMS[i]])

    def test_manager_identity_and_execution(self):
        for kw in (dict(sequence=23),dict(request=7),dict(completion=39),dict(ready=0),dict(submitted=1),
                   dict(built=1),dict(matches=0),dict(candidates=170),dict(skipped=1),
                   dict(fallback=2),dict(overflow=1),dict(skipped=1,draws=501,skips=[100])):
            with self.subTest(**kw),self.assertRaises(ValueError):
                self.observation(**kw)

    def test_table_fit_does_not_certify_availability(self):
        for kw in (dict(missing=1),dict(complete=0),dict(unavailableTextures=1),dict(represented=499),
                   dict(skipped=1,draws=501,skips=[6])):
            entry = lab.classify(self.observation(**kw),lab.limits())
            self.assertTrue(entry["fitsTables"])
            self.assertFalse(entry["enumeratedInputsAccounted"])

    def test_exact_overlay_anchors(self):
        for spec in lab.UNITS_RT:
            path = lab.ROOT/spec[0]
            source = path.read_text(encoding="utf-8-sig")
            self.assertIn('#include "Inventory.h"',lab.transform(path,source))
            with self.assertRaises((ValueError,AssertionError,RuntimeError)):
                lab.transform(path,source+source)


if __name__ == "__main__":
    unittest.main()
