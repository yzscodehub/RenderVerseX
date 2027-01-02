"""Build the isolated RoomCamera qualification host using Release target inputs."""

from __future__ import annotations

import argparse
import ctypes
from ctypes import wintypes
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile
import xml.etree.ElementTree as ET

from instrument import transform


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
TREE = ROOT / "build/win_x64_release"
SAMPLES = TREE / "Samples/RenderVerseSamples"
STOCK = SAMPLES / "Release/RenderVerseSamplesCooked.exe"
LINK_TARGET = "RenderVerseSamplesCooked"

# Each tuple binds a replacement to its original MSBuild target and symbol.
REPLACEMENTS = (
    ("Source/Runtime/Render/Private/RayTracing/ResidentProbeCache.cpp",
     "Source/Runtime/Render", "RVX_RenderRayTracing", "?Submitted@ResidentProbeCache@RVX@@"),
    ("Source/Runtime/Render/Private/RayTracing/DiffuseGI.cpp",
     "Source/Runtime/Render", "RVX_RenderRayTracing", "?Record@DiffuseGI@RVX@@"),
    ("Samples/Common/Private/SampleRunner.cpp",
     "Samples/Common", "RVX_SampleCommon", "?Run@SampleRunner@"),
    ("Samples/RenderVerseSamples/Scenes/AuthoredLivingRoomSample.cpp",
     "Samples/RenderVerseSamples", "RVX_Gfx25SampleScenarios", "?Setup@AuthoredLivingRoomSample@"),
)


def require(condition, detail):
    if not condition:
        raise RuntimeError(str(detail))


def digest(path):
    with path.open("rb") as source:
        return hashlib.file_digest(source, "sha256").hexdigest()


def write_json(path, result):
    with path.open("x", encoding="utf-8", newline="\n") as output:
        json.dump(result, output, indent=2)
        output.write("\n")


def one(items, subject):
    items = list(items)
    require(len(items) == 1, (subject, items))
    return items[0]


def split_windows(command):
    """Interpret MSBuild's saved Windows argument string without using a shell."""
    shell = ctypes.WinDLL("shell32")
    kernel = ctypes.WinDLL("kernel32")
    parse = shell.CommandLineToArgvW
    parse.argtypes = [wintypes.LPCWSTR, ctypes.POINTER(ctypes.c_int)]
    parse.restype = ctypes.POINTER(wintypes.LPWSTR)
    free = kernel.LocalFree
    free.argtypes = [ctypes.c_void_p]
    free.restype = ctypes.c_void_p
    count = ctypes.c_int()
    argv = parse("tool.exe " + command, ctypes.byref(count))
    require(bool(argv), "Invalid Windows argument string")
    try:
        return [argv[i] for i in range(1, count.value)]
    finally:
        free(ctypes.cast(argv, ctypes.c_void_p))


def tlog(directory, target, action):
    paths = (directory / f"{target}.dir/Release").glob(f"*.tlog/{action}.command.1.tlog")
    return one(paths, (directory, target, action))


