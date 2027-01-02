"""Isolated screen-space reuse test. The production shader package is never replaced."""
import argparse
from collections import Counter
import json
from pathlib import Path
import re
import shutil
import struct
import subprocess

import numpy as np

from room import HEADER, ROOT, TREE, SEEDS, capture, check, sha, stage, write

HOME = ROOT/"build/G3"
HERE = Path(__file__).resolve().parent
SOURCE = ROOT/"Source/Runtime/Render/Shaders"
COOK = TREE/"Source/Programs/RVXCook/Release/RVXCook.exe"


def patch(path, anchor, replacement):
    data = path.read_text(encoding="utf-8")
    check(data.count(anchor) == 1, "Shader source changed at "+anchor)
    path.write_text(data.replace(anchor, replacement), encoding="utf-8")


def sections(path):
    data = path.read_bytes()
    check(data[:8] == b"RVXSHD2\0" and len(data) >= 200, "Unexpected shader archive")
    result = []
    for offset in (72, 88, 104, 120):
        start, size = struct.unpack_from("<QQ", data, offset)
        check(start >= 200 and start+size <= len(data), "Invalid shader section")
        result.append(data[start:start+size])
    check(result[2][:4] == b"\x03\x02\x23\x07", "Invalid SPIR-V header")
    return result


def shader_delta(root):
    dense = root/"dense/Shaders/Vulkan"
    probe = root/"probe/Shaders/Vulkan"
    names = {p.name for p in dense.glob("*.rvxshader")}
    check(names and names == {p.name for p in probe.glob("*.rvxshader")}, "Shader set changed")
    changed = {}
    for name in sorted(names):
        a, b = sections(dense/name), sections(probe/name)
        check(a[:2] == b[:2] and a[3] == b[3], "Shader identity, permutation or reflection changed")
        if a[2] != b[2]:
            size, = struct.unpack_from("<I", a[0])
            changed[name] = a[0][4:4+size].decode("utf-8")
    check(Counter(changed.values()) == {"RayTracing/RayTracedDiffuseGI.hlsl":4,
                                        "RayTracing/DiffuseGISpatial.hlsl":1}, "Unexpected program changes")
    return changed


def cook(root, spacing):
    root.mkdir(parents=True)
    base = root/"source"
    shutil.copytree(SOURCE, base)
    rt = base/"RayTracing"
    ray = rt/"RayTracedDiffuseGI.hlsl"
    shader = rt/"DiffuseGISpatial.hlsl"
    shutil.copyfile(HERE/"ScreenProbe.hlsli", rt/"ScreenProbe.hlsli")
    patch(ray, '[shader("raygeneration")]', f'#define RVX_PROBE_SPACING {spacing}\n#include "ScreenProbe.hlsli"\n[shader("raygeneration")]')
    # Raw output is deliberately not offered by this lab. Alpha 2..26
    # indicates the relative pixel of the guaranteed traced cell anchor.
    anchor = "    const float4 diffuseGuide = GIDiffuseEnvironmentGuide(n);"
    patch(ray, "#if RVX_GI_ENVIRONMENT_MIS\n"+anchor, """    uint2 anchor;
    if (valid && CanGatherScreenProbe(pixel, world.xyz / world.w, n, anchor))
    {
        const int2 code = int2(anchor) - int2(pixel) + 2;
        GIOutput[pixel] = float4(0, 0, 0, 2 + code.x + 5 * code.y);
        return;
    }
#if RVX_GI_ENVIRONMENT_MIS
"""+anchor)
    patch(shader, "    float3 normal=DecodeNormal", """    if (ExtentAndStep.z == 1 && center.a > 1.5)
    {
        const uint code = uint(center.a) - 2u;
        const int2 delta = int2(code % 5u, code / 5u) - 2;
        center = Irradiance.Load(int3(int2(id.xy) + delta, 0));
    }
    float3 normal=DecodeNormal""")
    patch(shader, "if(value.a<0.5) continue;", """if (x == 0 && y == 0)
            value = center;
        if(value.a<0.5 || value.a>1.5) continue;""")
    patch(shader, "float4(sum/max(total,1e-8),center.a)",
          "float4(total > 1.e-8 ? sum/total : center.rgb, center.a)")
    args = [COOK, "--source", base, "--output", root/"cooked", "--shader-catalog",
            base/"Programs.rvxshadercatalog.json", "--shader-backend", "Vulkan", "--fail-on-errors"]
    with (root/"cook.log").open("xb") as stream:
        subprocess.run(args, cwd=root, stdout=stream, stderr=subprocess.STDOUT, check=True, timeout=600)
    pins = {k:stage(root/k, shaders) for k, shaders in
            (("dense", None), ("probe", root/"cooked"))}
    dense, probe = pins["dense"], pins["probe"]
    check(all(probe.get(p) == h for p,h in dense.items() if not p.startswith("Shaders/")), "Host mismatch")
    changed = shader_delta(root)
    write(root/"inputs.json", dict(spacing=spacing, binaries=pins, changes=changed, sources={
          str(path.relative_to(ROOT)):sha(path) for path in
          (COOK, ray, shader, HERE/"ScreenProbe.hlsli", HERE/"room.py", HERE/"probes.py")}))
    print("Changed programs", changed, flush=True)


