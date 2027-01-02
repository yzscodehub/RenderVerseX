"""SSR repeatability before denoising. Every run starts with an independent process."""
import argparse
import hashlib
import importlib.util
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

import numpy as np

HERE=Path(__file__).resolve().parent
sys.path.insert(0,str(HERE.parent))
import capture
import evidence
from capture import HOME, ROOT, STOCK, PACKAGE, require, read, digest, verify, finish, write_json, readback
sys.path.insert(0,str(HERE))
import variants
import grid

SCHEMA="RVX.Specular.RouteProbe.v1"


def settings(suite):
    # A fixed record of identical sensor endpoints. Include a repeated run
    # in both arms and alternate the two work levels to expose timing drift.
    if suite=="repeat":
        return [(3,8,True)]*4
    if suite=="stress":
        return [(3,2,False),(3,8,True),(0,16,False),(3,8,True),(3,2,False),(0,16,False)]
    return [(0,16,False),(3,8,True),(3,8,True),(0,16,False)]


def observer():
    spec=importlib.util.spec_from_file_location("route_host",HERE/"host.py")
    mod=importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def sources(build,package,programs,variant,stages):
    require(all(re.fullmatch("[a-z][a-z0-9-]{0,36}",s) for s in (build,package,programs)),"Wrong input tag")
    pins={}
    proof=evidence.bind(package,pins)
    change=evidence.bind(programs,pins)
    hp=HOME/build/"result.json"
    require(hp.resolve(strict=True)==hp and (hp.relative_to(ROOT).as_posix(),digest(hp)) in evidence.receipts(),
            "Unbound analysis program")
    host=read(hp)
    module=observer() if stages else capture.host
    exe=HOME/build/capture.host.EXE
    require(host["schema"]==module.SCHEMA and Path(host["image"])==exe and
            digest(exe)==host["imageSHA256"] and digest(STOCK)==host["stock"],"Binary mismatch")
    require(proof["schema"]==capture.cook.SCHEMA and proof["backend"]=="vulkan" and
            change["schema"]==(grid.SCHEMA if variant=="grid" else variants.SCHEMA) and change["package"]==package and
            proof["shaders"]==change["stock"], "Different control package")
    for table in (host["sources"],host["inputs"],proof["pins"],change["pins"],capture.assets()[1]):
        for key,h in table.items():
            path=ROOT/key
            require(path.resolve(strict=True)==path and pins.setdefault(path,h)==h,"Conflicting inputs")
    for p in (exe,STOCK,hp,*STOCK.parent.glob("*.dll"),Path(__file__).resolve(),Path(capture.__file__),
              Path(module.__file__),Path(readback.__file__),Path(evidence.__file__)):
        require(pins.setdefault(p,digest(p))==digest(p),"Changed capture code")
    if variant=="base":
        shaders=HOME/package/"Shaders"
        expected=change["stock"]
    else:
        shaders=HOME/programs/variant/"Shaders"
        desc=change["variants"][variant]
        expected=desc["shaders"]
        variants.check_package(change["stock"],expected,desc["changed"],change["programs"],"combined" if variant=="grid" else variant)
    require(capture.cook.inventory(shaders)==expected,"Program mismatch")
    verify(pins)
    return exe,shaders,expected,module,pins


def compare(a,b):
    def delta(k):
        x,y=a[k],b[k]
        require(x.shape==y.shape and x.dtype==y.dtype,k+" format drift")
        z=np.abs(x.astype(np.float32)-y.astype(np.float32))
        return dict(changed=int(np.count_nonzero(z)),total=int(z.size),peak=float(z.max()),mean=float(z.mean(dtype=np.float64)))
    d={k:delta(k) for k in ("depth","material","guide","weight","route","scene")}
    q=np.abs(a["baseline"][...,:3].astype("f")-b["baseline"][...,:3])
    d["baseline"]=dict(changed=int(np.count_nonzero(q)),mean=float(q.mean(dtype=np.float64)),peak=float(q.max()))
    return d


