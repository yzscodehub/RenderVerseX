"""Capture and replay two independent geometry x transport crossovers on Windows.

The six input hashes are tightly packed GBuffer, device depth and velocity rows.
They are distinct from the command and index proof and from the displayed pixels.
All geometry readbacks are opt-in and excluded from performance measurements.
"""
import argparse
from datetime import datetime, timezone
import os
from pathlib import Path
import re
import subprocess
import sys

import numpy as np
import time

import scene_page_inputs as source
import command_replay
import visibility_replay
import matrix
from matrix import checked_bytes, checksum, digest, expect, parse, require, uint
import probe_shader_pair
import scene_ray_programs
import scene_transport as scene
import transport_cost


ROOT = scene.ROOT
LAB = ROOT / "build/RVXBatch01"
SHADERS = scene.BUILD / "Tests/Fixtures/Gfx25CandidateShaders"
NAMES = {"gorge": "rainfall-gorge", "bistro": "bistro-showcase"}
APIS = {"dx12": "DX12", "vulkan": "Vulkan"}
ROLES = {"ordinary": (False, False), "pages": (True, False), "gi": (False, True), "joint": (True, True)}
SURFACES = ("gBuffer0", "gBuffer1", "gBuffer2", "gBuffer3", "depth", "velocity")
FROZEN = ("objectId", "meshAssetId", "materialAssetId", "meshContentRevision", "streamGeneration")
VIRTUAL = ("VirtualGeometryCullLeaves", "VirtualGeometryCompactTriangles", "VirtualGeometryCaptureReadback")
AUDIT = "VirtualGeometrySurfaceReadback"
PAGES_ID = "vg61b-pages"
QHD = dict(width=2560, height=1440)
FRAME = 120
WINDOW = 3
BUDGET = 4096
ERRORS = source.ERRORS + (subprocess.SubprocessError,)
SELECTION = {"gorge": 214, "bistro": 239}
ORIGINAL_QUALIFICATION_PREFIX = "joint09"
QUALIFICATION_PREFIX = "joint09b"
ORDERED_QUALIFICATION_PREFIX = "joint09c"
QUALIFICATION_PREFIXES = (ORIGINAL_QUALIFICATION_PREFIX, QUALIFICATION_PREFIX, ORDERED_QUALIFICATION_PREFIX)
QUALIFICATION_PREDECESSORS = {
    QUALIFICATION_PREFIX: ORIGINAL_QUALIFICATION_PREFIX,
    ORDERED_QUALIFICATION_PREFIX: QUALIFICATION_PREFIX,
}
OPAQUE_SOURCE_ORDER = "recordedOpaqueSourceOrderHash"
MATERIAL_KEYS = ("meshSlot","meshGeneration","meshSourceRevision","materialSlot","materialGeneration",
                 "contentRevision","descriptorRevision","descriptorContentKey")
TRANSFORM_KEYS = ("localToClipBits", "worldMatrixBits", "viewProjectionBits")


def preparation_label(prefix):
    # The first attempt correctly rejected two new cooker publication receipts.
    # Never repurpose that run ID, path or recorded result.
    return prefix + ("-prepare-r2" if prefix == ORDERED_QUALIFICATION_PREFIX else "-prepare")


def command_arguments(prefix, mode, *, nick=None, role=None, api=None):
    fields = ["--prefix",prefix,"--reference","gallery56d","--mode",mode]
    if mode == "capture":
        require(nick in NAMES and api in APIS and role in ROLES, "Unknown capture arm")
        fields.extend(("--scene",nick,"--role",role,"--backend",api))
        key = "-".join((prefix,nick,role,api))
    else:
        require(mode in ("prepare","compare") and nick is None and api is None and role is None,
                "Wrong crossover command")
        key = preparation_label(prefix) if mode=="prepare" else prefix+"-"+mode
        if mode == "prepare":
            for name,index in SELECTION.items():
                fields.extend(("--"+name,str(index)))
    fields.extend(("--output",f"build/RVXBatch01/{key}.json"))
    return key,fields


def registered_task(ledger,prefix,mode,*,nick=None,role=None,api=None,actual=None):
    key,fields = command_arguments(prefix,mode,nick=nick,role=role,api=api)
    if actual is not None:
        require(actual==fields, "Actual crossover arguments differ from the fixed study")
    spec, = [r for r in active(ledger)["verification"] if r["id"]==key]
    python = Path(sys.executable).as_posix()
    script = "Tests/RenderQuality/VirtualGeometry/Delivery/joint_run.py"
    expected = f"& '{python}' -B -X utf8 {script} " + " ".join(fields)
    expect(spec, required=True, command=expected, expectedArtifact=fields[-1])
    return key


def frozen_binding(evidence, bound):
    return {**{k:evidence[k] for k in FROZEN}, **{k:bound[k] for k in MATERIAL_KEYS}}


def cross_transport(before, after, paged):
    fields = ("tick","request","jitter","camera","direct","directionalDraws","localDraws",
              "velocityDraws","transparentOrderHash")
    changed = [k for k in fields if before[k]!=after[k]]
    planes = {k:before["surfaces"][k]==after["surfaces"][k] for k in SURFACES}
    local = []
    if paged:
        # Slot assignments, handle generations and descriptor revisions are
        # specific to a launch. Check them against that launch's completed
        # material list and reject any change during the three-frame window.
        for k in ("meshIndex","materialId","objectId","meshAssetId","materialAssetId","sourceTriangles",
                  "vertexCount","submittedCommands","modelDigest","meshDigest","directoryDigest",
                  "visibilityDigest","commandDigest","indexDigest"):
            if before["geometry"][k]!=after["geometry"][k]:
                changed.append(k)
        changed.extend(k for k in TRANSFORM_KEYS if before["binding"][k]!=after["binding"][k])
        local = [k for k in (*MATERIAL_KEYS,"meshContentRevision","streamGeneration")
                 if before["binding"][k]!=after["binding"][k]]
    return dict(tick=before["tick"], differentInputs=changed, matching=planes, localDifferences=local,
                passed=not changed and all(planes.values()))


