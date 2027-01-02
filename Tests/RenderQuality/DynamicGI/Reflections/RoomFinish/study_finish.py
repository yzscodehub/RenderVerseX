"""Paired Cinematic beauty captures with unchanged authored lighting and camera."""
import argparse
from collections import Counter
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

import numpy as np

HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(HERE.parent), str(HERE.parents[1])]
import compare
import room
from room import ROOT, TREE, BIN, HEADER, check, sha, write

HOME = ROOT/"build/G3"
EXE = "RenderVerseSamplesCooked.exe"
SCENE = "authored-living-room"
ROIS = dict(floor=(680,1150,1080,1360), hearth=(790,1042,875,1047), mirror=(816,437,942,672),
            ceiling=(1024,22,1690,158), sofa=(2016,942,2344,1090), window=(1192,502,1328,835))


def read(p):
    return json.loads(p.read_bytes())


def pixels(path):
    raw = path.read_bytes()
    check(raw.startswith(HEADER) and len(raw) == len(HEADER)+2560*1440*3, "Invalid 2K readback")
    return np.frombuffer(raw, np.uint8, offset=len(HEADER)).reshape(1440,2560,3)


def scores(data):
    result = {}
    for name,(x,y,r,b) in ROIS.items():
        rgb = data[y:b,x:r]
        lum = rgb.astype(np.float32) @ compare.LUMA
        result[name] = dict(mean=float(lum.mean()), median=float(np.median(lum)), std=float(lum.std()),
                            p05=float(np.percentile(lum,5)), p95=float(np.percentile(lum,95)),
                            rgb=rgb.mean(axis=(0,1)).tolist(), white=int(np.all(rgb>=250,axis=2).sum()))
    return result


def check_local(d, frame, local):
    volume = d.get("localIrradiance", {})
    if local:
        check(volume.get("requested") is True and volume.get("inputsReady") is True and
              volume["executedFrame"] == volume["presentedFrame"] == frame > 0, "No presented local volume")
    else:
        check(not volume.get("requested") and not volume.get("inputsReady") and
              not volume.get("executedFrame") and not volume.get("presentedFrame"), "Unexpected local contribution")


def launch(root, app, backend, tick, moving, local, wide, seed=2603, label="", *, production=False, retrace=None):
    if retrace is not None:
        check(production and retrace in ("copy","trace") and local and wide and seed == 2603 and
              ((not moving and tick==120 and label=="-"+retrace) or
               (moving and tick in (120,360) and label=="-tour-"+retrace)),
              "Retrace requires the named local 2K optical control")
    arm = ("local" if local else "global")+("-wide" if wide else "-ordinary")
    name = f"{'move' if moving else 'fixed'}-{tick}-{arm}"+label
    folder = root/name
    folder.mkdir()
    command = [str(app/EXE),"--sample",SCENE,"--backend",backend,"--cooked-shader-root",str(app/"Shaders"),
               "--pipeline","deferred","--render-path","direct","--quality","high","--view","hero",
               "--smoke","--borderless-window","--frames",str(tick),"--capture-tick",str(tick),
               "--fixed-delta","0.0166666666666667","--wait-ready","--ready-timeout-ms","240000",
               "--ready-max-frames","2400","--width","2560","--height","1440",
               "--screenshot",str(folder/"frame.ppm"),"--report",str(folder/"sample.json"),
               "--diagnostics","--validation","--showcase-profile","cinematic","--room-gi",
               "--room-gi-ssr","--room-gi-seed",str(seed),"--room-exposure-ev100","1","--exposure-qualification-probe"]
    if moving:
        command.append("--showcase-tour")
    settings = dict(RVX_VALIDATION_PRESET="win_x64_release",RVX_VALIDATION_RUN_ID=root.name+"-"+name,
                    RVX_VALIDATION_SOURCE_COMMIT=subprocess.check_output(["git","rev-parse","HEAD"],text=True,
                    creationflags=subprocess.CREATE_NO_WINDOW).strip())
    if not production:
        settings.update(RVX_ROOM_SPECULAR="local" if local else "global", RVX_ROOM_TAA_PRECISION="wide" if wide else "ordinary")
    if retrace is not None:
        settings["RVX_ROOM_RETRACE"] = retrace
    env = {k:v for k,v in os.environ.items() if not k.upper().startswith(("RVX_", "GTEST_"))}
    write(folder/"command.json",dict(args=command, settings=settings))
    print("Capturing",name,flush=True)
    with (folder/"host.log").open("xb") as out:
        subprocess.run(command,cwd=folder,stdout=out,stderr=subprocess.STDOUT,env={**env,**settings},
                       creationflags=subprocess.CREATE_NO_WINDOW,timeout=360,check=True)
    log = (folder/"host.log").read_text(encoding="utf8",errors="replace")
    check(re.findall(r"Selected GPU: ([^\r\n]+)",log) == [compare.TARGET] and
          not re.search(r"\[(?:error|critical)\]",log,re.I), "Not a clean hardware capture")
    s = read(folder/"sample.json")
    d,v = s["renderDiagnostics"],s["visualContractReceipt"]
    e = v["renderExecutionReceipt"]
    frame = s["presentedFrameSequence"]
    assets = app/"Assets/AuthoredLivingRoomCooked"
    check(s["pass"] and s["sampleName"] == SCENE and s["showcaseProfile"] == "cinematic" and
          s["backend"] == s["requestedBackend"] == backend and s.get("showcaseTour",False) is moving and
          s["quality"] == "high" and s["actualRenderPath"] == "direct" and not s["fallbackReasons"] and
          s["validationRunId"] == settings["RVX_VALIDATION_RUN_ID"] and s["assetLoaded"] and
          Path(s["assetRoot"]) == assets and Path(s["runtimeComposition"]["cookedShaderRoot"]) == app/"Shaders" and
          not s["runtimeComposition"]["sourceShaderFallbackEnabled"] and v["satisfied"] and
          v["manifestContentSha256"] == sha(assets/"renderverse-samples.json") and
          v["cameraBookmarkId"] == "hero" and v["deterministicSeed"] == seed and v["captureTick"] == tick and
          frame == v["captureCarryingFrameSequence"] == e["frameIdentity"]["frameSequence"] and
          e["presented"] and e["executionSucceeded"], "Missing exact room capture")
    check(all(d["nativeValidation"+k] for k in ("Available","Enabled","ReadComplete")) and
          not any(d["nativeValidation"+k+"Count"] for k in ("Warning","Error","Corruption")) and
          d["diffuseGIFrameSequence"] == d["diffuseGIHistoryFrameSequence"] == frame and
          d["diffuseGICompleted"] and d["diffuseGIHistorySampled"] and d["diffuseGIHistoryCommitted"] and
          0 < .01*d["diffuseGIRays"] <= d["diffuseGIHits"] <= d["diffuseGIRays"] and not d["diffuseGIInvalidSamples"],
          "Missing native or GI evidence")
    check_local(d, frame, local)
    pp = d["postProcessActualExecution"]
    check(pp["mainView"] and pp["presentedFrameAligned"] and pp["targetEV100"] == pp["adaptedEV100"] == 1 and
          pp["frameFeatureSequence"] == pp["receiptFrameSequence"] == pp["lastPresentedFrameSequence"] == frame,
          "Wrong exposure frame")
    controls = dict(**compare.exposure(pp),camera=e["viewIdentity"],surface=v["captureSurfaceGeneration"],
                    manifest=v["manifestContentSha256"],asset=sha(assets/"catalog.json"))
    passes = Counter()
    for feature in e["features"]:
        check(feature["selected"] and not feature["fallbackUsed"] and
              feature["executedGraphPassCount"] == feature["graphPassCount"] == len(feature["graphPassNames"]),
              "Incomplete or fallback graph")
        passes.update(feature["graphPassNames"])
    check(compare.ssr_trace(d,s["enabledFeatures"],passes,frame,True)["hiZMipCount"] == 12 and
          all(passes[k] == 1 for k in ("RayTracedDiffuseGI","DiffuseGITemporalResolve","DiffuseGIReplacement")),
          "Wrong GI or reflection graph")
    metrics = scores(pixels(folder/"frame.ppm"))
    print(name,"floor, hearth, mirror",*(round(metrics[x]["mean"],2) for x in ("floor","hearth","mirror")),flush=True)
    return dict(name=name, backend=backend, tick=tick, seed=seed, local=local, wide=wide, moving=moving,
                controls=controls, frame=frame, volume=d.get("localIrradiance"), scores=metrics,
                rays=d["diffuseGIRays"], hits=d["diffuseGIHits"], files=inventory(folder))


