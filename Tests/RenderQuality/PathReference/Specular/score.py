"""Paired fixed and moving sensor comparison. Never infer speed from work counters."""
import argparse
import importlib.util
from pathlib import Path
import sys

import numpy as np

import evidence
import metrics
from evidence import capture, frame, group, bind, readback, require, rgb, track, verify
from capture import ROOT, HOME, SEEDS, HERE, HYBRID, destination, digest, read, write_json


def controls():
    # Load the reference recipe, not the current capture module with the same name.
    names=("capture","compare","motion","planes","cook_coat","alignment")
    saved={k:sys.modules.pop(k,None) for k in names}
    search=sys.path.copy()
    try:
        sys.path[:0]=[str(HYBRID),str(HERE.parent),str(HERE.parent/"Coat")]
        import alignment
        spec=importlib.util.spec_from_file_location("original_coat_study",HYBRID/"analyze.py")
        ref=importlib.util.module_from_spec(spec)
        spec.loader.exec_module(ref)
        require(Path(ref.reference.__file__).resolve()==HERE.parent/"Coat/capture.py" and
                Path(ref.planes.__file__).resolve()==HYBRID/"planes.py" and
                Path(alignment.__file__).resolve()==HYBRID/"alignment.py","Wrong reference helpers")
        return ref,alignment
    finally:
        sys.path[:]=search
        for k,v in saved.items():
            sys.modules.pop(k,None)
            if v is not None: sys.modules[k]=v


reference,alignment=controls()
SCHEMA="RVX.Specular.Score.v1"
FOCUS=reference.reference.FOCUS
SCALES=("fixed","move","hold")
ARMS=("raw","filtered","ssr","full")
TICKS=reference.TICKS
EDGE=("mirrorEdge","windowEdge","tableFoot")


def pair(a,b,same_budget):
    x,old=a
    y,new=b
    require(track(old,x)==track(new,y),"Camera or seed drift")
    check=alignment.controls(x["controls"],y["controls"])
    left,right=readback.read(old),readback.read(new)
    delta=alignment.geometry(left,right)
    routes=(left["route"]!=right["route"]) | (left["weight"]!=right["weight"])
    materials=left["material"]!=right["material"]
    require((delta|routes|materials).mean()<=.001, "Mismatched scene or residual")
    check.update(geometry=int(delta.sum()),materials=int(materials.sum()),routes=int(routes.sum()))
    for k in ("scene","baseline"):
        check[k]=alignment.signal(left[k][...,:3],right[k][...,:3])
    if same_budget:
        check["raw"]=alignment.signal(left["raw"][...,:3],right["raw"][...,:3])
        require(abs(x["signal"]["rays"]/y["signal"]["rays"]-1)<=.001,"Unexpected ray workload")
    return check


def original(suffix,pins,base):
    # Old receipts bind archived frames and their own binaries. The host has
    # since changed. Check the camera and presented measurements directly.
    paths={key:{"raw":folder} for key,(_,folder) in base.items()}
    for suite in ("fixed","walk"):
        label="hybrid-"+suite+"-"+suffix
        proof=bind(label,pins)
        require(proof["schema"]==capture.parent.SCHEMA and proof["suite"]==suite and
                proof["backend"]=={"vk":"vulkan","dx":"dx12"}[suffix],"Wrong reference sensor")
        for row in proof["runs"]:
            arm=row["arm"]
            if arm not in ("ssr","full"): continue
            key=(row["pose"],row["tick"],row["seed"])
            folder=frame(HOME/label,row,pins)
            old,source=base[key]
            require(track(source,old)==track(folder,row) and arm not in paths[key],"Wrong reference pose")
            alignment.controls(old["controls"],row["controls"])
            paths[key][arm]=folder
    require(all(set(v)=={"raw","ssr","full"} for v in paths.values()),"Missing old controls")
    return paths


def fixed_measures(paths,pins):
    patches=reference.reference.reference_patches("ref-analysis",pins)
    results={}
    for seed in SEEDS:
        modes=results[str(seed)]={}
        for m in ARMS:
            image=rgb(paths["fixed",120,seed][m])
            modes[m]={k:reference.reference.values(image[y:y+h,x:x+w]@metrics.Y,patches[k])
                      for k,(x,y,w,h) in reference.REGIONS.items()}
    return results


def moving_measures(paths):
    # Do not treat the fixed sensor windows as moving object identities.
    # Keep 2D adjacency in each window and in the sampled grid.
    images={key:{m:rgb(f) for m,f in group.items()} for key,group in paths.items() if key[0]!="fixed"}
    out={}
    def regions(rect,masks):
        seq,held={},{}
        for m in ARMS:
            seq[m]=np.stack([[images["move",t,s][m][rect] for t in TICKS] for s in SEEDS]).astype(np.float32)
            held[m]=np.stack([images["hold",120,s][m][rect] for s in SEEDS]).astype(np.float32)
        out.update(metrics.measure(seq,held,masks)["regions"])
    for n,(x,y,w,h) in reference.TOUR.items():
        regions(np.s_[y:y+h,x:x+w],{n:np.ones((h,w),bool)})
    end=reference.planes.read(paths["move",120,SEEDS[0]]["ssr"])
    regions(np.s_[2::4,2::4],dict(fallback=end["weight"]==1,blended=(end["weight"]>0)&(end["weight"]<1),
                                    unselected=~end["eligible"]))
    return out


