"""Audit eight 2K visibility captures against a same-program forward raster."""
import argparse
import json
import math
import os
from pathlib import Path
import re
import subprocess
import sys

import numpy as np

HERE = Path(__file__).resolve().parent
sys.path.insert(0,str(HERE.parent))
import gorge
from cooked import require
from resident import EXE
from stage import ROOT, HOME, digest, save

COMPANION = gorge.HOME/"gorge-128/geometry.rvvg"
VIEWS = ("hero","forest")
MODES = ("motion","still","jitter","analytic")
LIMITS = dict(normal=.001,uvTexels=.25,gradientTexels=.25,velocityPixels=.02)
FAILURES = ("invalidIds","idDiff","materialDiff","coverageDiff","depthDiff","nonfinite","invalidDepth",
            "badBackground","resolveFailed","badStatus")
GROUPS = ("all","interior","boundary","micro","regular","near")
HASHES = {"original","sourceIds","resolvedIds","visibility","originalDepth","visibleDepth"} | {
    arm+field for arm in ("source","resolved") for field in ("NormalU","VelocityV","Gradients")}


def natural(x,maximum=2560*1440):
    return type(x) is int and 0<=x<=maximum


def finite(value):
    return type(value) in (float,int) and math.isfinite(value)


def validate(doc,mode,triangles,source_hash):
    require(doc["schema"]=="RVX.Visibility.Audit.v1" and doc["triangles"]==triangles and
            (doc["width"],doc["height"])==(2560,1440) and mode in MODES, "Wrong audit identity")
    hashes = doc["sha256"]
    require(set(hashes)==HASHES and all(re.fullmatch("[0-9a-f]{64}",v) for v in hashes.values()) and
            hashes["original"]==source_hash,"Unbound attachments or source triangle order")
    failures = doc["failures"]
    require(set(failures)==set(FAILURES) and all(natural(v) for v in failures.values()),"Invalid failure ledger")
    covered = doc["covered"]
    require(natural(covered) and covered>100 and natural(doc["visible"]) and natural(doc["motionPixels"],covered)
            and set(doc["materials"])=={"11","12"} and all(natural(v,covered) for v in doc["materials"].values()),
            "Missing forward coverage or material ledger")
    groups = doc["groups"]
    require(set(groups)==set(GROUPS) and groups["all"]["covered"]==covered,"Missing coverage group")
    signals = doc["referenceSignals"]
    require(all(natural(signals[k],covered) for k in ("finite","normals","gradients","interiorChecks","interiorMatches"))
            and signals["interiorMatches"]<=signals["interiorChecks"]<=groups["interior"]["covered"]
            and all(finite(signals[k]) and signals[k]>=0 for k in ("uRange","vRange")),
            "Invalid independent forward signal checks")
    active = (signals["finite"]==covered and min(signals["normals"],signals["gradients"])>100 and
              min(signals["uRange"],signals["vRange"])>1.e-3 and signals["interiorChecks"]>100 and
              signals["interiorMatches"]>=.99*signals["interiorChecks"])
    for name,g in groups.items():
        require(natural(g["covered"],covered) and natural(g["compared"],g["covered"]),"Wrong population: "+name)
        for key,limit in LIMITS.items():
            m = g[key]
            require(m["limit"]==limit and natural(m["over"],g["compared"]),"Wrong metric limit or exceedance")
            if g["compared"]:
                require(all(finite(m[f]) for f in ("mean","p95","p99","max")) and
                        0<=m["mean"]<=m["max"]*(1+1.e-8) and 0<=m["p95"]<=m["p99"]<=m["max"] and
                        (m["over"]>0)==(m["max"]>limit),"Invalid metric summary: "+name+"/"+key)
                x,y,t = m["worst"]
                require(natural(x,2559) and natural(y,1439) and natural(t,triangles) and t>0,"Unknown worst pixel")
    for partition in (("boundary","interior"),("micro","regular","near")):
        for key in ("covered","compared"):
            require(sum(groups[g][key] for g in partition)==groups["all"][key],"Unbalanced group "+key)
        for key in LIMITS:
            require(sum(groups[g][key]["over"] for g in partition)==groups["all"][key]["over"],
                    "Unbalanced exceedance count")
    unique = doc["uniqueTriangles"]
    require(set(unique)=={"micro","regular","near"} and
            all(natural(v,groups[k]["covered"]) for k,v in unique.items()) and sum(unique.values())<=triangles,
            "Invalid projected area populations")
    exact_depth = hashes["originalDepth"]==hashes["visibleDepth"]
    require(exact_depth==(failures["depthDiff"]==0),"D32 evidence disagrees with depth hashes")
    if not any(failures.values()):
        require(hashes["sourceIds"]==hashes["resolvedIds"] and doc["visible"]==covered and
                groups["all"]["compared"]==covered and sum(doc["materials"].values())==covered and
                sum(unique.values())>0, "Incomplete exact raster accounting")
    passed = not any(failures.values()) and all(groups["all"][k]["over"]==0 for k in LIMITS)
    require(doc["qualified"] is passed,"Inconsistent native qualification")
    lo,hi = doc["motionMin"],doc["motionMax"]
    require(len(lo)==len(hi)==2 and all(finite(x) and finite(y) and x<=y for x,y in zip(lo,hi)),
            "Missing motion extrema")
    motion = (doc["motionPixels"]==0 if mode=="still" else doc["motionPixels"]>100)
    if mode=="analytic":
        motion &= all(abs(x-1/512)*1280<.02 and abs(y+1/256)*720<.02 for x,y in (lo,hi))
    return dict(qualified=bool(passed and motion and active and min(doc["materials"].values())>100),
                referenceSignalsVerified=active,
                motionVerified=bool(motion),microPixelFraction=groups["micro"]["covered"]/covered,
                microTriangleFraction=unique["micro"]/sum(unique.values()) if sum(unique.values()) else None,
                boundaryFraction=groups["boundary"]["covered"]/covered)


