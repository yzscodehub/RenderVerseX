"""Expose verified full-resolution linear layers and a local HTML comparison."""
import argparse
import json
from pathlib import Path

import numpy as np
from PIL import Image

from compare import LUMA, bound, display
from run import (FULL, HERE, HOME, LAYERS, REGIONS, ROOT, SEEDS, destination, digest,
                 film, require, verify, write_json)

PAGE=ROOT/"ArchitectureReview/RoomReference.html"
TEMPLATE=HERE/"viewer.in.html"
NAMES={"leftGloss":"左窗下的反光","rightGloss":"右窗下的反光","wood":"普通木纹","ceiling":"天花板",
       "sofa":"沙发","hearth":"炉台后沿","mirror":"镜面","window":"窗格","glass":"桌上器皿"}


def png(path,image):
    require(image.dtype==np.uint8 and image.shape==(1440,2560,3),"Wrong preview extent")
    with path.open("xb") as stream:
        Image.fromarray(image).save(stream,"PNG",compress_level=4)
    with Image.open(path) as check:
        require(np.array_equal(np.asarray(check),image),"PNG failed its lossless check")


def pfm(path,frame):
    require(frame.dtype==np.float32 and frame.ndim==3 and frame.shape[2]==3 and
            np.isfinite(frame).all() and frame.min()>=0,"Invalid film")
    h,w,_=frame.shape
    header=f"PF\n{w} {h}\n-1.0\n".encode("ascii")
    with path.open("xb") as fp:
        fp.write(header)
        fp.write(frame[::-1].astype("<f4",copy=False).tobytes())
    raw=np.memmap(path,dtype="<f4",mode="r",offset=len(header),shape=frame.shape)
    require(np.array_equal(raw[::-1],frame),"Linear PFM verification failed")


def publish(folder,films,comparison):
    # AOVs remain in radiance space until after grouping. Avoid retaining
    # several full-sized double-precision images at the same time.
    linear=np.zeros((1440,2560,3),np.float32)
    for i,name in enumerate(LAYERS):
        channel=sum(f["color"][:,:,i].astype(np.float64) for f in films)*.5
        radiance=channel.astype(np.float32)
        pfm(folder/(name+".pfm"),radiance)
        linear+=radiance
        if name=="diffuseDirect":
            diffuse=channel
        elif name=="diffuseIndirect":
            png(folder/"diffuse.png",display(diffuse+channel))
        elif name in ("glossy","glass"):
            png(folder/(name+".png"),display(radiance))
    pfm(folder/"beauty.pfm",linear)
    rendered=display(linear)
    png(folder/"cpu.png",rendered)
    seed_luma=[display(f["color"].sum(axis=2,dtype=np.float64))@LUMA for f in films]
    error=np.clip(np.rint(4*np.abs(seed_luma[0]-seed_luma[1])),0,255).astype(np.uint8)
    png(folder/"error.png",np.repeat(error[:,:,None],3,axis=2))
    original={}
    for mode in ("ssr","ray"):
        path=Path(comparison["displayPaths"]["dx12-"+mode])
        require(digest(path)==comparison["pins"][str(path)],"Original image unbound")
        with Image.open(path) as im:
            original[mode]=np.asarray(im.convert("RGB"))
        png(folder/(mode+".png"),original[mode])
    regions=[]
    for k,rect in REGIONS.items():
        x,y,w,h=rect
        def metric(a):
            return float((a[y:y+h,x:x+w]@LUMA).mean())
        src=comparison["regions"][k]
        values=dict(id=k,name=NAMES[k],rect=rect,cpuY=metric(rendered),ssrY=metric(original["ssr"]),
                    rayY=metric(original["ray"]),relativeSE=src["wide"]["relativeSE"],hdr=src["hdr"],
                    depthDeltaY=src["depthDeltaY"])
        require(tuple(src["rect"])==rect and abs(values["cpuY"]-src["wide"]["cpuY"])<.01 and
                abs(values["ssrY"]-src["display"]["dx12-ssr"])<.001 and
                abs(values["rayY"]-src["display"]["dx12-ray"])<.001,"Unmatched region "+k)
        regions.append(values)
    return regions


def main(tag,input):
    path=destination(tag)
    require(Path(input).name==input and input not in ("..","."),"Unknown comparison")
    pins={p:digest(p) for p in (Path(__file__).resolve(),TEMPLATE,HERE/"compare.py",HERE/"run.py")}
    evidence=HOME/input/"result.json"
    doc=bound(evidence,pins)
    require(doc["passed"] and doc["schema"]=="RVX.PathReference.Comparison.v1" and
            doc["pairedSPP"]==256 and doc["regionSPP"]==1024 and set(doc["regions"])==set(NAMES),
            "A complete high-sample comparison is required")
    capture=HOME/doc["capture"]
    record=bound(capture/"result.json",pins)
    verify(doc["pins"])
    films=[film(capture/record["images"]["full-"+str(seed)]["path"],FULL) for seed in SEEDS]
    path.mkdir()
    directory=path/"images"
    directory.mkdir()
    regions=publish(directory,films,doc)
    files={p.name:digest(p) for p in directory.iterdir()}
    require(len(files)==13,"Unexpected film inventory")
    links={p.stem:"../"+p.relative_to(ROOT).as_posix() for p in directory.glob("*.png")}
    data=dict(images=links,spp=doc["pairedSPP"],depth=doc["depth"],regions=regions,patchSPP=doc["regionSPP"],
              evidence="../"+evidence.relative_to(ROOT).as_posix())
    text=TEMPLATE.read_text(encoding="utf8")
    require(text.count("{{REFERENCE_DATA}}")==1,"Invalid report template")
    payload=json.dumps(data,ensure_ascii=False,allow_nan=False,separators=(",",":")).replace("<","\\u003c")
    rendered=text.replace("{{REFERENCE_DATA}}",payload)
    verify(pins)
    verify(doc["pins"])
    # Replays keep an existing reviewed report intact.
    target=PAGE if not PAGE.exists() else path/"preview.html"
    if target!=PAGE:
        rendered=rendered.replace("../build/Reference/","../").replace('href="RoomReference.md"',
            'href="../../../ArchitectureReview/RoomReference.md"').replace('href="RoomFinish.html"',
            'href="../../../ArchitectureReview/RoomFinish.html"').replace('href="VirtualGeometryGI.md"',
            'href="../../../ArchitectureReview/VirtualGeometryGI.md"')
    with target.open("x",encoding="utf8",newline="\n") as out:
        out.write(rendered)
    write_json(path/"result.json",dict(schema="RVX.PathReference.Display.v1",passed=True,
               html=str(target),sha256=digest(target),files=files,pins={str(k):h for k,h in pins.items()}))
    print("Verified six PFM layers, seven PNG comparisons and",target)


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--input",required=True)
    main(**vars(parser.parse_args()))
