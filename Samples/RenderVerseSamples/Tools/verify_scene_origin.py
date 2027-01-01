"""Capture the actual package at its original make location and pair it with a relocation.

Use task() once per source role, then compare_task() with the separately accepted
migration campaign. A comparison never starts or modifies the relocated product.
"""
import argparse
from datetime import datetime, timedelta
import itertools
import json
import os
from pathlib import Path
import re
import sys
import tempfile

import verify_scene_migration as migration
from matrix import checked_bytes, digest, expect, parse, require, uint


BASE, LAB = migration.BASE, migration.LAB
QUALIFICATION_PREFIX = migration.QUALIFICATION_PREFIX
ENTRY = migration.TOOLS + "verify_scene_origin.py"
ROLES = tuple(itertools.product(migration.TAGS, migration.TARGETS, migration.BACKENDS))
RUN = "RVX.ScenePackageOrigin.v1"
REVIEW = "RVX.ScenePackageOriginComparison.v1"


def plan(key, argv):
    args = [*argv, "--output", "build/RVXBatch01/" + key + ".json"]
    cmd = f"& '{Path(sys.executable).as_posix()}' -B -X utf8 {ENTRY} " + " ".join(
        "'" + v + "'" if i and args[i-1] == "--package" else v for i, v in enumerate(args))
    return key, args, cmd


def case_id(batch, tag, profile, api):
    require(re.fullmatch("origin09[a-z0-9]{1,32}", batch) and (tag, profile, api) in ROLES,
            "Unexpected original package role")
    return "-".join((batch, tag, profile, api))


def task(batch, tag, profile, api, package, pin, make_id):
    key = case_id(batch, tag, profile, api)
    site = Path(package).absolute()
    require(site.parent.parent == LAB and site.name == migration.TAGS[tag] and
            re.fullmatch(r"[a-zA-Z0-9][a-zA-Z0-9._+-]{0,95}", site.parent.name) and
            ".." not in site.parts and not any(c in str(site) for c in ("'", "\r", "\n", "\x00")) and
            re.fullmatch("ship09-make-" + tag + r"(?:-r[0-9]+)?", make_id) and
            re.fullmatch("[0-9a-f]{64}", pin), "Invalid make directory or identity")
    return plan(key, ["--batch", batch, "--tag", tag, "--profile", profile, "--backend", api,
                      "--package", site.as_posix(), "--manifest-sha256", pin, "--make-id", make_id])


def compare_task(batch, migrated):
    require(re.fullmatch("origin09[a-z0-9]{1,32}", batch) and re.fullmatch("ship09[a-z0-9]+", migrated),
            "Unexpected campaign")
    return plan(batch + "-compare-" + migrated, ["--batch", batch, "--compare", migrated])


def registered(ledger, spec, *, fresh):
    key, argv, cmd = spec
    active = migration.joint.active(ledger)
    entry, = [v for v in active["verification"] if v["id"] == key]
    expect(entry, command=cmd, required=True, expectedArtifact=argv[-1])
    target = LAB / (key + ".json")
    require(BASE / argv[-1] == target and LAB.resolve(strict=True) == LAB, "Unexpected result directory")
    if fresh:
        require(Path.cwd() == BASE and sys.argv[1:] == argv and not os.path.lexists(target) and
                not any(r["verificationId"] == key for r in active["evidence"]), "Occupied or changed task")
    return target


def pinned(ledger, key, suffix=".json"):
    return migration.history.registered_hash(LAB / (key + suffix), ledger, key)


