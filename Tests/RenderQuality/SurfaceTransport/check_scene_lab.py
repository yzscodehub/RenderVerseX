"""Audit source, direct, diffuse and lit-mirror controls without accepting screenshots alone."""
import argparse
import json
from pathlib import Path

import numpy as np

import check_lab as verify
import scene_lab as fixture
import stage_lab as lab
from check_products import require
from matrix import HEADER, expect, uint


def region_means(image):
    require(image.shape == (1440,2560,3) and image.dtype == np.uint8, "Expected a 2K RGB8 frame")
    means = {}
    for name, xy in fixture.RECEIVERS.items():
        x,y,w,h = fixture.rect(xy)
        rect = image[y:y+h,x:x+w]
        require(rect.shape == (h,w,3), "Invalid measurement footprint")
        means[name] = rect.mean(axis=(0,1)).tolist()
    return means


def chroma(v):
    return v[0] - (v[1]+v[2]) * 0.5


def classify(items):
    """Signed channel differences prevent neutral exposure drift from proving red emission."""
    out = {}
    for roi in fixture.RECEIVERS:
        levels = {}
        for mode in fixture.MODES:
            dark,red,blocked = [items[(arm,mode)][roi] for arm in fixture.VARIANTS]
            gain = chroma(red)-chroma(dark)
            residual = chroma(blocked)-chroma(dark)
            levels[mode] = dict(dark=dark,red=red,blocked=blocked,redGain=gain,blockedResidual=residual,
                                directPeakDrift=max(abs(a-b) for a,b in zip(dark,red,strict=True)),
                                suppression=1.0-abs(residual)/gain if gain>0 else None)
        out[roi] = levels
    mirror = out["mirror"]
    checks = dict(geometricControl=all(v["direct"]["directPeakDrift"]<=fixture.MAXIMUM_DIRECT_DRIFT
                                       for v in out.values()),
                  reflectedSource=mirror["lit"]["redGain"] >= fixture.MINIMUM_RED_GAIN,
                  resolvedWithVisibility=mirror["lit"]["suppression"] is not None and
                      mirror["lit"]["suppression"] >= fixture.MINIMUM_BLOCKER_SUPPRESSION,
                  distinctFromDiffuse=mirror["lit"]["redGain"]-mirror["diffuse"]["redGain"] >=
                                      fixture.MINIMUM_RED_GAIN)
    return dict(checks=checks, supported=all(checks.values()), observations=out)


