"""Replay isolated Vulkan Gorge launches and their GPU and Windows completion evidence."""
import argparse
from datetime import datetime
from pathlib import Path
import subprocess

import cinematic_uhd as uhd
import gallery_host_pair as pair
import matrix
from matrix import checked_bytes, digest, expect, parse, require, uint
import profile_stability as optical
import scene_transport as scene

LAB = scene.ROOT/"build/RVXBatch01"
MODE = "gallery56c"
NAME = "rainfall-gorge"
STEM = NAME+"-deferred"
FAILED = "gallery56b-uhd-spp4-vulkan"
RUNS = {"vk56c-gorge-short":8, "vk56c-gorge-repeat1":120, "vk56c-gorge-repeat2":120}
HOST = scene.EXE.relative_to(scene.BUILD).as_posix()


def windows(start,end):
    """Scope event collection to the actual launches. No dump or user session metadata."""
    first,last = (datetime.fromisoformat(k) for k in (start,end))
    require(first.tzinfo and last.tzinfo and first<last,"Invalid UTC window")
    code = r"""
$ErrorActionPreference='Stop'
$start=[DateTimeOffset]::Parse($args[0]).LocalDateTime
$end=[DateTimeOffset]::Parse($args[1]).LocalDateTime
# Query the log itself first. A disabled or unreadable log is not a clean interval.
$info=Get-WinEvent -ListLog System
if (!$info.IsEnabled -or (Get-WinEvent -LogName System -Oldest -MaxEvents 1).TimeCreated -gt $start) {throw 'Missing System log coverage'}
$rows=@()
try {
  $rows=@(Get-WinEvent -FilterHashtable @{LogName='System';StartTime=$start;EndTime=$end;Id=4101,153} |
    Where-Object {($_.Id -eq 4101 -and $_.ProviderName -eq 'Display') -or
                 ($_.Id -eq 153 -and $_.ProviderName -eq 'nvlddmkm')} |
    ForEach-Object {[ordered]@{time=$_.TimeCreated.ToUniversalTime().ToString('o');provider=$_.ProviderName;id=$_.Id;record=$_.RecordId}})
} catch {
  if ($_.FullyQualifiedErrorId -notlike 'NoMatchingEventsFound*') {throw}
}
ConvertTo-Json -InputObject $rows -Compress
"""
    # The time arguments have already been parsed as timezone-aware instants.
    command = "$args=@('"+first.isoformat()+"','"+last.isoformat()+"')\n"+code
    proc = subprocess.run(["pwsh","-NoProfile","-Command",command],capture_output=True,
                          creationflags=subprocess.CREATE_NO_WINDOW,timeout=60)
    require(proc.returncode==0,"Cannot verify System display events: "+proc.stderr.decode(errors="replace")[-320:])
    found = parse(proc.stdout)
    require(type(found) is list,"Malformed event log")
    return dict(start=start,end=end,events=found)


def attempt(ledger, key):
    task,proof = pair.rows(ledger,key)
    record = parse(checked_bytes(LAB/(key+".json")))
    expect(record,command=task["command"],exitCode=proof["exitCode"],end=proof["recordedAt"])
    return record


