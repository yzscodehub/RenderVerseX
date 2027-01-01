"""Qualify independent point and environment histories against one combined-history reference."""
import argparse
from collections import Counter
import json
from pathlib import Path
import re
import shutil
import struct
import subprocess

from lights import delta
from probes import COOK, HERE, HOME, SOURCE, verify
from response import THRESHOLDS, captured, counters, files, run_seed
from room import ROOT, SEEDS, check, sha, stage, write


def catalog(root, backend, *, shared=False):
    target = "Vulkan" if backend == "vulkan" else "DX12"
    sources = files(SOURCE)
    main = json.loads((SOURCE/"Programs.rvxshadercatalog.json").read_bytes())
    extra = json.loads((SOURCE/"PointHistory.rvxshadercatalog.json").read_bytes())
    check(main["schema"] == extra["schema"] and main["version"] == extra["version"] == 2, "Wrong catalog version")
    variants = [p for p in extra["programs"] if target in p["backends"]]
    check(Counter(p["asset"] for p in variants) ==
          {"RayTracing/LayeredDiffuseGI.hlsl":4, "RayTracing/LayeredDiffuseGIComposite.hlsl":1},
          "Missing layered ray tracing or composite entry")
    pack = root/"cooked"
    for name in ("Programs", "PointHistory"):
        destination = root/name
        args = [COOK, "--source", SOURCE, "--output", destination, "--shader-catalog",
                SOURCE/(name+".rvxshadercatalog.json"), "--shader-backend", target, "--fail-on-errors"]
        write(root/(name+".json"), list(map(str, args)))
        with (root/(name+".log")).open("xb") as log:
            subprocess.run(args, cwd=root, stdout=log, stderr=subprocess.STDOUT, check=True, timeout=500)
    shutil.copytree(root/"Programs", pack)
    paths = list((root/"PointHistory"/target).glob("*.rvxshader"))
    check(len(paths) == 5, "Incomplete optional program archive")
    programs = {}
    for path in paths:
        blob = path.read_bytes()
        check(blob[:8] == b"RVXSHD2\0", "Shader archive version changed")
        offset, size = struct.unpack_from("<QQ", blob, 72)
        start, length = struct.unpack_from("<QQ", blob, 104)
        check(size > 4 and length > 0 and start+length <= len(blob), "Empty shader")
        chars, = struct.unpack_from("<I", blob, offset)
        asset = blob[offset+4:offset+4+chars].decode()
        check(blob[start:start+4] == (b"DXBC" if target == "DX12" else b"\x03\x02\x23\x07"),
              "Wrong shader backend")
        out = pack/target/path.name
        check(not out.exists(), "Overlapping shader records")
        shutil.copyfile(path, out)
        programs[path.name] = asset
    check(Counter(programs.values()) == Counter(p["asset"] for p in variants), "Unexpected cooked program")
    check(files(SOURCE) == sources, "Shader sources changed during cook")
    # A fixed staged path avoids path-dependent asset ordering. A separate
    # copy is needed only when another experiment substitutes a program.
    hosts = ("baseline",) if shared else ("baseline", "candidate")
    binaries = {name:stage(root/name, pack) for name in hosts}
    if not shared:
        check(binaries["baseline"] == binaries["candidate"], "Paired hosts and assets must be identical")
    tracked = [COOK, Path(__file__).resolve(), HERE/"response.py", HERE/"room.py", HERE/"lights.py", HERE/"probes.py"]
    pins = dict(backend=backend, programs=programs, binaries=binaries, sharedRoot=shared,
                sources={**{p.relative_to(ROOT).as_posix():sha(p) for p in tracked},
                         **{(SOURCE/key).relative_to(ROOT).as_posix():val for key,val in sources.items()}})
    write(root/"inputs.json", pins)
    return pins


def main(tag, backend, pilot, probe):
    check(HOME.resolve() == HOME and re.fullmatch(r"[a-z][a-z0-9-]{0,39}", tag), "Expected a fresh local tag")
    run = HOME/tag
    run.mkdir(exist_ok=False)
    evidence, controls, rows = [], {}, []
    report = dict(schema="RVX.G3.LayeredHistory.v1", backend=backend, pilot=pilot, probe=probe, rows=rows,
                  passed=False, evidence=evidence, controls=controls, thresholds=THRESHOLDS,
                  comparison="Identical host and package. One static end-state reference per seed. Display code units.")
    try:
        pins = catalog(run, backend, shared=True)
        report["inputs"] = sha(run/"inputs.json")
        verify(run, pins)
        if probe:
            captured(run, "candidate", SEEDS[0], probe, probe, controls, evidence, layers=True, backend=backend,
                     shared=True)
            report["status"] = "probe-only"
            return
        for i, seed in enumerate(SEEDS[:1] if pilot else SEEDS):
            row = run_seed(run, seed, i, controls, evidence, layered=True, backend=backend)
            rows.append(row)
            # A position change must keep exactly the environment and reject
            # the dynamic term. The same transported segments are still traced.
            group = [e for e in evidence if e["seed"] == seed and e["arm"] == "candidate"]
            check(len(group) == 5 and all(e["environmentCommitted"] and e["environmentSampled"] and
                  e["environmentFrame"] == e["frame"] and e["historySampled"] == (e["mode"] != "jump")
                  for e in group), "Unproven light history transition")
            check(row["referenceRepeat"]["mae"][2] < 0.05, "Static destination reference is unstable")
        # Zero admitted point lights exercise the runtime path with a zero
        # point signal. Compare the same scene, seed and fixed exposure.
        off = []
        for arm in ("baseline", "candidate"):
            record, image = captured(run, arm, SEEDS[0], "off", "off", controls, evidence,
                                     layers=arm == "candidate", backend=backend, shared=True)
            off.append((record, image))
        counters(off[0][0], off[1][0])
        report["off"] = delta(off[1][1], off[0][1])
        check(max(report["off"]["mae"]) < .05, "Layered zero-light output drift")
        valid = all(all(row["gates"].values()) for row in rows)
        report["passed"] = valid and not pilot and len(rows) == len(SEEDS)
        report["status"] = "pilot-only" if pilot else "passed" if valid else "failed-metrics"
    except Exception as error:
        report.update(status="invalid-evidence", error=str(error))
        raise
    finally:
        if "inputs" in report:
            try:
                verify(run, pins)
                check(sha(run/"inputs.json") == report["inputs"], "Mixed input manifests")
                for item in evidence:
                    for name, value in item["files"].items():
                        check(sha(run/item["directory"]/name) == value, "Output evidence drift")
            except Exception as error:
                report.update(status="invalid-evidence", passed=False, error=str(error))
                raise
            finally:
                write(run/"result.json", report)
        else:
            write(run/"result.json", report)
    if not pilot:
        check(report["passed"], "Layered history did not meet the paired response gates")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--backend", choices=("vulkan", "dx12"), default="vulkan")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--pilot", action="store_true")
    mode.add_argument("--probe", choices=("both", "jump", "sweep", "settle", "off"))
    main(**vars(parser.parse_args()))
