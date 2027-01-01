"""Observe the projected Northline transparent list. Never infer GPU order from it."""
import argparse
from collections import Counter
from itertools import combinations
import math
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import time

import build_observer as host
import observe
from build_observer import HERE, HOME, ROOT, lab

sys.path.insert(0, str(HERE.parent / "Delivery"))
import history_parity as parity
from matrix import checked_bytes, expect, parse, require

STOCK, RELEASE, TREE = lab.STOCK, lab.RELEASE, lab.TREE
SHADERS = TREE / "Tests/Fixtures/Gfx25CandidateShaders/Vulkan"
BATCH = ROOT / "build/RVXBatch01"
FROZEN = BATCH / "history02-inputs"
INDEX_SHA256 = "853fec8c5c9ab9e334ebe6b0bb0d53448c74cf95b6936a5b2e05133dd44657f7"
ARCHIVED_BUILD = "history02-trans-build-r4"
ARCHIVED_STUDY = "history02-trans-check-r4"
REFERENCE = "history02-capture-realtime-vulkan"
CAPTURE = TREE / "RealScene/Captures" / REFERENCE
SCENE = next(s for s in observe.SCENES if s.name == "roadside-station")
STEM = SCENE.stem
SCHEMA = "RVX.TransparentProjection.Host.v2"
UNIT = ("Source/Runtime/Render/Private/Passes/TransparentPass.cpp", "Source/Runtime/Render",
        "RVX_RenderSurface", "?PrepareTranslucencyRecording@TransparentPass@RVX@@")
SOURCE = ROOT / UNIT[0]
SOURCES = [Path(__file__).resolve(), HERE / "TransparentOrder.inl", HERE / "build_observer.py",
           HERE / "observe.py", *host.dependencies, host.LAB / "inventory.py",
           host.RENDER / "Private/Renderer/SceneDrawPreparation.cpp", host.RENDER / "Private/Renderer/SceneRenderer.cpp",
           host.RENDER / "Private/Renderer/RenderDrawItem.cpp",
           host.RENDER / "Include/Render/Renderer/RenderDrawItem.h",
           ROOT / "Samples/RenderVerseSamples/CookedMain.cpp",
           Path(parity.__file__), Path(parity.matrix.__file__)]
MARKER = "RVX_TRANSPARENT_PROJECTION "
FIELDS = ("priority", "depthBits", "objectId", "submesh", "materialSlot", "materialGeneration",
          "meshSlot", "meshGeneration", "primitiveData", "objectIndex", "sortKey")
MASK = (1 << 64) - 1


def transform(path, source):
    require(path == SOURCE, "Unexpected observer unit")
    anchor = "        state->stats.noWork = prepared.draws.empty();"
    source = lab.replace(source, anchor, "        ObserveTransparentProjection(context.identity, "
                         "context.frameSnapshot->transparentDrawItems);\n" + anchor)
    return lab.replace(source, '#include <algorithm>', '#include <algorithm>\n#include "TransparentOrder.inl"')


def build(tag):
    lab.build_host(tag, base=HOME, image_stem="TransparentOrder", schema=SCHEMA,
                   unit_suffix="observed", replacements=(UNIT,), source_transform=transform,
                   include_dir=HERE, source_files=SOURCES)


def verify_host(tag, *, frozen=None):
    def input_path(path):
        return path if frozen is None else frozen.get(path, path)

    folder = HOME / tag
    proof = folder / "result.json"
    doc = parse(checked_bytes(proof))
    exe = folder / "TransparentOrder.exe"
    expect(doc, schema=SCHEMA, stock=lab.digest(input_path(STOCK)), stockPath=str(STOCK),
           image=str(exe), argv0=str(STOCK), cwd=str(RELEASE))
    require(doc["imageSHA256"] != doc["stock"] and not list(folder.glob("*.dll")) and
            set(doc["sources"]) == {str(p) for p in SOURCES} and
            set(doc["objects"]) == {SOURCE.stem} and set(doc["symbols"]) == {UNIT[3]},
            "Unexpected observer host")
    pins = {proof: lab.digest(proof), exe: doc["imageSHA256"], exe.with_suffix(".map"): doc["mapSHA256"]}
    for table in (doc["inputs"], doc["sources"]):
        for name, value in table.items():
            path = Path(name)
            require(path.is_absolute() and (path.is_relative_to(ROOT) or path.suffix.lower() in (".lib", ".exe"))
                    and pins.setdefault(path, value) == value, "Unbound link input")
    cpp = folder / "TransparentPass.observed.cpp"
    obj = cpp.with_suffix(".obj")
    record = doc["objects"][SOURCE.stem]
    expect(record, source=str(SOURCE), sourceSHA256=pins[SOURCE], generated=str(cpp), object=str(obj))
    require(cpp.read_text(encoding="utf8") == transform(SOURCE, input_path(SOURCE).read_text(encoding="utf-8-sig"))
            and doc["symbols"][UNIT[3]].lower().endswith(obj.name.lower()) and pins[STOCK] == doc["stock"],
            "Unexpected projection overlay")
    pins[cpp], pins[obj] = record["generatedSHA256"], record["objectSHA256"]
    lab.verify_pins({input_path(p): h for p, h in pins.items()})
    return exe, pins