def active(ledger):
    feature, = [f for f in ledger["features"] if f["id"] == "gfx-24"]
    return feature


def load_evidence(ledger, key, path):
    entry, = [r for r in active(ledger)["verification"] if r["id"] == key]
    record, = [r for r in active(ledger)["evidence"] if r["verificationId"] == key]
    require(path == ROOT / entry["expectedArtifact"], "Unexpected registered path " + key)
    expect(entry, required=True)
    expect(record, command=entry["command"], exitCode=0, result="passed", artifact=entry["expectedArtifact"])
    return parse(checked_bytes(path, record["artifactSha256"]))


def registered_archive(ledger, prefix):
    key = prefix+"-input-archive"
    output = f"build/RVXBatch01/{prefix}-inputs/index.json"
    command = (f"& '{Path(sys.executable).as_posix()}' -B -X utf8 Tests/RenderQuality/Delivery/transport_cost.py "
               f"--prefix {prefix} --archive --output {output}")
    spec, = (p for p in active(ledger)["verification"] if p["id"] == key)
    expect(spec, required=True, expectedArtifact=output, command=command)
    return ROOT/output


def current_commit():
    value = subprocess.check_output(["git", "-c", "safe.directory=" + ROOT.as_posix(),
        "-C", str(ROOT), "rev-parse", "HEAD"], text=True).strip()
    require(re.fullmatch("[0-9a-f]{40}", value), "Missing revision")
    return value


def fixture(api):
    config = ["cmake", "-DRVX_FIXTURE_MODE=Verify", "-DRVX_SOURCE_DIR=" + str(ROOT),
              "-DRVX_BUILD_DIR=" + str(scene.BUILD), "-DRVX_COOKER=" + str(source.COOKER),
              "-DRVX_BACKEND=" + APIS[api], "-P", str(ROOT / "Tests/CMake/ShowcaseShaderFixture.cmake")]
    text = subprocess.check_output(config, text=True, encoding="utf8", errors="replace", stderr=subprocess.STDOUT)
    match, = re.findall(r"(?m)^-- RVX_SHADER_FIXTURE_SHA256=([0-9a-f]{64})\s*$", text)
    return match


def check_inventory(old, new):
    require(len(old) == 170 and len(new) == 172 and old.keys() < new.keys(),
            "Expected 170 existing programs and two added compute shaders")
    for key, item in old.items():
        expect(new[key], **{k: item[k] for k in
               ("asset", "entry", "target", "export", "defines", *scene_ray_programs.shaders.FIELDS, "runtimeIdentity")})
    added = {}
    for key in sorted(new.keys() - old.keys()):
        item = new[key]
        expect(item, asset="Geometry/VirtualGeometry.hlsl", target="cs_6_0", export=item["entry"], defines=[])
        added[item["entry"]] = dict(path=key, codeSha256=checksum(item["codeSha256"], "compute code"),
                                   identity=item["runtimeIdentity"])
    require(set(added) == {"CSCullLeaves", "CSCompactTriangles"} and
            len({r["codeSha256"] for r in added.values()}) == 2, "Missing independent visibility and index programs")
    return added


def check_revision_inputs(previous, current, executable):
    require(len(previous) == len(current) == 357 and previous.keys() == current.keys() and
            executable in previous, "Revised qualification requires the original 357 input paths")
    require(previous[executable] != current[executable], "Revised qualification reused the original executable")
    require(all(current[k] == pin for k, pin in previous.items() if k != executable),
            "Revised qualification changed a shader, fixture, catalog or manifest")


def product(ledger, prefix, original, *, live):
    root, installed = probe_shader_pair.load(prefix, ledger)
    previous, baseline = probe_shader_pair.load(original, ledger)
    require(len(installed) == 357 and len(baseline) == 353, "Wrong release inventory")
    inputs = {p.relative_to(scene.BUILD).as_posix(): digest(checked_bytes(p))
              for p in transport_cost.inputs(scene.BUILD)} if live else installed
    require(installed == inputs, "The installed executable, asset manifest or shader set changed")
    host = scene.EXE.relative_to(scene.BUILD).as_posix()
    require(all(h == installed[k] for k,h in baseline.items() if k.startswith("Samples/") and k != host),
            "Changed real-scene manifest")
    result = dict(host=installed[host], indexSha256=digest(checked_bytes(root/"index.json")),
                  reference=original)
    if prefix in QUALIFICATION_PREFIXES:
        # Require exact agreement with the measured, post-display medium.
        # The media proof in turn binds the display, both geometry kernels,
        # and all 170 original programs. No final variation is allowed.
        require(original=="gallery56d","Wrong display baseline")
        if prefix in QUALIFICATION_PREDECESSORS:
            predecessor = QUALIFICATION_PREDECESSORS[prefix]
            index = registered_archive(ledger, prefix)
            require(index == root/"index.json", "Wrong revised archive location")
            pin = scene.history.registered_hash(index, ledger, prefix+"-input-archive")
            require(pin == result["indexSha256"] and parse(checked_bytes(index, pin))["files"] == installed,
                    "Changed revised qualification archive")
            old_root, old_files = probe_shader_pair.load(predecessor, ledger)
            old_index = registered_archive(ledger, predecessor)
            require(old_index == old_root/"index.json", "Wrong original qualification archive location")
            old_pin = scene.history.registered_hash(old_index, ledger, predecessor+"-input-archive")
            require(parse(checked_bytes(old_index, old_pin))["files"] == old_files,
                    "Changed original qualification archive")
            if prefix == ORDERED_QUALIFICATION_PREFIX:
                import cooker_receipts
                result["cookerPublications"] = cooker_receipts.verify(old_files, installed, host, live=live)
            else:
                check_revision_inputs(old_files, installed, host)
            result.update(priorArchiveSha256=old_pin, priorExecutableSha256=old_files[host])
        import media_programs
        programs = {api:scene_ray_programs.scene_inventory(root,installed,api) for api in APIS.values()}
        result.update(media_programs.final_reference(ledger,programs))
    else:
        stages = {}
        for api in APIS.values():
            old = scene_ray_programs.scene_inventory(previous, baseline, api)
            new = scene_ray_programs.scene_inventory(root, installed, api)
            stages[api] = check_inventory(old, new)
        result.update(added=stages,unchangedPerBackend=170)
    return result


