"""Requalify all corrected Gorge views before timing two interpolation fits."""
import argparse
from hashlib import sha256
import os
from pathlib import Path
import re
import subprocess
import time

import numpy as np

import benchmark as bench
from benchmark import (COMPANION, EXE, HOME, ROOT, TRIANGLES, VIEWS, bind, digest, gorge,
                       read, require, save, study)

HERE = Path(__file__).resolve().parent
SERIES = ("exhaustive","estimated","estimated","exhaustive")
FIELDS = ("forward","id","resolve","idToResolve","delta","idResolveGap")
SCENES = tuple((name,mode) for name in VIEWS for mode in study.MODES)


def inputs(pins):
    paths = [EXE,COMPANION,gorge.MESH,gorge.MANIFEST,gorge.MODEL,*EXE.parent.glob("*.dll"),
             *HERE.glob("*.h"),*HERE.glob("*.hlsl*"),HERE/"Native.h",HERE/"FastFit.h",HERE/"Timing.h",HERE/"Audit.h",
             HERE/"ResolveShader.h",Path(__file__).resolve(),Path(bench.__file__).resolve(),
             Path(study.__file__).resolve(),Path(gorge.geo.__file__).resolve(),
             ROOT/"Tests/Common/VirtualGeometryNative.h",ROOT/"Tests/Common/VirtualGeometryStable.h",
             ROOT/"Tests/Common/RenderRuntimeTestHarness.cpp",
             *(HERE.parent/n for n in ("Resident.cpp","gorge.py","resident.py","leaves.py","cooked.py","stage.py"))]
    for path in paths:
        bind(pins,path)
    require(pins[gorge.MESH.relative_to(ROOT).as_posix()]==gorge.SOURCE,"Wrong cooked mesh")
    meshes,records,materials,bookmarks = gorge.inputs()
    gorge.expand(meshes,records,COMPANION,128,materials)
    original = sha256()
    base = count = 0
    for r in records:
        mesh = meshes[r["meshIndex"]]
        original.update((base+mesh.triangles).astype("<u4"))
        base += len(mesh.positions)
        count += len(mesh.triangles)
    require(count==TRIANGLES and len(records)==24,"Unexpected expanded geometry")
    return records,bookmarks,original.hexdigest()


def view_bytes(records,bookmarks,name,mode):
    return gorge.encode(records,*gorge.cameras(bookmarks[name],mode))


def signals(log,fit,timed):
    adapter = study.native_log(log,TRIANGLES)
    require(fit in SERIES and re.findall(r"^RVX_VISIBILITY_SETUP (.+)$",log,re.M)==["corrected"] and
            re.findall(r"^RVX_VISIBILITY_FIT (.+)$",log,re.M)==[fit] and
            re.findall(r"^RVX_VISIBILITY_BACKGROUND (.+)$",log,re.M)==(["discard"] if timed else []),
            "Missing or incorrect interpolation fit or background policy")
    return adapter


def scene_index(items):
    result = {(r["view"],r["mode"]):r for r in items}
    require(len(items)==len(SCENES) and set(result)==set(SCENES),"Missing or duplicate visibility control")
    return result


def grid_ok(grid):
    return not grid["uncertain"] and not grid["clipped"] and not grid["nonuniformTriangles"] and not any(grid["badByCode"])


