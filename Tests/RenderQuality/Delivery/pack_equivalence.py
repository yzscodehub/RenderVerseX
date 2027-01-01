"""Compare two ordinary Gather controls and one scheduling trial on the same native backend."""
import argparse
from itertools import combinations
import json
from pathlib import Path
import re
import struct

import numpy as np

import adaptive_capture as capture
import gather_rejections as rejections
import gi_stages as linear
import gorge_sampling as audit
from matrix import checked_bytes, digest, expect, parse, require, uint
import scene_ray_programs as programs
import scene_transport as scene
import screen_programs as shaders
import station_repeat as repeat


ROLES = ("reference", "repeat", "trial")
PAIRS = tuple(combinations(ROLES, 2))
SHOTS = ("hero-room", "hero-station", "hero-gorge", "hero-bistro", "window")
HOST = scene.EXE.relative_to(scene.BUILD).as_posix()
BAD = capture.first.BAD_EVIDENCE + (struct.error,)


def fingerprint(value):
    return digest(json.dumps(value, sort_keys=True, separators=(",", ":"), allow_nan=False).encode())


def loader(name, raw, program, platform):
    """Recompute ShaderArtifact.cpp's outer request hash, including canonical macro pairs."""
    backend = {"DX12": 3, "Vulkan": 4}[platform]
    version, endian, size, api, stage, flags = struct.unpack_from("<6I", raw, 8)
    total, abi, key = struct.unpack_from("<3Q", raw, 32)
    require(raw[:8] == b"RVXSHD2\0" and (version, endian, size, api, flags, total, abi) ==
            (2, 0x01020304, 200, backend, 0, len(raw), 17) and not any(raw[136:200]),
            "Wrong loader header "+name)
    # ShaderArtifact.cpp IsSingleShaderStage, with RHIShaderStage::All covering bits 0..13.
    require(stage != 0 and (stage & (stage-1)) == 0 and (stage & ~0x3fff) == 0,
            "Invalid shader stage "+name)
    for field in (72, 88, 104, 120):
        start, length = struct.unpack_from("<QQ", raw, field)
        require(start == size and length, "Invalid section layout "+name)
        size += length
    require(size == total, "Invalid shader length "+name)
    defines = program["defines"]
    require(defines == sorted(defines) and len({k for k, _ in defines if k}) == len(defines),
            "Non-canonical shader macros "+name)

    def field(text):
        data = text.encode()
        return struct.pack("<I", len(data))+data

    request = field(program["asset"])+field(program["entry"])+struct.pack("<III", backend, stage, len(defines))
    for k, v in defines:
        request += field(k)+field(v)
    h = 0xcbf29ce484222325
    for byte in request:
        h = ((h ^ byte)*0x100000001b3) & 0xffffffffffffffff
    require(h == key and name == (shaders.FIXTURES/platform/platform/f"{h:016x}.rvxshader").as_posix(),
            "Wrong outer permutation key or path "+name)


def archive(product, api):
    root = Path(product["archive"])
    pins = parse(checked_bytes(root/"index.json", product["archiveSha256"]))["files"]
    require(len(pins) == 353 and pins[HOST] == product["executableSha256"], "Incomplete archive or changed host")
    platform = scene.history.BACKENDS[api]
    # first.product re-hashes all files. scene_inventory checks the payload digest and
    # exact stage, export, target, ABI and key on the SceneGI libraries on each side.
    stages = programs.scene_inventory(root, pins, platform)
    require(len(stages) == 170, "Missing runtime programs")
    for name, item in stages.items():
        loader(name, checked_bytes(root/name, pins[name]), item, platform)
    return pins, stages


def program_delta(before, after):
    require(before.keys() == after.keys() and len(before) == 170, "Different runtime entry paths")
    changed, other = {}, []
    for name, x in before.items():
        y = after[name]
        fields = ("asset", "entry", "target", "export", "defines", "keySha256", "permutationSha256", "reflectionSha256")
        expect(y, **{k: x[k] for k in fields})
        if x["asset"] == shaders.GATHER:
            expect(x, target="lib_6_3", export=x["entry"], defines=[])
            require(x["codeSha256"] != y["codeSha256"] and x["runtimeIdentity"] != y["runtimeIdentity"],
                    "Unchanged Gather export "+name)
            changed[name] = dict(entry=x["entry"], before=x["codeSha256"], after=y["codeSha256"],
                                 key=x["keySha256"], permutation=x["permutationSha256"], reflection=x["reflectionSha256"])
        else:
            expect(y, codeSha256=x["codeSha256"], runtimeIdentity=x["runtimeIdentity"])
            if x["containerSha256"] != y["containerSha256"]:
                other.append(name)
    require(len(changed) == 4 and {p["entry"] for p in changed.values()} == shaders.ENTRIES and
            all(len({p[k] for p in changed.values()}) == 1 for k in ("before", "after")), "Mixed Gather library")
    return dict(changed=changed, unchanged=166, containerOnly=sorted(other))


