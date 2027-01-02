"""Measure the CPU film in radiance units and compare matched display controls separately."""
import argparse
import json
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "Scripts"))
from render_evidence import load_index


import numpy as np
from PIL import Image

from run import (DEPTH, FULL, HERE, HOME, LAYERS, PACKAGE, REGIONS, ROOT, SEEDS, assets, destination,
                 digest, film, read, require, verify, write_json)

LUMA=np.array([.2126,.7152,.0722])
REFERENCE=ROOT/"assets/models/grey-white-room/reference/TungstenRender.png"
GALLERY=ROOT/"build/G3/room-fix-accept/result.json"
TUNGSTEN="67856bd4405d0dc16157acb852cb4b94a0a7a2dd84b86b8a66d3c77923b5606a"


def bound(path,pins):
    feature = load_index(ROOT)
    matches=[e for e in feature["evidence"] if e.get("artifact")==path.relative_to(ROOT).as_posix()
             and e["result"]=="passed" and e["exitCode"]==0 and e["artifactSha256"]==digest(path)]
    require(len(matches)==1 and path.resolve(strict=True)==path,"Unbound measurement "+str(path))
    pins[path]=matches[0]["artifactSha256"]
    return read(path)


def exposure(ev):
    return np.exp2(-float(ev))/1.2


def display(rgb,ev=1.):
    x=np.asarray(rgb,dtype=np.float64)*exposure(ev)
    require(np.isfinite(x).all() and x.min()>=0,"Invalid scene radiance")
    ldr=np.clip((x*(2.51*x+.03))/(x*(2.43*x+.59)+.14),0,1)
    return np.rint(255*ldr**(1/2.2)).astype(np.uint8)


def reference_images(pins):
    gallery=bound(GALLERY,pins)
    require(gallery["status"]=="measured" and digest(REFERENCE)==TUNGSTEN,"Unverified reference")
    pins[REFERENCE]=TUNGSTEN
    ids={a["id"]:a["contentIdentity"]["digest"] for a in read(PACKAGE/"catalog.json")["assets"]}
    result={}
    for api in ("dx12","vulkan"):
        group=gallery["backends"][api]
        view,=[v for v in group["views"] if v["moving"] is False]
        for mode,record in (("ssr",view["after"]),("ray",group["lit"])):
            name=ROOT/record["image"]
            metadata=name.with_suffix(".json")
            for file in (name,metadata):
                pins[file]=gallery["pins"][file.relative_to(ROOT).as_posix()]
                require(digest(file)==pins[file],"Changed native capture")
            s=read(metadata)
            v=s["visualContractReceipt"]
            d=s["renderDiagnostics"]
            require(s["pass"] and s["backend"]==api and s["showcaseProfile"]=="cinematic" and
                    (s["width"],s["height"])==(2560,1440) and not s.get("showcaseTour") and
                    v["satisfied"] and v["cameraBookmarkId"]=="hero" and v["captureTick"]==120 and
                    v["deterministicSeed"]==2603 and v["manifestContentSha256"]==pins[PACKAGE/"renderverse-samples.json"]
                    and {a["id"]:a["observedContentIdentity"]["digest"] for a in s["assets"]}==ids and
                    d["diffuseGICompleted"] and not d["diffuseGIInvalidSamples"] and
                    (d["litReflectionRays"]>0)==(mode=="ray"),"Unmatched static camera, assets or transport")
            result[api+"-"+mode]=name
    return result


def pair(first,second,spp):
    require(first.shape==second.shape and all(np.array_equal(first[k],second[k])
            for k in ("mesh","material","depth")),"Changed center samples")
    # Independent seeds. The area uncertainty uses per-pixel within-run
    # sample variance and assumes independent streams, not independent surfaces.
    a=first["color"].astype(np.float64)
    b=second["color"].astype(np.float64)
    rgb=(a+b)*.5
    y=rgb.sum(axis=2)@LUMA
    noise=np.abs((a-b).sum(axis=2)@LUMA)
    channels=(rgb@LUMA).mean(axis=(0,1))
    require(np.isfinite(y).all() and np.isclose(channels.sum(),y.mean(),atol=1e-8),"Layer sum failed")
    variance=(first["variance"].astype(np.float64)+second["variance"])/(4*spp)
    se=float(np.sqrt(variance.sum())/y.size)
    return dict(linearY=float(y.mean()),layers=dict(zip(LAYERS,map(float,channels),strict=True)),
                seedMeanAbsDelta=float(noise.mean()),meanSE=se,relativeSE=se/max(1.e-12,float(y.mean())),
                cpuY=float((display(rgb.sum(axis=2))@LUMA).mean()))


