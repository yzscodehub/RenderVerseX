"""Replay the internal Bistro motion and lighting study separately from product qualification."""
import argparse
from datetime import datetime, timedelta, timezone
import hashlib
from pathlib import Path
import re
import subprocess
import sys
import time

import joint_run as joint
import analyze_temporal_window as temporal
import matrix
from matrix import checked_bytes, checksum, digest, expect, parse, require, uint
import scene_transport as scene


PREFIX = joint.ORIGINAL_QUALIFICATION_PREFIX
STUDIES = {PREFIX: "mixed09", joint.QUALIFICATION_PREFIX: "mixed09b",
           joint.ORDERED_QUALIFICATION_PREFIX: "mixed09c"}
SOURCE_ORDER_PREFIXES = (joint.QUALIFICATION_PREFIX, joint.ORDERED_QUALIFICATION_PREFIX)
NAME = "bistro-showcase"
MESH = 239
WINDOW = 16
TICKS = tuple(range(105, 121))
STEPS = (0, 0, 0, 1, 2, 3, 4, 5, 4, 3, 2, 1, 0, 0, 0, 0)
ROLES = ("ordinary", "joint", "tight", "damaged")
PAGED = ("joint", "tight")
OPAQUE_SOURCE_ORDER = joint.OPAQUE_SOURCE_ORDER
TAG = "RVX_MIXED_WORLD"
EVENT = re.compile(TAG+r" tick=([0-9]+) step=([0-9]+) sign=([0-9]+) chair=([0-9]+) light=([0-9]+)"
                   r" enabled=([01]) signMesh=234 chairMesh=396")
CORRUPT = "Virtual geometry page assembly failed (page status 6)"


def task(role, api, *, prefix=PREFIX):
    require(prefix in STUDIES, "Unknown mixed qualification prefix")
    study = STUDIES[prefix]
    if role is None:
        require(api is None, "Unexpected comparison backend")
        key, fields = study+"-compare", ["--compare"]
    else:
        require(role in ROLES and api in joint.APIS, "Unknown mixed role or backend")
        key = f"{study}-{role}-{api}"
        fields = ["--role", role, "--backend", api]
    relative = f"build/RVXBatch01/{key}.json"
    args = ["--prefix", prefix, *fields, "--output", relative]
    script = "Tests/RenderQuality/VirtualGeometry/Delivery/mixture.py"
    command = f"& '{Path(sys.executable).as_posix()}' -B -X utf8 {script} "+" ".join(args)
    return key, args, relative, command


def registered(ledger, role, api, current=False, *, prefix=PREFIX):
    key, args, relative, command = task(role, api, prefix=prefix)
    feature = joint.active(ledger)
    plan, = (p for p in feature["verification"] if p["id"] == key)
    expect(plan, command=command, required=True, expectedArtifact=relative)
    if current:
        require(args == sys.argv[1:] and not any(e["verificationId"] == key for e in feature["evidence"]),
                "Unregistered or repeated mixed study")
    return key, scene.ROOT/relative


def product(ledger, api, *, prefix=PREFIX, live=True):
    require(prefix in STUDIES, "Unknown mixed qualification prefix")
    identity = joint.product(ledger, prefix, "gallery56d", live=live)
    import media_programs
    media_programs.validate_final(ledger,identity)
    frozen, entry, record = joint.verify_product(ledger, prefix, identity, "bistro", api, live=live)
    expect(entry["description"], scene=NAME, meshIndex=MESH, maxResidentPages=12, maxInFlight=4)
    return frozen, entry, record


def damage_offset(raw, descriptor):
    """Choose the first corner byte, after the ordinal, in the selected mesh's first page."""
    header, page = joint.source.HEADER, joint.source.PAGE
    require(digest(raw) == descriptor["pagesSha256"] and len(raw) >= header.size, "Wrong original page archive")
    h = header.unpack_from(raw)
    require(h[:5] == (b"RVXVGPG2", 2, 128, 65536, 128) and h[9] == 128+h[5]*80+h[6]*44 <= 64 << 20 and
            len(raw) == h[10] == h[9]+16*h[7] and h[11].hex() == descriptor["meshDigest"] and
            h[12].hex() == digest(raw[:88]+bytes(32)+raw[120:h[9]]) == descriptor["directoryDigest"],
            "Unbound V2 directory")
    for i in range(h[5]):
        item = page.unpack_from(raw, 128+80*i)
        if item[0] == MESH:
            offset, length = item[8:10]
            require(item[1] == item[6] == 0 and item[10] > 0 and h[9] <= offset and
                    item[10]*16 == length <= 65536 and offset+length <= len(raw) and
                    hashlib.sha256(raw[offset:offset+length]).digest() == item[-1], "Invalid selected page")
            return i, offset+4
    raise ValueError("Missing selected Bistro mesh")