def mix(words):
    """Mirror RenderDrawItem.cpp's unsigned 64-bit arithmetic, including its finalizer."""
    h = 1469598103934665603
    for word in words:
        h = ((h ^ word) * 1099511628211) & MASK
    h = ((h ^ (h >> 33)) * 0xff51afd7ed558ccd) & MASK
    h = ((h ^ (h >> 33)) * 0xc4ceb9fe1a85ec53) & MASK
    return h ^ (h >> 33)


def sort_key(row):
    return mix([row["priority"] & 0xffffffff, *(row[k] for k in FIELDS[1:-1])])


def decode(line):
    parts = line.split()
    require(line.startswith(MARKER) and len(parts) >= 6 and parts[1] == "staged"
            and all(re.fullmatch(r"-?[0-9]+", s) for s in parts[2:]), "Malformed projection record")
    sequence, ordinal, order_hash, count, *words = map(int, parts[2:])
    require(0 < sequence <= MASK and ordinal == 0 and count > 0 and len(words) == len(FIELDS)*count,
            "Invalid or incomplete projection")
    draws = []
    last = None
    for offset in range(0, len(words), len(FIELDS)):
        row = dict(zip(FIELDS, words[offset:offset+len(FIELDS)], strict=True))
        require(-(1 << 31) <= row["priority"] < (1 << 31) and 0 < row["objectId"] <= MASK and
                all(0 <= row[k] < 2**32 for k in FIELDS[1:-1] if k != "objectId") and
                row["primitiveData"] == row["objectIndex"] and row["sortKey"] == sort_key(row),
                "Invalid field or item sort key")
        depth, = struct.unpack("<f", struct.pack("<I", row["depthBits"]))
        key = (row["priority"], -depth, *(row[k] for k in FIELDS[2:-1]))
        require(math.isfinite(depth) and (last is None or last < key), "Not strictly back-to-front")
        last = key
        draws.append(row)
    require(mix([count, *(row["sortKey"] for row in draws)]) == order_hash, "Wrong projected order hash")
    return dict(sequence=sequence, hash=order_hash, draws=draws)


def final_projection(log, order_hash, count, sequence):
    # Read the exact frame's validated inventory even when the scene reuses a
    # frozen list or records a cleanup frame after the requested capture.
    records = [decode(line) for line in log.splitlines()]
    require(all(a["sequence"] < b["sequence"] for a, b in zip(records, records[1:])),
            "Repeated or out-of-order recording")
    presented = [row for row in records if row["sequence"] == sequence]
    require(len(presented) == 1 and presented[0]["hash"] == order_hash and
            len(presented[0]["draws"]) == count > 0, "Missing or inconsistent presented recording")
    return dict(frameSequence=sequence, recordingCount=len(records), draws=presented[0]["draws"],
                orderHash=order_hash)


def compare(left, right):
    def identity(row):
        return row["objectId"], row["submesh"]
    a, b = [list(map(identity, rows)) for rows in (left, right)]
    stable = len(set(a)) == len(a) and len(set(b)) == len(b) and set(a) == set(b)
    result = dict(sameTupleSequence=left == right, sameLogicalSequence=a == b,
                  sameLogicalInventory=Counter(a) == Counter(b), uniqueCorrespondence=stable,
                  changedOrdinals=None, changedFields=None)
    if stable:
        rows = dict(zip(b, right))
        result["changedOrdinals"] = [i for i, key in enumerate(a) if key != b[i]]
        result["changedFields"] = {field: [i for i, row in enumerate(left)
                                          if row[field] != rows[a[i]][field]]
                                   for field in FIELDS[:-1]}
    return result


