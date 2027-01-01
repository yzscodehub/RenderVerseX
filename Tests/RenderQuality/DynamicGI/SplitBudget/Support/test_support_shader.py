"""CPU controls for the private point-ray support test. No cook or GPU."""
import math
import random
import re
import unittest
from unittest.mock import patch

import build_support as host
import support_shader as support

SHADERS = host.ROOT/"Source/Runtime/Render/Shaders"
RAY = (SHADERS/support.RAY).read_text(encoding="utf-8-sig")
TAA = (SHADERS/support.TAA).read_text(encoding="utf-8-sig")
BASE = support.split_shader.shader(support.RAY, RAY)
OUT = support.shader(support.RAY, RAY)


def outside(origin, direction, spheres, bias=.002, tmin=.001, tmax=1000.):
    if not 1 <= len(spheres) <= 2 or not (0 <= bias <= .1 and 0 <= tmin < tmax <= 1024):
        return False
    if not all(abs(x) <= 256 for x in origin):
        return False
    norm2 = sum(v*v for v in direction)
    if not .25 <= norm2 <= 4:
        return False
    for center,radius in spheres:
        if not (all(abs(x) <= 256 for x in center) and .0001 < radius <= 256):
            return False
        delta = [c-x for c,x in zip(center,origin)]
        t = max(0.,sum(x*y for x,y in zip(delta,direction))/norm2)
        distance = math.dist(delta,[v*t for v in direction])
        if not distance > radius+.01+(math.hypot(*origin)+math.hypot(*center)+radius)/4096:
            return False
    return True


def validate(mode, echo, point_only, directions, rays, counts):
    candidates,skipped,witness_rays,hits,terminated,violations = counts
    if (mode not in (0,1,2) or echo != mode or violations or candidates > point_only or
            (mode == 0 and candidates) or skipped != (candidates if mode == 2 else 0) or
            rays < directions-skipped):
        raise ValueError("Bad mode or skip")
    if mode == 1 and candidates:
        if not (candidates <= witness_rays <= rays and terminated <= hits <= witness_rays and
                terminated <= candidates):
            raise ValueError("Bad witness counts")
    elif witness_rays or hits or terminated:
        raise ValueError("Unexpected witness")