def variant(raw, descriptor, role):
    require(role in ("tight", "damaged"), "Only private controls may duplicate the source")
    expect(descriptor, meshIndex=MESH, scene=NAME, maxResidentPages=12, maxInFlight=4)
    page, offset = damage_offset(raw, descriptor)
    # Both controls keep the original page identity. Never reseal a corrupt payload.
    desc = dict(descriptor, maxResidentPages=2, maxInFlight=1)
    if role == "damaged":
        copied = bytearray(raw)
        copied[offset] ^= 0xff
        return desc, copied, dict(page=page, offset=offset, original=raw[offset], mutated=copied[offset])
    return desc, raw, None


def location(role, api, *, prefix=PREFIX):
    key = task(role, api, prefix=prefix)[0]
    root = scene.CAPTURES/key
    stem = root/(NAME+"-deferred")
    return key, root, stem, key+"-"+stem.name


def inputs(root, role, entry, *, create, prefix=PREFIX):
    require(prefix in STUDIES and role in ROLES and root.resolve(strict=True) == root and root.parent == scene.CAPTURES,
            "Unexpected private input location")
    source_root = joint.LAB/(prefix+"-geometry")/"bistro"
    original = entry["description"]
    require(parse(checked_bytes(source_root/"descriptor.json", entry["descriptorSha256"])) == original,
            "Changed original descriptor")
    source = checked_bytes(source_root/"geometry.rvpages", original["pagesSha256"])
    if role == "ordinary":
        return None
    if role == "joint":
        folder, descriptor, data, mutation = source_root, original, source, None
    else:
        folder = root/"private"
        descriptor, data, mutation = variant(source, original, role)
        if create:
            folder.mkdir()
            require(folder.resolve(strict=True) == folder, "Redirected private folder")
            matrix.write_output(folder/"descriptor.json", descriptor)
            with (folder/"geometry.rvpages").open("xb") as out:
                out.write(data)
        require(folder.resolve(strict=True) == folder and {p.name for p in folder.iterdir()} ==
                {"descriptor.json", "geometry.rvpages"}, "Contaminated private control")
        for filename in ("descriptor.json", "geometry.rvpages"):
            require(not (folder/filename).samefile(source_root/filename), "Private file aliases original")
    path = folder/"descriptor.json"
    encoded = checked_bytes(path)
    obj = parse(encoded)
    expect(obj, **descriptor)
    require(obj == descriptor and checked_bytes(folder/"geometry.rvpages") == data, "Wrong private control bytes")
    return dict(path=str(path), descriptor=descriptor, descriptorSha256=digest(encoded), actualPagesSha256=digest(data),
                mutation=mutation)


def arguments(stem, api, selection):
    args = ["--sample", NAME, "--backend", api, "--cooked-shader-root", str(joint.SHADERS/joint.APIS[api]),
            "--pipeline", "deferred", "--render-path", "direct", "--quality", "high", "--view", "hero",
            "--smoke", "--frames", "120", "--capture-tick", "120", "--fixed-delta", "0.0166666666666667",
            "--wait-ready", "--ready-timeout-ms", "1200000", "--ready-max-frames", "2400",
            "--width", "2560", "--height", "1440", "--screenshot", str(stem)+".ppm",
            "--report", str(stem)+".json", "--diagnostics", "--validation", "--showcase-profile", "realtime",
            "--borderless-window", "--capture-window", "16", "--render-budget-mib", "4096", "--geometry-surfaces",
            "--internal-mixed-world", "--showcase-tour", "--scene-gi", "diffuse", "--scene-gi-samples", "1"]
    if selection is not None:
        args.extend(("--virtual-geometry", selection["path"]))
    return args


def launch(role, api, frozen, entry, *, prefix=PREFIX):
    key, root, stem, run = location(role, api, prefix=prefix)
    require(not root.exists() and scene.CAPTURES.resolve(strict=True) == scene.CAPTURES, "Occupied launch directory")
    root.mkdir()
    selection = inputs(root, role, entry, create=True, prefix=prefix)
    args = arguments(stem, api, selection)
    settings, env = joint.make_environment(run, api, frozen["commit"], stem)
    start = datetime.now(timezone.utc).isoformat()
    clock = time.perf_counter_ns()
    with stem.with_suffix(".log").open("xb") as stdout:
        proc = subprocess.run([str(scene.EXE), *args], cwd=scene.BIN, env=env, stdout=stdout, stderr=subprocess.STDOUT,
                              timeout=1500, creationflags=subprocess.CREATE_NO_WINDOW)
    matrix.write_output(root/"launch.json", dict(runId=run, executable=str(scene.EXE), executableSha256=frozen["host"],
        arguments=args, environment=settings, start=start, end=datetime.now(timezone.utc).isoformat(),
        elapsedNs=time.perf_counter_ns()-clock, exitCode=proc.returncode, selection=selection))


