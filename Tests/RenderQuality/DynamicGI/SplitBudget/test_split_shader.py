"""Offline split-transport controls. No shader compiler or device required."""
from itertools import product
from pathlib import Path
import re
import unittest
from unittest.mock import patch

import split_shader as split

SHADERS = Path(__file__).resolve().parents[4]/"Source/Runtime/Render/Shaders"
RAY = (SHADERS/split.RAY).read_text(encoding="utf-8-sig")
TAA = (SHADERS/split.TAA).read_text(encoding="utf-8-sig")
PARENT = split.edge_shader.shader(split.RAY, RAY)
OUT = split.shader(split.RAY, RAY)


def prefix(n, edge, scramble):
    if n == 4:
        return list(range(4))
    return [(i*(1+2*((scramble >> 2) & 1))+(scramble & 3)) & 3 for i in range(1+edge)]


def dispatch(ne, np, edge, scramble, length=112):
    if length != 112 or ne not in (1,4) or np not in (1,4) or ne > np:
        raise ValueError("Invalid split budget")
    points = prefix(np,edge,scramble)
    first = scramble & 3
    second = (first+1+2*((scramble >> 2) & 1)) & 3
    env = [i for i in points if ne == np or i == first or (edge and i == second)]
    return points, env


class SplitShaderTests(unittest.TestCase):
    def test_parent_contract_and_bindings(self):
        self.assertEqual(split.shader(split.TAA,TAA),split.edge_shader.shader(split.TAA,TAA))
        for pattern in (r"register\([^)]+\)", r'#include "[^"]+"', r'\[shader\("\w+"\)\]'):
            self.assertEqual(re.findall(pattern, RAY), re.findall(pattern, OUT))
        start = PARENT.index("const uint block =")
        stop = PARENT.index("block * 4u + lane;")+len("block * 4u + lane;")
        self.assertIn(PARENT[start:stop],OUT)
        self.assertIn("environmentBudget == GIExtentSamplesSeed.z ||",OUT)
        self.assertIn("if (localSamples == 1u) localSamples = environmentSamples;",OUT)
        self.assertIn("true, savedContinuations,",OUT)
        self.assertIn("GIValidatePointLights()",OUT)

    def test_every_scramble_preserves_point_order_and_environment_subset(self):
        for (ne,np), edge, scramble in product(((1,1),(1,4),(4,4)),(False,True),range(8)):
            points,env = dispatch(ne,np,edge,scramble)
            self.assertEqual(points,prefix(np,edge,scramble))
            self.assertEqual(sorted(env),sorted(prefix(ne,edge,scramble)))
            self.assertEqual(len(set(env)),len(env))
            self.assertEqual(len(points),np+int(edge and np == 1))
            self.assertEqual(len(env),ne+int(edge and ne == 1))
            if ne == np:
                self.assertEqual(env,points)
            else:
                self.assertEqual(points,[0,1,2,3])
                self.assertEqual(len(points)-len(env),3-edge)

    def test_trace_then_conditional_environment_only(self):
        body = OUT[OUT.index("float3 GITraceIncident("):OUT.index('[shader("raygeneration")]')]
        ordered = [body.index(s) for s in ("GIPayload hit=GITrace(", "if(hit.valid==0)", "if(hit.hit==GI_MISS)",
                   "radiance+=throughput*hit.emission", "if(hit.hit==GI_TRANSMISSION)", "++transmissionCount;",
                   "if (pointLightsEnabled && diffuseBounces == 0u && any(throughput * hit.transport > 0.0))",
                   "pointLightSamples.incident += throughput * GIEvaluatePointLights(",
                   "if (!traceEnvironment && segment + 1u < 32u)", "++savedContinuations;",
                   "if(diffuseBounces>=2u)", "if(valid && !terminated) GIInvalid(32);",
                   "valid=valid && terminated && RVX_IsDiffuseGIRadiance(radiance);")]
        self.assertEqual(ordered,sorted(ordered))
        self.assertIn("if (!valid) break;",body[ordered[7]:ordered[8]])
        self.assertIn("terminated = true;",body[ordered[9]:ordered[10]])
        self.assertEqual(OUT.count("++savedContinuations;"),1)
        self.assertEqual(OUT.count("traceEnvironment, savedContinuations,"),2)
        for value,weight in (("radiance"," * weight"),("incidentSample","")):
            self.assertIn(f"if (traceEnvironment)\n#endif\n            sum += {value}{weight};",OUT)
            self.assertIn(f"pointSum += pointLightSamples.incident{weight};",OUT)
        self.assertIn("RVX_DIFFUSE_GI_PI/max(1u,environmentSamples)",OUT)
        self.assertIn("RVX_DIFFUSE_GI_PI / max(1u, localSamples)",OUT)
        self.assertIn("GIOutput[pixel]=float4(irradiance, float(environmentSamples));",OUT)
        self.assertIn("GIPointOutput[pixel]=float4(pointIrradiance, float(localSamples));",OUT)

    def test_invalid_length_or_budget_rejected_before_dispatch(self):
        for n,m,length in ((4,1,112),(0,4,112),(2,4,112),(1,2,112),(4,8,112),
                           (1,1,0),(1,1,88),(1,1,111),(1,4,116)):
            with self.assertRaises(ValueError):
                dispatch(n,m,False,0,length)
        parts = ("uint environmentBudget = 0u;", "if (splitBytes == 112u)", "GIDiagnostics.Load(88)",
                 "environmentBudget != 1u && environmentBudget != 4u",
                 "GIExtentSamplesSeed.z != 1u && GIExtentSamplesSeed.z != 4u",
                 "environmentBudget > GIExtentSamplesSeed.z", "GIInvalid(0x200000u)",
                 "if (splitBytes >= 8u)", "GIDiagnostics.Store(80, GIExtentSamplesSeed.z)",
                 "GIDiagnostics.Store(84, 0x45444733u)", "GIDiagnostics.Store(92, environmentBudget)",
                 "GIReceiverResponse.Load(int3(pixel,0))")
        offsets = [OUT.index(fragment) for fragment in parts]
        self.assertEqual(offsets,sorted(offsets))
        self.assertIn("return;",OUT[offsets[7]:offsets[8]])
        self.assertIn("if (diagnosticBytes < 24u) return false;",OUT)
        self.assertEqual(re.findall(r"GIDiagnostics\.(\w+)\(88\b",OUT),["Load"])

    def test_wave_stats_and_unchanged_nominal_point_loop(self):
        start = OUT.index("const uint initialTotal = WaveActiveSum")
        gate = OUT.index("if(WaveIsFirstLane())",start)
        end = OUT.index("#endif",gate)
        self.assertEqual(OUT[start:gate].count("WaveActiveSum("),5)
        for offset,value in ((72,"initialTotal"),(76,"edgeTotal"),(96,"environmentTotal"),
                             (100,"environmentEdgeTotal"),(104,"initialTotal - environmentTotal"),(108,"savedTotal")):
            self.assertIn(f"GIDiagnostics.InterlockedAdd({offset}, {value});",OUT[gate:end])
        self.assertIn("environmentDirections += traceEnvironment ? 1u : 0u;",OUT)
        self.assertIn("sampleIndex<localSamples",OUT)

    def test_shader_drift(self):
        for anchor in ("GIDiagnostics.Store(84, 0x45444731u);","sum += radiance * weight;",
                       "block * 4u + lane;","GITraceIncident(origin,direction,index,seed,"):
            for broken in (PARENT.replace(anchor,""),PARENT+PARENT):
                with patch.object(split.edge_shader,"shader",return_value=broken):
                    with self.assertRaises(ValueError):
                        split.shader(split.RAY,RAY)
        with self.assertRaises(ValueError):
            split.shader(split.RAY,OUT)


if __name__ == "__main__":
    unittest.main()
