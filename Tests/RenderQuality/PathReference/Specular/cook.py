"""Build matched diagnostic and timing packages for the isolated coat filter."""
import argparse
import importlib.util
import json
import os
from pathlib import Path
import re
import shutil
import struct
import sys

HERE = Path(__file__).resolve().parent
HYBRID = HERE.parent/"Hybrid"
SCHEMA = "RVX.PathReference.SpecularCook.v1"
FILTER = "Reflection/CoatFilter.hlsl"
BODY = "Reflection/CoatFilter.hlsli"
SPATIAL = "RayTracing/DiffuseGISpatial.hlsl"


def dependencies():
    names = ("cook", "confidence", "run", "build_ref", "build", "instrument")
    previous = sys.path.copy()
    saved = {k: sys.modules.pop(k, None) for k in names}
    try:
        sys.path.insert(0, str(HYBRID))
        import confidence
        import cook as hybrid
        spec = importlib.util.spec_from_file_location("coat_ray", HERE/"ray.py")
        ray = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(ray)
        paths = [Path(sys.modules[name].__file__).resolve() for name in names]
        if paths[:2] != [HYBRID/"cook.py", HYBRID/"confidence.py"] or confidence.cook is not hybrid:
            raise ValueError("Unexpected hybrid cook dependencies")
        return hybrid, confidence, ray, paths
    finally:
        sys.path[:] = previous
        for name, module in saved.items():
            sys.modules.pop(name, None)
            if module is not None:
                sys.modules[name] = module


hybrid, confidence, ray, MODULES = dependencies()
ROOT, HOME, TREE, SOURCE = hybrid.ROOT, hybrid.HOME, hybrid.TREE, hybrid.SOURCE
check, inventory, room_inputs = hybrid.check, hybrid.inventory, hybrid.room_inputs
sha, write, parts = hybrid.sha, hybrid.write, hybrid.parts
RAY, DEFERRED, SSR = hybrid.RAY, hybrid.DEFERRED, hybrid.SSR
SECONDARY = "RayTracing/CoatTrace.hlsl"


def selection(spec, target):
    primary, pair, _ = hybrid.selection(spec, target)
    check(not any(r["asset"] in (SECONDARY, FILTER) for r in spec["programs"]), "Coat programs must be private")
    trace = dict(primary["programs"][0], asset=SECONDARY)
    compute = dict(asset=FILTER, stage="Compute", entry="CSMain", backends=["DX12", "Vulkan"])
    return primary, pair, {**spec, "programs": [trace, compute]}


def paired_sources(source, grid=False):
    deferred = source/DEFERRED
    deferred.write_bytes(hybrid.engine.enable(deferred.read_bytes()))
    resolve = source/SSR
    text = hybrid.route(resolve.read_bytes()).decode("utf-8-sig")
    text = confidence.enable(text.replace("\r\n", "\n"))
    if grid:
        text = hybrid.base.once(text, "#define RVX_SSR_GRID_WALK 0", "#define RVX_SSR_GRID_WALK 1")
    resolve.write_text(text, encoding="utf8", newline="\n")
    return {DEFERRED: sha(deferred), SSR: sha(resolve)}


def filter_source(diagnostics):
    return f'#define RVX_COAT_DIAGNOSTICS {int(diagnostics)}\n#include "CoatFilter.hlsli"\n'


def field(value):
    return struct.pack("<I", len(value))+value.encode("ascii")


def filter_abi(program):
    key, permutation, code, reflected = program
    check(key == field(FILTER)+field("CSMain")+field("cs_6_0")+field("CSMain") and
          permutation == bytes(4) and code, "Expected unpermuted coat CSMain compute program")
    # RHIBindingType: uniform, sampled image, SRV buffer, storage image, storage buffer.
    kinds = [0]+[4]*10+[8]+[5]*3+[1]
    active, _ = hybrid.bindings(reflected)
    check({k: (kind, count) for k, (_, kind, count) in active.items()} ==
          {(0, slot): (kind, 1) for slot, kind in enumerate(kinds)}, "Filter descriptor ABI drift")


def ray_abi(control, program):
    original = field(RAY)
    check(control[0].startswith(original) and program[0] == field(SECONDARY)+control[0][len(original):] and
          program[1] == control[1] and program[2] and program[2] != control[2], "Unexpected raw raygen")
    expected, signature = hybrid.bindings(control[3])
    active, actual = hybrid.bindings(program[3])
    # CoatTrace only writes the raw signal. No access to the reserved
    # material texture slots that the precomposited Hybrid experiment read.
    check(signature == actual and active == expected and
          set(active) == {(0, i) for i in (0, 1, 2, 3, 4, 5, 6, 7, 778, 779, 780, 781)},
          "Raw raygen descriptors or stage signature changed")


