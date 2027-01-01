"""Compare registered delivery screenshots with the split GI/Reflection owner receipts."""

import argparse
import json
from pathlib import Path
import re
from struct import iter_unpack

import matrix
from matrix import checked_bytes, checksum, digest, expect, parse, require, uint


ROOT = Path(__file__).resolve().parents[3]
PROFILES = ("realtime", "cinematic")
BACKENDS = {"dx12": "DX12", "vulkan": "Vulkan"}
GI_PASSES = ["DiffuseGICounterClear", "RayTracedDiffuseGI", "DiffuseGISpatial1", "DiffuseGISpatial2",
             "DiffuseGITemporalResolve", "DiffuseGIReplacement", "DiffuseGIDiagnosticReadback"]
LEGACY = [(4, "geometry"), (7, "geometry"), (5, "lighting"), (9, "reflection"), (12, "sky"),
          (6, "sky"), (11, "translucency"), (2, "hdr-post")]
SPLIT = LEGACY[:3] + [(13, "lighting")] + LEGACY[3:]
STAGED = ("transparentCandidateDrawItemCount", "transparentPreparedDrawItemCount")
PRIORITY = "transparentPriorityBucketCount"
DRAW_STAGES = ("TransparentWeightedBlendedOIT", "TransparentSortedAndAdditive")
EXECUTED = ("transparentExecutedPacketCount", "transparentExecutedDrawCount")
NO_LOSS = ("transparentSkippedMaterialBindingCount", "transparentSkippedResourceCount",
           "transparentSkippedExecutionDrawCount", "transparentRejectedNonFiniteDepthCount",
           "transparentFallbackCount", "transparentMaterialFallbackBindingCount",
           "transparentMaterialFallbackTextureFlags", "opaqueMaterialFallbackBindingCount",
           "opaqueMaterialFallbackTextureFlags")


def registered_hash(path, ledger, verification_id):
    features = [f for f in ledger["features"] if f["id"] == "gfx-24"]
    require(len(features) == 1, "Missing or duplicate gfx-24 feature")
    evidence = [e for e in features[0]["evidence"] if e["verificationId"] == verification_id]
    require(len(evidence) == 1, f"Expected a single registered {verification_id}")
    record = evidence[0]
    expect(record, result="passed", exitCode=0)
    require(path.absolute() == ROOT / record["artifact"], f"Wrong registered artifact for {verification_id}")
    return checksum(record["artifactSha256"], verification_id)


def registered_matrix(path, ledger):
    raw = checked_bytes(path.absolute(), registered_hash(path, ledger, "delivery-matrix"))
    baseline = parse(raw)
    expect(baseline, schema="RVX.DeliveryBaseline", schemaVersion=1, passed=True, prefix="delivery01",
           visualApproval=False, build=str(ROOT / "build" / matrix.PRESET))
    return baseline, digest(raw)


def check_shaders(study, folder, baseline, legacy):
    """Bind actual program bytes across generations, and the new generation to its own proof."""
    expect(study, cookedShaderRoot=str(folder))
    entries = study["shaders"]
    inventory = digest(json.dumps(entries, separators=(",", ":")).encode())
    require(inventory == checksum(baseline["inventorySha256"], "shader inventory"), "Changed shader inventory")
    actual = {str(f.relative_to(folder)): digest(checked_bytes(f)) for f in folder.rglob("*") if f.is_file()}
    require(len(actual) == len(entries) > 1 and
            {e["path"]: checksum(e["sha256"], "program") for e in entries} == actual, "Changed shader bytes")
    proof = checksum(study["shaderFixtureSha256"], "fixture")
    if legacy:
        require(proof == baseline["fixtureSha256"], "Wrong archived shader receipt")
    else:
        lines = checked_bytes(folder.with_suffix(".sha256"), proof).decode("ascii").splitlines()
        require(re.fullmatch(r"RVX\.ShowcaseShaderFixture\.v2 " + folder.name + r" [0-9a-f]{20}", lines[0])
                and re.fullmatch(r"[0-9a-f]{64}", lines[1]) and
                lines[2:] == [f"{actual[name]}  {Path(name).as_posix()}" for name in sorted(actual)],
                "Invalid current shader fixture")
    return proof


