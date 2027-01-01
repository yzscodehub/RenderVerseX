"""Verify the two private model-viewer packages and four independent native presentations."""

import argparse
from collections import Counter
from datetime import datetime
import math
from pathlib import Path
import re
import struct
import sys

import numpy as np

import stage_lab as lab
from stage_lab import products, read, require, sha

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "Delivery"))
from history_parity import check_assets, rgb_difference
from matrix import HEADER, check_log, expect, uint


def verify_evidence(path, feature):
    name = path.relative_to(lab.ROOT).as_posix()
    records = [entry for entry in feature["evidence"] if entry.get("artifact") == name]
    require(len(records) == 1, f"Missing or duplicate registered evidence: {name}")
    record = records[0]
    task, = [t for t in feature["verification"] if t["id"] == record["verificationId"]]
    expect(record, result="passed", exitCode=0, command=task["command"], artifactSha256=sha(path))
    expect(task, expectedArtifact=name)


def verify_run(folder, api, stage_sha):
    receipt = read(folder/"receipt.json")
    expect(receipt, schema="RVX.SurfaceTransport.Run.v1", backend=api, stageSha256=stage_sha, exitCode=0,
           artifacts={name:sha(folder/name) for name in ("host.log","sample.json","frame.ppm","native.json")})
    require(datetime.fromisoformat(receipt["start"]) < datetime.fromisoformat(receipt["end"]), "Invalid run times")


def programs(api, record):
    backend = lab.SHADERS[api]
    root = lab.TREE / "Tests/Fixtures/Gfx25CandidateShaders" / backend
    expect(record, root=str(root), files=lab.inventory(root), receiptSha256=sha(root.with_suffix(".sha256")))
    lines = root.with_suffix(".sha256").read_text(encoding="ascii").splitlines()
    require(re.fullmatch(r"RVX\.ShowcaseShaderFixture\.v2 "+backend+r" [a-f0-9]{20}", lines[0])
            and re.fullmatch(r"[a-f0-9]{64}", lines[1]) and
            lines[2:] == [f"{v}  {k}" for k,v in sorted(record["files"].items())], "Shader fixture mismatch")
    found = {}
    for name in record["files"]:
        if not name.endswith(".rvxshader"):
            continue
        raw = (root / name).read_bytes()
        require(raw.startswith(b"RVXSHD2\0") and struct.unpack_from("<Q",raw,32)[0] == len(raw), "Shader envelope")
        def section(field):
            offset, length = struct.unpack_from("<QQ", raw, field)
            require(offset >= 200 and offset+length <= len(raw), "Shader section out of bounds")
            return raw[offset:offset+length]
        key, bytecode = section(72), section(104)
        require(bytecode.startswith(b"DXBC" if api == "dx12" else b"\x03\x02\x23\x07"), "Wrong shader backend")
        for family in ("DefaultLit.hlsl", "DefaultLitTransport.hlsl"):
            for entry in ("PSMain", "PSForwardSurfaceData", "PSForwardTranslucencyGuarded"):
                expected = b"".join(struct.pack("<I",len(s))+s.encode() for s in (family,entry,"ps_6_0",entry))
                if key == expected:
                    found.setdefault(family+"/"+entry, []).append(dict(file=name, code=products.sha(bytecode)))
    require(len(found) == 6 and all(len(v) == (2 if k.endswith("SurfaceData") else 1)
                                    for k,v in found.items()), "Missing direct shader variants")
    return found


