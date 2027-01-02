"""Ablate trace texel selection and precise SSR geometry on a verified Vulkan package."""
import argparse
import importlib.util
import json
import os
from pathlib import Path
import re
import shutil
import struct

HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location("specular_cook", HERE.parent/"cook.py")
cook = importlib.util.module_from_spec(spec)
spec.loader.exec_module(cook)
ROOT, HOME, SSR = cook.ROOT, cook.HOME, cook.SSR
check, sha, inventory, write = cook.check, cook.sha, cook.inventory, cook.write
once = cook.hybrid.base.once
SCHEMA = "RVX.PathReference.RouteVariants.v1"
VARIANTS = ("integer", "precise", "combined")
ENTRIES = ("PSHiZBase", "PSHiZReduce", "PSTrace", "PSResolve")
TARGET = "Vulkan"


def integer(text):
    # The trace buffer is either full size or ceil(render extent / 2) on
    # each axis. Evaluate the scaled texel center in integers; never snap
    # the continuous UV used by world reconstruction or traversal.
    helper = """uint RVX_RoutePixel(uint texel, uint fullSize, uint traceSize)
{
    texel = min(texel, traceSize - 1u);
    if (traceSize == fullSize) return texel;
    const uint center = 2u * texel + 1u;
    if (fullSize == 2u * traceSize) return min(center, fullSize - 1u);
    // Odd extent. The product fits uint for the supported 2D image sizes.
    return min((center * fullSize) / (2u * traceSize), fullSize - 1u);
}

uint2 RVX_RouteReceiver(uint2 texel, uint2 fullSize, uint2 traceSize)
{
    return uint2(RVX_RoutePixel(texel.x, fullSize.x, traceSize.x),
                 RVX_RoutePixel(texel.y, fullSize.y, traceSize.y));
}

"""
    anchor = "SSRTraceOutput PSTrace(FullscreenInput input)"
    text = once(text, anchor, helper+anchor)
    text = once(text, "const uint2 sourcePixel = RVX_TexelFromUV(uv, renderExtent);",
                "const uint2 sourcePixel = RVX_RouteReceiver(tracePixel, renderExtent, traceExtent);")
    return once(text, "const uint2 candidateFullPixel =\n                RVX_TexelFromUV(candidateUV, renderExtent);",
                "const uint2 candidateFullPixel =\n                RVX_RouteReceiver(candidate, renderExtent, traceExtent);")


def precise(text):
    # Only qualify numeric sinks of the geometric calculation. Exclude the
    # confidence policy, material response, lighting and filtering weights.
    ranges = (
        ("float3 RVX_SafeNormalize(", "bool RVX_IsFiniteNonZeroRadiance(", "lengthSquared"),
        ("float3 RVX_DecodeOctNormal(", "uint2 RVX_TexelFromUV(", "folded normal ndc world"),
        ("float2 RVX_ProjectUV(", "float3 RVX_ReconstructNormal(", "clip ndc uv"),
        ("float PSHiZBase(", "float PSHiZReduce(", "uv depth"),
        ("float RVX_SolveBoundaryTravel(", "float RVX_ConfirmedSSRHitConfidence(", "denominator"),
        ("SSRTraceOutput PSTrace(", "float RVX_ProbeInfluence(",
         "uv world normal incident rayDirection fineStep rayOrigin rayClipOrigin rayClipDirection uvDirection "
         "frontTravel travel hitUV hitDistance sampleWorld sampleUV cellSelectionUV xBoundaryTravel yBoundaryTravel "
         "boundaryUV cellExitTravel sceneDepth cellExitWorld maximumRayDepth entryRayDepth front back candidate "
         "candidateWorld candidateUV candidateSceneDepth candidateRayDepth refinedWorld refinedUV refinedSceneDepth "
         "refinedDelta"),
        ("void RVX_ResolveScreenSpaceSample(", "float3 RVX_SampleLocalProbe(",
         "tracePosition traceBaseFloat traceFraction receiverViewDepth depthTolerance candidateUV depthDelta"),
        ("SSRResolveOutput PSResolve(", "    float3 screenSpaceRadiance =", "uv depth world normal viewDirection reflectionDirection"),
    )
    for start, end, fields in ranges:
        a = text.index(start)
        b = text.index(end, a)
        region = text[a:b]
        for name in fields.split():
            pattern = rf"(?m)^( +(?:const )?)(float[234]? {name}\s*=)"
            region, count = re.subn(pattern, r"\1precise \2", region)
            check(count == (2 if name == "boundaryUV" else 1), "Unexpected geometry variable "+name)
        text = text[:a]+region+text[b:]
    # The returned expressions have no named intermediate for precise.
    for name, kind, expression in (
            ("routeDepth", "float", """max(0.0, dot(world - CameraPosition.xyz,
                        RVX_SafeNormalize(CameraForward.xyz,
                                          float3(0.0, 0.0, -1.0))))"""),
            ("routeUV", "float2", "(float2(min(texel, safeExtent - 1u)) + 0.5) /\n        float2(safeExtent)"),
            ("routeTravel", "float", "(targetNDC * clipOrigin.w - originComponent) / denominator")):
        text = once(text, "return "+expression+";",
                    f"const precise {kind} {name} = {expression};\n    return {name};")
    return text