def registered(ledger, run, path):
    feature, = [x for x in ledger["features"] if x["id"] == "gfx-24"]
    row, = [x for x in feature["evidence"] if x["verificationId"] == run]
    expect(row, result="passed", exitCode=0, artifact=path.relative_to(ROOT).as_posix())
    return parse(checked_bytes(path, row["artifactSha256"]))


def reference(pins, *, frozen=None, commit=None):
    ledger = parse(checked_bytes(ROOT / "feature_list.json"))
    manifest = BATCH / "matrix.json"
    baseline, matrix_hash = parity.registered_matrix(manifest, ledger)
    result = BATCH / "history02-parity.json"
    history = registered(ledger, "history02-parity", result)
    stock = STOCK if frozen is None else frozen[STOCK]
    expect(history, passed=True, schema="RVX.HistoryParity", prefix="history02",
           baselineSha256=matrix_hash, currentExecutableSha256=lab.digest(stock).upper())
    if commit is None:
        commit = lab.gorge.revision()
    study = registered(ledger, REFERENCE, CAPTURE / "study.json")
    expect(study, runId=REFERENCE, sourceCommit=commit, executableSha256=history["currentExecutableSha256"])
    item, = [x for x in parity.matrix.capture_set(study, "vulkan", "realtime") if x["scene"] == SCENE.name]
    parity.check_shaders(study, SHADERS, baseline["shaders"]["vulkan"], False)
    target = parity.read_frame(CAPTURE, study, item, SHADERS, baseline, False)
    pair, = [x for x in history["pairs"] if x["scene"] == SCENE.name and
             x["backend"] == "vulkan" and x["profile"] == "realtime"]
    # history02 predates the additional no-loss and material diagnostics.
    # Check the old inventory in full, plus the exact new fields against this
    # frozen Northline report. No unknown field is dropped from either side.
    extra = dict.fromkeys(parity.NO_LOSS, 0)
    extra.update(materialUsedFallback=False, transparentMaterialBindingCount=26,
                 transparentMaterialTextureFlags=7, transparentPriorityBucketCount=2)
    archived = pair["drawIdentity"]
    require(not extra.keys() & archived.keys() and target["frame"] == pair["current"] and
            target["draws"] == {**archived, **extra},
            "Changed reference frame")
    args = parse(checked_bytes(CAPTURE / (STEM + "-launch.json")))["arguments"]
    require(args[args.index("--ready-timeout-ms")+1] == 120000, "Unexpected reference timeout")
    assets = observe.asset_pins(SCENE)
    lab.verify_pins(assets)
    pins.update(assets)
    dlls = RELEASE.glob("*.dll") if frozen is None else (
        p for p in frozen if p.parent == RELEASE and p.suffix.lower() == ".dll")
    for path in (manifest, result, CAPTURE / "study.json", *CAPTURE.glob(STEM + ".*"),
                 *CAPTURE.glob(STEM + "-*.json"), SHADERS.with_suffix(".sha256"),
                 *(p for p in SHADERS.rglob("*") if p.is_file()), *dlls):
        value = lab.digest(path if frozen is None else frozen.get(path, path))
        require(pins.setdefault(path, value) == value, f"Unexpected input {path}")
    return baseline, study, item, target, args


def check_draws(report, expected):
    counts = parity.draw_identity(report)
    d = report["renderDiagnostics"]
    order = counts["transparentOrderHash"]
    require(order and all(counts[k] == v for k, v in expected.items() if k != "transparentOrderHash"),
            "Unmatched Northline work")
    expect(d, transparentExecutedPacketCount=26, transparentExecutedDrawCount=26,
           transparentAlphaBlendDrawCount=24, transparentThinTransmissionDrawCount=2,
           transparentMaterialBindingCount=26, transparentMaterialFallbackBindingCount=0,
           transparentSkippedMaterialBindingCount=0, transparentSkippedResourceCount=0,
           transparentSkippedExecutionDrawCount=0, transparentRejectedNonFiniteDepthCount=0,
           transparentFallbackCount=0, transparentNoWork=False, presentedMaterialBindingsAvailable=True,
           presentedMaterialBindingsOverflow=False)
    # The presentation list is de-duplicated by material, not an ordered draw stream.
    bindings = {}
    for item in d["presentedMaterialBindings"]:
        if item["surfacePathEligibility"] != "ForwardTranslucency":
            continue
        expect(item, frameSequence=report["presentedFrameSequence"],
               presentationSequence=report["presentedFrameSequence"], fallbackUsed=False)
        key = item["materialSlot"], item["materialGeneration"]
        require(key not in bindings, "Duplicate transparent binding")
        bindings[key] = item["descriptorContentKey"]
    require(len(bindings) == 8, "Unexpected Northline transparent material set")
    return bindings


