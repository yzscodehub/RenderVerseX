"""Verify the integrated room against the registered diagram, runtime and native controls."""
import argparse
from collections import Counter
import importlib.util
from pathlib import Path
import re

import numpy as np

import study_finish as capture
from study_finish import EXE, HOME, ROOT, TREE, BIN, check, check_local, pixels, read, scores, sha, write

TARGETS = TREE/"RealScene"
STEM = "authored-living-room-deferred"
ASSETS = BIN/"Assets/AuthoredLivingRoomCooked"
TAGS = {"dx12":"finish-first-dx12", "vulkan":"finish-vulkan"}
OWNERS = ROOT / "Samples/RenderVerseSamples/Tools/analyze_temporal_window.py"
spec = importlib.util.spec_from_file_location("room_history_owners", OWNERS)
owners = importlib.util.module_from_spec(spec)
spec.loader.exec_module(owners)


def check_reflections(report, evidence, *, local, screen, layers=False):
    d = report["renderDiagnostics"]
    receipt = report["visualContractReceipt"]
    e = receipt["renderExecutionReceipt"]
    frame = report["presentedFrameSequence"]
    check(report["pass"] and receipt["satisfied"] and not report["fallbackReasons"] and
          report["assetId"] == "grey-white-room-v1" and report["quality"] == "high" and
          report["showcaseProfile"] == "cinematic" and receipt["deterministicSeed"] == 2603 and
          receipt["cameraBookmarkId"] == "hero" and receipt["manifestContentSha256"] ==
          sha(ASSETS/"renderverse-samples.json") and report["actualRenderPath"] == "direct" and
          e["executionSucceeded"] and e["presented"] and e["succeeded"] and d["diffuseGIRequested"] and
          receipt["captureCarryingFrameSequence"] ==
          e["frameIdentity"]["frameSequence"] == d["diffuseGIFrameSequence"] == d["diffuseGIHistoryFrameSequence"] ==
          frame and d["diffuseGIHistoryCommitted"] and d["diffuseGICompleted"] and
          0 < d["diffuseGIHits"] <= d["diffuseGIRays"] and not d["diffuseGIInvalidSamples"],
          "Incomplete GI, scene or presentation identity")
    check(all(d["nativeValidation"+k] for k in ("Enabled","Available","ReadComplete")) and
          not any(d["nativeValidation"+k+"Count"] for k in ("Warning","Error","Corruption")),
          "Native diagnostics failed")
    check_local(d, frame, local)
    features = report["enabledFeatures"]
    check(("RoomLocalSpecularOcclusion" in features) == local and "LocalDiffuseIrradiance" not in features,
          "Wrong local irradiance role")
    mips = owners.unsigned(d["presentedSSRTrace"]["hiZMipCount"], "SSR mips", 1, 32) if screen else 0
    passes = Counter(owners.validate_gi_owners(e["features"], evidence, layers=layers, ssr_mips=mips))
    if layers:
        check(d["diffuseGIEnvironmentHistoryFrameSequence"] == frame and d["diffuseGIEnvironmentHistoryCommitted"]
              and d["diffuseGIEnvironmentHistorySampled"] and not d["pointLightTruncated"], "Invalid layer evidence")
    if not screen:
        check(not any(k.startswith("SSR") for k in passes) and "presentedSSRTrace" not in d,
              "Unexpected SSR fallback")
    if local:
        capture.compare.ssr_trace(d, features, passes, frame, screen)
    else:
        check(not screen and not layers and d["litReflectionRays"] > 0 and
              "IncidentLitSelectedLobeReflections" in features, "Missing incident-lit control")
    return dict(frame=frame, rays=d["diffuseGIRays"], hits=d["diffuseGIHits"],
                litReflectionRays=d["litReflectionRays"], passes=passes)


def bind(pins, path, expected=None):
    check(path.resolve(strict=True) == path and ROOT in path.parents and path.is_file(), "Redirected capture")
    h = sha(path)
    check((expected is None or h == expected.lower()) and pins.setdefault(path,h) == h, "Changed file "+str(path))


