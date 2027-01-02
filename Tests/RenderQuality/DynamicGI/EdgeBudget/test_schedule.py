"""Complement and rejection tests for the alternating edge schedule."""
import unittest

from edge_shader import RAY, TAA, shader
from build_edge import ROOT
from interleave import count_pairs


class TileScheduleTests(unittest.TestCase):
    def test_every_jitter_phase_has_complementary_coverage(self):
        header = ROOT/"Source/Runtime/RenderContracts/Include/RenderContracts/TemporalJitter.h"
        self.assertIn("RVX_RENDER_TEMPORAL_JITTER_PHASE_COUNT = 8U",header.read_text(encoding="utf-8-sig"))
        for seed in (0,1,2603,2609,2617,2621):
            for tile in range(16):
                def enabled(index):
                    clock = index ^ (seed*0x9e3779b9 & 0xffffffff)
                    return (tile ^ clock ^ (clock>>3))&1
                for tick in range(128):
                    self.assertNotEqual(enabled(tick),enabled(tick+8))
                    self.assertEqual(enabled(tick),enabled(tick+16))

    def test_only_raygen_selection_changes(self):
        for asset in (RAY,TAA):
            text = (ROOT/"Source/Runtime/Render/Shaders"/asset).read_text(encoding="utf-8-sig")
            regular = shader(asset,text)
            candidate = shader(asset,text,alternate_tiles=True)
            if asset==TAA:
                self.assertEqual(regular,candidate)
            else:
                self.assertIn("valid && refreshEdge",candidate)
                self.assertNotIn("refreshEdge",regular)
                self.assertIn("const uint tilePair = (pixel.x >> 3u) ^ (pixel.y >> 3u)",candidate)

    def test_real_work_required_per_phase(self):
        before = {i:(1,100,20) for i in range(16)}
        after = {i:(1,100,7 if i<8 else 13) for i in range(16)}
        self.assertEqual(count_pairs(before,after)["matchedPairs"],8)
        for bad in ((1,100,12),(1,100,20),(1,99,13),(4,100,0)):
            with self.subTest(bad=bad),self.assertRaises(ValueError):
                count_pairs(before,{**after,14:bad})


if __name__=="__main__":
    unittest.main()
