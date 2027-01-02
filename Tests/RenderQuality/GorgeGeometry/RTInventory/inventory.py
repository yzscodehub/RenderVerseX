"""Measure actual DX12 GI binding demand separately from a successful GI dispatch."""
import argparse
from collections import Counter
import os
from pathlib import Path
import re
import subprocess
import sys

HERE = Path(__file__).resolve().parent
VELOCITY = HERE.parents[1]/"Velocity"
sys.path[:0] = [str(HERE.parent), str(VELOCITY)]
import run_gorge as gorge
from build_gorge import RENDER, SHARED, UNITS, build_host, replace
from run_gorge import HOME, RELEASE, ROOT, STOCK, TREE, digest, read, require, verify_pins, write
from velocity_run import shader_inputs

COMPOSITION = RENDER+"/Private/Renderer/RayTracingFrameOwner.cpp"
UNITS_RT = (UNITS[1], (COMPOSITION, RENDER, "RVX_RenderComposition", "?Prepare@RayTracingFrameOwner@RVX@@"))
TRANSPORT = ROOT/RENDER/"Private/RayTracing/DiffuseGI.cpp"
SHADER = ROOT/RENDER/"Shaders/RayTracing/RayTracedDiffuseGI.hlsl"
CHECKS = ("rejectedMaterial","invalidWorkflowOrFactors","badIndex","badNormal","badTangent","badSampling")
FIELDS = ("sequence request completion objects coarse candidates draws represented instances blas outside "
          "masked maskedObjects complete skipped supported prepared ready fallback built topBuilt submitted "
          "trackedBytes overflow textures alphaTextures unavailableTextures").split()+list(CHECKS)
STREAMS = ("index", "uv", "normal", "tangent")
MEASURES = ("count", "masked", "bytes", "matches", "missingAccess", "copySources")
REASONS = ("None ShadowCastingDisabled TransparentMaterial InstanceMaskZero InvalidTransform MissingMeshResource "
           "MeshNotGPUReady InvalidSubmesh UnsupportedPrimitive UnsupportedIndexFormat UnsupportedBaseVertex "
           "InvalidGeometry SkinnedGeometryUnsupported InvalidMaterialPolicy IncompleteMaskedMetadata").split()
MARKER = "RVX_GORGE_INVENTORY "


def limits():
    cpp = TRANSPORT.read_text(encoding="utf-8-sig")
    shader = SHADER.read_text(encoding="utf-8-sig")
    require(cpp.count("tables[table]->size()>128") == cpp.count("ids.size()>256") == 1 and
            all(shader.count("GI"+name+"[128] : register(") == 1 for name in ("Indices","UVs","Normals","Tangents"))
            and shader.count("GITextures[256] : register(") == 1, "Changed GPU table contract")
    header = (ROOT/RENDER/"Include/Render/RayTracing/RayTracingScene.h").read_text(encoding="utf-8-sig")
    names = header.split("enum class RayTracingSceneSkipReason : uint8")[1].split("}")[0].split("{")[1]
    require([s.strip().split()[0] for s in names.split(",") if s.strip()] == REASONS, "Unknown skip reason ABI")
    return dict(textures=256, **{k:128 for k in STREAMS})


def transform(path, source):
    if path == ROOT/COMPOSITION:
        anchor = "    if (!requested)\n    {\n        m_rayTracingSceneStats.supported ="
        source = replace(source, anchor,
                         "    GorgeInventory::Capture::Observe(scene, resources, candidates, requested, diffuseGIEnabled);\n"
                         + anchor)
    else:
        require(path == ROOT/UNITS_RT[0][0], "Unexpected host source")
        begin = "            const auto frameBeginAcquireStart = std::chrono::steady_clock::now();"
        source = replace(source, begin, """            std::unique_ptr<GorgeInventory::Capture> inventory;
            if (captureRequest.requestId && captureRequest.kind == RenderFrameCaptureKind::Color)
                inventory = std::make_unique<GorgeInventory::Capture>(
                    m_context->GetDevice(), frameSequence, captureRequest.requestId);
""" + begin)
        end = "            RecordFirstPresent(frameSequence);"
        source = replace(source, end, """            if (inventory)
            {
                auto* tracker = RenderContextInternalAccess::GetSubmissionTracker(*m_context);
                if (frameQualificationAccepted && tracker &&
                    submittedPoint.domain == GPUQueueDomain::Graphics &&
                    tracker->Query(submittedPoint) == GPUCompletionStatus::Completed &&
                    m_lastCaptureResult.IsComplete() &&
                    m_lastCaptureResult.requestId == captureRequest.requestId &&
                    m_lastCaptureResult.frameSequence == frameSequence)
                    inventory->Publish(submittedPoint.value);
            }
""" + end)
    return '#include "Inventory.h"\n' + source


