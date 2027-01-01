"""Audit captured Northline transparency without changing the original strict verdict."""
import argparse
import itertools
import json
import math
from pathlib import Path
import re
import struct

import history_parity as history
import matrix
import scene_transport as scene
from matrix import checked_bytes, checksum, digest, expect, parse, require, uint
from scene_outliers import HOME, registered


NAME = "roadside-station"
STEM = NAME + "-deferred"
SHADERS = scene.BUILD / "Tests/Fixtures/Gfx25CandidateShaders/DX12"
TARGETS = (4273951589396556154, 16761634889707472568)
MASK = (1 << 64) - 1
MARK = "RVX_TRANSPARENT_DRAW"
KEY = ("priority", "depth", "object", "submesh", "material", "materialGen", "mesh", "meshGen",
       "primitive", "objectIndex")
LOCAL = ("object", "material", "materialGen", "mesh", "meshGen", "primitive", "objectIndex")
SIGNATURE = ("weighted", "priority", "depth", "world", "submesh", "first", "count", "base",
             "descriptor", "layout", "textures")
FIELDS = ("frame", "request", "ordinal", "source", "weighted", *KEY, "key", "descriptor", "layout",
          "textures", "first", "count", "base", "world")


def mix(words):
    # RenderDrawItem.cpp appends whole words, then finalizes once per key
    # and once for the ordered key vector (including its length).
    value = 1469598103934665603
    for word in words:
        value = ((value ^ word) * 1099511628211) & MASK
    value = ((value ^ (value >> 33)) * 0xff51afd7ed558ccd) & MASK
    value = ((value ^ (value >> 33)) * 0xc4ceb9fe1a85ec53) & MASK
    return value ^ (value >> 33)


def sort_key(draw):
    return mix(draw[k] for k in KEY)


def order_hash(candidates):
    return mix([len(candidates), *(sort_key(d) for d in candidates)])


def floating(bits):
    value, = struct.unpack("<f", struct.pack("<I", bits))
    require(math.isfinite(value), "Non-finite draw transform or depth")
    return value


def comparator(draw):
    priority = draw["priority"]
    if priority >= 1 << 31:
        priority -= 1 << 32
    return priority, -floating(draw["depth"]), *(draw[k] for k in KEY[2:])


def number(field, token):
    require(re.fullmatch(r"0|-?[1-9][0-9]{0,19}", token), "Malformed integer for " + field)
    value = int(token)
    if field == "base":
        require(-(1 << 31) <= value < 1 << 31, "Invalid base vertex")
    else:
        wide = field in ("frame", "request", "object", "key", "descriptor", "layout")
        require(0 <= value < 1 << (64 if wide else 32), "Out of range: " + field)
    return value


def parse_line(line):
    match = re.fullmatch(r"(?:\[[0-9]{2}:[0-9]{2}:[0-9]{2}\] \[RENDER\] \[debug\] )?"
                         + MARK + r" (.+)", line)
    require(match, "Malformed draw log prefix")
    tokens = match[1].split(" ")
    require(len(tokens) == len(FIELDS), "Incomplete or extended draw protocol")
    draw = {}
    for field, token in zip(FIELDS, tokens, strict=True):
        key, sep, value = token.partition("=")
        require(sep and key == field, "Unexpected draw field, expected " + field)
        if field == "world":
            draw[field] = [number(field, v) for v in value.split(",")]
            require(len(draw[field]) == 12, "Incomplete affine transform")
            for bits in draw[field]:
                floating(bits)
        else:
            draw[field] = number(field, value)
    floating(draw["depth"])
    require(draw["weighted"] in (0, 1) and draw["count"] > 0 and draw["count"] % 3 == 0 and
            draw["first"] + draw["count"] <= 1 << 32, "Invalid phase or indexed draw")
    require(draw["primitive"] == draw["objectIndex"] and draw["objectIndex"] < 160 and
            draw["meshGen"] and draw["materialGen"] and draw["object"], "Invalid draw identity")
    require(draw["key"] == sort_key(draw), "Incorrect transparent sort key")
    return draw


def material_map(bindings, frame):
    materials = {}
    for b in bindings:
        expect(b, frameSequence=frame, presentationSequence=frame, fallbackUsed=False)
        if b["surfacePathEligibility"] != "ForwardTranslucency":
            continue
        handle = uint(b, "materialSlot", 32), uint(b, "materialGeneration", 32, minimum=1)
        require(handle not in materials and uint(b, "shadingModel", 32) in (0, 3), "Ambiguous material")
        materials[handle] = dict(descriptor=uint(b, "descriptorContentKey", minimum=1),
                                 layout=uint(b, "parameterLayoutHash", minimum=1),
                                 textures=uint(b, "textureEntryCount", 32), weighted=int(b["shadingModel"] == 0))
    require(len(materials) == 8, "Incomplete Northline translucent material set")
    return materials


