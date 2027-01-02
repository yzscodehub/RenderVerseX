"""Compare CPU and both Vulkan visibility masks on Windows.

Needs MSVC, the Windows Debug vcpkg headers, MinGW g++, DXC, spirv-val and
a Vulkan 1.2 device. Exit 0 on agreement, 1 for mismatches, 2 for setup errors.
"""
from __future__ import annotations

import argparse
from collections import Counter
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

import cases

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
CPP = "Source/Runtime/Render/Private/Visibility/RenderVisibility.cpp"
SHADERS = "Source/Runtime/Render/Shaders/GPUDriven"
ENTRIES = {
    "GPUCulling.hlsl": ["CSFrustumCull", "CSCompactDraws", "CSFinalizeDrawGroups"],
    "GPUSceneCulling.hlsl": ["CSGPUSceneFrustumCull", "CSGPUSceneCompactDraws",
                             "CSGPUSceneFinalizeDrawGroups"],
}


def toolchain(deps: Path):
    vswhere = Path(os.environ["ProgramFiles(x86)"]) / "Microsoft Visual Studio/Installer/vswhere.exe"
    vs = subprocess.check_output([str(vswhere), "-latest", "-products", "*", "-requires",
                                  "Microsoft.VisualStudio.Component.VC.Tools.x86.x64",
                                  "-property", "installationPath"], text=True).strip()
    if not vs:
        raise RuntimeError("Install the Visual Studio x64 C++ tools")
    batch = Path(vs) / "VC/Auxiliary/Build/vcvars64.bat"
    cmd = f'call "{batch}" >nul && set'
    lines = subprocess.check_output(cmd, shell=True).decode("mbcs", errors="replace").splitlines()
    env = {k.upper(): v for k, v in (line.split("=", 1) for line in lines
                                     if "=" in line and not line.startswith("="))}
    env["PATH"] = str(deps / "bin") + ";" + env["PATH"]
    return env


def command(args, work, env):
    proc = subprocess.run(list(map(str, args)), cwd=work, env=env, timeout=150,
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if proc.returncode:
        print(proc.stdout.decode("utf8", errors="replace")[-3000:])
        raise RuntimeError(f"{Path(args[0]).name} failed ({proc.returncode})")
    return proc.stdout


def cpp_flags(root, deps, env):
    compiler = shutil.which("cl.exe", path=env["PATH"])
    if not compiler:
        raise RuntimeError("MSVC compiler unavailable")
    return [compiler, "/nologo", "/EHsc", "/utf-8", "/MD",
            "/std:c++20", "/O2", "/fp:precise", "/DRVX_PLATFORM_WINDOWS=1",
            "/DWIN32_LEAN_AND_MEAN", "/DNOMINMAX",
            "/I" + str(deps / "include"),
            *["/I" + str(root / "Source/Runtime" / module / "Include")
              for module in ("Render", "Core", "HAL", "RenderContracts", "RHI", "ShaderContracts")]]


def shaders(root, work, env):
    work.mkdir(parents=True, exist_ok=True)
    for filename, entries in ENTRIES.items():
        for entry in entries:
            for extension in ("dxil", "spv"):
                flags = ["-spirv", "-fspv-target-env=vulkan1.2", "-fvk-use-dx-layout"] if extension == "spv" else []
                output = work / f"{entry}.{extension}"
                command(["dxc", "-T", "cs_6_0", "-E", entry, "-O3", *flags,
                         root / SHADERS / filename, "-Fo", output], work, env)
                if extension == "spv":
                    command(["spirv-val", "--target-env", "vulkan1.2", output], work, env)


def check(source, deps):
    if os.name != "nt" or not os.environ.get("VULKAN_SDK"):
        raise RuntimeError("This probe requires Windows and VULKAN_SDK")
    env = toolchain(deps)
    with tempfile.TemporaryDirectory(prefix="rvx-frustum-") as directory:
        work = Path(directory)
        sdk = Path(os.environ["VULKAN_SDK"])
        command(["g++", "-std=c++20", "-O2", "-I" + str(sdk / "Include"),
                 HERE / "vk_probe.cpp", sdk / "Lib/vulkan-1.lib", "-o", work / "vk_probe.exe"],
                work, os.environ)
        command([*cpp_flags(source, deps, env), source / CPP, HERE / "cpu_probe.cpp",
                 "/Fecpu.exe"], work, env)
        shaders(source, work, env)
        binary = work / "cases.bin"
        groups = cases.write(binary)
        command([work / "cpu.exe", binary, work / "cpu.bin"], work, env)
        device = command([work / "vk_probe.exe", work / "CSFrustumCull.spv",
                          work / "CSGPUSceneFrustumCull.spv", binary, work / "gpu.bin"], work, env)
        masks = cases.count_errors(groups, work / "cpu.bin")
        masks.update(cases.count_errors(groups, work / "gpu.bin", gpu=True))
        summary = {lane: sum(entries.values(), Counter()) for lane, entries in masks.items()}
        failures = {lane: {name: g for name, g in data.items() if g.get("wrong")}
                    for lane, data in masks.items()}
        print(json.dumps({"device": device.decode().strip(), "summary": summary,
                          "failures": failures}, indent=2))
        return int(any(group.get("wrong") for group in summary.values()))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=ROOT)
    parser.add_argument("--deps", type=Path,
                        default=ROOT / "build/win_x64_debug/vcpkg_installed/x64-windows")
    args = parser.parse_args()
    try:
        sys.exit(check(args.root.resolve(), args.deps.resolve()))
    except (RuntimeError, OSError, ValueError, subprocess.SubprocessError) as error:
        print(error, file=sys.stderr)
        sys.exit(2)