def verify(root, pins):
    for host, files in pins["binaries"].items():
        for key, value in files.items():
            check(sha(root/host/key) == value, "Changed probe input "+key)
    for path, value in pins["sources"].items():
        check(sha(ROOT/path) == value, "Drifted source: "+path)


def compare(root):
    pins = json.loads((root/"inputs.json").read_bytes())
    verify(root, pins)
    check(shader_delta(root) == pins["changes"], "Shader delta drift")
    controls = None
    results = []
    for view in ("spatial", "history"):
        for lights in (None, "both"):
            stack = {key:[] for key in ("dense", "probe")}
            records = []
            channel_errors = []
            for i, seed in enumerate(SEEDS):
                pair = {}
                for label in (("probe", "dense") if i % 2 else ("dense", "probe")):
                    folder = root/f"{label}-{seed}-{view}-{lights or 'env'}"
                    luma, actual, record = capture(root/label, folder, seed, view, lights)
                    if controls is None:
                        controls = actual
                    check(controls == actual, "Camera or exposure drift")
                    stack[label].append(luma)
                    pair[label] = record
                check(0 < pair["probe"]["rays"] < pair["dense"]["rays"], "No reduction in traced rays")
                images = [np.fromfile(root/f"{key}-{seed}-{view}-{lights or 'env'}"/"frame.ppm",
                                     dtype=np.uint8, offset=len(HEADER)).reshape(-1, 3) for key in ("dense","probe")]
                channel_errors.append(np.abs(images[1].astype(np.int16)-images[0]).mean(axis=0))
                records.append(pair)
            a, b = (np.stack(stack[label]) for label in ("dense", "probe"))
            diff = abs(a.mean(axis=0) - b.mean(axis=0))
            result = dict(view=view, lights=lights, records=records,
                          meanChannelMAE=np.mean(channel_errors, axis=0).tolist(),
                          rayRatio=sum(p["probe"]["rays"] for p in records)/sum(p["dense"]["rays"] for p in records),
                          mean=[float(x.mean(dtype=np.float64)) for x in (a, b)],
                          seedSpread=[float(x.std(axis=0, ddof=1).mean(dtype=np.float64)) for x in (a, b)],
                          fourSeedMeanMAE=float(diff.mean()), fourSeedMeanP95=float(np.percentile(diff, 95)))
            print({k:v for k,v in result.items() if k != "records"}, flush=True)
            results.append(result)
    verify(root, pins)
    write(root/"result.json", dict(schema="RVX.G3.Probe.v1", inputs=sha(root/"inputs.json"),
          controls=controls, results=results))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=("cook", "compare"))
    parser.add_argument("tag")
    parser.add_argument("--spacing", type=int, choices=(2,4), default=2)
    options = parser.parse_args()
    check(HOME.resolve() == HOME and re.fullmatch(r"[a-z][a-z0-9-]{0,32}", options.tag), "Bad local tag")
    if options.mode == "cook":
        cook(HOME/options.tag, options.spacing)
    else:
        compare(HOME/options.tag)
