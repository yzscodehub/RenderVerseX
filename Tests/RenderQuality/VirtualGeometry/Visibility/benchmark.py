"""Paired GPU timestamp study of the two admitted corrected visibility motion views."""
import argparse
import csv
from hashlib import sha256
import json
import os
from pathlib import Path
import re
import subprocess

import numpy as np

import study
from study import COMPANION, EXE, HOME, ROOT, VIEWS, digest, gorge, require, save

HERE = Path(__file__).resolve().parent
COLUMNS = ("tick completion visibilityFirst frequency bits forwardBegin forwardEnd idBegin idEnd "
           "resolveBegin resolveEnd").split()
WARMUP, MEASURED = 16, 120
TRIANGLES = 1683858
MAX64 = 2**64-1
ORDERS = ("forwardFirst","visibilityFirst")


def read(path):
    return json.loads(path.read_bytes())


def parse(stream):
    reader = csv.reader(stream,strict=True)
    require(next(reader,None)==COLUMNS,"Invalid visibility timing header")
    rows = []
    for values in reader:
        require(len(values)==len(COLUMNS) and all(re.fullmatch(r"[0-9]{1,20}",s) for s in values),
                "Invalid unsigned timing field")
        rows.append(dict(zip(COLUMNS,map(int,values),strict=True)))
    return rows


def distributions(samples,frequency):
    result = dict(count=len(samples),faster=sum(r["delta"]<0 for r in samples),
                  tied=sum(r["delta"]==0 for r in samples))
    for key in ("forward","id","resolve","idToResolve","delta","idResolveGap"):
        ms = np.array([r[key] for r in samples],dtype=np.float64)*(1000./frequency)
        result[key] = dict(mean=float(ms.mean()),p50=float(np.percentile(ms,50)),p95=float(np.percentile(ms,95)))
    return result