def original(ledger, site, tag, pin, make_id, commit):
    """Check against the make result and measured input set even before the first copy."""
    scene = migration.TAGS[tag]
    built = migration.joint.load_evidence(ledger, make_id, LAB / (make_id + ".log"))
    expect(built, scene=scene, manifestSha256=pin, version=site.parent.name)
    require(site == LAB / built["version"] / scene and site.parent.parent == LAB and
            site.resolve(strict=True) == site, "Not the package made in the registered workspace")
    make_plan, = [v for v in migration.joint.active(ledger)["verification"] if v["id"] == make_id]
    destinations = [site.as_posix(), site.relative_to(BASE).as_posix()]
    require(any(re.search(r"(?:^| )--output " + re.escape(path) + r"(?: |$)", make_plan["command"])
                for path in destinations), "Unregistered original make location")
    require(migration.bundle.verify(site, pin, scene) == built, "Original package changed since make")
    doc = parse(checked_bytes(site / migration.bundle.MANIFEST, pin))
    paged = tag in migration.joint.SELECTION
    expect(doc, schema="RVX.LocalCookedScene", schemaVersion=1, scene=scene, version=built["version"],
           backend="DX12", profile="realtime", platform="windows-x64", virtualGeometry=paged)
    index = {item["path"]: item["sha256"] for item in doc["files"]}
    require(len(index) == len(doc["files"]) == built["fileCount"], "Duplicate package file")
    exe = migration.bundle.HOST
    source, prepared, identity = migration.qualified_inputs(ledger, index[exe], commit)
    binary = migration.transport.BIN.relative_to(migration.transport.BUILD).as_posix() + "/"
    folder = "Assets/" + migration.bundle.SCENES[scene][0] + "/"
    for name in (exe, folder+"catalog.json", folder+"renderverse-samples.json"):
        require(index[name] == source[binary+name], "Changed original release input: " + name)
    prefix = "Tests/Fixtures/Gfx25CandidateShaders/"
    shaders = {"Shaders/"+k[len(prefix):]: h for k, h in source.items() if k.startswith(prefix)}
    require(len(shaders) == 348 and {k: h for k, h in index.items() if k.startswith("Shaders/")} == shaders,
            "Wrong original shader inventory")
    descriptor = None
    if paged:
        case = prepared["cases"][tag]
        descriptor = parse(checked_bytes(site / "Geometry/descriptor.json", case["descriptorSha256"]))
        expect(descriptor, meshIndex=migration.joint.SELECTION[tag], scene=scene, maxResidentPages=12, maxInFlight=4)
        require(descriptor == case["description"] and descriptor["pagesSha256"] == index["Geometry/geometry.rvpages"],
                "Wrong original geometry stream")
    product = dict(**built, package=str(site), host=index[exe], descriptor=descriptor,
                   budgetPolicy=migration.bundle.budget_policy(doc), **identity,
                   localDlls=sorted(k for k in index if k.lower().endswith(".dll")), use=doc["assetUse"])
    migration.check_make_release(product, make_id)
    return product


def origin_modules(paths, product, *, windows_root=None, registered_vulkan=None):
    """Only manifest-listed root-level application images may originate in the build tree."""
    site = Path(product["package"])
    require(site.parent.parent == LAB, "Unexpected original package directory")
    system = Path(os.environ["SystemRoot"]) if windows_root is None else windows_root
    roots = [migration.module_path(system / k)[0] for k in ("System32", "SysWOW64", "WinSxS")]
    if registered_vulkan is None:
        registered_vulkan = migration.registered_vulkan_modules(migration.vulkan_manifest_registrations())
    expected = {migration.bundle.HOST.lower(), *(k.lower() for k in product["localDlls"])}
    found, sources, extras = set(), {}, set()
    for item in paths:
        canonical, resolved = migration.module_path(item)
        name = canonical.name.lower()
        row = dict(path=str(canonical), name=name, resolved=resolved)
        if name in expected or item.name.lower() in expected:
            require(resolved and item.parent == canonical.parent == site and name in expected and
                    item.name.lower() == name, "Application module outside the original package: " + str(item))
            found.add(name)
            row["source"] = "package"
        else:
            require(not item.is_relative_to(BASE) and not canonical.is_relative_to(BASE),
                    "Unexpected module from the source or build tree")
            extras.add(item.name.lower())
            if resolved and canonical in registered_vulkan:
                row.update(source="registered-vulkan", registrations=registered_vulkan[canonical])
            elif resolved and any(canonical.is_relative_to(root) for root in roots):
                row["source"] = "windows"
            else:
                row["source"] = "unclassified"
        sources[canonical] = row
    require(found == expected, "Missing original module: " + str(sorted(expected - found)))
    modules = [sources[k] for k in sorted(sources)]
    return dict(verified=sorted(found), externalNames=sorted(extras), modules=modules,
                unclassifiedPaths=[v["path"] for v in modules if v["source"] == "unclassified"])