def compare_archives(a, b, identical):
    (left, old), (right, new) = a, b
    require(len(left) == 353 and left.keys() == right.keys(), "Changed archive inventory")
    packages = {path: v for path, v in left.items() if path.startswith("Samples/") and path != HOST}
    require(len(packages) == 8 and left[HOST] == right[HOST] and all(right[k] == v for k, v in packages.items()),
            "Host, asset catalog or manifest changed")
    if identical:
        require(left == right, "The two control archives are not byte-identical")
        delta = programs.identical(old, new)
    else:
        delta = program_delta(old, new)
    return dict(passed=True, byteIdentical=left == right, packages=packages, host=left[HOST], programs=delta)


def materials(report):
    d = report["renderDiagnostics"]
    frame = uint(report, "presentedFrameSequence", minimum=1)
    expect(d, materialUsedFallback=False, opaqueMaterialFallbackBindingCount=0,
           transparentMaterialFallbackBindingCount=0, presentedMaterialBindingsAvailable=True,
           presentedMaterialBindingsOverflow=False)
    bindings = d["presentedMaterialBindings"]
    require(isinstance(bindings, list) and bindings, "No presented material bindings")
    local = ("frameSequence", "presentationSequence", "contentRevision")
    content, revisions = [], []
    for item in bindings:
        expect(item, fallbackUsed=False, frameSequence=frame, presentationSequence=frame)
        for key in ("materialSlot", "materialGeneration", "descriptorContentKey", "descriptorRevision",
                    "parameterLayoutHash", "contentRevision"):
            uint(item, key, minimum=1)
        for key in ("featureMask", "textureEntryCount", "shadingModel"):
            uint(item, key)
        require(isinstance(item["surfacePathEligibility"], str) and item["surfacePathEligibility"], "Missing material path")
        content.append({key: value for key, value in item.items() if key not in local})
        revisions.append(item["contentRevision"])
    return dict(count=len(bindings), orderedContentSha256=fingerprint(content), contentRevisions=revisions,
                fullMetadataSha256=fingerprint(bindings))


def read(prefix, api, shot, ledger, product):
    run = f"{prefix}-{shot}-{capture.BASE}-{api}"
    state, log = capture.capture(run, api, shot, capture.BASE, ledger, product)
    root = scene.CAPTURES/run
    name = capture.SHOTS[shot]
    sample = parse(checked_bytes(root/(name+"-deferred.json"), state["reportSha256"]))
    state["finalMaterials"] = materials(sample)
    rows = state["frames"]
    final = rows[-1]
    expect(state["finalFrameIdentity"], frameSequence=final["frameSequence"],
           sceneRevision=final["sourceSceneRevision"], configurationRevision=final["configurationRevision"],
           surfaceGeneration=final["surfaceGeneration"])
    expect(state["finalViewIdentity"], sceneRuntimeId=final["sceneRuntimeId"],
           cameraEntityPacked=final["cameraIdentity"], subViewIndex=0, role="main")
    ticks = audit.TICKS if shot == "window" else (118, 119, 120)
    bound = rejections.bind(log, rows, state["deterministicSeed"], ticks)
    for row, evidence in zip(rows, bound, strict=True):
        for key in repeat.ORDER:
            uint(row, key, minimum=0 if key == "transparentOrderHash" and not row["transparentDraws"] else 1)
        expect(row, fallbackReasons=evidence["reasons"])
        row["samplingPhase"] = evidence["seed"]
        row["effectTick"] = evidence["effectTick"]
        row["physical"] = work(row)
    return state, linear.decode(log, rows)


def work(row):
    stats, gi = row["sceneGI"], row["diffuseGI"]
    frame = uint(row, "frameSequence", minimum=1)
    expect(gi, historySampled=True, historyCommitted=True, frameSequence=frame, historyFrameSequence=frame)
    require("transmissionSegments" in gi, "Unobserved Gather transmission count")
    return dict(capture.work(row), shadowTruncated=stats["shadowTruncated"],
                reflectedRays=gi["reflectedRays"], invalidSamples=gi["invalidSamples"], failureMask=gi["failureMask"])


def differences(x, y, keys):
    return {k: [x[k], y[k]] for k in audit.differences(x, y, keys)}


