"""Byte-level adaptive readback and native raster region controls."""
import unittest
from unittest.mock import patch

import numpy as np

import adaptive_map as check


SEED = 2713
PHASE = check.replay.sampling_phase(899, SEED)


def fixture():
    data = np.zeros((check.TILES,8),dtype="<u4")
    data[:,3] = 0xffffffff
    # Four adjacent fallback bits in the first quad, together with one
    # probe-supported tile, and one upper-word quad in the last tile.
    data[0,0] = 0x303
    data[0,2] = data[-1,2] = 4 << 13
    data[1,2] = (64 << 6) | (64 << 13)
    data[1,3] = 42
    data[-1,1] = 0xc0c00000
    data[:,2] |= check.tile_tag(data, PHASE)
    # First group shares a masked pair, last group failed contact.
    for tile, q, reason, decision in ((0,0,6,3), (check.TILES-1,15,5,1)):
        data[tile,4+q//8] |= reason << (4*(q%8))
        data[tile,6] |= decision << (2*q)
        first = int(check.mix((16*tile+q) ^ (((PHASE>>6) * 0x9e3779b9) & 0xffffffff)))
        data[tile,7] |= ((first ^ PHASE ^ (PHASE>>3)) & 1) << (16+q)
    data[0,7] |= 1
    gather = dict(width=2560,height=1440,activeProbes=1,plannedProbes=1,probeDirections=4,plannedReceivers=72,
                  gatheredReceivers=64,fallbackReceivers=8,plannedFallback=8,resolvedFallback=8)
    adaptive = dict(mode="reuse",sourceFrame=940,fullQuads=2,surfaceRejected=0,materialRejected=0,motionRejected=0,
                    historyRejected=0,plannedQuads=2,plannedMasked=1,testedQuads=2,contactRejected=1,
                    varianceRejected=0,safeQuads=1,safeMasked=1,sharedQuads=1,physicalFallback=6,failures=0)
    row = dict(sceneGI=dict(sampling=dict(gather=gather,adaptive=adaptive)),sceneGIAdaptiveMode="reuse",
               tick=900,requestId=1,frameSequence=941)
    return data,row


def log(words):
    head = "[01:20:33] [RENDER] [info] RVX_GI_ADAPTIVE_"
    lines = [head+f"TILES frame=941 request=1 first={i} data="+words[i:i+64].tobytes().hex()
             for i in range(0,len(words),64)]
    lines.append(head+f"RESULT frame=941 request=1 tick=899 seed={PHASE} mode=reuse previous=940 "
                 f"raw={'a'*64} plan={check.digest(words[:,:4].tobytes())} map={check.digest(words.tobytes())}")
    return "\n".join(lines).encode()


class AdaptiveTests(unittest.TestCase):
    def test_full_raster_capture_including_high_word_and_last_block(self):
        words, row = fixture()
        parsed, = check.bind(log(words), [row], "reuse", SEED)
        np.testing.assert_array_equal(parsed, words)
        self.assertEqual(row["adaptiveResult"]["actualOmissions"],2)
        self.assertEqual(row["adaptiveResult"]["originalFallbackPerTile"][4],2)
        self.assertTrue(row["adaptiveResult"]["exercised"])

    def test_cannot_move_observations_or_claim_occupancy(self):
        words, row = fixture()
        raw = log(words)
        first, other, rest = raw.split(b"\n",2)
        for corrupt in (other+b"\n"+first+b"\n"+rest, first+b"\n"+rest,
                        raw.replace(b"request=1",b"request=2",1),
                        raw.replace(b"raw="+b"a"*64,b"raw="+b"0"*64),
                        raw.replace(b"previous=940",b"previous=939"),raw[:-1]):
            with self.assertRaises(ValueError):
                check.bind(corrupt,[row],"reuse",SEED)
        for col, bit in ((0,1),(2,1<<24),(4,8),(6,3),(7,1),(7,1<<16)):
            bad=words.copy()
            bad[0,col] ^= bit
            with self.subTest(column=col,bit=bit), self.assertRaises(ValueError):
                check.validate(bad,PHASE,row)
        words[0,4],words[0,6],words[0,7] = 2,0,1
        with self.assertRaisesRegex(ValueError,"masked classification"):
            check.validate(words,PHASE,row)

    def test_mask_and_direction_counts_exclude_chained_and_phantom_group(self):
        data,row=fixture()
        a=row["sceneGI"]["sampling"]["adaptive"]
        with patch.dict(a,sourceFrame=0), self.assertRaises(ValueError):
            check.validate(data,PHASE,row)
        for key in ("physicalFallback","sharedQuads","safeQuads","safeMasked","motionRejected"):
            with patch.dict(a,{key:a[key]+1}), self.assertRaises(ValueError):
                check.validate(data,PHASE,row)
        with patch.dict(a, mode="observe",sharedQuads=0,physicalFallback=8):
            self.assertEqual(check.validate(data,PHASE,row)["actualOmissions"],0)
        data[0,4],data[0,6],data[0,7]=0,0,0
        with self.assertRaisesRegex(ValueError,"complete fallback"):
            check.validate(data,PHASE,row)

    def test_omitted_pixels_are_opposite_real_donors_in_native_coordinates(self):
        data,_=fixture()
        reference=np.zeros((1440,2560,3),dtype=np.uint8)
        trial=reference.copy()
        x=1-((data[0,7]>>16)&1)
        trial[0,int(x),1]=32
        result=check.regions(data,reference,trial,"rainfall-gorge",True)
        self.assertFalse(result["passed"])
        items=result["groups"]
        self.assertEqual(items["omitted"]["pixels"],2)
        self.assertEqual(items["maskedOmitted"]["differentPixels"],1)
        self.assertEqual(items["donors"]["maximum"],0)
        self.assertEqual(items["contactRejected"]["pixels"],4)
        self.assertIsNone(items["varianceRejected"]["passed"])


if __name__=="__main__":
    unittest.main()
