"""Recheck the Vulkan Gorge LOD window under the final ordinary Release host."""

import argparse
from datetime import datetime
import itertools
from pathlib import Path
import sys

import numpy as np

import shadow_pages as lab
import joint_run as joint
from matrix import checked_bytes, digest, expect, parse, require, validate_intervals, write_output

ROOT, LAB = lab.scene.ROOT, lab.LAB
PREFIXES = {"gorge09a": joint.ORIGINAL_QUALIFICATION_PREFIX, "gorge09b": joint.QUALIFICATION_PREFIX,
            "gorge09c": joint.ORDERED_QUALIFICATION_PREFIX}
ORDER = ("demand", "cache", "cache", "demand")
TICKS = tuple(range(353,361))
NO_TAPS = ("RVX_TL75", "RVX_RIVER76", "RVX_RIVER_BIND", "RVX_POST_TILES", "RVX_MID_RESULT")
FIELDS = ("tick","requestId","sourceSceneRevision","surfaceGeneration","configurationRevision",
          "sceneRuntimeId","cameraIdentity","jitterX","jitterY","sceneGI","visibleObjects","opaqueDraws",
          "transparentDraws","shadowDraws","vegetationVelocityDraws","submission","executedObjectIdHash",
          "transparentOrderHash","historyCommitted","historySampled","historyResetReasons","temporalEpoch")
SCRIPT = "Tests/RenderQuality/Delivery/shadow_revisit.py"


def task(batch, slot=None):
    require(batch in PREFIXES, "Unexpected Gorge batch label")
    if slot is None:
        key, flags = batch+"-compare",["--compare"]
    else:
        require(type(slot) is int and 1<=slot<=len(ORDER),"Invalid launch ordinal")
        key = "-".join((batch,str(slot),"gorge-lod",ORDER[slot-1],"vulkan"))
        flags = ["--ordinal",str(slot)]
    out = "build/RVXBatch01/"+key+".json"
    args = ["--batch",batch,*flags,"--output",out]
    command = f"& '{Path(sys.executable).as_posix()}' -B -X utf8 {SCRIPT} "+" ".join(args)
    return key,args,out,command


def product(ledger, batch, *, live):
    require(batch in PREFIXES, "Unexpected Gorge batch label")
    prefix = PREFIXES[batch]
    if live:
        return lab.product(ledger, prefix, joint)
    joint.registered_archive(ledger, prefix)
    identity = joint.product(ledger, prefix, "gallery56d", live=False)
    frozen, _, _ = joint.verify_product(ledger, prefix, identity, "gorge", "vulkan", live=False)
    return dict(identity, commit=frozen["commit"], verifiedFixtures=frozen["verifiedFixtures"])


def bind(ledger,batch,slot,*,fresh):
    key,args,out,command = task(batch,slot)
    feature = joint.active(ledger)
    spec, = [r for r in feature["verification"] if r["id"]==key]
    expect(spec,required=True,expectedArtifact=out,command=command)
    if fresh:
        require(sys.argv[1:]==args and not (ROOT/out).exists() and LAB.resolve(strict=True)==LAB and
                not any(r["verificationId"]==key for r in feature["evidence"]), "Stale, occupied or unregistered launch")
    return key,ROOT/out


def check_rows(rows):
    require(tuple(row["tick"] for row in rows)==TICKS,"Incomplete LOD window")
    frames = [row["frameSequence"] for row in rows]
    require(frames==list(range(frames[0],frames[0]+8)),"Discontinuous presentation sequence")
    for idx,row in enumerate(rows):
        expect(row,requestId=idx+1)
        expect(row["atlas"],pages=0,recorded=0,reused=0,draws=0,receivers=0)
        expect(row["diffuseGI"],requested=True,completed=True,historySampled=row["tick"]!=360,
               invalidSamples=0,failureMask=0)


def controls(x,y):
    changed = [k for k in FIELDS if x[k]!=y[k]]
    key = joint.OPAQUE_SOURCE_ORDER
    if key in x or key in y:
        if x.get(key) != y.get(key):
            changed.append(key)
    require(x["diffuseGI"].keys()==y["diffuseGI"].keys(),"Incompatible GI counters")
    changed.extend("diffuseGI."+k for k in x["diffuseGI"]
                   if k not in ("frameSequence","historyFrameSequence","exposureStateContentHash")
                   and x["diffuseGI"][k]!=y["diffuseGI"][k])
    return changed


def observe(batch,slot,host):
    request = (f"{batch}-{slot}","gorge-lod",ORDER[slot-1],"vulkan")
    key,_,stem,_ = lab.paths(*request)
    require(task(batch,slot)[0]==key,"Mismatched case path")
    sample = lab.inspect(*request,host,joint)
    expect(sample,runId=key,case="gorge-lod",mode=ORDER[slot-1],backend="vulkan")
    check_rows(sample["frames"])
    if PREFIXES[batch] == joint.ORDERED_QUALIFICATION_PREFIX:
        path = stem.with_suffix(".json")
        report = parse(checked_bytes(path,sample["files"][path.name]))
        terminal = sample["frames"][-1]
        expect(report,presentedFrameSequence=terminal["frameSequence"])
        terminal[joint.OPAQUE_SOURCE_ORDER] = joint.terminal_source_order(
            report["renderDiagnostics"],terminal,paged=False)
    text = checked_bytes(stem.with_suffix(".log"),sample["files"][stem.name+".log"]).decode("utf8",errors="replace")
    require(not any(tag in text for tag in NO_TAPS),"An instrumented host cannot qualify")
    return sample