def source_record(ledger, nick):
    catalog = load_evidence(ledger, PAGES_ID, LAB/(PAGES_ID+".json"))
    expect(catalog, schema="RVX.RealScenePages.v1", evidenceComplete=True, passed=True, errors=[])
    record, = [r for r in catalog["models"] if r["scene"] == NAMES[nick]]
    expect(record, assetId=scene.SCENES[NAMES[nick]][0], clusterSize=128)
    for key in ("catalog", "manifest", "model", "mesh", "pages", "instances"):
        location = ROOT / record[key+"Path"]
        require(location.resolve(strict=True).is_relative_to(ROOT), "Unexpected source location")
        checked_bytes(location, record[key+"Sha256"])
    return record


def settings(record, mesh_index):
    instances = parse(checked_bytes(ROOT / record["instancesPath"], record["instancesSha256"]))
    selected = [r for r in instances if r["mesh"] == mesh_index]
    require(type(mesh_index) is int and selected and all(r["reason"] == "eligible" for r in selected),
            "The source is not a static eligible mesh")
    require(len({r["material"] for r in selected}) == 1, "Conflicting material overrides")
    return dict(scene=record["scene"], meshIndex=mesh_index, modelDigest=record["modelSha256"],
                meshDigest=record["meshSha256"], directoryDigest=record["directorySha256"],
                maxResidentPages=12, maxInFlight=4, pagesSha256=record["pagesSha256"])


def prepare(ledger, prefix, original, selections):
    result = product(ledger, prefix, original, live=True)
    result.update(schema="RVX.JointSceneInputs.v1", prefix=prefix, commit=current_commit(), cases={},
                  verifiedFixtures={api:fixture(api) for api in APIS})
    folder = LAB/(prefix+"-geometry")
    folder.mkdir()
    for nick in NAMES:
        record = source_record(ledger, nick)
        desc = settings(record, selections[nick])
        base = folder/nick
        base.mkdir()
        matrix.write_output(base/"descriptor.json", desc)
        raw = checked_bytes(ROOT/record["pagesPath"], desc["pagesSha256"])
        with (base/"geometry.rvpages").open("xb") as stream:
            stream.write(raw)
        checked_bytes(base/"geometry.rvpages", desc["pagesSha256"])
        result["cases"][nick] = dict(description=desc, descriptorSha256=digest(checked_bytes(base/"descriptor.json")))
    return result


def verify_product(ledger, prefix, identity, nick, api, live=True):
    prepared = registered_task(ledger,prefix,"prepare")
    frozen = load_evidence(ledger, prepared, LAB/(prepared+".json"))
    expect(frozen, prefix=prefix, schema="RVX.JointSceneInputs.v1", passed=True, evidenceComplete=True)
    if live:
        expect(frozen, commit=current_commit())
        require(fixture(api) == frozen["verifiedFixtures"][api], "Unverified live shader fixture")
    for field, value in identity.items():
        require(frozen[field] == value, "Changed comparison product " + field)
    entry = frozen["cases"][nick]
    record = source_record(ledger, nick)
    spec = settings(record, SELECTION[nick])
    expect(entry, description=spec)
    base = LAB/(prefix+"-geometry")/nick
    require(parse(checked_bytes(base/"descriptor.json", entry["descriptorSha256"])) == spec,
            "Wrong geometry descriptor")
    checked_bytes(base/"geometry.rvpages", spec["pagesSha256"])
    return frozen, entry, record


def arguments(prefix, stem, nick, api, role):
    paged, gi = ROLES[role]
    args = ["--sample", NAMES[nick], "--backend", api, "--cooked-shader-root", str(SHADERS/APIS[api]),
            "--pipeline", "deferred", "--render-path", "direct", "--quality", "high", "--view", "hero",
            "--smoke", "--frames", str(FRAME), "--capture-tick", str(FRAME), "--fixed-delta", "0.0166666666666667",
            "--wait-ready", "--ready-timeout-ms", "1200000", "--ready-max-frames", "2400",
            "--width", "2560", "--height", "1440", "--screenshot", str(stem)+".ppm",
            "--report", str(stem)+".json", "--diagnostics", "--validation", "--showcase-profile", "realtime",
            "--borderless-window", "--capture-window", str(WINDOW), "--render-budget-mib", str(BUDGET),
            "--geometry-surfaces"]
    if paged:
        args.extend(("--virtual-geometry", str(LAB/(prefix+"-geometry")/nick/"descriptor.json")))
    if gi:
        args.extend(("--scene-gi", "diffuse", "--scene-gi-samples", "1"))
    return args


