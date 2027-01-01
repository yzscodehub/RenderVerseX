"""Pinned Release captures. Each tick is a complete deterministic replay, never a reset single frame."""
import argparse
from collections import Counter
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import time

import numpy as np

import cook
import host

HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(HERE.parent), str(cook.GI), str(cook.GI/"Reflections/RoomFinish")]
from run import HOME, ROOT, TREE, STOCK, PACKAGE, SEEDS, assets, destination, digest, read, require, verify, write_json
import study_finish as finish

SCHEMA = "RVX.PathReference.HybridSeries.v1"
CAMERA = struct.Struct("<QQ16f16f4f4I")
SCENE = "authored-living-room"
REQUIRED = ["RayTracedDiffuseGI", "DiffuseGIReplacement", "SSRProbeIBLResolve",
            "RoomRetraceClear", "RoomRetrace", "RoomRetraceReadback"]
SUITES = {"fixed": (("fixed", 120),), "walk": (("move",118), ("move",119), ("move",120), ("hold",120)),
          "probe": (("move",118), ("hold",120)), "turn": (("move",360), ("hold",360))}


def camera(folder, frame, tick, seed, pose, log):
    rows = list(CAMERA.iter_unpack((folder/"camera.bin").read_bytes()))
    idx, = [i for i,r in enumerate(rows) if r[0] == frame]
    series = rows[idx+1-tick:idx+1]
    require(len(series) == tick and [(r[0],r[1]) for r in series] ==
            [(frame-tick+1+t,t) for t in range(tick)], "Missing replay interval")
    for r in series:
        vp, inv = (np.asarray(r[i:i+16]).reshape(4,4).T for i in (2,18))
        require(np.isfinite(r[2:38]).all() and np.max(np.abs(vp @ inv - np.eye(4))) < .0005 and
                r[37:] == (1000,2560,1440,4,(r[1] ^ (seed * 0x9e3779b9)) & 0xffffffff), "Camera projection or seed drift")
    positions = np.asarray([r[34:37] for r in series])
    travel = float(np.linalg.norm(positions[-1] - positions[0]))
    stamps = [json.loads(s) for s in re.findall(r"RVX_HYBRID_CAMERA (\{[^\r\n]*\})",log)]
    if pose == "fixed":
        require(not stamps and travel < 1.e-6 and np.max(np.abs(positions-assets()[0]["position"])) < 1.e-5,
                "Unexpected static camera")
    else:
        require([s["tick"] for s in stamps] == [1,tick] and all(
                s["mode"] == pose and s["declaredTick"] == (120 if tick <= 120 else 360) and
                s["evaluatedTick"] == (tick if pose == "hold" else s["tick"]) and
                np.max(np.abs(positions[s["tick"]-1] - s["position"])) < 1.e-5 for s in stamps),
                "Unverified applied tour pose")
        require(travel > .0001 if pose == "move" else np.ptp(positions,axis=0).max() < 1.e-6,
                "Motion/hold trajectory mismatch")
    return dict(eye=positions[-1].tolist(), travel=travel, vp=list(series[-1][2:18]),
                inverse=list(series[-1][18:34]), stamps=stamps)