def camera_control(hashes):
    require(set(hashes)==set(MODES),"Incomplete camera control")
    same = all(len({hashes[mode][k] for mode in ("motion","still","analytic")})==1
               for k in ("sourceIds","originalDepth","sourceNormalU","sourceGradients"))
    jitter = all(hashes["jitter"][k]!=hashes["still"][k] for k in ("sourceIds","originalDepth"))
    return dict(unchangedProjection=same,jitterChanged=jitter,passed=same and jitter)


def native_log(log,triangles):
    devices = re.findall(r"Selected GPU: ([^\r\n]+)",log)
    require(len(devices)==1 and devices[0].strip() and not re.search(r"\[(?:error|critical)\]",log,re.I)
            and len(re.findall(r"\[\s*PASSED\s*\]\s+1 test\.",log))==1
            and re.findall(r"^RVX_VISIBILITY_DONE (.+)$",log,re.M)==[f"2560 1440 {triangles}"],
            "Missing clean, complete native visibility execution")
    return devices[0]


def prior(backend):
    tag = "reboot-rock-dx12" if backend=="dx12" else "reboot-rock"
    path = gorge.HOME/tag/"result.json"
    if not path.is_file():
        return {}
    try:
        doc = json.loads(path.read_bytes())
        if doc["schema"]=="RVX.Gorge.Resident.v2" and doc["backend"]==backend:
            return {(r["view"],r["adapter"]):dict(report=tag,sha256=digest(path),depth=r["directDepth"])
                    for r in doc["results"] if r["arm"].endswith("-128-fixed") and r["exitCode"]==0}
    except (ValueError,TypeError,KeyError,OSError):
        pass
    return {}


