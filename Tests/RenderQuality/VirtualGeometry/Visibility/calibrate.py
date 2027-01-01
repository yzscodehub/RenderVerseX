"""Compare CPU raster-grid hypotheses to archived N5 extrema, without drawing."""
import argparse
import hashlib
import json
import mmap
import os
from pathlib import Path
import re
import sys

for variable in ("OPENBLAS_NUM_THREADS", "MKL_NUM_THREADS", "OMP_NUM_THREADS"):
    os.environ[variable] = "1"
import numpy as np

HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(HERE.parent/"Correspondence"), str(HERE.parent)]
import gorge
import inputs
from cooked import require
from stage import HOME, ROOT, digest, save

REPORTS = {
    "dx12": "db6dd104c8d729fa73dffadc205d9d1c26a41dff6fc3f8a5861eab968c26b7e5",
    "vulkan": "abb27162a453f5b4982d63b363003c47e430fc684c5cb499bc6b119085d38047",
}
METRICS = ("gradientTexels", "uvTexels", "normal")
HALF = np.array([1280,-720], dtype=np.float32)
MODELS = {f"round{n}": ("rcp", n) for n in (16,64,128,256,512,1024)}
MODELS.update(floor256=("rcp",-256), doubleViewport256=("double",256),
              divide256=("divide",256), ndcFirst256=("ndc",256))


def verified(path, expected):
    require(path.resolve(strict=True) == path and path.stat().st_size <= 2*1024*1024, "Invalid evidence path")
    raw = path.read_bytes()
    require(hashlib.sha256(raw).hexdigest() == expected, f"Evidence changed: {path}")
    return raw


def read_stream(blob, mesh, name, components, count):
    start = gorge.geo._locate(blob, f"RVX_MESH_{mesh}_BEGIN".encode())
    end = gorge.geo._locate(blob, f"RVX_MESH_{mesh}_INDEX_DATA_BEGIN".encode(),start)
    fields = gorge.geo._fields(blob[start:end])
    key = f"mesh.{mesh}."
    indices = [i for i in range(int(fields[key+"attributeCount"])) if fields[key+f"attribute.{i}.name"] == name]
    require(len(indices) == 1, "Missing or duplicated attribute")
    prefix = key+f"attribute.{indices[0]}."
    require(fields[prefix+"type"] == "Float" and int(fields[prefix+"components"]) == components and
            int(fields[prefix+"byteSize"]) == count*components*4, "Changed vertex layout")
    marker = f"RVX_MESH_{mesh}_ATTRIBUTE_{indices[0]}_DATA_BEGIN name={name}".encode()
    offset = gorge.geo._locate(blob,b"\n",gorge.geo._locate(blob,marker,end))+1
    return np.frombuffer(blob,"<f4",count*components,offset).reshape(count,components).astype(float)


def source():
    meshes,records,_,bookmarks = gorge.inputs()
    streams = {}
    with gorge.MESH.open("rb") as f, mmap.mmap(f.fileno(),0,access=mmap.ACCESS_READ) as blob:
        for index,m in meshes.items():
            streams[index] = tuple(read_stream(blob,index,key,width,len(m.positions))
                                   for key,width in (("uv",2),("normal",3)))
    base,order = 0,hashlib.sha256()
    for record in records:
        m = meshes[record["meshIndex"]]
        order.update((base+m.triangles).astype("<u4").tobytes())
        base += len(m.positions)
    return meshes,streams,records,bookmarks,order.hexdigest()


def triangle(data, identity):
    meshes,streams,records,_,_ = data
    local = identity-1
    require(local >= 0, "Background has no source triangle")
    for instance,record in enumerate(records):
        index = record["meshIndex"]
        m = meshes[index]
        if local < len(m.triangles):
            ids = m.triangles[local]
            world = np.asarray(record["worldMatrix"], dtype="<f4")[:3]
            points = gorge.transform(m.positions[ids],world)
            uv,normal = streams[index]
            binding = dict(instance=instance,nodeIndex=record["nodeIndex"],mesh=index,localTriangle=local,
                           vertices=ids.tolist())
            return np.column_stack((points,np.ones(3,dtype="f"))),uv[ids],inputs.transform_normals(normal[ids],world),binding
        local -= len(m.triangles)
    raise ValueError("Unknown visible triangle")


def project(points, matrix):
    # Model four sequential float32 fused multiply-adds per clip component.
    clip = np.zeros((3,4),dtype="f")
    for i in range(4):
        clip = (clip.astype(float)+points[:,i:i+1].astype(float)*matrix[None,:,i]).astype("f")
    return clip


