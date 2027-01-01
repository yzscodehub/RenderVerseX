"""Verify the order of model and sky adoption using real transparent draw records."""
import argparse
from datetime import datetime
from pathlib import Path
import re
import struct

import cinematic_cost as cost
import cinematic_uhd as uhd
import gallery_host_pair as pair
import matrix
from matrix import checked_bytes, digest, expect, parse, require, uint
import profile_stability as optical
import scene_transport as scene
import vulkan_recovery as receipts
import vulkan_segments as segments

LAB = scene.ROOT/"build/RVXBatch01"
NAME = "authored-living-room"
BASELINE = "gallery56d"
FINAL = "align56end"
ROLES = ("capture-realtime","capture-cinematic","history","uhd-pair","uhd-spp1","uhd-spp4")
REPEATS = ("history","uhd-spp4")
PACKAGES = ",".join(uhd.SCENES)
DRAW = "RVX_TRANSPARENT_DRAW"
ENTRY = re.compile(r"(?:\[\d{2}:\d{2}:\d{2}\] \[RENDER\] \[debug\] )?"+DRAW+r" (.+)")
PARAMETERS = ("weighted","priority","depth","material","materialGen","mesh","meshGen","submesh",
              "descriptor","layout","textures","first","count","base","world")


def object_id(index):
    # EcsFrozenSceneBridge::DeriveRenderId, for the first registry's generation
    # zero Mesh, slot zero. Never use objectIndex (a compact draw index) here.
    value = 14695981039346656037
    for octet in struct.pack("<QIIBI",1,index,0,2,0):
        value = ((value ^ octet)*1099511628211) & 0xffffffffffffffff
    return value or 1



MASK = (1<<64)-1


def draw_digest(values):
    # RenderDrawItem.cpp folds each unsigned field as a complete word.
    value = 1469598103934665603
    for x in values:
        value = ((value ^ int(x))*1099511628211) & MASK
    value ^= value>>33
    value = (value*0xff51afd7ed558ccd) & MASK
    value ^= value>>33
    value = (value*0xc4ceb9fe1a85ec53) & MASK
    return value ^ (value>>33)


def draw_key(r):
    return draw_digest([r[k] for k in ("priority","depth","object","submesh","material","materialGen",
                                       "mesh","meshGen","primitive","objectIndex")])


def opaque(text,frame,count):
    pattern = re.compile(r"\[\d{2}:\d{2}:\d{2}\] \[CORE\] \[debug\] RVX_CAPTURE_OPAQUE_ORDER "
                         r"frame=([1-9]\d*) request=([1-9]\d*) hash=([1-9]\d*)")
    found = [pattern.fullmatch(row) for row in text.splitlines() if "RVX_CAPTURE_OPAQUE_ORDER" in row]
    require(len(found)==count and all(found),"Missing opaque order")
    records = [tuple(map(int,m.groups())) for m in found]
    require([(f,r) for f,r,h in records]==[(frame-count+1+j,1+j) for j in range(count)],
            "Wrong opaque request or frame")
    return [h for f,r,h in records]

def order(rows):
    require(len(rows)==3,"Expected three glass draws")
    ids = {object_id(i):i for i in range(67)}
    for i,row in enumerate(rows):
        expect(row,ordinal=str(i),source=str(i),weighted="0",priority="0")
        require(int(row["key"])==draw_key(row),"Invalid transparent draw key")
        require(int(row["object"]) in ids,"Unknown room entity identity")
    by_mesh = {int(r["mesh"]):r for r in rows}
    require(set(by_mesh)=={68,70,71} and by_mesh[70]["depth"]==by_mesh[71]["depth"] and
            float(by_mesh[68]["depth"])>float(by_mesh[70]["depth"]),"Different transparent geometry or depths")
    require(int(rows[0]["mesh"])==68 and int(rows[1]["object"])<int(rows[2]["object"]),
            "Incorrect equal-depth ordering")
    mapping = [ids[int(by_mesh[k]["object"])] for k in (68,70,71)]
    require(mapping in ([60,62,63],[61,63,64]),"Unexplained source entity shift")
    return dict(hash=draw_digest([len(rows),*(r["key"] for r in rows)]),indices=mapping,drawOrder=[int(r["mesh"]) for r in rows],
                byMesh={str(k):{f:r[f] for f in PARAMETERS} for k,r in by_mesh.items()},
                draws=[{k:r[k] for k in ("object","objectIndex","primitive","key")} for r in rows])