def frame(root,name,mode,backend,records,bookmark,triangles,source_hash,history,snap,correct,*,repair=False):
    folder = root/f"{name}-{mode}"
    folder.mkdir()
    view,output = folder/"view.bin",folder/"out"
    raw = gorge.encode(records,*gorge.cameras(bookmark,mode))
    with view.open("xb") as f:
        f.write(raw)
    require(not repair or (correct and not snap),"Clipping repair requires corrected visibility")
    flag = "--visibility-repair" if repair else "--visibility-correct" if correct else "--visibility-snap" if snap else "--visibility"
    args = [str(x) for x in (EXE,backend,gorge.MESH,COMPANION,view,flag,output)]
    save(folder/"command.json",args)
    env = {k:v for k,v in os.environ.items() if not k.upper().startswith(("RVX_","GTEST_"))}
    with (folder/"host.log").open("xb") as log:
        subprocess.run(args,cwd=folder,env=env,stdout=log,stderr=subprocess.STDOUT,check=True,timeout=600)
    log = (folder/"host.log").read_text("utf8")
    device = native_log(log,triangles)
    setup = "corrected" if correct else "grid256" if snap else "analytic"
    require(re.findall(r"^RVX_VISIBILITY_SETUP (.+)$",log,re.M) == [setup],
            "Missing or incorrect native interpolation policy")
    report = output/"audit.json"
    expected = {report,output/"grid.json"} if correct else {report}
    require(view.read_bytes()==raw and set(output.iterdir())==expected and report.stat().st_size<=2*1024**2,
            "View changed or unexpected native files")
    doc = json.loads(report.read_bytes())
    result = validate(doc,mode,triangles,source_hash)
    patches = re.findall(r"^RVX_VISIBILITY_REPAIR (.+)$",log,re.M)
    require(len(patches)==int(repair), "Unexpected or absent repair marker")
    if repair:
        require(re.fullmatch(r"[0-9]+ [01]",patches[0]),"Malformed repair statistics")
        candidates,draws = map(int,patches[0].split())
        require(candidates<=triangles and draws==int(candidates>0),"Invalid repair scope")
        result["repair"] = dict(candidates=candidates,draws=draws)
    files = {key:digest(folder/key) for key in ("view.bin","command.json","host.log","out/audit.json")}
    if correct:
        grid = json.loads((output/"grid.json").read_bytes())
        require(re.fullmatch("[0-9a-f]{64}",grid["packed"]) and grid["packed"]!=doc["sha256"]["visibility"] and
                all(natural(grid[k],doc["covered"]) for k in ("corrected","uncertain","clipped")) and
                grid["corrected"]>0 and grid["corrected"]+grid["uncertain"]+grid["clipped"]<=doc["covered"] and
                natural(grid["nonuniformTriangles"],sum(doc["uniqueTriangles"].values())), "Invalid correction counts")
        files["out/grid.json"] = digest(output/"grid.json")
        bad = grid["badByCode"]
        counts = [doc["covered"] - sum(grid[k] for k in ("corrected","uncertain","clipped")),
                  grid["corrected"], grid["uncertain"], grid["clipped"]]
        require(len(bad)==4 and all(natural(n,m) for n,m in zip(bad,counts,strict=True)),
                "Unbound per-code failure counts")
        if not any(doc["failures"].values()):
            over = [doc["groups"]["all"][k]["over"] for k in LIMITS]
            require(max(over)<=sum(bad)<=sum(over),"Unbalanced per-pixel grid errors")
        result["correction"] = grid
    old = history.get((files["view.bin"],device))
    result.update(view=name,mode=mode,directory=folder.name,adapter=device,files=files,audit=doc,
                  historicalDepth=dict(old,equal=old["depth"]==doc["sha256"]["originalDepth"]) if old else None)
    print(folder.name,doc["covered"],doc["failures"],"qualified",result["qualified"],flush=True)
    return result


def reference_match(results,prior_results):
    def identity(row):
        sha = row["audit"]["sha256"]
        return (row["adapter"],row["files"]["view.bin"],
                *(sha[k] for k in ("original","sourceIds","sourceNormalU","sourceVelocityV","sourceGradients",
                                   "originalDepth","visibleDepth","visibility")))
    keys = {(r["view"],r["mode"]):identity(r) for r in results}
    baseline = {(r["view"],r["mode"]):identity(r) for r in prior_results}
    require(keys==baseline and len(keys)==len(results)==len(prior_results)==8,
            "Changed forward attributes, camera, visibility IDs, source order or depth")


