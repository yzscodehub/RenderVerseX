"""Compile the engine coat producer and consumer as a private, inseparable pair."""
import argparse
import json
import os
from pathlib import Path
import re
import shutil
import struct

import cook_coat as pilot
from cook_coat import (COOK, ENTRY, GI, HERE, HOME, RAY, ROOT, SOURCE, TREE, base, check,
                       inventory, parts, room_inputs, sha, write)

SCHEMA = "RVX.PathReference.EngineCoat.v1"
DEFERRED = "DeferredLighting.hlsl"
TRANSPORT = "RayTracing/ClearcoatTransport.hlsli"
EXPORT = "RVX_DIFFUSE_GI_SURFACE_EXPORTS"
SWITCH = b"RVX_GI_GGX_COAT"


def enable(data):
    default = b"#define "+SWITCH+b" 0"
    guard = b"#ifndef "+SWITCH
    lines = data.splitlines()
    check(data.count(b"#define "+SWITCH) == 1 and lines.count(default) == 1 and
          lines.count(guard) == 1 and lines.index(default) == lines.index(guard)+1 and
          lines[lines.index(default)+1:lines.index(default)+2] == [b"#endif"], "Expected guarded opt-in default")
    return data.replace(default, default[:-1]+b"1")


def selection(spec, target):
    ray, = pilot.selection(spec, target)["programs"]
    rows = [p for p in spec["programs"] if p["asset"] == DEFERRED and target in p["backends"] and
            p["stage"] == "Compute" and p["entry"] == "CSMain" and
            p.get("defines") == [{"name": EXPORT, "value": "1"}]]
    check(len(rows) == 1 and set(rows[0]) == set(ray) | {"defines"}, "Missing or ambiguous GI surface producer")
    return {**spec, "programs": [ray, rows[0]]}


def identity(program):
    def field(text):
        return struct.pack("<I", len(text))+text.encode("ascii")

    key, permutation, code, reflection = program
    check(code and reflection, "Empty shader program or reflection")
    if key.startswith(field(RAY)+field(ENTRY)) and permutation == struct.pack("<I", 0):
        return "primary"
    check(key.startswith(field(DEFERRED)+field("CSMain")) and
          permutation == struct.pack("<I", 1)+field(EXPORT)+field("1"), "Unexpected shader key or permutation")
    return "producer"


def verify_programs(stock, control, candidate):
    check(len(stock) == 2 and stock == control and set(control) == set(candidate),
          "Control must equal both active programs including code and reflection")
    names = {}
    for key, before in control.items():
        role = identity(before)
        after = candidate[key]
        check(role not in names and identity(after) == role and before[:2] == after[:2] and
              before[3] == after[3] and before[2] != after[2], "Duplicate role, unchanged code or ABI drift")
        names[role] = key
    return names


def check_package(stock, shaders, changed, primary, producer):
    check(primary != producer and set(stock) == set(shaders) and set(changed) == {primary, producer} and
          {k: v for k, v in shaders.items() if stock[k] != v} == changed, "Expected only the paired coat change")


def main(tag, backend):
    root = HOME/tag
    check(__debug__ and ROOT == Path.cwd() and HOME.resolve() == HOME and backend in ("dx12", "vulkan") and
          re.fullmatch("[a-z][a-z0-9-]{0,36}", tag) and not os.path.lexists(root), "Expected fresh Reference tag")
    root.mkdir(parents=True)
    report = dict(schema=SCHEMA, passed=False, backend=backend, asset=RAY, entry=ENTRY)
    try:
        target = "DX12" if backend == "dx12" else "Vulkan"
        fixture = TREE/"Tests/Fixtures/Gfx25CandidateShaders"/target
        source, package = root/"source", root/"Shaders"
        report["coatMaterials"], pins = room_inputs()
        files = [Path(__file__).resolve(), Path(pilot.__file__), Path(base.__file__), GI/"catalog_parity.py",
                 GI/"probes.py", GI/"room.py", COOK, *COOK.parent.glob("*.dll"), HERE.parent/"Transport.cpp",
                 SOURCE/TRANSPORT, SOURCE/RAY, SOURCE/DEFERRED]
        pins.update({p: sha(p) for p in files})
        stock = report["stock"] = inventory(fixture)
        original = report["originalSources"] = inventory(SOURCE)
        shutil.copytree(SOURCE, source)
        check(inventory(source) == original, "Incomplete shader snapshot")
        catalog = root/"coat.rvxshadercatalog.json"
        write(catalog, selection(json.loads((source/"Programs.rvxshadercatalog.json").read_bytes()), target))
        pins[catalog] = report["catalogSha256"] = sha(catalog)
        control = base.compile_pair(root, target, catalog, "control")
        check(set(control) <= stock.keys() and inventory(source) == original, "Unexpected control or snapshot")
        expected = report["privateSources"] = dict(original)
        for asset in (DEFERRED, RAY):
            path = source/asset
            path.write_bytes(enable(path.read_bytes()))
            expected[asset] = sha(path)
        candidate = base.compile_pair(root, target, catalog, "candidate")
        names = verify_programs({k: parts(fixture/k, target) for k in control},
                                {k: parts(p, target) for k, p in control.items()},
                                {k: parts(p, target) for k, p in candidate.items()})
        shutil.copytree(fixture, package)
        for key, path in candidate.items():
            shutil.copyfile(path, package/key)
        report.update(**names, shaders=inventory(package), changed={k: sha(p) for k, p in candidate.items()},
                      controlSha256=sha(control[names["primary"]]), producerControlSha256=sha(control[names["producer"]]),
                      pins={p.relative_to(ROOT).as_posix(): h for p, h in pins.items()})
        check_package(stock, report["shaders"], report["changed"], **names)
        check(inventory(source) == expected and inventory(SOURCE) == original and inventory(fixture) == stock and
              all(sha(p) == h for p, h in pins.items()), "Cook inputs changed")
        report["passed"] = True
        print("Verified paired coat shaders", target, names, flush=True)
    except Exception as exc:
        report["failure"] = f"{type(exc).__name__}: {exc}"
        raise
    finally:
        write(root/"result.json", report)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--backend", required=True, choices=("dx12", "vulkan"))
    main(**vars(parser.parse_args()))