def launch(root, app, backend, pose, tick, seed, arm, commit):
    name = f"{pose}-{tick}-{seed}-{arm}"
    folder = root/name
    folder.mkdir()
    end = str(120 if tick <= 120 else 360)
    cmd = [str(app/host.EXE),"--sample",SCENE,"--backend",backend,"--cooked-shader-root",str(app/"Shaders"),
           "--pipeline","deferred","--render-path","direct","--quality","high","--view","hero",
           "--smoke","--borderless-window","--frames",end,"--capture-tick",end,
           "--fixed-delta","0.0166666666666667","--wait-ready","--ready-timeout-ms","240000",
           "--ready-max-frames","2400","--width","2560","--height","1440",
           "--screenshot",str(folder/"frame.ppm"),"--report",str(folder/"sample.json"),
           "--diagnostics","--validation","--showcase-profile","cinematic","--room-gi","--room-gi-ssr",
           "--room-gi-seed",str(seed),"--room-exposure-ev100","1","--exposure-qualification-probe"]
    settings = dict(RVX_ROOM_RETRACE="copy",RVX_VALIDATION_PRESET="win_x64_release",
                    RVX_VALIDATION_RUN_ID=root.name+"-"+name,RVX_VALIDATION_SOURCE_COMMIT=commit)
    if pose != "fixed":
        cmd.append("--showcase-tour")
        settings["RVX_HYBRID_END"] = str(tick)
    if pose == "hold":
        settings["RVX_HYBRID_HOLD"] = str(tick)
    env = {k:v for k,v in os.environ.items() if not k.upper().startswith(("RVX_","GTEST_"))}
    write_json(folder/"command.json",dict(args=cmd,settings=settings))
    start = time.monotonic()
    print("Capturing",name,flush=True)
    with (folder/"host.log").open("xb") as out:
        subprocess.run(cmd,cwd=folder,stdout=out,stderr=subprocess.STDOUT,env={**env,**settings},
                       creationflags=subprocess.CREATE_NO_WINDOW,timeout=420,check=True)
    log = (folder/"host.log").read_text(encoding="utf8",errors="replace")
    require(re.findall(r"Selected GPU: ([^\r\n]+)",log) == [finish.compare.TARGET] and
            not re.search(r"\[(?:error|critical)\]",log,re.I), "Not a clean hardware capture")
    s = read(folder/"sample.json")
    d, v = s["renderDiagnostics"],s["visualContractReceipt"]
    e = v["renderExecutionReceipt"]
    frame = s["presentedFrameSequence"]
    require(s["pass"] and s["sampleName"] == SCENE and s["showcaseProfile"] == "cinematic" and
            s["backend"] == s["requestedBackend"] == backend and s.get("showcaseTour",False) == (pose!="fixed") and
            s["quality"] == "high" and s["actualRenderPath"] == "direct" and not s["fallbackReasons"] and
            s["validationRunId"] == settings["RVX_VALIDATION_RUN_ID"] and s["assetLoaded"] and
            Path(s["assetRoot"]) == app/"Assets/AuthoredLivingRoomCooked" and
            Path(s["runtimeComposition"]["cookedShaderRoot"]) == app/"Shaders" and
            not s["runtimeComposition"]["sourceShaderFallbackEnabled"] and v["satisfied"] and
            v["manifestContentSha256"] == digest(PACKAGE/"renderverse-samples.json") and
            v["cameraBookmarkId"] == "hero" and v["deterministicSeed"] == seed and v["captureTick"] == tick and
            frame == v["captureCarryingFrameSequence"] == e["frameIdentity"]["frameSequence"] and
            e["presented"] and e["executionSucceeded"] and len(s["assets"]) == 2 and
            all(a["verified"] for a in s["assets"]), "Unbound capture")
    require(all(d["nativeValidation"+k] for k in ("Available","Enabled","ReadComplete")) and
            not any(d["nativeValidation"+k+"Count"] for k in ("Warning","Error","Corruption")) and
            d["diffuseGIFrameSequence"] == d["diffuseGIHistoryFrameSequence"] == frame and
            d["diffuseGICompleted"] and d["diffuseGIHistorySampled"] and d["diffuseGIHistoryCommitted"] and
            0 < d["diffuseGIHits"] <= d["diffuseGIRays"] and not d["diffuseGIInvalidSamples"] and
            not d["renderSceneLightCount"] and not d["renderSceneValueLightCount"], "Native or transport mismatch")
    finish.check_local(d,frame,True)
    pp = d["postProcessActualExecution"]
    require(pp["mainView"] and pp["presentedFrameAligned"] and pp["targetEV100"] == pp["adaptedEV100"] == 1 and
            pp["frameFeatureSequence"] == pp["receiptFrameSequence"] == pp["lastPresentedFrameSequence"] == frame,
            "Exposure mismatch")
    passes = [p for f in e["features"] for p in f["graphPassNames"]]
    require(all(f["selected"] and not f["fallbackUsed"] and f["executedGraphPassCount"] ==
                f["graphPassCount"] == len(f["graphPassNames"]) for f in e["features"]) and
            [p for p in passes if p in REQUIRED] == REQUIRED and passes.count("DiffuseGITemporalResolve") == 1 and
            finish.compare.ssr_trace(d,s["enabledFeatures"],Counter(passes),frame,True)["hiZMipCount"] == 12,
            "Wrong render graph or incomplete primary pass")
    finish.pixels(folder/"frame.ppm")
    controls = dict(**finish.compare.exposure(pp),camera=camera(folder,frame,tick,seed,pose,log),
                    primaryRays=d["diffuseGIRays"],primaryHits=d["diffuseGIHits"])
    with (folder/"retrace.bin").open("rb") as f:
        hdr = struct.unpack("<3Q64I",f.read(280))
    require(hdr[0] == frame and min(hdr[:3]) > 0 and hdr[3] == 2560*1440 and hdr[4] == 0 and
            hdr[6] == 640*360 and hdr[19] == 0x48594230 + cook.MODES[arm] and not any(hdr[7:11]),
            "Wrong secondary dispatch or invalid samples")
    print(name,round(time.monotonic()-start,2),"s",list(hdr[11:19]),flush=True)
    return dict(name=name,pose=pose,tick=tick,seed=seed,arm=arm,frame=frame,controls=controls,
                counts=list(hdr[3:20]),files=finish.inventory(folder))