def check_assets(report, root):
    assets = {}
    for asset in report["assets"]:
        name = asset["id"]
        require(name not in assets, f"Duplicate asset {name}")
        expect(asset, loaded=True, verified=True, verificationStatus="verified",
               observedContentIdentity=asset["expectedContentIdentity"])
        cook = asset["cook"]
        expect(cook, required=True, accepted=True, packageOnly=True, actualLoadDomain="CookedArtifact",
               observedSourceContentIdentity=cook["declaredSourceContentIdentity"],
               observedCookedContentIdentity=cook["declaredCookedContentIdentity"],
               observedManifestContentIdentity=cook["declaredManifestContentIdentity"])
        for path, identity in [(Path(asset["path"]), asset["observedContentIdentity"]),
                               (Path(cook["manifestPath"]), cook["observedManifestContentIdentity"])]:
            require(root in path.parents and ".." not in path.parts, f"Unexpected packaged path {path}")
            raw = checked_bytes(path, identity["digest"])
            expect(identity, scope="self-contained-artifact", algorithm="sha256", fileCount=1, byteCount=len(raw))
        assets[name] = dict(path=asset["path"], artifact=asset["observedContentIdentity"]["digest"],
                            manifest=cook["observedManifestContentIdentity"]["digest"],
                            closure=cook["observedCookedContentIdentity"]["digest"])
    require(assets, "No verified cooked assets")
    return assets


def owners(receipt, legacy, ray):
    expect(receipt, schemaVersion=13)
    plan = LEGACY if legacy else SPLIT
    features = receipt["features"]
    require(len(features) == len(plan), "Missing, repeated or additional feature")
    result = {}
    for feature, (number, phase) in zip(features, plan):
        names = feature["graphPassNames"]
        require(type(names) is list and all(type(name) is str and name for name in names), "Invalid pass list")
        expect(feature, featureId=number, featureSchemaVersion=1, phase=phase, requirement="required",
               selected=True, fallbackUsed=False, selectedFallbackFeatureId=0, fallbackForFeatureId=0,
               graphPassCount=len(names), executedGraphPassCount=len(names),
               contractCompletedWithoutGraphWork=not names, diagnostic="")
        expect(feature["readiness"], compiled=True, hardwareSupported=True, implementationSupported=True,
               pipelineReady=True, inputsReady=True, executed=True, diagnostic="")
        for name in names:
            if name.startswith(("DiffuseGI", "RayTracedDiffuseGI")):
                require(ray and number == (9 if legacy else 13), f"Unexpected GI owner for {name}")
            if name.startswith("SSR"):
                require(number == 9, f"Unexpected reflection owner for {name}")
        result[number] = names
    if not legacy:
        require(result[13] == (GI_PASSES if ray else []), "Wrong GI work or order")
    if ray:
        require(result[9] == (GI_PASSES if legacy else []), "Unexpected room reflection work")
    return result


def draw_identity(report):
    d = report["renderDiagnostics"]
    frame = uint(report, "presentedFrameSequence", minimum=1)
    expect(d, completedPresentedFrameSequence=frame, transparentAvailable=True, transparentOrderValid=True,
           transparentPresentedFrameAligned=True, transparentPreflightFailed=False, transparentExecutionFailed=False,
           transparentFrameFeatureSequence=frame, transparentReceiptFrameSequence=frame,
           transparentLastPresentedFrameSequence=frame)
    counts = ("activeCameraIdentity", "renderSceneObjectCount", "visibleObjectCount", "renderSceneLightStateHash",
              "diffuseGIRays", "diffuseGIHits", "litReflectionRays",
              "opaqueExecutedDrawCount", "opaqueInstancingExecutedPacketCount", "directionalShadowDrawCount",
              "localShadowCasterDrawCount", *STAGED, *EXECUTED, *NO_LOSS, "transparentOrderHash",
              "transparentMaterialBindingCount", "transparentMaterialTextureFlags", PRIORITY,
              "transparentThinTransmissionDrawCount", "transparentAlphaBlendDrawCount", "transparentAdditiveDrawCount",
              "transparentPremultipliedDrawCount", "transparentReactiveMaskWriteDrawCount")
    identity = {key: uint(d, key) for key in counts}
    require(type(d["materialUsedFallback"]) is bool, "Invalid material fallback flag")
    identity["materialUsedFallback"] = d["materialUsedFallback"]
    transcript = d["directOpaqueRasterTranscript"]
    require(type(transcript["available"]) is bool, "Invalid opaque transcript availability")
    identity["opaqueTranscript"] = transcript if transcript["available"] else None
    return identity