def verify_draws(log, frame, reported_hash, bindings):
    rows = [parse_line(line) for line in log.splitlines() if MARK in line]
    require(len(rows) == 26, f"Expected 26 transparent draws, got {len(rows)}")
    materials = material_map(bindings, frame)
    seen = set()
    for index, draw in enumerate(rows):
        expect(draw, frame=frame, request=1, ordinal=index, weighted=int(index < 24))
        handle = draw["material"], draw["materialGen"]
        require(handle in materials, "Draw uses an unreported material")
        expect(draw, **materials[handle])
        seen.add(handle)
    require(seen == materials.keys(), "Presented material not found in draws")
    require(len({r["priority"] for r in rows}) == 1, "Unexpected priority buckets")
    candidates = sorted(rows, key=lambda d: d["source"])
    require([d["source"] for d in candidates] == list(range(26)), "Repeated or missing candidate")
    require(all(comparator(a) < comparator(b) for a, b in itertools.pairwise(candidates)),
            "Candidates do not have strict engine ordering")
    require(rows == sorted(candidates, key=lambda d: -d["weighted"]), "Reordered draw within a stage")
    require(order_hash(candidates) == reported_hash, "Transparent order hash disagrees with source order")
    return rows


def stable(rows):
    return [[d[k] for k in SIGNATURE] for d in rows]


def compare(left, right):
    a, b = left["draws"], right["draws"]
    changed = []
    for i, (p, q) in enumerate(zip(a, b, strict=True)):
        delta = {k:[p[k], q[k]] for k in FIELDS if p[k] != q[k] and k != "frame"}
        if delta:
            changed.append(dict(ordinal=i, differences=delta))
    same = stable(a) == stable(b)
    same_source = [d["source"] for d in a] == [d["source"] for d in b]
    result = dict(left=left["runId"], right=right["runId"], sameExecutedSignatures=same,
                  sameSourceOrdinals=same_source, sameImage=left["imageSha256"] == right["imageSha256"],
                  sameOrderHash=left["orderHash"] == right["orderHash"], differences=changed)
    if not same or not same_source or result["sameOrderHash"]:
        return result
    # Change only fields actually observed to differ for a matched draw.
    # Do not recompute a replacement order by sorting the substituted keys.
    fields = [k for k in LOCAL if any(k in d["differences"] for d in changed)]
    def substitute(keys):
        modified = [dict(p, **{k:q[k] for k in keys if p[k] != q[k]}) for p, q in zip(a, b, strict=True)]
        return order_hash(sorted(modified, key=lambda d: d["source"]))
    replay = substitute(fields)
    result.update(changedLocalFields=fields, substitutedHash=replay,
                  singleFieldHashes={k:substitute([k]) for k in fields},
                  reproducedByObservedLocalChanges=bool(fields) and replay == right["orderHash"])
    return result