def run(tag, backend, build, shaders, suite):
    root = destination(tag)
    require(all(re.fullmatch("[a-z][a-z0-9-]{0,36}",s) for s in (build,shaders)), "Bad host or shader tag")
    hp, cp = HOME/build/"result.json", HOME/shaders/"result.json"
    binary, recipe = read(hp), read(cp)
    _,pins = assets()
    exe = HOME/build/host.EXE
    require(binary["schema"] == host.SCHEMA and binary["stock"] == digest(STOCK) and
            Path(binary["image"]) == exe and binary["imageSHA256"] == digest(exe) and
            recipe["schema"] == cook.SCHEMA and recipe["backend"] == backend and recipe["passed"] and
            recipe["originalSources"] == cook.inventory(cook.SOURCE) and set(recipe["arms"]) == set(cook.MODES),
            "Stale or unrelated private pair")
    for table in (binary["sources"],recipe["pins"]):
        for p,h in table.items():
            require(pins.setdefault(ROOT/p,h)==h,"Inconsistent dependencies")
    for p in (hp,cp,exe,STOCK,*STOCK.parent.glob("*.dll"),Path(__file__).resolve(),
              Path(finish.__file__),Path(finish.compare.__file__),Path(finish.room.__file__),HERE.parent/"run.py"):
        require(pins.setdefault(p,digest(p))==digest(p),"Input changed")
    verify(pins)
    commit = subprocess.check_output(["git","rev-parse","HEAD"],text=True,creationflags=subprocess.CREATE_NO_WINDOW).strip()
    root.mkdir()
    app = root/"app"
    report = dict(schema=SCHEMA,passed=False,backend=backend,suite=suite,host=build,shaders=shaders,commit=commit,
                  pins={str(p):h for p,h in pins.items()},runs=[])
    try:
        files = finish.room.stage(app,HOME/shaders/"ssr/Shaders")
        require(files[host.EXE] == binary["stock"] and all(files["Assets/AuthoredLivingRoomCooked/"+
                p.relative_to(PACKAGE).as_posix()] == h for p,h in pins.items() if p.is_relative_to(PACKAGE)),
                "Staged scene changed")
        shutil.copyfile(exe,app/host.EXE)
        files[host.EXE] = digest(exe)
        key = recipe["extra"]
        dest = app/"Shaders"/key
        require(dest.resolve(strict=True) == dest and dest.is_relative_to(app/"Shaders") and dest.stat().st_nlink == 1,
                "Unsafe private stage")
        for pose,tick in SUITES[suite]:
            for seed in (SEEDS[:1] if suite in ("probe","turn") else SEEDS):
                base = None
                for arm in (("hybrid",) if suite == "probe" else
                            tuple(cook.MODES)[::1 if seed == SEEDS[0] else -1]):
                    row = recipe["arms"][arm]
                    pack = HOME/shaders/arm/"Shaders"
                    require(cook.inventory(pack) == row["shaders"], "Changed package")
                    shutil.copyfile(pack/key,dest)
                    files["Shaders/"+key] = row["shaders"][key]
                    require(finish.inventory(app) == files and cook.inventory(app/"Shaders") == row["shaders"],
                            "Private stage drift")
                    run = launch(root,app,backend,pose,tick,seed,arm,commit)
                    base = base or run["controls"]
                    require(run["controls"] == base and finish.inventory(app)==files, "Non-paired primary inputs")
                    report["runs"].append(run)
        verify(pins)
        require(all(finish.inventory(root/r["name"]) == r["files"] for r in report["runs"]), "Evidence changed")
        report["passed"] = True
    finally:
        write_json(root/"result.json",report)


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("tag")
    cli.add_argument("--backend",choices=("dx12","vulkan"),required=True)
    cli.add_argument("--build",required=True)
    cli.add_argument("--shaders",required=True)
    cli.add_argument("--suite",choices=SUITES,required=True)
    run(**vars(cli.parse_args()))