def history_identity(report, receipt, ray):
    d = report["renderDiagnostics"]
    frame = uint(report, "presentedFrameSequence", minimum=1)
    expect(d, diffuseGIRequested=ray, diffuseGICompleted=ray, diffuseGIHistorySampled=ray,
           diffuseGIHistoryCommitted=ray, diffuseGIFrameSequence=frame if ray else 0,
           diffuseGIHistoryFrameSequence=frame if ray else 0)
    result = {"roomDiffuseGIHistory": ray}
    for name, source, prefix in [("taa", "postProcess", "history"), ("ao", "ambientOcclusion", "history"),
                                 ("exposure", "postProcess", "exposureHistory")]:
        section = receipt[source]
        result[name] = {field: section[prefix + field] for field in
                        ("AvailableBefore", "Sampled", "CandidateProduced", "Committed", "Abandoned", "ResetReasons")}
    return result


def rgb_difference(before, after):
    """Compare every RGB8 pixel. Skip only blocks known to be byte-identical."""
    require(len(before) == len(after) > 0 and len(before) % 3 == 0, "Incompatible RGB8 images")
    changed = peak = total = 0
    block = 3 * 256
    for offset in range(0, len(before), block):
        a, b = before[offset:offset+block], after[offset:offset+block]
        if a == b:
            continue
        for old, new in zip(iter_unpack("BBB", a), iter_unpack("BBB", b)):
            if old != new:
                changed += 1
                r, g, blue = abs(old[0]-new[0]), abs(old[1]-new[1]), abs(old[2]-new[2])
                total += r + g + blue
                peak = max(peak, r, g, blue)
    return dict(pixelCount=len(before)//3, differentPixels=changed, peakAbsoluteChannelError=peak,
                meanAbsoluteChannelError=total/len(before))


def read_frame(root, study, item, shader, baseline, legacy):
    scene = item["scene"]
    catalog = baseline["catalogs"][scene]
    frame = matrix.capture(root, study, item, shader, catalog, baseline["fixedTimes"][scene])
    path = Path(frame["report"])
    report = parse(checked_bytes(path, frame["reportSha256"]))
    launch = parse(checked_bytes(root / f"{scene}-deferred-launch.json", frame["launchSha256"]))
    args = launch["arguments"].copy()
    require("--borderless-window" in args, "Expected borderless stock capture")
    for flag in ("--screenshot", "--report"):
        args[args.index(flag)+1] = "<output>"
    receipt = report["visualContractReceipt"]["renderExecutionReceipt"]
    ray = scene == "authored-living-room" and frame["profile"] == "cinematic"
    layout = owners(receipt, legacy, ray)
    assets = check_assets(report, Path(catalog["root"]))
    return dict(frame=frame, passes=layout, draws=draw_identity(report), assets=assets,
                history=history_identity(report, receipt, ray),
                arguments=args, profileHash=receipt["profileHash"])


def read_group(build, prefix, api, profile, baseline, legacy, exe_hash, *, study_pin=matrix.UNPINNED):
    run = f"{prefix}-capture-{profile}-{api}"
    root = build / "RealScene/Captures" / run
    matrix.check_inventory(root, True, api)
    pin = baseline["studySha256"][run] if legacy else study_pin
    raw = checked_bytes(root / "study.json", pin)
    study = parse(raw)
    expect(study, runId=run, sourceCommit=baseline["sourceCommit"], executableSha256=exe_hash,
           roomGI=False, roomGISeed=None, roomExposureEV100=None)
    for flag in ("shaderRootOverride", "roomSettingsOverride", "roomGlobalIBL", "roomGISsr", "showcaseTour",
                 "deferredInstancing", "instancingDisabled"):
        require(study.get(flag, False) is False, f"Unexpected {flag} for {run}")
    folder = build / "Tests/Fixtures/Gfx25CandidateShaders" / BACKENDS[api]
    proof = check_shaders(study, folder, baseline["shaders"][api], legacy)
    frames = {item["scene"]: read_frame(root, study, item, folder, baseline, legacy)
              for item in matrix.capture_set(study, api, profile)}
    return frames, dict(runId=run, studySha256=digest(raw), shaderFixtureSha256=proof)


