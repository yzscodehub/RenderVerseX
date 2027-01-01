"""Pack exact P6 frames for offline viewing. No resampling, color transform or new acceptance decision."""
import argparse
from base64 import b64encode
from datetime import datetime, timedelta
import json
import math
from pathlib import Path
import zlib
from uuid import uuid4

import gallery_identity
import cinematic_cost as clock
import cinematic_uhd as uhd
import history_parity
import matrix
from matrix import checked_bytes, checksum, digest, expect, parse, require, uint
import profile_stability as stability_reader
import scene_transport as scene

BATCH = scene.ROOT / "build/RVXBatch01"
TEMPLATE = Path(__file__).parent / "Viewer/profiles.html.in"
CAMERAS = ("rainfall-gorge", "bistro-showcase", "authored-living-room", "roadside-station")
RELEASE = "gallery56d"
SEGMENT_RUN = RELEASE+"-uhd-spp4-vulkan"
PROFILES = {"rt":(2560,1440,"realtime","diffuse",1),
            "cine":(2560,1440,"cinematic","lit",2),
            "uhd1":(3840,2160,"cinematic","lit",1),
            "uhd":(3840,2160,"cinematic","lit",2),
            "uhd4":(3840,2160,"cinematic","lit",4)}
CAPTURE_ROLE = {"rt":"capture-realtime", "cine":"capture-cinematic", "uhd":"uhd-pair",
                "uhd1":"uhd-spp1", "uhd4":"uhd-spp4"}
CLOCK_SIZE = {"cine":"qhd", "uhd":"uhd"}
KEYS = {(name,api,role) for name in CAMERAS for api in scene.APIS for role in PROFILES}


def artifact(ledger, label, path):
    item, = (f for f in ledger["features"] if f["id"]=="gfx-24")
    spec, = (t for t in item["verification"] if t["id"]==label)
    proof, = (r for r in item["evidence"] if r["verificationId"]==label)
    expect(spec,required=True,expectedArtifact=path.relative_to(scene.ROOT).as_posix())
    expect(proof,command=spec["command"],result="passed",exitCode=0,artifact=spec["expectedArtifact"])
    data=checked_bytes(path,history_parity.registered_hash(path,ledger,label))
    return data,digest(data)


def positive(values):
    require(type(values) is list and len(values)==4 and
            all(type(v) in (int,float) and math.isfinite(v) and v>0 for v in values),
            "Expected four positive measurements")
    return values


def timing(group):
    expect(group,rounds=4)
    samples=uint(group,"memoryQueries")
    memory=group["sampledPeakDeviceLocalUsageBytes"]
    require(samples in (0,10,20,30,40) and
            ((not samples and memory is None) or (samples and type(memory) is int and memory>=0)),
            "Inconsistent driver memory evidence")
    return dict(fps=positive(group["fps"]),p95=positive(group["presentP95Ms"]),
                gpu=positive(group["gpuMeanMs"]),queries=samples,usage=memory)


def full_coverage(entries):
    identities = [(r["scene"],r["api"],r["profile"]) for r in entries]
    require(len(entries)==len(KEYS)==40 and set(identities)==KEYS and len({e["run"] for e in entries})==40,
            "Missing or duplicate real scene captures")


def packet(raw,sha):
    # Document-local scripts also work directly on file://, without a server.
    # Their entire payload is the original, zlib-compressed and base64-encoded
    # frame. Verify the bytes again in the browser before displaying a pixel.
    require(sha==digest(raw),"Frame changed before packaging")
    data=zlib.compress(raw,level=3)
    require(zlib.decompress(data)==raw,"Invalid compression")
    return b'window.RVXFrame("'+sha.encode("ascii")+b'","'+b64encode(data)+b'");\n'


def image_identity(raw,width,height):
    header=f"P6\n{width} {height}\n255\n".encode("ascii")
    require(raw.startswith(header) and len(raw)==len(header)+3*width*height,"Invalid P6 storage")
    return len(header)