def inventory(root):
    return {p.relative_to(root).as_posix():sha(p) for p in root.rglob("*") if p.is_file()}


def main(tag, backend, host):
    check(ROOT == Path.cwd() and HOME.resolve() == HOME and tag != host and
          all(re.fullmatch("[a-z][a-z0-9-]{0,35}", s) for s in (tag,host)), "Invalid local inputs")
    root = HOME/tag
    root.mkdir()
    results = []
    doc = dict(schema="RVX.Room.LocalSpecular.v1", backend=backend,status="invalid",captures=results)
    try:
        record = read(HOME/host/"result.json")
        image = HOME/host/"RoomLight.exe"
        check(record["schema"] == "RVX.Room.LightHost.v1" and record["imageSHA256"] == sha(image)
              and record["stock"] == sha(BIN/EXE) and record["mapSHA256"] == sha(image.with_suffix(".map")) and
              all(sha(Path(k)) == v for k,v in record["sources"].items()) and
              all(sha(Path(obj[k])) == obj[k+"SHA256"] for obj in record["objects"].values()
                  for k in ("source","generated","object")), "Unbound program")
        app = root/"app"
        inputs = room.stage(app,TREE/"Tests/Fixtures/Gfx25CandidateShaders"/("DX12" if backend=="dx12" else "Vulkan"))
        shutil.copyfile(image,app/EXE)
        inputs[EXE] = record["imageSHA256"]
        doc.update(inputs=inputs, launch=sha(HOME/host/"result.json"),runner=sha(Path(__file__)))
        for tick, moving, local, wide in ((120,True,True,True),(120,False,True,False),(120,False,False,False),
                                          (120,True,False,True),(120,True,False,False),(120,True,True,False),
                                          (360,True,False,True),(360,True,True,True),(360,True,False,False)):
            row = launch(root,app,backend,tick,moving,local,wide)
            results.append(row)
            check(row["controls"] == results[0]["controls"],"Changed room, exposure or jitter")
        check(all(inventory(root/r["name"]) == r["files"] for r in results) and inventory(app) == inputs,
              "Changed camera data")
        doc["status"] = "measured"
    except Exception as error:
        doc["error"] = str(error)
        raise
    finally:
        write(root/"result.json",doc)


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("tag")
    p.add_argument("--backend",choices=("dx12","vulkan"),required=True)
    p.add_argument("--host",required=True)
    main(**vars(p.parse_args()))