def make_environment(run, api, commit, stem):
    native = {"dx12":"RVX_DX12_DEBUG_QUEUE_REPORT_PATH", "vulkan":"RVX_VULKAN_VALIDATION_REPORT_PATH"}
    values = dict(RVX_VALIDATION_RUN_ID=run, RVX_VALIDATION_PRESET=matrix.PRESET, RVX_VALIDATION_SOURCE_COMMIT=commit)
    values[native[api]] = str(stem)+"-native.json"
    # The child gets no study-specific variables from earlier runs.
    env = {k:v for k,v in os.environ.items() if not k.upper().startswith("RVX_")}
    return values, {**env, **values}


def launch(prefix, nick, api, role, frozen):
    key = "-".join((prefix,nick,role,api))
    directory = scene.CAPTURES/key
    stem = directory/(NAMES[nick]+"-deferred")
    require(not directory.exists() and scene.CAPTURES.resolve(strict=True) == scene.CAPTURES,
            "Do not reuse a launch or a redirected capture folder")
    args = arguments(prefix,stem,nick,api,role)
    run = key+"-"+stem.name
    settings, env = make_environment(run,api,frozen["commit"],stem)
    directory.mkdir()
    start = datetime.now(timezone.utc).isoformat()
    clock = time.perf_counter_ns()
    log_path = stem.with_suffix(".log")
    with log_path.open("xb") as log:
        proc = subprocess.run([str(scene.EXE),*args], cwd=scene.BIN, env=env, stdout=log, stderr=subprocess.STDOUT,
                              timeout=1500, creationflags=subprocess.CREATE_NO_WINDOW)
    detail = dict(runId=run, executable=str(scene.EXE), executableSha256=frozen["host"], arguments=args,
                  environment=settings, start=start, end=datetime.now(timezone.utc).isoformat(),
                  elapsedNs=time.perf_counter_ns()-clock, exitCode=proc.returncode)
    matrix.write_output(directory/"launch.json", detail)
    require(proc.returncode == 0, f"Host failed ({proc.returncode}). Retained {log_path}")
    return directory


def binding_for(row, descriptor, frame, request, materials=None):
    evidence, bound = row["virtualGeometry"], row["virtualGeometryBinding"]
    expect(evidence, frameSequence=frame, requestId=request, **{k:descriptor[k] for k in
           ("meshIndex","modelDigest","meshDigest","directoryDigest")})
    expect(bound, frameSequence=frame, requestId=request, **{k:uint(evidence,k,minimum=1) for k in FROZEN})
    for key in ("meshSlot","meshGeneration","materialSlot","materialGeneration"):
        uint(bound,key,bits=32,minimum=1)
    for key in ("meshSourceRevision","contentRevision","descriptorContentKey","descriptorRevision"):
        uint(bound,key,minimum=1)
    for key in ("visibleLeaves","nonEmptyCommands","visibleTriangles","submittedCommands"):
        uint(evidence,key,bits=32,minimum=1)
    clip = visibility_replay.matrix_rows(bound["localToClipBits"])
    require(np.linalg.matrix_rank(np.asarray(clip))==4, "Degenerate local-to-clip matrix")
    visibility_replay.factor_bounds(clip, bound["worldMatrixBits"], bound["viewProjectionBits"])
    if materials is not None:
        match = [m for m in materials if all(m[k] == bound[k] for k in
                 ("materialSlot","materialGeneration","contentRevision","descriptorRevision","descriptorContentKey"))]
        require(match, "No presented binding for the selected material and generation")
        for m in match:
            expect(m, fallbackUsed=False, frameSequence=frame, presentationSequence=frame, shadingModel=0,
                   surfacePathEligibility="DeferredOpaque")
    return evidence, bound


def surfaces(row, frame, request):
    planes = row["geometrySurfaces"]
    expect(planes, frameSequence=frame, requestId=request, **QHD)
    require(set(planes) == {*SURFACES, "frameSequence","requestId","width","height"}, "Wrong audit planes")
    checks = {k:checksum(planes[k], k) for k in SURFACES}
    require(all(int(h,16) for h in checks.values()) and len(set(checks.values())) == len(SURFACES),
            "Missing or aliased geometry surfaces")
    return checks


def page_publication(geometry, binding, activity, budget_epoch, max_in_flight):
    """Match the acknowledged CPU page copy to the submitted stream generation."""
    count = uint(geometry,"pageCount",bits=32,minimum=1)
    expect(activity,assetId=uint(geometry,"meshAssetId",minimum=1),
           streamGeneration=uint(geometry,"streamGeneration",minimum=1),meshIndex=geometry["meshIndex"],
           firstPage=geometry["firstPage"],pageCount=count,submitted=count,published=count,evicted=count,
           inFlight=0,residentPages=0)
    expect(activity, epoch=budget_epoch,meshSlot=uint(binding,"meshSlot",bits=32,minimum=1),
           meshGeneration=uint(binding,"meshGeneration",bits=32,minimum=1),
           sourceRevision=uint(binding,"meshSourceRevision",minimum=1),
           committedContentRevision=uint(geometry,"meshContentRevision",minimum=1))
    require(type(max_in_flight) is int and 1 <= max_in_flight <= 16 and
            type(budget_epoch) is int and budget_epoch > 0, "Invalid page admission")
    # The owner polls before admitting the next batch. The final tranche
    # cannot have been consumed in the same Pump that submitted it.
    minimum = 1 + (count + max_in_flight - 1)//max_in_flight
    require(minimum <= uint(activity,"waitTicks",bits=32,minimum=1) <= 120,
            "Impossible or stale CPU page publication")
    if "enqueueRetries" in activity:
        require(uint(activity,"enqueueRetries",bits=32) <= 120,"Exhausted V6 enqueue retry limit")
    return activity