def verify_stage(output, arm):
    record = read(output/"stage.json")
    app = output/"app"
    root = app/lab.LAB
    fixture = Path(record["fixture"])
    expect(record, schema="RVX.SurfaceLab.Stage.v1", passed=True, lookupAlias=lab.ALIAS, note=lab.NOTICE,
           camera=lab.CAMERA, executableSha256=sha(app/lab.EXE), files=lab.inventory(app),
           manifestSha256=sha(root/lab.MANIFEST), catalogSha256=sha(root/"catalog.json"),
           licenseSha256=sha(root/lab.LICENSE), writerSha256=sha(lab.WRITER),
           writerArguments=lab.catalog_args(root,fixture/"source"))
    require(sha(lab.BIN/lab.EXE) == record["executableSha256"] and
            sha(lab.BIN/lab.LAB/lab.LICENSE) == record["licenseSha256"], "Changed host or license")
    require(re.fullmatch("[0-9a-f]{40}",record["commit"]), "Missing commit")
    for dll in lab.BIN.glob("*.dll"):
        require(sha(dll) == sha(app/dll.name), "Changed DLL")
    product = lab.describe(arm, fixture, root/lab.PACKAGE)
    require(product == record["product"] and lab.inventory(Path(record["sourceModelRoot"])) ==
            lab.inventory(root/lab.PACKAGE), "Changed source or staged package")
    viewer = lab.one(read(root/lab.MANIFEST)["samples"],"model-viewer")
    expect(lab.one(viewer["cameraBookmarks"],"hero"), **lab.CAMERA)
    expect(viewer["fixedTime"], numerator=1, denominator=60)
    catalog = read(root/"catalog.json")
    expect(catalog, schemaId="RVX.SampleAssetCatalog", schemaVersion=4)
    require(len(catalog["assets"]) == 2 and lab.one(catalog["assets"],lab.ENVIRONMENT) ==
            lab.one(read(lab.BIN/lab.LAB/"catalog.json")["assets"],lab.ENVIRONMENT), "Unexpected environment")
    model = lab.one(catalog["assets"],lab.ALIAS)
    expect(model, kind="model", path=lab.PACKAGE+"/"+products.MODEL, qualificationEligible=False,
           redistributable=True, modificationNotice=lab.NOTICE)
    expect(model["source"], uri="urn:rvx:generated-surface-transport")
    expect(model["license"], file=lab.LICENSE, spdxId="LicenseRef-RenderVerseX-Generated")
    for asset in catalog["assets"]:
        for file in asset["files"]:
            path = root/file["path"]
            require(root in path.parents and ".." not in path.parts and sha(path) == file["sha256"]
                    and path.stat().st_size == file["byteCount"], "Changed catalog entry")
    return record, viewer


def bindings(d, product, frame):
    """Receipts identify shader-visible facts, not original material names."""
    expect(d, presentedMaterialBindingsAvailable=True, presentedMaterialBindingsOverflow=False)
    def signature(row):
        return (uint(row, "parameterLayoutHash"), uint(row, "featureMask"), uint(row, "shadingModel"),
                row["surfacePathEligibility"])
    receipts = d["presentedMaterialBindings"]
    expected = product["materials"]
    require(len(expected) >= 12 and Counter(map(signature, receipts)) == Counter(map(signature, expected)),
            "Missing, extra or mismatched presented material signatures")
    handles = set()
    for item in receipts:
        expect(item, fallbackUsed=False, frameSequence=frame, presentationSequence=frame, textureEntryCount=0)
        handle = uint(item,"materialSlot"), uint(item,"materialGeneration",minimum=1)
        require(handle not in handles, "Duplicate presented material handle")
        handles.add(handle)
        for key in ("descriptorRevision", "contentRevision", "descriptorContentKey"):
            uint(item,key,minimum=1)
    return [dict(name=mat["name"], version=mat["version"], candidates=[
                row["materialSlot"] for row in receipts if signature(row) == signature(mat)]) for mat in expected]


def native_report(path, api):
    native = read(path)
    expect(native, schemaVersion=1, available=True, readComplete=True, passed=True,
           warningCount=0, errorCount=0, corruptionCount=0)
    if api == "dx12":
        expect(native, schema="RVX.DX12DebugQueue", debugLayerEnabled=True,
               criticalMessagesVisible=True, discardedMessageCount=0)
    else:
        expect(native, schema="RVX.VulkanValidation", validationEnabled=True, messengerCreated=True,
               coverage="warning-error-through-instance-destruction", messageCount=0)


