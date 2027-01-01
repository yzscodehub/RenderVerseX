"""Private fixed-room SSR contact experiment with an independent ray-rendered comparison."""
import argparse
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess

import study_finish as finish
from study_finish import BIN, EXE, HOME, ROOT, SCENE, TREE, check, inventory, np, pixels, read, room, sha, write
from catalog_parity import parts
from probes import COOK, SOURCE

HERE = Path(__file__).resolve().parent
PROGRAM = "Reflection/HiZScreenSpaceReflection.hlsl"
ARMS = ("stock","front","near")
INCREASING = ("stock","forward","short")
BOUNDED = ("stock","fill","first")
ROIS = {**finish.ROIS, "hearthWide":(750,1034,900,1060), "hearthSide":(790,1096,869,1107),
        "pot":(929,1003,1026,1031), "potLeft":(360,1176,504,1210),
        "mirrorEdge":(866,697,883,722), "full":(0,0,2560,1440)}
LUMA = finish.compare.LUMA


def change(source, arm):
    check(arm in ARMS+INCREASING+BOUNDED,"Unknown contact arm")
    if arm == "stock":
        return source
    start = "SSRTraceOutput PSTrace(FullscreenInput input)"
    end = "float RVX_ProbeInfluence("
    check(source.count(start)==source.count(end)==1 and source.index(start)<source.index(end),"Missing trace entry")
    first,last = source.index(start),source.index(end)
    body = source[first:last]
    if arm in BOUNDED:
        # The original lift can step past an entire contact gap. Query
        # that short range separately, without moving the long ray.
        near = change(source,"near")
        portion = near[near.index(start):near.index(end)]
        old = body.replace(start,"SSRTraceOutput OriginalTrace(FullscreenInput input)")
        portion = portion.replace(start,"SSRTraceOutput ContactTrace(FullscreenInput input)")
        limit = "    const uint maxSteps ="
        guard = "abs(refinedDelta) <= min(TraceParameters.y, 4.0 * contactBias)"
        check(all(portion.count(k)==1 for k in (limit,guard,"if (travel > TraceParameters.x)",
              "const float cellExitTravel = min(\n            TraceParameters.x,")), "Changed near trace")
        portion = portion.replace(limit,"""    const float stop = min(TraceParameters.x, 2.0 * TraceParameters.y);
"""+limit).replace("if (travel > TraceParameters.x)", "if (travel > stop)")
        portion = portion.replace("const float cellExitTravel = min(\n            TraceParameters.x,",
                                  "const float cellExitTravel = min(\n            stop,")
        portion = portion.replace(guard,guard+""" &&
                    back <= stop && dot(rayDirection, RVX_DecodeOctNormal(
                        NormalRoughness.Load(int3(refinedPixel,0)).xy)) < -0.025""")
        initial, fallback = ("OriginalTrace","ContactTrace") if arm=="fill" else ("ContactTrace","OriginalTrace")
        wrapper = start+"""
{
    SSRTraceOutput primary = """+initial+"""(input);
    if (primary.confidence > 0.0)
        return primary;
    return """+fallback+"""(input);
}
"""
        return source[:first]+old+portion+wrapper+source[last:]

    def once(old,new):
        nonlocal body
        check(body.count(old)==1,"Changed PSTrace anchor: "+old)
        body = body.replace(old,new)

    # Separate the mip-zero front test from the final surface thickness.
    # Complete coarse intervals still require the original conservative margin.
    anchor = "    const float fineStep = max("
    once(anchor,"""    const float contactBias = min(TraceParameters.y, clamp(receiverViewDepth * 0.001, 0.002, 0.01));
    const float frontMargin = 0.5 * contactBias;
"""+anchor)
    once("maximumRayDepth < sceneDepth - TraceParameters.y;",
         "maximumRayDepth < sceneDepth - (mip == 0u ? frontMargin : TraceParameters.y);")
    once("entryRayDepth < sceneDepth - TraceParameters.y)", "entryRayDepth < sceneDepth - frontMargin)")
    once("candidateSceneDepth - TraceParameters.y)", "candidateSceneDepth - frontMargin)")
    if arm in INCREASING:
        # A front-to-back crossing of a constant depth plane requires
        # increasing view depth. Leave backward and grazing rays alone.
        once("    const float frontMargin = 0.5 * contactBias;",
             """    const bool advance = dot(rayDirection, CameraForward.xyz) > 0.0 &&
                         dot(rayDirection, normal) > 0.025 && isfinite(receiverViewDepth) &&
                         receiverViewDepth > 0.0;
    const float frontMargin = advance ? 0.5 * contactBias : TraceParameters.y;""")
    if arm == "short":
        once("const float fineStep = max(", "const float fineStep = advance ? 2.0 * contactBias : max(")
        once("world + normal * (TraceParameters.y * 2.0);",
             "world + normal * (advance ? contactBias : TraceParameters.y * 2.0);")
        once("""if (isfinite(refinedDelta) &&
                    abs(refinedDelta) <= TraceParameters.y)""",
             """if (isfinite(refinedDelta) && abs(refinedDelta) <= TraceParameters.y &&
                    (!advance || (any(refinedPixel != sourcePixel) && back > front && back >= fineStep &&
                     !RVX_IsBackgroundDepth(StageSource.Load(int3(refinedPixel, 0))) &&
                     refinedDelta >= -frontMargin && abs(refinedDelta) <= 4.0 * contactBias)))""")
    if arm == "near":
        # Each half-resolution sample loads a full-resolution depth texel.
        # Project that texel's actual center, then use world-space launch,
        # travel and depth margins independent of the 100 m trace horizon.
        once("const float3 world = RVX_ReconstructWorld(uv, deviceDepth);",
             "const float3 world = RVX_ReconstructWorld(RVX_TexelCenterUV(sourcePixel, renderExtent), deviceDepth);")
        once("if (dot(rayDirection, normal) <= 0.0)",
             "if (!all(isfinite(world)) || !isfinite(receiverViewDepth) || receiverViewDepth <= 0.0 ||\n"
             "        !(dot(rayDirection, normal) > 0.025))")
        once("""    const float fineStep = max(
        TraceParameters.y * 0.5,
        TraceParameters.x /
            (float(maxSteps) * exp2(float(maximumTraceMip))));""",
             "    const float fineStep = 2.0 * contactBias;")
        once("world + normal * (TraceParameters.y * 2.0);","world + normal * contactBias;")
        once("""if (isfinite(refinedDelta) &&
                    abs(refinedDelta) <= TraceParameters.y)""",
             """if (isfinite(refinedDelta) && any(refinedPixel != sourcePixel) &&
                    !RVX_IsBackgroundDepth(StageSource.Load(int3(refinedPixel, 0))) &&
                    back > front && back >= fineStep && refinedDelta >= -frontMargin &&
                    abs(refinedDelta) <= min(TraceParameters.y, 4.0 * contactBias))""")
    return source[:first]+body+source[last:]


