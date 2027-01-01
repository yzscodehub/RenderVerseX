"""Independent controls for probe injection, upload mapping, and the term-only Resolve recipes."""
from pathlib import Path
import unittest

import numpy as np

import sample_terms as shots
import views


def receipt():
    values = np.zeros((14,1968),np.uint8)
    f = values[-1].view("<f4")
    u = f.view("<u4")
    f[:2]=[2560,1440]
    f[4:6]=[1280,720]
    u[12:16]=[64,6,12,5126]
    f[24:29]=[0,1,1,7,.4]
    u[36]=100
    world,inv = np.eye(4),np.eye(4)
    world[:3,3] = shots.probe.CENTER
    inv[:3,3] = -world[:3,3]
    f[44:47]=world[:3,3]
    f[76:79]=shots.probe.EXTENT
    f[108:124]=world.T.flatten()
    f[236:252]=inv.T.flatten()
    f[364:367]=shots.probe.BOX["boxProjectionSize"]
    f[428:431]=[1/3,0,1]
    f[460:476]=f[476:492]=np.eye(4).flatten()
    camera = dict(eye=[0]*3,vp=list(np.eye(4).flatten()),inverse=list(np.eye(4).flatten()))
    return values,dict(controls=dict(camera=camera)),dict(shots.probe.BOX,enabled=True)


class TermControls(unittest.TestCase):
    def test_true_geometry_transform(self):
        a,b,c = receipt()
        self.assertEqual(shots.placement(a,b,c)["ready"],1)
        for slot in (1,5,14,15,16,25,26,28,36,44,77,108,240,366,396,428,430,460,491):
            corrupt = a.copy()
            corrupt[-1].view("<f4")[slot] = 17
            with self.subTest(slot=slot),self.assertRaises(RuntimeError):
                shots.placement(corrupt,b,c)
        with self.assertRaises(RuntimeError):
            shots.placement(a,b,{"enabled":False})

    def test_uses_real_resolve(self):
        base=(views.cook.SOURCE/views.cook.SSR).read_text(encoding="utf-8-sig")
        with self.assertRaises(RuntimeError):
            views.shader(base,"local")
        source = base.replace("#define RVX_HYBRID_COAT_ROUTE 0","#define RVX_HYBRID_COAT_ROUTE 2").replace(
                              "#define RVX_SSR_GRID_WALK 0","#define RVX_SSR_GRID_WALK 1")
        for name,(term,alpha) in views.VIEWS.items():
            result = views.shader(source,name)
            self.assertEqual(result.count(f"output.sceneColor = float4({term}, {alpha});"),1)
            self.assertLess(result.index("const float unshapedConfidence"),result.index("confidence = RVX_CoatScreenConfidence"))
            self.assertLess(result.index("RVX_EncodeCoatFallback"),result.index("RVX_STUDY_TERM"))
            for bad in (source+source,"",result):
                with self.assertRaises(RuntimeError):
                    views.shader(bad,name)

    def test_link_units(self):
        host = shots.host
        units = {}
        for unit in host.UNITS:
            path=host.ROOT/unit[0]
            units[path.stem]=host.transform(path,path.read_text(encoding="utf-8-sig"))
        self.assertEqual(len(units),len(host.UNITS))
        self.assertIn("RoomBox",units["AuthoredLivingRoomSample"])
        for stem in ("SSR","CoatReflections"):
            self.assertEqual(units[stem].count("RVX_ROUTE_WEIGHTS_ONLY 1"),1)
        self.assertIn("GlassStudy::Arm",units["CoatReflections"])
        self.assertEqual(units["TranslucencyFeatureAdapter"].count("GlassStudy::Record"),2)


if __name__ == "__main__":
    unittest.main()