def priority_valid(before, after):
    """The old dual-stage recorder counted the same priority inventory twice."""
    def stages(frame):
        layout = frame["passes"]
        if any(name in DRAW_STAGES for owner, names in layout.items() if owner != 11 for name in names):
            return None
        return tuple(layout[11].count(name) for name in DRAW_STAGES)

    signature = stages(before)
    if signature is None or signature != stages(after):
        return False
    old = uint(before["draws"], PRIORITY)
    new = uint(after["draws"], PRIORITY)
    drawn = uint(after["draws"], "transparentExecutedDrawCount")
    # Exact draw-count differences are independently gated by sameExecutionWork.
    if bool(drawn) != bool(uint(before["draws"], "transparentExecutedDrawCount")):
        return False
    if signature == (1, 1):
        return drawn > 0 and old > 0 and old % 2 == 0 and 2 * new == old
    if signature in ((1, 0), (0, 1)):
        return drawn > 0 and old == new
    return signature == (0, 0) and drawn == old == new == 0


def staged_status(before, after, changes):
    """Count repair and sorting diagnostics never erase differences from strict comparison."""
    draws = after["draws"]
    drawn = uint(draws, "transparentExecutedDrawCount")
    counts = (*STAGED, *EXECUTED, "transparentMaterialBindingCount")
    invalid = [key for key in counts if uint(draws, key) != drawn]
    invalid.extend(key for key in NO_LOSS if uint(draws, key) != 0)
    if draws["materialUsedFallback"] is not False:
        invalid.append("materialUsedFallback")
    corrections = {key: changes[key] for key in STAGED if key in changes
                   and changes[key]["before"] == 0 and changes[key]["after"] == drawn}
    valid_priority = priority_valid(before, after)
    if not valid_priority:
        invalid.append(PRIORITY)
    elif PRIORITY in changes:
        corrections[PRIORITY] = changes[PRIORITY]
    unexpected = {key: value for key, value in changes.items()
                  if key not in corrections and key != "transparentOrderHash"}
    return dict(stagedCountsValid=not invalid, stagedCountErrors=invalid, countCorrections=corrections,
                priorityBucketsValid=valid_priority,
                sameTransparentOrder="transparentOrderHash" not in changes,
                orderHashChange=changes.get("transparentOrderHash"), unexpectedDrawChanges=unexpected,
                sameExecutionWork=not any(key not in (*STAGED, PRIORITY) for key in unexpected))


def compare(before, after):
    old, new = before["frame"], after["frame"]
    expect(new, scene=old["scene"], profile=old["profile"], backend=old["backend"])
    expect(after, assets=before["assets"], arguments=before["arguments"], profileHash=before["profileHash"])
    expected = before["passes"].copy()
    expected[13] = []
    if old["execution"]["roomDiffuseGICompleted"]:
        expected[13], expected[9] = expected[9], []
    changes = {key: dict(before=value, after=after["draws"][key]) for key, value in before["draws"].items()
               if after["draws"][key] != value}
    identical_order = old["executedPasses"] == new["executedPasses"]
    assigned = expected == after["passes"]

    def rgb(row):
        raw = checked_bytes(Path(row["image"]), row["imageSha256"])
        return raw[len(matrix.HEADER):]

    pixels = rgb_difference(rgb(old), rgb(new))
    same_history = before["history"] == after["history"]
    same_structure = assigned and identical_order and same_history
    same_image = pixels["differentPixels"] == 0
    staged = staged_status(before, after, changes)
    accepted = same_structure and same_image and staged["stagedCountsValid"] and not staged["unexpectedDrawChanges"]
    equivalent = same_structure and same_image and not changes
    return dict(scene=old["scene"], backend=old["backend"], profile=old["profile"], rgb8=pixels,
                baselineRunId=old["runId"], baselineImageSha256=old["imageSha256"], current=new,
                baselinePasses=before["passes"], currentPasses=after["passes"],
                samePassOrder=identical_order, expectedPassOwners=assigned, dataOnlyGI=not after["passes"][13],
                sameHistory=same_history, baselineHistory=before["history"], currentHistory=after["history"],
                sameStructure=same_structure, sameImage=same_image, stagedCountsAccepted=accepted, **staged,
                drawIdentity=after["draws"], drawChanges=changes, strictEquivalent=equivalent)


