"""Which measured rock pixels keep a usable surface identity across a geometry cut?"""
import argparse
from collections import Counter
from dataclasses import dataclass
import hashlib
import math
import os
from pathlib import Path
import re
import sys

for variable in ("OPENBLAS_NUM_THREADS","OMP_NUM_THREADS","MKL_NUM_THREADS"):
    os.environ[variable] = "1"

import numpy as np

HERE = Path(__file__).resolve().parent
sys.path.insert(0,str(HERE.parent))
from cooked import require
from stage import HOME, ROOT, digest, save
from inverse import UVIndex, area_ratio, mutual

WIDTH, HEIGHT = 2560, 1440
LIMITS = dict(minWeight=.0001, pixelCenter=.10, depthULP=8, normalResidual=.005, remapPixels=1.,
              jacobianMin=.5, jacobianMax=2., cosine=.95, texelSize=2048, uvTexels=.25)


def project(world, rows, api):
    """Raster coordinates, including the native viewport's Y convention."""
    require(api in ("dx12","vulkan"), "Unknown projection convention")
    q = world @ rows[:,:3].T + rows[:,3]
    z = q[:,3]
    ok = (np.isfinite(q).all(axis=1) & (z>1.e-6) & (q[:,2]>=0.) & (q[:,2]<=z))
    ndc = q[:,:3]/np.where(ok,z,1.)[:,None]
    ndc[:,0] = (ndc[:,0]+1.)*(WIDTH/2)
    ndc[:,1] = (1.+ndc[:,1]*(-1. if api=="dx12" else 1.))*(HEIGHT/2)
    return ndc,ok


@dataclass
class Hits:
    faces: np.ndarray
    bary: np.ndarray
    position: np.ndarray
    normal: np.ndarray


class Layer:
    def __init__(self,instance,role,uv,indices):
        self.scene = instance["ordinal"]
        self.role = role
        self.faces = instance[role]
        self.base = int(instance[role+"Base"])
        self.kept = instance["kept"] if role=="budget" else np.arange(len(self.faces))
        self.vertices,self.normals,self.uv = instance["world"],instance["normals"],uv
        require(len(self.kept)==len(self.faces) and np.all(np.diff(self.kept)>0) and
                self.faces.shape[1:]==(3,) and self.vertices.shape==self.normals.shape==(len(uv),3),
                "Inconsistent face correspondence")
        key = hashlib.sha256(self.faces.astype("<u4",copy=False).tobytes()).digest()
        if key not in indices:
            indices[key] = UVIndex(uv,self.faces)
        self.index = indices[key]

    def hits(self,q,cache):
        if id(self.index) not in cache:
            cache[id(self.index)] = self.index.query(q)
        ids,w = cache[id(self.index)]
        corners = self.faces[ids]
        p = np.einsum("ij,ijk->ik",w,self.vertices[corners])
        n = np.einsum("ij,ijk->ik",w,self.normals[corners])
        return Hits(ids,w,p,n)


def identify(layers, image, x, y, matrix, api):
    """Bind interpolated UV to one visible triangle, without assuming an unchanged ID."""
    found,cache = [],{}
    q = image["uv"][y,x].astype(float)
    z = image["depth"][y,x]
    n = image["normal"][y,x,:3].astype(float)
    if image["material"][y,x]!=11 or not np.isfinite(q).all() or not np.isfinite(n).all() or not 0.<=z<1.:
        return None
    for layer in layers:
        hits = layer.hits(q,cache)
        if not len(hits.faces):
            continue
        screen,valid = project(hits.position,matrix,api)
        valid &= np.hypot(screen[:,0]-x-.5,screen[:,1]-y-.5)<=LIMITS["pixelCenter"]
        valid &= np.abs(screen[:,2]-float(z)) <= LIMITS["depthULP"]*float(np.spacing(np.float32(z)))
        valid &= np.linalg.norm(hits.normal-n,axis=1) <= LIMITS["normalResidual"]
        for i in np.flatnonzero(valid):
            found.append((layer,hits,int(i)))
    if len(found)!=1 or min(found[0][1].bary[found[0][2]])<=LIMITS["minWeight"]:
        return None
    return found[0]