def summarize(rows):
    require(len(rows)==WARMUP+MEASURED,"Missing or extra GPU frames")
    frequency,bits = rows[0]["frequency"],rows[0]["bits"]
    require(0<frequency<=MAX64 and 0<bits<=64,"Invalid GPU clock")
    period = 1<<bits
    previous_end = None
    completion = 0
    by_order = {name:[] for name in ORDERS}
    for i,r in enumerate(rows):
        first = i%4 in (1,2)
        require(r.keys()==set(COLUMNS) and all(type(x) is int and 0<=x<=MAX64 for x in r.values()) and
                (r["frequency"],r["bits"])==(frequency,bits) and r["tick"]==i+1 and
                r["visibilityFirst"]==int(first) and completion<r["completion"]<MAX64,
                f"Changed clock, completion, sequence or order on tick {i+1}")
        completion = r["completion"]
        stages = ("id","resolve","forward") if first else ("forward","id","resolve")
        stamps = [r[s+k] for s in stages for k in ("Begin","End")]
        gaps = [(y-x)%period for x,y in zip(stamps,stamps[1:])]
        # Only the low valid bits are defined. Bound the whole six-stamp span,
        # not just individual pass durations, to rule out ambiguous wraps.
        require(min(gaps[::2])>0 and sum(gaps)<period//2 and
                (previous_end is None or (stamps[0]-previous_end)%period<period//2),
                f"Zero, reversed or ambiguous GPU timeline on tick {i+1}")
        previous_end = stamps[-1]
        times = dict(zip(stages,gaps[::2],strict=True))
        times["idToResolve"] = (r["resolveEnd"]-r["idBegin"])%period
        times["idResolveGap"] = times["idToResolve"]-times["id"]-times["resolve"]
        times["delta"] = times["idToResolve"]-times["forward"]
        if i>=WARMUP:
            by_order[ORDERS[int(first)]].append(times)
    require(all(len(group)==MEASURED//2 for group in by_order.values()),"Unbalanced measurement orders")
    return dict(frequency=frequency,bits=bits,firstCompletion=rows[0]["completion"],lastCompletion=completion,
                orders={name:distributions(group,frequency) for name,group in by_order.items()})


def validate_grid(grid,doc):
    classes = ("corrected","uncertain","clipped")
    require(re.fullmatch("[0-9a-f]{64}",grid["packed"]) and grid["packed"]!=doc["sha256"]["visibility"] and
            all(study.natural(grid[k],doc["covered"]) for k in classes) and grid["corrected"]>0 and
            study.natural(grid["nonuniformTriangles"],sum(doc["uniqueTriangles"].values())),
            "Missing corrected visibility words or invalid correction counts")
    populations = [doc["covered"]-sum(grid[k] for k in classes),*(grid[k] for k in classes)]
    bad = grid["badByCode"]
    require(len(bad)==4 and all(study.natural(n,m) for n,m in zip(bad,populations,strict=True)),
            "Unbound correction-grid errors")
    if not any(doc["failures"].values()):
        over = [doc["groups"]["all"][k]["over"] for k in study.LIMITS]
        require(max(over)<=sum(bad)<=sum(over),"Correction failures do not match the pixel audit")


def differences(old,new):
    mismatch = []
    for key in ("adapter","view","mode"):
        if old[key]!=new[key]:
            mismatch.append(key)
    if old["files"]["view.bin"]!=new["files"]["view.bin"]:
        mismatch.append("view.bin")
    for key in ("width","height","triangles","covered","visible","materials"):
        if old["audit"][key]!=new["audit"][key]:
            mismatch.append(key)
    for key in sorted(study.HASHES):
        if old["audit"]["sha256"][key]!=new["audit"]["sha256"][key]:
            mismatch.append(key)
    for key in ("packed","corrected","uncertain","clipped","nonuniformTriangles","badByCode"):
        if old["correction"][key]!=new["correction"][key]:
            mismatch.append("grid."+key)
    return mismatch


def bind(pins,path,expected=None):
    require(path.resolve(strict=True)==path and ROOT in path.parents and path.is_file(),"Foreign input or result")
    actual = digest(path)
    key = path.relative_to(ROOT).as_posix()
    require((expected is None or actual==expected) and pins.get(key,actual)==actual,"Changed evidence "+key)
    pins[key] = actual
    return actual


def reference(backend,pins,records,bookmarks,source_hash):
    directory = HOME/("runnerup-"+backend)
    bind(pins,directory/"result.json")
    doc = read(directory/"result.json")
    require(doc["schema"]=="RVX.Visibility.Study.v1" and doc["status"]=="measured" and
            doc["qualified"] is True and doc["setup"]=="corrected" and doc["backend"]==backend and
            doc["referenceUnchanged"] is True and doc["instances"]==24 and doc["triangles"]==TRIANGLES and
            doc["qualifiedFrames"]==len(doc["results"])==8 and
            all(doc["cameraControls"][v]["passed"] is True for v in VIEWS),"Missing passed corrected reference")
    bind(pins,directory/"launch.json",doc["launch"])
    launch = read(directory/"launch.json")
    require(launch["backend"]==backend and launch["sourceIndexSha256"]==source_hash and
            launch["records"]==records and launch["bookmarks"]==bookmarks and launch["triangles"]==TRIANGLES,
            "Reference transforms, camera or source order changed")
    for path in (gorge.MESH,gorge.MANIFEST,gorge.MODEL,COMPANION,HERE/"ResolveShader.h",HERE/"Audit.h"):
        bind(pins,path,launch["pins"][path.relative_to(ROOT).as_posix()])
    result = {}
    for view in VIEWS:
        old, = (r for r in doc["results"] if r["view"]==view and r["mode"]=="motion")
        require(old["qualified"] is True and old["adapter"]==doc["adapter"] and old["directory"]==view+"-motion",
                "Unqualified motion reference")
        folder = directory/old["directory"]
        for name in ("view.bin","command.json","host.log","out/audit.json","out/grid.json"):
            bind(pins,folder/name,old["files"][name])
        require(read(folder/"out/audit.json")==old["audit"] and read(folder/"out/grid.json")==old["correction"]
                and study.validate(old["audit"],"motion",TRIANGLES,source_hash)["qualified"] and
                study.native_log((folder/"host.log").read_text("utf8"),TRIANGLES)==doc["adapter"],
                "Unbound reference audit")
        validate_grid(old["correction"],old["audit"])
        result[view] = old
    return result


def capture(root,name,backend,records,bookmark,source_hash,old,pins,item):
    variant = item["background"]
    suffix = "" if item["trial"] is None else f"-{item['trial']}-{variant}"
    folder = root/(name+"-motion"+suffix)
    folder.mkdir()
    view,output = folder/"view.bin",folder/"out"
    raw = gorge.encode(records,*gorge.cameras(bookmark,"motion"))
    with view.open("xb") as f:
        f.write(raw)
    flag = "--visibility-time-covered" if variant=="discard" else "--visibility-time"
    args = list(map(str,(EXE,backend,gorge.MESH,COMPANION,view,flag,output)))
    save(folder/"command.json",args)
    env = {k:v for k,v in os.environ.items() if not k.upper().startswith(("RVX_","GTEST_"))}
    with (folder/"host.log").open("xb") as log:
        subprocess.run(args,cwd=folder,env=env,stdout=log,stderr=subprocess.STDOUT,timeout=900,check=True)
    log = (folder/"host.log").read_text("utf8")
    adapter = study.native_log(log,TRIANGLES)
    require(re.findall(r"^RVX_VISIBILITY_SETUP (.+)$",log,re.M)==["corrected"],"Wrong interpolation setup")
    require(re.findall(r"^RVX_VISIBILITY_BACKGROUND (.+)$",log,re.M)==[variant],"Wrong background variant")
    require(set(p.name for p in output.iterdir())=={"audit.json","grid.json","timing.csv"} and
            all(p.stat().st_size <= 2*1024**2 for p in output.iterdir()), "Missing or oversized visibility files")
    files = {n:bind(pins,folder/n) for n in ("command.json","view.bin","host.log","out/audit.json",
                                               "out/grid.json","out/timing.csv")}
    item.update(adapter=adapter,files=files,directory=folder.name,audit=read(output/"audit.json"),
                correction=read(output/"grid.json"))
    require(view.read_bytes()==raw and read(folder/"command.json")==args,"Changed benchmark view or command")
    with (output/"timing.csv").open("r",encoding="ascii",newline="") as f:
        item["timing"] = summarize(parse(f))
    item["identityDrift"] = differences(old,item)
    native = study.validate(item["audit"],"motion",TRIANGLES,source_hash)
    validate_grid(item["correction"],item["audit"])
    item["pixelAuditPassed"] = native["qualified"]
    item["qualified"] = native["qualified"] and not item["identityDrift"]
    print(name,"qualified",item["qualified"],"drift",item["identityDrift"],flush=True)
    for order,group in item["timing"]["orders"].items():
        print(name,order,"mean ms",
              {key:round(group[key]["mean"],5) for key in ("forward","id","resolve","idToResolve","delta")},
              "faster",group["faster"],"/",group["count"],flush=True)


def background_pairs(items):
    require(len(items)==4 and [x["trial"] for x in items]==list(range(4)) and
            [x["background"] for x in items]==["write","discard","discard","write"] and
            len({(x["view"],x["adapter"],x["files"]["view.bin"]) for x in items})==1,
            "Unmatched background capture order, program or camera")
    pairs = []
    for i,j in ((0,1),(3,2)):
        a,b = items[i]["timing"]["orders"],items[j]["timing"]["orders"]
        orders = {}
        for key in ("forwardFirst","visibilityFirst"):
            x,y = a[key],b[key]
            require(x["count"]==y["count"]==60,"Missing trial order")
            orders[key] = {name:y[name]["mean"]-x[name]["mean"]
                           for name in ("resolve","id","forward","idToResolve","delta")}
        pairs.append(dict(write=i,discard=j,orders=orders))
    return pairs


def main(tag,backend,background=False):
    require(Path.cwd().resolve()==ROOT and HOME.resolve()==HOME and re.fullmatch("[a-z][a-z0-9-]{0,45}",tag),
            "Use a fresh checkout-local output")
    root = HOME/tag
    root.mkdir()
    pins,results = {},[]
    doc = dict(schema="RVX.Visibility.Timing.v1",status="invalid",qualified=False,backend=backend,
               warmup=WARMUP,measured=MEASURED,setup="corrected",extent=[2560,1440],results=results,
               reference="runnerup-"+backend,pins=pins,
               scope="Offscreen graphics-queue timestamps in ms. ID through resolve includes their intervening gap.",
               difference="Per-tick ID-through-resolve minus forward. Negative is faster. Percentiles use linear interpolation.")
    try:
        required = [EXE,COMPANION,gorge.MESH,gorge.MANIFEST,gorge.MODEL,*EXE.parent.glob("*.dll"),
                    *HERE.glob("*.h"),*HERE.glob("*.hlsl*"),HERE/"Timing.h",HERE/"Native.h",
                    Path(__file__).resolve(),Path(study.__file__).resolve(),Path(gorge.geo.__file__).resolve(),
                    ROOT/"Tests/Common/VirtualGeometryNative.h",ROOT/"Tests/Common/VirtualGeometryStable.h",
                    ROOT/"Tests/Common/RenderRuntimeTestHarness.cpp",
                    *(HERE.parent/n for n in ("Resident.cpp","gorge.py","resident.py","leaves.py","cooked.py","stage.py"))]
        for path in required:
            bind(pins,path)
        require(pins[gorge.MESH.relative_to(ROOT).as_posix()]==gorge.SOURCE,"Wrong source mesh")
        meshes,records,materials,bookmarks = gorge.inputs()
        gorge.expand(meshes,records,COMPANION,128,materials)
        base = 0
        original = sha256()
        triangles = 0
        for r in records:
            mesh = meshes[r["meshIndex"]]
            original.update((base+mesh.triangles).astype("<u4"))
            base += len(mesh.positions)
            triangles += len(mesh.triangles)
        require(len(records)==24 and triangles==TRIANGLES,"Wrong expanded geometry")
        source_hash = original.hexdigest()
        doc.update(sourceIndexSha256=source_hash,instances=len(records),triangles=triangles)
        old = reference(backend,pins,records,bookmarks,source_hash)
        series = ("write","discard","discard","write") if background else ("write",)
        for name in VIEWS:
            trials = []
            for index,variant in enumerate(series):
                item = dict(view=name,mode="motion",qualified=False,background=variant,
                            trial=index if background else None)
                results.append(item)
                trials.append(item)
                capture(root,name,backend,records,bookmarks[name],source_hash,old[name],pins,item)
            if background:
                doc.setdefault("discardMinusWriteMs",{})[name] = background_pairs(trials)
        require(all(digest(ROOT/k)==v for k,v in pins.items()),"Input, reference or result drift during experiment")
        require(len({(r["timing"]["frequency"],r["timing"]["bits"]) for r in results})==1,
                "Different hardware clocks across views")
        doc["status"] = "measured"
        doc["qualified"] = all(r["qualified"] for r in results)
    except Exception as error:
        doc["error"] = f"{type(error).__name__}: {error}"
        raise
    finally:
        save(root/"result.json",doc)
    require(doc["qualified"],"Visibility identity or final pixel audit failed. See the recorded timing evidence.")


if __name__=="__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--backend",choices=("dx12","vulkan"),required=True)
    parser.add_argument("--background",action="store_true")
    main(**vars(parser.parse_args()))