def main(tag,backend,snap=False,correct=False):
    require(Path.cwd().resolve()==ROOT and HOME.resolve()==HOME and re.fullmatch("[a-z][a-z0-9-]{0,45}",tag),
            "Use a fresh checkout-local tag")
    root = HOME/tag
    root.mkdir(exist_ok=False)
    results = []
    report = dict(schema="RVX.Visibility.Study.v1",backend=backend,qualified=False,status="invalid",results=results,
                  setup="corrected" if correct else "grid256" if snap else "analytic",
                  limits=LIMITS,extent=[2560,1440],textureSize=2048,
                  scope="Offscreen visibility reconstruction against the forward raster, before material shading.",
                  metrics="L2 error. Gradient uses the larger error of the two fine derivatives. Nearest-rank quantiles.",
                  groups="Four-neighbor triangle-ID boundaries. Micro area below 1 px² before viewport clipping. Near-plane crossings separate.")
    try:
        files = [EXE,gorge.MESH,gorge.MANIFEST,gorge.MODEL,COMPANION,*EXE.parent.glob("*.dll"),
                 *HERE.glob("*.h"),*HERE.glob("*.hlsl*"),Path(__file__).resolve(),
                 *(HERE.parent/name for name in ("Resident.cpp","gorge.py","resident.py","cooked.py","leaves.py","stage.py")),
                 Path(gorge.geo.__file__).resolve(),ROOT/"Tests/Common/VirtualGeometryNative.h",
                 ROOT/"Tests/Common/VirtualGeometryStable.h"]
        pins = {p.relative_to(ROOT).as_posix():digest(p) for p in files}
        if snap or correct:
            before = HOME/("visibility-"+backend)/"result.json"
            prior_doc = json.loads(before.read_bytes())
            require(prior_doc["schema"]==report["schema"] and prior_doc["backend"]==backend and
                    prior_doc["status"]=="measured" and prior_doc.get("setup","analytic")=="analytic",
                    "An original full precision study is required for the snapped comparison")
            report["reference"] = pins[before.relative_to(ROOT).as_posix()] = digest(before)
        require(pins[gorge.MESH.relative_to(ROOT).as_posix()]==gorge.SOURCE,"Unexpected source mesh")
        meshes,records,materials,bookmarks = gorge.inputs()
        gorge.expand(meshes,records,COMPANION,128,materials)
        indices = []
        base = 0
        for record in records:
            mesh = meshes[record["meshIndex"]]
            indices.append((base+mesh.triangles).astype("<u4"))
            base += len(mesh.positions)
        triangles = sum(len(x) for x in indices)
        require(len(records)==24 and triangles==1683858,"Wrong expanded Gorge geometry")
        import hashlib
        source_hash = hashlib.sha256(np.concatenate(indices).tobytes()).hexdigest()
        save(root/"launch.json",dict(pins=pins,backend=backend,records=records,bookmarks=bookmarks,
                                     sourceIndexSha256=source_hash,triangles=triangles))
        report.update(launch=digest(root/"launch.json"),triangles=triangles,instances=len(records))
        history = prior(backend)
        for name in VIEWS:
            for mode in MODES:
                results.append(frame(root,name,mode,backend,records,bookmarks[name],triangles,source_hash,history,snap,correct))
        if snap or correct:
            reference_match(results,prior_doc["results"])
            report["referenceUnchanged"] = True
        devices = {r["adapter"] for r in results}
        require(len(devices)==1,"Adapter changed across frames")
        for r in results:
            require(all(digest(root/r["directory"]/k)==v for k,v in r["files"].items()),"Output evidence changed")
        require(digest(root/"launch.json")==report["launch"] and all(digest(ROOT/k)==v for k,v in pins.items()),
                "Changed study inputs")
        controls = {name:camera_control({r["mode"]:r["audit"]["sha256"] for r in results if r["view"]==name})
                    for name in VIEWS}
        report.update(status="measured",adapter=devices.pop(),cameraControls=controls,
                      qualified=all(r["qualified"] for r in results) and all(c["passed"] for c in controls.values()),
                      qualifiedFrames=sum(r["qualified"] for r in results))
    except Exception as exc:
        report["error"] = f"{type(exc).__name__}: {exc}"
        raise
    finally:
        save(root/"result.json",report)


if __name__=="__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--backend",required=True,choices=("dx12","vulkan"))
    policy = parser.add_mutually_exclusive_group()
    policy.add_argument("--snap",action="store_true",help="Reconstruct on the experimental 1/256-pixel grid")
    policy.add_argument("--correct",action="store_true",help="Fit grid adjustments to screen-linear raster weights")
    main(**vars(parser.parse_args()))