def decode(line, frame, last):
    require(line.startswith(MARKER) and re.fullmatch(r"[0-9]+(?: [0-9]+)*", line[len(MARKER):]),
            "Malformed inventory record")
    values = [int(s) for s in line[len(MARKER):].split()]
    require(all(0 <= v < 2**64 for v in values) and len(values) >= len(FIELDS), "Invalid record")
    row = dict(zip(FIELDS,values))
    size = len(FIELDS)+len(STREAMS)*len(MEASURES)
    require(len(values) == size+row["skipped"] and row["sequence"] == frame["frameSequence"] and
            row["request"] == frame["requestId"] and last < row["completion"] < 2**64-1,
            "Unbound or incomplete native frame")
    require(row["candidates"] == row["objects"] >= row["represented"] > 0 and
            row["coarse"] <= row["objects"] and row["outside"] <= row["instances"] and
            row["instances"]+row["skipped"] == row["draws"] and
            0 < row["maskedObjects"] <= row["masked"] <= row["instances"] and
            0 < row["blas"] <= row["instances"] and all(row[k]<=row["instances"] for k in CHECKS) and
            row["complete"] in (0,1) and row["supported"] == row["ready"] == row["prepared"] == 1 and
            row["trackedBytes"] > 0 and not any(row[k] for k in ("fallback","built","topBuilt","submitted","overflow")),
            "Unusable manager or unexpected AS execution")
    reasons = values[size:]
    require(all(0 < x < len(REASONS) for x in reasons), "Unknown plan rejection")
    row["skips"] = dict(Counter(REASONS[x] for x in reasons))
    row["streams"] = {}
    for i,name in enumerate(STREAMS):
        offset = len(FIELDS)+i*len(MEASURES)
        stats = dict(zip(MEASURES,values[offset:offset+len(MEASURES)],strict=True))
        require(stats["matches"] == 1 and stats["masked"] <= min(stats["count"],row["masked"]) and
                stats["count"] <= row["instances"] and stats["missingAccess"] <= stats["count"] and
                stats["copySources"] <= stats["count"] and
                bool(stats["count"]) == bool(stats["bytes"]), "Plan and manager disagree")
        row["streams"][name] = stats
    return row


def classify(row, capacity):
    demand = {k:row["streams"][k]["count"] for k in STREAMS}
    demand["textures"] = row["textures"]
    excess = {k:n-capacity[k] for k,n in demand.items() if n > capacity[k]}
    return dict(overLimit=excess, fitsTables=not excess,
                maskedAloneOverLimit=[k for k in STREAMS if row["streams"][k]["masked"] > capacity[k]],
                metadataChecksPassed=not any(row[k] for k in CHECKS),
                enumeratedInputsAccounted=bool(row["complete"]) and row["represented"] == row["objects"] and
                not row["skipped"] and not row["unavailableTextures"] and
                not any(x["missingAccess"] for x in row["streams"].values()))


