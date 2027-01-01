"""Offline controls for prefix/continuation accounting. No native build or GPU."""
from pathlib import Path
import re
import unittest
from unittest.mock import patch

import build_split as host
import split_shader as split


SHADERS = host.ROOT/"Source/Runtime/Render/Shaders"
RAY = (SHADERS/split.RAY).read_text(encoding="utf-8-sig")
BASE = split.edge_shader.shader(split.RAY, RAY)
OUT = split.shader(split.RAY, RAY)


def path(segments, selected, enabled):
    """Scalar channel oracle: (kind, incident/emission, transmission/reflectance)."""
    prefix, tail, throughput = 0., 0., 1.
    bounces = 0
    for i,(kind,light,transport) in enumerate(segments[:32]):
        if kind == "invalid":
            raise ValueError("Invalid hit")
        if enabled and not bounces:
            prefix += throughput*light
        else:
            tail += throughput*light
        if kind == "miss":
            break
        if kind == "thin":
            throughput *= transport
            continue
        if bounces == 2 or throughput*transport == 0:
            break
        if not selected and not bounces and i < 31:
            break
        throughput *= transport
        bounces += 1
    else:
        raise ValueError("Exhausted path")
    return prefix, tail if selected else 0., i+1


def estimate(paths, selected, enabled, weights):
    prefix = suffix = contributors = rays = 0
    for i,segments in enumerate(paths):
        a,b,n = path(segments,i in selected,enabled)
        prefix += a*weights[i]
        suffix += b*weights[i]
        contributors += int(i not in selected and a*weights[i] > 0)
        rays += n
    return prefix/len(paths)+suffix/len(selected),contributors,rays