def validate_sources(papers, hashes, prefix):
    hero, large, benchmark, stability = (papers[k] for k in ("hero", "uhd", "clock-check", "stability"))
    expect(hero, schema="RVX.SceneTransport.v1", short=False, adapter=matrix.GPU, errors=[])
    expect(large, schema="RVX.CinematicUHD.v1", heroSha256=hashes["hero"])
    expect(benchmark, schema="RVX.CinematicCost.v1", processCount=64, measuredFrameCount=19200,
           baselineSha256=hero["baselineSha256"], evaluatesRealtimeBudget=False)
    expect(stability, schema="RVX.CinematicStability.v1", heroSha256=hashes["hero"], uhdSha256=hashes["uhd"],
           numericEvidenceValid=True, launchCount=40, historyFrames=64, endpointPairs=8, sensitivityPairs=16,
           endpointExact=not stability["endpointMismatches"], controlsMatched=not stability["controlDrift"])
    if prefix in scene.BANDED_GALLERIES:
        expect(stability, bandEndpoints=4, lobeEndpoints=8)
    for report in (large, benchmark, stability):
        expect(report, archiveSha256=hashes["inputs"], prefix=prefix, adapter=matrix.GPU,
               inputCount=353, sourceCommit=hero["sourceCommit"], executableSha256=hero["executableSha256"],
               errors=[])
    require(type(benchmark["memoryEvidenceComplete"]) is bool, "Expected a memory observation flag")


def stability_details(case, pin, profile, run=None):
    # The 4 spp sample is a sensitivity reference, not a noise-free target.
    if profile == "cine":
        endpoint = case["history"]["endpoint"]
        require(checksum(endpoint["referenceSha256"], "Hero") == pin, "Unrelated 2K endpoint")
        if run is not None:
            expect(endpoint, reference=run)
        return dict(exact=endpoint["rgb8Exact"], stable=endpoint["controls"]["matched"],
                    differing=uint(endpoint["regions"]["all"], "differentPixels"),
                    mean=case["history"]["adjacentMeanAbsRGB"])
    if profile in ("uhd1", "uhd", "uhd4"):
        spp = PROFILES[profile][4]
        comparisons = []
        targets = (1,2) if spp==4 else (spp,)
        for compared in targets:
            pair = case["uhd"]["relativeTo4spp"][str(compared)]
            side = "reference" if spp==4 else "observed"
            require(checksum(pair[side+"Sha256"], "UHD") == pin, "Unrelated 4K comparison")
            if run is not None:
                expect(pair, **{side:run})
            comparisons.append(dict(spp=compared, exact=pair["rgb8Exact"], stable=pair["controls"]["matched"],
                                    topologyExact=pair["controls"].get("executionGraphExact"),
                                    differing=uint(pair["regions"]["all"], "differentPixels"),
                                    mean=pair["regions"]["all"]["meanAbsRGB"]))
        return dict(comparisons=comparisons)
    return None


def benchmark_evidence(ledger, prefix, benchmark):
    records = benchmark["runs"]
    intervals = [tuple(datetime.fromisoformat(r[key]) for key in ("processStartedAtUtc", "processExitedAtUtc"))
                 for r in records]
    require(all(start < end and start.utcoffset() == end.utcoffset() == timedelta(0)
                for start,end in intervals), "Invalid process interval")
    require(clock.summarize(records,intervals)==benchmark["groups"], "Clock groups changed during replay")
    groups = {(g["scene"],g["backend"],g["size"]):g for g in benchmark["groups"]}
    studies = {r["runId"]:r for r in benchmark["studies"]}
    require(len(groups)==len(studies)==len(benchmark["studies"])==16, "Incomplete clock evidence")
    sealed = {}
    for size, api, tag in clock.CASES:
        name = clock.NAMES[tag]
        label = f"{prefix}-cost-{size}-{tag}-{api}"
        root = clock.ROOT/label
        summary, summary_pin = uhd.registered(ledger,label,root/"summary.json",clock.command(label,size,name,api))
        clock.check_summary(summary,label,size,name,api)
        expect(studies[label],summarySha256=summary_pin,shaderInventorySha256=summary["shaderInventoryHashes"][api],
               shaderFixtureSha256=summary["shaderFixtureSha256"][api])
        expect(summary,executableSha256=benchmark["executableSha256"],sourceCommit=benchmark["sourceCommit"])
        runs = []
        evidence = [r for r in records if (r["scene"],r["backend"],r["size"]) == (name,api,size)]
        for current, picked in zip(summary["runs"], sorted(evidence,key=lambda r:r["pair"]), strict=True):
            run = label+"-"+current["artifacts"]
            pins = current["evidenceSha256"]
            expect(picked,runId=run,pair=current["pair"],evidenceSha256=pins)
            expect(picked["finalSceneGI"],mode="lit",samples=2)
            raw_path = root/current["artifacts"]
            for file in ("launch.json","sample.json","frames.json"):
                checked_bytes(raw_path/file,pins[file])
            runs.append(dict(run=run, path=raw_path.relative_to(scene.ROOT).as_posix(),
                             launchSha256=checksum(pins["launch.json"],"launch"),
                             frameSeriesSha256=checksum(pins["frames.json"],"timing series")))
        sealed[name,api,size] = dict(**timing(groups[name,api,size]),samples=2,runs=runs,
                                    summarySha256=summary_pin,summaryPath=(root/"summary.json").relative_to(scene.ROOT).as_posix())
    return sealed