def launch(folder, exe, view, commit, shaders):
    folder.mkdir()
    scene = gorge.stock_control.Scene(gorge.SCENE_ID, view, gorge.TICKS[-1], len(gorge.TICKS),
                                      gorge.PACKAGE.name, gorge.ASSET_ID, gorge.SEED)
    argv = gorge.stock_control.arguments(scene,folder)
    settings = dict(RVX_VALIDATION_PRESET=gorge.PRESET, RVX_VALIDATION_SOURCE_COMMIT=commit,
                    RVX_VALIDATION_RUN_ID=folder.parent.name+"-"+folder.name,
                    RVX_DX12_DEBUG_QUEUE_REPORT_PATH=str(folder/"native.json"))
    env = {k:v for k,v in os.environ.items() if not k.upper().startswith(("RVX_", "GTEST_"))}
    env["PATH"] = os.pathsep.join([str(RELEASE),str(TREE/"vcpkg_installed/x64-windows/bin"),env["PATH"]])
    write(folder/"launch.json",dict(executable=str(exe),image=digest(exe),args=argv,settings=settings))
    with (folder/"stdout.log").open("xb") as out:
        subprocess.run(argv,executable=str(exe),cwd=RELEASE,env={**env,**settings},stdout=out,
                       stderr=subprocess.STDOUT,creationflags=subprocess.CREATE_NO_WINDOW,timeout=400,check=True)
    gorge.stock_control.validate_native(folder)
    log = (folder/"stdout.log").read_text(encoding="utf-8")
    require(not re.search(r"\[(?:critical|error)\]",log,re.I), "Renderer error")
    frames = gorge.validate_window(folder,settings,shaders,view)
    lines = [s for s in log.splitlines() if MARKER in s]
    require(len(lines) == (0 if exe == STOCK else len(frames)), "Missing or unexpected observation")
    reports = []
    if lines:
        for line,frame in zip(lines,frames,strict=True):
            row = decode(line,frame,reports[-1]["completion"] if reports else 0)
            reports.append(dict(row,tick=frame["tick"]))
    return frames, reports, {p.name:digest(p) for p in folder.iterdir() if p.is_file()}


def run(tag):
    require(__debug__ and Path.cwd().resolve() == ROOT and re.fullmatch("[a-z][a-z0-9-]{0,23}",tag)
            and HOME.resolve(strict=True) == HOME, "A new local Release run is required")
    root,host = HOME/tag, HOME/(tag+"-app")
    require(all(not os.path.lexists(out) and out.resolve() == out for out in (root,host)), "Use a new tag")
    capacity = limits()
    commit = gorge.revision()
    shaders, library = shader_inputs(True)
    scripts = [HERE/"Inventory.h",Path(__file__).resolve(),HERE.parent/"build_gorge.py",SHARED/"build.py",
               VELOCITY/"velocity_run.py",TRANSPORT,SHADER,ROOT/RENDER/"Private/RayTracing/RayTracingSceneManager.cpp",
               ROOT/RENDER/"Private/RayTracing/RayTracingScene.cpp",ROOT/RENDER/"Include/Render/RayTracing/RayTracingScene.h"]
    pins = {**gorge.launcher_pins(*scripts), **library, STOCK:digest(STOCK),
            **{p:digest(p) for p in RELEASE.glob("*.dll")}}
    views = ("hero","forest")
    for view in views:
        pins.update(gorge.pinned_assets(view))
    verify_pins(pins)
    build_host(host.name, base=HOME, image_stem="GorgeInventory", schema="RVX.Gorge.RTInventory.Host.v1",
               unit_suffix="inventory", replacements=UNITS_RT, source_transform=transform,
               include_dir=HERE, source_files=scripts)
    info = read(host/"result.json")
    exe = Path(info["image"])
    require(exe.parent == host and info["stock"] == pins[STOCK] and not list(host.glob("*.dll")),
            "Unexpected private host")
    pins.update({host/"result.json":digest(host/"result.json"),exe:info["imageSHA256"],
                 exe.with_suffix(".map"):info["mapSHA256"]})
    for obj in info["objects"].values():
        for key in ("source","generated","object"):
            pins[Path(obj[key])] = obj[key+"SHA256"]
        orig = Path(obj["source"])
        require(Path(obj["generated"]).read_text(encoding="utf8") ==
                transform(orig,orig.read_text(encoding="utf-8-sig")), "Unexpected host overlay")
    verify_pins(pins)
    root.mkdir()
    runs = {}
    for view in views:
        reference,_,source = launch(root/(view+"-stock"),STOCK,view,commit,shaders)
        observed,rows,probe = launch(root/(view+"-probe"),exe,view,commit,shaders)
        images = gorge.compare_frames(observed,reference,False)
        for row in rows:
            row.update(classify(row,capacity))
        print(view,[(r["tick"],r["instances"],r["outside"],r["overLimit"]) for r in rows],flush=True)
        runs[view] = dict(reference=source,probe=probe,observations=rows,comparisons=images)
    verify_pins(pins)
    require(gorge.revision() == commit and limits() == capacity, "Mixed input")
    write(root/"result.json",dict(schema="RVX.Gorge.RTInventory.v2",passed=True,commit=commit,limits=capacity,
          scope="Manager preparation only. No AS build, GI dispatch, material parity or speed claim.",
          pins={str(p):h for p,h in pins.items()},runs=runs))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    run(**vars(parser.parse_args()))
