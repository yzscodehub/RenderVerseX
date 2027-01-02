"""Test local specular fallback when the eight primary probes carry no usable weight."""
import argparse
from pathlib import Path
import re
import shutil
import struct
import sys

import numpy as np

import study_finish as finish
from study_finish import BIN, EXE, HOME, ROOT, TREE, check, compare, inventory, pixels, read, room, sha, write

HERE = Path(__file__).resolve().parent
CAMERA = HERE.parent/"CameraMotion"
sys.path.insert(0,str(CAMERA))
import cook
from catalog_parity import parts
from probes import COOK, SOURCE

PROGRAM = "DeferredLighting.hlsl"
INCLUDE = "Include/LocalIrradiance.hlsli"
DEFINE = [{"name":"RVX_DIFFUSE_GI_SURFACE_EXPORTS","value":"1"}]
VARIANTS = ("normal","guarded")
POINTS = {"panelA":(876,714),"panelB":(870,715),"opening":(879,714)}
REGIONS = dict(finish.ROIS, full=(0,0,2560,1440), lowerMirror=(818,674,941,766),
               mirrorBoundary=(855,700,905,732), mantel=(771,755,941,831),
               opening=(878,713,881,716))


def once(text,old,new):
    check(text.count(old)==1,"Missing or repeated local-volume anchor "+old[:70])
    return text.replace(old,new)


def variant(source,name):
    check(name in VARIANTS and "RoomSupportLookup" not in source,"Invalid support experiment")
    # Reuse the exact trilinear, validity, depth moment and angular weighting.
    # The original lookup wins even with weak positive support.
    code = once(source,"float3 RVX_LocalIrradiance(","float3 RoomSupportLookup(")
    code = once(code,"out float reflectedSkyVisibility)\n{\n    reflectedSkyVisibility = 1.0;",
                """out float reflectedSkyVisibility, out float support)
{
    support = 0.0;
    reflectedSkyVisibility = 1.0;""")
    code = once(code,"    if (total <= 1.0e-7)","    support = total;\n    if (total <= 1.0e-7)")
    guard = ("1.0 - smoothstep(0.0, 0.5, neighbourSky)" if name=="guarded" else "1.0")
    return once(code,"\n#endif", """
float3 RVX_LocalIrradiance(Texture2D<float4> atlas, float3 position, float3 normal,
                           float3 reflection, float3 environmentIrradiance,
                           out float reflectedSkyVisibility)
{
    float support;
    const float3 original = RoomSupportLookup(atlas, position, normal, reflection,
                                              environmentIrradiance, reflectedSkyVisibility, support);
    [branch] if (support > 1.0e-7)
        return original;
    const float3 count = atlas.Load(int3(0, 0, 0)).xyz;
    const float3 origin = atlas.Load(int3(1, 0, 0)).xyz;
    const float3 spacing = atlas.Load(int3(2, 0, 0)).xyz;
    const float3 field = (position - origin) / spacing;
    // Keep the existing fade region and exterior untouched. A position may
    // be just outside the first probe center and still be inside the room.
    if (any(field < -0.6) || any(field > count - 1.0 + 0.6) || dot(normal, reflection) <= 0.0)
        return original;
    const float stepLength = 0.5 * rcp(max(1.0e-5, length(normal / spacing)));
    const float3 neighbour = position + normal * stepLength;
    const float3 inward = (neighbour - origin) / spacing;
    if (any(inward < -0.6) || any(inward > count - 1.0 + 0.6))
        return original;
    float neighbourWeight, neighbourSky;
    const float3 indirect = RoomSupportLookup(atlas, neighbour, normal, reflection,
                                              environmentIrradiance, neighbourSky, neighbourWeight);
    if (!(neighbourWeight >= 0.1 && neighbourSky < 1.0) || !all(isfinite(indirect)))
        return original;
    // Cone moments are angular averages. Avoid replacing the sky near a
    // possible aperture using weak directional information.
    const float reliability = """ + guard + """;
    reflectedSkyVisibility = lerp(1.0, neighbourSky, reliability);
    return lerp(original, indirect, reliability);
}
#endif""")


def catalog(spec,target):
    entries = [p for p in spec["programs"] if p["asset"]==PROGRAM and p["stage"]=="Compute" and
               p["entry"]=="CSMain" and target in p["backends"] and p.get("defines")==DEFINE]
    check(len(entries)==1,"Expected one GI-export deferred computation")
    return dict(spec,programs=entries)