def shader(text, variant):
    check(variant in VARIANTS and "RVX_RoutePixel(" not in text and "const precise " not in text and
          text.count("confidence = RVX_CoatScreenConfidence(") == 1 and text.count("#define RVX_HYBRID_COAT_ROUTE 1") == 1,
          "Expected original paired confidence resolve")
    if variant in ("integer", "combined"):
        text = integer(text)
    return precise(text) if variant in ("precise", "combined") else text


def selection(doc, entries):
    rows = [r for r in doc["programs"] if r["asset"] == SSR and r["entry"] in entries and TARGET in r["backends"]]
    check(len(rows) == len(entries) and {r["entry"] for r in rows} == set(entries) and
          all(r["stage"] == "Pixel" and r["defines"] == [{"name": cook.hybrid.CLIP, "value": "$backend.clipY"}]
              for r in rows), "Unexpected Vulkan SSR catalog")
    return {**doc, "programs": rows}


def identity(program):
    key, permutation, code, reflection = program
    field = cook.field
    entries = [e for e in ENTRIES if key == field(SSR)+field(e)+field("ps_6_0")+field(e)]
    check(len(entries) == 1 and permutation == struct.pack("<I", 1)+field(cook.hybrid.CLIP)+field("1") and
          code and reflection, "Expected one Vulkan clip-Y pixel entry")
    return entries[0]