def screen(c, method):
    xy,w = c[:,:2],c[:,3:4]
    if method == "double":
        return xy.astype(float)/w*HALF+abs(HALF)
    if method == "ndc":
        return (xy/w+np.sign(HALF))*HALF
    return (xy/w if method == "divide" else xy*(1/w))*HALF+abs(HALF)


def quad(x,y):
    signs = np.array([1-2*(x%2),1-2*(y%2)])
    return np.array([[0.,0.],[signs[0],0.],[0.,signs[1]]])+[x+.5,y+.5],signs[:,None]


def raster(xy,w,points,signs,uv):
    matrix = np.column_stack((xy,np.ones(3))).T
    affine = np.linalg.solve(matrix,np.column_stack((points,np.ones(3))).T).T
    coeff = affine/w
    denom = coeff.sum(axis=1,keepdims=True)
    if np.any(abs(denom) < 1.e-15):
        raise np.linalg.LinAlgError("Singular perspective divide")
    weights = coeff/denom
    p = weights@uv
    return dict(uv=p[0],gradient=(p[1:]-p[0])*signs,weights=weights[0],affine=affine[0],
                reciprocalW=denom[:,0],area=abs(float(np.linalg.det(matrix)))*.5)


def resolve(clip,points,signs,uv):
    q = (points.astype("f")-abs(HALF))/HALF
    a,b,c = (clip[None,:,:2]-q[:,None,:].astype(float)*clip[None,:,3:4]).astype("f").transpose(1,0,2)
    def cross(u,v):
        return u[:,0]*v[:,1]-u[:,1]*v[:,0]
    w = np.array([cross(b,c),cross(c,a),cross(a,b)]).T
    w /= w.sum(axis=1,keepdims=True)
    p = uv[0]+w[:,1:]@(uv[1:]-uv[0])
    return p[0],(p[1:]-p[0])*signs


def compare(x,y,points,matrix,uv,normals,metric,actual):
    quad_points,signs = quad(x,y)
    clip = project(points,matrix)
    require(np.all(clip[:,[2,3]]>0) and actual>0, "Near-plane crossing or invalid extremum")
    raw_uv,raw_grad = resolve(clip,quad_points,signs,uv)
    raw = raster(screen(clip,"double"),clip[:,3],quad_points,signs,uv)
    models = {}
    for key,(method,n) in MODELS.items():
        pixels = screen(clip,method)
        snapped = np.rint(pixels*n)/n if n>0 else np.floor(pixels*(-n))/(-n)
        try:
            candidate = raster(snapped,clip[:,3],quad_points,signs,uv)
        except np.linalg.LinAlgError:
            models[key] = dict(degenerate=True)
            continue
        errors = dict(gradientTexels=np.linalg.norm(candidate["gradient"]-raw_grad,axis=1).max()*2048,
                      uvTexels=np.linalg.norm(candidate["uv"]-raw_uv)*2048,
                      normal=np.linalg.norm(normals.T@raw["weights"]-normals.T@candidate["weights"]))
        prediction = float(errors[metric])
        models[key] = dict(degenerate=False,prediction=prediction,relativeError=abs(prediction/actual-1),
                           outside=bool(candidate["affine"].min() < -1.e-6))
    return models


def hero_detail(x,y,points,matrix,uv):
    # Show conditioning separately with double precision before either snap.
    c = points.astype(float)@matrix.astype(float).T
    s = screen(c,"double")
    q,signs = quad(x,y)
    result = dict(canonicalCenters=q.tolist(),clipW=c[:,3].tolist(),uv=uv.tolist())
    for name,p in (("unsnapped",s),("round256",np.rint(s*256)/256)):
        v = raster(p,c[:,3],q,signs,uv)
        result[name] = dict(screen=p.tolist(),areaPixelsSquared=v["area"],
                            affineCenter=v["affine"].tolist(),reciprocalW=v["reciprocalW"].tolist(),
                            gradientTexels=(2048*v["gradient"]).tolist())
    return result


def extrema(groups,backend):
    unique = {}
    for group,g in groups.items():
        if not g["compared"]:
            continue
        for metric in METRICS:
            entry = g[metric]
            if not entry["over"]:
                continue
            x,y,face = entry["worst"]
            key = (x,1439-y if backend=="vulkan" else y,face,metric)
            hit = unique.setdefault(key,dict(nativeXY=[x,y],actual=entry["max"],groups=[]))
            require(hit["actual"] == entry["max"], "Conflicting extrema for the same pixel")
            hit["groups"].append(group)
    return unique