def verdict(pairs, staged_counts):
    expected = {(scene, api, profile) for scene in matrix.PACKAGES for api in BACKENDS for profile in PROFILES}
    actual = {(row["scene"], row["backend"], row["profile"]) for row in pairs}
    require(actual == expected and len(pairs) == len(expected), "Incomplete or duplicate parity group")
    flags = {key: all(row[key] is True for row in pairs) for key in
             ("sameExecutionWork", "sameTransparentOrder", "samePassOrder", "expectedPassOwners", "sameHistory",
              "sameStructure", "sameImage", "strictEquivalent", "priorityBucketsValid",
              "stagedCountsValid", "stagedCountsAccepted")}
    return dict(comparisonCompleted=True, stagedCountsRequired=staged_counts,
                passed=not staged_counts or flags["stagedCountsAccepted"], **flags)


def collect(prefix, path, staged_counts=False):
    require(re.fullmatch("[A-Za-z0-9-]+", prefix) and prefix != "delivery01", "Invalid comparison prefix")
    ledger = parse(checked_bytes(ROOT / "feature_list.json"))
    baseline, matrix_hash = registered_matrix(path, ledger)
    build = Path(baseline["build"])
    host = build / "Samples/RenderVerseSamples/Release/RenderVerseSamplesCooked.exe"
    current_hash = digest(checked_bytes(host)).upper()
    require(current_hash != baseline["executableSha256"], "Expected a separately built split-owner host")
    for scene, package in matrix.PACKAGES.items():
        root = host.parent / "Assets" / package
        catalog, manifest = root / "catalog.json", root / "renderverse-samples.json"
        info = baseline["catalogs"][scene]
        expect(info, root=str(root), path=str(catalog), manifest=str(manifest))
        checked_bytes(catalog, info["sha256"])
        fixed = matrix.read_fixed_time(parse(checked_bytes(manifest, info["manifestSha256"])), scene)
        require(fixed == baseline["fixedTimes"][scene], "Changed fixed time")
    archived = {v["runId"]: v for v in baseline["captures"]}
    require(len(archived) == len(baseline["captures"]) == 16, "Incomplete baseline captures")
    pairs, studies = [], []
    for api in BACKENDS:
        matrix.check_device(baseline["devices"][api])
        for profile in PROFILES:
            old, source = read_group(build, baseline["prefix"], api, profile, baseline, True,
                                     baseline["executableSha256"])
            run = f"{prefix}-capture-{profile}-{api}"
            pin = registered_hash(build / "RealScene/Captures" / run / "study.json", ledger, run)
            new, target = read_group(build, prefix, api, profile, baseline, False, current_hash, study_pin=pin)
            studies.append(dict(baseline=source, current=target))
            for scene in matrix.PACKAGES:
                frame = old[scene]["frame"]
                require(frame == archived.pop(frame["runId"]), f"Original evidence mismatch: {frame['runId']}")
                pairs.append(compare(old[scene], new[scene]))
    checked_bytes(host, current_hash)
    return dict(schema="RVX.HistoryParity", schemaVersion=1, prefix=prefix, baselineSha256=matrix_hash,
                sourceCommit=baseline["sourceCommit"], baselineExecutableSha256=baseline["executableSha256"],
                currentExecutableSha256=current_hash, adapter=matrix.GPU, studies=studies, pairs=pairs,
                **verdict(pairs, staged_counts), visualApproval=False,
                scope="Without --staged-counts, passed means comparison completed. With --staged-counts it "
                      "also requires lossless staged counts, unchanged executed work, history, pass structure "
                      "and RGB8. Changes to the transparent order hash are reported separately and always "
                      "break strict equivalence. Strict equivalence requires identical RGB8, recorded "
                      "pass order, expected ownership and matching recorded history and draw diagnostics. Captures record "
                      "the selected adapter name. Driver versions and per-packet opaque identity are not proven.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", required=True)
    parser.add_argument("--baseline", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--staged-counts", action="store_true", help="Gate staged counts and preservation checks")
    args = parser.parse_args()
    try:
        result = collect(args.prefix, args.baseline, args.staged_counts)
        matrix.write_output(args.output, result)
    except (OSError, ValueError, TypeError, KeyError, IndexError, AttributeError, OverflowError) as exc:
        parser.error(str(exc))
    print(f"{args.output}: {len(result['pairs'])} comparisons, strictEquivalent={result['strictEquivalent']}, "
          f"passed={result['passed']}")
    if not result["passed"]:
        raise SystemExit(1)
