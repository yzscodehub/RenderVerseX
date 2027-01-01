"""Authenticated Vulkan queue completions and actual whole-image endpoints."""
import argparse
from collections import Counter
from datetime import datetime
from pathlib import Path
import re
import subprocess

import gallery_host_pair as pair
import matrix
from matrix import checked_bytes, digest, expect, parse, require, uint
import profile_stability as optical
import scene_transport as scene
import vulkan_recovery as recovery

LAB = scene.ROOT/"build/RVXBatch01"
MODE = pair.SEGMENTED
MARKER = "RVX_VK_SEGMENT_DONE"
RECORD = re.compile(r"\[\d{2}:\d{2}:\d{2}\] \[RHI\] \[info\] " + MARKER +
                    r" route=(single|array|plan) slot=(0|[1-9]\d{0,9}) buffers=([1-9]\d{0,9})")
RUNS = {f"vk56d-{tag}-{role}":(name,tick)
        for tag,name in (("gorge",pair.GORGE),("bistro",pair.BISTRO))
        for role,tick in (("short",8),("repeat1",120),("repeat2",120))}


def check_segments(text):
    """One record for every successful wait. A ring slot is not a frame ID."""
    rows = [RECORD.fullmatch(line) for line in text.splitlines() if MARKER in line]
    require(rows and len(rows)%8==0 and all(rows),"Missing, incomplete or malformed Vulkan queue segments")
    counts = Counter()
    for pos in range(0,len(rows),8):
        block = rows[pos:pos+8]
        require(len({(r[1],r[2]) for r in block})==1,"Mixed queue or frame slot within one band group")
        for r in block:
            require(int(r[2]) <= 0xffffffff and int(r[3]) <= 0xffffffff,"Invalid segment count")
            counts[r[1]] += 1
    return dict(completed=len(rows),groups=len(rows)//8,routes=dict(counts))


def recheck_window(ledger,host,files):
    key = optical.D_WINDOW_RUN
    root = scene.CAPTURES/key
    name = "authored-living-room"
    stem = name+"-deferred"
    cmd = ("& ./Samples/RenderVerseSamples/Tools/CaptureRealScenes.ps1 -RunId "+key+
           " -BuildDir build/win_x64_release -Preset win_x64_release -Configuration Release -Backend vulkan "
           "-Scenes authored-living-room -ShowcaseProfile cinematic -Pipelines deferred -RenderPath direct -View hero "
           "-CaptureTick 120 -Width 2560 -Height 1440 -BorderlessWindow -SceneGI lit -SceneGISamples 8 -CaptureWindow 3")
    study,pin = pair.document(ledger,key,cmd,root/"study.json")
    attempt = recovery.attempt(ledger,key)
    expect(attempt,sha256=pin)
    expect(study,**matrix.COMMON,runId=key,backend="vulkan",showcaseProfile="cinematic",width=2560,height=1440,
           sceneGI="lit",sceneGISamples=8,captureTick=120,executableSha256=host.upper(),visualApproval=False)
    require(study["shaderFixtureSha256"].lower()==files["Tests/Fixtures/Gfx25CandidateShaders/Vulkan.sha256"],
            "Wrong window shader publication")
    item, = study["results"]
    expect(item,scene=name,runId=key+"-"+stem,sceneGISamples=8)
    def read(suffix,token):
        return checked_bytes(root/(stem+suffix),item[token+"Sha256"])
    text = read(".log","log").decode("utf8",errors="replace")
    scene.check_log(text,"vulkan",banded=True)
    scene.check_native(parse(read("-native.json","native")),"vulkan")
    expect(parse(read("-launch.json","launch")),runId=key+"-"+stem,executableSha256=host.upper(),exitCode=0)
    sample = parse(read(".json","report"))
    expect(sample,sampleName=name,backend="vulkan",width=2560,height=1440,validationRunId=key+"-"+stem,**{"pass":True})
    frames = parse(read("-window.json","window"))["frames"]
    expect(sample,presentedFrameSequence=item["presentedFrameSequence"],submittedFrameSequence=item["presentedFrameSequence"])
    require([row["tick"] for row in frames]==[118,119,120],"Wrong history ticks")
    matches = [optical.BAND_LOG.fullmatch(row) for row in text.splitlines() if scene.BAND_TAG in row]
    require(len(matches)==3 and all(matches),"Missing history dispatch records")
    evidence = []
    for j,(r,match) in enumerate(zip(frames,matches,strict=True)):
        frame = uint(r,"frameSequence",minimum=1)
        expect(r,frameSequence=item["presentedFrameSequence"]+j-2,sceneGISamples=8,sceneGIRequest="lit",
               fallbackUsed=False,image=stem+("-frame-"+str(r["tick"]) if j<2 else "")+".ppm")
        d = r["diffuseGI"]
        expect(d,requested=True,completed=True,historySampled=True,historyCommitted=True,frameSequence=frame,
               historyFrameSequence=frame,failureMask=0,invalidSamples=0)
        work = optical.path_work(name,r["sceneGI"],d["rays"],d["hits"],d["reflectedRays"],8,optical.QHD,run=key)
        bands = dict(zip(optical.BAND_FIELDS,map(int,match.groups()),strict=True))
        optical.check_bands(bands,frame,work,extent=optical.QHD,spp=8)
        picture = checked_bytes(root/r["image"],r["imageSha256"])
        require(picture.startswith(b"P6\n2560 1440\n255\n") and len(picture)==len(b"P6\n2560 1440\n255\n")+2560*1440*3,
                "Wrong history pixels")
        evidence.append(dict(tick=r["tick"],bands=bands,work=work,imageSha256=digest(picture)))
    require(evidence[-1]["imageSha256"]==item["imageSha256"].lower(),"History endpoint mismatch")
    require(len({r["temporalEpoch"] for r in frames})==1,"History discontinuity")
    return dict(run=key,studySha256=pin,start=attempt["start"],end=attempt["end"],
                frames=evidence,queue=check_segments(text))


def collect(ledger):
    source = pair.inspect_d(ledger)
    saved,proof = pair.document(ledger,pair.pair_label(MODE),"gallery_host_pair.py --prefix "+MODE)
    require(source==saved,"Unbound Vulkan recovery host")
    archive = saved["archives"][MODE]
    files = parse(checked_bytes(LAB/(MODE+"-inputs/index.json"),archive["archiveSha256"]))["files"]
    host = archive["hostSha256"]
    runs = []
    for key,(name,tick) in RUNS.items():
        row = recovery.capture(ledger,key,tick,host,files,name)
        text = checked_bytes(scene.CAPTURES/key/(name+"-deferred.log"),row["logSha256"]).decode("utf8",errors="replace")
        queue = check_segments(text)
        require(queue["groups"]>=tick and queue["groups"]<=row["frame"]+2,"Implausible segment window")
        runs.append(dict(row,scene=name,queue=queue))
    history = recheck_window(ledger,host,files)
    intervals = [(datetime.fromisoformat(r["start"]),datetime.fromisoformat(r["end"])) for r in [*runs,history]]
    matrix.validate_intervals(intervals)
    check = recovery.windows(min(a for a,_ in intervals).isoformat(),max(b for _,b in intervals).isoformat())
    exact = {}
    for name in (pair.GORGE,pair.BISTRO):
        left,right = [r for r in runs if r["scene"]==name and r["tick"]==120]
        exact[name] = dict(image=left["imageSha256"]==right["imageSha256"],counts=left["work"]==right["work"])
    images = all(r["image"] for r in exact.values())
    counts = all(r["counts"] for r in exact.values())
    return dict(schema="RVX.VulkanQueueRecovery.v1",passed=images and counts and not check["events"],
                host=host,runs=runs,history=history,hostPairSha256=proof,after=check,evidenceComplete=True,errors=[],
                repeat=exact,imageExact=images,workExact=counts,performanceQualification=False,visualApproval=False)


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--output",required=True,type=Path)
    out = cli.parse_args().output
    try:
        result = collect(parse(checked_bytes(scene.ROOT/"feature_list.json")))
    except (ValueError,OSError,KeyError,IndexError,TypeError,RuntimeError,OverflowError,subprocess.SubprocessError) as err:
        result = dict(evidenceComplete=False,passed=False,errors=[f"{type(err).__name__}: {err}"])
    matrix.write_output(out,result)
    print(result["errors"] or result.get("repeat"))
    return 0 if result["passed"] else 1


if __name__=="__main__":
    raise SystemExit(main())