def summarize(samples):
    out = {}
    for key in MODELS:
        rows = [r["models"][key] for r in samples if not r["models"][key]["degenerate"]]
        errors = [item["relativeError"] for item in rows]
        out[key] = dict(degenerate=len(samples)-len(rows),outside=sum(r["outside"] for r in rows),
                        withinTenPercent=sum(e < .1 for e in errors),
                        medianRelativeError=float(np.median(errors)) if rows else None,
                        p90RelativeError=float(np.percentile(errors,90)) if rows else None)
    return out


def analyze(backend,data):
    root = HOME/("visibility-"+backend)
    report = json.loads(verified(root/"result.json",REPORTS[backend]))
    launch = json.loads(verified(root/"launch.json",report["launch"]))
    _,_,records,bookmarks,order = data
    require(report["backend"] == launch["backend"] == backend and report["status"]=="measured" and
            report["extent"]==[2560,1440] and report["textureSize"]==2048 and
            len(records)==24 and records==launch["records"] and bookmarks==launch["bookmarks"] and
            order==launch["sourceIndexSha256"], "Unbound geometry or views")
    for file in (gorge.MESH,gorge.MODEL,gorge.MANIFEST,Path(gorge.__file__),Path(gorge.geo.__file__)):
        require(digest(file)==launch["pins"][file.relative_to(ROOT).as_posix()], "Changed input: "+str(file))
    frames,samples = {},[]
    detail = None
    for entry in report["results"]:
        view,mode = entry["view"],entry["mode"]
        name = f"{view}-{mode}"
        require(view in ("hero","forest") and mode in ("motion","still","analytic","jitter") and
                name==entry["directory"] and name not in frames, "Unknown or repeated view")
        frames[name] = {k:entry["files"][k] for k in ("out/audit.json","view.bin")}
        audit = json.loads(verified(root/name/"out/audit.json",frames[name]["out/audit.json"]))
        raw = verified(root/name/"view.bin",frames[name]["view.bin"])
        require(audit==entry["audit"] and audit["sha256"]["original"]==order and
                raw==gorge.encode(records,*gorge.cameras(bookmarks[view],mode)), "Changed native view or audit")
        if mode not in ("motion","jitter"):
            continue
        matrix = np.frombuffer(raw,"<f4",16,12).reshape(4,4)
        for (x,y,face,metric),row in extrema(audit["groups"],backend).items():
            points,uv,normals,binding = triangle(data,face)
            models = compare(x,y,points,matrix,uv,normals,metric,row["actual"])
            samples.append(dict(**row,frame=name,canonicalXY=[x,y],id=face,metric=metric,models=models,**binding))
            if name=="hero-motion" and face==387694 and metric=="gradientTexels":
                detail = hero_detail(x,y,points,matrix,uv)
    require(len(frames)==8 and len(samples)==23 and detail, "Historical extrema population changed")
    return dict(backend=backend,adapter=report["adapter"],reportSha256=REPORTS[backend],
                launchSha256=report["launch"],frames=frames,sampleCount=len(samples),samples=samples,
                summary=summarize(samples),hero387694=detail,sourceIndexSha256=order)


def main(tag):
    require(Path.cwd().resolve()==ROOT and HOME.resolve()==HOME and re.fullmatch("[a-z][a-z0-9-]{0,40}",tag),
            "Expected a fresh local VG tag")
    data = source()
    runs = {api:analyze(api,data) for api in REPORTS}
    result = dict(schema="RVX.Visibility.GridEvidence.v1",runs=runs,numpy=np.__version__,meshSha256=gorge.SOURCE,
                  tools={p.relative_to(ROOT).as_posix():digest(p) for p in
                         (Path(__file__).resolve(),Path(inputs.__file__),Path(gorge.__file__),Path(gorge.geo.__file__))},
                  selection="Motion and jitter only. One over-limit gradient, UV or normal maximum per group, "
                            "deduplicated by frame, pixel, ID and metric. Vulkan y is reflected to DX orientation.",
                  model="Sequential float32 FMA projection. Float32 homogeneous residuals for UV and gradients, "
                        "double screen solve for normals. Nearest-even viewport grid unless named floor. "
                        "Compare predicted L2 difference to archived magnitude. Quantiles exclude singular cases.",
                  limitations=["Extrema are selected, not a representative population. No per-pixel attachment dump.",
                               "An arithmetic hypothesis, not a driver guarantee or replacement qualification. "
                               "Projection evaluation order can move a vertex across a grid rounding boundary.",
                               "Hero detail uses a separate float64 projection to illustrate helper conditioning. "
                               "No calibration of clipping or eye-plane intersections."])
    folder = HOME/tag
    folder.mkdir()
    save(folder/"result.json",result)
    for api,run in runs.items():
        print(api,run["sampleCount"],run["summary"]["round256"])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    main(**vars(parser.parse_args()))
