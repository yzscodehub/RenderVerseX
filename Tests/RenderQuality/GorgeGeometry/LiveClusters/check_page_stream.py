"""Build and audit a standalone CPU page replay against the existing Gorge cook."""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

import build_live as live
from build import (ROOT, TREE, SAMPLES, LINK_TARGET, require, compile_unit, digest, invoke,
                   msbuild_environment, write_json)
import audit_pages as audit

HERE = Path(__file__).resolve().parent
MODULES = ROOT / "Source/Runtime"
SOURCE = HERE / "StreamReplay.cpp"
COMPANION = audit.INPUT / "gorge-128/geometry.rvvg"
VCPKG = TREE / "vcpkg_installed/x64-windows"
PREFIX = "RVX_PAGE_REPLAY "
# Verify which objects supplied the exercised implementations, not just the
# presence of their archives on the link line.
SYMBOLS = {
    "main": "OpaquePass.stream.obj",
    "?Request@VirtualGeometryPageStream@Resource@RVX@@": "RVX_ResourceRuntime:VirtualGeometryPageStream.obj",
    "?Poll@VirtualGeometryPageStream@Resource@RVX@@": "RVX_ResourceRuntime:VirtualGeometryPageStream.obj",
    "?ReadPageChecked@VirtualGeometryPageArchive@Resource@RVX@@": "RVX_ResourceRuntime:VirtualGeometryPages.obj",
    "?Acquire@VirtualGeometryPageCache@Resource@RVX@@": "RVX_ResourceRuntime:VirtualGeometryPageCache.obj",
    "?TryAcquire@RenderWorkBudget@RVX@@": "RVX_RenderContracts:RenderWorkBudget.obj",
    "?Initialize@JobSystem@RVX@@": "RVX_Core:JobSystem.obj",
}


def symbols(path):
    lines = path.read_text(encoding="utf8", errors="replace").splitlines()
    result = {}
    for symbol, suffix in SYMBOLS.items():
        rows = [line.strip() for line in lines if re.match(
            r"^\s*[0-9A-Fa-f]+:[0-9A-Fa-f]+\s+" + re.escape(symbol) + (r"\s" if symbol == "main" else ""), line)]
        require(len(rows) == 1 and rows[0].lower().endswith(suffix.lower()), (symbol, rows))
        result[symbol] = rows[0]
    return result


