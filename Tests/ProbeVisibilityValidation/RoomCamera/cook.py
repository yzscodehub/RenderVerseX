"""Cook the isolated DX12 room diagnostic and its probe shaders."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
SHADERS = ROOT / "Source/Runtime/Render/Shaders"
COOKER = ROOT / "build/win_x64_release/Source/Programs/RVXCook/Release/RVXCook.exe"
RAY_SHADER = "RayTracing/RayTracedDiffuseGI.hlsl"
CATALOG = "Programs.rvxshadercatalog.json"
RAY_EXPORTS = ("ProbeRayGen", "ProbeMiss", "ProbeClosestHit")
COMPUTE_ENTRIES = (
    "PlanProbeSites",
    "ReduceProbeSites",
    "ResolveProbeSites",
    "CompactProbeSites",
    "ScatterProbeSites",
)


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def package_hashes(path):
    return {
        item.relative_to(path).as_posix(): digest(item)
        for item in sorted(path.rglob("*"))
        if item.is_file()
    }


def find_sdk_dxc(requested):
    if requested:
        dxc = requested.resolve(strict=True)
    else:
        # A paired DXIL validator is needed to sign the DX12 pipeline blobs.
        kit_base = Path(os.environ.get("ProgramFiles(x86)", "C:/Program Files (x86)"))
        kits = kit_base / "Windows Kits/10/bin"
        versions = [
            path for path in kits.glob("*/x64/dxc.exe")
            if re.fullmatch(r"\d+(\.\d+)+", path.parents[1].name)
            and path.with_name("dxcompiler.dll").is_file()
            and path.with_name("dxil.dll").is_file()
        ]
        if not versions:
            raise RuntimeError("Windows SDK x64 DXC with dxcompiler.dll and dxil.dll is required")
        dxc = max(versions, key=lambda path: tuple(map(int, path.parents[1].name.split("."))))

    if not all(path.is_file() for path in (dxc, dxc.with_name("dxcompiler.dll"), dxc.with_name("dxil.dll"))):
        raise RuntimeError(f"Local DXC payload is incomplete at {dxc.parent}")
    return dxc


def replace_one(source, original, replacement):
    if source.count(original) != 1:
        raise RuntimeError(f"Expected exactly one shader anchor {original!r}")
    return source.replace(original, replacement)


def make_room_shader(source):
    source = replace_one(
        source,
        "#define RVX_GI_POINT_BOUNCE_REFERENCE 0",
        "#define RVX_GI_POINT_BOUNCE_REFERENCE 2",
    )
    source = replace_one(
        source,
        '#include "DiffuseGIPoint.hlsli"',
        '#include "DiffuseGIPoint.hlsli"\n#include "RoomCameraLookup.hlsli"',
    )
    source = replace_one(
        source,
        "    const bool pointEnabled = GIPointHeader.x == GI_POINT_MAGIC;",
        """    const bool pointEnabled = GIPointHeader.x == GI_POINT_MAGIC;
    // Reject an incompatible host on every lane before reading any tail
    // fields. Only the first lane needs to report the error in the base ABI.
    uint applyProbe, fieldReady;
    if (!pointEnabled || !GIRoomCameraHeader(applyProbe, fieldReady))
    {
        if (all(pixel == 0))
        {
            GIInvalid(GI_POINT_INVALID);
            GIDiagnostics.InterlockedAdd(4u, 1u);
        }
        GIOutput[pixel] = float4(0, 0, 0, -1);
        return;
    }""",
    )
    source = replace_one(
        source,
        "    if (pointEnabled) sum += pointSamples.incoming;",
        """    // Independent analytic G1 control for the shadow-only plane. The GPU
    // probe field traces actual triangles and never sees this plane test.
    if (pointEnabled && GIDiagnostics.Load(252u) != 0u &&
        ((world.x / world.w < 1.07742) != (GIPointPositionRange.x < 1.07742)))
        pointSamples.incoming = 0.0;
    const float3 sumWithoutPointLight = sum;
    if (pointEnabled) sum += pointSamples.incoming;""",
    )
    # The original irradiance and sampling results pass through the G1
    # diagnostics. Only the optical output can replace the point-light term.
    return replace_one(
        source,
        "    irradiance*=RVXExposureProducerScale(GIExposure[0]);",
        """#if RVX_GI_POINT_BOUNCE_REFERENCE
    if (pointEnabled && valid)
    {
        const float3 auditResponse = GIReceiverResponse.Load(int3(pixel,0)).rgb;
        const float original = irradiance.x * auditResponse.x / RVX_DIFFUSE_GI_PI;
        float3 probeIncoming;
        if (GIRoomCameraLookup(pixel, world.xyz / world.w, n,
            GIReceiverResponse.Load(int3(pixel, 0)).rgb, pointSamples.incoming, valid, probeIncoming))
        {
            irradiance = (sumWithoutPointLight + probeIncoming) *
                (RVX_DIFFUSE_GI_PI / float(GIExtentSamplesSeed.z));
        }
        if (all(pixel >= RVX_ROOM_CAMERA_RECT_MIN) && all(pixel < RVX_ROOM_CAMERA_RECT_MAX))
        {
            const uint2 local = pixel - RVX_ROOM_CAMERA_RECT_MIN;
            const uint offset = 66320u + (local.y * 80u + local.x) * 16u;
            GIDiagnostics.Store4(offset, asuint(float4(original,
                irradiance.x * auditResponse.x / RVX_DIFFUSE_GI_PI,
                auditResponse.x, 0.0)));
        }
    }