def observation(output, record, viewer, api):
    folder, root = output/api, output/"app"/lab.LAB
    verify_run(folder, api, sha(output/"stage.json"))
    product = record["product"]
    plan = lab.launch(output, api, record["commit"])
    require(record["runs"][api] == plan, "Changed run plan")
    shaders = programs(api, record["shaders"][api])
    log = check_log(folder/"host.log")
    native_report(folder/"native.json",api)
    report = read(folder/"sample.json")
    frame = uint(report,"presentedFrameSequence",minimum=1)
    expect(report, schemaId="RVX.SampleReport", sampleName="model-viewer", requestedBackend=api, backend=api,
           requestedRenderPath="direct", actualRenderPath="direct", quality="high", width=2560, height=1440,
           fallbackReasons=[], assetLoaded=True, assetId=lab.ALIAS, assetRoot=str(root), catalogPath=str(root/"catalog.json"),
           assetPath=str(root/lab.PACKAGE/products.MODEL), submittedFrameSequence=frame,
           validationRunId=plan["environment"]["RVX_VALIDATION_RUN_ID"], screenshotPath=str(folder/"frame.ppm"),
           **{"pass":True})
    expect(report["readiness"], ready=True)
    expect(report["runtimeComposition"], runtimeOnlyComposition=True, qualifiedCookedShaderProvider=True,
           cookedResourcePolicy=True, sourceShaderFallbackEnabled=False, cookedResourceRoot=str(root),
           cookedShaderRoot=record["shaders"][api]["root"])
    assets = check_assets(report,root)
    require(set(assets) == {lab.ALIAS, lab.ENVIRONMENT} and assets[lab.ALIAS]["artifact"] == product["modelSha256"],
            "Wrong admitted model or environment")
    require({"ModelResourceLoad","SceneInstantiation","ModelRenderReady","DirectionalLightScene",
             "CookedModelRasterActualExecutionQualified"} <= set(report["enabledFeatures"]), "Missing model execution")
    for name, count in [("materials",len(product["materials"])), ("meshes",product["meshes"]), ("nodes",product["nodes"])]:
        require(f"model {name}={count}" in report["resourceDiagnostics"], f"Missing model {name}")
    view = report["visualContractReceipt"]
    expect(view, satisfied=True, captureTick=120, cameraBookmarkId="hero", fixedTimeNumerator=1, fixedTimeDenominator=60,
           deterministicSeed=viewer["fixedTime"]["deterministicSeed"], manifestContentSha256=record["manifestSha256"],
           requestedPipeline="forward-plus", observedPipeline="forward-plus", quality="high",
           captureCarryingFrameSequence=frame)
    receipt = view["renderExecutionReceipt"]
    expect(receipt, available=True, graphComposed=True, executionSucceeded=True, presented=True, succeeded=True,
           backend=api, requestedRecipe="forward-plus", resolvedRecipe="forward-plus", quality="high")
    expect(receipt["build"],sourceCommit=record["commit"],preset="win_x64_release")
    expect(receipt["frameIdentity"],frameSequence=frame,sceneRevision=view["captureSceneRevision"])
    expect(receipt["viewIdentity"],role="main",cameraEntityPacked=view["captureCameraEntityPacked"])
    expect(receipt["lighting"], iblExecutionReady=True, csmExecutionReady=True)
    owners = {}
    for feature in receipt["features"]:
        owner = uint(feature,"featureId",minimum=1)
        require(owner not in owners, "Duplicate feature")
        names = feature["graphPassNames"]
        expect(feature, selected=True, fallbackUsed=False, graphPassCount=len(names), executedGraphPassCount=len(names))
        expect(feature["readiness"],executed=True)
        owners[owner] = names
    require("ShadowPass" in owners[1] and owners[8] == ["OpaquePass"] and
            "OpaqueSceneColorPyramidBase" in owners[10] and "TransmissionDepthPyramidMip0" in owners[10] and
            "TransparentSortedAndAdditive" in owners[11] and "TAAResolve" in owners[2], "Missing main passes")
    d = report["renderDiagnostics"]
    transparent = product["transparent"]
    expect(d, completedPresentedFrameSequence=frame, renderPolicyExecutedTier="Direct", textureIBLEnabled=True,
           nativeValidationEnabled=True,nativeValidationAvailable=True,nativeValidationReadComplete=True,
           nativeValidationWarningCount=0,nativeValidationErrorCount=0,nativeValidationCorruptionCount=0,
           opaqueExecutionCompleted=True, opaqueExecutedDrawCountAvailable=True, opaqueMaterialFallbackBindingCount=0,
           transparentExecutionFailed=False, transparentPresentedFrameAligned=True, transparentReceiptFrameSequence=frame,
           transparentExecutedDrawCount=transparent, transparentExecutedPacketCount=transparent,
           transparentThinTransmissionDrawCount=transparent, transparentMaterialFallbackBindingCount=0,
           transparentSkippedExecutionDrawCount=0, transparentSkippedMaterialBindingCount=0)
    uint(d,"directionalShadowDrawCount",minimum=1)
    opaque = uint(d,"opaqueExecutedDrawCount",minimum=1)
    require(opaque <= product["draws"]-transparent and
            d["opaqueInstancingExecutedPacketCount"] == product["draws"]-transparent, "Wrong opaque packet count")
    candidates = bindings(d,product,frame)
    image = (folder/"frame.ppm").read_bytes()
    require(image.startswith(HEADER) and len(image)==len(HEADER)+2560*1440*3, "Invalid 2K P6")
    rgb = image[len(HEADER):]
    require(len(set(rgb[::127])) > 8, "Uninformative image")
    return dict(backend=api, arm=product["arm"], frame=frame, shaders=shaders, owners=owners,
                opaqueDraws=opaque, transparentDraws=transparent, receipts=d["presentedMaterialBindings"],
                materialCandidates=candidates, assets=assets, logSha256=log, sampleSha256=sha(folder/"sample.json"),
                nativeSha256=sha(folder/"native.json"), imageSha256=products.sha(image)), rgb