def verify(run, archive, reference):
    require(run["passed"] is True and reference["passed"] is True, "Failed native or source verification")
    for key in ("archiveBytes", "directoryBytes", "pageCount", "clusterCount", "triangleCount",
                "wallTriangleCount", "meshSha256", "directorySha256"):
        require(type(run[key]) is type(reference[key]) and run[key] == reference[key], f"Mismatch: {key}")
    count = reference["pageCount"]
    require(reference["wallPages"] == list(range(245, 283)) and reference["wallTriangleCount"] == 153472
            and reference["meshCount"] == 395 and reference["triangleCount"] == 2075964
            and run["workers"] == 2 and run["cpuSlots"] == 12 and run["victim"] == 245,
            "Wrong Live source or worker limits")
    rows = run["coldPages"]
    require(len(rows) == count and run["firstGeneration"] > 0, "Incomplete sweep")
    # Independently bind every observed digest to its actual archive slot.
    # audit_pages also checks the source ordinal against V1 and the original
    # vertex triplet at that ordinal against the immutable cooked LOD0.
    with archive.open("rb") as source:
        source.seek(audit.HEADER.size)
        for index, row in enumerate(rows):
            desc = audit.PAGE.unpack(source.read(audit.PAGE.size))
            require(row == dict(page=index, mesh=desc[0], triangles=desc[-2], requestId=index+1,
                                sha256=desc[-1].hex()), f"Wrong cold observation for page {index}")
    require(run["sweepHits"] == count and run["sweepEvictions"] == count - 12 and
            run["published"] == count + 2 and run["evicted"] == count - 11 and
            run["revisit"]["requestId"] == count + 1 and run["reopened"]["requestId"] == 1 and
            run["reopened"]["generation"] > run["firstGeneration"], "Incorrect residency transitions")
    pause = run["pause"]
    held = rows[run["victim"]]
    remaining = 16 * (held["triangles"] + sum(row["triangles"] for row in rows[-12:]))
    require(pause["busy"] is True and pause["tooLarge"] is True and pause["leases"] == 13 and
            pause["decodedBytes"] == remaining and pause["heldSha256"] == held["sha256"] and
            run["pinsBeforeStop"] == 3 and run["heldAfterStop"] == 3 * held["triangles"] * 16 and
            (run["finalLeases"], run["finalIo"], run["finalDecoded"]) == (0, 0, 0),
            "Pressure, pins or final accounting mismatch")
    require(65536 <= run["sweepPeakIo"] <= run["peakIo"] == run["ioLimit"] == 4*65536 and
            remaining <= run["sweepPeakDecoded"] <= run["peakDecoded"] <= run["decodedLimit"] ==
            13*65536 + 4*81920, "Work budget exceeded")
    for key in ("replayProcessCpuNs", "replayWallNs", "openNs", "hotWallNs", "syncControlWallNs"):
        require(type(run[key]) is int and 0 < run[key] < 2**64, f"Invalid replay timer: {key}")
    for kind, limit in (("cold", 4), ("revisit", 1), ("reopened", 1)):
        span = run[kind]
        for key in ("wallNs", "emptyPolls", "pollLoopNs", "maxOutstanding"):
            require(type(span[key]) is int and 0 <= span[key] < 2**64, f"Invalid {kind} counter: {key}")
        require(span["maxOutstanding"] == limit and type(span["emptyPolls"]) is int and
                span["emptyPolls"] >= 0 and 0 <= span["pollLoopNs"] <= span["wallNs"] and
                span["wallNs"] > 0, f"Inconsistent polling evidence: {kind}")
    require(run["replayProcessCpuNs"] > 0 and run["openNs"] > 0 and run["hotWallNs"] > 0 and
            run["syncControlWallNs"] > 0 and run["replayWallNs"] >=
            sum(run[k]["wallNs"] for k in ("cold", "revisit", "reopened")) + run["hotWallNs"] +
            run["syncControlWallNs"] + run["openNs"], "Incomplete CPU timing")