def read_capture(run, ledger, baseline, executable, *, archived=None):
    root = scene.CAPTURES / run
    study, pin = registered(root / "study.json", ledger, run)
    expect(study, **matrix.COMMON, schema="RVX.RealSceneStudy", runId=run,
           executableSha256=executable, sourceCommit=baseline["sourceCommit"], backend="dx12",
           showcaseProfile="realtime", captureTick=120, width=2560, height=1440, probe="none",
           roomGI=False, roomGIView="beauty", roomGISeed=None, roomExposureEV100=None,
           cookedShaderRoot=str(SHADERS), visualApproval=False)
    require(not set(study).intersection(("sceneGI", "sceneGISamples", "showcaseTour", "captureWindow",
            "renderBudgetMiB", "shaderRootOverride", "deferredInstancing", "instancingDisabled",
            "roomSettingsOverride", "roomGISsr")), "Unexpected capture overrides")
    if archived is None:
        require(len(study["results"]) == 1, "Expected a single Northline capture")
        inventory = digest(json.dumps(study["shaders"], separators=(",", ":")).encode())
        proof = history.check_shaders(study, SHADERS, dict(inventorySha256=inventory), False)
    else:
        proof = checksum(study["shaderFixtureSha256"], run)
        expect(archived, studySha256=pin, shaderFixtureSha256=proof, adapter=matrix.GPU)
    item, = [r for r in study["results"] if r["scene"] == NAME]
    data = history.read_frame(root, study, item, SHADERS, baseline, False)
    report = parse(checked_bytes(root / (STEM + ".json"), item["reportSha256"]))
    native = parse(checked_bytes(root / (STEM + "-native.json"), item["nativeSha256"]))
    scene.check_native(native, "dx12")
    log = checked_bytes(root / (STEM + ".log"), item["logSha256"]).decode("utf-8-sig", errors="replace")
    scene.check_log(log, "dx12")
    frame = uint(report, "presentedFrameSequence", minimum=120)
    expect(report, submittedFrameSequence=frame, assetLoaded=True, assetId=scene.SCENES[NAME][0], diagnostics=True)
    expect(report["readiness"], waitRequested=True, minimumFrames=120, maximumFrames=2400,
           timeoutMs=int(data["arguments"][data["arguments"].index("--ready-timeout-ms") + 1]))
    d = report["renderDiagnostics"]
    require(not set(d).intersection(("sceneGI", "sceneGIRequest", "sceneGIExecutionReceipt")), "Unexpected GI")
    expect(d, renderSceneFrameSequence=frame, engineRequiredSceneFrameSequence=frame,
           renderPolicyReportFrameSequence=frame, presentedMaterialBindingsAvailable=True,
           presentedMaterialBindingsOverflow=False, materialUsedFallback=False, renderSceneObjectCount=160,
           visibleObjectCount=140, opaqueExecutedDrawCount=114, transparentPriorityBucketCount=1,
           transparentAlphaBlendDrawCount=24, transparentThinTransmissionDrawCount=2,
           transparentMaterialBindingCount=26, transparentReactiveMaskWriteDrawCount=2,
           transparentPremultipliedDrawCount=0, transparentAdditiveDrawCount=0,
           **{k:26 for k in (*history.STAGED, *history.EXECUTED)}, **{k:0 for k in history.NO_LOSS})
    view = report["visualContractReceipt"]
    expect(d, activeCameraIdentity=view["captureCameraEntityPacked"],
           engineRequiredSceneRevision=view["captureSceneRevision"])
    post = view["renderExecutionReceipt"]["postProcess"]
    passes = data["passes"][11]
    require([p for p in passes if p in history.DRAW_STAGES] == list(history.DRAW_STAGES), "Missing draw stages")
    inputs = {k:data[k] for k in ("assets", "arguments", "profileHash", "passes", "history")}
    inputs.update(camera=d["activeCameraIdentity"], cut=d["activeCameraCutRevision"],
                  jitter=post["currentJitterPixels"], previousJitter=post["previousJitterPixels"],
                  exposureMode=post["exposureMode"],
                  work={k:v for k,v in data["draws"].items() if k != "transparentOrderHash"})
    order = uint(d, "transparentOrderHash")
    bindings = d["presentedMaterialBindings"]
    material_map(bindings, frame)
    result = dict(runId=run, studySha256=pin, executableSha256=executable, shaderFixtureSha256=proof,
                  frame=frame, orderHash=order, sceneRevision=view["captureSceneRevision"],
                  bindings=[b for b in bindings if b["surfacePathEligibility"] == "ForwardTranslucency"],
                  **{k:item[k] for k in ("reportSha256","imageSha256","logSha256","nativeSha256",
                                          "launchSha256","catalogSha256")})
    if archived is None:
        result["draws"] = verify_draws(log, frame, order, bindings)
        result["stableSignatureSha256"] = digest(json.dumps(stable(result["draws"]), separators=(",", ":")).encode())
        result["matchesHistoricalHashes"] = [n for n in TARGETS if order == n]
    return result, inputs


def controls(ledger, baseline, base_pin):
    label = "scene-review-legacy"
    path = HOME / (label + ".json")
    feature, = [f for f in ledger["features"] if f["id"] == "gfx-24"]
    task, = [t for t in feature["verification"] if t["id"] == label]
    record, = [e for e in feature["evidence"] if e["verificationId"] == label]
    expect(task, expectedArtifact=path.relative_to(scene.ROOT).as_posix(), required=True)
    expect(record, command=task["command"], artifact=task["expectedArtifact"], result="failed", exitCode=1)
    raw = checked_bytes(path, record["artifactSha256"])
    old = parse(raw)
    expect(old, schema="RVX.SceneTransportDefaultReplay.v1", baselineSha256=base_pin,
           prefix="clip04s", evidenceComplete=True, passed=False, visualApproval=False)
    pair, = [p for p in old["pairs"] if (p["scene"],p["backend"],p["profile"]) == (NAME,"dx12","realtime")]
    expect(pair, sameImage=True, sameHistory=True, samePasses=True,
           drawDifferences={"transparentOrderHash": list(TARGETS)})
    match, = [s for s in old["studies"] if s["control"]["runId"] == "clip04-capture-realtime-dx12"]
    shots = []
    reference = None
    for side, prefix, image, target in zip(("control", "candidate"), ("clip04", "clip04s"),
                                           ("oldImage", "newImage"), TARGETS, strict=True):
        source = match[side]
        run = prefix + "-capture-realtime-dx12"
        expect(source, runId=run)
        shot, inputs = read_capture(run, ledger, baseline, source["executableSha256"], archived=source)
        expect(shot, imageSha256=pair[image], orderHash=target)
        require(reference is None or reference == inputs, "Historical capture conditions differ")
        reference = inputs
        shots.append(shot)
    require(shots[0]["imageSha256"] == shots[1]["imageSha256"], "Historical images differ")
    return dict(artifact=str(path), sha256=digest(raw), passed=False, captures=shots), reference