def compile_traces(root, target, fixture, arms=ARMS):
    source = root/"source"
    original = inventory(SOURCE)
    shutil.copytree(SOURCE,source)
    check(inventory(source)==original,"Shader copy drift")
    spec = read(source/"Programs.rvxshadercatalog.json")
    row, = [p for p in spec["programs"] if p["asset"]==PROGRAM and p["stage"]=="Pixel" and
            p["entry"]=="PSTrace" and target in p["backends"]]
    spec["programs"] = [row]
    catalog = root/"trace.rvxshadercatalog.json"
    write(catalog,spec)
    text = (source/PROGRAM).read_text(encoding="utf-8-sig")
    expected = dict(original)
    outputs = {}
    for arm in arms:
        if arm != "stock":
            (source/PROGRAM).write_text(change(text,arm),encoding="utf8",newline="\n")
            expected[PROGRAM] = sha(source/PROGRAM)
        out = root/("cook-"+arm)
        args = list(map(str,(COOK,"--source",source,"--output",out,"--shader-catalog",catalog,
                             "--shader-backend",target,"--fail-on-errors")))
        write(root/(arm+"-cook.json"),args)
        with (root/(arm+"-cook.log")).open("xb") as log:
            subprocess.run(args,cwd=root,stdout=log,stderr=subprocess.STDOUT,check=True,timeout=360,
                           creationflags=subprocess.CREATE_NO_WINDOW)
        compiled, = (out/target).glob("*.rvxshader")
        name = compiled.relative_to(out).as_posix()
        code = parts(compiled,target)
        size, = struct.unpack_from("<I",code[0])
        check(code[0][4:4+size].decode()==PROGRAM and inventory(source)==expected and
              inventory(SOURCE)==original,"Unexpected shader or compilation drift")
        if arm=="stock":
            base = parts(fixture/name,target)
            check(code==base,"Compiled stock trace differs from the active fixture")
        else:
            check(name==outputs["stock"]["name"] and code[:2]==base[:2] and code[3]==base[3] and
                  code[2]!=base[2],"Trace identity, bytecode or reflection mismatch")
        outputs[arm] = dict(name=name,sha256=sha(compiled),source=expected[PROGRAM])
    check(len({r["sha256"] for r in outputs.values()})==len(arms),"Duplicate trace program")
    return dict(entries=outputs,inputs=original,catalog=sha(catalog))


