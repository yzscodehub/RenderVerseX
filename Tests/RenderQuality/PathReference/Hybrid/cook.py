"""Build four private room controls with a common SSR route and unmodified primary raygen."""
import argparse
import json
import os
from pathlib import Path
import re
import shutil
import struct
import sys

HERE = Path(__file__).resolve().parent
previous = sys.path.copy()
saved = {k: sys.modules.pop(k, None) for k in ("cook_engine", "cook_coat")}
try:
    sys.path.insert(0, str(HERE.parent/"Coat"))
    import cook_engine as engine
    from cook_engine import (COOK, DEFERRED, GI, HOME, RAY, ROOT, SOURCE, TREE, base, check,
                             inventory, parts, pilot, room_inputs, sha, write)
finally:
    sys.path[:] = previous
    for name, module in saved.items():
        sys.modules.pop(name, None)
        if module is not None:
            sys.modules[name] = module

SCHEMA = "RVX.PathReference.HybridCook.v1"
MODES = {"ssr": 0, "hybrid": 1, "full": 2, "off": 3}
SECONDARY, SSR = base.SECONDARY, base.SSR
BODY = "RayTracing/HybridClearcoat.hlsli"
CLIP = "RVX_FULLSCREEN_UV_Y_MATCHES_CLIP_Y"
ENTRY = '[shader("raygeneration")]\nvoid DiffuseGIRayGen()\n{\n    uint2 pixel=DispatchRaysIndex().xy;'


def shader(text, arm):
    check(arm in MODES and "RVX_HYBRID_MODE" not in text and "RVX_HybridClearcoat" not in text,
          "Expected unmodified primary raygen")
    prefix = f'#define RVX_HYBRID_MODE {MODES[arm]}\n#include "HybridClearcoat.hlsli"\n'
    return base.once(text, ENTRY, prefix+ENTRY+"""
    [branch] if (GIEnvironmentAndBias.w == 2.0)
    {
        RVX_HybridClearcoat(pixel);
        return;
    }""")


def route(data):
    flag = b"RVX_HYBRID_COAT_ROUTE"
    default = b"#define "+flag+b" 0"
    lines = data.splitlines()
    check(data.count(b"#define "+flag) == 1 and lines.count(default) == 1 and
          lines[lines.index(default)-1:lines.index(default)+2] == [b"#ifndef "+flag, default, b"#endif"],
          "Expected opt-in SSR route")
    return data.replace(default, default[:-1]+b"1")


def selection(spec, target):
    ray, producer = engine.selection(spec, target)["programs"]
    rows = [p for p in spec["programs"] if p["asset"] == SSR and target in p["backends"] and
            (p["stage"], p["entry"]) == ("Pixel", "PSResolve")]
    check(len(rows) == 1 and set(rows[0]) == set(producer) and
          rows[0]["defines"] == [{"name": CLIP, "value": "$backend.clipY"}] and
          not any(p["asset"] == SECONDARY for p in spec["programs"]), "Unexpected SSR catalog")
    return ({**spec, "programs": [ray]}, {**spec, "programs": [producer, rows[0]]},
            {**spec, "programs": [dict(ray, asset=SECONDARY)]})


def bindings(raw):
    version, count = struct.unpack_from("<2I", raw)
    check(version == 1 and 0 < count <= 256, "Unsupported reflected binding table")
    offset, active = 8, {}
    for _ in range(count):
        length, = struct.unpack_from("<I", raw, offset)
        check(0 < length <= len(raw)-offset-20, "Malformed reflected binding")
        name = raw[offset+4:offset+4+length].decode("utf8")
        space, slot, kind, size = struct.unpack_from("<4I", raw, offset+4+length)
        check((space, slot) not in active and size > 0, "Duplicate or empty reflected descriptor")
        active[space, slot] = (name, kind, size)
        offset += length+20
    check(offset < len(raw), "Missing stage signature")
    return active, raw[offset:]


def compatible(control, candidate, secondary=False):
    check(control[:2] == candidate[:2] and candidate[2] and control[2] != candidate[2],
          "Unchanged code, key or permutation drift")
    allowed, signature = bindings(control[3])
    active, actual = bindings(candidate[3])
    if not secondary:
        check(control[3] == candidate[3], "Paired producer or resolve reflection drift")
    if secondary:
        # Already present in the all-ray layout for hit shaders. Some modes
        # can dead-strip other inputs. Never admit a different type or count.
        allowed[0, 10] = ("GITextures", 4, 256)
        check(all((0, k) in active for k in (1, 6, 10, 778)), "Incomplete stage readback")
    check(signature == actual and all(allowed.get(k) == v for k, v in active.items()),
          "Changed stage signature or descriptor ABI")


def roles(programs, target):
    def field(value):
        return struct.pack("<I", len(value))+value.encode("ascii")
    names = {}
    for k, program in programs.items():
        if program[0].startswith(field(SSR)+field("PSResolve")):
            check(program[1] == struct.pack("<I", 1)+field(CLIP)+field("1" if target == "Vulkan" else "0"),
                  "Wrong clip-Y permutation")
            names["resolve"] = k
        else:
            check(engine.identity(program) == "producer", "Wrong surface export")
            names["producer"] = k
    check(len(names) == len(programs) == 2, "Duplicate shader role")
    return names


