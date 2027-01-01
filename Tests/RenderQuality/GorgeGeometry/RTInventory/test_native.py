from collections import Counter
from copy import deepcopy
import unittest

import native as lab


class PackedFrames(unittest.TestCase):
    def setUp(self):
        self.frame=dict(frameSequence=88,requestId=1,tick=22)
        self.row=dict(sequence=88,request=1,completion=109,tables=[[],[],[],[]],addresses=[],
                      originals=[],metadata="a"*64)
        self.unique=Counter()
        self.all=Counter()
        self.total=0
        for i in range(2):
            layout=[]
            for t,size in enumerate((12,24,36,48)):
                hole=int(i==0 and t==3)
                key=(size,hole,lab.sha(bytes([0 if hole else 5*i+t])*size))
                self.row["tables"][t].append([size*i,*key])
                self.total+=size
                layout.append(key)
            identity=(tuple(layout),bool(i))
            self.unique[identity]+=1
            for _ in range(1+i):
                self.all[identity]+=1
                self.row["addresses"].append([i*3,i*3,0xb8+(0x101 if i else 0),0 if i else 0xffffffff])
                self.row["originals"].append([3+len(self.row["addresses"]),i,0xb8+(0x101 if i else 0)])

    def verify(self,row):
        return lab.validate_table(row,self.frame,100,(self.unique,self.all,self.total))

    def test_full_input_and_noncanonical_order(self):
        self.row["addresses"].reverse()
        with self.assertRaises(ValueError):
            self.verify(self.row)
        self.row["originals"].reverse()
        result=self.verify(self.row)
        self.assertEqual((result["bindings"],result["unique"],result["masked"]),(3,2,2))
        self.assertEqual(result["slots"],[1]*4)

    def test_reject_missing_or_repeated_submission(self):
        for k,v in (("request",3),("completion",100),("sequence",87)):
            with self.assertRaises(ValueError):
                self.verify(dict(self.row,**{k:v}))

    def test_reject_corrupt_stream_or_hole(self):
        for part,index,value in ((0,0,8),(1,1,28),(2,3,"a"*64),(3,2,1)):
            changed=deepcopy(self.row)
            changed["tables"][part][1][index]=value
            with self.assertRaises(ValueError):
                self.verify(changed)

    def test_reject_shifted_addresses_and_aliases(self):
        for index,value in ((0,1),(1,0),(2,0x1b8),(3,0xffffffff)):
            changed=deepcopy(self.row)
            changed["addresses"][1][index]=value
            with self.assertRaises(ValueError):
                self.verify(changed)
        self.row["addresses"][1]=self.row["addresses"][0]
        with self.assertRaises(ValueError):
            self.verify(self.row)

    def test_strict_anchors(self):
        for spec in lab.builder.SOURCES:
            path=lab.ROOT/spec[0]
            text=path.read_text(encoding="utf-8-sig")
            self.assertNotEqual(lab.builder.transform(path,text),text)
            with self.assertRaises((ValueError,RuntimeError)):
                lab.builder.transform(path,"")


if __name__=="__main__":
    unittest.main()