def variant_study(ledger, prefix, hero, stability, spp, api):
    run = f"{prefix}-uhd-spp{spp}-{api}"
    root = scene.CAPTURES/run
    cmd = stability_reader.command(run,api,spp,False)
    study, pin = uhd.registered(ledger,run,root/"study.json",cmd)
    stability_reader.study_contract(study,run,api,hero,spp,False)
    ref, = (s for s in hero["studies"] if s["backend"]==api and s["mode"]=="lit")
    sealed, = (s for s in stability["studies"] if s["runId"]==run)
    expect(sealed,backend=api,command=cmd,studySha256=pin,
           inventorySha256=ref["inventorySha256"],shaderFixtureSha256=ref["shaderFixtureSha256"])
    shader = scene.BUILD/"Tests/Fixtures/Gfx25CandidateShaders"/history_parity.BACKENDS[api]
    expect(study,cookedShaderRoot=str(shader),shaderFixtureSha256=sealed["shaderFixtureSha256"])
    # The published page can be rebuilt after a subsequent program
    # generation. Bind the recorded shader inventory to its own Hero proof.
    require(digest(json.dumps(study["shaders"],separators=(",",":")).encode())==
            checksum(sealed["inventorySha256"],run),"Changed sample-count shader inventory")
    return study,shader


def segment_evidence(text, run):
    if run != SEGMENT_RUN:
        return None
    from vulkan_segments import check_segments

    proof = check_segments(text)
    groups = uint(proof,"groups",minimum=1)
    completed = uint(proof,"completed",minimum=8)
    counts = proof["routes"]
    require(completed == groups*8 and set(counts) <= {"single","array","plan"} and
            all(type(count) is int and count >= 0 for count in counts.values()) and
            sum(counts.values()) == completed, "Incomplete Vulkan segment groups")
    return proof


def variant_row(study, item, shader, base, saved, catalog):
    run = study["runId"]
    name,api,spp = item["scene"],study["backend"],study["sceneGISamples"]
    root = scene.CAPTURES/run
    stem = name+"-deferred"
    report = root/(stem+".json")
    image = root/(stem+".ppm")
    expect(item,report=str(report),catalog=catalog["path"],catalogSha256=catalog["sha256"])
    for key in uhd.PINS:
        expect(saved,**{key:item[key]})
    launch = parse(checked_bytes(root/(stem+"-launch.json"),item["launchSha256"]))
    native = parse(checked_bytes(root/(stem+"-native.json"),item["nativeSha256"]))
    stability_reader.verify_launch(launch,study,item,root,shader)
    scene.check_native(native,api)
    sample = parse(checked_bytes(report,item["reportSha256"]))
    expect(sample["readiness"],timeoutMs=launch["readyTimeoutMs"])
    expect(sample["runtimeComposition"],cookedShaderRoot=str(shader),cookedResourceRoot=catalog["root"],
           runtimeOnlyComposition=True,cookedShaderProvider=True,qualifiedCookedShaderProvider=True,
           cookedResourcePolicy=True,sourceShaderFallbackEnabled=False)
    matrix.asset_location(sample,catalog["path"],declared_root=catalog["root"],manifest=catalog["manifest"])
    frame = stability_reader.final_receipt(sample,item,base,api,study["sourceCommit"],catalog["manifestSha256"].lower(),
                                          spp,stability_reader.UHD,run=run)
    for key in frame:
        expect(saved,**{key:frame[key]})
    expect(saved,runId=item["runId"],spp=spp,backend=api,scene=name,extent=list(stability_reader.UHD))
    log = root/(stem+".log")
    text = checked_bytes(log,item["logSha256"]).decode("utf8","replace")
    scene.check_log(text,api,banded=run in stability_reader.BAND_RUNS)
    require(matrix.check_log(log)==checksum(item["logSha256"],"native log"),"Changed native log")
    bands = stability_reader.trace_bands(text,run,frame["frame"],frame["work"])
    lobe = stability_reader.lobe_bounds(text,run,frame["frame"],frame["work"])
    require(saved.get("traceBands")==bands and saved.get("lobeBounds")==lobe,"Changed terminal trace receipt")
    segments = segment_evidence(text,run)
    require(segments is None or bands is not None,"Vulkan queue evidence without terminal band coverage")
    stability_reader.seal_role(str(spp),saved,run.partition("-")[0])
    return dict(frame,runId=item["runId"],scene=name,backend=api,tick=120,profile="cinematic",mode="lit",
                samples=spp,shutdownVerified=True,historyCommitted=True,historySampled=True,
                image=str(image),report=str(report),traceBands=bands,queueSegments=segments,
                **{key:item[key] for key in uhd.PINS})