def validate_run(folder, original, launch, reference_data):
    baseline, study, item, target, _ = reference_data
    sample = folder / (STEM + ".json")
    report = parse(checked_bytes(sample))
    image = folder / (STEM + ".ppm")
    native = folder / (STEM + "-native.json")
    # Use the original capture as the expected scene, work and camera contract.
    # Replace only the observed output paths, binary identity and artifact digests.
    current = dict(study, runId=folder.name, executableSha256=launch["executableSha256"])
    observed = dict(item, runId=launch["runId"], report=str(sample), reportSha256=lab.digest(sample),
                    nativeSha256=lab.digest(native), imageSha256=lab.digest(image))
    measured = parity.read_frame(folder, current, observed, SHADERS, baseline, False)
    require(all(measured[k] == target[k] for k in ("assets", "passes", "arguments", "profileHash", "history")),
            "Different resources, graph or launch")
    bindings = check_draws(report, target["draws"])
    require(Counter(bindings.values()) == Counter(check_draws(original, target["draws"]).values()),
            "Changed transparent descriptor contents")
    transcript = folder / "projection.txt"
    expect(launch["settings"], RVX_TRANSPARENT_TRANSCRIPT=str(transcript))
    raw = checked_bytes(transcript)
    require(raw.endswith(b"\n"), "Truncated projection transcript")
    projection = final_projection(raw.decode("ascii"),
                                  measured["draws"]["transparentOrderHash"],
                                  measured["draws"]["transparentExecutedDrawCount"], report["presentedFrameSequence"])
    require({(r["materialSlot"], r["materialGeneration"]) for r in projection["draws"]} == set(bindings),
            "Projected and presented materials differ")
    pixels = parity.rgb_difference(checked_bytes(Path(target["frame"]["image"]))[len(parity.matrix.HEADER):],
                                   checked_bytes(image)[len(parity.matrix.HEADER):])
    return dict(runId=launch["runId"], projected=projection, frame=measured["frame"],
                transcriptSha256=parity.digest(raw),
                executionCounts=measured["draws"], rgb8=pixels,
                materialKeys=[dict(slot=k[0], generation=k[1], descriptor=v) for k, v in sorted(bindings.items())])


def launch_one(folder, exe, pins, reference_data):
    _, study, _, target, template = reference_data
    folder.mkdir()
    args = template.copy()
    for flag, ext in (("--report", ".json"), ("--screenshot", ".ppm")):
        args[args.index(flag)+1] = str(folder / (STEM + ext))
    run = folder.name + "-" + STEM
    settings = dict(RVX_VALIDATION_RUN_ID=run, RVX_VALIDATION_PRESET="win_x64_release",
                    RVX_TRANSPARENT_TRANSCRIPT=str(folder / "projection.txt"),
                    RVX_VALIDATION_SOURCE_COMMIT=study["sourceCommit"],
                    RVX_VULKAN_VALIDATION_REPORT_PATH=str(folder / (STEM + "-native.json")))
    env = {k:v for k,v in os.environ.items() if not k.upper().startswith(("RVX_", "GTEST_"))}
    env["PATH"] = os.pathsep.join((str(RELEASE), str(TREE / "vcpkg_installed/x64-windows/bin"), env["PATH"]))
    proof = dict(runId=run, executableSha256=pins[exe], readyTimeoutMs=120000, arguments=args,
                 argv0=str(STOCK), settings=settings, cwd=str(RELEASE))
    start = time.monotonic_ns()
    try:
        with (folder / (STEM + ".log")).open("xb") as out, subprocess.Popen(
                [str(STOCK), *map(str, args)], executable=str(exe), cwd=RELEASE, env={**env, **settings},
                stdout=out, stderr=subprocess.STDOUT, creationflags=subprocess.CREATE_NO_WINDOW) as child:
            try:
                path = observe.process_image(child)
                proof.update(pid=child.pid, executable=str(path))
                require(path == exe and lab.digest(path) == pins[exe], "Wrong executable")
                proof["exitCode"] = child.wait(timeout=240)
                require(proof["exitCode"] == 0, f"Sample exited {child.returncode} in {folder}")
            finally:
                if child.poll() is None:
                    child.kill()
    finally:
        proof["processElapsedMs"] = (time.monotonic_ns()-start)//1_000_000
        lab.write(folder / (STEM + "-launch.json"), proof)
    return validate_run(folder, parse(checked_bytes(Path(target["frame"]["report"]))), proof, reference_data)