def events(text, *, complete):
    rows, entities = [], None
    for line in text.splitlines():
        if TAG not in line:
            continue
        m = EVENT.fullmatch(line)
        require(m and len(rows) < WINDOW, "Malformed or repeated world event")
        tick, step, sign, chair, light, enabled = map(int, m.groups())
        require(tick == TICKS[len(rows)] and step == STEPS[len(rows)] and enabled == int(not 110 <= tick <= 114),
                "Wrong event timing, motion or light toggle")
        ids = (sign, chair, light)
        require(len(set(ids)) == 3 and all(0 < v < 1 << 64 for v in ids) and
                (entities is None or entities == ids), "Missing or replaced world entity")
        entities = ids
        rows.append(dict(tick=tick, step=step, enabled=bool(enabled), sign=sign, chair=chair, light=light,
                         signMesh=234, chairMesh=396))
    if complete:
        require(len(rows) == WINDOW, "Incomplete mixed event window")
    return rows


def transport(row, enabled):
    expect(row, sceneGIRequest="diffuse", sceneGISamples=1)
    stats, gi = row["sceneGI"], row["diffuseGI"]
    require(set(stats) == {*scene.LIGHTS, *scene.TABLES, *scene.WORK, "lightContentKey", "litReflections", "tablesReused"}
            and all(k not in row for k in ("sceneGISamplingFlags", "sceneGIAdaptiveMode", "sceneGIRadianceMode",
                                           "sceneGISurfaceMode")), "Unexpected sampling or transport options")
    temporal.validate_scene_counters(stats, gi, row["frameSequence"], "diffuse", 1)
    scene.check_paths(stats, gi["rays"], gi["hits"], gi["reflectedRays"], 1)
    # LightingFrameOwner excludes a zero-intensity spot. Light count and
    # content must change independently of the reported CPU event.
    expect(stats, directionalCount=1, pointCount=14, spotCount=3 if enabled else 2, shadowTruncated=0,
           **dict(zip(scene.TABLES, scene.SCENES[NAME][2], strict=True)))
    require(stats["shadowVisible"] > 0 and gi["hits"] > 0, "No measured incident light")
    if row["tick"] in (110, 115):
        expect(gi, historySampled=False)
    return dict(stats, rays=gi["rays"], hits=gi["hits"], historySampled=gi["historySampled"])


def event_checks(rows):
    require([r["tick"] for r in rows] == list(TICKS), "Wrong mixed window")
    light_keys = {}
    for i, row in enumerate(rows):
        change = row["event"]
        mode = change["enabled"]
        key = row["transport"]["lightContentKey"]
        require(light_keys.setdefault(mode, key) == key, "Changed light identity outside the switch")
        if i and change["step"] != rows[i-1]["event"]["step"]:
            require(row["sceneRevision"] > rows[i-1]["sceneRevision"], "No scene update on object motion")
    require(light_keys[True] != light_keys[False], "The light switch never reached GI")
    require(len({r["surfaces"]["velocity"] for r in rows}) > 1 and
            len({r["surfaces"]["depth"] for r in rows}) > 1, "No varying presentation inputs")


def opaque_order(row, paged, *, prefix=PREFIX):
    require(prefix in STUDIES, "Unknown mixed qualification prefix")
    if prefix not in SOURCE_ORDER_PREFIXES:
        return uint(row, "executedObjectIdHash", bits=64, minimum=1)
    order = uint(row, OPAQUE_SOURCE_ORDER, bits=64, minimum=1)
    if paged:
        require("executedObjectIdHash" in row and row["executedObjectIdHash"] is None,
                "Paged work must not claim a pure Direct opaque order")
    else:
        require(uint(row, "executedObjectIdHash", bits=64, minimum=1) == order,
                "Pure Direct opaque order disagrees with the recorded source order")
    return order