def pixels(data, profile):
    if profile == "uhd":
        return migration.uhd.pixels(data)
    require(profile in migration.TARGETS and data.startswith(migration.matrix.HEADER) and
            len(data) == len(migration.matrix.HEADER) + 2560*1440*3, "Wrong original 2K frame")
    rgb = migration.np.frombuffer(data, migration.np.uint8, offset=len(migration.matrix.HEADER)).reshape(-1, 3)
    require(migration.np.any(rgb != rgb[0]), "Uniform original image")
    return rgb


def interval(info):
    a, b = (datetime.fromisoformat(info[k]) for k in ("start", "end"))
    require(a.utcoffset() == b.utcoffset() == timedelta(0) and a < b, "Invalid UTC process interval")
    return a, b


def evidence_stem(key):
    return LAB / (key + "-evidence") / "frame"


def read_original(product, tag, profile, api, key, commit):
    stem = evidence_stem(key)
    folder = stem.parent
    names = {"frame.json", "frame.ppm", "frame.log", "frame-native.json", "launch.json"}
    require(folder.resolve(strict=True) == folder and not folder.is_symlink() and
            {p.name for p in folder.iterdir()} == names, "Unexpected original evidence files")
    raw = {name: checked_bytes(folder/name) for name in sorted(names)}
    info = parse(raw["launch.json"])
    site = Path(product["package"])
    scratch = Path(info["workingDirectory"]).parent
    require(scratch.parent == Path(tempfile.gettempdir()).resolve(strict=True) and
            scratch.name.startswith("RenderVerseX relocated ") and not scratch.is_relative_to(BASE),
            "Wrong original process sandbox")
    expect(info, runId=key, executable=str(site / migration.bundle.HOST), executableSha256=product["host"],
           arguments=migration.arguments(site, tag, profile, api, stem, policy=product["budgetPolicy"]),
           environment=migration.child_environment(os.environ, scratch, key, api, commit, stem), exitCode=0,
           workingDirectory=str(scratch / "Unrelated working directory"), freshDirectory=True,
           argumentsFromUnrelatedDirectory=True)
    interval(info)
    uint(info, "moduleSamples", minimum=1)
    modules = origin_modules([Path(p) for p in info["modulePaths"]], product)
    text = raw["frame.log"].decode("utf-8-sig", "replace")
    migration.transport.check_log(text, api)
    require(migration.matrix.check_log(folder / "frame.log") == digest(raw["frame.log"]), "Changed launch log")
    if profile == "uhd":
        migration.uhd.check_extent(text, api)
    migration.transport.check_native(parse(raw["frame-native.json"]), api)
    # The common verifier replays real leaf visibility and the indirect command stream.
    frame = migration.verify_frame(parse(raw["frame.json"]), product, api, tag, profile, key, stem, commit)
    image = pixels(raw["frame.ppm"], profile)
    require(int(image.max()) - int(image.min()) > 8, "Insufficient original image range")
    return dict(processId=uint(info, "processId", minimum=1),
                start=info["start"], end=info["end"], modules=modules, frame=frame,
                files={name: digest(blob) for name, blob in raw.items()})


def normalize(value):
    return json.loads(json.dumps(value, allow_nan=False))