def reference(backend,pins,records,bookmarks,source_hash):
    directory = HOME/("runnerup-"+backend)
    bind(pins,directory/"result.json")
    doc = read(directory/"result.json")
    require(doc["schema"]=="RVX.Visibility.Study.v1" and doc["status"]=="measured" and doc["qualified"] is True
            and doc["setup"]=="corrected" and doc["backend"]==backend and doc["referenceUnchanged"] is True and
            doc["instances"]==24 and doc["triangles"]==TRIANGLES and doc["qualifiedFrames"]==8 and
            all(doc["cameraControls"][v]["passed"] is True for v in VIEWS),"Expected a passed eight-frame reference")
    bind(pins,directory/"launch.json",doc["launch"])
    launch = read(directory/"launch.json")
    require(launch["backend"]==backend and launch["sourceIndexSha256"]==source_hash and
            launch["records"]==records and launch["bookmarks"]==bookmarks and launch["triangles"]==TRIANGLES,
            "Mismatched reference transforms, camera or source triangles")
    for path in (gorge.MESH,gorge.MANIFEST,gorge.MODEL,COMPANION,HERE/"ResolveShader.h",HERE/"Audit.h"):
        bind(pins,path,launch["pins"][path.relative_to(ROOT).as_posix()])
    result = scene_index(doc["results"])
    for (name,mode),old in result.items():
        require(old["qualified"] is True and old["adapter"]==doc["adapter"] and old["directory"]==f"{name}-{mode}",
                "Wrong reference frame identity")
        folder = directory/old["directory"]
        for key in ("view.bin","command.json","host.log","out/audit.json","out/grid.json"):
            bind(pins,folder/key,old["files"][key])
        log = (folder/"host.log").read_text("utf8")
        cmd = list(map(str,(EXE,backend,gorge.MESH,COMPANION,folder/"view.bin","--visibility-correct",folder/"out")))
        require(read(folder/"command.json")==cmd and study.native_log(log,TRIANGLES)==doc["adapter"] and
                re.findall(r"^RVX_VISIBILITY_SETUP (.+)$",log,re.M)==["corrected"] and
                (folder/"view.bin").read_bytes()==view_bytes(records,bookmarks,name,mode) and
                read(folder/"out/audit.json")==old["audit"] and read(folder/"out/grid.json")==old["correction"] and
                study.validate(old["audit"],mode,TRIANGLES,source_hash)["qualified"],"Unbound reference evidence")
        bench.validate_grid(old["correction"],old["audit"])
    return result


def assess(old,item,source_hash):
    item["identityDrift"] = bench.differences(old,item)
    native = study.validate(item["audit"],item["mode"],TRIANGLES,source_hash)
    bench.validate_grid(item["correction"],item["audit"])
    item["pixelAuditPassed"] = native["qualified"]
    item["correctionClean"] = grid_ok(item["correction"])
    item["qualified"] = item["pixelAuditPassed"] and item["correctionClean"] and not item["identityDrift"]


def capture(root,backend,records,bookmarks,source_hash,old,pins,item):
    name,mode,fit,trial = (item[k] for k in ("view","mode","fit","trial"))
    timed = trial is not None
    flag = ("--visibility-time-fast" if fit=="estimated" else "--visibility-time-covered") if timed else "--visibility-fast"
    suffix = f"-time-{trial}-{fit}" if timed else "-fast"
    folder = root/(f"{name}-{mode}"+suffix)
    folder.mkdir()
    view,output = folder/"view.bin",folder/"out"
    item.update(directory=folder.name,flag=flag)
    raw = view_bytes(records,bookmarks,name,mode)
    with view.open("xb") as f:
        f.write(raw)
    args = list(map(str,(EXE,backend,gorge.MESH,COMPANION,view,flag,output)))
    save(folder/"command.json",args)
    files = item["files"] = {k:bind(pins,folder/k) for k in ("command.json","view.bin")}
    env = {k:v for k,v in os.environ.items() if not k.upper().startswith(("RVX_","GTEST_"))}
    item["startNs"] = time.monotonic_ns()
    with (folder/"host.log").open("xb") as log:
        process = subprocess.run(args,cwd=folder,env=env,stdout=log,stderr=subprocess.STDOUT,timeout=900)
    item.update(endNs=time.monotonic_ns(),exitCode=process.returncode)
    files["host.log"] = bind(pins,folder/"host.log")
    require(process.returncode==0,"Visibility native execution failed")
    item["adapter"] = signals((folder/"host.log").read_text("utf8"),fit,timed)
    expected = {"audit.json","grid.json"} | ({"timing.csv"} if timed else set())
    require({p.name for p in output.iterdir()}==expected and
            all(0<p.stat().st_size<=2*1024**2 for p in output.iterdir()),"Missing or oversized native evidence")
    for k in sorted(expected):
        files["out/"+k] = bind(pins,output/k)
    item.update(audit=read(output/"audit.json"),correction=read(output/"grid.json"))
    require(view.read_bytes()==raw and read(folder/"command.json")==args,"Changed command or view")
    if timed:
        with (output/"timing.csv").open("r",encoding="ascii",newline="") as f:
            item["timing"] = bench.summarize(bench.parse(f))
    assess(old,item,source_hash)
    print(folder.name,"qualified",item["qualified"],"drift",item["identityDrift"],flush=True)