def transparent(text,frame,count):
    observed = {}
    for line in text.splitlines():
        if DRAW not in line:
            continue
        m = ENTRY.fullmatch(line)
        require(m is not None,"Malformed transparent record")
        fields = [field.split("=",1) for field in m[1].split()]
        require(all(len(r)==2 for r in fields) and len(fields)==len(dict(fields)),"Invalid draw field")
        row = dict(fields)
        require(int(row.get("request","0"))==int(row["frame"])-frame+count,"Wrong transparent request")
        observed.setdefault(int(row["frame"]),[]).append(row)
    require(sorted(observed)==list(range(frame-count+1,frame+1)),"Inconsistent transparent capture window")
    result = [order(observed[f]) for f in sorted(observed)]
    require(all(item==result[0] for item in result),"Transparent order changed inside the fixed camera window")
    return result[0]


def role_name(role,api,repeated):
    require(role in ROLES and api in scene.APIS and (not repeated or role in REPEATS),"Bad room case")
    return f"arrival56-{role}-{api}"+("-again" if repeated else "")


def invocation(role,api,repeated=False):
    key = role_name(role,api,repeated)
    return pair.capture_command(BASELINE,role,api).replace(f"{BASELINE}-{role}-{api}",key).replace(PACKAGES,NAME)


