from copy import deepcopy
import unittest

import paired as driver


class AlphaControl(unittest.TestCase):
    def test_previously_pinned_source_cannot_be_overwritten(self):
        pins={"cook":"original"}
        driver.bind(pins,"cook","original")
        with self.assertRaises(ValueError):
            driver.bind(pins,"cook","modified")
        self.assertEqual(pins["cook"],"original")

    def test_only_one_program(self):
        name="DX12/0123456789abcdef.rvxshader"
        old={name:"original","marker":"abc"}
        self.assertEqual(driver.delta(old,{**old,name:"new"}),name)
        for wrong in (old,{},dict(old,second="unused"),{**old,name:"delta","marker":"x"},dict(old,marker="new")):
            with self.assertRaises(ValueError):
                driver.delta(old,wrong)

    def test_optical_control(self):
        proof=dict(gi=dict(history=True,hits=11,rays=12),
                   probes=[dict(metadataSha256="m",addressSha256="a",landscape=[1],bytes=[12,24,36,48])
                           for _ in range(3)])
        item=dict(transport=proof,retention=dict(population=[10,11]))
        doc=dict(schema=driver.SCHEMA,passed=True,mode="capture",runs=[item,deepcopy(item)],
                 comparison=[dict(geometryWorkExact=True,tick=t) for t in driver.combo.TICKS],
                 exact=[dict(colorExact=True,velocityExact=True,csmExact=True,drawIdentityExact=True,
                             tick=t,pixelDifferences=dict(depth=0)) for t in driver.combo.TICKS])
        driver.verify_optical(doc)
        for path,value in ((["comparison"],[]),(["comparison",0,"geometryWorkExact"],False),
                           (["runs",1,"transport","gi","hits"],10),(["runs",0,"retention","population"],[11,10]),
                           (["runs",1,"transport","probes",1,"addressSha256"],"b"),
                           (["exact",2,"colorExact"],False),(["exact",0,"pixelDifferences","depth"],2)):
            wrong=deepcopy(doc)
            obj=wrong
            for key in path[:-1]:
                obj=obj[key]
            obj[path[-1]]=value
            with self.subTest(change=path),self.assertRaises(ValueError):
                driver.verify_optical(wrong)

    def test_missing_timing_pair(self):
        with self.assertRaises(ValueError):
            driver.verify_timing([],[],[])


if __name__=="__main__":
    unittest.main()