def object_descriptors(run):
    """Join this frame's slot/generation to its presented content before comparing runs."""
    keys = run["materialKeys"]
    descriptors = {(k["slot"], k["generation"]): k["descriptor"] for k in keys}
    draws = run["projected"]["draws"]
    require(len(keys) == len(descriptors) > 0 and
            {(d["materialSlot"], d["materialGeneration"]) for d in draws} == descriptors.keys(),
            "Incomplete or ambiguous presented material inventory")
    mapped = {(d["objectId"], d["submesh"]): descriptors[d["materialSlot"], d["materialGeneration"]]
              for d in draws}
    require(len(mapped) == len(draws), "Ambiguous object/submesh correspondence")
    return mapped


def summarize(runs):
    require(len(runs) == 4 and len({r["runId"] for r in runs}) == 4, "Expected four separate runs")
    bindings = [object_descriptors(r) for r in runs]
    require(all(b == bindings[0] for b in bindings[1:]), "Object/submesh descriptor changed")
    comparisons = [dict(before=a["runId"], after=b["runId"],
                        **compare(a["projected"]["draws"], b["projected"]["draws"]))
                   for a, b in combinations(runs, 2)]
    return dict(comparisons=comparisons, allImagesMatch=all(not r["rgb8"]["differentPixels"] for r in runs),
                allTupleSequencesMatch=all(z["sameTupleSequence"] for z in comparisons),
                allLogicalSequencesMatch=all(z["sameLogicalSequence"] for z in comparisons),
                distinctOrderHashes=len({r["projected"]["orderHash"] for r in runs}),
                historicalAttribution="unresolved")


def run_pins(folder, run):
    pins = {folder / "projection.txt": run["transcriptSha256"]}
    for suffix, key in ((".json", "reportSha256"), (".ppm", "imageSha256"), ("-native.json", "nativeSha256"),
                        ("-launch.json", "launchSha256"), (".log", "logSha256")):
        pins[folder / (STEM + suffix)] = parity.checksum(run["frame"][key], key)
    return pins


def audit_evidence(study_tag):
    """Recheck the registered snapshot without executing any binary or importing archived code."""
    require(study_tag == ARCHIVED_STUDY, "Wrong frozen projection study")
    folder = HOME / study_tag
    index = FROZEN / "index.json"
    inventory = parse(checked_bytes(index, INDEX_SHA256))
    ledger = parse(checked_bytes(ROOT / "feature_list.json"))
    result_path = folder / "result.json"
    doc = registered(ledger, study_tag, result_path)
    expect(doc, schema="RVX.TransparentProjection.v2", passed=True, historicalAttribution="unresolved")
    build_path = HOME / ARCHIVED_BUILD / "result.json"
    build_hash = parity.registered_hash(build_path, ledger, ARCHIVED_BUILD)
    require(inventory["reports"][ARCHIVED_BUILD] == doc["pins"][str(build_path)] == build_hash,
            "Wrong frozen observer build")

    # Keep original paths in the host receipts. Read historical copies for
    # every indexed file, even when a new live build happens to match it.
    frozen = {}
    for name, h in inventory["files"].items():
        path = ROOT / name
        if str(path) in doc["pins"]:
            require(doc["pins"][str(path)] == h, "Frozen input identity changed")
            frozen[path] = FROZEN / name
    require({SOURCE, STOCK, HERE / "TransparentOrder.inl", HERE / "transparent.py"} <= frozen.keys(),
            "Missing frozen observer input")
    exe, original = verify_host(ARCHIVED_BUILD, frozen=frozen)
    ref = reference(original, frozen=frozen, commit=doc["commit"])
    require({str(k): v for k, v in original.items()} == doc["pins"], "Incomplete observer input inventory")
    expect(doc, reference=ref[3]["frame"], referenceDraws=ref[3]["draws"])
    pins = {frozen.get(p, p): h for p, h in original.items()}
    pins[index] = INDEX_SHA256
    pins[result_path] = parity.registered_hash(result_path, ledger, study_tag)
    for path in (Path(__file__).resolve(), Path(parity.__file__), Path(parity.matrix.__file__),
                 Path(observe.__file__), Path(host.__file__)):
        pins[path] = lab.digest(path)
    baseline = parse(checked_bytes(Path(doc["reference"]["report"]), doc["reference"]["reportSha256"]))
    view = baseline["visualContractReceipt"]["renderExecutionReceipt"]["viewIdentity"]
    runs = []
    for i, saved in enumerate(doc["runs"], 1):
        run_dir = folder / f"{study_tag}-{i}"
        paths = run_pins(run_dir, saved)
        lab.verify_pins(paths)
        pins.update(paths)
        launch = parse(checked_bytes(run_dir / (STEM + "-launch.json")))
        expect(launch, executable=str(exe), executableSha256=original[exe], argv0=str(STOCK), cwd=str(RELEASE))
        expect(launch["settings"], RVX_VALIDATION_RUN_ID=launch["runId"], RVX_VALIDATION_PRESET="win_x64_release",
               RVX_VALIDATION_SOURCE_COMMIT=doc["commit"],
               RVX_VULKAN_VALIDATION_REPORT_PATH=str(run_dir / (STEM + "-native.json")))
        measured = validate_run(run_dir, baseline, launch, ref)
        require(measured == saved, "Archived projection differs from its raw recording")
        report = parse(checked_bytes(Path(measured["frame"]["report"]), measured["frame"]["reportSha256"]))
        expect(report["visualContractReceipt"]["renderExecutionReceipt"], viewIdentity=view)
        runs.append(measured)
    summary = summarize(runs)
    expect(doc, **summary)
    lab.verify_pins(pins)
    return dict(schema="RVX.TransparentProjection.Audit.v1", source=study_tag, commit=doc["commit"],
                sourceSha256=pins[result_path], frozenIndexSha256=INDEX_SHA256,
                scope=doc["scope"], reference=doc["reference"], viewIdentity=view, runs=runs,
                objectDescriptorsMatch=True, inputCount=len(original), frozenInputs=len(frozen),
                pins={str(p): h for p, h in pins.items()}, **summary)


