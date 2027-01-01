"""Localize repeatability loss on a 4-pixel grid in the moving authored room."""
import argparse
from itertools import combinations
import json
import os
from pathlib import Path
import re
import shutil
import struct
import sys

import numpy as np

HERE = Path(__file__).resolve().parent
sys.path.insert(0,str(HERE.parent))
import measure as lab
from measure import BIN, EXE, HOME, ROOT, TREE, check, finish, inventory, pixels, read, room, sha, write

CAMERA = struct.Struct("<QQ16f16f4f4I")
BLOCK = struct.Struct("<3Q64I")
HEIGHT,WIDTH = 1440,2560
ROWS,COLS = HEIGHT//4,WIDTH//4
PLANE = ("rawGI","filteredGI","deferred","postGI","postSSR","baseline")
FIELDS = ("depth","normal","guide","rawGI","filteredGI","deferred","postGI","postSSR","baseline")


def cameras(raw,frame):
    check(bool(raw) and len(raw)%CAMERA.size==0,"Truncated camera journal")
    records = list(CAMERA.iter_unpack(raw))
    seq = [r[0] for r in records]
    check(all(0<a<b<2**64 for a,b in zip(seq,seq[1:])) and frame in seq,"Unbound or duplicate camera")
    end=seq.index(frame)+1
    selected=records[end-360:end]
    check(len(selected)==360 and [x[1] for x in selected]==list(range(360)) and
          [x[0] for x in selected]==list(range(frame-359,frame+1)),"Missing recorded tour interval")
    check(all(np.isfinite(x[2:38]).all() and x[38:41]==(WIDTH,HEIGHT,4) and x[37]>0 for x in selected),
          "Wrong projection, range, extent or sample count")
    # Use shader input bytes rather than a rounded diagnostic matrix.
    return [raw[i*CAMERA.size+8:(i+1)*CAMERA.size] for i in range(end-360,end)],end-360,len(records)-end


def decode(raw,log,frame):
    check(len(raw)==BLOCK.size+ROWS*COLS*64,"Truncated or foreign stage readback")
    sequence,request,completion,*words=BLOCK.unpack_from(raw)
    markers=[s for s in log.splitlines() if "RVX_RETRACE" in s]
    check(markers==["RVX_RETRACE "+" ".join(map(str,(sequence,request,completion,*words)))] and
          frame==sequence>0 and 0<request<2**64-1 and 0<completion<2**64-1 and
          words==[WIDTH*HEIGHT,0,ROWS*COLS,4]+[0]*60,"Unbound submission or invalid shader samples")
    data=np.frombuffer(raw,offset=BLOCK.size,dtype="<u4").reshape(ROWS,COLS,16)
    half=data.view("<f2")
    planes=dict(depth=data[:,:,:1].view("<f4"),normal=half[:,:,2:6],guide=half[:,:,6:8])
    for i,name in enumerate(PLANE):
        planes[name]=half[:,:,8+i*4:12+i*4]
    check(all(np.isfinite(v).all() for v in planes.values()) and
          planes["depth"].min()>=0 and planes["depth"].max()<=1 and
          np.ptp(planes["depth"])>0 and all(np.any(planes[n][:,:,:3]) for n in PLANE) and
          np.any(planes["postGI"]!=planes["deferred"]) and np.any(planes["postSSR"]!=planes["postGI"]),
          "Missing, invalid or aliased stage output")
    return planes,dict(frame=sequence,request=request,completion=completion,samples=words[2],spp=words[3])


def stage_pair(one,two):
    a,b=one["image"],two["image"]
    delta=np.abs(a.astype(np.int16)-b).max(axis=2)
    sample=delta[2::4,2::4]
    check(sample.shape==(ROWS,COLS),"Misaligned comparison grid")
    rows={}
    for name in FIELDS:
        x,y=one["planes"][name],two["planes"][name]
        # Alpha of the filtered history includes information beyond display color.
        diff=np.abs(x.astype(np.float32)-y.astype(np.float32))
        rgb=diff[:,:,:3].max(axis=2)
        rows[name]=dict(anySamples=int(np.any(diff!=0,axis=2).sum()),rgbSamples=int(np.count_nonzero(rgb)),
                        rgbAbove0p001=int((rgb>1.e-3).sum()),maxAbs=float(rgb.max()),meanAbsMax=float(rgb.mean()),
                        alsoDisplay=int(np.count_nonzero((rgb!=0)&(sample>1))))
    return dict(cameraDifferences=[n for n,(x,y) in enumerate(zip(one["path"],two["path"],strict=True)) if x!=y],
                displayed=int((delta>1).sum()),peak=int(delta.max()),samplesOverOne=int((sample>1).sum()),stages=rows)