def execution_fields(frame):
    """Compare workload, not per-process handle identities or asynchronous polling counts."""
    work = {k: frame[k] for k in ("assetId", "actualPath", "directDraws", "deferredPackets",
                                  "transparentDraws", "materialCount", "passes")}
    work["assets"] = {k: {field: row[field] for field in ("artifact", "manifest", "closure")}
                      for k, row in frame["assets"].items()}
    work["gi"] = frame["work"]
    if set(migration.OPAQUE_ORDER_FIELDS) & frame.keys():
        require(all(key in frame for key in migration.OPAQUE_ORDER_FIELDS), "Incomplete opaque source order")
        work[migration.OPAQUE_SOURCE_ORDER] = uint(frame, migration.OPAQUE_SOURCE_ORDER, minimum=1)
        work[migration.COOKED_ORDER_PACKETS] = uint(frame, migration.COOKED_ORDER_PACKETS, bits=32, minimum=1)
    vg = frame["geometry"]
    work["geometry"] = None
    if vg is not None:
        selected = {k: vg[k] for k in ("mesh", "validIndexBytes", "visibility", "active", "commands",
                                        "triangles", "leaves", "source", "surfaces",
                                        "visibilityDigest", "commandDigest", "indexDigest")}
        selected["pages"] = {k: vg["publication"][k] for k in
                             ("meshIndex", "firstPage", "pageCount", "submitted", "published",
                              "evicted", "inFlight", "residentPages")}
        work["geometry"] = selected
    return work


def differences(first, second, prefix=""):
    if isinstance(first, dict) and isinstance(second, dict):
        fields = []
        for name in sorted(first.keys() | second.keys()):
            path = prefix + "." + str(name) if prefix else str(name)
            if name not in first or name not in second:
                fields.append(path)
            else:
                fields.extend(differences(first[name], second[name], path))
        return fields
    return [] if type(first) is type(second) and first == second else [prefix]


def verify_pair_products(source, moved):
    a, b = Path(source["package"]), Path(moved["package"])
    require(a.parent.parent == LAB and not b.is_relative_to(BASE) and
            a.parent.name == b.parent.name == source["version"] and
            a.name == b.name == source["scene"] and
            dict(source, package=str(b)) == moved, "Different make, scene package, or release")


def run_summary(ledger, key, saved, profile):
    folder = evidence_stem(key).parent
    observation = saved["observation"]
    files = observation["files"]
    paths = {name: str(folder / name) for name in files}
    info = parse(checked_bytes(folder / "launch.json", files["launch.json"]))
    expect(info, runId=key, freshDirectory=True, argumentsFromUnrelatedDirectory=True, exitCode=0,
           processId=uint(observation, "processId", minimum=1),
           start=observation["start"], end=observation["end"])
    sample = parse(checked_bytes(folder / "frame.json", files["frame.json"]))
    view = sample["visualContractReceipt"]
    expect(view["renderExecutionReceipt"]["viewIdentity"], role="main", subViewIndex=0,
           sceneRuntimeId=uint(view, "captureSceneRuntimeId", minimum=1),
           cameraEntityPacked=uint(view, "captureCameraEntityPacked", minimum=1))
    camera = {k: view[k] for k in ("cameraBookmarkId", "captureTick", "fixedTimeNumerator",
                                  "fixedTimeDenominator", "deterministicSeed", "manifestContentSha256",
                                  "quality", "requestedPipeline", "observedPipeline")}
    raw = checked_bytes(folder / "frame.ppm", files["frame.ppm"])
    data = pixels(raw, profile)
    f = observation["frame"]
    summary = dict(key=key, processId=info["processId"],
                   result=str(LAB / (key + ".json")), resultSha256=pinned(ledger, key),
                   executable=info["executable"], executableSha256=info["executableSha256"],
                   start=info["start"], end=info["end"], workingDirectory=info["workingDirectory"],
                   evidencePaths=paths, files=files, frame=f["frame"], camera=camera, work=execution_fields(f),
                   exposureHistoryId=uint(f, "exposure", minimum=1), workAccount=f["workAccount"],
                   pageActivity=f["geometry"]["publication"] if f["geometry"] else None)
    return summary, data


