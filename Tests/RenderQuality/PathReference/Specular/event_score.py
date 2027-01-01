"""Geometric disocclusion and camera-cut evidence for the independent coat path."""
import argparse
from pathlib import Path

import numpy as np

import evidence
from evidence import bind, capture, group, readback, require, rgb, track, verify
from capture import HOME,destination,digest,write_json

SCHEMA="RVX.Specular.Events.v1"


def attempt(row,folder,reset):
    stamp=capture.events.verify(folder,row["frame"],row["tick"],row["seed"],row["pose"])
    require(row["controls"]["camera"]==stamp,"Changed event journal")
    p=readback.read(folder)
    s=row["signal"]
    require(bool(s["offered"])!=reset and s["active"]>0 and
            abs(s["exposure"]-row["controls"]["preExposure"])<1.e-6,"Unexpected view state")
    if reset:
        require(s["cold"]==s["active"] and s["reuse"]==0 and np.all(p["history"][p["active"],3]==1) and
                not p["beta"].any() and np.array_equal(p["history"][...,:3],p["spatial"][...,:3]),
                "A stale reflection survived an actual discontinuity")
    else:
        require(s["reuse"]>0 and s["cold"]==0,"No recovery on continuous view")
    return dict(active=s["active"],reused=s["reuse"],reset=reset,preExposure=s["exposure"],
                meanAge=s["sampled"]["meanAge"],maxAge=s["sampled"]["maxAge"],
                receiverRejected=s["receiver"],hitRejected=s["hit"],changed=s["change"])


def camera(results,rows):
    for t in (118,119,120):
        left,a=rows["cut",t,2603]
        right,b=rows["mark",t,2603]
        p=attempt(left,a,t==118)
        q=attempt(right,b,t==118)
        x,y=track(a,left),track(b,right)
        require(x[116]!=y[116] and x[117:]==y[117:] and p["reset"]==q["reset"] and
                abs(p["preExposure"]-(1 if t==118 else 1/2.4))<1.e-6,"Wrong cut/held reference pairing")
        delta=np.abs(rgb(a).astype(np.int16)-rgb(b))
        diff=np.abs(readback.read(a)["history"][...,:3].astype(np.float32)-
                    readback.read(b)["history"][...,:3].astype(np.float32))
        require(delta.mean()<=.1 and diff.mean()<=1.e-4,"Pre-cut history affects endpoint beyond repeatability")
        results[str(t)]=dict(cut=p,mark=q,displayMAE=float(delta.mean()),displayPeak=int(delta.max()),
                             hdrMAE=float(diff.mean()),hdrPeak=float(diff.max()))


def objects(results,rows,proof,masks):
    for t in (117,118,119,120):
        row,d=rows["object",t,2603]
        changed=t>117 and rows["object",t-1,2603][0]["sceneRevision"]!=row["sceneRevision"]
        require((t!=118 or changed) and (t!=120 or not changed),"Missing motion or failed recovery")
        q=attempt(row,d,changed)
        p=readback.read(d)
        groups={}
        for k,expected in proof["groups"].items():
            mask=masks[k]
            require(mask.dtype==np.bool_ and mask.shape==p["active"].shape and
                    mask.sum()==expected["verified"]>0,"Missing event coverage")
            receive=mask&p["active"]
            used=p["beta"][receive]
            require(not changed or not used.any(),"Outdated history on an independently witnessed event")
            if k.startswith("reflection"):
                require(receive.sum()==mask.sum(),"Unverified reflective receiver")
            groups[k]=dict(pixels=int(mask.sum()),active=int(used.size),reused=int((used>0).sum()),
                           peakWeight=float(used.max(initial=0)))
        q.update(groups=groups,sceneRevision=row["sceneRevision"])
        results[str(t)]=q


def main(tag,cut,object_tag,witness):
    root=destination(tag)
    pins={p:digest(p) for p in (Path(__file__).resolve(),Path(evidence.__file__),Path(readback.__file__),
          Path(capture.events.__file__))}
    cold,shots=group(cut,pins)
    step,objects_by_tick=group(object_tag,pins)
    truth=bind(witness,pins)
    require(cold["suite"]=="cut" and step["suite"]=="object" and
            all(cold[n]==step[n] for n in ("backend","build","package","commit","mode","samples","adaptive")) and
            cold["mode"]==3 and truth["schema"]=="RVX.Specular.Witness.v1" and
            truth["series"]==object_tag and truth["backend"]==step["backend"],"Mismatched witnesses")
    for n,h in truth["files"].items():
        p=HOME/witness/n
        require(p.resolve(strict=True)==p and p.parent==HOME/witness,"Invalid witness path")
        pins[p]=h
    verify(pins)
    root.mkdir()
    results=dict(schema=SCHEMA,passed=False,cut=cut,objects=object_tag,witness=witness,
                 backend=cold["backend"],camera={},translation={},pins={str(k):v for k,v in pins.items()})
    try:
        camera(results["camera"],shots)
        with np.load(HOME/witness/"masks.npz",allow_pickle=False) as masks:
            objects(results["translation"],objects_by_tick,truth,masks)
        verify(pins)
        results["passed"]=True
        print(results["backend"],"camera and object resets verified",
              max(r["displayMAE"] for r in results["camera"].values()),"cut/control MAE")
    finally:
        write_json(root/"result.json",results)


if __name__=="__main__":
    cli=argparse.ArgumentParser(description=__doc__)
    cli.add_argument("tag")
    cli.add_argument("--cut",required=True)
    cli.add_argument("--object",dest="object_tag",required=True)
    cli.add_argument("--witness",required=True)
    main(**vars(cli.parse_args()))