def check_package(stock, shaders, changed, primary, producer, resolve, extra, filter, trace=None, recovery=None):
    expected = {producer, resolve, extra, filter}
    if trace is not None:
        check(trace in stock and trace not in expected and trace != primary, "Unexpected grid trace key")
        expected.add(trace)
    if recovery is not None:
        check(trace is not None and recovery in stock and recovery not in expected and recovery != primary,
              "Unexpected irradiance reconstruction key")
        expected.add(recovery)
    check(len({primary, producer, resolve, extra, filter}) == 5 and
          {primary, producer, resolve} <= stock.keys() and not ({extra, filter} & stock.keys()) and
          set(shaders) == set(stock) | {extra, filter} and set(changed) == expected and
          {k: v for k, v in shaders.items() if stock.get(k) != v} == changed, "Unexpected specular package delta")


def controls(root, target, fixture, stock, catalogs, original):
    primary = hybrid.pilot.compile_one(root, catalogs[0], target, "primary")
    key = primary.relative_to(root/"primary").as_posix()
    control = parts(primary, target)
    check(hybrid.engine.identity(control) == "primary" and key in stock and control == parts(fixture/key, target),
          "Fresh primary raygen differs from Release")
    fresh = hybrid.base.compile_pair(root, target, catalogs[1], "control")
    before = {k: parts(p, target) for k, p in fresh.items()}
    names = hybrid.roles(before, target)
    check(all(k in stock and v == parts(fixture/k, target) for k, v in before.items()) and
          inventory(root/"source") == original, "Fresh producer or resolve differs from Release")
    grid = len(catalogs)==4
    if grid:
        stock_trace = hybrid.pilot.compile_one(root,catalogs[3],target,"trace-control")
        key_trace = stock_trace.relative_to(root/"trace-control").as_posix()
        check(key_trace in stock and parts(stock_trace,target)==parts(fixture/key_trace,target),
              "Default SSR trace differs from stock")
    expected = {**original, **paired_sources(root/"source",grid)}
    pair = hybrid.base.compile_pair(root, target, catalogs[1], "candidate")
    check(pair.keys() == fresh.keys() and inventory(root/"source") == expected, "Paired keys or inputs changed")
    for k, path in pair.items():
        hybrid.compatible(before[k], parts(path, target))
    if grid:
        selected = hybrid.pilot.compile_one(root,catalogs[3],target,"trace-grid")
        check(selected.relative_to(root/"trace-grid").as_posix()==key_trace,"Trace key changed")
        hybrid.compatible(parts(stock_trace,target),parts(selected,target))
        pair[key_trace]=selected
        names["trace"]=key_trace
    return dict(primary=key, **names), control, pair, expected


def variant(root, target, fixture, catalog, diagnostics, expected, control, pair):
    source, package = root/"source", root/"Shaders"
    check(inventory(source) == expected, "Unexpected paired sources")
    (source/SECONDARY).write_text(ray.shader((source/RAY).read_text(encoding="utf-8-sig"), diagnostics),
                                 encoding="utf8", newline="\n")
    (source/FILTER).write_text(filter_source(diagnostics), encoding="utf8", newline="\n")
    private = {**expected, SECONDARY: sha(source/SECONDARY), FILTER: sha(source/FILTER)}
    paths = hybrid.base.compile_pair(root, target, catalog, "programs")
    compiled = {k: parts(p, target) for k, p in paths.items()}
    extra, = (k for k, v in compiled.items() if v[0].startswith(field(SECONDARY)))
    compute, = (k for k, v in compiled.items() if v[0].startswith(field(FILTER)))
    ray_abi(control, compiled[extra])
    filter_abi(compiled[compute])
    check(inventory(source) == private and not any((fixture/k).exists() for k in paths), "Unexpected source or key")
    shutil.copytree(fixture, package)
    programs = {**pair, **paths}
    for key, path in programs.items():
        shutil.copyfile(path, package/key)
    return dict(extra=extra, filter=compute), {k: sha(p) for k, p in programs.items()}, compiled, private


def enable_recovery(root, target, fixture, catalog, pins, pair, names, expected):
    spatial, = [r for r in catalog["programs"] if r["asset"] == SPATIAL and r["entry"] == "CSMain" and
                r["stage"] == "Compute" and target in r["backends"]]
    check(not spatial.get("defines"), "Unexpected spatial prefilter permutation")
    path = root/"spatial.rvxshadercatalog.json"
    write(path, {**catalog, "programs":[spatial]})
    pins[path] = sha(path)
    original = hybrid.pilot.compile_one(root, path, target, "spatial-control")
    key = original.relative_to(root/"spatial-control").as_posix()
    control = parts(original, target)
    check(key not in pair and control == parts(fixture/key, target), "Default irradiance prefilter differs from stock")
    src = root/"source"/SPATIAL
    check(sha(src) == expected[SPATIAL], "Unexpected spatial source")
    src.write_text("#define RVX_GI_RECOVERY 1\n"+src.read_text(encoding="utf-8-sig"), encoding="utf8", newline="\n")
    expected[SPATIAL] = sha(src)
    selected = hybrid.pilot.compile_one(root, path, target, "spatial-recovery")
    check(selected.relative_to(root/"spatial-recovery").as_posix() == key, "Changed spatial key")
    hybrid.compatible(control, parts(selected,target))
    pair[key] = selected
    names["recovery"] = key