def paired(trials):
    require(len(trials)==4 and tuple(t["fit"] for t in trials)==SERIES and
            [t["trial"] for t in trials]==list(range(4)) and
            len({(t["view"],t["adapter"],t["files"]["view.bin"],t["timing"]["frequency"],
                  t["timing"]["bits"]) for t in trials})==1 and
            all(t["qualified"] and t["mode"]=="motion" and t["startNs"]<t["endNs"] for t in trials) and
            all(a["endNs"]<=b["startNs"] for a,b in zip(trials,trials[1:])),
            "Unmatched, overlapped or unqualified fit benchmark")
    pairs = []
    for i,j in ((0,1),(3,2)):
        orders = {}
        for order in bench.ORDERS:
            a,b = (t["timing"]["orders"][order] for t in (trials[i],trials[j]))
            require(a["count"]==b["count"]==bench.MEASURED//2,"Unbalanced within-run orders")
            orders[order] = {k:{m:b[k][m]-a[k][m] for m in ("mean","p50","p95")} for k in FIELDS}
            print(trials[i]["view"],f"{i} vs {j}",order,"estimated minus exhaustive means (ms)",
                  {k:round(orders[order][k]["mean"],6) for k in FIELDS},flush=True)
        pairs.append(dict(exhaustive=i,estimated=j,orders=orders))
    return pairs


def main(tag,backend):
    require(Path.cwd().resolve()==ROOT and HOME.resolve()==HOME and re.fullmatch("[a-z][a-z0-9-]{0,45}",tag),
            "Expected a fresh checkout-local tag")
    root = HOME/tag
    root.mkdir()
    pins,images,timing = {},[],[]
    doc = dict(schema="RVX.Visibility.FastFit.v1",backend=backend,qualified=False,status="invalid",
               reference="runnerup-"+backend,pins=pins,results=images,timing=timing,estimatedMinusExhaustiveMs={},
               setup="corrected",extent=[2560,1440],warmup=bench.WARMUP,measured=bench.MEASURED,
               timingBackground="discard",order=SERIES,
               scope="Offscreen graphics timestamps in ms. ID through resolve includes their gap. Delta is ID through resolve minus forward.",
               pairing="Each paired entry subtracts exhaustive from estimated within the same recording order. Negative is faster.")
    try:
        records,bookmarks,source_hash = inputs(pins)
        doc.update(triangles=TRIANGLES,instances=len(records),sourceIndexSha256=source_hash)
        old = reference(backend,pins,records,bookmarks,source_hash)
        original = read(HOME/doc["reference"]/"launch.json")["pins"]
        doc["sourceComparison"] = {name:dict(reference=original.get(name),current=pins[name])
                for name in (p.relative_to(ROOT).as_posix() for p in
                (HERE.parent/"Resident.cpp",HERE/"Native.h",HERE/"FastFit.h",HERE/"ResolveShader.h",HERE/"Audit.h",EXE))}
        for name,mode in SCENES:
            item = dict(view=name,mode=mode,fit="estimated",trial=None,qualified=False)
            images.append(item)
            try:
                capture(root,backend,records,bookmarks,source_hash,old[name,mode],pins,item)
            except (OSError,ValueError,KeyError,TypeError,subprocess.SubprocessError) as exc:
                item["error"] = f"{type(exc).__name__}: {exc}"
        scene_index(images)
        doc["qualifiedFrames"] = sum(r["qualified"] for r in images)
        require(doc["qualifiedFrames"]==8,"Eight-frame corrected identity gate failed. Timing not started.")
        study.reference_match(images,list(old.values()))
        require(all(digest(ROOT/k)==v for k,v in pins.items()),"Inputs or evidence changed before timing")
        for name in VIEWS:
            group = []
            for trial,fit in enumerate(SERIES):
                item = dict(view=name,mode="motion",fit=fit,trial=trial,qualified=False)
                timing.append(item)
                group.append(item)
                capture(root,backend,records,bookmarks,source_hash,old[name,"motion"],pins,item)
            if all(t["qualified"] for t in group):
                doc["estimatedMinusExhaustiveMs"][name] = paired(group)
        require(len({(r["timing"]["frequency"],r["timing"]["bits"]) for r in timing})==1,
                "GPU clock changed across views")
        require(all(digest(ROOT/k)==v for k,v in pins.items()),"Changed input or evidence across trials")
        doc["status"] = "measured"
        doc["qualified"] = set(doc["estimatedMinusExhaustiveMs"])==set(VIEWS)
    except Exception as error:
        doc["error"] = f"{type(error).__name__}: {error}"
        raise
    finally:
        save(root/"result.json",doc)
    require(doc["qualified"],"A timed final frame failed the corrected identity gate")


if __name__=="__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--backend",choices=("dx12","vulkan"),required=True)
    main(**vars(parser.parse_args()))
