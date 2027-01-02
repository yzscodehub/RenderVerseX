"""Offline protocol and comparison checks. No host, GPU or build tree required."""
import copy
from pathlib import Path
import unittest

import gorge_graphics_control as audit
from test_gorge_plan_repeats import SEED, blob, fixture


MODE = b"[10:30:00] [CORE] [info] RVX_SCENE_GI_GRAPHICS_ONLY enabled=1\n"


def queue(row,number):
    return (f"[10:30:05] [RENDER] [info] RVX_SCENE_GI_SELECTION_QUEUE frame={row['frame']} "
            f"request={row['request']} queue={number}\n").encode()


def control(arm,forced):
    state,rows,slots = fixture(arm)
    markers = b"".join(queue(row,int(not forced)) for row in rows)
    raw = (MODE if forced else b"")+markers+blob(rows,slots)
    proof = audit.proof(raw,arm,state["frames"],SEED,forced)
    return state,proof


def frame_pair(arm):
    a,x = control(arm,False)
    b,y = control(arm,True)
    return (a["frames"][0],b["frames"][0],x["frames"][0],y["frames"][0],
            x["queues"][0],y["queues"][0],dict(differentPixels=0,nonEmpty=True),arm,[])


class GraphicsTests(unittest.TestCase):
    def test_only_retarget_outputs_and_append_one_switch(self):
        old,new,shader = Path("before"),Path("after"),Path("shader")
        for arm in audit.repeats.ARMS:
            args = ["--sample","rainfall-gorge","--backend","vulkan","--cooked-shader-root",str(shader),
                    "--pipeline","deferred","--render-path","direct","--quality","high","--view","walkthrough",
                    "--smoke","--frames","900","--capture-tick","900","--fixed-delta","0.0166666666666667",
                    "--wait-ready","--ready-timeout-ms",1200000,"--ready-max-frames","2400",
                    "--width","2560","--height","1440","--screenshot",str(old/audit.IMAGE),
                    "--report",str(old/audit.REPORT),"--diagnostics","--validation",
                    "--showcase-profile","realtime","--scene-gi","diffuse","--scene-gi-samples","1"]
            if arm=="both":
                args += ["--scene-gi-mask","alpha"]
            args += ["--scene-gi-probes","--scene-gi-mask-audit","--capture-window","3","--borderless-window"]
            before = args.copy()
            changed = audit.retarget(args,old,new,arm,shader)
            self.assertEqual(args,before)
            self.assertEqual(changed[-1],"--scene-gi-graphics-only")
            self.assertEqual([(x,y) for x,y in zip(args,changed) if x!=y],
                             [(str(old/k),str(new/k)) for k in (audit.IMAGE,audit.REPORT)])
            for option in ("--scene-gi-graphics-only","--scene-gi-probes","--no-validation","--scene-gi-mask"):
                with self.subTest(option=option),self.assertRaises(ValueError):
                    audit.retarget(args+[option],old,new,arm,shader)
            for bad in ("--validation","--scene-gi-mask-audit","--capture-tick"):
                with self.subTest(missing=bad),self.assertRaises(ValueError):
                    audit.retarget([a for a in args if a!=bad],old,new,arm,shader)

    def test_queue_and_flag_markers_are_exact(self):
        state,rows,slots = fixture("both")
        ordinary = b"".join(queue(r,1) for r in rows)
        graphics = b"".join(queue(r,0) for r in rows)
        tail = blob(rows,slots)
        for markers,forced in ((ordinary,False),(graphics,False),(MODE+graphics,True)):
            result = audit.proof(markers+tail,"both",state["frames"],SEED,forced)
            self.assertTrue(result["passed"])
            self.assertEqual([x["request"] for x in result["queues"]],[1,2,3])
        for markers,forced in ((MODE+ordinary,False),(graphics,True),(MODE+MODE+graphics,True),
                               (MODE.replace(b"enabled=1",b"enabled=0")+graphics,True),
                               (MODE+ordinary,True),(queue(rows[0],1)+ordinary,False),
                               (ordinary.replace(queue(rows[0],1),b""),False),
                               (ordinary.replace(b"queue=1",b"queue=2"),False),
                               (ordinary.replace(b"request=2",b"request=4"),False),
                               (ordinary.replace(b"frame=",b"frame=1"),False),
                               (ordinary.replace(b"queue=1",b"queue=1 extra=1"),False)):
            with self.subTest(marker=markers[:72],forced=forced),self.assertRaises(ValueError):
                audit.proof(markers+tail,"both",state["frames"],SEED,forced)

    def test_four_slot_differences_survive_queue_validation(self):
        state,rows,slots = fixture("shared")
        slots[2,1].update(plan="a"*64,first=3,lost=1,shared=89)
        raw = MODE+b"".join(queue(r,0) for r in rows)+blob(rows,slots)
        proof = audit.proof(raw,"shared",state["frames"],SEED,True)
        self.assertFalse(proof["passed"])
        self.assertEqual(proof["failedTicks"],[899])
        self.assertEqual(proof["frames"][1]["slots"][1]["firstCellXY"],[3,0])
        slots.pop((3,2))
        with self.assertRaises(ValueError):
            audit.proof(MODE+b"".join(queue(r,0) for r in rows)+blob(rows,slots),"shared",state["frames"],SEED,True)

    def test_same_arm_visibility_inputs_b4_and_acquisition_are_separate(self):
        for arm in audit.repeats.ARMS:
            args = frame_pair(arm)
            result = audit.compare_frame(*args)
            self.assertTrue(result["passed"] and result["queueChanged"])
            for key in audit.inputs.DIGESTS:
                changed = copy.deepcopy(args)
                changed[1]["incidentInputs"][key] = "9"*64
                result = audit.compare_frame(*changed)
                self.assertFalse(result["passed"])
                self.assertEqual(result["firstDifference"],key)
            for key,change in (
                    ("constants",lambda v:v[3]["slots"][0].update(constants="9"*64)),
                    ("receivers",lambda v:v[1]["sceneGI"]["sampling"].update(tracedReceivers=1)),
                    ("paths",lambda v:v[1]["diffuseGI"].update(hits=1)),
                    ("candidates",lambda v:v[1]["sceneGI"]["sampling"].update(maskCandidates=7)),
                    ("work",lambda v:v[1].update(opaqueDraws=3)),
                    ("display",lambda v:v[6].update(differentPixels=1))):
                changed = copy.deepcopy(args)
                change(changed)
                result = audit.compare_frame(*changed)
                self.assertFalse(result["passed"])
                self.assertIn(key,result["differentLayers"])
            args[3]["passed"] = False
            result = audit.compare_frame(*args)
            self.assertTrue(result["crossProcessPassed"])
            self.assertFalse(result["passed"])


if __name__=="__main__":
    unittest.main()
