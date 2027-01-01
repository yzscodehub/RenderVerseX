"""Verify registered offscreen thin-interface observations and preserve negative results."""
import argparse
from datetime import datetime
from pathlib import Path

import numpy as np

import check_lab as verify
from check_scene_lab import region_means
import scene_interface as fixture
import scene_lab as scene
import stage_lab as lab
from check_products import require, sha
from matrix import HEADER, check_log, expect, uint


BEFORE = "scene-interface-before"
AFTER = "scene-interface-after"
SCHEMA = "RVX.SceneGI.ThinInterfaceComparison.v1"


def classify(values):
    require(set(values) == set(fixture.TAU) and all(type(v) in (int,float) and 0 <= v <= 255.000001
                                                   for v in values.values()), "Invalid mirror Y8 controls")
    opaque, trace, half, clear = (values[key] for key in fixture.TAU)
    thresholds = fixture.LIMITS
    gap = abs(trace-opaque)
    retained = half/opaque if opaque > 0 else None
    checks = dict(opaqueLit=opaque >= thresholds["minimumOpaqueY8"],
                  traceContinuous=gap <= thresholds["maximumTraceGap"],
                  opaqueDistinct=opaque-clear >= thresholds["minimumOpaqueClearGap"],
                  halfDistinct=half-clear >= thresholds["minimumHalfClearGap"],
                  halfRetained=retained is not None and retained >= thresholds["minimumHalfFraction"])
    return dict(mirrorY8=values, traceGap=gap, halfFraction=retained, halfMinusClear=half-clear,
                opaqueMinusClear=opaque-clear, checks=checks, supported=all(checks.values()))


def measure(path, image_hash):
    raw = path.read_bytes()
    require(sha(raw) == image_hash and raw.startswith(HEADER) and len(raw) == len(HEADER)+2560*1440*3,
            f"Invalid or changed frame {path}")
    regions = region_means(np.frombuffer(raw,dtype=np.uint8,offset=len(HEADER)).reshape(1440,2560,3))
    return {k:dict(rgb=v, y8=sum(x*w for x,w in zip(v, (0.2126,0.7152,0.0722), strict=True)))
            for k,v in regions.items()}


def read_run(home, feature, prefix, arm, api, stage):
    root = home / f"{prefix}-{arm}-lit-{api}"
    verify.verify_evidence(root/"receipt.json", feature)
    receipt = lab.read(root/"receipt.json")
    _, call = scene.plan(stage,api,"lit",root)
    expect(receipt, api=api, mode="lit", stageSha256=lab.sha(stage), call=call, exitCode=0,
           files={f:lab.sha(root/f) for f in ("host.log","frame.ppm","sample.json","native.json")})
    require(datetime.fromisoformat(receipt["start"]) < datetime.fromisoformat(receipt["end"]), "Invalid run times")
    check_log(root/"host.log")
    verify.native_report(root/"native.json",api)
    digest = receipt["files"]["frame.ppm"]
    return dict(stageSha256=receipt["stageSha256"], receiptSha256=lab.sha(root/"receipt.json"),
                imageSha256=digest, sampleSha256=receipt["files"]["sample.json"],
                regions=measure(root/"frame.ppm",digest))


