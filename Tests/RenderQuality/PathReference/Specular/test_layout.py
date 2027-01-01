"""Rehearse changed experimental adapters against real production translation units."""
from pathlib import Path
import subprocess
import sys
import unittest

import host


CASES = (("DynamicGI/Reflections/Fallback","build_retrace","UNITS"),
         ("DynamicGI/Reflections/Fallback/StageProof","build_stages","UNITS"),
         ("DynamicGI/WorldCache","build_cache","UNITS"),
    ("DynamicGI/JointFilter","build_joint","UNITS"),
         ("DynamicGI/SplitBudget","build_split","edge.UNITS"),
         ("GorgeGeometry/RTInventory","build_native","SOURCES"),
         ("PathReference/Hybrid","host","UNITS"),
         ("../ProbeVisibilityValidation/Northline","build_bay","REPLACEMENTS"),
         ("../ProbeVisibilityValidation/Northline","budget_build","REPLACEMENTS"))


class Layout(unittest.TestCase):
    def test_production_owns_transport(self):
        units={Path(u[0]).stem for u in host.UNITS}
        self.assertEqual(units,{"SampleRunner","AuthoredLivingRoomSample","DefaultForwardComposition"})
        for spec in host.UNITS:
            source=host.ROOT/spec[0]
            output=host.transform(source,source.read_text(encoding="utf-8-sig"))
            if source.stem=="DefaultForwardComposition":
                self.assertEqual(output.count("CoatStudy::Install("),1)
                self.assertNotIn("DispatchRays(",output)
                self.assertNotIn("RoomRetrace::current",output)

    def test_prior_adapters(self):
        for base,mod,units in CASES:
            with self.subTest(module=mod):
                script=f"""import sys,pathlib
sys.path.insert(0,'Tests/RenderQuality/{base}')
import {mod} as m
for kw in ([{{}},dict(coverage=True),dict(coverage=True,motion=True),
           dict(coverage=True,motion=True,parked=True),dict(coverage=True,layers=True)]
           if '{mod}'=='build_bay' else [{{}}]):
    for file,*_ in m.{units}:
        path=pathlib.Path(file).resolve()
        text=path.read_text(encoding='utf-8-sig')
        output=(m.budget_source if '{mod}'=='budget_build' else m.transform)(path,text,**kw)
        assert output != text and output.strip()
        if '{mod}' in ('build_bay','budget_build') and path.name=='DiffuseGI.cpp':
            assert output.count('scene.bay.Dispatch(')==1 and 'commands.DispatchRays(' not in output
"""
                subprocess.run([sys.executable,"-B","-X","utf8","-c",script],cwd=host.ROOT,
                               creationflags=subprocess.CREATE_NO_WINDOW,check=True,timeout=45)


if __name__=="__main__":
    unittest.main()
