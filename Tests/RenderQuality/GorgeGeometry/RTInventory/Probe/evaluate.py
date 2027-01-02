"""Evaluate spatial sampling on the same Gorge Direct trajectory and full-resolution guides."""
import argparse
import os
from pathlib import Path
import re
import shutil
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[5] / "Scripts"))
from render_evidence import load_index


import numpy as np

HERE=Path(__file__).resolve().parent
sys.path.insert(0,str(HERE.parent/"AlphaHit"))
import paired
from paired import HOME,ROOT,bench,combo,digest,gorge,inventory,live,require,read,retention,verify_pins,write

SCHEMA="RVX.Gorge.ProbeComparison.v1"
LIMITS=dict(mae=1.,p95=4,p99=12,largeFraction=.001,maxBias=.5)


def errors(before,after):
    require(before.shape==after.shape and before.ndim==3 and min(before.shape[:2])>=2 and before.shape[2]==3 and
            before.dtype==after.dtype==np.uint8,"Expected two RGB8 images at the same resolution")
    diff=after.astype(np.int16)-before
    absolute=np.abs(diff)
    worst=absolute.max(axis=2)
    mean=diff.mean(axis=(0,1),dtype=np.float64)
    # Edge classification uses only the unmodified full-density image.
    luma=(before.astype(np.int32)@np.array([54,183,19],np.int32))>>8
    edge=np.zeros_like(luma,dtype=bool)
    for axis in (0,1):
        boundary=np.abs(np.diff(luma,axis=axis))>=12
        if axis==0:
            edge[:-1]|=boundary
            edge[1:]|=boundary
        else:
            edge[:,:-1]|=boundary
            edge[:,1:]|=boundary
    controls=dict(mae=float(absolute.mean()),p95=float(np.percentile(worst,95)),
                  p99=float(np.percentile(worst,99)),largeFraction=float(np.mean(worst>32)),
                  maxBias=float(np.abs(mean).max()))
    passes={k:v<=LIMITS[k] for k,v in controls.items()}
    return dict(values=controls,passed=all(passes.values()),gates=passes,meanRGB=mean.tolist(),
                maxChannel=int(worst.max()),outliers=int((worst>32).sum()),pixels=int(worst.size),
                edgePixels=int(edge.sum()),edgeMae=float(absolute[edge].mean()) if edge.any() else None,
                smoothMae=float(absolute[~edge].mean()) if not edge.all() else None)


def check_scene(rows):
    # Unlike a GI on/off test, two valid sampling estimators may agree exactly.
    require([r["tick"] for r in rows]==combo.TICKS,"Missing matched probe window")
    for row in rows:
        require(not row["sceneDifferences"] and all(row[k] for k in (
            "matrixExact","layersExact","csmExact","velocityExact","attachmentsExact","geometryWorkExact")) and
            row["color"]["afterRange"]>16,"Changed raster evidence, work or empty image")
        row["matchedWork"]=True


def optical(root,result):
    old,new=result["runs"]
    rows=result["frames"]=combo.compare_frames(root,old,new)
    check_scene(rows)
    require(any(row["savedMainTriangles"]>0 for row in rows),"Unexercised live clusters")
    a,b=old["transport"],new["transport"]
    require(0<b["gi"]["rays"]<a["gi"]["rays"] and a["gi"]["history"] and b["gi"]["history"],
            "No measured ray reduction on the captured tick")
    for x,y in zip(a["probes"],b["probes"],strict=True):
        require(all(x[k]==y[k] for k in ("metadataSha256","addressSha256","landscape","bytes")),
                "Changes outside sampling")
    result["lastRayFraction"]=b["gi"]["rays"]/a["gi"]["rays"]
    previous=None
    for row,fa,fb in zip(rows,old["window"],new["window"],strict=True):
        def pixels(arm,frame):
            blob=(root/arm["tag"]/frame["image"]).read_bytes()
            return np.frombuffer(blob,np.uint8,offset=len(gorge.stock_control.PPM_HEADER)).reshape(1440,2560,3)
        src,trial=pixels(old,fa),pixels(new,fb)
        row["error"]=errors(src,trial)
        delta=trial.astype(np.int16)-src
        if previous is not None:
            residual=np.abs(delta-previous)
            row["temporal"]=dict(meanAbsRGB=float(residual.mean()),maxChannel=int(residual.max()),
                                 p99=float(np.percentile(residual.max(axis=2),99)))
        previous=delta
        print(row["tick"],row["error"]["values"],flush=True)
    result["quality"]=all(r["error"]["passed"] for r in rows)


def proof_valid(evidence):
    require(evidence["schema"]==SCHEMA and evidence["passed"] and evidence["quality"] is True and
            evidence["mode"]=="capture" and evidence["limits"]==LIMITS and 0<evidence["lastRayFraction"]<1 and
            [r["tick"] for r in evidence["frames"]]==combo.TICKS and
            all(r["matchedWork"] and r["error"]["passed"] and
                all(r["error"]["values"][k]<=v for k,v in LIMITS.items()) for r in evidence["frames"]),
            "Timing requires the exact matched quality window")


def program_change(stock,trial):
    changed={n:h for n,h in trial.items() if stock.get(n)!=h}
    require(len(changed)==2 and set(stock)==set(trial) and
            all(re.fullmatch(r"DX12/[0-9a-f]{16}[.]rvxshader",k) for k in changed),"Unexpected package change")
    return changed


def stage(root,paths,expected,source):
    dest=root/"Shaders"
    require(dest.resolve(strict=True)==dest and dest.parent.parent==HOME and
            inventory(dest)==paths and inventory(source)==expected,"Changed source or staging path")
    if paths!=expected:
        for key,value in program_change(paths,expected).items():
            target=dest/key
            require(target.resolve(strict=True)==target and target.stat().st_nlink==1 and target.is_file()
                    and digest(source/key)==value,"Not a private shader copy")
            shutil.copyfile(source/key,target)
    require(inventory(dest)==expected,"Wrong shader stage")
    return dest