def opaque_lane(d, total, paged):
    require(type(total) is int and total > 1, "Both samples require real Direct packets")
    expect(d, renderPolicySelectedTier="Direct", renderPolicyExecutedTier="Direct",
           renderPolicyTierFallbackReason="None", renderPolicyExecutionStatus="Completed",
           gpuDrivenRequestedMode="ForceDisabled", gpuDrivenEnabled=False,
           gpuDrivenOpaqueIndirectRequested=False, gpuDrivenOpaqueIndirectEligible=False,
           gpuDrivenOpaqueIndirectSubmitted=False, gpuDrivenOpaqueIndirectBatchCount=0,
           gpuDrivenOpaqueSubmittedSourcePacketCount=0, gpuDrivenOpaqueIndirectDrawUpperBound=0,
           opaqueExecutionCompleted=True, opaqueInstancingExecutedPacketCount=total,
           gpuDrivenOpaqueDirectDrawCount=total-int(paged), opaqueExecutedDrawCountAvailable=not paged,
           opaqueExecutedDrawCount=0 if paged else total)
    if paged:
        expect(d, virtualGeometryRequested=True, virtualGeometryBatchCount=1,
               virtualGeometryCommandCount=uint(d["virtualGeometry"],"submittedCommands",minimum=1),
               virtualGeometryDiagnostic="")
    else:
        require(not any(k.startswith("virtualGeometry") for k in d), "Unexpected virtual submission")


def graph_order(passes, paged):
    geometry = passes[4]
    for name in (*VIRTUAL, AUDIT):
        require(sum(names.count(name) for names in passes.values()) == int(paged or name == AUDIT) and
                geometry.count(name) == int(paged or name == AUDIT), "Wrong surface pass ownership " + name)
    order = [*VIRTUAL[:2], "GBufferPass", VIRTUAL[2]] if paged else ["GBufferPass"]
    order.append("CameraVelocityPass")
    if "ObjectVelocityPass" in geometry:
        order.append("ObjectVelocityPass")
    order.append(AUDIT)
    indices = [geometry.index(k) for k in order]
    require(indices == sorted(indices) and all(geometry.count(k)==1 for k in order),
            "Wrong pass order in the selected feature")


def gi_frame(row, frame, gi):
    if not gi:
        require(all(k not in row for k in ("sceneGI","diffuseGI","sceneGIRequest")), "Unexpected transport")
        return None
    expect(row, sceneGIRequest="diffuse", sceneGISamples=1)
    require(row.get("sceneGISamplingFlags",0) == 0, "Only full-density transport is eligible")
    values = row["diffuseGI"]
    expect(values, requested=True, completed=True, featureId=13, frameSequence=frame, historyFrameSequence=frame,
           historySampled=True, historyCommitted=True, reflectedRays=0, invalidSamples=0, failureMask=0)
    scene.check_paths(row["sceneGI"], uint(values,"rays",minimum=1), uint(values,"hits",minimum=1), 0, 1)
    return {**row["sceneGI"], "rays":values["rays"], "hits":values["hits"]}


def observed_frames(root, stem, window, endpoint, role, descriptor, record, expected):
    paged, gi = ROLES[role]
    expect(window, schema="RVX.TemporalCaptureWindow", schemaVersion=1, **QHD)
    rows = window["frames"]
    require(len(rows)==WINDOW, "Missing motion history sample")
    visible, total, transparency = expected
    results, ids = [], None
    for i, row in enumerate(rows):
        request, frame, tick = i+1, endpoint-WINDOW+i+1, FRAME-WINDOW+i+1
        image = stem.name + ("" if tick==FRAME else "-frame-"+str(tick)) + ".ppm"
        expect(row, tick=tick, requestId=request, frameSequence=frame, image=image, visibleObjects=visible,
               opaqueDraws=None if paged else total, transparentDraws=transparency,
               taaExecuted=True, historySampled=True, historyCommitted=True, historyResetReasons=0,
               iblExecuted=True, aoExecuted=True, aoConsumed=True, fallbackUsed=False)
        expect(row["submission"], selectedTier="Direct", executedTier="Direct", tierFallbackReason="None",
               directOpaqueDraws=total-int(paged), indirectOpaqueBatches=0, indirectSourcePackets=0)
        scene.image_bytes(root/image, row["imageSha256"])
        result = dict(tick=tick, frame=frame, request=request, sceneRevision=uint(row,"sourceSceneRevision",minimum=1),
                      imageSha256=checksum(row["imageSha256"],"RGB8"), image=image,
                      surfaces=surfaces(row,frame,request), transport=gi_frame(row,frame,gi),
                      camera=uint(row,"cameraIdentity",minimum=1), jitter=[row["jitterX"],row["jitterY"]],
                      transparentOrderHash=row["transparentOrderHash"],
                      directionalDraws=uint(row,"shadowDraws",minimum=1), localDraws=uint(row,"localShadowDraws"),
                      velocityDraws=uint(row,"vegetationVelocityDraws"), direct=total-int(paged))
        if paged:
            ev, binding = binding_for(row,descriptor,frame,request)
            group = frozen_binding(ev,binding)
            require(ids is None or group==ids, "Replaced source object, mesh, material or stream across the window")
            ids = group
            pages = ROOT/record["pagesPath"]
            replay = command_replay.replay(ev,pages,ROOT/record["modelPath"],ROOT/record["meshPath"],
                                           mesh_index=descriptor["meshIndex"])
            expect(replay, passed=True, hasVisibleWork=True, pagesSha256=record["pagesSha256"], clusterSize=128)
            oracle = visibility_replay.verify_visibility(
                ev, binding["localToClipBits"], pages, world_bits=binding["worldMatrixBits"],
                view_projection_bits=binding["viewProjectionBits"])
            require(oracle["passed"], "Visibility mismatch " + str(oracle)[:440])
            result.update(binding=binding, geometry=ev, validIndexBytes=replay["validIndexBytes"],
                          visibilityCheck=oracle)
        else:
            require("virtualGeometry" not in row and "virtualGeometryBinding" not in row, "Paged data in L0 window")
        results.append(result)
    return results