def no_contraction(code):
    # SPIR-V OpDecorate <id> NoContraction. Do not infer compiler behavior
    # solely from the source qualifier, or count arbitrary operand bytes.
    words = struct.unpack("<"+"I"*(len(code)//4), code)
    check(len(words) >= 5 and words[0] == 0x07230203, "Expected SPIR-V")
    offset, count = 5, 0
    while offset < len(words):
        size, op = words[offset] >> 16, words[offset] & 0xffff
        check(0 < size <= len(words)-offset, "Malformed SPIR-V instruction")
        if op == 71 and size == 3 and words[offset+2] == 42:
            count += 1
        offset += size
    return count


def check_package(stock, shaders, changed, programs, variant):
    check(variant in VARIANTS and set(programs) == set(ENTRIES) and len(set(programs.values())) == 4 and
          set(programs.values()) <= stock.keys(), "Incomplete SSR identities")
    allowed = {programs["PSTrace"], programs["PSResolve"]}
    if variant != "integer":
        allowed.add(programs["PSHiZBase"])
    check(shaders.keys() == stock.keys() and programs["PSTrace"] in changed and changed.keys() <= allowed and
          {k: v for k, v in shaders.items() if stock[k] != v} == changed, "Unexpected route package delta")


def inputs(package):
    check(re.fullmatch("[a-z][a-z0-9-]{0,36}", package), "Expected a Reference package tag")
    folder = HOME/package
    receipt = folder/"result.json"
    check(all(p.resolve(strict=True) == p for p in (receipt, folder/"source", folder/"Shaders")), "Redirected input")
    proof = json.loads(receipt.read_bytes())
    check(proof["schema"] == cook.SCHEMA and proof["passed"] is True and proof["backend"] == "vulkan" and
          proof["sources"] == inventory(folder/"source") and proof["shaders"] == inventory(folder/"Shaders") and
          proof["stock"] == inventory(cook.TREE/"Tests/Fixtures/Gfx25CandidateShaders"/TARGET), "Unverified paired source")
    cook.check_package(proof["stock"], proof["shaders"], proof["changed"],
                       *(proof[k] for k in ("primary", "producer", "resolve", "extra", "filter")))
    pins = {ROOT/k: v for k, v in proof["pins"].items()}
    for p in (receipt, Path(__file__).resolve(), Path(cook.__file__), cook.hybrid.COOK):
        pins.setdefault(p, sha(p))
    check(all(p.is_relative_to(ROOT) and p.resolve(strict=True) == p and sha(p) == h for p, h in pins.items()),
          "Changed cook inputs")
    return folder, proof, pins


def compile_entries(folder, catalog, entries):
    if len(entries) == 1:
        path = cook.hybrid.pilot.compile_one(folder, catalog, TARGET, entries[0])
        paths = {path.relative_to(folder/entries[0]).as_posix(): path}
    else:
        paths = cook.hybrid.base.compile_pair(folder, TARGET, catalog, entries[0])
    results = {}
    for k, p in paths.items():
        entry = identity(cook.parts(p, TARGET))
        check(entry in entries and entry not in results, "Foreign or repeated program")
        results[entry] = (k, p)
    check(set(results) == set(entries), "Missing shader")
    return results


def main(tag, package):
    root = HOME/tag
    check(__debug__ and ROOT == Path.cwd() and HOME.resolve(strict=True) == HOME and
          re.fullmatch("[a-z][a-z0-9-]{0,36}", tag) and not os.path.lexists(root), "Expected fresh Reference tag")
    installed, proof, pins = inputs(package)
    stock, source = proof["shaders"], installed/"source"
    root.mkdir()
    report = dict(schema=SCHEMA, passed=False, backend="vulkan", package=package, stock=stock, variants={})
    try:
        spec = json.loads((source/"Programs.rvxshadercatalog.json").read_bytes())
        groups = (ENTRIES[:2], ENTRIES[2:], ENTRIES[:1])
        catalogs = {}
        for entries in groups:
            catalog = root/("-".join(entries)+".rvxshadercatalog.json")
            write(catalog, selection(spec, entries))
            pins[catalog] = sha(catalog)
            catalogs[entries] = catalog
        control = root/"control"
        shutil.copytree(source, control/"source")
        check(inventory(control/"source") == proof["sources"], "Incomplete control source")
        programs = report["programs"] = {}
        original = {}
        for entries in groups[:2]:
            for entry, (k, p) in compile_entries(control, catalogs[entries], entries).items():
                check(k in stock and cook.parts(p, TARGET) == cook.parts(installed/"Shaders"/k, TARGET),
                      "Fresh control differs from installed "+entry)
                programs[entry] = k
                original[entry] = cook.parts(p, TARGET)
                pins[p] = sha(p)
        check(programs["PSResolve"] == proof["resolve"], "Foreign confidence resolve")
        counts = report["controlNoContraction"] = {k: no_contraction(v[2]) for k, v in original.items()}
        for variant in VARIANTS:
            folder = root/variant
            local = folder/"source"
            shutil.copytree(source, local)
            check(inventory(local) == proof["sources"], "Incomplete variant source")
            path = local/SSR
            path.write_text(shader(path.read_text(encoding="utf-8-sig"), variant), encoding="utf8", newline="\n")
            pins[path] = sha(path)
            expected = {**proof["sources"], SSR: pins[path]}
            package_root = folder/"Shaders"
            shutil.copytree(installed/"Shaders", package_root)
            active = (groups[1],) if variant == "integer" else groups[1:]
            changed, changed_entries, decorations = {}, [], dict(counts)
            for entries in active:
                for entry, (k, p) in compile_entries(folder, catalogs[entries], entries).items():
                    before, after = original[entry], cook.parts(p, TARGET)
                    check(programs[entry] == k and before[:2] == after[:2] and before[3] == after[3],
                          "Key, permutation or reflection drift: "+entry)
                    decorations[entry] = no_contraction(after[2])
                    pins[p] = sha(p)
                    if before[2] != after[2]:
                        shutil.copyfile(p, package_root/k)
                        changed[k] = pins[p]
                        changed_entries.append(entry)
            shaders = inventory(package_root)
            check_package(stock, shaders, changed, programs, variant)
            check(inventory(local) == expected and
                  (variant == "integer" or decorations["PSTrace"] > counts["PSTrace"]), "Unverified precise traversal")
            report["variants"][variant] = dict(shaders=shaders, changed=changed, sourceSha256=pins[path],
                                              changedEntries=changed_entries, noContraction=decorations)
            print(variant, changed_entries, decorations, flush=True)
        check(inventory(source) == inventory(control/"source") == proof["sources"] and
              inventory(installed/"Shaders") == stock and all(sha(p) == h for p, h in pins.items()) and
              all(inventory(root/v/"Shaders") == item["shaders"] for v, item in report["variants"].items()),
              "Route study inputs or output changed")
        report.update(passed=True, pins={p.relative_to(ROOT).as_posix(): h for p, h in pins.items()})
    except Exception as exc:
        report["failure"] = f"{type(exc).__name__}: {exc}"
        raise
    finally:
        write(root/"result.json", report)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--package", required=True)
    main(**vars(parser.parse_args()))