def reference(backend,fixture):
    tag = "room-ray-"+backend
    folder = TREE/"RealScene/Captures"/tag
    stem = SCENE+"-deferred"
    study = read(folder/"study.json")
    item, = study["results"]
    launch = read(folder/(stem+"-launch.json"))
    doc = read(folder/(stem+".json"))
    native = read(folder/(stem+"-native.json"))
    check(study["schema"]=="RVX.RealSceneStudy" and study["configuration"]=="Release" and
          study["backend"]==backend and study["runId"]==tag and study["roomGI"] and
          study["roomGIView"]=="beauty" and not study.get("roomGISsr") and
          (study["roomGISeed"],study["roomExposureEV100"])==(2603,1) and
          (study["view"],study["showcaseProfile"],study["captureTick"])==("hero","cinematic",120) and
          study["executableSha256"].lower()==launch["executableSha256"].lower()==sha(BIN/EXE) and
          Path(study["cookedShaderRoot"])==fixture and
          {Path(x["path"]).as_posix():x["sha256"].lower() for x in study["shaders"]}==inventory(fixture),
          "Foreign ray comparison, executable or shaders")
    for key,suffix in (("reportSha256",".json"),("imageSha256",".ppm"),("nativeSha256","-native.json")):
        check(item[key].lower()==sha(folder/(stem+suffix)),"Changed ray comparison: "+key)
    args = launch["arguments"]
    check(launch["exitCode"]==0 and launch["runId"]==item["runId"]==doc["validationRunId"] and
          all(args.count(k)==1 and str(args[args.index(k)+1])==value for k,value in
              (("--room-gi-seed","2603"),("--room-exposure-ev100","1"),("--capture-tick","120"),
               ("--frames","120"),("--view","hero"),("--backend",backend))) and
          "--room-gi-ssr" not in args and "--showcase-tour" not in args,"Unexpected ray launch")
    check(native["available"] and native["readComplete"] and
          all(native[k]==0 for k in ("warningCount","errorCount","corruptionCount")) and
          native["debugLayerEnabled" if backend=="dx12" else "validationEnabled"],"Dirty native ray comparison")
    return pixels(folder/(stem+".ppm")),dict(directory=str(folder),files=inventory(folder),
                                             **capture_identity(doc,backend,True))