def terminal_source_order(diagnostics, terminal, *, paged):
    order = uint(diagnostics, OPAQUE_SOURCE_ORDER, bits=64, minimum=1)
    if paged:
        require("executedObjectIdHash" in terminal and terminal["executedObjectIdHash"] is None,
                "Paged work must not claim a pure Direct opaque order")
    else:
        require(uint(terminal, "executedObjectIdHash", bits=64, minimum=1) == order,
                "Terminal source order disagrees with the pure Direct execution")
    return order


def inspect_run(prefix, nick, api, role, frozen, entry, record):
    name = NAMES[nick]
    paged, gi = ROLES[role]
    key = "-".join((prefix,nick,role,api))
    root = scene.CAPTURES/key
    stem = root/(name+"-deferred")
    run = key+"-"+stem.name
    def path(suffix):
        return root/(stem.name+suffix)
    raw = {k:checked_bytes(path(k)) for k in (".json","-native.json","-window.json",".log")}
    hashes = {path(k).name:digest(data) for k,data in raw.items()}
    launched = checked_bytes(root/"launch.json")
    hashes["launch.json"] = digest(launched)
    receipt = parse(launched)
    settings, _ = make_environment(run,api,frozen["commit"],stem)
    expect(receipt, runId=run, executable=str(scene.EXE), executableSha256=frozen["host"],
           environment=settings, exitCode=0, arguments=arguments(prefix,stem,nick,api,role))
    require(datetime.fromisoformat(receipt["end"]) > datetime.fromisoformat(receipt["start"]) and
            uint(receipt,"elapsedNs",minimum=1), "Invalid launch interval")
    scene.check_native(parse(raw["-native.json"]),api)
    scene.check_log(raw[".log"].decode("utf8","replace"),api)
    require(matrix.check_log(path(".log"))==hashes[path(".log").name], "Log changed")
    report = parse(raw[".json"])
    frame = uint(report,"presentedFrameSequence",minimum=FRAME)
    asset_id, _, _, expected = scene.SCENES[name]
    visible, opaque, transparent = expected
    expect(report, schemaId="RVX.SampleReport", validationRunId=run, sampleName=name, quality="high",
           requestedBackend=api, backend=api, requestedRenderPath="direct", showcaseProfile="realtime",
           actualRenderPath="direct+virtual-geometry" if paged else "direct", assetId=asset_id,
           screenshotPath=str(path(".ppm")), assetLoaded=True, diagnostics=True, fallbackReasons=[],
           submittedFrameSequence=frame, **QHD, **{"pass":True})
    expect(report["readiness"], waitRequested=True, ready=True, timeoutMs=1200000, minimumFrames=FRAME, maximumFrames=2400)
    catalog, manifest = [ROOT/record[n+"Path"] for n in ("catalog","manifest")]
    expect(report["runtimeComposition"], runtimeOnlyComposition=True, cookedShaderProvider=True,
           cookedResourcePolicy=True, qualifiedCookedShaderProvider=True, sourceShaderFallbackEnabled=False,
           cookedResourceRoot=str(catalog.parent), cookedShaderRoot=str(SHADERS/APIS[api]))
    matrix.asset_location(report,str(catalog),declared_root=str(catalog.parent),manifest=str(manifest))
    assets = scene.history.check_assets(report,catalog.parent)
    require(set(assets)=={r["id"] for r in parse(checked_bytes(catalog,record["catalogSha256"]))["assets"]},
            "Incomplete cooked asset set")
    expect(assets[asset_id], artifact=record["modelSha256"])
    config, = [r for r in parse(checked_bytes(manifest,record["manifestSha256"]))["samples"] if r["id"]==name]
    visual = report["visualContractReceipt"]
    expect(visual, satisfied=True, captureTick=FRAME, captureCarryingFrameSequence=frame, cameraBookmarkId="hero",
           requestedPipeline="deferred", observedPipeline="deferred", quality="high", fixedTimeNumerator=1,
           fixedTimeDenominator=60, manifestContentSha256=record["manifestSha256"],
           deterministicSeed=config["fixedTime"]["deterministicSeed"])
    features = visual["renderExecutionReceipt"]
    expect(features, backend=api, available=True, graphComposed=True, executionSucceeded=True,
           presented=True, succeeded=True, requestedRecipe="deferred", resolvedRecipe="deferred", quality="high")
    expect(features["build"],sourceCommit=frozen["commit"],preset=matrix.PRESET)
    expect(features["frameIdentity"], frameSequence=frame, sceneRevision=visual["captureSceneRevision"],
           surfaceGeneration=visual["captureSurfaceGeneration"],configurationRevision=visual["captureConfigurationRevision"])
    expect(features["deferredOpaque"], available=True, status="completed", executedPacketCount=opaque)
    d = report["renderDiagnostics"]
    expect(d, completedPresentedFrameSequence=frame, renderSceneFrameSequence=frame,
           engineRequiredSceneRevision=visual["captureSceneRevision"], engineRequiredSceneFrameSequence=frame,
           activeCameraIdentity=visual["captureCameraEntityPacked"], renderPolicyRequestFrameSequence=frame,
           renderPolicyPlanFrameSequence=frame, renderPolicyReportFrameSequence=frame,
           nativeValidationEnabled=True, nativeValidationAvailable=True, nativeValidationReadComplete=True,
           nativeValidationWarningCount=0, nativeValidationErrorCount=0, nativeValidationCorruptionCount=0,
           visibleObjectCount=visible, transparentExecutedDrawCount=transparent, materialUsedFallback=False,
           presentedMaterialBindingsAvailable=True, presentedMaterialBindingsOverflow=False,
           opaqueMaterialFallbackBindingCount=0, opaqueMaterialBindingsAvailable=True)
    opaque_lane(d, opaque, paged)
    materials = d["presentedMaterialBindings"]
    require(materials and all(not x["fallbackUsed"] and x["frameSequence"]==x["presentationSequence"]==frame
                              for x in materials), "Stale or missing material evidence")
    exposure = scene.check_history(features,d,frame)
    window = parse(raw["-window.json"])
    rows = observed_frames(root, stem, window, frame, role, entry["description"], record, expected)
    last = window["frames"][-1]
    if prefix == ORDERED_QUALIFICATION_PREFIX:
        rows[-1][OPAQUE_SOURCE_ORDER] = terminal_source_order(d, last, paged=paged)
    expect(last, geometrySurfaces=d["geometrySurfaces"], sourceSceneRevision=visual["captureSceneRevision"],
           cameraIdentity=visual["captureCameraEntityPacked"], shadowDraws=d["directionalShadowDrawCount"],
           localShadowDraws=d["localShadowCasterDrawCount"])
    if paged:
        binding_for(d,entry["description"],frame,WINDOW,materials)
        if prefix!="vg64a":
            require("enqueueRetries" in d["geometryPageActivity"],"Missing upload pressure observation")
        page_publication(d["virtualGeometry"], d["virtualGeometryBinding"], d["geometryPageActivity"],
                         uint(d["workBudget"],"epoch",minimum=1), entry["description"]["maxInFlight"])
        expect(last, virtualGeometry=d["virtualGeometry"],virtualGeometryBinding=d["virtualGeometryBinding"])
    else:
        require("geometryPageActivity" not in d, "Unexpected page activity for ordinary mesh")
    expect(d, diffuseGIRequested=gi, diffuseGICompleted=gi)
    if gi:
        passes = scene.owners(features,d,frame,nick!="gorge")
        view = dict(sceneGIRequest=last["sceneGIRequest"], sceneGISamples=last["sceneGISamples"],
                    sceneGI=last["sceneGI"], diffuseGIFeatureId=last["diffuseGI"]["featureId"],
                    presentedFrameSequence=last["frameSequence"])
        scene.counters(d,view,name,"diffuse",1,frame,features["lighting"])
        expect(last["diffuseGI"],rays=d["diffuseGIRays"],hits=d["diffuseGIHits"],exposureStateContentHash=exposure)
    else:
        passes = scene.history.owners(features,False,False)
        expect(d,diffuseGIRays=0,diffuseGIHits=0)
    graph_order(passes,paged)
    if nick == "gorge":
        require("ObjectVelocityPass" in passes[4] and "RiverSurface" in passes[6] and
                d["vegetationVelocityDraws"] > 0, "Missing actual river or vegetation work")
    return dict(schema="RVX.JointSceneLaunch.v1", prefix=prefix, runId=key, backend=api, scene=name, role=role,
                start=receipt["start"], end=receipt["end"], host=frozen["host"], commit=frozen["commit"],
                files=hashes, assets=assets, directDraws=d["gpuDrivenOpaqueDirectDrawCount"],
                materialCount=len(materials), feature4=passes[4], feature13=passes[13],
                cpuPageActivity=d.get("geometryPageActivity"),
                profileHash=features["profileHash"], frames=rows,
                observedCulling=any(x["visibilityCheck"]["distinguishesAllVisible"] for x in rows) if paged else None)