def launch(root,app,build,mode,samples,adaptive,commit,pose,seed,stages):
    cfg=dict(backend="vulkan",commit=commit,mode=mode,samples=samples,adaptive=adaptive)
    folder=root/f"{pose}-360-{seed}"
    folder.mkdir(parents=True)
    cmd=capture.command(root,folder,app,pose,360,seed,cfg)
    write_json(folder/"command.json",cmd)
    clean={k:v for k,v in os.environ.items() if not k.upper().startswith(("RVX_","GTEST_"))}
    with (folder/"host.log").open("xb") as f:
        subprocess.run(cmd["args"],cwd=folder,env={**clean,**cmd["settings"]},stdout=f,stderr=subprocess.STDOUT,
                       creationflags=subprocess.CREATE_NO_WINDOW,check=True,timeout=420)
    row=capture.inspect(root,app,pose,360,seed,cfg)
    if stages:
        data=build.read(folder,row["frame"])
        row["attachments"]={k:dict(shape=list(v.shape),dtype=v.dtype.str,
                        sha256=hashlib.sha256(v.tobytes()).hexdigest()) for k,v in data.items()}
        passes=[p for r in read(folder/"sample.json")["visualContractReceipt"]["renderExecutionReceipt"]["features"]
                for p in r["graphPassNames"]]
        require(passes.count("SSRRouteReadback")==1,"No recorded stage copy")
    require((folder/"routes.bin").exists()==stages,"Unexpected full stage data")
    return row,folder


def main(tag,build,package,programs,variant,suite,pose,seed):
    root=capture.destination(tag)
    stages=suite=="stages"
    exe,shaders,expected,mod,pins=sources(build,package,programs,variant,stages)
    commit=subprocess.check_output(["git","rev-parse","HEAD"],text=True,creationflags=subprocess.CREATE_NO_WINDOW).strip()
    root.mkdir()
    doc=dict(schema=SCHEMA,passed=False,build=build,package=package,programs=programs,variant=variant,
             suite=suite,pose=pose,seed=seed,pins={str(p):h for p,h in pins.items()},runs=[])
    try:
        app=root/"app"
        files=finish.room.stage(app,shaders)
        shutil.copyfile(exe,app/exe.name)
        files[exe.name]=digest(exe)
        require(capture.cook.inventory(app/"Shaders")==expected and
                all(files["Assets/AuthoredLivingRoomCooked/"+p.relative_to(PACKAGE).as_posix()]==h
                    for p,h in pins.items() if p.is_relative_to(PACKAGE)),"Unbound inputs")
        first,trajectory=None,None
        for index,(mode,budget,adaptive) in enumerate(settings(suite)):
            label=f"{tag}-{index}-{mode}-{budget}"
            print(variant,label,flush=True)
            require(finish.inventory(app)==files,"Staging drift")
            row,d=launch(root/label,app,mod,mode,budget,adaptive,commit,pose,seed,stages)
            track=evidence.track(d,row)
            data=readback.read(d)
            if first is None:
                first,trajectory=data,track
            require(trajectory==track,"Physical camera or sequence changed")
            row.update(folder=label,mode=mode,samples=budget,adaptive=adaptive,
                       routeHash=hashlib.sha256(data["weight"].tobytes()).hexdigest(),delta=compare(first,data))
            doc["runs"].append(row)
            print("delta",row["delta"]["weight"]["changed"],row["routeHash"][:12],row["frame"],flush=True)
        verify(pins)
        require(finish.inventory(app)==files and all(finish.inventory(root/r["folder"]/r["name"])==r["files"]
                for r in doc["runs"]),"Post-run drift")
        doc.update(passed=True,repeatable=all(r["delta"]["weight"]["changed"]<=230 and
                   r["delta"]["scene"]["mean"]<=1.e-4 for r in doc["runs"]))
    finally:
        write_json(root/"result.json",doc)


if __name__=="__main__":
    cli=argparse.ArgumentParser(description=__doc__)
    cli.add_argument("tag")
    for item in ("build","package","programs"):
        cli.add_argument("--"+item,required=True)
    cli.add_argument("--variant",choices=("base","grid",*variants.VARIANTS),required=True)
    cli.add_argument("--suite",choices=("paired","stages","stress","repeat"),required=True)
    cli.add_argument("--pose",choices=("move","hold"),default="hold")
    cli.add_argument("--seed",choices=(2603,2617),type=int,default=2603)
    main(**vars(cli.parse_args()))