def observation(db,host,role,api,repeated=False,original=False):
    key = f"{BASELINE}-{role}-{api}" if original else role_name(role,api,repeated)
    cmd = pair.capture_command(BASELINE,role,api) if original else invocation(role,api,repeated)
    folder = scene.CAPTURES/key
    shot,pin = pair.document(db,key,cmd,folder/"study.json")
    attempt = receipts.attempt(db,key)
    expect(attempt,sha256=pin,exitCode=0)
    width,height = optical.UHD if role.startswith("uhd") else optical.QHD
    realtime = role=="capture-realtime"
    mode = "diffuse" if realtime else "lit"
    spp = 1 if realtime or role=="uhd-spp1" else 4 if role=="uhd-spp4" else 2
    tier = "realtime" if realtime else "cinematic"
    stem = NAME+"-deferred"
    expect(shot,**matrix.COMMON,runId=key,width=width,height=height,sceneGI=mode,sceneGISamples=spp,
           shortDiagnostic=False,backend=api,captureTick=120,showcaseProfile=tier,executableSha256=host["executableSha256"])
    proof = f"Tests/Fixtures/Gfx25CandidateShaders/{scene.history.BACKENDS[api]}.sha256"
    require(shot["shaderFixtureSha256"].lower()==host["files"][proof],"Changed shader receipt")
    require(len(shot["results"])==(4 if original else 1),"Wrong scene count")
    item, = [s for s in shot["results"] if s["scene"]==NAME]
    run_id = key+"-"+stem
    expect(item,runId=run_id,sceneGIRequest=mode,sceneGISamples=spp,screenSpaceReflections=realtime)
    def read(suffix,field):
        return checked_bytes(folder/(stem+suffix),item[field+"Sha256"])
    launch = parse(read("-launch.json","launch"))
    expect(launch,exitCode=0,runId=run_id,executableSha256=host["executableSha256"])
    report = parse(read(".json","report"))
    frame = uint(report,"presentedFrameSequence",minimum=120)
    expect(report,validationRunId=run_id,sampleName=NAME,backend=api,requestedBackend=api,actualRenderPath="direct",
           submittedFrameSequence=frame,showcaseProfile=tier,width=width,height=height,quality="high",
           fallbackReasons=[],**{"pass":True})
    view = report["visualContractReceipt"]
    expect(view,captureCarryingFrameSequence=frame,satisfied=True,deterministicSeed=2603,captureTick=120,
           cameraBookmarkId="hero",fixedTimeNumerator=1,fixedTimeDenominator=60,observedPipeline="deferred")
    d = report["renderDiagnostics"]
    expect(d,nativeValidationReadComplete=True,nativeValidationErrorCount=0,nativeValidationWarningCount=0,
           nativeValidationCorruptionCount=0,visibleObjectCount=65,opaqueExecutedDrawCount=62,
           diffuseGIRequested=True,diffuseGICompleted=True,diffuseGIInvalidSamples=0,diffuseGIFailureMask=0,
           diffuseGIHistorySampled=True,diffuseGIHistoryCommitted=True,diffuseGIFrameSequence=frame,
           sceneGISamples=spp,sceneGIRequest=mode,completedPresentedFrameSequence=frame,materialUsedFallback=False)
    banded = api=="vulkan" and spp==4
    text = read(".log","log").decode("utf8",errors="replace")
    scene.check_log(text,api,banded=banded)
    scene.check_native(parse(read("-native.json","native")),api)
    scene.owners(view["renderExecutionReceipt"],d,frame,realtime,banded=banded)
    if banded:
        expect(segments.check_segments(text),completed=960,groups=120)
        match, = [optical.BAND_LOG.fullmatch(line) for line in text.splitlines() if scene.BAND_TAG in line]
        require(match is not None,"Missing high-sample coverage")
        bands = dict(zip(optical.BAND_FIELDS,map(int,match.groups()),strict=True))
        optical.check_bands(bands,frame,dict(receivers=d["sceneGI"]["receivers"],diffuseGIRays=d["diffuseGIRays"],
                                         litReflectionRays=d["litReflectionRays"],segmentLimit=64))
    else:
        require(segments.MARKER not in text,"Unexpected segment wait")
    work = {k:d[k] for k in scene.GI}
    work.update({k:d["sceneGI"][k] for k in scene.WORK})
    require(work["receivers"]>0 and work["diffuseGIRays"]>=work["receivers"]*spp,"No measured GI")
    image = read(".ppm","image")
    header = f"P6\n{width} {height}\n255\n".encode()
    require(image.startswith(header) and len(image)==len(header)+3*width*height,"Wrong raw image")
    count = 8 if role=="history" else 1
    direct = None if original else opaque(text,frame,count)
    observed = transparent(text,frame,count)
    require(observed["hash"]==d["transparentOrderHash"],"Unbound transparent order")
    sequence = []
    if role=="history":
        rows = parse(read("-window.json","window"))["frames"]
        require([s["tick"] for s in rows]==list(range(113,121)),"Wrong history interval")
        for j,r in enumerate(rows):
            seq = frame+j-7
            expect(r,frameSequence=seq,requestId=j+1,transparentOrderHash=d["transparentOrderHash"],sceneGIRequest=mode,
                   sceneGISamples=2,fallbackUsed=False,image=stem+(f"-frame-{113+j}" if j<7 else "")+".ppm")
            if direct is not None:
                expect(r,executedObjectIdHash=direct[j])
            gi = r["diffuseGI"]
            expect(gi,completed=True,requested=True,frameSequence=seq,historyCommitted=True,historySampled=True,
                   failureMask=0,invalidSamples=0)
            sequence.append(dict(tick=r["tick"],imageSha256=digest(checked_bytes(folder/r["image"],r["imageSha256"])),
                                 opaqueObjectHash=uint(r,"executedObjectIdHash",minimum=1),
                                 drawPlanHash=uint(r,"drawPlanHash",minimum=1),
                                 rays=gi["rays"],hits=gi["hits"],reflected=gi["reflectedRays"]))
        require(sequence[-1]["imageSha256"]==digest(image),"Window endpoint mismatch")
    return dict(key=key,role=role,api=api,start=attempt["start"],end=attempt["end"],studySha256=pin,
                imageSha256=digest(image),frame=frame,work=work,order=observed,
                terminalOpaque=direct[-1] if direct else (sequence[-1]["opaqueObjectHash"] if sequence else None),
                transparentOrderHash=d["transparentOrderHash"],sequence=sequence)