def capture(ledger,key,tick,host,files,name=NAME):
    require(name==optical.RECOVERY_SCENES.get(key),"Wrong isolated scene or generation")
    visible,opaque = {pair.GORGE:(424,424),pair.BISTRO:(2421,2113)}[name]
    stem = name+"-deferred"
    root = scene.CAPTURES/key
    run = key+"-"+stem
    command = ("& ./Samples/RenderVerseSamples/Tools/CaptureRealScenes.ps1 -RunId "+key+
               " -BuildDir build/win_x64_release -Preset win_x64_release -Configuration Release -Backend vulkan "
               f"-Scenes {name} -ShowcaseProfile cinematic -Pipelines deferred -RenderPath direct -View hero "
               f"-CaptureTick {tick} -Width 3840 -Height 2160 -BorderlessWindow -SceneGI lit -ReadyTimeoutMs 1200000 "
               "-SceneGISamples 4")
    study,pin = pair.document(ledger,key,command,root/"study.json")
    attempt_info = attempt(ledger,key)
    expect(attempt_info,sha256=pin)
    expect(study,**matrix.COMMON,runId=key,shortDiagnostic=tick==8,backend="vulkan",showcaseProfile="cinematic",
           width=3840,height=2160,captureTick=tick,probe="none",sceneGI="lit",sceneGISamples=4,
           executableSha256=host.upper(),visualApproval=False)
    item, = study["results"]
    expect(item,scene=name,pipeline="deferred",runId=run,sceneGIRequest="lit",sceneGISamples=4,
           screenSpaceReflections=False,diffuseGIFeatureId=13)
    def read(suffix,field):
        return checked_bytes(root/(stem+suffix),item[field+"Sha256"])
    sample = parse(read(".json","report"))
    native = parse(read("-native.json","native"))
    launch = parse(read("-launch.json","launch"))
    text = read(".log","log").decode("utf8",errors="replace")
    picture = read(".ppm","image")
    uhd.pixels(picture)
    scene.check_native(native,"vulkan")
    scene.check_log(text,"vulkan",banded=True)
    uhd.check_extent(text,"vulkan")
    require(not any(t in text for t in ("VK_ERROR_DEVICE_LOST","vkFreeCommandBuffers()","watchdog expired",
                "[critical]","[error]","Scene GI visibility truncated","GI GPU validation")), "Failed transport or drain")
    paths = scene.BUILD/"Tests/Fixtures/Gfx25CandidateShaders/Vulkan"
    expect(study,cookedShaderRoot=str(paths))
    require(study["shaderFixtureSha256"].lower()==files["Tests/Fixtures/Gfx25CandidateShaders/Vulkan.sha256"],
            "Unexpected Vulkan publication")
    expect(launch,runId=run,executableSha256=host.upper(),readyTimeoutMs=1200000,exitCode=0,
           arguments=["--sample",name,"--backend","vulkan","--cooked-shader-root",str(paths),"--pipeline","deferred",
                      "--render-path","direct","--quality","high","--view","hero","--smoke","--frames",str(tick),
                      "--capture-tick",str(tick),"--fixed-delta","0.0166666666666667","--wait-ready",
                      "--ready-timeout-ms",1200000,"--ready-max-frames","2400","--width","3840","--height","2160",
                      "--screenshot",str(root/(stem+".ppm")),"--report",str(root/(stem+".json")),"--diagnostics",
                      "--validation","--showcase-profile","cinematic","--scene-gi","lit","--scene-gi-samples","4",
                      "--borderless-window"])
    frame = uint(sample,"presentedFrameSequence",minimum=tick)
    expect(item,presentedFrameSequence=frame)
    expect(sample,validationRunId=run,backend="vulkan",sampleName=name,quality="high",actualRenderPath="direct",
           showcaseProfile="cinematic",fallbackReasons=[],width=3840,height=2160,submittedFrameSequence=frame,
           screenshotPath=str(root/(stem+".ppm")),**{"pass":True})
    expect(sample["readiness"],ready=True,waitRequested=True,timeoutMs=1200000,minimumFrames=tick,maximumFrames=2400)
    expect(sample["runtimeComposition"],cookedShaderProvider=True,qualifiedCookedShaderProvider=True,
           cookedShaderRoot=str(paths),sourceShaderFallbackEnabled=False,runtimeOnlyComposition=True)
    view = sample["visualContractReceipt"]
    expect(view,cameraBookmarkId="hero",satisfied=True,captureTick=tick,captureCarryingFrameSequence=frame)
    execution = view["renderExecutionReceipt"]
    d = sample["renderDiagnostics"]
    expect(d,diffuseGIRequested=True,diffuseGICompleted=True,diffuseGIFrameSequence=frame,diffuseGIHistoryCommitted=True,
           diffuseGIInvalidSamples=0,diffuseGIFailureMask=0,sceneGIRequest="lit",sceneGISamples=4,sceneGI=item["sceneGI"],
           visibleObjectCount=visible,opaqueExecutedDrawCount=opaque,nativeValidationReadComplete=True,
           nativeValidationErrorCount=0,nativeValidationWarningCount=0,nativeValidationCorruptionCount=0)
    work = optical.path_work(name,d["sceneGI"],d["diffuseGIRays"],d["diffuseGIHits"],d["litReflectionRays"],4,
                             optical.UHD,run=key)
    passes = scene.owners(execution,d,frame,False,banded=True)
    if name==pair.GORGE:
        require("RiverSurface" in passes[6] and "ObjectVelocityPass" in passes[4],"Missing Gorge scene work")
    else:
        require(d["diffuseGIHistorySampled"] is True and d["nativeValidationAvailable"] is True,
                "Missing Bistro history or native validation")
    bands, = [optical.BAND_LOG.fullmatch(row) for row in text.splitlines() if scene.BAND_TAG in row]
    require(bands is not None,"Malformed band proof")
    coverage = dict(zip(optical.BAND_FIELDS,map(int,bands.groups()),strict=True))
    optical.check_bands(coverage,frame,work)
    lobe, = [optical.LOBE_LOG.fullmatch(row) for row in text.splitlines()
             if optical.LOBE_TAG+" frame="+str(frame)+" " in row]
    require(lobe is not None,"Missing terminal lobe proof")
    terminal = dict(zip(optical.LOBE_FIELDS,map(int,lobe.groups()),strict=True))
    optical.check_observation(terminal,frame)
    optical.check_terminal(terminal,frame,work)
    return dict(run=key,tick=tick,frame=frame,bands=coverage,work=work,terminal=terminal,studySha256=pin,
                imageSha256=digest(picture),reportSha256=item["reportSha256"],launchSha256=item["launchSha256"],
                elapsedMs=launch["processElapsedMs"],logSha256=item["logSha256"],nativeSha256=item["nativeSha256"],
                start=attempt_info["start"],end=attempt_info["end"],shutdownVerified=True)


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--output",type=Path,required=True)
    output = cli.parse_args().output
    ledger = parse(checked_bytes(scene.ROOT/"feature_list.json"))
    result = dict(schema="RVX.VulkanGorgeRecovery.v1",passed=False,evidenceComplete=False,errors=[],
                  performanceQualification=False,visualApproval=False)
    try:
        old = attempt(ledger,FAILED)
        incident = windows(old["start"],old["end"])
        require(any(row["id"]==4101 for row in incident["events"]),"Missing original driver recovery")
        result["incident"] = incident
        source = pair.inspect_banded(ledger)
        registered = pair.document(ledger,pair.pair_label(MODE),"gallery_host_pair.py --prefix "+MODE)[0]
        require(registered==source,"Changed camera host or device-loss predecessor")
        archive = source["archives"][MODE]
        files = parse(checked_bytes(LAB/(MODE+"-inputs/index.json"),archive["archiveSha256"]))["files"]
        runs = [capture(ledger,key,tick,archive["hostSha256"],files) for key,tick in RUNS.items()]
        matrix.validate_intervals([tuple(datetime.fromisoformat(row[k]) for k in ("start","end")) for row in runs])
        post = windows(min(run["start"] for run in runs),max(run["end"] for run in runs))
        a,b = runs[-2:]
        result.update(runs=runs,after=post,host=archive["hostSha256"],imageExact=a["imageSha256"]==b["imageSha256"],
                      workExact=a["work"]==b["work"],evidenceComplete=True)
        result["passed"] = result["imageExact"] and result["workExact"] and not post["events"]
    except (ValueError,KeyError,TypeError,OSError,IndexError,RuntimeError,subprocess.SubprocessError) as err:
        result["errors"].append(str(err))
    matrix.write_output(output,result)
    print(result["errors"] or ["full-camera repeatability",result["passed"]])
    return 0 if result["passed"] else 1


if __name__=="__main__":
    raise SystemExit(main())