def pair(left,right):
    """Compare matched presentations. Keep execution and image gates separate."""
    for k in ("scene","backend","assets","host","commit","profileHash"):
        require(left[k] == right[k], "Unmatched " + k)
    ordered = ORDERED_QUALIFICATION_PREFIX in (left.get("prefix"), right.get("prefix"))
    if ordered:
        for report in (left,right):
            expect(report,prefix=ORDERED_QUALIFICATION_PREFIX)
            require([r["tick"] for r in report["frames"]] == list(range(FRAME-WINDOW+1, FRAME+1)),
                    "Incomplete ordered comparison window")
    rows=[]
    for a,b in zip(left["frames"],right["frames"],strict=True):
        for key in ("tick","jitter","camera","request","directionalDraws","localDraws","velocityDraws",
                    "transparentOrderHash"):
            require(a[key]==b[key], "Scene content changed: "+key)
        require(a["direct"] == b["direct"]+1, "Expected precisely one replaced packet")
        diff = scene.rgb_difference(*[scene.image_bytes(scene.CAPTURES/v["runId"]/r["image"],r["imageSha256"])
                                      for v,r in ((left,a),(right,b))])
        planes = {k:a["surfaces"][k]==b["surfaces"][k] for k in SURFACES}
        same = a["transport"] == b["transport"]
        rows.append(dict(tick=a["tick"], matching=planes, transportEqual=same, rgb8=diff,
                         passed=all(planes.values()) and same and not diff["differentPixels"]))
        if ordered and a["tick"] == FRAME:
            hashes = [uint(r,OPAQUE_SOURCE_ORDER,bits=64,minimum=1) for r in (a,b)]
            equal = hashes[0] == hashes[1]
            rows[-1].update(recordedOpaqueSourceOrderHashes=hashes, recordedOpaqueSourceOrderEqual=equal)
            rows[-1]["passed"] = rows[-1]["passed"] and equal
    return dict(passed=all(r["passed"] for r in rows), frames=rows)


