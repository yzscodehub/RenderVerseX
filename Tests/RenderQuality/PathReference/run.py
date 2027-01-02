"""Run CPU-only, paired full-frame and high-sample room region checks."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import time

import numpy as np

from build_ref import EXE, HERE, HOME, ROOT, STOCK, TREE, destination, digest, require, verify, write_json

PACKAGE=STOCK.parent/"Assets/AuthoredLivingRoomCooked"
CATALOG="53146fe39a9d444e2193d7c3c37cc9925e088ce4888378087d71c5c920816bc3"
MANIFEST="922493ceff34e95b84d311831f89ba58a2615b71a3513543ec9f99398994343a"
FILM=np.dtype([("color","<f4",(5,3)),("variance","<f4"),("depth","<f4"),("mesh","<u4"),
               ("material","<u4"),("segments","<u4")])
LAYERS=["background","diffuseDirect","diffuseIndirect","glossy","glass"]
# Half-open regions in the 2K Hero sensor. Fixed before rendering.
REGIONS={"leftGloss":(1100,1130,144,128),"rightGloss":(1610,1130,126,144),
         "wood":(650,1210,160,140),"ceiling":(1060,44,220,94),"sofa":(2060,963,186,102),
         "hearth":(790,1042,85,5),"mirror":(764,416,82,172),"window":(1166,502,128,190),
         "glass":(1340,785,140,78)}
SEEDS=(2603,2617)
DEPTH=8
FULL=(0,0,2560,1440)


def read(path):
    return json.loads(path.read_text(encoding="utf-8-sig"))


def assets():
    catalog=PACKAGE/"catalog.json"
    manifest=PACKAGE/"renderverse-samples.json"
    require(PACKAGE.resolve(strict=True)==PACKAGE and digest(catalog)==CATALOG and digest(manifest)==MANIFEST,
            "This control requires the verified Release room manifest and Cooked catalog")
    pins={catalog:CATALOG,manifest:MANIFEST}
    doc=read(catalog)
    recorded=set()
    for asset in doc["assets"]:
        for f in asset["files"]:
            p=PACKAGE/f["path"]
            require(p.resolve(strict=True)==p and p.is_relative_to(PACKAGE/"cooked") and p not in recorded and
                    p.is_file() and p.stat().st_size==f["byteCount"],"Wrong or missing Cooked dependency")
            recorded.add(p)
            pins[p]=f["sha256"]
    require(len(recorded)==31 and recorded=={p for p in (PACKAGE/"cooked").rglob("*") if p.is_file()},
            "Unexpected Cooked package inventory")
    item,=[s for s in read(manifest)["samples"] if s["id"]=="authored-living-room"]
    require(set(item["cookedAssetIds"])=={a["id"] for a in doc["assets"]},"Wrong camera binding")
    camera,=[c for c in item["cameraBookmarks"] if c["id"]=="hero"]
    return camera,pins


def input_files(build):
    proof=read(build/"result.json")
    exe=build/EXE
    require(build.resolve(strict=True)==build and exe.resolve(strict=True)==exe and
            proof["schema"]=="RVX.PathReference.Build.v1" and proof["image"]==EXE and
            not list(build.glob("*.dll")),"Unverified or shadowed executable")
    camera,files=assets()
    files.update({Path(k):h for k,h in proof["sources"].items()})
    files.update({exe:proof["sha256"],build/"result.json":digest(build/"result.json"),
                  Path(__file__).resolve():digest(Path(__file__))})
    files.update({p:digest(p) for p in STOCK.parent.glob("*.dll")})
    verify(files)
    return exe,camera,files


def film(path,rect):
    x,y,w,h=rect
    require(0<=x<x+w<=2560 and 0<=y<y+h<=1440 and FILM.itemsize==80 and path.stat().st_size==w*h*80,
            "Invalid reference extent")
    image=np.memmap(path,mode="r",dtype=FILM,shape=(h,w))
    hit=image["mesh"]!=0xffffffff
    for field in ("color","variance","depth"):
        a=image[field]
        require(np.isfinite(a).all() and a.min()>=0,"Invalid reference "+field)
    require(np.array_equal(hit,image["depth"]>0) and
            np.array_equal(hit,image["material"]!=0xffffffff) and
            np.all(image["mesh"][hit]<65) and np.all(image["material"][hit]<19),
            "Invalid primary hit identity")
    return image


def render(exe,folder,label,camera,rect,spp,seed,threads,depth=DEPTH):
    path=folder/(label+".bin")
    lens=[*camera["position"],*camera["target"],camera["verticalFieldOfViewDegrees"],
          camera["nearPlane"],camera["farPlane"]]
    cmd=list(map(str,[exe,"--room",PACKAGE,path,*rect,spp,seed,threads,depth,*lens]))
    launch(folder,label,cmd)
    result=film(path,rect)
    require(np.min(result["segments"])>=spp and np.max(result["segments"])<=spp*(2*depth+1),
            "Missing or implausible ray population")
    return dict(path=path.name,sha256=digest(path),rect=list(rect),spp=spp,seed=seed,depth=depth,
                threads=threads,segments=int(result["segments"].sum(dtype=np.uint64)),
                centerHits=int(np.count_nonzero(result["depth"])),command=cmd)


def launch(folder,label,cmd):
    env={k:v for k,v in os.environ.items() if not k.upper().startswith("RVX_")}
    env["PATH"]=os.pathsep.join((str(STOCK.parent),str(TREE/"vcpkg_installed/x64-windows/bin"),env["PATH"]))
    print(label,flush=True)
    with (folder/(label+".log")).open("xb") as stream:
        subprocess.run(cmd,cwd=folder,env=env,stdout=stream,stderr=subprocess.STDOUT,check=True,
                       creationflags=subprocess.CREATE_NO_WINDOW|subprocess.BELOW_NORMAL_PRIORITY_CLASS,timeout=3600)


def main(tag,host,mode):
    folder=destination(tag)
    require(host!=tag and Path(host).name==host and host not in (".",".."),"Invalid host")
    exe,camera,pins=input_files(HOME/host)
    folder.mkdir()
    visits={}
    record=dict(schema="RVX.PathReference.Capture.v1",passed=False,mode=mode,images=visits,camera=camera,
                executable=str(exe),layers=LAYERS,pins={str(p):v for p,v in pins.items()},
                source="AuthoredLivingRoomCooked",display="linear radiance, unexposed")
    try:
        start=time.monotonic()
        if mode=="test":
            launch(folder,"self-test",[str(exe),"--self-test"])
            for label,threads in (("single",1),("parallel",8)):
                visits[label]=render(exe,folder,label,camera,(760,360,128,112),8,2603,threads)
            require(visits["single"]["sha256"]==visits["parallel"]["sha256"] and
                    visits["single"]["centerHits"]>10000,"Threading or actual mesh check failed")
        else:
            workers=min(16,max(1,(os.cpu_count() or 2)//2))
            fine=mode=="fine"
            for seed in SEEDS:
                name="full-"+str(seed)
                visits[name]=render(exe,folder,name,camera,FULL,128 if fine else 16,seed,workers)
                require(visits[name]["centerHits"]>3000000,"Unexpected room coverage")
            for label,rect in REGIONS.items():
                for seed in SEEDS:
                    name=label+"-"+str(seed)
                    visits[name]=render(exe,folder,name,camera,rect,512 if fine else 256,seed,workers)
                    if fine:
                        key="deep-"+name
                        visits[key]=render(exe,folder,key,camera,rect,128,seed,workers,16)
        verify(pins)
        record.update(elapsed=time.monotonic()-start,passed=True)
    except Exception as exc:
        record["failure"]=str(exc)
        raise
    finally:
        record["logs"]={p.name:digest(p) for p in folder.glob("*.log")}
        write_json(folder/"result.json",record)
    print("Verified",len(visits),"linear captures",record["elapsed"],"seconds")


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--host",required=True)
    parser.add_argument("--mode",required=True,choices=("test","room","fine"))
    main(**vars(parser.parse_args()))