def replay_window(root, stem, window, frame, role, selection, record, log, *, prefix=PREFIX):
    expect(window, schema="RVX.TemporalCaptureWindow", schemaVersion=1, width=2560, height=1440)
    rows = window["frames"]
    require(type(rows) is list and len(rows) == WINDOW, "Wrong view coverage")
    paged = role in PAGED
    world = events(log, complete=True)
    outputs, common = [], {}
    geometry_identity = None
    reader = joint.command_replay
    if paged:
        desc = selection["descriptor"]
        pages = Path(selection["path"]).parent/"geometry.rvpages"
        raw = checked_bytes(pages, desc["pagesSha256"])
        require(digest(raw) == record["pagesSha256"], "Wrong V2 package in positive arm")
    for i, (row, action) in enumerate(zip(rows, world, strict=True)):
        tick, request, seq = TICKS[i], i+1, frame-WINDOW+i+1
        image = stem.name+("" if tick == 120 else f"-frame-{tick}")+".ppm"
        expect(row, tick=tick, frameSequence=seq, requestId=request, image=image, taaExecuted=True,
               aoExecuted=True, aoConsumed=True, iblExecuted=True, historySampled=True, historyCommitted=True,
               historyResetReasons=0, fallbackUsed=False)
        temporal.validate_history(row, i)
        for key in ("cameraIdentity", "sceneRuntimeId", "surfaceGeneration", "configurationRevision", "temporalEpoch"):
            value = uint(row, key, minimum=1)
            require(common.setdefault(key, value) == value, "Changed capture identity "+key)
        for key in ("drawPlanHash", "transparentOrderHash", "shadowDraws", "localShadowDraws"):
            uint(row, key, minimum=1)
        recorded_order = opaque_order(row, paged, prefix=prefix)
        for key in ("jitterX", "jitterY"):
            temporal.jitter(row[key])
        raster = row["submission"]
        expect(raster, selectedTier="Direct", executedTier="Direct", tierFallbackReason="None",
               indirectOpaqueBatches=0, indirectSourcePackets=0)
        direct = uint(raster, "directOpaqueDraws", minimum=1)
        expect(row, opaqueDraws=None if paged else direct)
        # The motion path can change coverage. Account for exactly one packet
        # replaced by the virtual draw. Indirect command count is not coverage.
        visible = uint(row, "visibleObjects", minimum=1)
        transparent = uint(row, "transparentDraws", minimum=1)
        require(visible == direct+int(paged)+transparent and visible <= scene.SCENES[NAME][2][0],
                "Opaque, transparent and visible work disagree")
        scene.image_bytes(root/image, row["imageSha256"])
        result = dict(tick=tick, frame=seq, request=request, event=action, direct=direct, visible=visible,
                      transparent=transparent, camera=row["cameraIdentity"], jitter=[row["jitterX"], row["jitterY"]],
                      sceneRevision=uint(row, "sourceSceneRevision", minimum=1), directionalDraws=row["shadowDraws"],
                      transparentOrderHash=row["transparentOrderHash"], executedObjectIdHash=row["executedObjectIdHash"],
                      localDraws=row["localShadowDraws"], surfaces=joint.surfaces(row, seq, request),
                      image=image, imageSha256=checksum(row["imageSha256"], "RGB8"),
                      transport=transport(row, action["enabled"]))
        if prefix in SOURCE_ORDER_PREFIXES:
            result[OPAQUE_SOURCE_ORDER] = recorded_order
        if paged:
            e, binding = joint.binding_for(row, desc, seq, request)
            reader.validate(e, MESH, True)
            stable = joint.frozen_binding(e, binding)
            stable.update({k:e[k] for k in ("materialId", "firstPage", "pageCount", "leafCount", "sourceTriangles",
                                             "vertexCount", "submittedCommands")})
            if geometry_identity is None:
                geometry_identity = stable
                meshes = reader.assets(e, scene.ROOT/record["modelPath"], scene.ROOT/record["meshPath"])
                mapping, limit = reader.scatter(raw, meshes, e)
                require(limit == 128 and e["pageCount"] > 2, "Expected the multi-page Bistro source")
                triangles = meshes[MESH].triangles
            require(geometry_identity == stable, "Mesh, material or streaming generation changed in the window")
            kept = reader.commands(e, triangles, mapping, True)
            visibility = joint.visibility_replay.verify_visibility(
                e, binding["localToClipBits"], pages, world_bits=binding["worldMatrixBits"],
                view_projection_bits=binding["viewProjectionBits"])
            require(visibility["passed"], "Observed leaf bits disagree with the submitted clip transform")
            result.update(geometry=e, binding=binding, visibility=visibility, validIndexBytes=12*kept)
        else:
            require("virtualGeometry" not in row and "virtualGeometryBinding" not in row and
                    not any(k.startswith("virtualGeometry") for k in raster), "Virtual evidence on original geometry")
        outputs.append(result)
    event_checks(outputs)
    if paged:
        require(any(r["visibility"]["distinguishesAllVisible"] for r in outputs), "No visible-leaf reduction observed")
    return outputs


