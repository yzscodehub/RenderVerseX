import copy
import unittest
from unittest.mock import patch

import display_programs as study


class DisplayProgramTests(unittest.TestCase):
    def setUp(self):
        other=dict(asset="Sample.hlsl",entry="VS",export="VS",defines=[],target="vs_6_0",reflectionSha256="r",
                   codeSha256="v",keySha256="k",permutationSha256="p",runtimeIdentity="o")
        self.a={str(i):dict(other) for i in range(171)}
        self.a["pixel"]=dict(other,asset=study.TONE,entry="PSMain",export="PSMain",target="ps_6_0",
                             defines=[("RVX_FULLSCREEN_UV_Y_MATCHES_CLIP_Y","0")])
        self.b=copy.deepcopy(self.a)
        self.b["pixel"].update(runtimeIdentity="q",codeSha256="u")

    def test_loader_requires_a_real_pixel_header(self):
        with patch.object(study.pack_equivalence, "loader") as outer:
            raw = bytearray(200)
            raw[24] = 16
            study.check_loader("pixel", raw, self.a["pixel"], "DX12")
            outer.assert_called_once_with("pixel", raw, self.a["pixel"], "DX12")
            raw[24] = 1
            with self.assertRaisesRegex(ValueError, "pixel stage"):
                study.check_loader("pixel", raw, self.a["pixel"], "DX12")
        with self.assertRaisesRegex(ValueError, "loader header"):
            study.check_loader("pixel", b"", self.a["pixel"], "DX12")
        with self.assertRaisesRegex(ValueError, "loader header"):
            study.check_loader("pixel", bytes(200), self.a["pixel"], "Vulkan")

    def test_only_selected_shader_changes(self):
        self.assertEqual(study.single_delta(self.a,self.b,"DX12")["unchanged"],171)
        with self.assertRaises(ValueError):
            study.single_delta(self.a,self.b,"Vulkan")
        with self.assertRaises(ValueError):
            study.single_delta(self.a,self.a,"DX12")

    def test_original_shader_and_reflection_remain_bound(self):
        for path in ("13","pixel"):
            for field in study.ABI:
                data=copy.deepcopy(self.b)
                data[path][field]="changed"
                with self.assertRaises(ValueError):
                    study.single_delta(self.a,data,"DX12")
        for key in study.CODE:
            trial=copy.deepcopy(self.b)
            trial["0"][key]="drift"
            with self.assertRaises(ValueError):
                study.single_delta(self.a,trial,"DX12")
            with self.assertRaises(ValueError):
                study.unchanged(self.b,trial)

    def test_no_unmeasured_tone_or_missing_program_can_enter_the_final_product(self):
        study.unchanged(self.b,copy.deepcopy(self.b))
        with self.assertRaises(ValueError):
            study.unchanged(self.b,self.a)
        extra=copy.deepcopy(self.b)
        del extra["0"]
        with self.assertRaises(ValueError):
            study.unchanged(self.b,extra)
        with self.assertRaises(ValueError):
            study.single_delta(self.a,extra,"DX12")


if __name__=="__main__":
    unittest.main()
