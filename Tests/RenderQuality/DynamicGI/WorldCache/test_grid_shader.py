"""CPU controls for G5. Shader compilation and GPU qualification are separate."""
import math
from pathlib import Path
import re
import unittest

import grid_shader

RAY = Path(__file__).resolve().parents[4]/"Source/Runtime/Render/Shaders/RayTracing/RayTracedDiffuseGI.hlsl"
SOURCE = RAY.read_text(encoding="utf8")
GRID = grid_shader.GRID.read_text(encoding="utf8")
PATCHED = grid_shader.shader(SOURCE)


def mix(value):
    value = (value ^ (value >> 16)) * 0x7feb352d & 0xffffffff
    value = (value ^ (value >> 15)) * 0x846ca68b & 0xffffffff
    return value ^ (value >> 16)


def key(position, normal):
    if not all(-16 <= x < 16 for x in position):
        return 0
    x, y, z = [math.floor(x*8)+128 for x in position]
    u, v, w = [x/sum(map(abs, normal)) for x in normal]
    if w < 0:
        u, v = math.copysign(1-abs(v), u), math.copysign(1-abs(u), v)
    return x | y << 8 | z << 16 | round((u+1)*7.5) << 24 | round((v+1)*7.5) << 28


def slot_constant(name):
    return int(re.search(r"static const uint G5_"+name+r" = (\d+)u;", GRID)[1])