def hdr_measures(base,candidate):
    result={}
    y,x=np.mgrid[2:1440:4,2:2560:4]
    for pose,t in capture.NORMAL:
        mask=np.ones(y.shape,bool)
        raw,filtered,budget=[],[],[]
        for seed in SEEDS:
            key=(pose,t,seed)
            row,folder=base[key]
            trial,other=candidate[key]
            a,b=readback.read(folder),readback.read(other)
            mask &= a["active"] & b["active"] & (a["material"]==b["material"]) & (a["depth"]==b["depth"])
            raw.append(a["raw"][...,:3].astype(np.float32)/row["signal"]["exposure"])
            budget.append(b["raw"][...,:3].astype(np.float32)/trial["signal"]["exposure"])
            filtered.append(b["history"][...,:3].astype(np.float32)/trial["signal"]["exposure"])
        raw,filtered,budget=map(np.stack,(raw,filtered,budget))
        controls=result[f"{pose}-{t}"]={"coat":metrics.linear(raw,filtered,mask),
                                         "local":metrics.linear(budget,filtered,mask)}
        for n in FOCUS:
            xx,yy,w,h=(reference.REGIONS if pose=="fixed" else reference.TOUR)[n]
            controls[n]=metrics.linear(raw,filtered,mask&(x>=xx)&(x<xx+w)&(y>=yy)&(y<yy+h))
    return result


def grade(fixed,moving,hdr):
    # Repeat the prior 24 checks without changing the previous masks or windows.
    compatible={s:{**q,"hybrid":q["filtered"]} for s,q in fixed.items()}
    legacy={k:dict(modes={**v["modes"],"hybrid":v["modes"]["filtered"]}) for k,v in moving.items()}
    checks=reference.grade(compatible,dict(regions=legacy))["checks"]
    require(len(checks)==24,"Unexpected prior acceptance recipe")
    for seed,q in fixed.items():
        for n in reference.REGIONS:
            checks[f"{seed}-{n}-static"]=q["filtered"][n]["mae"]<=q["raw"][n]["mae"]+1
    for n in FOCUS:
        a=moving[n]["modes"]
        checks[n+"NoiseDrop"]=a["filtered"]["flickerRMS"]<=.75*a["raw"]["flickerRMS"]
    for n in EDGE:
        a=moving[n]["modes"]
        gain=a["raw"].get("crossSeedGradientGain")
        checks[n+"Detail"]=gain is not None and gain>0 and a["filtered"].get("crossSeedGradientGain",0)>=.9*gain
    for key,row in hdr.items():
        signal=row["coat"]
        checks[key+"Linear"]=abs(signal["biasY"])<=.01+.05*signal["raw"]["meanY"]
        checks[key+"Noise"]=signal["filtered"]["noiseRMS"]<=.75*signal["raw"]["noiseRMS"]
    return dict(passed=all(checks.values()),checks=checks,exceptions=[k for k,v in checks.items() if not v])


def run(tag,base,trial):
    root=destination(tag)
    files=[Path(__file__).resolve(),Path(evidence.__file__),Path(metrics.__file__),Path(alignment.__file__),
           HYBRID/"analyze.py",HYBRID/"planes.py",HERE.parent/"Coat/capture.py",HERE.parent/"compare.py"]
    pins={p:digest(p) for p in files}
    baseline,x=group(base,pins)
    test,y=group(trial,pins,current=True)
    require(baseline["suite"]==test["suite"]=="quality" and baseline["mode"]==0 and
            baseline["samples"]==16 and not baseline["adaptive"] and test["mode"] in (1,2,3) and
            set(x)==set(y) and all(test[k]==baseline[k] for k in ("backend","commit","build")),
            "Mixed build, arm, seed range or sensor")
    suffix={"dx12":"dx","vulkan":"vk"}[test["backend"]]
    root.mkdir()
    report=dict(schema=SCHEMA,passed=False,base=base,trial=trial,backend=test["backend"],pairs={})
    try:
        paths=original(suffix,pins,x)
        for key,entry in y.items():
            report["pairs"][entry[0]["name"]]=pair(x[key],entry,test["samples"]==16 and not test["adaptive"])
            paths[key]["filtered"]=entry[1]
        for seed in SEEDS:
            full=track(y["move",120,seed][1],y["move",120,seed][0])
            held=track(y["hold",120,seed][1],y["hold",120,seed][0])
            require(all(track(y["move",t,seed][1],y["move",t,seed][0])==full[:t] for t in TICKS)
                    and held[-1]==full[-1] and len({r[33:36] for r in held})==1 and
                    len({r[33:36] for r in full[-3:]})==3,"Unpaired temporal or held endpoint")
        report["fixed"]=fixed_measures(paths,pins)
        report["moving"]=moving_measures(paths)
        report["hdr"]=hdr_measures(x,y)
        report["quality"]=grade(report["fixed"],report["moving"],report["hdr"])
        report["work"]={k:{n:sum(r["signal"][n] for r in doc["runs"])
                           for n in ("active","proposals","rays","reduced","reuse","clamped")}
                        for k,doc in (("raw",baseline),("filtered",test))}
        verify(pins)
        report.update(passed=True,pins={str(p):v for p,v in pins.items()})
        print(test["backend"],trial,"exceptions",report["quality"]["exceptions"],"secondary rays",
              report["work"]["filtered"]["rays"])
    finally:
        write_json(root/"result.json",report)


if __name__=="__main__":
    cli=argparse.ArgumentParser(description=__doc__)
    cli.add_argument("tag")
    cli.add_argument("--base",required=True)
    cli.add_argument("--trial",required=True)
    run(**vars(cli.parse_args()))