def msbuild_environment(cache, project, work, inputs):
    cache_text = cache.read_text(encoding="utf-8-sig")
    linker_line = one(re.findall(r"^CMAKE_LINKER:FILEPATH=(.+)$", cache_text, re.M), "Release linker")
    linker = Path(linker_line).resolve(strict=True)
    require(linker.match("*/bin/Hostx64/x64/link.exe"), linker)
    binary = linker.parent
    vc = binary.parents[2]
    compiler = (binary / "cl.exe").resolve(strict=True)

    project_xml = ET.parse(project)
    versions = {node.text for node in project_xml.iter() if node.tag.endswith("}WindowsTargetPlatformVersion")}
    version = one(versions, "Release Windows target SDK")
    require(re.fullmatch(r"10\.0\.\d+\.\d+", version), version)
    sdk = Path(os.environ["ProgramFiles(x86)"]) / "Windows Kits/10"
    system_libraries = [vc / "lib/x64", sdk / "Lib" / version / "ucrt/x64",
                        sdk / "Lib" / version / "um/x64"]
    includes = [vc / "include", *(sdk / "Include" / version / kind
                                 for kind in ("ucrt", "shared", "um", "winrt"))]
    tool_search = [binary, sdk / "bin" / version / "x64"]
    require(all(path.is_dir() for path in (*includes, *system_libraries, *tool_search)), (vc, sdk, version))
    env = {key: value for key, value in os.environ.items()
           if key.upper() not in {"CL", "_CL_", "LINK", "_LINK_", "LIBPATH"}}
    env["INCLUDE"] = os.pathsep.join(map(str, includes))
    env["LIB"] = os.pathsep.join(map(str, system_libraries))
    env["PATH"] = os.pathsep.join(map(str, [*tool_search, env["PATH"]]))
    env["TMP"] = env["TEMP"] = str(work)
    for path in (compiler, linker, cache, project):
        inputs[str(path)] = digest(path)
    return compiler, linker, system_libraries, env


def invoke(tool, flags, name, work, env, commands):
    response = work / f"{name}.rsp"
    response.write_text(flags + "\n", encoding="utf-16")
    argv = [str(tool), "@" + str(response)]
    log = work / f"{name}.log"
    with log.open("xb") as output:
        result = subprocess.run(argv, cwd=work, env=env, stdout=output,
                                stderr=subprocess.STDOUT, timeout=480, check=False)
    row = {"argv": argv, "cwd": str(work), "responseSHA256": digest(response),
           "log": str(log), "logSHA256": digest(log), "exitCode": result.returncode}
    write_json(work / f"{name}.command.json", row)
    commands[name] = row
    require(result.returncode == 0, (tool.name, result.returncode, log))


def compile_unit(
    spec, compiler, work, env, inputs, commands, *,
    source_transform, include_dir, unit_suffix, extra_includes,
):
    relative, directory, target, _symbol = spec
    source = ROOT / relative
    log = tlog(TREE / directory, target, "CL")
    inputs[str(log)] = digest(log)
    inputs[str(source)] = digest(source)
    # The argument at the end is the original translation unit. Discard it
    # and the two stock output switches before replaying the compiler command.
    location = re.escape(str(source))
    original = one((line for line in log.read_text(encoding="utf-16").splitlines()
                    if line.startswith("/c ") and re.search(r' "(?:' + location + r')"\s*$| '
                                                            + location + r"\s*$", line, re.I)),
                   relative)
    args = split_windows(original)
    require(Path(args[-1]).resolve(strict=True) == source, args[-1])
    args = [flag for flag in args[:-1] if not flag.casefold().startswith(("/fo", "/fd"))]
    # The stock Release profile has no extra output or source inputs.
    # Reject unfamiliar switches before taking any command from another
    # target or toolset, including response files and forced includes.
    allow = re.compile(
        r"/(?:c|I|D|external:I|external:W0|nologo|W4|WX-|diagnostics:column|"
        r"O2|Ob2|EHsc|MD|GS|fp:precise|Zc:(?:wchar_t|forScope|inline)|"
        r"std:c\+\+20|Gd|TP|wd\d+|utf-8)\Z"
    )
    require("/O2" in args and "/std:c++20" in args, (source, args))
    index = 0
    while index < len(args):
        flag = args[index]
        if flag in ("/D", "/I", "/external:I"):
            index += 1
            require(index < len(args) and not args[index].startswith(("@", "/")), flag)
        elif flag.startswith("/I") and Path(flag[2:]).is_absolute():
            require(Path(flag[2:]).is_dir(), flag)
        else:
            require(allow.fullmatch(flag), (source, flag))
        index += 1

    original_source = source.read_text(encoding="utf-8-sig")
    replacement = source_transform(source, original_source)
    require(isinstance(replacement, str) and replacement.strip() and replacement != original_source, relative)
    copy = work / f"{source.stem}.{unit_suffix}.cpp"
    copy.write_text(replacement, encoding="utf-8", newline="\n")
    obj = work / f"{source.stem}.{unit_suffix}.obj"
    includes = (source.parent, include_dir, *extra_includes)
    require(all(path.is_absolute() and path.is_dir() for path in includes), includes)
    flags = [*(f"/I{path}" for path in includes), *args,
             f"/Fo{obj}", f"/Fd{work / (source.stem + '.pdb')}", str(copy)]
    invoke(compiler, subprocess.list2cmdline(flags), source.stem, work, env, commands)
    return obj, {"source": str(source), "sourceSHA256": inputs[str(source)],
                 "generated": str(copy), "generatedSHA256": digest(copy),
                 "object": str(obj), "objectSHA256": digest(obj)}