#endif
    irradiance*=RVXExposureProducerScale(GIExposure[0]);""",
    )


def run_tool(args, log, timeout):
    argv = list(map(str, args))
    with log.open("xb") as stream:
        result = subprocess.run(
            argv, cwd=ROOT, stdout=stream, stderr=subprocess.STDOUT,
            check=False, timeout=timeout,
        )
    if result.returncode != 0:
        raise RuntimeError(f"{Path(argv[0]).name} exited {result.returncode}. See {log}.")
    return {
        "argv": argv,
        "cwd": str(ROOT),
        "exitCode": result.returncode,
        "log": log.name,
        "logSHA256": digest(log),
    }


def cook(label, requested_dxc, no_present_clamp, temporal=None):
    if os.name != "nt" or Path.cwd().resolve() != ROOT:
        raise RuntimeError("Run from the RenderVerseX repository root on Windows")
    if not re.fullmatch(r"[a-z0-9][a-z0-9-]{0,47}", label):
        raise ValueError("Expected one new build/G27 directory label")
    if not COOKER.is_file():
        raise RuntimeError(f"Missing configured Release cooker at {COOKER}")

    dxc = find_sdk_dxc(requested_dxc)
    lookup = HERE / "Lookup.hlsli"
    ray = HERE.parent / "ProbeVisibility.hlsl"
    compute = HERE.parent / "ResidentProbe.hlsl"
    inputs = {
        str(path): digest(path)
        for path in (
            Path(__file__).resolve(), lookup, ray, compute, COOKER, dxc,
            dxc.with_name("dxcompiler.dll"), dxc.with_name("dxil.dll"),
            *sorted(COOKER.parent.glob("*.dll")),
        )
    }
    if temporal:
        if no_present_clamp:
            raise ValueError("Temporal candidates must keep the ordinary presentation clamp")
        for filename in ("temporal.py", "RoomTemporal.hlsli"):
            inputs[str(HERE / filename)] = digest(HERE / filename)
    shader_inputs = package_hashes(SHADERS)

    work = ROOT / "build/G27" / label
    work.mkdir(parents=True, exist_ok=False)
    source = work / "source"
    artifacts = work / "shaders"
    dxil = work / "dxil"
    dxil.mkdir()
    shutil.copytree(SHADERS, source)
    patched = source / RAY_SHADER
    patched.write_text(make_room_shader(patched.read_text("utf-8-sig")), "utf-8", newline="\n")
    point = patched.parent / "DiffuseGIPoint.hlsli"
    point.write_text(replace_one(point.read_text("utf-8-sig"),
        "    if (blocker.hit != GI_MISS)", """    if (blocker.hit != GI_MISS ||
        (GIDiagnostics.Load(252u) != 0u &&
         ((position.x < 1.07742) != (GIPointPositionRange.x < 1.07742))))"""), "utf-8")
    composite = patched.parent / "DiffuseGIComposite.hlsl"
    composite.write_text(replace_one(composite.read_text("utf-8-sig"),
        "    Output[id.xy]=valid ?", """    uint bytes;
    Diagnostics.GetDimensions(bytes);
    if (bytes == 127760u && all(id.xy >= uint2(1824u,80u)) &&
        all(id.xy < uint2(1904u,128u)))
    {
        const uint2 local = id.xy - uint2(1824u,80u);
        Diagnostics.Store(66320u + (local.y * 80u + local.x)*16u + 12u, asuint(color.x));
    }
    Output[id.xy]=valid ?"""), "utf-8")
    with (patched.parent / "RoomCameraLookup.hlsli").open("xb") as output:
        output.write(lookup.read_bytes())

    if no_present_clamp:
        # Attribution control only. Hold the GI producer, receiver and
        # temporal history weights fixed. Change only presentation clipping.
        taa = source / "PostProcess/TAA.hlsl"
        taa.write_text(replace_one(taa.read_text("utf-8-sig"),
                                   "if (ResolvePolicy.z < 0.5)",
                                   "if (ResolvePolicy.z < 0.5 && ResolvePolicy.x > 0.5)"), "utf-8")
    if temporal:
        from temporal import patch
        patch(source, replace_one)
    commands = {}
    for source_file, profile, selector, entries in (
        (ray, "lib_6_3", "-exports", RAY_EXPORTS),
        (compute, "cs_6_0", "-E", COMPUTE_ENTRIES),
    ):
        for entry in entries:
            output = dxil / (entry + ".dxil")
            commands[entry] = run_tool(
                [dxc, "-T", profile, selector, entry, "-HV", "2021", "-Zpc", "-O3",
                 "-Fo", output, source_file],
                work / (entry + ".log"),
                timeout=120,
            )
            if not output.read_bytes().startswith(b"DXBC"):
                raise RuntimeError(f"DXC did not produce a DXIL library container at {output}")

    commands["cook"] = run_tool(
        [COOKER, "--source", source, "--output", artifacts,
         "--shader-catalog", source / CATALOG, "--shader-backend", "DX12", "--fail-on-errors"],
        work / "cook.log",
        timeout=480,
    )
    catalog = json.loads((source / CATALOG).read_text("utf-8-sig"))
    expected = sum("DX12" in item["backends"] for item in catalog["programs"])
    packed = {
        path.name: digest(path)
        for path in sorted((artifacts / "DX12").glob("*.rvxshader"))
    }
    if not expected or len(packed) != expected:
        raise RuntimeError(f"Expected {expected} DX12 cooked programs, got {len(packed)}")
    if package_hashes(SHADERS) != shader_inputs or any(digest(Path(path)) != value for path, value in inputs.items()):
        raise RuntimeError("Cook inputs changed during the run")

    with (work / "result.json").open("x", encoding="utf-8", newline="\n") as output:
        json.dump({
            "schema": "RVX.RoomCamera.Cook.v1",
            "inputs": inputs,
            "shaderInputs": shader_inputs,
            "noPresentClamp": no_present_clamp,
            "temporal": temporal,
            "variantSource": package_hashes(source),
            "commands": commands,
            "dxil": package_hashes(dxil),
            "files": packed,
            "artifactRoot": str(artifacts / "DX12"),
            "dxilRoot": str(dxil),
        }, output, indent=2)
        output.write("\n")
    print(f"Cooked {len(packed)} DX12 programs and {len(RAY_EXPORTS) + len(COMPUTE_ENTRIES)} probe entries")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("label", help="New output directory under build/G27")
    parser.add_argument("--dxc", type=Path, help="Override the local Windows SDK DXC executable")
    parser.add_argument("--no-present-clamp", action="store_true")
    parser.add_argument("--temporal", choices=["residual"])
    options = parser.parse_args()
    cook(options.label, options.dxc, options.no_present_clamp, options.temporal)