def scene(pins, key, api, tick, moving, *, control=False, realtime=False):
    root = TARGETS/"Captures"/key
    bind(pins,root/"study.json")
    doc = read(root/"study.json")
    r, = doc["results"]
    check(doc["runId"] == key and doc["backend"] == api and doc["captureTick"] == tick and
          doc["view"] == "hero" and doc["executableSha256"].lower() == pins[BIN/EXE] and
          doc.get("showcaseTour",False) is moving and (doc["width"],doc["height"]) == (2560,1440) and
          r["catalogSha256"].lower() == pins[ASSETS/"catalog.json"], "Incorrect sample invocation")
    for name, suffix in (("reportSha256",".json"), ("imageSha256",".ppm"), ("nativeSha256","-native.json")):
        bind(pins, root/(STEM+suffix), r[name])
    sample = read(root/(STEM+".json"))
    native = read(root/(STEM+"-native.json"))
    check(sample["pass"] and sample["backend"] == api and sample.get("showcaseTour",False) is moving and
          sample["validationRunId"] == r["runId"] == key+"-"+STEM and
          sample["visualContractReceipt"]["captureTick"] == tick and native["readComplete"] and
          not any(native[k] for k in ("warningCount","errorCount","corruptionCount")), "Invalid capture or backend")
    image = root/(STEM+".ppm")
    values = pixels(image)
    if realtime:
        check(sample["showcaseProfile"] == "realtime" and
              "LocalDiffuseIrradiance" in sample["enabledFeatures"] and
              "RoomLocalSpecularOcclusion" not in sample["enabledFeatures"] and
              not sample["renderDiagnostics"]["diffuseGIRequested"], "Realtime control changed")
        check_local(sample["renderDiagnostics"],sample["presentedFrameSequence"],True)
        flags = {}
    else:
        check(doc["roomExposureEV100"] == 1 and doc["roomGISeed"] == 2603, "Changed exposure or seed")
        flags = check_reflections(sample,r,local=not control,screen=not control)
    return dict(key=key, image=image.relative_to(ROOT).as_posix(), scores=scores(values), **flags), values


def layer(pins, name, backend, screen):
    root = TARGETS/"RoomLayers"/name
    bind(pins, root/"capture.json")
    doc = read(root/"capture.json")
    check(doc["backend"] == backend and doc["ssr"] is screen and
          doc["programSha256"].lower() == pins[BIN/EXE], "Unbound layered host")
    for path, key in (("beauty.ppm","imageSha256"), ("beauty.json","reportSha256"), ("inventory.json","inventorySha256")):
        bind(pins, root/path, doc[key])
    sample = read(root/"beauty.json")
    flags = check_reflections(sample,doc,local=True,screen=screen,layers=True)
    check(flags["frame"] == doc["frameSequence"] and sample["showcaseProfile"] == "cinematic" and
          sample["renderDiagnostics"]["diffuseGIHistorySampled"] == (doc["lights"] != "jump"), "Wrong history reset")
    return dict(**flags, image=(root/"beauty.ppm").relative_to(ROOT).as_posix(), scores=scores(pixels(root/"beauty.ppm")))


def drift(a, b):
    return float(np.abs((a.astype("f")-b.astype("f"))@capture.compare.LUMA).mean())