def collect_link_args(link_log, libraries, inputs, replacements):
    lines = link_log.read_text(encoding="utf-16").splitlines()
    require(lines and lines[0].startswith("^") and not any(row.startswith("^") for row in lines[1:]),
            (link_log, "expected one link record"))
    direct = {Path(item).resolve(strict=True) for item in lines[0][1:].split("|")}
    expected = {SAMPLES / f"{LINK_TARGET}.dir/Release/{name}.obj"
                for name in ("CookedMain", "RegisterCookedSamples")}
    require(direct == expected, (link_log, direct))
    flags = split_windows(" ".join(lines[1:]))
    old_output = one((Path(flag[5:]) for flag in flags if flag.upper().startswith("/OUT:")), "stock output")
    require(old_output.resolve(strict=True) == STOCK, old_output)
    allow = {"/INCREMENTAL:NO", "/NOLOGO", "/MANIFEST", "/MANIFEST:EMBED", "/SUBSYSTEM:CONSOLE",
             "/TLBID:1", "/DYNAMICBASE", "/NXCOMPAT", "/MACHINE:X64",
             "/MANIFESTUAC:LEVEL='ASINVOKER' UIACCESS='FALSE'"}
    args, objects, archives = [], set(), set()
    for flag in flags:
        if flag.upper().startswith(("/OUT:", "/PDB:", "/IMPLIB:")):
            continue
        if flag.upper() in allow:
            args.append(flag)
            continue
        item = Path(flag)
        suffix = item.suffix.lower()
        require(not flag.startswith(("/", "@")) and suffix in {".obj", ".lib"}, flag)
        if suffix == ".lib" and item.parent == Path("."):
            # Preserve the selected SDK or MSVC import library by using the
            # absolute path selected by the stock library search order.
            candidates = [directory / item for directory in (SAMPLES, *libraries)]
            path = next((candidate.resolve(strict=True) for candidate in candidates if candidate.is_file()), None)
            require(path is not None, (flag, "library not found in Release search paths"))
        else:
            path = (SAMPLES / item).resolve(strict=True)
            require(path.is_relative_to(TREE) and path.is_file(), path)
        if suffix == ".obj":
            objects.add(path)
        else:
            archives.add(path.stem.upper())
        if str(path) not in inputs:
            inputs[str(path)] = digest(path)
        args.append(str(path))
    require(objects == expected and all(spec[2].upper() in archives for spec in replacements),
            (link_log, objects, "missing stock object or replacement archive"))
    return args