def setup(host,package,backend):
    proof=read(host/"result.json")
    program=Path(proof["image"])
    check(proof["schema"]=="RVX.Room.StageHost.v1" and program==host/EXE and sha(program)==proof["imageSHA256"] and
          proof["stock"]==sha(BIN/EXE) and Path(proof["stockPath"])==BIN/EXE,"Wrong stage host")
    pins={host/"result.json":sha(host/"result.json"),program:proof["imageSHA256"],
          program.with_suffix(".map"):proof["mapSHA256"],BIN/EXE:proof["stock"]}
    pins.update({Path(k):h for k,h in proof["sources"].items()})
    for row in proof["objects"].values():
        pins.update({Path(row[k]):row[k+"SHA256"] for k in ("source","generated","object")})
    cooked=read(package/"result.json")
    target="Vulkan" if backend=="vulkan" else "DX12"
    fixture=TREE/"Tests/Fixtures/Gfx25CandidateShaders"/target
    stock=inventory(fixture)
    stage=inventory(package/"Shaders")
    check(cooked["schema"]=="RVX.Room.StageCook.v1" and cooked["passed"] and cooked["backend"]==backend and
          cooked["stock"]==stock and cooked["shaders"]==stage and len(cooked["changed"])==1 and
          cooked["primary"] in stock and all(stage[k]==h for k,h in stock.items()) and
          set(stage)-set(stock)==set(cooked["changed"]) and
          all(stage[k]==h for k,h in cooked["changed"].items()),"Primary pipeline changed")
    pins[package/"result.json"]=sha(package/"result.json")
    pins.update({ROOT/k:v for k,v in cooked["pins"].items()})
    for path in (Path(__file__).resolve(),HERE.parent/"measure.py",lab.FINISH/"study_finish.py",lab.FINISH/"support.py",
                 lab.FINISH/"contact.py",HERE.parents[1]/"compare.py",HERE.parents[2]/"room.py"):
        pins[path]=sha(path)
    check(all(sha(k)==h for k,h in pins.items()),"Unmatched stage host or cook")
    return program,stage,pins


def main(tag,backend,host,cook,runs):
    check(__debug__ and Path.cwd()==ROOT and HOME.resolve()==HOME and 2<=runs<=12 and len({tag,host,cook})==3 and
          all(re.fullmatch("[a-z][a-z0-9-]{0,32}",v) for v in (tag,host,cook)),"Local study tags required")
    root,guest,pack=HOME/tag,HOME/host,HOME/cook
    check(not os.path.lexists(root) and guest.resolve(strict=True)==guest and pack.resolve(strict=True)==pack,
          "Unsafe stage destination")
    program,shaders,pins=setup(guest,pack,backend)
    root.mkdir()
    report=dict(schema="RVX.Room.StageComparisons.v1",status="invalid",backend=backend,runs=[],pairs=[],
                pins={str(k):h for k,h in pins.items()},grid=dict(x=2,y=2,stride=4,samples=ROWS*COLS),
                scope="Final GPU pass inputs on a fixed stride. Matrix trace records setup, not independent submission. "
                      "Untested pixels, earlier frame attachments and final display stages are not isolated.")
    try:
        app=root/"app"
        files=room.stage(app,pack/"Shaders")
        shutil.copyfile(program,app/EXE)
        files[EXE]=pins[program]
        report["app"]=files
        check(inventory(app)==files and all(files["Shaders/"+k]==v for k,v in shaders.items()),"Changed input files")
        seen=[]
        for number in range(runs):
            parent=root/("visit-"+str(number))
            parent.mkdir()
            capture=finish.launch(parent,app,backend,360,True,True,True,production=True,label="-tour-copy",retrace="copy")
            capture.pop("scores")
            folder=parent/capture["name"]
            command=read(folder/"command.json")
            diag=read(folder/"sample.json")
            passes=[p for f in diag["visualContractReceipt"]["renderExecutionReceipt"]["features"]
                    for p in f["graphPassNames"]]
            check(all(passes.count(k)==1 for k in lab.PASSES) and command["args"][0]==str(app/EXE) and
                  command["settings"]["RVX_ROOM_RETRACE"]=="copy","Different stage path")
            frame=capture["frame"]
            matrices,pre,tail=cameras((folder/"camera.bin").read_bytes(),frame)
            data,stats=decode((folder/"retrace.bin").read_bytes(),
                              (folder/"host.log").read_text(encoding="utf8",errors="replace"),frame)
            if number:
                check(all(capture[k]==report["runs"][0]["capture"][k] for k in ("controls","rays","hits")),
                      "Camera metadata, exposure or diffuse counts changed")
            report["runs"].append(dict(folder=folder.relative_to(ROOT).as_posix(),capture=capture,readback=stats,
                                       preRoll=pre,tail=tail))
            seen.append(dict(path=matrices,planes=data,image=pixels(folder/"frame.ppm")))
            print(number,frame,pre,tail,stats,flush=True)
        for a,b in combinations(range(runs),2):
            row=stage_pair(seen[a],seen[b])
            report["pairs"].append(dict(left=a,right=b,**row))
            print(a,b,row["displayed"],[row["stages"][k]["rgbSamples"] for k in FIELDS],flush=True)
        check(inventory(app)==files and all(sha(k)==h for k,h in pins.items()) and
              all(inventory(ROOT/r["folder"])==r["capture"]["files"] for r in report["runs"]),"Changed stage audit")
        report["status"]="measured"
    except Exception as exc:
        report["failure"]=f"{type(exc).__name__}: {exc}"
        raise
    finally:
        write(root/"result.json",report)


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--backend",choices=("vulkan","dx12"),required=True)
    parser.add_argument("--host",required=True)
    parser.add_argument("--cook",required=True)
    parser.add_argument("--runs",type=int,required=True)
    main(**vars(parser.parse_args()))