def capture_identity(doc,backend,ray):
    d = doc["renderDiagnostics"]
    v = doc["visualContractReceipt"]
    e = v["renderExecutionReceipt"]
    pp = d["postProcessActualExecution"]
    frame = doc["presentedFrameSequence"]
    check(doc["pass"] and doc["backend"]==doc["requestedBackend"]==backend and not doc["fallbackReasons"] and
          (doc["width"],doc["height"],doc["quality"],doc["actualRenderPath"])==(2560,1440,"high","direct") and
          doc["sampleName"]==SCENE and doc["showcaseProfile"]=="cinematic" and not doc.get("showcaseTour") and
          v["satisfied"] and (v["cameraBookmarkId"],v["captureTick"],v["deterministicSeed"])==("hero",120,2603) and
          (v["fixedTimeNumerator"],v["fixedTimeDenominator"],v["observedPipeline"])==(1,60,"deferred") and
          frame==v["captureCarryingFrameSequence"]==e["frameIdentity"]["frameSequence"]==
          d["diffuseGIFrameSequence"]==d["diffuseGIHistoryFrameSequence"] and e["executionSucceeded"] and
          e["presented"] and d["diffuseGICompleted"] and not d["diffuseGIInvalidSamples"] and
          d["diffuseGIHistorySampled"] and d["diffuseGIHistoryCommitted"] and
          pp["exposureMode"]=="manual-ev100" and pp["exposureExecuted"] and pp["taaExecuted"] and
          pp["historyCommitted"] and pp["historySampled"],"Mismatched camera, history or exposure")
    check((d["litReflectionRays"]>0)==ray and ("IncidentLitSelectedLobeReflections" in doc["enabledFeatures"])==ray
          and ("presentedSSRTrace" in d)!=ray and 0<d["diffuseGIHits"]<=d["diffuseGIRays"] and
          all(a["verified"] for a in doc["assets"]) and len(doc["assets"])==2,"Wrong reflection path or assets")
    controls = dict(camera=e["viewIdentity"],scene=e["frameIdentity"]["sceneRevision"],
                    surface=v["captureSurfaceGeneration"],manifest=v["manifestContentSha256"],
                    assets={a["id"]:a["observedContentIdentity"]["digest"] for a in doc["assets"]},
                    jitter=pp["currentJitterPixels"],previousJitter=pp["previousJitterPixels"])
    return dict(frame=frame,identity=controls,rays=d["diffuseGIRays"],hits=d["diffuseGIHits"],
                reflected=d["litReflectionRays"],local=d.get("localIrradiance"),probe=pp["exposureProbeReady"],
                exposureScale=pp.get("exposureScale"))


def score(stock,candidate,ray):
    check(stock.shape==candidate.shape==ray.shape and stock.ndim==3 and stock.shape[2]==3 and
          all(x.dtype==np.uint8 for x in (stock,candidate,ray)),"Expected aligned RGB8 images")
    a,b,r = (x.astype(np.float32) @ LUMA for x in (stock,candidate,ray))
    before,after = abs(a-r),abs(b-r)
    diff = after-before
    return dict(stockMae=float(before.mean()),candidateMae=float(after.mean()),deltaMae=float(diff.mean()),
                improved=int((diff<-.5).sum()),worsened=int((diff>.5).sum()),
                changed=int(np.any(stock!=candidate,axis=2).sum()),pixels=int(diff.size),
                stockMean=float(a.mean()),candidateMean=float(b.mean()),rayMean=float(r.mean()),
                meanShift=float((b-a).mean()),p95AbsChange=float(np.percentile(abs(b-a),95)),
                maxAbsChange=float(abs(b-a).max()),stockWhite=int(np.all(stock>=250,axis=2).sum()),
                candidateWhite=int(np.all(candidate>=250,axis=2).sum()),rayWhite=int(np.all(ray>=250,axis=2).sum()))


def compare(stock,candidate,ray):
    return {name:score(*(im[y:b,x:r] for im in (stock,candidate,ray))) for name,(x,y,r,b) in ROIS.items()}


def grade(regions):
    # Fixed exploratory screen, not a production quality gate. Require a
    # visible contact improvement without trading it for widespread regressions.
    gates = dict(hearth=regions["hearth"]["deltaMae"] < -1.,
                 broadHearth=regions["hearthWide"]["deltaMae"] <= 0.,
                 full=regions["full"]["deltaMae"] <= 0.,
                 protected=all(regions[k]["deltaMae"]<=.5 for k in
                               ("hearthSide","floor","pot","potLeft","mirror","mirrorEdge","sofa","window","ceiling")))
    return dict(gates=gates,passed=all(gates.values()))


