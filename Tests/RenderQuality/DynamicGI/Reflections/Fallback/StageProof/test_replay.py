import unittest

import numpy as np

import replay as lab


class StageProof(unittest.TestCase):
    def test_journal_keeps_only_360_logical_records(self):
        projection=np.eye(4).ravel().tolist()*2
        def sample(index,tick):
            return lab.CAMERA.pack(index,tick,*projection,0.,1.,0.,100.,2560,1440,4,index)
        active=b"".join(sample(i+5,i) for i in range(360))
        rows,pre,tail=lab.cameras(sample(4,3)+active+sample(365,360),364)
        self.assertEqual((len(rows),pre,tail),(360,1,1))
        for raw in (active[176:],active[:-1],active[:176]+active,sample(5,9)+active[176:]):
            with self.assertRaises(ValueError):
                lab.cameras(raw,364)

    def test_header_and_identity(self):
        words=[lab.WIDTH*lab.HEIGHT,0,lab.ROWS*lab.COLS,4]+[0]*60
        header=lab.BLOCK.pack(400,1,702,*words)
        log="RVX_RETRACE "+" ".join(map(str,lab.BLOCK.unpack(header)))
        records=np.zeros((360,640,16),dtype="<u4")
        h=records.view("<f2")
        records[0,0,0]=np.float32(.01).view("<u4")
        for i in range(6):
            h[:,:,8+4*i]=i+1
        raw=header+records.tobytes()
        planes,meta=lab.decode(raw,log,400)
        self.assertEqual(float(planes["rawGI"][0,0,0]),1.)
        self.assertEqual(float(planes["postSSR"][0,0,0]),5.)
        self.assertEqual(meta["samples"],230400)
        for data,trace,frame in ((raw[:-4],log,400),(raw,log,401),(raw,log+"\n"+log,400),
                                 (raw,log.replace(" 702 "," 700 "),400)):
            with self.assertRaises(ValueError):
                lab.decode(data,trace,frame)

    def test_display_sample_uses_same_coordinates(self):
        image=np.zeros((1440,2560,3),dtype=np.uint8)
        stage=np.zeros((360,640,1),dtype=np.float32)
        def visit():
            return dict(path=[b"x"],image=image.copy(),planes={name:stage for name in lab.FIELDS})
        a,b=visit(),visit()
        b["image"][2,2,0]=3
        b["image"][5,6,1]=4
        b["planes"]["depth"]=stage.copy()
        b["planes"]["depth"][0,0,0]=.5
        diff=lab.stage_pair(a,b)
        self.assertEqual((diff["displayed"],diff["samplesOverOne"]),(2,1))
        self.assertEqual(diff["stages"]["depth"]["alsoDisplay"],1)
        self.assertEqual(diff["stages"]["postGI"]["alsoDisplay"],0)


if __name__=="__main__":
    unittest.main()