def summarize(shots, originals):
    pairs = [compare(a,b) for a,b in itertools.combinations(shots,2)]
    coverage = {str(h):[s["runId"] for s in shots if s["orderHash"] == h] for h in TARGETS}
    missing = [h for h in TARGETS if not coverage[str(h)]]
    other = [s["runId"] for s in shots if s["orderHash"] not in TARGETS]
    mismatches = [s["runId"] for s in shots if s["imageSha256"] != originals[0]["imageSha256"]]
    changed = [p for p in pairs if not (p["sameExecutedSignatures"] and p["sameSourceOrdinals"])]
    witnesses = []
    for a in shots:
        for b in shots:
            if (a["orderHash"], b["orderHash"]) != TARGETS:
                continue
            result = compare(a,b)
            same_bindings = all(material_map(cur["bindings"], cur["frame"]) ==
                                material_map(old["bindings"], old["frame"])
                                for cur,old in zip((a,b), originals, strict=True))
            witnesses.append(dict(result, sameHistoricalBindings=same_bindings,
                                  verified=bool(result.get("reproducedByObservedLocalChanges") and same_bindings)))
    complete = len(shots) == 6 and not mismatches and not changed
    verified = complete and bool(witnesses) and all(w["verified"] for w in witnesses)
    return dict(comparisons=pairs, historicalHashCoverage=coverage, missingHistoricalHashes=missing,
                otherHashRuns=other, differentImages=mismatches, substitutionWitnesses=witnesses,
                evidenceComplete=complete, localIdentityAttributionVerified=verified,
                attribution="verified-on-replays" if verified else "unconfirmed",
                scope="Only the newly observed draw signatures and local keys can be compared. "
                      "No historical per-draw transcript exists. The original strict mismatch remains failed.")


def collect(runs, report):
    require(len(runs) == len(set(runs)) == 6 and all(re.fullmatch("[A-Za-z0-9-]+", r) for r in runs),
            "Expected six distinct registered capture IDs")
    ledger = parse(checked_bytes(scene.ROOT / "feature_list.json"))
    baseline, base_pin = history.registered_matrix(HOME / "matrix.json", ledger)
    catalog = baseline["catalogs"][NAME]
    checked_bytes(Path(catalog["path"]), catalog["sha256"])
    checked_bytes(Path(catalog["manifest"]), catalog["manifestSha256"])
    old, reference = controls(ledger, baseline, base_pin)
    program = digest(checked_bytes(scene.EXE)).upper()
    report.update(originalFailure=old, baselineSha256=base_pin, sourceCommit=baseline["sourceCommit"],
                  executableSha256=program, signatureFields=SIGNATURE, referenceInputs=reference)
    for run in runs:
        try:
            shot, inputs = read_capture(run, ledger, baseline, program)
            report["captures"].append(shot)
            require(inputs == reference, "Unmatched assets, arguments, camera, passes, history or workload")
            require(shot["shaderFixtureSha256"] == report["captures"][0]["shaderFixtureSha256"],
                    "Mixed shader generations")
        except Exception as error:
            report["errors"].append(f"{run}: {type(error).__name__}: {error}")
    report.update(summarize(report["captures"], old["captures"]))
    require(program == digest(checked_bytes(scene.EXE)).upper(), "Program changed during review")
    require(not report["errors"] and report["evidenceComplete"], "Incomplete or contradictory replay")
    report["passed"] = True


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runs", required=True, nargs="+")
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    report = dict(schema="RVX.TransparentReplay.v1", requested=args.runs, passed=False, evidenceComplete=False,
                  visualApproval=False, localIdentityAttributionVerified=False, captures=[], errors=[])
    try:
        collect(args.runs, report)
    except Exception as error:
        report.update(evidenceComplete=False, localIdentityAttributionVerified=False, attribution="unconfirmed")
        report["errors"].append(f"{type(error).__name__}: {error}")
    matrix.write_output(args.output, report)
    print(len(report["captures"]), "captures,", report["attribution"], report["errors"])
    if not report["passed"]:
        raise SystemExit(1)


if __name__ == "__main__":
    main()
