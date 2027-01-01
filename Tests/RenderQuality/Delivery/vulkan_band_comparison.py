"""Compare the seven intact pre-reset frames and the new full Vulkan Gorge endpoint."""
import argparse
import json
from pathlib import Path

import cinematic_uhd as uhd
import gallery_host_pair as pair
import matrix
from matrix import checked_bytes, digest, expect, parse, require, uint
import profile_stability as optical
import scene_transport as scene
import vulkan_segments as segments

LAB = scene.ROOT/"build/RVXBatch01"
GORGE = "rainfall-gorge"
KEYS = {(api,name) for api in scene.APIS for name in uhd.SCENES}
BOTH = KEYS-{("vulkan",GORGE)}


def replay(run, name, api, host, pins):
    folder = scene.CAPTURES/run
    stem = name+"-deferred"
    def read(suffix):
        return checked_bytes(folder/(stem+suffix),pins[stem+suffix])
    sample = parse(read(".json"))
    launch = parse(read("-launch.json"))
    report_id = run+"-"+stem
    expect(launch,exitCode=0,runId=report_id,executableSha256=host.upper(),readyTimeoutMs=1200000)
    uhd.check_extent(read(".log").decode("utf8",errors="replace"),api)
    scene.check_native(parse(read("-native.json")),api)
    frame = uint(sample,"presentedFrameSequence",minimum=120)
    expect(sample,sampleName=name,width=3840,height=2160,requestedBackend=api,backend=api,actualRenderPath="direct",
           quality="high",showcaseProfile="cinematic",submittedFrameSequence=frame,validationRunId=report_id,
           screenshotPath=str(folder/(stem+".ppm")),fallbackReasons=[],**{"pass":True})
    view = sample["visualContractReceipt"]
    expect(view,satisfied=True,captureTick=120,cameraBookmarkId="hero",captureCarryingFrameSequence=frame,
           fixedTimeNumerator=1,fixedTimeDenominator=60,observedPipeline="deferred")
    exe = view["renderExecutionReceipt"]
    diag = sample["renderDiagnostics"]
    active = run in optical.BAND_RUNS
    text = read(".log").decode("utf8",errors="replace")
    scene.check_log(text,api,banded=active)
    expect(diag,nativeValidationAvailable=True,nativeValidationReadComplete=True,nativeValidationErrorCount=0,
           nativeValidationWarningCount=0,nativeValidationCorruptionCount=0,completedPresentedFrameSequence=frame,
           diffuseGIFrameSequence=frame,diffuseGIRequested=True,diffuseGICompleted=True,
           diffuseGIHistorySampled=True,diffuseGIHistoryCommitted=True,diffuseGIInvalidSamples=0,diffuseGIFailureMask=0,
           sceneGISamples=4,sceneGIRequest="lit",materialUsedFallback=False)
    steps = scene.owners(exe,diag,frame,False,banded=active)
    uhd.presentation(exe,diag,frame,name,steps[2])
    work = optical.path_work(name,diag["sceneGI"],diag["diffuseGIRays"],diag["diffuseGIHits"],
                             diag["litReflectionRays"],4,optical.UHD,run=run)
    bands = optical.trace_bands(text,run,frame,work)
    limits = optical.lobe_bounds(text,run,frame,work)
    require(limits and (bands is not None)==active,"Missing or wrong high-sampling evidence")
    queue = segments.check_segments(text) if active else None
    image = read(".ppm")
    uhd.pixels(image)
    return dict(run=report_id,frame=frame,image=digest(image),work=work,bands=bands,queue=queue,controls={
        k:view[k] for k in ("manifestContentSha256","captureTick","cameraBookmarkId","deterministicSeed",
                            "fixedTimeNumerator","fixedTimeDenominator","requestedPipeline","quality")})


def seal(rows):
    keys = [(r["api"],r["scene"]) for r in rows]
    require(len(keys)==len(KEYS) and set(keys)==KEYS,"Missing or repeated endpoints")
    require({(v["api"],v["scene"]) for v in rows if "prior" in v}==BOTH,
            "A missing predecessor must not be replaced by a different run")
    for row in rows:
        new = row["current"]
        require(bool(new["bands"])==(row["api"]=="vulkan"),"Wrong dispatch layout")
        if "prior" in row:
            old = row["prior"]
            require(old["bands"] is None and old["run"]!=new["run"] and old["controls"]==new["controls"],
                    "Mismatched or reused predecessor")
            row["pixelsExact"] = old["image"]==new["image"]
            row["countsExact"] = old["work"]==new["work"]
        else:
            independent = row["independent"]
            require(len(independent)==2 and len({new["run"],*(v["run"] for v in independent)})==3,
                    "Duplicate standalone test")
            row["pixelsExact"] = all(v["imageSha256"]==new["image"] for v in independent)
            row["countsExact"] = all(v["work"]==new["work"] for v in independent)
    return all(r["pixelsExact"] and r["countsExact"] for r in rows)