def pair_result(source, moved, original_pixels, relocated_pixels):
    before, after = interval(source), interval(moved)
    migration.matrix.validate_intervals([before, after])
    require(source["key"] != moved["key"] and Path(source["workingDirectory"]) != Path(moved["workingDirectory"])
            and Path(source["executable"]) != Path(moved["executable"]) and
            source["executableSha256"] == moved["executableSha256"] and
            source["camera"] == moved["camera"], "Different camera, executable or repeated process")
    delta = migration.compare_pixels(relocated_pixels, original_pixels)
    exact = delta["differentPixels"] == 0
    require(exact == (source["files"]["frame.ppm"] == moved["files"]["frame.ppm"]), "Pixel/digest disagreement")
    changed = differences(source["work"], moved["work"])
    return dict(origin=source, relocated=moved, order="origin-first" if before[1] <= after[0] else "relocated-first",
                pixels=delta, exactPixels=exact, identicalWork=not changed, workDifferences=changed)


def review_migrated(ledger, migrated):
    key = migrated + "-review"
    location = LAB / (key + ".json")
    argv = ["--batch", migrated, "--compare", "--output", location.relative_to(BASE).as_posix()]
    migration.registered(ledger, key, argv, fresh=False)
    saved = migration.joint.load_evidence(ledger, key, location)
    expect(saved, schema="RVX.ScenePackageReview.v1", batch=migrated, passed=True, errors=[],
           evidenceComplete=True, visualApproval=False, performanceQualification=False,
           shippingQualification=False, processCount=24)
    # Do not project original paths into the migration verifier. Its outside-tree
    # package guard, module audit, native and image checks apply unmodified.
    actual = normalize(migration.review_all(ledger, migrated))
    expect(saved, **actual)
    return dict(key=key, path=str(location), sha256=pinned(ledger, key))


def summarize(pairs):
    require(len(pairs) == 24 and {(v["tag"], v["profile"], v["backend"]) for v in pairs} == set(ROLES),
            "Missing or duplicate pair")
    runs = [pair[k] for pair in pairs for k in ("origin", "relocated")]
    for field in ("key", "workingDirectory", "result"):
        values = {v[field] if field == "key" else Path(v[field]) for v in runs}
        require(len(values) == 48, "Repeated process or result: " + field)
    # Windows can reuse a PID after exit. Bind the observed PID to its own UTC launch.
    instances = {(uint(r, "processId", minimum=1), r["start"]) for r in runs}
    require(len(instances) == 48, "Repeated process instance")
    migration.matrix.validate_intervals([interval(v) for v in runs])
    pixel_misses = [v["origin"]["key"] for v in pairs if not v["exactPixels"]]
    work_misses = [v["origin"]["key"] for v in pairs if not v["identicalWork"]]
    return dict(processCount=len(runs), pairCount=len(pairs), originFirst=sum(p["order"] == "origin-first" for p in pairs),
                relocatedFirst=sum(p["order"] == "relocated-first" for p in pairs),
                exactPixels=not pixel_misses, identicalWork=not work_misses,
                pixelMismatchCases=pixel_misses, workMismatchCases=work_misses,
                exactMatch=not pixel_misses and not work_misses, pairs=pairs)


def compare(ledger, batch, migrated, commit):
    reviewed = review_migrated(ledger, migrated)
    groups, pairs = {}, []
    for tag, profile, api in ROLES:
        key = case_id(batch, tag, profile, api)
        other = migration.case_id(migrated, tag, profile, api)
        scene = migration.TAGS[tag]
        source = migration.joint.load_evidence(ledger, key, LAB / (key + ".json"))
        moved = migration.joint.load_evidence(ledger, other, LAB / (other + ".json"))
        for raw, schema, campaign in ((source, RUN, batch), (moved, "RVX.ScenePackageRun.v1", migrated)):
            expect(raw, schema=schema, batch=campaign, evidenceComplete=True, passed=True, errors=[], scene=scene,
                   backend=api, profile=profile, commit=commit, visualApproval=False, performanceQualification=False,
                   shippingQualification=False)
        make = source["madeBy"]
        expect(moved, madeBy=make)
        product = source["package"]
        site = Path(product["package"])
        pin = product["manifestSha256"]
        registered(ledger, task(batch, tag, profile, api, site, pin, make), fresh=False)
        verify_pair_products(product, moved["package"])
        if tag not in groups:
            confirmed = original(ledger, site, tag, pin, make, commit)
            migration.check_campaign_release(confirmed, batch)
            groups[tag] = dict(original=confirmed, relocated=moved["package"], madeBy=make,
                               makeSha256=pinned(ledger, make, ".log"))
        expect(groups[tag], original=product, relocated=moved["package"], madeBy=make)
        expect(source, makeSha256=groups[tag]["makeSha256"])
        actual = read_original(product, tag, profile, api, key, commit)
        require(normalize(actual) == source["observation"], "Changed source launch evidence: " + key)
        first, left = run_summary(ledger, key, source, profile)
        second, right = run_summary(ledger, other, moved, profile)
        pairs.append(dict(tag=tag, scene=scene, profile=profile, backend=api,
                          **pair_result(first, second, left, right)))
    require(len({migration.release_identity(g["original"]) for g in groups.values()}) == 1 and
            len({g["original"]["manifestSha256"] for g in groups.values()}) == 4, "Mixed package releases")
    return dict(migrated=migrated, migrationReview=reviewed, packages=groups, **summarize(pairs))