def sample_evidence(root, folder, doc, viewer, api):
    source = root/"app"/lab.LAB
    product = doc["product"]
    verify.programs(api,doc["shaders"][api])
    sample = lab.read(folder/"sample.json")
    frame = uint(sample,"presentedFrameSequence",minimum=120)
    expect(sample, schemaId="RVX.SampleReport", sampleName="model-viewer", backend=api, requestedBackend=api,
           requestedRenderPath="direct", actualRenderPath="direct", width=2560, height=1440, quality="high",
           validationRunId=folder.name, submittedFrameSequence=frame, screenshotPath=str(folder/"frame.ppm"),
           assetLoaded=True, assetId=lab.ALIAS, assetRoot=str(source), catalogPath=str(source/"catalog.json"),
           assetPath=str(source/lab.PACKAGE/lab.products.MODEL), fallbackReasons=[], **{"pass":True})
    expect(sample["readiness"],ready=True)
    expect(sample["runtimeComposition"],runtimeOnlyComposition=True,qualifiedCookedShaderProvider=True,
           cookedResourcePolicy=True,sourceShaderFallbackEnabled=False,cookedResourceRoot=str(source),
           cookedShaderRoot=doc["shaders"][api]["root"])
    assets = verify.check_assets(sample,source)
    require(set(assets) == {lab.ALIAS,lab.ENVIRONMENT} and assets[lab.ALIAS]["artifact"] == product["modelSha256"],
            "Wrong staged assets")
    view = sample["visualContractReceipt"]
    expect(view, satisfied=True, captureTick=120, cameraBookmarkId="hero", captureCarryingFrameSequence=frame,
           requestedPipeline="deferred", observedPipeline="deferred", quality="high", fixedTimeNumerator=1,
           fixedTimeDenominator=60, deterministicSeed=viewer["fixedTime"]["deterministicSeed"],
           manifestContentSha256=doc["manifestSha256"])
    execution = view["renderExecutionReceipt"]
    expect(execution, available=True, graphComposed=True, executionSucceeded=True, presented=True,
           succeeded=True, backend=api, requestedRecipe="deferred", resolvedRecipe="deferred", quality="high")
    expect(execution["build"],sourceCommit=doc["commit"],preset="win_x64_release")
    expect(execution["frameIdentity"],frameSequence=frame,sceneRevision=view["captureSceneRevision"],
           configurationRevision=view["captureConfigurationRevision"],surfaceGeneration=view["captureSurfaceGeneration"])
    expect(execution["lighting"],iblExecutionReady=True,csmExecutionReady=True)
    expect(execution["postProcess"],taaExecuted=True,exposureExecuted=True,historyCommitted=True,historyAbandoned=False)
    features = {row["featureId"]:row["graphPassNames"] for row in execution["features"]}
    require(not features[9] and {"RayTracedDiffuseGI","DiffuseGIReplacement"} <= set(features[13]),
            "Missing scene GI or unexpected screen reflections")
    d = sample["renderDiagnostics"]
    expect(d,renderSceneObjectCount=16,opaqueExecutedDrawCount=9,transparentExecutedDrawCount=5,
           transparentMaterialFallbackBindingCount=0,materialUsedFallback=False,sceneGIRequest="lit",
           sceneGISamples=1,diffuseGIRequested=True,diffuseGICompleted=True,diffuseGIFrameSequence=frame,
           diffuseGIHistoryFrameSequence=frame,diffuseGIHistoryCommitted=True,diffuseGIFailureMask=0,
           diffuseGIInvalidSamples=0,completedPresentedFrameSequence=frame)
    # The off-camera test material changes the RT set but must never add a raster draw.
    verify.bindings(d,dict(materials=product["materials"][:14]),frame)
    work = d["sceneGI"]
    expect(work,materials=16,directionalCount=1,pointCount=0,spotCount=0,litReflections=True,
           tablesReused=True,shadowTruncated=0,indexBuffers=16,normalBuffers=16)
    require(work["receivers"] > 0 and work["lightEvaluations"] > 0 and work["shadowRays"] > 0 and
            d["litReflectionRays"] > 0 and d["diffuseGIRays"]-d["litReflectionRays"] >= work["receivers"],
            "Incomplete secondary lighting")
    return dict(frame=frame,work=work,reflectionRays=d["litReflectionRays"],host=doc["executableSha256"],
                shaderReceipt=doc["shaders"][api]["receiptSha256"], model=product["modelSha256"],
                geometry=product["meshSha256"],fixture=product["fixtureSha256"],
                material=product["materials"][15]["sha256"])


def compare(rows):
    return {api:classify({arm:rows[api][arm]["regions"]["mirror"]["y8"] for arm in fixture.TAU})
            for api in scene.APIS}