def programs(root,target,stock,tools):
    baseline = inventory(stock)
    sources = inventory(SOURCE)
    snapshot = root/"source"
    shutil.copytree(SOURCE,snapshot)
    check(inventory(snapshot)==sources,"Incomplete shader snapshot")
    spec = root/"deferred.rvxshadercatalog.json"
    write(spec,catalog(read(snapshot/"Programs.rvxshadercatalog.json"),target))
    tools[spec] = sha(spec)
    previous = cook.build(root,spec,target,"control")
    key = previous.relative_to(root/"control").as_posix()
    check(key in baseline and parts(stock/key,target)==parts(previous,target),"Different baseline program")
    a = parts(previous,target)
    n, = struct.unpack_from("<I",a[0])
    check(a[0][4:4+n].decode()==PROGRAM,"Wrong shader identity")
    include = snapshot/INCLUDE
    original = include.read_text(encoding="utf-8-sig")
    check(sha(include)==sources[INCLUDE],"Changed local irradiance source")
    alternatives = {}
    for name in VARIANTS:
        include.write_text(variant(original,name),encoding="utf8",newline="\n")
        current = cook.build(root,spec,target,name)
        b = parts(current,target)
        check(current.relative_to(root/name).as_posix()==key and a[:2]==b[:2] and a[2]!=b[2] and a[3]==b[3],
              "Changed shader bindings, identity or unchanged bytecode")
        check(inventory(snapshot)=={**sources,INCLUDE:sha(include)},"Unexpected private source mutation")
        alternatives[name] = dict(path=current.relative_to(root).as_posix(),sha256=sha(current),
                                  includeSha256=sha(include))
        tools[current] = sha(current)
    check(len({parts(root/v["path"],target)[2] for v in alternatives.values()})==len(alternatives),
          "Duplicate support bytecode")
    tools[previous] = sha(previous)
    return dict(key=key,variants=alternatives,sources=sources,stock=baseline,
                snapshot=inventory(snapshot),control=sha(previous))


def ray_reference(backend,tools):
    folder = TREE/"RealScene/Captures"/("room-ray-"+backend)
    stem = folder/"authored-living-room-deferred"
    for suffix in (".ppm",".json","-launch.json","-native.json",".log"):
        path = folder/(stem.name+suffix)
        tools[path] = sha(path)
    tools[folder/"study.json"] = sha(folder/"study.json")
    study = read(folder/"study.json")
    result, = study["results"]
    native,log = folder/(stem.name+"-native.json"),folder/(stem.name+".log")
    launch = read(folder/(stem.name+"-launch.json"))
    report = read(stem.with_suffix(".json"))
    diag,receipt = report["renderDiagnostics"],report["visualContractReceipt"]
    pp = diag["postProcessActualExecution"]
    frame = report["presentedFrameSequence"]
    check(study["backend"]==backend and study["roomGIView"]=="beauty" and study["roomGI"] and
          study["roomGISeed"]==2603 and study["roomExposureEV100"]==1 and study["captureTick"]==120 and
          study["view"]=="hero" and study["showcaseProfile"]=="cinematic" and
          study["executableSha256"].lower()==launch["executableSha256"].lower()==sha(BIN/EXE) and
          launch["exitCode"]==0 and launch["runId"]==result["runId"]==report["validationRunId"] and
          "--room-gi-ssr" not in launch["arguments"] and "--showcase-tour" not in launch["arguments"] and
          result["imageSha256"].lower()==tools[stem.with_suffix(".ppm")] and
          result["reportSha256"].lower()==tools[stem.with_suffix(".json")] and
          result["nativeSha256"].lower()==tools[native],"Unbound independent reference")
    check(report["pass"] and report["backend"]==backend and not report.get("showcaseTour",False) and
          report["sampleName"]==finish.SCENE and report["assetLoaded"] and not report["fallbackReasons"] and
          receipt["satisfied"] and receipt["cameraBookmarkId"]=="hero" and receipt["captureTick"]==120 and
          receipt["deterministicSeed"]==2603 and receipt["captureCarryingFrameSequence"]==frame and
          "IncidentLitSelectedLobeReflections" in report["enabledFeatures"] and
          "presentedSSRTrace" not in diag and diag["litReflectionRays"]>0 and
          diag["diffuseGIFrameSequence"]==diag["diffuseGIHistoryFrameSequence"]==frame and
          diag["diffuseGICompleted"] and diag["diffuseGIHistorySampled"] and diag["diffuseGIHistoryCommitted"] and
          0<diag["diffuseGIHits"]<=diag["diffuseGIRays"] and not diag["diffuseGIInvalidSamples"] and
          pp["exposureMode"]=="manual-ev100" and all(diag["nativeValidation"+k]
          for k in ("Available","Enabled","ReadComplete")) and not any(diag["nativeValidation"+k+"Count"]
          for k in ("Warning","Error","Corruption")),"Unqualified incident-lit capture")
    check(re.findall(r"Selected GPU: ([^\r\n]+)",log.read_text("utf8",errors="replace"))==[compare.TARGET],
          "Wrong reference device")
    controls = dict(camera=receipt["renderExecutionReceipt"]["viewIdentity"],surface=receipt["captureSurfaceGeneration"],
                    manifest=receipt["manifestContentSha256"],asset=result["catalogSha256"].lower(),
                    jitter=pp["currentJitterPixels"],previousJitter=pp["previousJitterPixels"])
    return pixels(stem.with_suffix(".ppm")),controls