def map_center(source,current,matrices,api):
    """Conservative mutual matching in one instance; no interpolation across UV charts."""
    layer,a,i = source
    target,b,j = current
    if layer.scene!=target.scene:
        return dict(reason="differentInstance")
    sa,fb = int(a.faces[i]),int(b.faces[j])
    report = dict(sourceId=layer.base+sa,visibleTargetId=target.base+fb,instance=int(layer.scene),
                  samePacked=bool(layer.base+sa==target.base+fb),
                  sameSourceFace=bool(layer.kept[sa]==target.kept[fb]),
                  sourceRemoved=bool(layer.kept[sa] not in target.kept))
    sourceIds = layer.faces[sa]
    q = a.bary[i] @ layer.uv[sourceIds]
    targetHits = target.hits(q,{})
    k = mutual(a.position,targetHits.position,i)
    if k is None or mutual(targetHits.position,a.position,k)!=i:
        return dict(report,reason="nonreciprocal")
    t = int(targetHits.faces[k])
    if min(targetHits.bary[k])<=LIMITS["minWeight"]:
        return dict(report,reason="targetEdge")
    ti = target.faces[t]
    ratio = area_ratio(layer.vertices[sourceIds],layer.uv[sourceIds],target.vertices[ti],target.uv[ti])
    if ratio is None or not math.isfinite(ratio) or ratio<=0:
        return dict(report,reason="area")
    report.update(mappedId=target.base+t,jacobian=float(ratio),sameTriangle=bool(t==fb),
                  driftMetres=float(np.linalg.norm(a.position[i]-targetHits.position[k])))
    if t!=fb:
        return dict(report,reason="differentVisibleFace")
    positions = np.stack((a.position[i],targetHits.position[k]))
    moves = []
    for matrix in matrices:
        screen,ok = project(positions,matrix,api)
        if not np.all(ok):
            return dict(report,reason="clipped")
        moves.append(float(np.linalg.norm(screen[0,:2]-screen[1,:2])))
    norms = np.linalg.norm(a.normal[i])*np.linalg.norm(targetHits.normal[k])
    if not np.isfinite(norms) or norms<1.e-6:
        return dict(report,reason="degenerateNormal")
    normal = float(np.dot(a.normal[i],targetHits.normal[k])/norms)
    shift = float(LIMITS["texelSize"]*np.linalg.norm(q-b.bary[j]@target.uv[target.faces[fb]]))
    report.update(maxShiftPixels=max(moves),normalCosine=normal,textureShift=shift)
    if not LIMITS["jacobianMin"]<=ratio<=LIMITS["jacobianMax"]:
        reason = "areaScale"
    elif normal<LIMITS["cosine"]:
        reason = "normal"
    elif max(moves)>LIMITS["remapPixels"]:
        reason = "projectedShift"
    elif shift>LIMITS["uvTexels"]:
        reason = "textureShift"
    else:
        reason = "candidate"
    return dict(report,reason=reason)


def remap(source,current,matrices,api):
    # Mutuality at q does not prove that the other raster sample q' lies
    # inside the same chart. Run the reverse search from that actual center.
    row = map_center(source,current,matrices,api)
    if row["reason"] not in ("candidate","textureShift"):
        return row
    back = map_center(current,source,matrices,api)
    row["firstCenter"] = row["reason"]
    row["secondCenter"] = back["reason"]
    if back["reason"] not in ("candidate","textureShift"):
        row["reason"] = "reverse_"+back["reason"]
        return row
    require(back["sourceId"]==row["mappedId"] and back["mappedId"]==row["sourceId"] and
            math.isclose(row["jacobian"]*back["jacobian"],1.,rel_tol=1.e-10) and
            math.isclose(row["textureShift"],back["textureShift"],abs_tol=1.e-8),
            "Reversed faces, area or observed UV difference changed")
    row["reverseShiftPixels"] = back["maxShiftPixels"]
    row["reverseNormalCosine"] = back["normalCosine"]
    if back["reason"]=="textureShift":
        row["reason"] = "textureShift"
    return row


