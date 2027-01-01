"""Guard the separate surface and participating-medium controls."""
import unittest

import numpy as np

import media_response as audit


class MediaControls(unittest.TestCase):
    def test_requests_do_not_expand_the_permitted_set(self):
        self.assertEqual(len(audit.CASES),38)
        self.assertEqual(len({audit.paths(k)[0] for k in audit.CASES}),38)
        for case in audit.CASES:
            argv = audit.request(case)
            self.assertEqual(argv[-3:],["--medium-study","unshadowed" if case[1]=="repeat" else case[1],"--borderless-window"])
            self.assertEqual(argv[argv.index("--display-study")+1],"reference")
            self.assertEqual(argv[argv.index("--scene-gi")+1],"diffuse")
            self.assertEqual(argv[argv.index("--capture-tick")+1],"120")
            self.assertNotIn("--virtual-geometry",argv)
        for case in (("room","sun","vulkan"),("gorge","local","dx12"),("station","sun","dx11")):
            with self.assertRaises(ValueError):
                audit.request(case)

    def test_replacement_is_a_distinct_process_with_the_same_inputs(self):
        target = ("bistro","unshadowed","dx12")
        for case in audit.CASES:
            expected = "-".join((audit.PREFIX,*case)) + ("-r2" if case==target else "")
            key,folder,stem,run = audit.paths(case)
            self.assertEqual((key,folder.name,run),(expected,expected,expected+"-"+stem.name))
            self.assertEqual(stem.parent,folder)
            self.assertIn(str(stem)+".ppm",audit.request(case))
        old = "media84-bistro-unshadowed-dx12"
        spec = dict(id=old,command="old",required=True,expectedArtifact="build/RVXBatch01/"+old+".json")
        ledger = {"features":[dict(id="gfx-24",verification=[spec],evidence=[])]}
        with self.assertRaises(ValueError):
            audit.verify_request(ledger,target,fresh=False)
        with self.assertRaises(ValueError):
            audit.case_label(("bistro","unshadowed","dx12-r2"))

    def test_emission_is_pinned_to_this_view_and_fixed_medium(self):
        text = ("[CORE] RVX_MEDIA84 frame=1228 mode=sun active=1 sun=1 local=0 density=0.0026 "
                "g=0.3 maxDistance=130 base=1.3 falloff=0.085 temporal=1 blend=0.9\n")
        data = audit.emitted(text,"gorge","sun",1228)
        self.assertTrue(data["directional"])
        self.assertFalse(data["local"])
        for value in (text+text,"",text.replace("1228","1229"),text.replace("0.0026","NaN"),
                      text.replace("active=1","active=0"),text.replace("local=0","local=1"),
                      text.replace("mode=sun","mode=off"),text.replace("0.085","0.08")):
            with self.assertRaises(ValueError):
                audit.emitted(value,"gorge","sun",1228)

    def test_surface_resources_stay_present_when_fog_shadows_are_off(self):
        sample = dict(directionalShadowRequested=True,directionalShadowProducedCascadeCount=3,
                      directionalShadowResolvedCascadeCount=3,pointShadowRequestedCount=0,spotShadowRequestedCount=3,
                      localShadowRequestCount=3,localShadowAtlasReady=True,directionalShadowDrawCount=300,
                      localShadowCasterDrawCount=20)
        self.assertEqual(audit.surface(sample,"bistro")["localDraws"],20)
        for change in (dict(localShadowCasterDrawCount=0),dict(spotShadowRequestedCount=2),
                       dict(directionalShadowDrawCount=0),dict(localShadowAtlasReady=False)):
            with self.assertRaises(ValueError):
                audit.surface(dict(sample,**change),"bistro")

    def test_control_variation_is_never_an_effect(self):
        noise = dict(differentPixels=200,meanAbsoluteRGB=.001,signedLuminance=-.0008,darkerPixels=180)
        actual = dict(differentPixels=1000,meanAbsoluteRGB=.004,signedLuminance=-.002,darkerPixels=500)
        self.assertTrue(audit.response(actual,noise,True))
        self.assertFalse(audit.response(noise,noise,False))
        for weak in (dict(differentPixels=1),dict(darkerPixels=1),dict(signedLuminance=.003),
                     dict(signedLuminance=-.0007),dict(meanAbsoluteRGB=.0009)):
            self.assertFalse(audit.response(dict(actual,**weak),noise,True))

    def test_pre_tone_measurement_does_not_clip_to_display_range(self):
        base = np.ones((97,4,4),dtype=np.float16)*5
        end = base.copy()
        end[0,0,:3] += 1
        end[-1,0,:3] -= 2
        end[0,1,3] = 0
        result = audit.hdr_difference(base,end)
        self.assertEqual((result["darkerPixels"],result["brighterPixels"],result["differentPixels"]),(1,1,2))
        self.assertEqual(result["peakRGB"],2)
        self.assertAlmostEqual(result["meanAbsoluteRGB"],3/(97*4))
        self.assertLess(result["signedLuminance"],0)
        end[0,0,0] = np.nan
        for wrong in (end,end[:-1],base.astype(np.float32)):
            with self.assertRaises(ValueError):
                audit.hdr_difference(base,wrong)


if __name__=="__main__":
    unittest.main()
