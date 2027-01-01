"""Measure standard Gorge pass timestamps on a dedicated Graphics-only diagnostic run."""
import argparse
import os
from pathlib import Path
import re
import subprocess

import bench_joint as bench
from bench_joint import BUDGET,HOME,ROOT,digest,gorge,inventory,live,read,require,retention,verify_pins,write


def main(tag,host,archive,view):
    require(__debug__ and Path.cwd().resolve()==ROOT and HOME.resolve(strict=True)==HOME and
            len({tag,host,archive})==3 and all(re.fullmatch(gorge.NAME_PATTERN,x) for x in (tag,host,archive)),
            "Independent local output required")
    root=HOME/tag
    commit=gorge.revision()
    report=dict(schema="RVX.Gorge.PackedPasses.v1",passed=False,view=view,proofs={},commit=commit,
                scope="Fixed bookmark. Dedicated Graphics timestamps without optical readbacks, presentation or FPS.")
    src,exe,shaders,pins,location=bench.setup(host,archive,"journal-route",commit,report)
    verify_pins(gorge.pinned_assets(view))
    pins[Path(__file__).resolve()]=digest(Path(__file__))
    root.mkdir()
    directory=root/"capture"
    directory.mkdir()
    try:
        settings=dict(RVX_VALIDATION_PRESET=gorge.PRESET,RVX_VALIDATION_SOURCE_COMMIT=commit,
                      RVX_VALIDATION_RUN_ID="n0-"+tag,RVX_LIVE_MODE="source",RVX_LIVE_ARCHIVE=str(location),
                      RVX_LIVE_REPORT=str(directory/"draws.csv"),RVX_LIVE_PAGE_BUDGET=str(BUDGET),
                      RVX_GORGE_PACK="1",RVX_GORGE_REUSE="retain")
        args=live.profile.arguments(directory,shaders,"passes",view)
        require("--no-validation" in args and "--showcase-gpu-pass-report" in args and
                not any(x in args for x in ("--screenshot","--benchmark-frame-series","--assessment-profile")),
                "Unexpected timing controls")
        write(directory/"launch.json",dict(args=args,settings=settings,executable=str(exe),image=digest(exe)))
        env={k:v for k,v in os.environ.items() if not k.upper().startswith(("RVX_","GTEST_"))}
        env["PATH"]=os.pathsep.join([str(live.RELEASE),str(live.TREE/"vcpkg_installed/x64-windows/bin"),env["PATH"]])
        with (directory/"stdout.log").open("xb") as log:
            subprocess.run(args,executable=str(exe),cwd=directory,stdout=log,stderr=subprocess.STDOUT,check=True,
                           env={**env,**settings},timeout=500,creationflags=subprocess.CREATE_NO_WINDOW)
        log=(directory/"stdout.log").read_text(encoding="utf8")
        require(re.findall(r"Selected GPU: ([^\r\n]+)",log)==[live.profile.ADAPTER] and
                "DX12 SwapChain created: 2560x1440" in log and not re.search(r"\[(?:critical|error)\]",log,re.I),
                "Dirty or non-DX12 diagnostic")
        s=read(directory/"sample.json")
        runtime,diag=s["runtimeComposition"],s["renderDiagnostics"]
        presented=s["presentedFrameSequence"]
        require(s["pass"] and s["sampleName"]==gorge.SCENE_ID and not s["fallbackReasons"] and
                s["backend"]==s["requestedBackend"]=="dx12" and s["showcaseProfile"]=="realtime" and
                s["actualRenderPath"]==s["requestedRenderPath"]=="direct" and s["quality"]=="high" and
                (s["width"],s["height"])==(2560,1440) and s["assetLoaded"] and s["assetId"]==gorge.ASSET_ID and
                s["validationRunId"]==settings["RVX_VALIDATION_RUN_ID"] and
                Path(s["catalogPath"])==gorge.CATALOG and Path(runtime["cookedShaderRoot"])==shaders and
                runtime["runtimeOnlyComposition"] and runtime["qualifiedCookedShaderProvider"] and
                runtime["cookedResourcePolicy"] and not runtime["sourceShaderFallbackEnabled"] and
                diag["renderPolicyExecutedTier"]=="Direct" and diag["diffuseGIRequested"] and
                diag["diffuseGICompleted"] and not diag["diffuseGIInvalidSamples"] and
                not diag.get("pointLightsEnabled") and not diag["litReflectionRays"] and
                0<diag["diffuseGIHits"]<=diag["diffuseGIRays"]<=2560*1440*32,
                "Changed scene, lighting or output path")
        raw=(directory/"gpu-passes.json").read_bytes()
        summary,sequences,draws=live.profile.check_passes(raw,commit,settings["RVX_VALIDATION_RUN_ID"],view,presented)
        journal=retention.checked_journal((directory/"packing.txt").read_text(encoding="ascii"))
        events={}
        for line in journal.splitlines():
            require(re.fullmatch(retention.MARKER+r"[0-9]+(?: [0-9]+){6}",line),"Broken publication record")
            seq,tick,token,origin,completed,size,hit=map(int,line[len(retention.MARKER):].split())
            require(seq not in events and hit in (0,1) and 0<size<=4*(64<<20) and
                    ((not hit and seq==origin and completed==token) or
                     (hit and origin in events and origin<seq and events[origin]==(completed,size,0) and completed<token)),
                    "Invalid geometry publication")
            events[seq]=(token,size,hit)
        frames,draw_rows=live.trace(live.numbers(directory/"frames.csv",live.FRAMES),
                                     live.numbers(directory/"draws.csv",live.DRAWS),read(directory/"live.json"),
                                     src,"source")
        require(len(sequences)==live.profile.passes.MEASURED==300 and presented==sequences[-1] and
                diag["diffuseGIFrameSequence"] in sequences and diag["diffuseGIHistoryCommitted"] and
                diag["diffuseGIHistorySampled"] and len(set(draws))==1,
                "Incomplete fixed-view work")
        gpu=read(directory/"gpu-passes.json")["frames"]
        for seq,f in zip(sequences,gpu,strict=True):
            require(seq in events and events[seq][0]==f["completionValue"]==frames[seq]["completion"] and
                    frames[seq]["qualified"]==1 and events[seq][2]==1,
                    "Unmatched queue, geometry or frame identity")
        costs={row["passName"]:row for row in summary["perFrameTotalsByName"]}
        require(all(costs[name]["executionsPerFrame"]==1 for name in
                    ("RayTracedDiffuseGI","DiffuseGIReplacement","DiffuseGITemporalResolve","RiverSurface","ShadowPass"))
                and "GorgePackStreams" not in costs and "GorgePackReadback" not in costs,
                "Unexpected cached pass graph")
        verify_pins(pins)
        require(gorge.revision()==commit,"Changed revision")
        report.update(passed=True,timing=summary,packingHits=len(sequences),files=inventory(directory),
                      gi={k:v for k,v in diag.items() if k.startswith("diffuseGI")},
                      sourceFrames=[sequences[0],sequences[-1]])
        print(view,"terminal",summary["terminal"],"trace",costs["RayTracedDiffuseGI"],flush=True)
    except Exception as exc:
        report["error"]=f"{type(exc).__name__}: {exc}"
        raise
    finally:
        write(root/"result.json",report)


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--host",required=True)
    parser.add_argument("--archive",required=True)
    parser.add_argument("--view",required=True,choices=("hero","forest"))
    main(**vars(parser.parse_args()))