def endpoint(sample, window, rows, role, api, frozen, selection, record, run, stem):
    last = window["frames"][-1]
    final = rows[-1]
    frame = final["frame"]
    paged = role in PAGED
    total = final["direct"]+int(paged)
    require(frame >= 120, "Invalid endpoint")
    expect(sample, schemaId="RVX.SampleReport", validationRunId=run, sampleName=NAME, quality="high",
           requestedBackend=api, backend=api, requestedRenderPath="direct", showcaseProfile="realtime",
           actualRenderPath="direct+virtual-geometry" if paged else "direct", assetId=record["assetId"], showcaseTour=True,
           screenshotPath=str(stem)+".ppm", assetLoaded=True, diagnostics=True, fallbackReasons=[],
           submittedFrameSequence=frame, presentedFrameSequence=frame, **joint.QHD, **{"pass": True})
    expect(sample["readiness"], waitRequested=True, ready=True, timeoutMs=1200000, minimumFrames=120, maximumFrames=2400)
    catalog, manifest = (scene.ROOT/record[k+"Path"] for k in ("catalog", "manifest"))
    expect(sample["runtimeComposition"], runtimeOnlyComposition=True, cookedShaderProvider=True,
           cookedResourcePolicy=True, qualifiedCookedShaderProvider=True, sourceShaderFallbackEnabled=False,
           cookedResourceRoot=str(catalog.parent), cookedShaderRoot=str(joint.SHADERS/joint.APIS[api]))
    matrix.asset_location(sample, str(catalog), declared_root=str(catalog.parent), manifest=str(manifest))
    assets = scene.history.check_assets(sample, catalog.parent)
    require(set(assets) == {r["id"] for r in parse(checked_bytes(catalog, record["catalogSha256"]))["assets"]},
            "Incomplete Bistro resources")
    expect(assets[record["assetId"]], artifact=record["modelSha256"])
    fixed = matrix.read_fixed_time(parse(checked_bytes(manifest, record["manifestSha256"])), NAME)
    view = sample["visualContractReceipt"]
    expect(view, satisfied=True, captureTick=120, captureCarryingFrameSequence=frame, cameraBookmarkId="hero",
           requestedPipeline="deferred", observedPipeline="deferred", quality="high", fixedTimeNumerator=1,
           fixedTimeDenominator=60, manifestContentSha256=record["manifestSha256"], deterministicSeed=fixed["deterministicSeed"],
           captureSceneRevision=last["sourceSceneRevision"], captureSurfaceGeneration=last["surfaceGeneration"],
           captureConfigurationRevision=last["configurationRevision"], captureSceneRuntimeId=last["sceneRuntimeId"],
           captureCameraEntityPacked=last["cameraIdentity"])
    exe = view["renderExecutionReceipt"]
    expect(exe, backend=api)
    expect(exe["build"], sourceCommit=frozen["commit"], preset=matrix.PRESET)
    expect(exe["frameIdentity"], frameSequence=frame, sceneRevision=last["sourceSceneRevision"],
           surfaceGeneration=last["surfaceGeneration"], configurationRevision=last["configurationRevision"])
    expect(exe["viewIdentity"], role="main", subViewIndex=0, sceneRuntimeId=last["sceneRuntimeId"],
           cameraEntityPacked=last["cameraIdentity"])
    expect(exe["deferredOpaque"], available=True, status="completed", executedPacketCount=total)
    expect(exe["ambientOcclusion"], viewProjectionMotionObserved=True)
    d = sample["renderDiagnostics"]
    expect(d, completedPresentedFrameSequence=frame, renderSceneFrameSequence=frame, engineRequiredSceneFrameSequence=frame,
           engineRequiredSceneRevision=last["sourceSceneRevision"], activeCameraIdentity=last["cameraIdentity"],
           renderPolicyRequestFrameSequence=frame, renderPolicyPlanFrameSequence=frame, renderPolicyReportFrameSequence=frame,
           nativeValidationEnabled=True, nativeValidationAvailable=True, nativeValidationReadComplete=True,
           nativeValidationWarningCount=0, nativeValidationErrorCount=0, nativeValidationCorruptionCount=0,
           visibleObjectCount=final["visible"], transparentExecutedDrawCount=final["transparent"],
           materialUsedFallback=False, presentedMaterialBindingsAvailable=True, presentedMaterialBindingsOverflow=False,
           opaqueMaterialBindingsAvailable=True, geometrySurfaces=last["geometrySurfaces"], localShadowRequestCount=3,
           spotShadowRequestedCount=3, pointShadowRequestedCount=0, localShadowAtlasReady=True,
           localShadowFallbackReason="", **dict.fromkeys(scene.history.NO_LOSS, 0))
    joint.opaque_lane(d, total, paged)
    temporal.validate_final_frame(window["frames"], sample)
    materials = d["presentedMaterialBindings"]
    require(materials and all(not m["fallbackUsed"] and m["presentationSequence"] == m["frameSequence"] == frame
                              for m in materials), "Incomplete material execution")
    expect(d["workBudget"], enabled=True, deniedUploads=0, poolRejections=0)
    require(all(uint(d["workBudget"]["limits"], k) == 4096 << 20 for k in ("io","decoded","queued","staging","device")),
            "Wrong rendering budget")
    if paged:
        expect(d, virtualGeometry=last["virtualGeometry"], virtualGeometryBinding=last["virtualGeometryBinding"])
        desc = selection["descriptor"]
        joint.binding_for(d, desc, frame, WINDOW, materials)
        joint.page_publication(d["virtualGeometry"], d["virtualGeometryBinding"], d["geometryPageActivity"],
                               uint(d["workBudget"], "epoch", minimum=1), desc["maxInFlight"])
    else:
        require("geometryPageActivity" not in d, "Original geometry cannot claim page activity")
    exposure = scene.check_history(exe, d, frame)
    passes = scene.owners(exe, d, frame, True)
    joint.graph_order(passes, paged)
    require(passes[4].count("LocalShadowAtlasPage") == 3, "No restored local shadow passes")
    item = dict(sceneGIRequest="diffuse", sceneGISamples=1, sceneGI=last["sceneGI"],
                diffuseGIFeatureId=13, presentedFrameSequence=frame)
    scene.counters(d, item, NAME, "diffuse", 1, frame, exe["lighting"])
    expect(last["diffuseGI"], rays=d["diffuseGIRays"], hits=d["diffuseGIHits"], exposureStateContentHash=exposure)
    return dict(assets=assets, fixedTime=fixed, materialCount=len(materials), profileHash=uint(exe, "profileHash", minimum=1),
                geometryPasses=passes[4], pageActivity=d.get("geometryPageActivity"), actualRenderPath=sample["actualRenderPath"])