def execute(directory, archive, report):
    modules = TREE / "Source/Runtime"
    libraries = [modules / module / "Release" / f"RVX_{module}.lib"
                 for module in ("ResourceRuntime", "RenderContracts", "Core")]
    libraries.extend(VCPKG / "lib" / name for name in ("fmt.lib", "spdlog.lib"))
    dlls = [VCPKG / "bin" / name for name in ("fmt.dll", "spdlog.dll")]
    runtime = MODULES / "ResourceRuntime"
    names = ("VirtualGeometryPageStream", "VirtualGeometryPageCache", "VirtualGeometryPages")
    files = [SOURCE, HERE / "LiveData.h", HERE / "LiveAsset.h", archive, COMPANION, audit.gorge.MESH,
             *libraries, *dlls, VCPKG / "include/nlohmann/json.hpp",
             runtime / "Include/Resource/Cooked/VirtualGeometryCluster.h",
             *(runtime / "Include/Resource/Cooked" / (name + ".h") for name in names),
             *(runtime / "Private/Cooked" / (name + ".cpp") for name in names),
             MODULES / "RenderContracts/Include/RenderContracts/RenderWorkBudget.h",
             MODULES / "RenderContracts/Private/RenderWorkBudget.cpp",
             *(MODULES / "Core" / (base + "/Job/" + key + suffix)
               for key in ("JobSystem", "ThreadPool") for base, suffix in (("Include/Core",".h"),("Private",".cpp")))]
    files.extend(Path(mod.__file__).absolute() for mod in list(sys.modules.values())
                 if getattr(mod, "__file__", None) and Path(mod.__file__).absolute().is_relative_to(ROOT)
                 and Path(mod.__file__).suffix == ".py")
    require(all(path.resolve(strict=True) == path and path.is_file() for path in files), "Redirected replay input")
    pins = report["inputs"] = {str(path): digest(path) for path in files}
    commands = report["commands"] = {}
    compiler, linker, sdk, env = msbuild_environment(TREE / "CMakeCache.txt",
        SAMPLES / f"{LINK_TARGET}.vcxproj", directory, pins)
    system, = (folder / "kernel32.lib" for folder in sdk if (folder / "kernel32.lib").is_file())
    pins[str(system)] = digest(system)
    env["PATH"] = os.pathsep.join((str(VCPKG / "bin"), env["PATH"]))
    units, _, includes = live.walk.cluster.settings(False)
    unit, = (u for u in units if Path(u[0]).stem == "OpaquePass")
    extra = (*includes[unit[0]], runtime / "Include", MODULES / "RenderContracts/Include", VCPKG / "include")
    image, link_map = directory / "CheckPageStream.exe", directory / "CheckPageStream.map"
    with tempfile.TemporaryDirectory(dir=directory) as temp:
        env["TMP"] = env["TEMP"] = temp
        obj, record = compile_unit(unit, compiler, directory, env, pins, commands,
            source_transform=lambda *_: SOURCE.read_text(encoding="utf-8"), include_dir=HERE,
            unit_suffix="stream", extra_includes=extra)
        report["record"] = record
        require(Path(record["generated"]).read_text(encoding="utf8") == SOURCE.read_text(encoding="utf8"),
                "Unexpected private compilation source")
        args = ["/NOLOGO", "/INCREMENTAL:NO", "/SUBSYSTEM:CONSOLE", "/OPT:REF", f"/OUT:{image}",
                f"/MAP:{link_map}", str(obj), *map(str, libraries), str(system)]
        invoke(linker, subprocess.list2cmdline(args), "link", directory, env, commands)
        report.update(exe=digest(image), mapSha256=digest(link_map), symbols=symbols(link_map))
        report["argv"] = [str(image), str(archive)]
        report["cwd"] = str(directory)
        tested = subprocess.run(report["argv"], cwd=directory, env=env, timeout=120, capture_output=True)
        log = directory / "test.log"
        log.write_bytes(tested.stdout + tested.stderr)
        report.update(exitCode=tested.returncode, log=digest(log))
        lines = [s[len(PREFIX):] for s in tested.stdout.decode("utf8").splitlines() if s.startswith(PREFIX)]
        require(len(lines) == 1, f"Missing unique native report: {log}")
        native = report["native"] = json.loads(lines[0])
        require(tested.returncode == 0 and not tested.stderr, native.get("failure", f"See {log}"))
        require(digest(image) == report["exe"] and digest(link_map) == report["mapSha256"],
                "Changed private image or map")
    reference = report["audit"] = audit.audit(archive, 128, companion=COMPANION)
    verify(native, archive, reference)
    require(all(digest(Path(name)) == value for name, value in pins.items()), "Replay input changed")


def main(tag, archive, tree):
    require(tree == "win_x64_release" and TREE == ROOT / "build" / tree and
            all(re.fullmatch(r"[a-z][a-z0-9-]{0,42}", s) for s in (tag, archive)), "Invalid replay inputs")
    directory = ROOT / "build/N0" / tag
    path = ROOT / "build/DXRecovery" / archive / "geometry.rvpages"
    require(Path.cwd().resolve() == ROOT and directory.resolve() == directory and
            path.resolve(strict=True) == path and path.is_file(), "Invalid replay location")
    directory.mkdir(exist_ok=False)
    report = dict(schema="RVX.Gorge.PageStreamReplay.v1", passed=False, tag=tag, tree=tree,
        scope="CPU only. Cold means initially empty stream residency. OS file cache not flushed; hashing reads "
              "the archive before replay. No GPU work or whole-frame claim. The sync control follows each batch.",
        timing="wallNs uses steady_clock. pollLoopNs includes ready handling and yields; emptyPolls counts "
               "unsuccessful nonblocking Poll calls. replayProcessCpuNs is process user plus kernel time across "
               "all threads, including verification. sweep peaks exclude injected Lighting pressure.")
    try:
        execute(directory, path, report)
        report["passed"] = True
    except Exception as error:
        report["failure"] = f"{type(error).__name__}: {error}"
        raise
    finally:
        write_json(directory / "result.json", report)
    print(f"Verified {report['native']['pageCount']} pages and {report['native']['triangleCount']} triangles")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--archive", required=True)
    parser.add_argument("--tree", required=True)
    main(**vars(parser.parse_args()))