def collect(db):
    live = uhd.product(FINAL,db)
    def host(prefix,pin):
        listing = parse(checked_bytes(LAB/(prefix+"-inputs")/"index.json",pin))
        files = listing["files"]
        require(len(files)==353,"Incomplete 170-program capture host")
        return dict(files=files,executableSha256=files[pair.HOST].upper(),archiveSha256=pin)
    candidate = host(FINAL,live["archiveSha256"])
    base,_ = pair.document(db,pair.pair_label(BASELINE),"gallery_host_pair.py --prefix "+BASELINE)
    prior = host(BASELINE,base["archives"][BASELINE]["archiveSha256"])
    require(candidate["executableSha256"]==live["executableSha256"]!=prior["executableSha256"],"Unchanged sample host")
    require(all(candidate["files"][k]==v for k,v in prior["files"].items() if k!=pair.HOST),"Unexpected other input changes")
    before = []
    after = []
    repeated = []
    for api in scene.APIS:
        for role in ROLES:
            old = observation(db,prior,role,api,original=True)
            new = observation(db,candidate,role,api)
            require(old["order"]["byMesh"]==new["order"]["byMesh"],"Changed fixed transparent geometry")
            before.append(old)
            after.append(new)
            if role in REPEATS:
                again = observation(db,candidate,role,api,repeated=True)
                after.append(again)
                repeated.append(dict(api=api,role=role,pixelsEqual=new["imageSha256"]==again["imageSha256"],
                                     workEqual=new["work"]==again["work"],sameOpaqueAndImages=new["terminalOpaque"]==again["terminalOpaque"] and [
                                      {k:v for k,v in row.items() if k!="drawPlanHash"} for row in new["sequence"]]==[
                                      {k:v for k,v in row.items() if k!="drawPlanHash"} for row in again["sequence"]]))
    require(len(before)==12 and len(after)==16 and len({r["key"] for r in after})==16,"Wrong coverage")
    require({tuple(r["order"]["indices"]) for r in before}=={(60,62,63),(61,63,64)},"Missing earlier order shift")
    matrix.validate_intervals([(datetime.fromisoformat(r["start"]),datetime.fromisoformat(r["end"])) for r in after])
    stable = (all(row["order"]==after[0]["order"] for row in after) and
              len({r["transparentOrderHash"] for r in after})==1 and
              after[0]["order"]["indices"]==[61,63,64] and
              len({r["terminalOpaque"] for r in after} | {s["opaqueObjectHash"] for r in after for s in r["sequence"]})==1)
    same = all(r["pixelsEqual"] and r["workEqual"] and r["sameOpaqueAndImages"] for r in repeated)
    return dict(before=before,after=after,repeats=repeated,stableOrder=stable,exactRepeats=same,
                passed=stable and same,evidenceComplete=True,errors=[],
                beforeArchive=prior["archiveSha256"],afterArchive=candidate["archiveSha256"])


def cost_identity(db):
    import gallery_identity
    baseline,result = gallery_identity.rebuild(db,BASELINE)
    historical,_ = scene.history.registered_matrix(LAB/"matrix.json",db)
    require(baseline["catalogs"][NAME]==historical["catalogs"][NAME] and
            baseline["fixedTimes"][NAME]==historical["fixedTimes"][NAME],"Room catalog or fixed time drift")
    return result


def measure(db):
    result = dict(prefix=FINAL,studies=[],runs=[],errors=[],passed=False,evidenceComplete=False)
    proof,pin = pair.document(db,BASELINE+"-identity","gallery_identity.py --prefix "+BASELINE)
    require(proof==cost_identity(db),"Unverified D reference")
    result["priorCatalogProofSha256"] = pin
    cost._collect(result,tuple((s,api,"room") for s in cost.SIZES for api in scene.APIS))
    return result


if __name__=="__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--clock",action="store_true")
    cli.add_argument("--output",required=True,type=Path)
    opts = cli.parse_args()
    doc = dict(schema="RVX.RoomArrivalCheck.v1",performanceQualification=False,visualApproval=False,
               scope="The frame-bound draw plan is preserved separately. Exact image and workload repeats use the same backend.")
    try:
        ledger = parse(checked_bytes(scene.ROOT/"feature_list.json"))
        doc.update((measure if opts.clock else collect)(ledger))
    except (ValueError,TypeError,IndexError,KeyError,OSError,OverflowError,RuntimeError) as exc:
        doc.update(passed=False,evidenceComplete=False,errors=[f"{type(exc).__name__}: {exc}"])
    matrix.write_output(opts.output,doc)
    print(doc["errors"] or doc.get("repeats",doc["passed"]))
    raise SystemExit(0 if doc["passed"] else 1)