def stats(image,ref):
    check(image.shape==ref.shape and image.ndim==3 and image.shape[2]==3 and image.size>0 and
          image.dtype==ref.dtype==np.uint8,"Mismatched image inputs")
    diff = image.astype(np.int16)-ref
    luma = diff.astype(np.float32)@compare.LUMA
    absolute = np.abs(luma)
    return dict(changedPixels=int(np.count_nonzero(np.any(diff!=0,axis=2))),pixels=int(luma.size),
                rgbMean=diff.mean(axis=(0,1)).tolist(),rgbMae=np.abs(diff).mean(axis=(0,1)).tolist(),
                maxChannel=int(np.abs(diff).max()),lumaMae=float(absolute.mean(dtype=np.float64)),
                lumaBias=float(luma.mean(dtype=np.float64)),p95=float(np.percentile(absolute,95)),
                maxLuma=float(absolute.max()))


def measure(image,ref):
    result = {}
    for key,(x,y,right,bottom) in REGIONS.items():
        result[key] = stats(image[y:bottom,x:right],ref[y:bottom,x:right])
    return result


def point_scores(image,stock,ref):
    result = {}
    for name,(x,y) in POINTS.items():
        rgb = [p[y,x].astype(np.int16) for p in (image,stock,ref)]
        y0,y1,y2 = (float(v@compare.LUMA) for v in rgb)
        result[name] = dict(x=x,y=y,rgb=rgb[0].tolist(),stock=rgb[1].tolist(),reference=rgb[2].tolist(),
                            luma=y0,stockLuma=y1,rayLuma=y2,stockError=abs(y1-y2),error=abs(y0-y2),
                            maxChannelChange=int(np.max(np.abs(rgb[0]-rgb[1]))))
    return result


def gates(points,baseline,ray,change):
    opening = points["opening"]
    return dict(panels=all(points[k]["error"]<points[k]["stockError"] for k in ("panelA","panelB")),
                opening=opening["maxChannelChange"]<=1 and opening["error"]<=opening["stockError"]+1,
                mirrorBoundary=ray["mirrorBoundary"]["lumaMae"]<baseline["mirrorBoundary"]["lumaMae"],
                full=ray["full"]["lumaMae"]<=baseline["full"]["lumaMae"],
                protected=all(change[k]["maxChannel"]<=1 for k in ("floor","hearth","mantel","window","opening")))