def region_statistics(dx, vk):
    require(dx.shape == vk.shape and dx.ndim == 2 and dx.shape[1] == 3 and len(dx), "Empty glass region")
    dark_dx, dark_vk = dx.max(axis=1) <= 48, vk.max(axis=1) <= 48
    delta = np.abs(dx.astype(np.int16) - vk)
    peak = delta.max(axis=1)
    large = float((peak > 32).mean())
    disagreement = float((dark_dx != dark_vk).mean())
    def summary(rgb, dark):
        return dict(nearBlackPixels=int(dark.sum()), nearBlackFraction=float(dark.mean()),
                    meanRGB=rgb.mean(axis=0).tolist())
    return dict(pixelCount=len(dx), dx12=summary(dx, dark_dx), vulkan=summary(vk, dark_vk),
                meanAbsoluteChannelError=float(delta.mean()), peakAbsoluteChannelError=int(peak.max()),
                differentPixels=int((peak != 0).sum()), over32Fraction=large, darkDisagreementFraction=disagreement,
                obviousMismatch=large >= .10 or disagreement >= .10)


def glass_regions(fixture, dx, vk):
    """Intersect pixel-centre rays with the source slabs, including visible side faces."""
    scene = read(fixture/"source"/products.GLTF)
    width, height = 2560, 1440
    eye = lab.CAMERA["position"][2]
    focal = height / (2*math.tan(math.radians(lab.CAMERA["verticalFieldOfViewDegrees"]/2)))
    views = [np.frombuffer(raw, dtype=np.uint8).reshape(height,width,3) for raw in (dx,vk)]
    result = {}
    for node in scene["nodes"]:
        if "mesh" not in node:
            continue
        for primitive in scene["meshes"][node["mesh"]]["primitives"]:
            if not 8 <= primitive["material"] < 12:
                continue
            require("matrix" not in node and "rotation" not in node and node["name"] not in result,
                    "Unsupported glass projection or duplicate node")
            pos = scene["accessors"][primitive["attributes"]["POSITION"]]
            endpoints = np.array([pos["min"], pos["max"]])*node.get("scale",[1,1,1])+node.get("translation",[0,0,0])
            lo, hi = endpoints.min(axis=0), endpoints.max(axis=0)
            require(np.isfinite(endpoints).all() and (hi > lo).all() and hi[2] < eye, "Bad glass bounds")
            near, far = eye-hi[2], eye-lo[2]
            origin = np.array([width/2,height/2])
            projected = np.array([origin + focal*np.array([x,-y])/t
                                  for x in (lo[0],hi[0]) for y in (lo[1],hi[1]) for t in (near,far)])
            x0,y0 = np.floor(projected.min(axis=0)).astype(int)
            x1,y1 = np.ceil(projected.max(axis=0)).astype(int)
            require(0 <= x0 < x1 <= width and 0 <= y0 < y1 <= height, "Glass outside fixed viewport")
            y,x = np.mgrid[y0:y1,x0:x1]
            rx,ry = (x+.5-width/2)/focal, (height/2-y-.5)/focal
            enter = np.maximum(near,np.maximum(np.minimum(lo[0]/rx,hi[0]/rx), np.minimum(lo[1]/ry,hi[1]/ry)))
            leave = np.minimum(far,np.minimum(np.maximum(lo[0]/rx,hi[0]/rx), np.maximum(lo[1]/ry,hi[1]/ry)))
            center = (lo+hi)/2
            middle = (np.abs(rx*near-center[0]) <= (hi[0]-lo[0])/4) & (np.abs(ry*near-center[1]) <= (hi[1]-lo[1])/4)
            u,v = np.floor(origin + focal*np.array([center[0],-center[1]])/near).astype(int)
            def region(mask):
                return region_statistics(*(image[y0:y1,x0:x1][mask] for image in views))
            result[node["name"]] = dict(boundsMetres=[lo.tolist(),hi.tolist()], centerPixel=[int(u),int(v)],
                                        dx12CenterRGB=views[0][v,u].tolist(), vulkanCenterRGB=views[1][v,u].tolist(),
                                        center=region(middle), whole=region(enter<=leave))
    require(set(products.NAMES[8:]) <= result.keys(), "Missing glass projection")
    return result


