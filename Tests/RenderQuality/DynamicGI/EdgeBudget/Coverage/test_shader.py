"""Offline coverage identity controls. No external compiler or graphics API."""
from pathlib import Path
import re
import unittest
from unittest.mock import patch

import paired_shader as paired

SHADERS = Path(__file__).resolve().parents[5]/"Source/Runtime/Render/Shaders"
RAY = (SHADERS/paired.RAY).read_text(encoding="utf-8-sig")
TAA = (SHADERS/paired.TAA).read_text(encoding="utf-8-sig")
PARENT = paired.edge_shader.shader(paired.RAY, RAY, alternate_tiles=True)
OUT = paired.shader(paired.RAY, RAY)
U32 = (1 << 32)-1


def gi_hash(value):
    value &= U32
    value = (value ^ (value >> 16))*0x7feb352d & U32
    value = (value ^ (value >> 15))*0x846ca68b & U32
    return value ^ (value >> 16)


def signature(pixels):
    total = xor = 0
    for p in pixels:
        total = (total+gi_hash(p+0x9e3779b9)) & U32
        xor ^= gi_hash(p+0x85ebca6b)
    return len(pixels), total, xor


def merge(a, b):
    return a[0]+b[0], (a[1]+b[1]) & U32, a[2]^b[2]


def coverage(n, policy, phase):
    pixels = [y*37+x for y in range(23) for x in range(37) if (x+2*y) % 5 and n == 1]
    selected = [p for p in pixels if not policy or
                not (((p % 37 >> 3) ^ (p // 37 >> 3) ^ phase ^ (phase >> 3)) & 1)]
    return signature(pixels), signature(selected)


class PairedTests(unittest.TestCase):
    def test_one_library_and_unchanged_resolve(self):
        self.assertEqual(OUT, paired.shader(paired.RAY, RAY, alternate_tiles=False))
        for alternate in (True, False):
            self.assertEqual(paired.shader(paired.TAA,TAA,alternate_tiles=alternate),
                             paired.edge_shader.shader(paired.TAA,TAA,alternate_tiles=True))
        for pattern in (r"register\([^)]+\)", r'#include "[^"]+"', r'\[shader\("\w+"\)\]'):
            self.assertEqual(re.findall(pattern, RAY), re.findall(pattern, OUT))
        self.assertNotIn("0x45444731u", OUT)
        self.assertIn("GIDiagnostics.Store(84, 0x45444732u);", OUT)

    def test_only_valid_length_reads_policy_and_errors_stop_before_stores(self):
        start = OUT.index("void DiffuseGIRayGen()")
        positions = [OUT.index(anchor,start) for anchor in (
            "GIDiagnostics.GetDimensions(coverageBytes)", "uint coveragePolicy = 2u;",
            "[branch] if (coverageBytes == 112u)", "coveragePolicy = GIDiagnostics.Load(108);",
            "if (coveragePolicy > 1u)", "GIInvalid(0x200000u);",
            "if (coverageBytes >= 8u) GIDiagnostics.InterlockedAdd(4, 1u);",
            "GIOutput[pixel] = float4(0, 0, 0, -1);", "GIDiagnostics.Store(80, GIExtentSamplesSeed.z);",
            "GIReceiverResponse.Load(int3(pixel,0))")]
        self.assertEqual(positions, sorted(positions))
        self.assertIn("return;", OUT[positions[-3]:positions[-2]])
        self.assertLess(OUT.index("if (diagnosticBytes < 24u) return false;"),
                        OUT.index("GIDiagnostics.InterlockedOr(16,category)"))
        self.assertEqual(re.findall(r"GIDiagnostics\.(\w+)\(108\b", OUT), ["Load"])

    def test_full_classification_then_runtime_selection(self):
        self.assertIn("""    [branch] if (localSamples == 1u && valid)
        edgeEligible = EdgeReceiverBoundary(pixel, world.w, n);
    const bool edgeSelected = edgeEligible && (coveragePolicy == 0u || refreshEdge);
    if (edgeSelected) localSamples = 2u;""", OUT)
        self.assertEqual(OUT.count("EdgeReceiverBoundary(pixel, world.w, n)"), 1)
        self.assertIn("GIHash(linearPixel + 0x9e3779b9u)", OUT)
        self.assertIn("GIHash(linearPixel + 0x85ebca6bu)", OUT)
        self.assertIn("pixel.x + pixel.y * GIExtentSamplesSeed.x", OUT)
        self.assertIn("((tilePair ^ phaseClock ^ (phaseClock >> 3u)) & 1u) == 0u", OUT)
        self.assertIn("const uint sequenceIndex = block * 4u + lane;", OUT)

    def test_wave_stats_offsets_and_single_lane_writes(self):
        first = OUT.index("const uint initialTotal = WaveActiveSum")
        gate = OUT.index("if(WaveIsFirstLane())",first)
        end = OUT.index("#endif",gate)
        self.assertEqual(OUT[first:gate].count("WaveActiveBitXor("), 2)
        self.assertEqual(OUT[first:gate].count("WaveActiveSum("), 5)
        fields = {72:"initialTotal",76:"edgeTotal",88:"eligibleTotal",92:"eligibleSum",
                  96:"selectedSum",100:"eligibleXor",104:"selectedXor"}
        for byte, field in fields.items():
            op = "Xor" if byte >= 100 else "Add"
            statement = f"GIDiagnostics.Interlocked{op}({byte}, {field});"
            self.assertIn(statement,OUT[gate:end])
            self.assertEqual(OUT.count(statement),1)

    def test_repeated_phase_partition_and_equal_count_wrong_set(self):
        self.assertEqual(gi_hash(1),0x688990c0)
        self.assertEqual(gi_hash(U32+1),0)
        for phase in range(16):
            full,selected = coverage(1,0,phase)
            self.assertEqual(full,selected)
            a,b = coverage(1,1,phase)
            c,d = coverage(1,1,phase+8)
            self.assertEqual(a,c)
            self.assertEqual(a,full)
            self.assertEqual(merge(b,d),full)
            for policy in (0,1):
                self.assertEqual(coverage(4,policy,phase),((0,0,0),(0,0,0)))
        self.assertNotEqual(signature([0,7,19])[1:],signature([0,8,19])[1:])
        self.assertEqual(merge((3,U32,17),(4,3,17)),(7,2,0))

    def test_missing_or_duplicated_parent_anchor(self):
        for anchor in ("bool GIInvalid(uint category)", "GIDiagnostics.Store(84, 0x45444731u);",
                       "localSamples == 1u && valid && refreshEdge", "GIDiagnostics.InterlockedAdd(76, edgeTotal);"):
            for broken in (PARENT.replace(anchor,""),PARENT+PARENT):
                with patch.object(paired.edge_shader,"shader",return_value=broken):
                    with self.assertRaises(ValueError):
                        paired.shader(paired.RAY,RAY)
        with self.assertRaises(ValueError):
            paired.shader(paired.RAY,OUT)


if __name__ == "__main__":
    unittest.main()