def audit(tag, study_tag):
    root = HOME / tag
    require(not os.path.lexists(root) and root.resolve() == root, "Preserve earlier evidence")
    root.mkdir()
    result = dict(passed=False)
    try:
        result.update(audit_evidence(study_tag))
        result["passed"] = True
    except Exception as error:
        result["failure"] = f"{type(error).__name__}: {error}"
        raise
    finally:
        lab.write(root / "result.json", result)


def observe_runs(tag, host_tag):
    root = HOME / tag
    require(not os.path.lexists(root) and root.resolve() == root, "Preserve earlier evidence")
    exe, pins = verify_host(host_tag)
    ref = reference(pins)
    lab.verify_pins(pins)
    root.mkdir()
    result = dict(schema="RVX.TransparentProjection.v2", passed=False, commit=ref[1]["sourceCommit"],
                  reference=ref[3]["frame"], referenceDraws=ref[3]["draws"],
                  scope="Single-view frame-bound mesh inventory at the end of CPU preparation. No GPU order, cross-version "
                        "identity or root cause inferred from historical hashes. Ordinals are zero-based.",
                  pins={str(k):v for k,v in pins.items()}, runs=[], comparisons=[])
    try:
        runs = result["runs"]
        for i in range(4):
            row = launch_one(root / f"{tag}-{i+1}", exe, pins, ref)
            runs.append(row)
            print(row["runId"], row["projected"]["orderHash"], row["rgb8"], flush=True)
        result.update(summarize(runs), objectDescriptorsMatch=True)
        lab.verify_pins(pins)
        require(lab.gorge.revision() == result["commit"], "Changed source commit")
        for run in runs:
            lab.verify_pins(run_pins(Path(run["frame"]["report"]).parent, run))
        result["passed"] = True
    except Exception as error:
        result["failure"] = f"{type(error).__name__}: {error}"
        raise
    finally:
        lab.write(root / "result.json", result)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=("build", "observe", "audit"))
    parser.add_argument("tag")
    parser.add_argument("--host")
    args = parser.parse_args()
    require(__debug__ and os.name == "nt" and Path.cwd().resolve() == ROOT and HOME.resolve(strict=True) == HOME
            and all(re.fullmatch("[a-z][a-z0-9-]{0,28}", t) for t in (args.tag, args.host or args.tag))
            and bool(args.host) == (args.action != "build"), "Expected local Release tags")
    if args.action == "build":
        build(args.tag)
    elif args.action == "audit":
        audit(args.tag, args.host)
    else:
        observe_runs(args.tag, args.host)