def check(v2,v3):
    records, results, images = {}, [], {}
    feature, = [f for f in read(lab.ROOT/"feature_list.json")["features"] if f["id"] == "gfx-24"]
    for arm, folder in (("v2",v2.resolve(strict=True)),("v3",v3.resolve(strict=True))):
        verify_evidence(folder/"stage.json", feature)
        record, viewer = verify_stage(folder,arm)
        records[arm] = record
        for api in lab.SHADERS:
            verify_evidence(folder/api/"receipt.json", feature)
            observed, images[arm,api] = observation(folder,record,viewer,api)
            observed["stageSha256"] = sha(folder/"stage.json")
            results.append(observed)
    for key in ("commit","executableSha256","camera","manifestSha256","shaders"):
        require(records["v2"][key] == records["v3"][key], "Unmatched experiment: "+key)
    for key in ("fixtureSha256","meshSha256","draws","transparent"):
        require(records["v2"]["product"][key] == records["v3"]["product"][key], "Unmatched fixture: "+key)
    glass = {arm:glass_regions(Path(records[arm]["fixture"]),images[arm,"dx12"],images[arm,"vulkan"]) for arm in records}
    anomalies = {arm:[name for name,v in slabs.items() if v["center"]["obviousMismatch"] or v["whole"]["obviousMismatch"]]
                 for arm,slabs in glass.items()}
    backend = {arm:rgb_difference(images[arm,"dx12"],images[arm,"vulkan"]) for arm in records}
    return dict(schema="RVX.SurfaceLab.Comparison.v1", passed=True, evidenceComplete=True,
                visualApproval=False, observations=results, glass=glass, obviousGlassMismatches=anomalies,
                glassMismatchDetected=any(anomalies.values()),
                backendPixelExact={arm:d["differentPixels"] == 0 for arm,d in backend.items()},
                glassMethod="Unjittered upper-left pixel centres. Whole is the projected box silhouette, center "
                            "is the central half width and height of its front face. Near-black means max RGB8 <= 48. "
                            "Flag when at least 10% of either region differs by >32 in any channel or in dark classification. "
                            "These are diagnostic flags, not optical qualification thresholds.",
                armDeltas={api:rgb_difference(images["v2",api], images["v3",api]) for api in lab.SHADERS},
                backendDeltas=backend,
                note="passed concerns evidence completeness only. Presented signatures are checked as a multiset. "
                     "Slots with identical signatures cannot be "
                     "assigned to individual named swatches by this receipt. No optical accuracy claim.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("v2","v3","output"):
        parser.add_argument("--"+name,type=Path,required=True)
    args = parser.parse_args()
    lab.save(args.output,check(args.v2,args.v3))
    print(args.output)