def diff_pair(left,right):
    require(left["runId"]!=right["runId"],"Reused launch")
    for key in ("scene","case","backend","profileHash","camera","fixedTime","materials","assets","geometryPasses"):
        require(left[key]==right[key],"Unmatched static input "+key)
    frames = []
    for a,b in zip(left["frames"],right["frames"],strict=True):
        changed = controls(a,b)
        px,py = [lab.scene.image_bytes(lab.scene.CAPTURES/v["runId"]/r["image"],r["imageSha256"])
                 for v,r in ((left,a),(right,b))]
        delta = np.abs(px.astype(np.int16)-py)
        different = np.flatnonzero(np.any(delta!=0,axis=1))
        require((not different.size)==(a["imageSha256"].lower()==b["imageSha256"].lower()),
                "Image and file equality disagree")
        frames.append(dict(tick=a["tick"],localFrames=[a["frameSequence"],b["frameSequence"]],
                      differentPixels=int(different.size),maxDelta=int(delta.max()),changedInputs=changed,
                      firstDifferences=[dict(x=int(i%2560),y=int(i//2560),left=px[i].tolist(),right=py[i].tolist())
                                        for i in different[:16]],passed=not changed and not different.size))
    return dict(left=left["runId"],right=right["runId"],sameMode=left["mode"]==right["mode"],
                frames=frames,passed=all(f["passed"] for f in frames))


def audit(ledger,batch,product):
    old, = [r for r in joint.active(ledger)["evidence"] if r["verificationId"]=="shadow72a-compare"]
    expect(old,exitCode=1,result="failed")
    rejected = parse(checked_bytes(ROOT/old["artifact"],old["artifactSha256"]))
    expect(rejected,evidenceComplete=True,passed=False,errors=[])
    required = [p for p in rejected["comparisons"] if not p["passed"]]
    require(len(required)==1 and required[0]["case"]=="gorge-lod" and
            required[0]["backend"]=="vulkan","Different historical failure")
    samples, intervals = [], []
    for slot,mode in enumerate(ORDER,1):
        key,path = bind(ledger,batch,slot,fresh=False)
        record = joint.load_evidence(ledger,key,path)
        expect(record,schema="RVX.GorgeWindowLaunch.v1",slot=slot,mode=mode,batch=batch,product=product,
               passed=True,evidenceComplete=True,errors=[])
        sample = observe(batch,slot,product)
        require(record["observation"]==sample,"Changed LOD window or receipt")
        samples.append(sample)
        intervals.append(tuple(datetime.fromisoformat(sample[k]) for k in ("start","end")))
    validate_intervals(intervals)
    require(all(x[1]<y[0] for x,y in zip(intervals,intervals[1:])),"Launch order is not ABBA")
    require(len({s["files"]["launch.json"] for s in samples})==4,"Repeated launch file")
    official = [lab.pair(samples[0],samples[1]),lab.pair(samples[3],samples[2])]
    pairs = [diff_pair(x,y) for x,y in itertools.combinations(samples,2)]
    frames = [r for p in pairs for r in p["frames"]]
    require(len(frames)==48 and sum(p["sameMode"] for p in pairs)==2,"Incomplete cross-launch coverage")
    return dict(historicalSha256=old["artifactSha256"],originalGate=official,comparisons=pairs,
                captures=4,measuredFrames=32,framePairs=48,workMatched=all(not r["changedInputs"] for r in frames),
                exactFramePairs=sum(r["differentPixels"]==0 for r in frames),
                passed=all(p["passed"] for p in pairs+official))


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--batch",required=True,choices=PREFIXES)
    mode = cli.add_mutually_exclusive_group(required=True)
    mode.add_argument("--ordinal",type=int,choices=(1,2,3,4))
    mode.add_argument("--compare",action="store_true")
    cli.add_argument("--output",required=True,type=Path)
    ns = cli.parse_args()
    ledger = parse(checked_bytes(ROOT/"feature_list.json"))
    key,path = bind(ledger,ns.batch,ns.ordinal,fresh=True)
    require(Path.cwd()==ROOT and ns.output.absolute()==path,"Wrong working tree or result path")
    result = dict(schema="RVX.GorgeWindowCompare.v1" if ns.compare else "RVX.GorgeWindowLaunch.v1",
                  passed=False,evidenceComplete=False,errors=[],diagnosticOnly=True,visualApproval=False,
                  performanceQualification=False,batch=ns.batch,scope="Ordinary post-media host, Vulkan Gorge "
                  "walkthrough 353-360 with no local shadow pages, two orders. No VG or FPS claim.")
    try:
        host = result["product"] = product(ledger,ns.batch,live=not ns.compare)
        require(host["finalExactPerBackend"]==172,"Incorrect final program count")
        if ns.compare:
            result.update(audit(ledger,ns.batch,host))
        else:
            result.update(slot=ns.ordinal,mode=ORDER[ns.ordinal-1])
            lab.launch(f"{ns.batch}-{ns.ordinal}","gorge-lod",ORDER[ns.ordinal-1],"vulkan",host,joint)
            result.update(observation=observe(ns.batch,ns.ordinal,host),passed=True)
        require(host==product(ledger,ns.batch,live=not ns.compare),"Host changed during observation")
        result.update(evidenceComplete=True)
    except lab.ERRORS as exc:
        result.update(passed=False,evidenceComplete=False,errors=[f"{type(exc).__name__}: {exc}"])
    write_output(path,result)
    print(key,result["passed"],result["errors"])
    return 0 if result["passed"] else 1


if __name__=="__main__":
    raise SystemExit(main())