REJECT = "RVX_MIXED_PAGE_REJECT"
DENIED = re.compile(r"(?:\[\d\d:\d\d:\d\d\] \[[A-Z_]+\] \[(?:info|warning|error)\] )?"+
                    REJECT+r" diagnostic="+re.escape(CORRUPT))


def rejection(text, code, sample, run, api):
    lines = [line for line in text.splitlines() if REJECT in line]
    require(len(lines) == 1 and DENIED.fullmatch(lines[0]), "No unique page corruption rejection")
    require(type(code) is int and code in (0, 1), "Abnormal termination")
    require(not re.search(r"\[(?:critical|fatal|corruption)\]|VK_ERROR_|\bD3D12 CORRUPTION\b", text, re.I),
            "Native failure during corruption control")
    if sample is not None:
        expect(sample, validationRunId=run, sampleName=NAME, requestedBackend=api, backend=api,
               requestedRenderPath="direct", **joint.QHD, **{"pass": code == 0})
        d = sample["renderDiagnostics"]
        for key in ("virtualGeometryBatchCount", "virtualGeometryCommandCount"):
            if key in d:
                expect(d, **{key: 0})
        require(d.get("virtualGeometry") is None and "geometryPageActivity" not in d
                and "virtualGeometryBinding" not in d and sample["actualRenderPath"] != "direct+virtual-geometry",
                "Corrupt input reported successful virtual work")
        if d.get("virtualGeometryDiagnostic"):
            expect(d, virtualGeometryDiagnostic=CORRUPT)
        if not code:
            # Only an explicit, fully reported conventional path can qualify
            # as a successful fallback. It is never a positive geometry arm.
            expect(sample, actualRenderPath="direct", showcaseTour=True)
            expect(d, virtualGeometryRequested=True, virtualGeometryDiagnostic=CORRUPT,
                   virtualGeometryBatchCount=0, virtualGeometryCommandCount=0, virtualGeometry=None,
                   opaqueExecutionCompleted=True, opaqueExecutedDrawCountAvailable=True,
                   renderPolicyExecutedTier="Direct", renderPolicyExecutionStatus="Completed",
                   gpuDrivenOpaqueDirectDrawCount=uint(d, "opaqueExecutedDrawCount", minimum=1))
    else:
        require(code == 1, "Missing fallback report")
    return dict(outcome="rejected" if code else "reportedL0Fallback", diagnostic=CORRUPT,
                virtualGeometryVerified=False, events=events(text, complete=not code))