class GridShaderTests(unittest.TestCase):
    def test_unchanged_bindings_and_required_trace_order(self):
        for pattern in (r"register\(\w+\)", r'#include "[^"]+"', r'\[shader\("\w+"\)\]'):
            self.assertEqual(re.findall(pattern, SOURCE), re.findall(pattern, PATCHED))
        anchor = "float3 GITraceIncident("
        body = PATCHED[PATCHED.index(anchor):PATCHED.index('[shader("raygeneration")]')]
        order = [body.index(x) for x in ("GITrace(position,direction)", "radiance+=throughput*hit.emission;",
                 "if(hit.hit==GI_TRANSMISSION)", "pointLightSamples.incident += throughput * GIEvaluatePointLights(",
                 "if(diffuseBounces>=2u)", "throughput*=hit.transport;\n#if RVX_GI_SEPARATE_POINT",
                 "grid.mode != 0u && pointLightsEnabled && diffuseBounces == 0u", "G5Probe(",
                 "radiance += throughput * cached", "tail.weight = 1.0", "valid=valid && terminated", "G5Finish(")]
        self.assertEqual(order, sorted(order))
        self.assertNotIn("RVXExposureProducerScale", body)
        self.assertIn("false, pointLightSamples,", PATCHED)
        self.assertIn("if (grid.mode != 0u) G5Report(grid);", PATCHED)
        self.assertEqual(PATCHED.count("GITraceIncident("), 4)

    def test_missing_ambiguous_and_repeated_edits_fail(self):
        for anchor in ("    float3 pointSum=0;", "        radiance+=throughput*hit.emission;",
                       "        pointLightSamples.incident = 0;", "    uint reflectedRays=WaveActiveSum(reflectionRays);"):
            for changed in (SOURCE.replace(anchor, ""), SOURCE+"\n"+anchor):
                with self.assertRaises(ValueError):
                    grid_shader.shader(changed)
        with self.assertRaises(ValueError):
            grid_shader.shader(PATCHED)

    def test_header_and_stats_contract(self):
        for fragment in ("bytes < 256u", "header.x != 0x35585256u", "header.w == 0u",
                         "grid.mode > 2u", "grid.previous > 1u", "frames.x != GIPointLightHeader.y",
                         "frames.x == 0u", "frames.y != 0u", "frames.y >= frames.x", "frames.x - frames.y > 8u",
                         "grid.mode != 2u || frames.y == 0u", "grid.mode == 0u ? 256u : 256u + 2u * G5_BYTES",
                         "Store4(128u, uint4(0x35494853u, grid.mode, grid.previous, frames.x))"):
            self.assertIn(fragment, GRID)
        report = GRID[GRID.index("void G5Report"):]
        self.assertEqual([int(x) for x in re.findall(r"InterlockedAdd\((\d+)u", report)], list(range(96, 128, 4)))
        self.assertEqual(report.count("WaveActiveSum"), 2)
        self.assertIn("WaveIsFirstLane()", report)
        self.assertIn("grid.eligible, grid.probes, grid.hits, grid.stored", report)
        self.assertIn("grid.collisions, grid.rejected, grid.invalid, grid.overflow", report)

    def test_key_boundaries_and_collisions(self):
        n = (0, 0, 1)
        self.assertEqual(key((16, 0, 0), n), 0)
        self.assertEqual(key((-16.001, 0, 0), n), 0)
        self.assertEqual(key((-16, -16, -16), n), 0x88000000)
        self.assertEqual(key((15.999999,)*3, n), 0x88ffffff)
        self.assertEqual(key((-16,)*3, (-.001, -.001, -1)), 0)
        self.assertNotEqual(key((0,)*3, n), key((0,)*3, (0, 0, -1)))
        self.assertEqual(len({key((i/8, 0, 0), n) for i in range(-128,128)}), 256)
        cells = {}
        for i in range(4096):
            k = key(((i % 256)/8-16, (i//256)/8, 0), n)
            bucket = mix(k) & 262143
            if bucket in cells:
                self.assertNotEqual(cells[bucket], k)
                break
            cells[bucket] = k
        else:
            self.fail("Missing forced collision")
        self.assertIn("InterlockedCompareExchange(address, 0u, tail.key, prior)", GRID)
        self.assertIn("prior != 0u && prior != tail.key", GRID)
        self.assertIn("GIDiagnostics.Load(address) != key", GRID)

    def test_bounded_reservation_and_poison(self):
        limit, maximum = slot_constant("LIMIT"), slot_constant("MAX")
        self.assertLess(limit*maximum, 2**32)
        self.assertIn("if (prior >= G5_LIMIT)", GRID)
        self.assertIn("any(tail.incoming > float(G5_MAX) / G5_SCALE)", GRID)
        self.assertEqual(GRID.count("InterlockedOr(address + 4u, G5_BAD)"), 2)
        self.assertLess(GRID.index("if ((count & G5_BAD)"), GRID.index("uint3 sums"))
        self.assertLess(GRID.index("grid.previous == 0u || grid.refresh"), GRID.index("GIDiagnostics.Load(address)"))
        self.assertLess(GRID.index("if (count < 4u)"), GRID.index("float3(sums) /"))
        self.assertEqual(256 + 2*262144*20, 10486016)

    def test_refresh_is_not_a_fixed_sequence_quadrant(self):
        line = next(line for line in PATCHED.splitlines() if "grid.refresh =" in line)
        self.assertNotIn("sequenceIndex", line)
        self.assertIn("grid.salt ^ seed ^ GIHash(sampleIndex ^ 0x7591bcb5u)", line)
        for lane in range(4):
            samples = [mix(mix(1 ^ mix(frame ^ 0x9d734921)) ^ mix(pixel) ^ mix(lane ^ 0x7591bcb5)) & 3
                       for frame in range(1, 17) for pixel in range(256)]
            self.assertTrue(.21 < samples.count(0)/len(samples) < .29)

    def test_unweighted_tail_preserves_zero_channels_and_excludes_point(self):
        # With two zero prefix channels dividing output could not recover the tail.
        prefix = (0., .25, 0.)
        emission = (2., 4., 8.)
        transmission = (.75, .5, .25)
        second = (.5, .5, .5)
        sky = (4., 4., 4.)
        tail = tuple(t*(e+d*s) for t,e,d,s in zip(transmission, emission, second, sky))
        self.assertEqual(tail, (3., 3., 2.5))
        self.assertEqual(tuple(1+p*r for p,r in zip(prefix, tail)), (1., 1.75, 1.))
        self.assertIn("tail.incoming += tail.weight * hit.emission", PATCHED)
        self.assertEqual(PATCHED.count("tail.weight *= hit.transport"), 2)
        self.assertIn("tail.incoming += tail.weight * environment * GIEnvironmentAndBias.x", PATCHED)
        self.assertNotIn("/ throughput", PATCHED)


if __name__ == "__main__":
    unittest.main()