def build_host(
    tag, *, base, image_stem, schema, unit_suffix, replacements,
    source_transform, include_dir, source_files, extra_includes=None,
):
    """Replay selected stock Release translation units into an isolated host."""
    require(os.name == "nt" and Path.cwd().resolve() == ROOT, "Run from the RenderVerseX root on Windows")
    require(re.fullmatch(r"[a-z][a-z0-9-]{0,28}", tag), tag)
    require(re.fullmatch(r"[A-Za-z][A-Za-z0-9]{0,28}", image_stem), image_stem)
    require(re.fullmatch(r"[a-z][a-z0-9-]{0,28}", unit_suffix), unit_suffix)
    require(base.parent == ROOT / "build" and base.resolve(strict=True) == base,
            "Expected an isolated directory under build/")
    extra_includes = extra_includes or {}
    require(set(extra_includes).issubset({spec[0] for spec in replacements}), extra_includes)
    work = base / tag
    work.mkdir(exist_ok=False)
    link_log = tlog(SAMPLES, LINK_TARGET, "link")
    sources = {str(path): digest(path) for path in sorted(source_files)}
    inputs = {str(STOCK): digest(STOCK), str(link_log): digest(link_log)}
    compiler, linker, sdk_libraries, env = msbuild_environment(
        TREE / "CMakeCache.txt", SAMPLES / f"{LINK_TARGET}.vcxproj", work, inputs
    )
    args = collect_link_args(link_log, sdk_libraries, inputs, replacements)
    commands, records, objects = {}, {}, []
    # Child processes inherit TEMP in this directory as well as named outputs.
    with tempfile.TemporaryDirectory(prefix="tmp-", dir=work) as scratch:
        env["TMP"] = env["TEMP"] = scratch
        for spec in replacements:
            obj, row = compile_unit(
                spec, compiler, work, env, inputs, commands,
                source_transform=source_transform, include_dir=include_dir,
                unit_suffix=unit_suffix, extra_includes=extra_includes.get(spec[0], ()),
            )
            objects.append(obj)
            records[Path(spec[0]).stem] = row
        image = work / f"{image_stem}.exe"
        link_map = work / f"{image_stem}.map"
        output_flags = [f"/OUT:{image}", f"/PDB:{work / (image_stem + '.pdb')}",
                        f"/IMPLIB:{work / (image_stem + '.lib')}", f"/MAP:{link_map}"]
        invoke(linker, subprocess.list2cmdline([*output_flags, *map(str, objects), *args]),
               "link", work, env, commands)
    symbols = {}
    map_text = link_map.read_text(encoding="utf-8", errors="replace")
    for relative, _, _, prefix in replacements:
        stem = Path(relative).stem
        entry = one((row.strip() for row in map_text.splitlines()
                     if re.match(r"^\s*[0-9A-Fa-f]+:[0-9A-Fa-f]+\s+" + re.escape(prefix), row)),
                    prefix)
        require(entry.lower().endswith(f"{stem}.{unit_suffix}.obj".lower()), (prefix, entry))
        require(f":{stem.lower()}.obj" not in map_text.lower(), ("stock translation unit also linked", stem))
        symbols[prefix] = entry
    for filename, pinned in {**sources, **inputs}.items():
        require(digest(Path(filename)) == pinned, (filename, "build input changed"))
    result = {"schema": schema, "image": str(image), "imageSHA256": digest(image),
              "stockPath": str(STOCK), "stock": inputs[str(STOCK)], "argv0": str(STOCK),
              "cwd": str(STOCK.parent), "sources": sources, "inputs": inputs, "objects": records,
              "commands": commands, "symbols": symbols, "mapSHA256": digest(link_map),
              "searchPaths": {key: env[key] for key in ("INCLUDE", "LIB")}}
    write_json(work / "result.json", result)
    print(result["image"], result["imageSHA256"])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag", help="New directory under build/G27, such as host")
    options = parser.parse_args()
    sources = [path for path in HERE.iterdir()
               if path.is_file() and path.suffix in {".py", ".h", ".hlsli"}]
    build_host(
        options.tag, base=ROOT / "build/G27", image_stem="RoomCamera",
        schema="RVX.RoomCamera.Host.v1", unit_suffix="room", replacements=REPLACEMENTS,
        source_transform=transform, include_dir=HERE, source_files=sources,
    )


if __name__ == "__main__":
    main()