def inspect(role, api, frozen, entry, record, *, prefix=PREFIX):
    key, root, stem, run = location(role, api, prefix=prefix)
    require(root.resolve(strict=True) == root, "Redirected capture")
    selection = inputs(root, role, entry, create=False, prefix=prefix)
    files = {}

    def read(path):
        raw = checked_bytes(path)
        files[path.name] = digest(raw)
        return raw

    receipt = parse(read(root/"launch.json"))
    env, _ = joint.make_environment(run, api, frozen["commit"], stem)
    expect(receipt, runId=run, executable=str(scene.EXE), executableSha256=frozen["host"], environment=env,
           selection=selection, arguments=arguments(stem, api, selection))
    start, end = (datetime.fromisoformat(receipt[k]) for k in ("start", "end"))
    require(start.utcoffset() == end.utcoffset() == timedelta(0) and start < end and
            abs((end-start).total_seconds()-uint(receipt, "elapsedNs", minimum=1)/1e9) < 1, "Invalid process times")
    log = read(stem.with_suffix(".log")).decode("utf-8-sig", "replace")
    scene.check_native(parse(read(root/(stem.name+"-native.json"))), api)
    scene.check_log(log, api)
    sample_path = stem.with_suffix(".json")
    data = dict(runId=key, role=role, backend=api, scene=NAME, selection=selection, files=files,
                host=frozen["host"], commit=frozen["commit"], start=receipt["start"], end=receipt["end"],
                exitCode=receipt["exitCode"])
    window_path = root/(stem.name+"-window.json")
    if role == "damaged":
        sample = parse(read(sample_path)) if sample_path.is_file() else None
        data.update(rejection(log, receipt["exitCode"], sample, run, api))
        require(selection["actualPagesSha256"] != selection["descriptor"]["pagesSha256"], "Unchanged negative control")
        if not receipt["exitCode"]:
            require(window_path.is_file(), "Reported fallback must carry all sixteen requests")
        if window_path.exists():
            window = parse(read(window_path))
            require(window["frames"] and all("virtualGeometry" not in r and "virtualGeometryBinding" not in r
                                             for r in window["frames"]), "Virtual window from corrupt input")
            require(data["outcome"] == "reportedL0Fallback", "Unexpected completed window on rejection")
            data["fallbackFrames"] = replay_window(root, stem, window, sample["presentedFrameSequence"],
                                                  role, selection, record, log, prefix=prefix)
        # Failed runs can retain partial screenshots. Hash them for replay,
        # without promoting them to a completed temporal observation.
        allowed = {stem.name+".ppm", *(stem.name+f"-frame-{t}.ppm" for t in TICKS[:-1])}
        for p in root.iterdir():
            if p.name in allowed:
                read(p)
    else:
        expect(receipt, exitCode=0)
        require(REJECT not in log and matrix.check_log(stem.with_suffix(".log")) == files[stem.name+".log"],
                "Refusal or changed log in positive arm")
        report = parse(read(sample_path))
        window = parse(read(window_path))
        rows = replay_window(root, stem, window, uint(report, "presentedFrameSequence", minimum=120),
                             role, selection, record, log, prefix=prefix)
        data.update(endpoint(report, window, rows, role, api, frozen, selection, record, run, stem))
        if prefix == joint.ORDERED_QUALIFICATION_PREFIX:
            terminal_order = joint.terminal_source_order(report["renderDiagnostics"], rows[-1], paged=role in PAGED)
            expect(rows[-1], **{OPAQUE_SOURCE_ORDER: terminal_order})
        files.update({r["image"]: r["imageSha256"] for r in rows})
        data.update(outcome="verifiedPaged" if role in PAGED else "verifiedDirect",
                    virtualGeometryVerified=role in PAGED, frames=rows)
    expected = set(files) | ({"private"} if role in ("tight", "damaged") else set())
    require({p.name for p in root.iterdir()} == expected, "Unexpected capture artifacts")
    return data


def compare_pair(left, right, *, prefix=PREFIX):
    require(prefix in STUDIES, "Unknown mixed qualification prefix")
    require((left["role"], right["role"]) in (("ordinary", "joint"), ("ordinary", "tight"), ("joint", "tight")),
            "Wrong comparison role")
    for key in ("scene", "backend", "assets", "host", "commit", "profileHash", "fixedTime"):
        expect(right, **{key: left[key]})
    cases = []
    for a, b in zip(left["frames"], right["frames"], strict=True):
        expect(b, tick=a["tick"], request=a["request"])
        controls = ("jitter", "camera", "visible", "transparent", "directionalDraws", "localDraws",
                    "transparentOrderHash")
        changed = [k for k in controls if a[k] != b[k]]
        if prefix in SOURCE_ORDER_PREFIXES:
            left_order = opaque_order(a, left["role"] in PAGED, prefix=prefix)
            right_order = opaque_order(b, right["role"] in PAGED, prefix=prefix)
            if left_order != right_order:
                changed.append(OPAQUE_SOURCE_ORDER)
        elif a["executedObjectIdHash"] != b["executedObjectIdHash"]:
            changed.append("executedObjectIdHash")
        if a["direct"]+int(left["role"] in PAGED) != b["direct"]+1:
            changed.append("directPacketCoverage")
        for k in ("step", "enabled", "signMesh", "chairMesh"):
            if a["event"][k] != b["event"][k]:
                changed.append(k)
        geometry_changes = []
        if left["role"] in PAGED:
            for field in ("meshIndex", "materialId", "firstPage", "pageCount", "leafCount", "sourceTriangles",
                          "vertexCount", "submittedCommands", "visibleLeaves", "nonEmptyCommands", "visibleTriangles",
                          "modelDigest", "meshDigest", "directoryDigest", "visibilityDigest", "commandDigest", "indexDigest"):
                if a["geometry"][field] != b["geometry"][field]:
                    geometry_changes.append(field)
            for field in joint.TRANSFORM_KEYS:
                if a["binding"][field] != b["binding"][field]:
                    geometry_changes.append(field)
        planes = {k: a["surfaces"][k] == b["surfaces"][k] for k in joint.SURFACES}
        transport_changes = [k for k in a["transport"] if a["transport"][k] != b["transport"][k]]
        difference = scene.rgb_difference(*(scene.image_bytes(scene.CAPTURES/o["runId"]/r["image"], r["imageSha256"])
                                            for o, r in ((left, a), (right, b))))
        work = not (changed or geometry_changes or transport_changes)
        cases.append(dict(tick=a["tick"], changedControls=changed, changedGeometry=geometry_changes,
                          changedTransport=transport_changes, matchedWork=work, sameSurface=planes, rgb8=difference,
                          passed=work and all(planes.values()) and difference["differentPixels"] == 0))
    require([r["tick"] for r in cases] == list(TICKS), "Incomplete mixed comparison")
    return dict(reference=left["runId"], trial=right["runId"], backend=left["backend"], frames=cases,
                matchedWorkFrames=sum(f["matchedWork"] for f in cases),
                exactSurfaceFrames=sum(all(f["sameSurface"].values()) for f in cases),
                exactRGB8Frames=sum(not f["rgb8"]["differentPixels"] for f in cases),
                passed=all(f["passed"] for f in cases))