def read_frame(home, arm, api, mode, feature):
    root = home / ("scene-lightbox-"+arm+"-stage")
    stage = root/"stage.json"
    verify.verify_evidence(stage,feature)
    doc,viewer = verify.verify_stage(root,"v3")
    source = lab.read(Path(doc["fixture"])/"fixture.json")
    expect(source, schema="RVX.SceneGI.Offscreen.v1", variant=arm,
           camera=lab.CAMERA,regions={k:fixture.rect(v) for k,v in fixture.RECEIVERS.items()})
    folder = home / ("scene-lightbox-"+arm+"-"+mode+"-"+api)
    _,plan = fixture.plan(stage,api,mode,folder)
    verify.verify_evidence(folder/"receipt.json",feature)
    receipt = lab.read(folder/"receipt.json")
    expect(receipt, api=api,mode=mode,stageSha256=lab.sha(stage),exitCode=0,call=plan,
           files={f:lab.sha(folder/f) for f in ("host.log","frame.ppm","native.json","sample.json")})
    verify.programs(api,doc["shaders"][api])
    verify.native_report(folder/"native.json",api)
    result = lab.read(folder/"sample.json")
    frame = uint(result,"presentedFrameSequence",minimum=1)
    sample = result["visualContractReceipt"]
    expect(result, backend=api,requestedBackend=api,sampleName="model-viewer",assetId=lab.ALIAS,
           requestedRenderPath="direct",actualRenderPath="direct",width=2560,height=1440,quality="high",
           validationRunId=plan["environment"]["RVX_VALIDATION_RUN_ID"],fallbackReasons=[],assetLoaded=True,
           screenshotPath=str(folder/"frame.ppm"),submittedFrameSequence=frame, **{"pass":True})
    expect(result["readiness"],ready=True)
    expect(result["runtimeComposition"], runtimeOnlyComposition=True,qualifiedCookedShaderProvider=True,
           cookedResourcePolicy=True,sourceShaderFallbackEnabled=False,cookedShaderRoot=doc["shaders"][api]["root"])
    expect(sample, satisfied=True, captureTick=120, cameraBookmarkId="hero", fixedTimeNumerator=1,
           fixedTimeDenominator=60, deterministicSeed=viewer["fixedTime"]["deterministicSeed"],
           manifestContentSha256=doc["manifestSha256"],captureCarryingFrameSequence=frame,
           requestedPipeline="deferred",observedPipeline="deferred",quality="high")
    exe = sample["renderExecutionReceipt"]
    expect(exe,available=True,graphComposed=True,executionSucceeded=True,presented=True,succeeded=True,
           backend=api,requestedRecipe="deferred",resolvedRecipe="deferred",quality="high")
    expect(exe["frameIdentity"], frameSequence=frame,sceneRevision=sample["captureSceneRevision"])
    expect(exe["lighting"],iblExecutionReady=True,csmExecutionReady=True)
    expect(exe["postProcess"],taaExecuted=True,exposureExecuted=True,historyCommitted=True,historyAbandoned=False)
    current = result["renderDiagnostics"]
    material = doc["product"]
    expect(material,draws=16,meshes=16,transparent=5)
    assets = verify.check_assets(result,root/"app"/lab.LAB)
    require(assets[lab.ALIAS]["artifact"]==material["modelSha256"],"Different model")
    expect(current,renderSceneObjectCount=16,transparentExecutedDrawCount=5,opaqueExecutedDrawCount=9,
           transparentMaterialFallbackBindingCount=0,materialUsedFallback=False)
    # Offscreen emitter and blocker must not be camera-visible.
    presented = current["presentedMaterialBindings"]
    require(len(presented)==14 and not current["presentedMaterialBindingsOverflow"],"Missing visible material")
    for row in presented:
        expect(row,fallbackUsed=False,frameSequence=frame,presentationSequence=frame)
    known = {x["parameterLayoutHash"] for x in material["materials"]}
    require({x["parameterLayoutHash"] for x in presented} == known, "Unexpected V2/V3 receipt set")
    features = {f["featureId"]:f["graphPassNames"] for f in exe["features"]}
    require(not features[9], "Screen-space specular must be off")
    if mode=="direct":
        require("sceneGI" not in current and not features[13] and not current.get("diffuseGIRequested"),
                "Direct control traced incident light")
    else:
        expect(current, sceneGIRequest=mode,sceneGISamples=1,diffuseGICompleted=True,diffuseGIFrameSequence=frame,
               diffuseGIHistoryFrameSequence=frame,diffuseGIHistoryCommitted=True,
               diffuseGIFailureMask=0,diffuseGIInvalidSamples=0)
        work = current["sceneGI"]
        expect(work, materials=16,litReflections=mode=="lit",tablesReused=True,shadowTruncated=0)
        require(work["receivers"] > 0 and work["lightEvaluations"] > 0 and
                current["diffuseGIRays"] - current["litReflectionRays"] >= work["receivers"] and
                (current["litReflectionRays"] > 0) == (mode=="lit") and
                "RayTracedDiffuseGI" in features[13] and "DiffuseGIReplacement" in features[13], "No actual lighting")
    raw = (folder/"frame.ppm").read_bytes()
    require(raw.startswith(HEADER) and len(raw)==len(HEADER)+2560*1440*3, "Wrong screenshot")
    values = region_means(np.frombuffer(raw,dtype=np.uint8,offset=len(HEADER)).reshape(1440,2560,3))
    return dict(arm=arm, backend=api,mode=mode,frame=frame,regions=values,
                receiptSha256=lab.sha(folder/"receipt.json"),imageSha256=receipt["files"]["frame.ppm"],
                host=doc["executableSha256"],geometry=material["meshSha256"],camera=doc["camera"],
                program=doc["shaders"][api]["receiptSha256"],sceneGI=current.get("sceneGI"),
                emitterAndBlockerOffscreen=True)


def collect(home):
    home = home.resolve(strict=True)
    feature, = [f for f in lab.read(lab.ROOT/"feature_list.json")["features"] if f["id"]=="gfx-24"]
    rows = []
    results = {}
    for api in fixture.APIS:
        group = [read_frame(home,arm,api,mode,feature) for arm in fixture.VARIANTS for mode in fixture.MODES]
        require(len({r["program"] for r in group})==1, "Mixed shader generations")
        require(len({r["geometry"] for r in group if r["arm"]!="blocked"})==1, "Unpaired geometry")
        results[api] = classify({(r["arm"],r["mode"]):r["regions"] for r in group})
        rows.extend(group)
    require(len({r["host"] for r in rows})==1 and all(r["camera"]==lab.CAMERA for r in rows),"Mixed instruments")
    return dict(schema="RVX.SceneGI.Lightbox.v1",evidenceComplete=True,frames=rows,comparisons=results,
                supported=all(x["supported"] for x in results.values()),visualApproval=False,
                scope="Only the selected offscreen mirror geometry and displayed red signal. A matte "
                      "measurement is reported separately. No general radiance error or performance claim.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--root",type=Path,required=True)
    parser.add_argument("--output",type=Path,required=True)
    args = parser.parse_args()
    result = collect(args.root)
    lab.save(args.output,result)
    print("Complete:",result["evidenceComplete"], "supported:",result["supported"])
    if not result["supported"]:
        raise SystemExit(1)