def main(tag, backend, grid=False, recovery=False):
    root = HOME/tag
    check(__debug__ and ROOT == Path.cwd() and HOME.resolve() == HOME and not os.path.lexists(root) and
          re.fullmatch("[a-z][a-z0-9-]{0,36}", tag) and backend in ("dx12", "vulkan"), "Expected fresh Reference tag")
    check(not recovery or grid, "Reconstruction requires the qualified grid program")
    root.mkdir(parents=True)
    report = dict(schema=SCHEMA, passed=False, backend=backend, grid=grid)
    try:
        target = "DX12" if backend == "dx12" else "Vulkan"
        fixture = TREE/"Tests/Fixtures/Gfx25CandidateShaders"/target
        stock = report["stock"] = inventory(fixture)
        original = report["originalSources"] = inventory(SOURCE)
        check(not ({SECONDARY, FILTER} & original.keys()) and
              {BODY, confidence.POLICY, "RayTracing/FilteredClearcoat.hlsli"} <= original.keys(),
              "Missing include or private shader asset already present")
        report["coatMaterials"], pins = room_inputs()
        files = [Path(__file__).resolve(), HERE/"ray.py", *MODULES, Path(hybrid.engine.__file__),
                 Path(hybrid.pilot.__file__), Path(hybrid.base.__file__), hybrid.GI/"catalog_parity.py",
                 hybrid.GI/"probes.py", hybrid.GI/"room.py", hybrid.COOK, *hybrid.COOK.parent.glob("*.dll")]
        pins.update({p: sha(p) for p in files})
        pins.update({SOURCE/k: h for k, h in original.items()})
        source, perf = root/"source", root/"Perf"
        shutil.copytree(SOURCE, source)
        check(inventory(source) == original, "Incomplete snapshot")
        catalog = json.loads((source/"Programs.rvxshadercatalog.json").read_bytes())
        specs = list(selection(catalog,target))
        catalogs = [root/(name+".rvxshadercatalog.json") for name in ("primary", "pair", "programs")]
        if grid:
            trace, = [r for r in catalog["programs"] if r["asset"]==SSR and r["entry"]=="PSTrace"
                      and r["stage"]=="Pixel" and target in r["backends"]]
            check(trace["defines"]==[{"name":hybrid.CLIP,"value":"$backend.clipY"}],"Wrong grid permutation")
            specs.append({**catalog,"programs":[trace]})
            catalogs.append(root/"grid.rvxshadercatalog.json")
        for path, spec in zip(catalogs, specs, strict=True):
            write(path, spec)
            pins[path] = sha(path)
        names, control, pair, expected = controls(root, target, fixture, stock, catalogs, original)
        if recovery:
            enable_recovery(root,target,fixture,catalog,pins,pair,names,expected)
        shutil.copytree(source, perf/"source")
        keys, changed, diag, private = variant(root, target, fixture, catalogs[2], True, expected, control, pair)
        other, timed, fast, timing = variant(perf, target, fixture, catalogs[2], False, expected, control, pair)
        check(keys == other and all(diag[k][:2] == fast[k][:2] and diag[k][2] != fast[k][2] and
                                    diag[k][3] == fast[k][3] for k in diag), "Diagnostics changed ABI or not compiled out")
        shaders, perf_shaders = inventory(root/"Shaders"), inventory(perf/"Shaders")
        check_package(stock, shaders, changed, **names, **keys)
        check_package(stock, perf_shaders, timed, **names, **keys)
        check(inventory(source) == private and inventory(perf/"source") == timing and inventory(SOURCE) == original and
              inventory(fixture) == stock and all(sha(p) == h for p, h in pins.items()), "Cook inputs changed")
        report.update(**names, **keys, shaders=shaders, perfShaders=perf_shaders, changed=changed, perfChanged=timed,
                      sources=private, perfSources=timing, pins={p.relative_to(ROOT).as_posix(): h for p, h in pins.items()},
                      passed=True)
        print("Verified", target, names, keys, flush=True)
    except Exception as exc:
        report["failure"] = f"{type(exc).__name__}: {exc}"
        raise
    finally:
        write(root/"result.json", report)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--backend", required=True, choices=("dx12", "vulkan"))
    parser.add_argument("--grid",action="store_true")
    parser.add_argument("--recovery",action="store_true")
    main(**vars(parser.parse_args()))