def finish(result):
    result["evidenceComplete"] = True
    if result["schema"] == REVIEW:
        if not result["exactPixels"]:
            result["errors"].append("Relocated pixels differ from this release's source package")
        if not result["identicalWork"]:
            result["errors"].append("Relocated workload differs from this release's source package")
    result["passed"] = not result["errors"]


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--batch", required=True)
    cli.add_argument("--tag", choices=migration.TAGS)
    cli.add_argument("--profile", choices=migration.TARGETS)
    cli.add_argument("--backend", choices=migration.BACKENDS)
    cli.add_argument("--package", type=Path)
    cli.add_argument("--manifest-sha256")
    cli.add_argument("--make-id")
    cli.add_argument("--compare", metavar="MIGRATION_BATCH")
    cli.add_argument("--output", type=Path, required=True)
    opts = cli.parse_args()
    label = opts.batch
    fields = (opts.tag, opts.profile, opts.backend, opts.package, opts.manifest_sha256, opts.make_id)
    require(all((v is None) == (opts.compare is not None) for v in fields), "Mixed launch and review options")
    spec = compare_task(label, opts.compare) if opts.compare is not None else task(label, *fields)
    ledger = parse(checked_bytes(BASE / "feature_list.json"))
    target = registered(ledger, spec, fresh=True)
    key = spec[0]
    result = dict(schema=REVIEW if opts.compare else RUN, batch=label, passed=False, evidenceComplete=False,
                  visualApproval=False, performanceQualification=False, shippingQualification=False, errors=[],
                  scope="Source and relocation are separate native runs. No timing or visual qualification. "
                        "Process evidence uses distinct launch records, work directories and nonoverlapping UTC "
                        "intervals. Each process is identified by PID and launch time. "
                        "Work comparison excludes handles, per-launch exposure history IDs and page scheduling counters. "
                        "An observed mismatch is retained independently of evidence completeness.")
    try:
        commit = migration.joint.current_commit()
        result["commit"] = commit
        if opts.compare:
            result.update(**compare(ledger, label, opts.compare, commit))
        else:
            tag, profile, api, site, pin, make = fields
            product = original(ledger, site, tag, pin, make, commit)
            migration.check_campaign_release(product, label)
            result.update(scene=migration.TAGS[tag], profile=profile, backend=api, package=product, madeBy=make,
                          makeSha256=pinned(ledger, make, ".log"))
            stem = evidence_stem(key)
            require(not os.path.lexists(stem.parent), "Occupied launch directory")
            stem.parent.mkdir()
            migration.launch(key, product, tag, profile, api, stem, commit)
            result["observation"] = read_original(product, tag, profile, api, key, commit)
            require(migration.bundle.verify(site, pin, migration.TAGS[tag]) ==
                    migration.joint.load_evidence(ledger, make, LAB / (make + ".log")),
                    "Changed original package after launch")
        finish(result)
    except migration.ERRORS as exc:
        result["errors"].append(f"{type(exc).__name__}: {exc}")
    migration.matrix.write_output(target, result)
    print(key, result["errors"] or ("Matched" if opts.compare else "Verified"))
    return 0 if result["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