def check_package(stock, shaders, changed, primary, producer, resolve, extra):
    check(len({primary, producer, resolve, extra}) == 4 and {primary, producer, resolve} <= stock.keys() and
          extra not in stock and set(shaders) == set(stock) | {extra} and set(changed) == {producer, resolve, extra} and
          {k: v for k, v in shaders.items() if stock.get(k) != v} == changed, "Unexpected hybrid package delta")


def main(tag, backend):
    root = HOME/tag
    check(__debug__ and Path.cwd() == ROOT and HOME.resolve() == HOME and not os.path.lexists(root) and
          re.fullmatch("[a-z][a-z0-9-]{0,36}", tag) and backend in ("dx12", "vulkan"), "Expected new local tag")
    root.mkdir(parents=True)
    report = dict(schema=SCHEMA, passed=False, backend=backend, arms={})
    try:
        target = "DX12" if backend == "dx12" else "Vulkan"
        fixture = TREE/"Tests/Fixtures/Gfx25CandidateShaders"/target
        source = root/"source"
        report["coatMaterials"], pins = room_inputs()
        cpp = ROOT/"Source/Runtime/Render/Private/Pipelines/RayTracingPipelines.cpp"
        layout = cpp.read_text(encoding="utf-8-sig").split('bindings.debugName = layered ?', 1)[0]
        layout = layout[layout.rindex("RHIDescriptorSetLayoutDesc bindings;"):]
        check("const auto visibility = RHIShaderStage::AllRayTracing;" in layout and
              "bindings.AddBinding(10, RHIBindingType::SampledTexture, visibility, 256);" in layout,
              "Missing texture array in all-ray layout")
        files = [Path(__file__).resolve(), Path(engine.__file__), Path(pilot.__file__), Path(base.__file__),
                 GI/"catalog_parity.py", GI/"probes.py", GI/"room.py", cpp, COOK, *COOK.parent.glob("*.dll")]
        stock = report["stock"] = inventory(fixture)
        original = report["originalSources"] = inventory(SOURCE)
        check(SECONDARY not in original and BODY in original, "Expected stock shaders and hybrid include")
        pins.update({p: sha(p) for p in files})
        pins.update({SOURCE/k: h for k, h in original.items()})
        shutil.copytree(SOURCE, source)
        check(inventory(source) == original, "Incomplete shader source copy")
        specs = selection(json.loads((source/"Programs.rvxshadercatalog.json").read_bytes()), target)
        catalogs = [root/(k+".rvxshadercatalog.json") for k in ("primary", "pair", "secondary")]
        for catalog, spec in zip(catalogs, specs, strict=True):
            write(catalog, spec)
            pins[catalog] = sha(catalog)
        ray = pilot.compile_one(root, catalogs[0], target, "primary")
        primary = ray.relative_to(root/"primary").as_posix()
        control = parts(ray, target)
        check(engine.identity(control) == "primary" and primary in stock and control == parts(fixture/primary, target),
              "Primary raygen drift")
        fresh = base.compile_pair(root, target, catalogs[1], "control")
        before = {k: parts(p, target) for k, p in fresh.items()}
        names = roles(before, target)
        check(all(k in stock and v == parts(fixture/k, target) for k, v in before.items()) and
              inventory(source) == original, "Default producer or resolve differs from fixture")
        expected = report["privateSources"] = dict(original)
        for asset, patch in ((DEFERRED, engine.enable), (SSR, route)):
            path = source/asset
            path.write_bytes(patch(path.read_bytes()))
            expected[asset] = sha(path)
        pair = base.compile_pair(root, target, catalogs[1], "candidate")
        check(pair.keys() == fresh.keys(), "Program keys changed")
        for k, p in pair.items():
            compatible(before[k], parts(p, target))
        report.update(primary=primary, **names)
        codes = set()
        for arm, mode in MODES.items():
            folder = root/arm
            local, package = folder/"source", folder/"Shaders"
            shutil.copytree(source, local)
            (local/SECONDARY).write_text(shader((local/RAY).read_text(encoding="utf-8-sig"), arm),
                                         encoding="utf8", newline="\n")
            private = {**expected, SECONDARY: sha(local/SECONDARY)}
            path = pilot.compile_one(folder, catalogs[2], target, "secondary")
            extra = path.relative_to(folder/"secondary").as_posix()
            check(extra not in stock and report.setdefault("extra", extra) == extra and inventory(local) == private,
                  "Unexpected secondary key or inputs")
            secondary = base.original_asset(parts(path, target))
            compatible(control, secondary, secondary=True)
            check(secondary[2] not in codes, "Hybrid mode did not change bytecode")
            codes.add(secondary[2])
            shutil.copytree(fixture, package)
            programs = {**pair, extra: path}
            for k, p in programs.items():
                shutil.copyfile(p, package/k)
            changed = {k: sha(p) for k, p in programs.items()}
            row = report["arms"][arm] = dict(mode=mode, shaders=inventory(package), changed=changed,
                                            secondarySource=private[SECONDARY])
            check_package(stock, row["shaders"], changed, primary, extra=extra, **names)
        report["pins"] = {p.relative_to(ROOT).as_posix(): h for p, h in pins.items()}
        check(inventory(SOURCE) == original and inventory(source) == expected and inventory(fixture) == stock and
              all(sha(p) == h for p, h in pins.items()) and
              all(inventory(root/k/"Shaders") == v["shaders"] for k, v in report["arms"].items()),
              "Changed hybrid inputs or package")
        report["passed"] = True
        print("Verified", target, list(report["arms"]), flush=True)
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