def collect(ledger, result):
    prefix = result["prefix"]
    intervals, launches = [], set()
    for api in joint.APIS:
        frozen, entry, record = product(ledger, api, prefix=prefix, live=False)
        arms = {}
        for role in ROLES:
            key, path = registered(ledger, role, api, prefix=prefix)
            saved = joint.load_evidence(ledger, key, path)
            expect(saved, schema="RVX.MixedWorldLaunch.v1", passed=True, evidenceComplete=True, errors=[],
                   prefix=prefix, product=frozen, diagnosticOnly=True, performanceQualification=False, visualApproval=False)
            data = inspect(role, api, frozen, entry, record, prefix=prefix)
            expect(saved, observation=data)
            arms[role] = data
            intervals.append(tuple(datetime.fromisoformat(data[k]) for k in ("start", "end")))
            launches.add(data["files"]["launch.json"])
            result["studies"].append(dict(runId=key, outcome=data["outcome"], sha256=scene.history.registered_hash(path, ledger, key)))
        require(arms["joint"]["selection"]["actualPagesSha256"] == arms["tight"]["selection"]["actualPagesSha256"]
                and arms["tight"]["selection"]["descriptor"] == arms["damaged"]["selection"]["descriptor"],
                "Changed pressure or damage controls")
        for a, b in (("ordinary", "joint"), ("ordinary", "tight"), ("joint", "tight")):
            result["comparisons"].append(compare_pair(arms[a], arms[b], prefix=prefix))
        require(product(ledger, api, prefix=prefix, live=False) == (frozen, entry, record), "Changed archived inputs")
    matrix.validate_intervals(intervals)
    require(len(launches) == 8 and len(result["comparisons"]) == 6, "Incomplete mixed workload")
    result["executionVerified"] = True
    return all(p["passed"] for p in result["comparisons"])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", required=True, choices=STUDIES)
    parser.add_argument("--role", choices=ROLES)
    parser.add_argument("--backend", choices=joint.APIS)
    parser.add_argument("--compare", action="store_true")
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    require(Path.cwd() == scene.ROOT and all((x is None) == args.compare for x in (args.role, args.backend)),
            "Unexpected mixed command or directory")
    ledger = parse(checked_bytes(scene.ROOT/"feature_list.json"))
    _, path = registered(ledger, args.role, args.backend, current=True, prefix=args.prefix)
    require(path == args.output.absolute() and not path.exists() and joint.LAB.resolve(strict=True) == joint.LAB,
            "Occupied or redirected output")
    result = dict(schema="RVX.MixedWorldComparison.v1" if args.compare else "RVX.MixedWorldLaunch.v1",
                  prefix=args.prefix, evidenceComplete=False, passed=False, errors=[], studies=[], comparisons=[],
                  diagnosticOnly=True, performanceQualification=False, visualApproval=False,
                  scope="Internal Bistro study only. The world events, submitted geometry, six surfaces and RGB8 "
                        "are separate observations. No per-object pixel attribution. Tight reduces page residency "
                        "and concurrency limits. The corrupted private payload is not a successful VG arm. No timing.")
    try:
        if args.compare:
            passed = collect(ledger, result)
        else:
            frozen, entry, record = product(ledger, args.backend, prefix=args.prefix)
            result["product"] = frozen
            launch(args.role, args.backend, frozen, entry, prefix=args.prefix)
            result["observation"] = inspect(args.role, args.backend, frozen, entry, record, prefix=args.prefix)
            require(product(ledger, args.backend, prefix=args.prefix) == (frozen, entry, record),
                    "Changed product during mixed capture")
            passed = True
        result.update(evidenceComplete=True, passed=passed)
    except joint.ERRORS as exc:
        result["errors"].append(f"{type(exc).__name__}: {exc}")
    matrix.write_output(path, result)
    print(result["errors"] or result.get("observation", {}).get("outcome") or
          [r["trial"] for r in result["comparisons"] if not r["passed"]])
    if not result["passed"]:
        raise SystemExit(1)


if __name__ == "__main__":
    main()