def prior_changes(home, feature, current):
    path = home/(BEFORE+"-metrics.json")
    name = path.relative_to(lab.ROOT).as_posix()
    task, = [p for p in feature["verification"] if p["expectedArtifact"] == name]
    receipt, = [r for r in feature["evidence"] if r["verificationId"] == task["id"]]
    pin = lab.sha(path)
    expect(receipt,command=task["command"],artifact=name,artifactSha256=pin)
    doc = lab.read(path)
    expect(doc,schema=SCHEMA,prefix=BEFORE,evidenceComplete=True,regions=fixture.REGIONS,
           limits=fixture.LIMITS,transmission=fixture.TAU)
    # Re-read the registered old packages and runs. The installed shader
    # generation can legitimately have changed since those captures.
    previous = doc["frames"]
    changes = {}
    for api in scene.APIS:
        changes[api] = {}
        for arm in fixture.TAU:
            old = previous[api][arm]
            new = current[api][arm]
            stage = home/f"{BEFORE}-{arm}-stage"/"stage.json"
            verify.verify_evidence(stage,feature)
            archive = lab.read(stage)
            expect(archive,files=lab.inventory(stage.parent/"app"),executableSha256=old["host"],camera=lab.CAMERA)
            expect(archive["shaders"][api],receiptSha256=old["shaderReceipt"])
            expect(archive["product"],modelSha256=new["model"],meshSha256=new["geometry"],
                   fixtureSha256=new["fixture"])
            expect(old, model=new["model"], geometry=new["geometry"], fixture=new["fixture"],
                   material=new["material"], **read_run(home,feature,BEFORE,arm,api,stage))
            changes[api][arm] = dict(mirrorDeltaY8=new["regions"]["mirror"]["y8"]-old["regions"]["mirror"]["y8"],
                                     hostChanged=old["host"]!=new["host"],
                                     shaderReceiptChanged=old["shaderReceipt"]!=new["shaderReceipt"])
    checks = compare(previous)
    passed = all(x["supported"] for x in checks.values())
    expect(doc,comparisons=checks,passed=passed)
    expect(receipt,result="passed" if passed else "failed",exitCode=0 if passed else 1)
    return dict(reportSha256=pin,passed=passed,comparisons=checks,changes=changes)


def collect(home, prefix):
    require(home.absolute() == home.resolve(strict=True) == lab.HOME and prefix in (BEFORE,AFTER),
            "Wrong evidence selection")
    home = lab.HOME
    feature, = [f for f in lab.read(lab.ROOT/"feature_list.json")["features"] if f["id"] == "gfx-24"]
    rows = {api:{} for api in scene.APIS}
    for arm,tau in fixture.TAU.items():
        base = f"scene-interface-{arm}"
        root = home/f"{prefix}-{arm}-stage"
        stage = root/"stage.json"
        for path in (home/base/"fixture.json", home/(base+"-cook.log"), stage):
            verify.verify_evidence(path,feature)
        doc,viewer = verify.verify_stage(root,"v3")
        expect(doc,fixture=str(home/base),sourceModelRoot=str(home/(base+"-cooked")))
        expect(lab.read(home/base/"fixture.json"),schema=fixture.SCHEMA,variant=arm,transmission=tau)
        expect(doc["product"],draws=16,meshes=16,nodes=17,transparent=6 if tau else 5)
        for api in scene.APIS:
            frame = read_run(home,feature,prefix,arm,api,stage)
            frame.update(sample_evidence(root,home/f"{prefix}-{arm}-lit-{api}",doc,viewer,api))
            rows[api][arm] = frame
    all_rows = [r for group in rows.values() for r in group.values()]
    for key in ("host","geometry"):
        require(len({item[key] for item in all_rows}) == 1, "Changed "+key)
    require(len({item["material"] for item in all_rows}) == 4, "Missing interface materials")
    for group in rows.values():
        require(len({item["shaderReceipt"] for item in group.values()}) == 1, "Mixed shader generations")
        require(len({item["work"]["lightContentKey"] for item in group.values()}) == 1, "Changed light set")
    checks = compare(rows)
    return dict(schema=SCHEMA,prefix=prefix,evidenceComplete=True,passed=all(x["supported"] for x in checks.values()),
                visualApproval=False,regions=fixture.REGIONS,limits=fixture.LIMITS,transmission=fixture.TAU,
                geometry=fixture.geometry(),frames=rows,comparisons=checks,
                before=prior_changes(home,feature,rows) if prefix == AFTER else None,
                method="Mean displayed Rec.709 RGB8 luma on the mirror. Lit 1 spp. A tilted white interface "
                       "intercepts the mirror bundle in front of a black metallic stop. Only transmission varies.",
                scope="Tests near-zero continuity and remaining response at partial transmission. "
                      "Single frames include environment and direct lighting. They cannot identify the individual "
                      "terms, establish absolute energy accuracy or qualify other geometries.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", required=True, type=Path)
    parser.add_argument("--prefix", choices=(BEFORE,AFTER), required=True)
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    try:
        result = collect(args.root,args.prefix)
    except (KeyError,ValueError,OSError,TypeError,IndexError) as error:
        lab.save(args.output,dict(schema=SCHEMA,prefix=args.prefix,evidenceComplete=False,passed=False,
                                  error=str(error)))
        raise
    lab.save(args.output,result)
    print(result["comparisons"])
    if not result["passed"]:
        raise SystemExit(1)