def main(tag,backend,increasing=False,bounded=False):
    check(Path.cwd().resolve()==ROOT and HOME.resolve()==HOME and re.fullmatch("[a-z][a-z0-9-]{0,35}",tag),
          "Expected a fresh local G3 tag")
    root = HOME/tag
    root.mkdir()
    target = "DX12" if backend=="dx12" else "Vulkan"
    fixture = TREE/"Tests/Fixtures/Gfx25CandidateShaders"/target
    runs = {}
    doc = dict(schema="RVX.Room.Contact.v1",backend=backend,status="invalid",runs=runs,rois=ROIS,
               quality={},qualityPassed=False,
               scope="Fixed 2K Hero tick 120, seed 2603. Display luma in 8-bit codes. Improved/worsened means "
                     "absolute error changed by more than half a code. Negative deltaMae is closer to the ray image.",
               limitations="Single view and seed. The separate incident-lit ray route is not ground truth. Its "
                           "manual EV1 setting comes from the launch. Exposure readback may be unavailable. "
                           "SSR arms require an EV1 probe, local irradiance and identical camera, assets and jitter.")
    try:
        pins = {p:sha(p) for p in (Path(__file__).resolve(),HERE/"study_finish.py",HERE.parent/"compare.py",
                HERE.parents[1]/"room.py",HERE.parents[1]/"catalog_parity.py",HERE.parents[1]/"probes.py",
                COOK,BIN/EXE)}
        doc["pins"] = {p.relative_to(ROOT).as_posix():v for p,v in pins.items()}
        ray,doc["reference"] = reference(backend,fixture)
        arms = BOUNDED if bounded else INCREASING if increasing else ARMS
        compiled = doc["compile"] = compile_traces(root,target,fixture,arms)
        baseline = None
        for arm in arms:
            folder = root/arm
            folder.mkdir()
            app = folder/"app"
            mounted = room.stage(app,fixture)
            if baseline is None:
                baseline = dict(mounted)
                doc["baseline"] = baseline
            check(mounted==baseline and mounted[EXE]==pins[BIN/EXE],"Changed host, fixture or assets")
            program = compiled["entries"][arm]
            key = "Shaders/"+program["name"]
            if arm!="stock":
                shutil.copyfile(root/("cook-"+arm)/program["name"],app/key)
                mounted[key] = program["sha256"]
            check(inventory(app)==mounted and {k for k,v in mounted.items() if baseline[k]!=v}==
                  (set() if arm=="stock" else {key}),"Unexpected staged program delta")
            capture = finish.launch(root,app,backend,120,False,True,True,label="-"+arm,production=True)
            run = runs[arm] = dict(capture=capture,shader=mounted[key])
            directory = root/capture["name"]
            receipt = run["receipt"] = capture_identity(read(directory/"sample.json"),backend,False)
            check(receipt["identity"]==doc["reference"]["identity"] and
                  capture["controls"]==runs["stock"]["capture"]["controls"],"Different room, camera or exposure")
            image = pixels(directory/"frame.ppm")
            if arm=="stock":
                stock = image
            run["regions"] = compare(stock,image,ray)
            if arm!="stock":
                same_gi = (receipt["rays"],receipt["hits"]) == (runs["stock"]["receipt"]["rays"],
                                                              runs["stock"]["receipt"]["hits"])
                doc["quality"][arm] = dict(**grade(run["regions"]),sameDiffuseCounts=same_gi)
            print(arm,"hearth/floor/full delta MAE",
                  *(round(run["regions"][k]["deltaMae"],4) for k in ("hearth","floor","full")),flush=True)
        for arm,run in runs.items():
            program = compiled["entries"][arm]
            expected = dict(baseline)
            expected["Shaders/"+program["name"]] = run["shader"]
            capture = run["capture"]
            check(inventory(root/arm/"app")==expected and inventory(root/capture["name"])==capture["files"]
                  and sha(root/("cook-"+arm)/program["name"])==program["sha256"],"Changed program or capture")
        check(inventory(Path(doc["reference"]["directory"]))==doc["reference"]["files"] and
              all(sha(p)==value for p,value in pins.items()) and inventory(SOURCE)==compiled["inputs"] and
              sha(root/"trace.rvxshadercatalog.json")==compiled["catalog"],"Reference or input drift")
        doc["qualityPassed"] = any(q["passed"] and q["sameDiffuseCounts"] for q in doc["quality"].values())
        doc["status"] = "measured"
    except Exception as exc:
        doc["error"] = f"{type(exc).__name__}: {exc}"
        raise
    finally:
        write(root/"result.json",doc)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--backend",required=True,choices=("dx12","vulkan"))
    policy = parser.add_mutually_exclusive_group()
    policy.add_argument("--increasing",action="store_true")
    policy.add_argument("--bounded",action="store_true")
    main(**vars(parser.parse_args()))