def collect(ledger, prefix, identity):
    records = {}
    spans=[]
    pairs={}
    toggles={}
    for nick in NAMES:
        for api in APIS:
            frozen,entry,record = verify_product(ledger,prefix,identity,nick,api,live=False)
            roles={}
            for role in ROLES:
                key = registered_task(ledger,prefix,"capture",nick=nick,role=role,api=api)
                original = load_evidence(ledger,key,LAB/(key+".json"))
                expect(original,passed=True,evidenceComplete=True,errors=[],performanceQualification=False)
                checked = inspect_run(prefix,nick,api,role,frozen,entry,record)
                require(original["data"] == checked, "Original frame or binding drift: "+key)
                spans.append((checked["start"],checked["end"]))
                records[key] = checked
                roles[role] = checked
            for a,b in (("ordinary","pages"),("gi","joint")):
                pairs["-".join((nick,api,b))]=pair(roles[a],roles[b])
            for a,b in (("ordinary","gi"),("pages","joint")):
                lhs,rhs=roles[a],roles[b]
                require(lhs["directDraws"]==rhs["directDraws"] and lhs["assets"]==rhs["assets"],
                        "Geometry inputs changed with transport")
                toggles["-".join((nick,api,b))]=[cross_transport(before,after,a=="pages")
                    for before,after in zip(lhs["frames"],rhs["frames"],strict=True)]
    culling = {k:r["observedCulling"] for k,r in records.items() if r["role"] in ("pages","joint")}
    require(len(culling)==8,"Incomplete culling observations")
    windows=sorted((datetime.fromisoformat(a),datetime.fromisoformat(b)) for a,b in spans)
    require(len(windows)==16 and all(windows[i-1][1] < windows[i][0] for i in range(1,len(windows))),
            "Missing, duplicate or overlapping executions")
    return dict(schema="RVX.JointSceneComparison.v1", prefix=prefix, records=records, pairs=pairs,
                launches=len(records), frames=sum(len(r["frames"]) for r in records.values()),
                transportToggles=toggles, cullingExercised=culling,
                allComparisonsPassed=all(v["passed"] for v in pairs.values()) and all(culling.values()) and
                    all(row["passed"] for rows in toggles.values() for row in rows))


def cli():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix",required=True)
    parser.add_argument("--reference",default="gallery56d")
    parser.add_argument("--mode",required=True,choices=("prepare","capture","compare"))
    parser.add_argument("--gorge",type=int)
    parser.add_argument("--bistro",type=int)
    parser.add_argument("--scene",choices=NAMES)
    parser.add_argument("--backend",choices=APIS)
    parser.add_argument("--role",choices=ROLES)
    parser.add_argument("--output",type=Path,required=True)
    args=parser.parse_args()
    prefix=args.prefix
    require(Path.cwd()==ROOT and re.fullmatch(r"[a-z][a-z0-9-]{1,44}",prefix)
            and re.fullmatch(r"[a-z][a-z0-9-]{1,44}",args.reference), "Invalid workspace or run label")
    capture=args.mode=="capture"
    prepare_mode=args.mode=="prepare"
    require(all((x is not None)==capture for x in (args.scene,args.backend,args.role)) and
            all((x is not None)==prepare_mode for x in (args.gorge,args.bistro)), "Mixed command roles")
    key,_=command_arguments(prefix,args.mode,nick=args.scene,role=args.role,api=args.backend)
    output=LAB/(key+".json")
    require(output==args.output.absolute() and not output.exists() and LAB.resolve(strict=True)==LAB,
            "Output already occupied, redirected or not canonical")
    ledger=parse(checked_bytes(ROOT/"feature_list.json"))
    require(registered_task(ledger,prefix,args.mode,nick=args.scene,role=args.role,api=args.backend,
                            actual=sys.argv[1:])==key, "Wrong task identifier")
    spec,=[x for x in active(ledger)["verification"] if x["id"]==key]
    require(ROOT/spec["expectedArtifact"]==output and not any(r["verificationId"]==key for r in active(ledger)["evidence"]),
            "Missing or already used task identity")
    result=dict(evidenceComplete=False,passed=False,errors=[],performanceQualification=False,
                visualApproval=False,diagnosticOnly=True,
                scope="Hero 118-120. The clip matrix is CPU-side. Pixel equivalence is tested independently of "
                      "visible triangle counts. Page residency does not replace the L0 RT scene.")
    try:
        if prepare_mode:
            result.update(prepare(ledger,prefix,args.reference,dict(gorge=args.gorge,bistro=args.bistro)))
            result.update(evidenceComplete=True,passed=True)
        elif capture:
            nick,api,role=args.scene,args.backend,args.role
            identity=product(ledger,prefix,args.reference,live=True)
            frozen,entry,record=verify_product(ledger,prefix,identity,nick,api)
            launch(prefix,nick,api,role,frozen)
            result["data"]=inspect_run(prefix,nick,api,role,frozen,entry,record)
            require(identity==product(ledger,prefix,args.reference,live=True), "Host changed during measurement")
            verify_product(ledger,prefix,identity,nick,api)
            result.update(evidenceComplete=True,passed=True)
        else:
            identity=product(ledger,prefix,args.reference,live=False)
            data=collect(ledger,prefix,identity)
            result.update(data,evidenceComplete=True,passed=data["allComparisonsPassed"])
    except ERRORS as error:
        result["errors"].append(f"{type(error).__name__}: {error}")
    matrix.write_output(output,result)
    print(key,"evidenceComplete",result["evidenceComplete"],"passed",result["passed"],result["errors"])
    if not result["passed"]:
        raise SystemExit(1)


if __name__=="__main__":
    cli()