class PrefixTests(unittest.TestCase):
    def test_host_switch_echo_and_per_frame_accounting(self):
        units = {}
        for rel,*_ in host.edge.UNITS:
            p = host.ROOT/rel
            units[p.stem] = host.transform(p,p.read_text(encoding="utf-8-sig"))
        history,transport = units["DiffuseGIHistory"],units["DiffuseGI"]
        self.assertIn('std::getenv("RENDERVERSE_PREFIX_REUSE")',history)
        self.assertIn('if (!value || !std::strcmp(value,"0"))',history)
        self.assertIn('if (std::strcmp(value,"1") || !s_splitBudget)\n            std::abort();',history)
        for fragment in ("frame->CounterBytes() != 128u","zero[28] = frame->prefixEnabled;",
                         "zero[29] = 0xffffffffu;", "counts[28] != frame->prefixEnabled",
                         "counts[29] != frame->prefixEnabled",
                         "counts[30] != (frame->prefixEnabled && frame->envSamples < nominal ? directions : 0u)",
                         "counts[31] > counts[30]",'std::fopen("prefix.csv", "wx")',
                         "frame->sequence), counts[29], counts[30], counts[31])"):
            self.assertIn(fragment,transport)
        filenames = re.findall(r'std::fopen\("([^"]+\.csv)", "wx"\)',transport)
        self.assertEqual(filenames,["prefix.csv","env-rays.csv","edge.csv"])

    def test_only_divergent_budgets_activate_and_old_host_is_disabled(self):
        fragments = ("uint prefixMode = 2u;", "if (splitBytes == 112u)", "prefixMode = 0u;",
                     "else if (splitBytes == 128u)", "prefixMode = GIDiagnostics.Load(112);",
                     "if (prefixMode <= 1u)", "environmentBudget = GIDiagnostics.Load(88);",
                     "if (prefixMode > 1u", "GIInvalid(0x200000u);",
                     "if (splitBytes == 128u) GIDiagnostics.Store(116, prefixMode);",
                     "const bool reusePrefix = prefixMode == 1u && environmentBudget < GIExtentSamplesSeed.z;")
        offsets = [OUT.index(s) for s in fragments]
        self.assertEqual(offsets,sorted(offsets))
        self.assertEqual(re.findall(r"GIDiagnostics\.(\w+)\(112\b",OUT),["Load"])
        for op in ("TraceRay(", "GITrace(", "GIEvaluatePointLights(", "GITraceIncident(", "register("):
            self.assertEqual(OUT.count(op),BASE.count(op))
        self.assertIn("true, savedContinuations, false, prefixValue,",OUT)
        self.assertIn("GIOutput[pixel]=float4(irradiance, float(environmentSamples));",OUT)
        self.assertIn("GIPointOutput[pixel]=float4(pointIrradiance, float(localSamples));",OUT)
        taa = (SHADERS/split.TAA).read_text(encoding="utf-8-sig")
        self.assertEqual(split.shader(split.TAA,taa),split.edge_shader.shader(split.TAA,taa))

    def test_separate_weights_and_early_termination_order(self):
        body = OUT[OUT.index("float3 GITraceIncident("):OUT.index('[shader("raygeneration")]')]
        self.assertEqual(body.count("prefixValue = radiance;"),2)
        self.assertEqual(body.count("if (reusePrefix && diffuseBounces == 0u)"),2)
        self.assertIn("prefixValue = radiance;\n                radiance = 0.0;",body)
        self.assertIn("prefixValue = radiance;\n            radiance = 0.0;",body)
        self.assertLess(body.index("GIEnvironment.SampleLevel"),body.index("prefixValue = radiance;"))
        self.assertLess(body.index("++transmissionCount"),body.rindex("prefixValue = radiance;"))
        self.assertLess(body.rindex("prefixValue = radiance;"),body.index("GIEvaluatePointLights("))
        self.assertIn("if (!traceEnvironment && segment + 1u < 32u)",body)
        self.assertIn("if(valid && !terminated) GIInvalid(32);",body)
        self.assertIn("!RVX_IsDiffuseGIRadiance(prefixValue + radiance)",body)
        self.assertIn("prefixValue *= weight;",OUT)
        self.assertIn("irradiance += prefixSum * (RVX_DIFFUSE_GI_PI / max(1u, localSamples));",OUT)
        self.assertIn("sum*(RVX_DIFFUSE_GI_PI/max(1u,environmentSamples))",OUT)
        self.assertIn("WaveActiveSum(prefixContributors)",OUT)
        self.assertIn("(!traceEnvironment && any(prefixValue > 0.0))",OUT)
        gate = OUT.index("if(WaveIsFirstLane())",OUT.index("WaveActiveSum(prefixContributors)"))
        writes = OUT[gate:OUT.index("#endif",gate)]
        self.assertIn("if (reusePrefix)",writes)
        self.assertIn("InterlockedAdd(120, initialTotal);",writes)
        self.assertIn("InterlockedAdd(124, contributorTotal);",writes)

    def test_sky_thin_emitter_zero_flux_and_two_surface_suffix(self):
        paths = [[("miss",8,0)], [("thin",2,.5),("miss",4,0)],
                 [("diffuse",6,0)], [("thin",1,.5),("diffuse",2,.5),("diffuse",4,.5),("miss",8,0)]]
        self.assertEqual(path(paths[3],True,True),(2.,2.,4))
        self.assertEqual(path(paths[3],False,True),(2.,0.,2))
        self.assertEqual(path([("thin",0,0),("miss",100,0)],True,True),(0.,0.,2))
        for selected in ({3},{0,3},{1},{0,2}):
            result,n,rays = estimate(paths,selected,True,[1]*4)
            control,zero,prior = estimate(paths,selected,False,[1]*4)
            self.assertEqual(rays,prior)
            self.assertEqual((n,zero),(4-len(selected),0))
            self.assertEqual(result,5.+(2./len(selected) if 3 in selected else 0))
            self.assertEqual(control,sum([8,4,6,4][i] for i in selected)/len(selected))
        self.assertEqual(estimate(paths,{3},True,[.5,0,1,2]),(7.5,2,8))

    def test_no_silent_budget_or_invalid_hit_escape(self):
        for enabled in (False,True):
            for selected in (False,True):
                for last in (("thin",1,.5),("diffuse",1,.5),("invalid",0,0)):
                    with self.assertRaises(ValueError):
                        path([("thin",0,1)]*31+[last],selected,enabled)
                self.assertEqual(path([("thin",0,1)]*31+[("miss",1,0)],selected,enabled)[2],32)

    def test_anchor_drift_fails_closed(self):
        for anchor in ("float3 radiance=0, throughput=1;", "GIEnvironmentSampler,direction,0",
                       "if (pointLightsEnabled && diffuseBounces == 0u", "if (pointEnabled) sum +="):
            for broken in (BASE.replace(anchor,""),BASE+BASE):
                with patch.object(split.edge_shader,"shader",return_value=broken):
                    with self.assertRaises(ValueError):
                        split.shader(split.RAY,RAY)


if __name__ == "__main__":
    unittest.main()