def collect(ledger,prefix,directory,write):
    require(prefix == RELEASE,"Wrong release for the recovered viewer")
    papers={}
    hashes={}
    for part in ("hero","uhd","clock-check","stability"):
        name=gallery_identity.hero_name(prefix) if part=="hero" else prefix+"-"+part
        raw,hashes[part]=artifact(ledger,name,BATCH/(name+".json"))
        paper=papers[part]=parse(raw)
        expect(paper,passed=True,performanceQualification=False,visualApproval=False)
        if part!="hero":
            expect(paper,evidenceComplete=True)
    hero,large,benchmark,stability=(papers[k] for k in ("hero","uhd","clock-check","stability"))
    _,hashes["inputs"]=artifact(ledger,prefix+"-input-archive",BATCH/(prefix+"-inputs/index.json"))
    catalog_label=gallery_identity.proof_label(prefix)
    _,hashes["catalog"]=artifact(ledger,catalog_label,BATCH/(catalog_label+".json"))
    for related in (hero,benchmark):
        expect(related,catalogProofSha256=hashes["catalog"])
    validate_sources(papers,hashes,prefix)
    require(len(hero["frames"])==16 and len(large["frames"])==8,"Wrong capture cardinality")
    groups=benchmark_evidence(ledger,prefix,benchmark)
    expect(benchmark,memoryEvidenceComplete=all(g["queries"]==40 for g in groups.values()),
           memoryQueryCount=sum(g["queries"] for g in groups.values()))
    references=uhd.coverage(large["frames"])
    require(set(stability["cases"])=={name+"-"+api for name,api in references},"Missing stability cases")
    captures=[("rt",[r for r in hero["frames"] if r["profile"]=="realtime"]),
              ("cine",[r for r in hero["frames"] if r["profile"]=="cinematic"]),
              ("uhd",large["frames"])]
    for profile in ("uhd1","uhd4"):
        rows=[]
        spp=PROFILES[profile][4]
        for api in scene.APIS:
            study,shader=variant_study(ledger,prefix,hero,stability,spp,api)
            for item in study["results"]:
                name=item["scene"]
                saved=stability["cases"][name+"-"+api]["uhd"]["samples"][str(spp)]
                rows.append(variant_row(study,item,shader,references[name,api],saved,hero["catalogs"][name]))
        captures.append((profile,rows))
    entries=[]
    sent=set()
    for profile,rows in captures:
        for row in rows:
            nick,api=row["scene"],row["backend"]
            require((nick,api,profile) in KEYS,"Unknown gallery member")
            width,height,style,mode,spp=PROFILES[profile]
            expect(row,tick=120,mode=mode,samples=spp,profile=style,shutdownVerified=True,
                   historyCommitted=True,historySampled=True)
            label=f"{prefix}-{CAPTURE_ROLE[profile]}-{api}"
            root=scene.CAPTURES/label
            run=label+"-"+nick+"-deferred"
            expect(row,runId=run)
            linked,_=artifact(ledger,label,root/"study.json")
            study=parse(linked)
            item,=(r for r in study["results"] if r["runId"]==run)
            image=root/(nick+"-deferred.ppm")
            require(Path(row["image"])==image and Path(row["report"])==image.with_suffix(".json"),
                    "Image or report was redirected")
            pin=checksum(row["imageSha256"],"image")
            require(pin==checksum(item["imageSha256"],"study"),"Mismatched image pin")
            require(checksum(row["reportSha256"],"report")==checksum(item["reportSha256"],"study"),
                    "Mismatched report pin")
            original=checked_bytes(image,pin)
            head=image_identity(original,width,height)
            sample=parse(checked_bytes(Path(row["report"]),row["reportSha256"]))
            expect(sample,validationRunId=run,sampleName=nick,width=width,height=height,
                   presentedFrameSequence=row["frame"],submittedFrameSequence=row["frame"],
                   backend=api,actualRenderPath="direct",screenshotPath=str(image),**{"pass":True})
            diagnostics=sample["renderDiagnostics"]
            expect(diagnostics,diffuseGIRequested=True,diffuseGICompleted=True,diffuseGIFrameSequence=row["frame"],
                   diffuseGIHistoryCommitted=True,sceneGIRequest=mode,sceneGISamples=spp,
                   nativeValidationReadComplete=True,nativeValidationWarningCount=0,nativeValidationErrorCount=0,
                   nativeValidationCorruptionCount=0)
            work=row["work"]
            expect(work,diffuseGIRays=diagnostics["diffuseGIRays"],
                   diffuseGIHits=diagnostics["diffuseGIHits"],litReflectionRays=diagnostics["litReflectionRays"],
                   receivers=diagnostics["sceneGI"]["receivers"])
            clocks=groups[nick,api,CLOCK_SIZE[profile]] if profile in CLOCK_SIZE else None
            if pin not in sent:
                path=directory/"rgb"/(pin+".js")
                data=packet(original,pin)
                if write:
                    with path.open("xb") as stream:
                        stream.write(data)
                checked_bytes(path,digest(data))
                sent.add(pin)
            entries.append(dict(scene=nick,api=api,profile=profile,run=run,sha=pin,width=width,height=height,
                    head=head,rays=uint(work,"diffuseGIRays",minimum=1),hits=uint(work,"diffuseGIHits",minimum=1),
                    receivers=uint(work,"receivers",minimum=1),reflections=uint(work,"litReflectionRays"),
                    frame=row["frame"],samples=spp,clocks=clocks,traceBands=row.get("traceBands"),
                    queueSegments=row.get("queueSegments"),
                    sensitivity=stability_details(stability["cases"][nick+"-"+api],pin,profile,run)))
    full_coverage(entries)
    require(len([entry for entry in entries if entry["queueSegments"] is not None])==4,
            "Expected Vulkan completion evidence for all four 4 spp scenes")
    require(set(p.name for p in (directory/"rgb").iterdir())=={value+".js" for value in sent},
            "Missing or unexpected review frame")
    return dict(schema="RVX.NativeImageReview.v1",items=entries,commit=hero["sourceCommit"],
                device=matrix.GPU,hashes=hashes,summary=dict(processes=64,frames=19200,
                imageCount=len(entries), bandEndpoints=stability["bandEndpoints"],
                memoryComplete=benchmark["memoryEvidenceComplete"],endpointExact=stability["endpointExact"],
                controlsMatched=stability["controlsMatched"]),visualApproval=False)