class SupportTests(unittest.TestCase):
    def test_forward_half_line_and_boundary(self):
        o = (0,0,0)
        d = (1,0,0)
        behind = ((-5,0,0),1)
        self.assertTrue(outside(o,d,[behind]))
        self.assertTrue(outside(o,d,[behind,((4,1.1,0),1)]))
        for center in ((0,0,0),(-.5,0,0),(6,1,0),(6,1.005,0),(20,0,0)):
            self.assertFalse(outside(o,d,[behind,(center,1)]))
        # The light is well beyond the first ray's TMax. Thin hits can reset it.
        self.assertFalse(outside(o,(.5,0,0),[((200,0,0),1)],tmax=3))
        self.assertFalse(outside(o,(2,0,0),[((200,0,0),1)]))
        self.assertFalse(outside((0,.04,0),d,[((2,1.03,0),1)]))

    def test_unsupported_inputs_take_full_path(self):
        o,d = (0,0,0),(1,0,0)
        sphere = ((-5,0,0),1)
        for invalid in (float("inf"),float("nan"),300.):
            self.assertFalse(outside((invalid,0,0),d,[sphere]))
            self.assertFalse(outside(o,(invalid,0,0),[sphere]))
            self.assertFalse(outside(o,d,[sphere,((0,invalid,0),1)]))
            self.assertFalse(outside(o,d,[((-5,0,0),invalid)]))
        for vector in ((0,0,0),(.15,0,0),(2.1,0,0)):
            self.assertFalse(outside(o,vector,[sphere]))
        for lights in ([],[sphere]*3,[((0,8,0),0)]):
            self.assertFalse(outside(o,d,lights))
        for bad in (dict(tmin=-1),dict(bias=-.01),dict(tmax=1.e7),dict(tmax=.0001)):
            self.assertFalse(outside(o,d,[sphere],**bad))

    def test_no_skip_for_constructed_inside_hits(self):
        rng = random.Random(716)
        for _ in range(320):
            origin = [rng.uniform(-24,24) for _ in range(3)]
            v = [rng.uniform(-1,1) for _ in range(3)]
            scale = rng.uniform(.51,1.99)/math.hypot(*v)
            direction = [x*scale for x in v]
            # Independent construction from actual forward segments and offsets.
            p = origin
            for _ in range(rng.randrange(1,33)):
                step = rng.uniform(.001,2.)+.002
                p = [x+step*y for x,y in zip(p,direction)]
            radius = rng.uniform(.02,4.)
            center = [x+rng.uniform(-.5,.5)*radius for x in p]
            self.assertLess(math.dist(p,center),radius)
            self.assertFalse(outside(origin,direction,[(center,radius)]))

    def test_original_trace_and_weight_preserved(self):
        self.assertEqual(support.shader(support.TAA,TAA),support.split_shader.shader(support.TAA,TAA))
        for op in ("GITraceIncident(", "TraceRay(", "GIEvaluatePointLights(", "register(", "pointSum +="):
            self.assertEqual(OUT.count(op),BASE.count(op))
        for anchor in ("supportMode != 0u && !traceEnvironment && pointLightsEnabled && valid",
                       "OutsidePointSupport(position, direction)", "dot(delta, direction) / norm2",
                       "sphere.w + 0.01 + scale * (1.0 / 4096.0)", "position=hit.position+direction*GIEnvironmentAndBias.y;",
                       "float3 origin=world.xyz/world.w+n*GIEnvironmentAndBias.y;",
                       "if(valid && !terminated) GIInvalid(32);", "if(hit.valid==0) { valid=false; break; }",
                       "pointSum * (RVX_DIFFUSE_GI_PI / max(1u, localSamples))",
                       "sum*(RVX_DIFFUSE_GI_PI/max(1u,environmentSamples))"):
            self.assertIn(anchor,OUT)
        body = OUT[OUT.index("float3 GITraceIncident("):OUT.index('[shader("raygeneration")]')]
        order = [body.index(s) for s in ("if (supportMode == 2u)", "++supportStats.skipped;", "return 0.0;",
                                      "GIPayload hit=GITrace(", "if(hit.hit==GI_TRANSMISSION)",
                                      "if (candidate && diffuseBounces == 0u)", "InsidePointSupport(hit.position)",
                                      "GIEvaluatePointLights(", "++savedContinuations;",
                                      "pointLightSamples.shadowRays != beforeShadow", "any(pointLightSamples.incident != 0.0)",
                                      "++supportStats.violations;", "valid = GIInvalid(0x400000u);")]
        self.assertEqual(order,sorted(order))

    def test_host_shader_agree_on_abi_and_unmodified_logs(self):
        units = {}
        for rel,*_ in host.UNITS:
            p = host.ROOT/rel
            units[p.stem] = host.transform(p,p.read_text(encoding="utf-8-sig"))
        history,transport = units["DiffuseGIHistory"],units["DiffuseGI"]
        for fragment in ('std::getenv("RENDERVERSE_RAY_SUPPORT")','!s_splitBudget || s_prefixReuse || !value',
                         'std::strcmp(value, "0") && std::strcmp(value, "1") && std::strcmp(value, "2")'):
            self.assertIn(fragment,history)
        for fragment in ("frame->CounterBytes() != 160u","zero[32] = frame->supportMode;",
                         "zero[33] = 0xffffffffu;", "counts[32] != mode || counts[33] != mode || counts[39]",
                         "counts[0] < directions - skipped", "counts[27] > counts[26] - skipped"):
            self.assertIn(fragment,transport)
        logs = re.findall(r'std::fopen\("([^"]+\.csv)", "wx"\)',transport)
        self.assertEqual(logs,["support.csv","prefix.csv","env-rays.csv","edge.csv"])
        self.assertIn('"%llu,%u,%u,%u,%u,%u,%u,%u\\n"',transport)
        self.assertIn("if (splitBytes == 160u)",OUT)
        self.assertNotIn("splitBytes == 128u",OUT)
        self.assertIn("supportMode > 2u || prefixMode != 0u",OUT)
        self.assertIn("GIDiagnostics.Load(128)",OUT)
        self.assertIn("GIDiagnostics.Store(132, supportMode)",OUT)
        gate = OUT.index("if(WaveIsFirstLane())",OUT.index("const uint candidateTotal"))
        writes = OUT[gate:OUT.index("#endif",gate)]
        for i,name in enumerate(("candidate","skip","witnessRay","witnessHit","witnessEnd","violation"),34):
            self.assertIn(f"const uint {name}Total = WaveActiveSum(",OUT)
            self.assertIn(f"InterlockedAdd({4*i}, {name}Total);",writes)

    def test_control_witness_skip_and_invalid_telemetry(self):
        validate(0,0,3,4,7,(0,0,0,0,0,0))
        validate(1,1,3,4,7,(3,0,5,4,3,0))
        validate(2,2,3,4,2,(3,3,0,0,0,0))
        for mode in (0,1,2):
            validate(mode,mode,0,4,4,(0,0,0,0,0,0))
        for mode,echo,rays,row in ((0,0,4,(1,0,0,0,0,0)),(1,1,7,(3,0,2,1,0,0)),
                                   (1,1,7,(3,0,5,4,3,1)),(1,1,7,(3,0,5,1,2,0)),
                                   (2,2,3,(3,2,0,0,0,0)),(2,2,2,(3,3,1,0,0,0)),
                                   (2,2,0,(3,3,0,0,0,0)),(2,2,4,(4,4,0,0,0,0)),
                                   (0,1,4,(0,0,0,0,0,0)),(3,3,4,(0,0,0,0,0,0))):
            with self.assertRaises(ValueError):
                validate(mode,echo,3,4,rays,row)

    def test_missing_or_duplicate_anchor(self):
        for anchor in ("if (splitBytes == 112u)", "prefixValue = 0.0;", "if(valid && !terminated) GIInvalid(32);"):
            for broken in (BASE.replace(anchor,""),BASE+BASE):
                with patch.object(support.split_shader,"shader",return_value=broken):
                    with self.assertRaises(ValueError):
                        support.shader(support.RAY,RAY)


if __name__ == "__main__":
    unittest.main()