def main(tag,backend):
    check(ROOT==Path.cwd().resolve() and HOME.resolve()==HOME and re.fullmatch("[a-z][a-z0-9-]{0,35}",tag),
          "Expected a fresh local tag")
    root = HOME/tag
    root.mkdir()
    target = "DX12" if backend=="dx12" else "Vulkan"
    stock = TREE/"Tests/Fixtures/Gfx25CandidateShaders"/target
    app = root/"app"
    runs,comparisons = [],{}
    report = dict(schema="RVX.Room.LocalSupport.v1",status="invalid",backend=backend,qualified=False,
                  seed=2603,tick=120,ev100=1,view="hero",regions=REGIONS,points=POINTS,
                  captures=runs,comparisons=comparisons,
                  scope="8-bit beauty display codes. The incident-lit view is an independent diagnostic, not a golden.",
                  policy="Zero-support only inside the unfaded field. Normal offset 0.5 voxel, minimum support 0.1.",
                  guard="Neighbour influence tapers to zero at half sky visibility. The three known pixels are diagnostic controls.")
    try:
        tools = {p:sha(p) for p in (Path(__file__).resolve(),Path(finish.__file__).resolve(),Path(room.__file__).resolve(),
                 Path(cook.__file__).resolve(),Path(compare.__file__).resolve(),CAMERA/"study.py",
                 HERE.parents[1]/"catalog_parity.py",HERE.parents[1]/"probes.py",COOK,BIN/EXE)}
        reference,controls = ray_reference(backend,tools)
        package = programs(root,target,stock,tools)
        pins = room.stage(app,stock)
        key = "Shaders/"+package["key"]
        destination = app/key
        check(pins[EXE]==tools[BIN/EXE] and pins[key]==package["stock"][package["key"]] and
              destination.resolve(strict=True)==destination and destination.stat().st_nlink==1,"Wrong staged program")
        write(root/"inputs.json",dict(staged=pins,package=package,
                                     pins={p.relative_to(ROOT).as_posix():h for p,h in tools.items()}))
        report["inputs"] = sha(root/"inputs.json")
        images = {}
        try:
            for name in ("stock",*VARIANTS):
                expected = dict(pins)
                if name!="stock":
                    v = package["variants"][name]
                    expected[key] = v["sha256"]
                    shutil.copyfile(root/v["path"],destination)
                check(inventory(app)==expected,"Mixed staged lighting shaders")
                row = finish.launch(root,app,backend,120,False,True,False,seed=2603,label="-"+name,production=True)
                row.update(arm=name,program=expected[key])
                runs.append(row)
                check(inventory(app)==expected and row["controls"]==runs[0]["controls"] and
                      all(row["controls"][k]==v for k,v in controls.items()),"Changed package, reference or camera")
                frame = root/row["name"]
                sample = read(frame/"sample.json")
                receipt = sample["visualContractReceipt"]
                row["sceneRevision"] = receipt["captureSceneRevision"]
                row["configurationRevision"] = receipt["captureConfigurationRevision"]
                check(sample["assetId"]=="grey-white-room-v1" and sample["runtimeComposition"]["qualifiedCookedShaderProvider"]
                      and "RoomLocalSpecularOcclusion" in sample["enabledFeatures"] and
                      "LocalDiffuseIrradiance" not in sample["enabledFeatures"] and
                      all(row[k]==runs[0][k] for k in ("sceneRevision","configurationRevision")),
                      "Changed local illumination or receiver revision")
                images[name] = pixels(frame/"frame.ppm")
                check(int(images[name].max())>int(images[name].min()),"Blank display")
        finally:
            shutil.copyfile(stock/package["key"],destination)
        check(inventory(app)==pins and inventory(stock)==package["stock"] and inventory(SOURCE)==package["sources"]
              and inventory(root/"source")==package["snapshot"] and sha(root/"inputs.json")==report["inputs"]
              and all(sha(path)==value for path,value in tools.items())
              and all(inventory(root/row["name"])==row["files"] for row in runs),"Changed evidence during replay")
        baseline = measure(images["stock"],reference)
        report["stockVsRay"] = baseline
        for row in runs[1:]:
            image = images[row["arm"]]
            ray,change = measure(image,reference),measure(image,images["stock"])
            points = point_scores(image,images["stock"],reference)
            valid = gates(points,baseline,ray,change)
            work = {k:row[k]-runs[0][k] for k in ("rays","hits")}
            valid["matchedGI"] = not any(work.values())
            comparisons[row["arm"]] = dict(points=points,vsRay=ray,vsStock=change,gates=valid,
                                            workDelta=work,qualified=all(valid.values()))
            print(row["arm"],valid,[(k,round(v["error"],3)) for k,v in points.items()],flush=True)
        report.update(status="measured",qualified=any(r["qualified"] for r in comparisons.values()))
    except Exception as error:
        report["error"] = f"{type(error).__name__}: {error}"
        raise
    finally:
        write(root/"result.json",report)


if __name__=="__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--backend",choices=("dx12","vulkan"),required=True)
    main(**vars(parser.parse_args()))