def page(payload):
    source=TEMPLATE.read_text(encoding="utf8")
    require(source.count("@@FRAMES@@")==1,"Invalid viewer template")
    blob=json.dumps(payload,ensure_ascii=False,allow_nan=False,separators=(",",":")).replace("<","\\u003c")
    return source.replace("@@FRAMES@@",blob).encode("utf8")


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix",required=True,choices=[RELEASE])
    parser.add_argument("--output",required=True,type=Path)
    parser.add_argument("--verify",type=Path)
    args=parser.parse_args()
    ledger=parse(checked_bytes(scene.ROOT/"feature_list.json"))
    directory=BATCH/(args.prefix+"-view")
    require(BATCH.resolve(strict=True)==BATCH,"Redirected evidence root")
    control=directory/"index.html"
    where=args.output.absolute()
    if args.verify:
        require(args.verify.absolute()==control and where==scene.ROOT/"ArchitectureReview/SceneProfiles.html",
                "Wrong local publication paths")
    else:
        require(where==control and not directory.exists(),"Evidence directory already occupied")
        # Only an entirely verified and written directory may occupy the registered name.
        stage=BATCH/("."+args.prefix+"-view-"+uuid4().hex)
        (stage/"rgb").mkdir(parents=True)
    dataset=collect(ledger,args.prefix,directory if args.verify else stage,not args.verify)
    data=page(dataset)
    if args.verify:
        checked,_=artifact(ledger,args.prefix+"-view",control)
        require(data==checked,"Replayed viewer changed")
    target=where if args.verify else stage/"index.html"
    with target.open("xb") as stream:
        stream.write(data)
    checked_bytes(target,digest(data))
    if not args.verify:
        require(not directory.exists(),"Unexpected concurrent publication")
        stage.rename(directory)
    print("Verified",len(dataset["items"]),"original frames",digest(data))


if __name__=="__main__":
    main()
