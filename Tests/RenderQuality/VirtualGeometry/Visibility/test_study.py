"""Small synthetic audit controls. No device or cooked assets required."""
import unittest

import study as s


def sample():
    groups = {}
    for name,n in zip(s.GROUPS,(1000,800,200,100,900,0),strict=True):
        g = dict(covered=n,compared=n)
        for k,limit in s.LIMITS.items():
            g[k] = dict(over=0,limit=limit)
            if n:
                g[k].update(mean=0.,max=0.,p95=0.,p99=0.,worst=[31,22,1])
        groups[name] = g
    return dict(schema="RVX.Visibility.Audit.v1",qualified=True,width=2560,height=1440,triangles=43,
                covered=1000,visible=1000,materials={"11":600,"12":400},motionPixels=1000,
                motionMin=[1/512,-1/256],motionMax=[1/512,-1/256],
                referenceSignals=dict(finite=1000,normals=999,gradients=780,uRange=1,vRange=2,
                                      interiorChecks=800,interiorMatches=800),
                uniqueTriangles=dict(micro=2,regular=10,near=0),groups=groups,
                failures=dict.fromkeys(s.FAILURES,0),sha256=dict.fromkeys(s.HASHES,"a"*64))


def verify(doc,mode="analytic"):
    return s.validate(doc,mode,43,"a"*64)


class StudyTest(unittest.TestCase):
    def test_clean(self):
        result = verify(sample())
        self.assertTrue(result["qualified"])
        self.assertEqual(result["microPixelFraction"],.1)
        self.assertAlmostEqual(result["microTriangleFraction"],2/12)
        self.assertEqual(result["boundaryFraction"],.2)

    def test_retain_numerical_failure(self):
        for key,limit in s.LIMITS.items():
            d = sample()
            for group in ("all","boundary","micro"):
                d["groups"][group][key].update(over=1,max=limit*2)
            with self.assertRaises(ValueError):
                verify(d)
            d["qualified"] = False
            self.assertFalse(verify(d)["qualified"])

    def test_invalid_resolve_and_partial_metrics(self):
        d = sample()
        d["qualified"] = False
        d["failures"].update(resolveFailed=1,badStatus=1)
        for k in ("all","boundary","micro"):
            d["groups"][k]["compared"] -= 1
        self.assertFalse(verify(d)["qualified"])
        d["groups"]["boundary"]["compared"] += 1
        with self.assertRaises(ValueError):
            verify(d)

    def test_foreign_hash_or_geometry(self):
        for k in ("original","sourceIds","visibleDepth"):
            d = sample()
            d["sha256"][k] = "b"*64
            with self.assertRaises(ValueError):
                verify(d)
        with self.assertRaises(ValueError):
            verify(dict(sample(),triangles=42))
        with self.assertRaises(ValueError):
            verify(dict(sample(),covered=0))

    def test_common_decode_cannot_be_empty(self):
        for k in ("normals","gradients","uRange","vRange","interiorMatches"):
            d = sample()
            d["referenceSignals"][k] = 0
            self.assertFalse(verify(d)["qualified"])
        d = sample()
        d["referenceSignals"]["interiorMatches"] = 801
        with self.assertRaises(ValueError):
            verify(d)

    def test_same_camera_controls(self):
        hashes = {mode:sample()["sha256"] for mode in s.MODES}
        self.assertFalse(s.camera_control(hashes)["passed"])
        hashes["jitter"].update(sourceIds="b"*64,originalDepth="b"*64)
        self.assertTrue(s.camera_control(hashes)["passed"])
        hashes["motion"]["sourceGradients"] = "c"*64
        self.assertFalse(s.camera_control(hashes)["passed"])

    def test_motion_control(self):
        d = sample()
        self.assertFalse(verify(d,"still")["motionVerified"])
        d["motionMax"][1] += .021/720
        self.assertFalse(verify(d)["motionVerified"])

    def test_reject_unbound_statistics(self):
        for key,value in (("limit",12),("p95",1),("mean",float("nan")),("worst",[1,1,44])):
            d = sample()
            d["groups"]["all"]["uvTexels"][key] = value
            with self.assertRaises(ValueError):
                verify(d)

    def test_native_log(self):
        log = "[info] Selected GPU: GPU A\nRVX_VISIBILITY_DONE 2560 1440 43\n[  PASSED  ] 1 test.\n"
        self.assertEqual(s.native_log(log,43),"GPU A")
        for bad in (log+log,log+"[error]",log.replace("43","44"),log.replace("PASSED","FAILED")):
            with self.assertRaises(ValueError):
                s.native_log(bad,43)


if __name__=="__main__":
    unittest.main()