def summary(rows):
    counts = dict(Counter(r["reason"] for r in rows))
    linked = [r for r in rows if "jacobian" in r]
    both = [r for r in rows if "samePacked" in r]
    good = [r for r in linked if r["reason"]=="candidate"]
    def metric(key):
        v = [r[key] for r in rows if key in r]
        if not v:
            return None
        return dict(count=len(v),min=min(v),median=float(np.median(v)),
                    p95=float(np.percentile(v,95)),max=max(v))
    return dict(pixels=len(rows),reasons=counts,sameInstance=len(both),
                samePacked=sum(r["samePacked"] for r in both),
                sameSourceFace=sum(r["sameSourceFace"] for r in both),
                removed=sum(r["sourceRemoved"] for r in both),reciprocal=len(linked),
                visibleMappedFace=sum(r["sameTriangle"] for r in linked),
                candidates=len(good),mappedRemoved=sum(r["sourceRemoved"] for r in good),
                firstCenterCandidates=sum(r.get("firstCenter")=="candidate" for r in rows),
                bothCenters=sum("reverseShiftPixels" in r for r in rows),
                **{k:metric(k) for k in ("jacobian","driftMetres","maxShiftPixels","normalCosine","textureShift")})


def inspect(data,layers,api,root):
    views = data["buffers"][api]
    a,b = views["original"],views["budget"]
    material = (a["material"]==11)&(b["material"]==11)
    changed = np.zeros_like(material)
    for k in ("uv","normal","depth"):
        mask = a[k]!=b[k]
        changed |= np.any(mask,axis=2) if mask.ndim==3 else mask
    actual = np.flatnonzero(changed & material)
    pool = np.flatnonzero(~changed & material)
    require(0<len(actual)<=len(pool) and len(actual)<=5000, "Unexpected changed rock count")
    control = pool[np.linspace(0,len(pool)-1,len(actual),dtype=np.int64)]
    groups = {}
    for kind,pixels in (("changed",actual),("unchanged",control)):
        rows = []
        for ordinal in pixels:
            y,x = divmod(int(ordinal),WIDTH)
            before = identify(layers["original"],a,x,y,data["current"],api)
            after = identify(layers["budget"],b,x,y,data["current"],api)
            if before is None:
                row = dict(reason="unconfirmedSource")
            elif after is None:
                row = dict(reason="unconfirmedTarget")
            else:
                row = remap(before,after,[data["current"],data["previous"]],api)
            rows.append(dict(pixel=int(ordinal),**row))
        stats = summary(rows)
        require(sum(stats["reasons"].values())==len(rows) and len(rows)>100 and
                stats["sameInstance"]>0 and stats["reciprocal"]>0,"Unusable measurement or incomplete population")
        if kind=="unchanged":
            require(stats["candidates"]>=.95*len(rows),"Identity control lost more than 5% of unchanged pixels")
        path = root/f"{api}-{kind}.json"
        save(path,rows)
        groups[kind] = dict(stats,evidence=digest(path))
        print(api,kind,stats["reasons"],"old IDs",stats["samePacked"],"same face",stats["sameSourceFace"],
              "reciprocal",stats["reciprocal"],"candidates",stats["candidates"],flush=True)
    return dict(materialPixels=int(material.sum()),changedOutsideMaterial=int((changed & ~material).sum()),**groups)


def main(tag):
    import inputs
    require(ROOT==Path.cwd().resolve() and HOME.resolve()==HOME and re.fullmatch("[a-z][a-z0-9-]{0,36}",tag),
            "Expected isolated output")
    root = HOME/tag
    root.mkdir()
    report = dict(schema="RVX.CrossLevelIdentity.v2",measured=False,limits=LIMITS,
                  scope="Same-material 211 distant native cuts. Offline correspondence only. Does not reuse lighting.",
                  source="All changed centers plus an evenly spaced unchanged control of the same size.")
    try:
        data = inputs.load()
        pins = dict(data["pins"])
        for name in ("inputs.py","inverse.py","mapping.py"):
            p = HERE/name
            pins[p.relative_to(ROOT).as_posix()] = digest(p)
        report["pins"] = pins
        indices = {}
        matrices = [data["current"],data["previous"]]
        require(len(data["instances"])==9 and len({r["ordinal"] for r in data["instances"]})==9 and
                all(m.shape==(4,4) and np.isfinite(m).all() for m in matrices),"Wrong instance or view count")
        layers = {role:[Layer(r,role,data["uv"],indices) for r in data["instances"]]
                  for role in ("original","budget")}
        report["layouts"] = len(indices)
        report["backends"] = {api:inspect(data,layers,api,root) for api in ("dx12","vulkan")}
        require(all(digest(ROOT/k)==v for k,v in pins.items()), "Original evidence changed")
        report["measured"] = True
    except Exception as exc:
        report["error"] = f"{type(exc).__name__}: {exc}"
        raise
    finally:
        save(root/"result.json",report)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    main(parser.parse_args().tag)