def finish(api, pins):
    candidate = HOME/TAGS[api]
    bind(pins,candidate/"result.json")
    pilot = read(candidate/"result.json")
    check(pilot["status"] == "measured" and pilot["backend"] == api and len(pilot["captures"]) == 9 and
          pilot["inputs"]["Assets/AuthoredLivingRoomCooked/catalog.json"] == pins[ASSETS/"catalog.json"],
          "Missing same-asset pilot")
    by_name = {r["name"]:r for r in pilot["captures"]}
    ray, _ = scene(pins,"room-ray-"+api,api,120,False,control=True)
    rt, _ = scene(pins,"room-fix-realtime-120-"+api,api,120,True,realtime=True)
    records = []
    for moving, tick in ((False,120),(True,120),(True,360)):
        name = ("move" if moving else "fixed")+f"-{tick}"
        key = "room-fix-"+("tour" if moving else "fixed")+f"-{tick}-{api}"
        current, rgb = scene(pins,key,api,tick,moving)
        def pilot_frame(suffix):
            row = by_name[name+"-"+suffix]
            path = candidate/row["name"]/"frame.ppm"
            bind(pins,path,row["files"]["frame.ppm"])
            bind(pins,path.parent/"sample.json",row["files"]["sample.json"])
            return row, path, pixels(path)
        before, old, original = pilot_frame("global-ordinary")
        chosen, test, trial = pilot_frame("local-wide" if moving else "local-ordinary")
        match = drift(rgb, trial)
        work = max(abs(current[k]-chosen[k])/chosen[k] for k in ("rays","hits"))
        check(match <= .1 and work <= .001 and before["controls"] == chosen["controls"],
              "Integrated result does not reproduce the same-camera pilot")
        if not moving:
            check(abs(current["scores"]["floor"]["mean"]-ray["scores"]["floor"]["mean"]) <
                  abs(before["scores"]["floor"]["mean"]-ray["scores"]["floor"]["mean"]) and
                  current["scores"]["floor"]["std"] > before["scores"]["floor"]["std"],
                  "Floor brightness or local variation did not recover")
        else:
            check(current["scores"]["ceiling"]["std"] < before["scores"]["ceiling"]["std"],
                  "Moving ceiling variation did not decrease")
        records.append(dict(tick=tick, moving=moving, before=old.relative_to(ROOT).as_posix(),
                            control=before["scores"], after=current, pilotDifference=match,
                            maxRelativeWorkDifference=work, change=drift(original,rgb)))
    return dict(views=records, lit=ray, realtime=rt)


def main(tag):
    check(ROOT == Path.cwd() and HOME.resolve() == HOME and re.fullmatch("[a-z][a-z0-9-]{0,36}", tag),
          "Expected a fresh local evidence directory")
    root = HOME/tag
    root.mkdir()
    doc = dict(schema="RVX.Room.Integrated.v1", status="invalid", backends={}, layers={},
               scope="Paired same-camera display verification. The incident-lit frame is a separate renderer control.")
    pins = {}
    try:
        for file in (BIN/EXE, ASSETS/"catalog.json", ASSETS/"renderverse-samples.json", OWNERS,
                     Path(__file__).resolve(), Path(capture.__file__).resolve(),
                     ROOT/"Samples/RenderVerseSamples/Scenes/AuthoredLivingRoomSample.cpp",
                     ROOT/"Source/Runtime/Render/Private/Features/DiffuseGIHistory.cpp",
                     ROOT/"Samples/RenderVerseSamples/Tools/CaptureRoomLayeredSSR.ps1",
                     ROOT/"Samples/RenderVerseSamples/Tools/CaptureRealScenes.ps1"):
            bind(pins, file)
        for api in TAGS:
            doc["backends"][api] = finish(api, pins)
        for name, api, screen in (("dx12","dx12",True), ("vulkan","vulkan",True), ("off","dx12",False)):
            doc["layers"][name] = layer(pins, "room-fix-layers-"+name, api, screen)
        check(all(sha(p) == v for p,v in pins.items()), "Evidence changed during inspection")
        doc.update(status="measured", pins={p.relative_to(ROOT).as_posix():h for p,h in pins.items()})
    except Exception as exc:
        doc["error"] = f"{type(exc).__name__}: {exc}"
        raise
    finally:
        write(root/"result.json", doc)
    print("Verified Room Cinematic, moving SSR, Realtime, fixed incident-lit and both layered modes")


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("tag")
    main(**vars(p.parse_args()))