def compare_frame(a, b, x, y, before, after):
    inputs = audit.matched_frame(x, y) + audit.differences(x, y, repeat.IDENTITY)
    order = differences(x, y, repeat.ORDER)
    phase = differences(x, y, ("effectTick", "samplingPhase", "sceneGISamples", "sceneGISamplingFlags"))
    p, q = (t["sceneGI"]["sampling"] for t in (x, y))
    masks = differences(p, q, (*audit.CANDIDATES, "version", "flags", "samples"))
    rejection = differences(x["fallbackReasons"], y["fallbackReasons"], rejections.REASONS)
    left, right = work(x), work(y)
    require(left.keys() == right.keys(), "Different Gather counter schema")
    changed = differences(left, right, left)
    checks = dict(frame=not inputs, order=not order, phase=not phase, masks=not masks, reasons=not rejection,
                  physicalWork=not changed, exercised=min(left["activeProbes"], right["activeProbes"],
                                                         left["fallbackReceivers"], right["fallbackReceivers"]) > 0)
    stages = {}
    for k in linear.STAGES:
        old, new = x["linear"][k], y["linear"][k]
        delta = linear.changed_tiles(before[k], after[k])
        same = old["plane"] == new["plane"]
        require((old["grid"] == new["grid"]) == (delta["changedTiles"] == 0) and
                (not same or not delta["changedTiles"]), "Inconsistent plane/grid evidence "+k)
        checks[k] = same
        stages[k] = dict(planeExact=same, **delta)
    src, dst = audit.read_rgb(a, x), audit.read_rgb(b, y)
    require(all(int(im.max())-int(im.min()) > 16 for im in (src, dst)), "Empty or flat display capture")
    rgb = np.abs(dst.astype(np.int16)-src)
    touched = rgb.any(axis=2)
    pixels = int(touched.sum())
    checks["rgb8"] = pixels == 0
    require((x["imageSha256"] == y["imageSha256"]) == checks["rgb8"], "Inconsistent RGB8 digest")
    start = int(touched.argmax())
    return dict(tick=x["tick"], localSequences=[x["frameSequence"], y["frameSequence"]],
                changedFrame=inputs, changedOrder=order, changedPhase=phase, changedMasks=masks,
                changedReasons=rejection, changedWork=changed, stages=stages, differentPixels=pixels,
                maxChannel=int(rgb.max()), meanAbsolute=float(rgb.mean()),
                firstPixel=[start % src.shape[1], start // src.shape[1]] if pixels else None,
                firstChangedPlane=next((k for k in (*linear.STAGES, "rgb8") if not checks[k]), None),
                firstDifference=next((k for k, ok in checks.items() if not ok), None),
                checks=checks, passed=all(checks.values()))


def compare(left, right, control):
    (a, ga), (b, gb) = left, right
    repeat.independent((a, b))
    issues = audit.matched_inputs(a, b)
    if not control:
        issues = [k for k in issues if k not in ("shaderInventorySha256", "shaderFixtureSha256")]
    issues.extend(audit.differences(a, b, ("passes", "deterministicSeed", "finalViewIdentity")))
    x, y = a["finalMaterials"], b["finalMaterials"]
    issues.extend("finalMaterials."+k for k in audit.differences(x, y, ("count", "orderedContentSha256")))
    frames = [compare_frame(a, b, u, v, p, q) for u, v, p, q in zip(a["frames"], b["frames"], ga, gb, strict=True)]
    require(len(frames) == 3, "Missing corresponding Gather frame")
    first = next((dict(tick=f["tick"], field=f["firstDifference"]) for f in frames if not f["passed"]), None)
    return dict(reference=a["run"], trial=b["run"], inputDifferences=issues, comparable=not issues and
                all(f["checks"][k] for f in frames for k in ("frame", "order", "phase", "exercised")),
                contentRevisionsExact=x["contentRevisions"] == y["contentRevisions"],
                fullMaterialMetadataExact=x["fullMetadataSha256"] == y["fullMetadataSha256"],
                firstDifference=dict(tick=None, field=issues[0]) if issues else first, frames=frames,
                passed=not issues and first is None)


def error(exc):
    return f"{type(exc).__name__}: {exc}"


def collect(result):
    api = result["backend"]
    require(api in scene.APIS and len({result[k] for k in ROLES}) == 3 and
            all(re.fullmatch("[A-Za-z0-9][A-Za-z0-9-]*", result[k]) for k in ROLES), "Wrong comparison labels")
    ledger = parse(checked_bytes(scene.ROOT/"feature_list.json"))
    products, archives = {}, {}
    for role in ROLES:
        try:
            product = products[role] = capture.first.product(result[role], api, ledger)
            result["archives"][role] = product
            archives[role] = archive(product, api)
        except BAD as exc:
            result["errors"].append(f"{role} archive: {error(exc)}")
    for x, y in PAIRS:
        key = x+"-"+y
        try:
            require(x in archives and y in archives, "Missing validated archive")
            result["isolation"][key] = compare_archives(archives[x], archives[y], y == "repeat")
        except BAD as exc:
            result["isolation"][key] = dict(passed=False, error=error(exc))
            result["errors"].append(f"{key}: {error(exc)}")

    observed = []
    for shot in SHOTS:
        entries = {}
        info = result["shots"][shot] = dict(observations={}, comparisons={}, passed=False)
        for role in ROLES:
            try:
                require(role in products, "No registered product")
                state, grids = entries[role] = read(result[role], api, shot, ledger, products[role])
                observed.append(state)
                info["observations"][role] = state
            except BAD as exc:
                result["errors"].append(f"{shot} {role}: {error(exc)}")
        for x, y in PAIRS:
            key = x+"-"+y
            try:
                require(x in entries and y in entries, "Missing launch evidence")
                pair = compare(entries[x], entries[y], y == "repeat")
                pair["archiveMatch"] = result["isolation"][key]["passed"]
                pair["comparable"] &= pair["archiveMatch"]
                pair["passed"] &= pair["archiveMatch"]
                info["comparisons"][key] = pair
            except BAD as exc:
                info["comparisons"][key] = dict(passed=False, comparable=False, frames=[], error=error(exc))
                result["errors"].append(f"{shot} {key}: {error(exc)}")
        info["passed"] = all(p["passed"] for p in info["comparisons"].values())
    repeat.independent(observed)
    require(len({r["sourceCommit"] for r in observed}) <= 1, "Multiple source commits")
    for role, product in products.items():
        require(capture.first.product(result[role], api, ledger) == product, "Changed archive "+role)
    for x, y in PAIRS:
        key = x+"-"+y
        pairs = [s["comparisons"][key] for s in result["shots"].values()]
        frames = [f for pair in pairs for f in pair["frames"]]
        result["summary"][key] = dict(
            comparedFrames=len(frames), comparableShots=sum(p["comparable"] for p in pairs),
            failedShots=[k for k, v in result["shots"].items() if not v["comparisons"][key]["passed"]],
            differentPixels=sum(f["differentPixels"] for f in frames) if frames else None,
            changedFrames={k: sum(not f["checks"][k] for f in frames) for k in (frames[0]["checks"] if frames else ())},
            fullMaterialMetadataExact=all(p["fullMaterialMetadataExact"] for p in pairs) if len(frames) == 15 else None,
            contentRevisionsExact=all(p["contentRevisionsExact"] for p in pairs) if len(frames) == 15 else None,
            passed=all(p["passed"] for p in pairs))
    result["evidenceComplete"] = not result["errors"] and len(observed) == 15 and all(
        p["comparedFrames"] == 15 for p in result["summary"].values())
    result["passed"] = result["evidenceComplete"] and all(s["passed"] for s in result["shots"].values())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for role in ROLES:
        parser.add_argument("--"+role, required=True)
    parser.add_argument("--backend", required=True, choices=scene.APIS)
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    result = dict(schema="RVX.GatherScheduleEquivalence.v1", backend=args.backend, archives={}, isolation={},
                  shots={}, summary={}, errors=[], diagnosticOnly=True, visualApproval=False,
                  performanceQualification=False, evidenceComplete=False, passed=False,
                  scope="Three independent launches per shot. Exact five RGBA16F planes and PPM pixels, "
                        "submission order, counters, sampling phase and final presented material content. "
                        "Ordinary Gather has no per-pixel adaptive map. Counts cannot prove rank ownership. "
                        "Absolute frame, draw-plan and exposure chain identifiers are local to each launch. "
                        "Material contentRevision is assigned by the resource registry during publication. "
                        "Local revision and full binding metadata equality are reported separately from ordered "
                        "descriptor and slot content. No timing, convergence or visual approval.",
                  **{role: getattr(args, role) for role in ROLES})
    with args.output.open("x", encoding="utf8") as out:
        try:
            collect(result)
        except BAD as exc:
            result["errors"].append(error(exc))
        json.dump(result, out, indent=2, allow_nan=False)
        out.write("\n")
    for key, summary in result["summary"].items():
        print(key, summary)
    if not result["passed"]:
        print(result["errors"])
        raise SystemExit(1)


if __name__ == "__main__":
    main()