def timed(runs,work,shapes):
    require([v["choice"] for v in runs]==["full","sparse","sparse","full"],"Missing reverse order")
    ref=runs[0]
    for row in runs:
        require(row["fingerprint"]==ref["fingerprint"] and row["routeHash"]==ref["routeHash"] and
                row["packing"]["populationSha256"]==ref["packing"]["populationSha256"] and
                row["measured"]["timestampFrequency"]==ref["measured"]["timestampFrequency"] and
                row["gi"]["historyCommitted"] and row["gi"]["historySampled"],"Changed timing input")
    pairs=[]
    for left,right in ((0,1),(3,2)):
        x,y=runs[left],runs[right]
        diff=bench.differences(work[left],work[right])
        require(not any(v for k,v in diff.items() if k not in bench.GPU_SCENE) and
                x["gi"]["tick"]==y["gi"]["tick"] and 0<y["gi"]["rays"]<x["gi"]["rays"],
                "Different raster workload or GI timing")
        row=live.clusters.compare_pair("full-first" if left==0 else "sparse-first",x,y)
        row.update(workDifferences=diff,submittedSliceDifferences=sum(l!=r for l,r in
                   zip(shapes[left],shapes[right],strict=True)),rayFraction=y["gi"]["rays"]/x["gi"]["rays"])
        pairs.append(row)
    return pairs


def main(tag,host,cook,archive,mode,proof=None):
    labels=[tag,host,cook,archive]+([proof] if proof else [])
    require(__debug__ and Path.cwd().resolve()==ROOT and HOME.resolve(strict=True)==HOME and
            len(labels)==len(set(labels)) and all(re.fullmatch("[a-z][a-z0-9-]{0,32}",s) for s in labels) and
            bool(proof)==(mode=="benchmark"),"Independent tags and an optical control required")
    root=HOME/tag
    require(not os.path.lexists(root),"Use a new tag")
    root.mkdir()
    commit=gorge.revision()
    result=dict(schema=SCHEMA,mode=mode,cook=cook,commit=commit,passed=False,runs=[],proofs={},limits=LIMITS,
                scope="Three matched optical frames against 1 spp. No physical or long-term motion quality claim.")
    try:
        if proof:
            src,exe,stock,pins,location=bench.setup(host,archive,"journal-route",commit,result)
        else:
            src,exe,stock,pins,location=retention.setup(host,archive)
        entries = load_index(ROOT)["evidence"]
        recipe=bench.receipt(entries,cook,pins)
        pack=HOME/cook/"Shaders"
        require(pack.resolve(strict=True)==pack and recipe["schema"]=="RVX.Gorge.ProbeCook.v1" and
                recipe["passed"] and recipe["status"]=="measured" and recipe["stock"]==inventory(stock) and
                recipe["shaders"]==inventory(pack) and recipe["changed"]==program_change(recipe["stock"],recipe["shaders"]),
                "Unverified paired shader set")
        result["changed"]=recipe["changed"]
        if proof:
            doc=bench.receipt(entries,proof,pins)
            proof_valid(doc)
            require(all(doc[k]==result[k] for k in ("changed","commit","cook")),"Unmatched capture and timing")
            result["proofs"][proof]=pins[HOME/proof/"result.json"]
        for file,checksum in recipe["pins"].items():
            require(pins.setdefault(ROOT/file,checksum)==checksum,"Mixed shader and renderer source")
        for path in (Path(__file__).resolve(),Path(paired.__file__),Path(bench.__file__),Path(retention.__file__)):
            paired.bind(pins,path,digest(path))
        if proof:
            result["commonInputCount"]=paired.shared_capture(doc,pins)
        verify_pins(pins)
        result["pins"]={str(k):v for k,v in pins.items()}
        shutil.copytree(stock,root/"Shaders")
        previous=recipe["stock"]
        work,shapes=[],[]
        order=["full","sparse","sparse","full"] if proof else ["full","sparse"]
        for i,choice in enumerate(order,1):
            expected=recipe["stock" if choice=="full" else "shaders"]
            target=stage(root,previous,expected,stock if choice=="full" else pack)
            previous=expected
            item=dict(tag=f"{i:02d}-{choice}",choice=choice,condition="stream-retain")
            result["runs"].append(item)
            inputs=(src,exe,target,{**pins,**{target/k:v for k,v in expected.items()}},location)
            if proof:
                w,s=bench.run(root,item,inputs,commit)
                work.append(w)
                shapes.append(s)
                print(item["tag"],item["metrics"],flush=True)
            else:
                paired.capture(root,item,inputs,commit)
            verify_pins(inputs[3])
            require(inventory(target)==expected,"Staged package changed during launch")
        if proof:
            result["pairs"]=timed(result["runs"],work,shapes)
        else:
            optical(root,result)
        verify_pins(pins)
        require(gorge.revision()==commit and inventory(pack)==recipe["shaders"] and
                all(inventory(root/r["tag"])==r["files"] for r in result["runs"]),"Changed inputs")
        # 'passed' covers evidence collection. Only 'quality' authorizes a timing comparison.
        result["passed"]=True
    except Exception as exc:
        result["error"]=f"{type(exc).__name__}: {exc}"
        raise
    finally:
        write(root/"result.json",result)


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--host",required=True)
    parser.add_argument("--cook",required=True)
    parser.add_argument("--archive",required=True)
    parser.add_argument("--mode",choices=("capture","benchmark"),required=True)
    parser.add_argument("--proof")
    main(**vars(parser.parse_args()))