def collect(ledger):
    current = pair.SEGMENTED
    label = pair.pair_label(current)
    source,proof = pair.document(ledger,label,"gallery_host_pair.py --prefix "+current)
    require(source==pair.inspect_d(ledger),"Unverified host or failure transition")
    old = parse(checked_bytes(LAB/"vk56c-original/before.json",pair.BANDS_BEFORE))
    recovery = parse(checked_bytes(LAB/"vk56d-recovery.json",
         scene.history.registered_hash(LAB/"vk56d-recovery.json",ledger,"vk56d-recovery")))
    expect(recovery,passed=True,imageExact=True,workExact=True,host=source["archives"][current]["hostSha256"])
    records = []
    for api in scene.APIS:
        baseline = pair.NEW+"-uhd-spp4-"+api
        revised = current+"-uhd-spp4-"+api
        study,_ = pair.document(ledger,revised,pair.capture_command(current,"uhd-spp4",api),
                                scene.CAPTURES/revised/"study.json")
        require([r["scene"] for r in study["results"]]==list(uhd.SCENES),"Incomplete 4-spp scene set")
        for item in study["results"]:
            name = item["scene"]
            stem = name+"-deferred"
            pins = {stem+tail:item[k+"Sha256"] for k,tail in (
                ("image",".ppm"),("report",".json"),("native","-native.json"),("log",".log"),("launch","-launch.json"))}
            new = replay(revised,name,api,source["archives"][current]["hostSha256"],pins)
            row = dict(api=api,scene=name,current=new)
            if (api,name) in BOTH:
                row["prior"] = replay(baseline,name,api,source["archives"][pair.NEW]["hostSha256"],old["runs"][baseline])
            else:
                row["independent"] = [dict(run=v["run"],imageSha256=v["imageSha256"],work=v["work"])
                                      for v in recovery["runs"] if v["scene"]==GORGE and v["tick"]==120]
                require({v["run"] for v in row["independent"]}=={"vk56d-gorge-repeat1","vk56d-gorge-repeat2"},
                        "Missing one of the independent incident rechecks")
            records.append(row)
    exact = seal(records)
    for name in (GORGE,pair.BISTRO):
        current_row, = [r for r in records if r["api"]=="vulkan" and r["scene"]==name]
        current_frame = current_row["current"]
        one,two = [s for s in recovery["runs"] if s["scene"]==name and s["tick"]==120]
        variants = [one,two]
        require({s["run"] for s in variants}=={k for k,(n,t) in segments.RUNS.items() if n==name and t==120},
                "Different full-resolution repeat identities")
        current_row["recoveryMatched"] = all(v["imageSha256"]==current_frame["image"] and
                                             v["work"]==current_frame["work"] for v in variants)
        exact = exact and current_row["recoveryMatched"]
    clock = segments.recovery.attempt(ledger,pair.SEGMENTED+"-uhd-spp4-vulkan")
    interval = segments.recovery.windows(clock["start"],clock["end"])
    require(not interval["events"],"Display reset during full four-scene high-work study")
    return dict(schema="RVX.VulkanBandComparison.v1",passed=exact,evidenceComplete=True,errors=[],captures=records,events=interval,
                hostTransitionSha256=proof,visualApproval=False,performanceQualification=False,
                scope="Seven prior 4-spp images, plus the two recovered Gorge reference frames. No old Vulkan "
                      "Gorge image exists. Pixel equality is exact RGB8 after grading, not an HDR measurement.")


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--output",type=Path,required=True)
    target = cli.parse_args().output
    try:
        result = collect(parse(checked_bytes(scene.ROOT/"feature_list.json")))
    except (OSError,KeyError,TypeError,ValueError,RuntimeError,IndexError,OverflowError) as exc:
        result = dict(evidenceComplete=False,passed=False,errors=[f"{type(exc).__name__}: {exc}"])
    matrix.write_output(target,result)
    print(result["errors"] or result["passed"])
    return 0 if result["passed"] else 1


if __name__=="__main__":
    raise SystemExit(main())