def load_frame(doc,source,key,rect,spp,seed,pins,depth=DEPTH):
    info=doc["images"][key]
    path=source/info["path"]
    require(path.resolve(strict=True)==path and path.parent==source and path.name==key+".bin" and
            info["seed"]==seed and info["spp"]==spp and info["depth"]==depth and tuple(info["rect"])==rect and
            digest(path)==info["sha256"],"Unmatched sample, crop, depth or payload")
    pins[path]=info["sha256"]
    return film(path,rect)


def region_stats(primary,rt,rect,peer=None):
    x,y,w,h=rect
    # Stable opaque sites only. The sensor center and raster jitter are not
    # identical, so exclude edges and nonmatching world-space depths.
    rows,cols=np.mgrid[2:1440:4,2:2560:4]
    use=(cols>=x)&(cols<x+w)&(rows>=y)&(rows<y+h)
    r,c=rows[use],cols[use]
    a=primary[r,c]
    distance=rt["distance"][use]
    ok=(a["depth"]>0)&~np.isin(a["material"],(12,16))&(distance>0)&(np.abs(a["depth"]-distance)<.01*a["depth"])
    if peer is not None:
        adjacent=peer["distance"][use]
        ok&=(adjacent>0)&(np.abs(a["depth"]-adjacent)<.01*a["depth"])
    for dy in (-1,0,1):
        for dx in (-1,0,1):
            other=primary[r+dy,c+dx]
            ok&=(other["mesh"]==a["mesh"])&(other["material"]==a["material"])&(
                np.abs(a["depth"]-other["depth"])<.01*a["depth"])
    report=dict(total=int(use.sum()),matched=int(ok.sum()),available=bool(ok.any()))
    if ok.any():
        gpu=rt["rgb"][use][ok].astype(np.float64)@LUMA
        cpu=rt["cpu"][ok]
        report.update(gpuY=float(gpu.mean()),cpuY=float(cpu.mean()),bias=float((gpu-cpu).mean()),
                      meanAbsDelta=float(np.abs(gpu-cpu).mean()))
        if "variance" in rt:
            se=float(np.sqrt(rt["variance"][ok].sum())/cpu.size)
            report.update(meanSE=se,relativeSE=se/max(1.e-12,float(cpu.mean())))
        if "postGI" in rt:
            before=rt["postGI"][use][ok]@LUMA
            old=rt["baseline"][use][ok]@LUMA
            # Subtract the selected baseline once. This is an inferred residual,
            # not an additional independently recorded radiance buffer.
            residual=before-old
            report.update(originalSelectedY=float(old.mean()),remainingY=float(residual.mean()),
                          resolvedSelectedY=float((gpu-residual).mean()),
                          cpuFirstGlossyY=float(rt["cpuGloss"][ok].mean()),
                          cpuFirstDiffuseY=float(rt["cpuDiffuse"][ok].mean()))
    return report


def stages(api,camera,pins):
    where=HOME/("ref-hdr-"+api)
    doc=bound(where/"result.json",pins)
    require(doc["schema"]=="RVX.PathReference.Stages.v1" and doc["passed"] and doc["backend"]==api and
            doc["camera"]==camera and abs(doc["preExposure"]-exposure(1))<1.e-6,"Unaligned HDR input")
    for name,h in doc["files"].items():
        file=where/name
        require(file.resolve(strict=True)==file and file.is_relative_to(where),"Stage data outside run")
        pins[file]=h
    verify({where/n:h for n,h in doc["files"].items()})
    rgb=np.load(where/"postSSR.npy",allow_pickle=False)
    distance=np.load(where/"distance.npy",allow_pickle=False)
    require(rgb.shape==(360,640,3) and distance.shape==(360,640) and np.isfinite(rgb).all()
            and np.isfinite(distance).all(),"Invalid staged buffers")
    raw=where/doc["sourceFolder"]/"retrace.bin"
    require(raw.relative_to(where).as_posix() in doc["files"] and
            raw.stat().st_size==280+360*640*64,"Expected bound side-readback")
    sampled=np.memmap(raw,offset=280,mode="r",dtype="<f2",shape=(360,640,32))
    def hdr(offset):
        return sampled[:,:,offset:offset+3].astype(np.float32)/np.float32(doc["preExposure"])
    require(np.array_equal(hdr(24),rgb),"Post-SSR input mismatch")
    return dict(rgb=rgb,distance=distance,postGI=hdr(20),baseline=hdr(28))


def main(tag,input,hdr):
    root=destination(tag)
    require(Path(input).name==input and input not in ("..","."),"Invalid capture tag")
    source=HOME/input
    camera,pins=assets()
    pins.update({p:digest(p) for p in (Path(__file__).resolve(),HERE/"run.py",HERE/"build_ref.py")})
    doc=bound(source/"result.json",pins)
    require(doc["passed"] and doc["camera"]==camera and doc["layers"]==LAYERS and
            doc["mode"] in ("room","fine"),"Wrong capture")
    fine=doc["mode"]=="fine"
    require(hdr==fine,"Final comparison needs both hardware HDR controls")
    verify(doc["pins"])
    pairs=reference_images(pins)
    images={k:np.asarray(Image.open(p).convert("RGB")) for k,p in pairs.items()}
    offline=np.asarray(Image.open(REFERENCE).convert("RGB"))
    require(offline.shape==(720,1280,3) and all(v.shape==(1440,2560,3)for v in images.values()),"Extent drift")
    # Match the covered area of odd crop boundaries in the half-resolution external reference.
    offline=np.repeat(np.repeat(offline,2,axis=0),2,axis=1)
    stages_by_api={api:stages(api,camera,pins) for api in ("dx12","vulkan")} if hdr else {}
    full_spp,region_spp=(128,512) if fine else (16,256)
    full=[load_frame(doc,source,"full-"+str(s),FULL,full_spp,s,pins) for s in SEEDS]
    require(all(np.array_equal(full[0][k],full[1][k]) for k in ("mesh","material","depth")),"Different geometry")
    regions={}
    for name,rect in REGIONS.items():
        x,y,w,h=rect
        data=[load_frame(doc,source,name+"-"+str(s),rect,region_spp,s,pins) for s in SEEDS]
        sl=np.s_[y:y+h,x:x+w]
        low=[i[sl] for i in full]
        require(all(np.array_equal(low[0][k],data[0][k]) for k in ("mesh","material","depth")),"Crop shifted")
        hi=pair(*data,region_spp)
        regions[name]=dict(rect=rect,wide=pair(*low,full_spp),patch=hi,
                           display={k:float((v[sl]@LUMA).mean()) for k,v in images.items()},
                           externalY=float((offline[sl]@LUMA).mean()),hdr={})
        if fine:
            deep=[load_frame(doc,source,"deep-"+name+"-"+str(s),rect,128,s,pins,16) for s in SEEDS]
            require(all(np.array_equal(deep[0][field],low[0][field]) for field in ("mesh","material","depth")),
                    "Depth control changed camera or geometry")
            regions[name]["deep"]=pair(*deep,128)
            regions[name]["depthDeltaY"]=regions[name]["deep"]["linearY"]-regions[name]["wide"]["linearY"]
            rows,cols=np.mgrid[2:1440:4,2:2560:4]
            sites=(cols>=x)&(cols<x+w)&(rows>=y)&(rows<y+h)
            layers=sum(layer["color"][rows[sites]-y,cols[sites]-x].astype(np.float64)for layer in data)*.5
            variance=sum(layer["variance"][rows[sites]-y,cols[sites]-x].astype(np.float64)
                         for layer in data)/(4*region_spp)
            for api,rt in stages_by_api.items():
                peer=stages_by_api["vulkan" if api=="dx12" else "dx12"]
                regions[name]["hdr"][api]=region_stats(full[0],dict(rt,cpu=layers.sum(axis=1)@LUMA,variance=variance,
                    cpuGloss=layers[:,3]@LUMA,cpuDiffuse=layers[:,1:3].sum(axis=1)@LUMA),rect,peer)
            if name in ("leftGloss","rightGloss","ceiling","sofa","wood","mirror","hearth"):
                stats=regions[name]["hdr"]["dx12"]
                require(stats["matched"]>=.60*stats["total"],"Insufficient opaque depth overlap: "+name)
        print(name,"CPU linear",round(hi["linearY"],4),"SE",round(hi["meanSE"],5),"preview",
              round(hi["cpuY"],1),"SSR",round(regions[name]["display"]["dx12-ssr"],1),flush=True)
    verify(pins)
    root.mkdir()
    write_json(root/"result.json",dict(schema="RVX.PathReference.Comparison.v1",passed=True,regions=regions,
               capture=input,pairedSPP=full_spp*2,regionSPP=region_spp*2,depth=DEPTH,camera=camera,
               displayPaths={k:str(p) for k,p in pairs.items()},pins={str(p):h for p,h in pins.items()},
               scope="Display RGB is descriptive. Dual API, 3x3 interior depth support is approximate, no GPU IDs. "
                     "External material conversion and tone transforms can differ."))


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--input",required=True)
    parser.add_argument("--hdr",action="store_true")
    main(**vars(parser.parse_args()))
