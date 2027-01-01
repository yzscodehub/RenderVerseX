"""A geometry-only screen for cold-filter footprints. Never substitute it for the native gates.

The four-pixel lattice exactly samples each 4/8/16 step, but it cannot see
every midpoint or the one-pixel slope and records the selected lobe normal
rather than every diffuse normal. The only purpose is to choose a candidate
for the real GPU test at a bright trim boundary.
"""
from pathlib import Path
import argparse
import sys

import numpy as np

import compare_recovery as compare
from compare_recovery import evidence, capture, history_host, quality, HOME, digest, require
from witness import oct_normal


def shift(a,dx,dy):
    result = np.roll(a,(-dy,-dx),axis=(0,1))
    # The probe windows have a halo. Out-of-grid taps must not wrap.
    if dy<0: result[:-dy] = 0
    if dy>0: result[-dy:] = 0
    if dx<0: result[:,:-dx] = 0
    if dx>0: result[:,-dx:] = 0
    return result


def symmetric(wp,wm):
    shared = np.minimum(wp,wm)
    return shared,shared


def model(data,material,z,n,age,paired):
    def distance(value):
        return .01/np.maximum(.00005,1.0001-value)
    def slope(dx,dy):
        a = z-shift(z,-dx,-dy)
        b = shift(z,dx,dy)-z
        return np.where(np.abs(a)<np.abs(b),a,b)
    sx,sy = slope(1,0),slope(0,1)
    coeff = (1.,2/3.,1/6.)
    valid = data[...,3]>.999
    y = np.einsum("...k,k->...",data[...,:3],quality.Y)
    for s in (1,2,4):
        total = np.ones_like(y)
        acc = y.copy()
        tol = np.maximum(.003,distance(z)*(.0025+.002*s))
        def weight(dx,dy):
            dot = (n*shift(n,dx,dy)).sum(-1)
            dev = np.abs(distance(shift(z,dx,dy))-distance(z+dx*sx+dy*sy))/tol
            ok = (shift(material,dx,dy)==material)&shift(valid,dx,dy)&(dot>=.94)&(dev<=2.)
            if not (dx%2 or dy%2):
                ok &= ((shift(material,dx//2,dy//2)==material)&
                       (np.abs(distance(shift(z,dx//2,dy//2))-distance(z+.5*(dx*sx+dy*sy)))<=tol))
            return ok*np.exp2(-32*(1.-np.clip(dot,0,1))-dev*dev)
        for j in range(3):
            for i in range(1 if j==0 else -2,3):
                dx,dy=s*i,s*j
                k=coeff[abs(i)]*coeff[j]
                wp,wm = weight(dx,dy)*k,weight(-dx,-dy)*k
                if paired:
                    wp,wm = symmetric(wp,wm)
                acc += shift(y,dx,dy)*wp + shift(y,-dx,-dy)*wm
                total += wp+wm
        blend = np.clip(1-(age-1)*s/16,0.,1.)
        y = np.where(valid,y+(acc/total-y)*blend,y)
    return y


def score(pins, pose, tick, original):
    labels = (original["control"],original["trial"],original["warm"])
    groups = [evidence.bind(k,pins) for k in labels]
    folders, rows, planes = [],[],[]
    for name, group in zip(labels,groups,strict=True):
        row, = [r for r in group["runs"] if r["tick"]==tick and r["pose"].removeprefix("warm")==pose]
        folder = evidence.frame(HOME/name,row,pins)
        folders.append(folder)
        rows.append(row)
        planes.append(history_host.read(folder,row["frame"])[1])
    require(all(np.array_equal(planes[0][k],planes[1][k]) for k in ("input","depth","candidate")),
            "Mismatched screen control")
    guide = capture.readback.read(folders[0])
    actual = np.array([np.einsum("...c,c->...",p["output"][...,:3],quality.Y)/row["controls"]["preExposure"]
                       for p,row in zip(planes,rows,strict=True)])
    normals = oct_normal(guide["guide"])
    out = {}
    masks = compare.window_masks(pose)
    for key in (*compare.QUIET,*compare.EDGES):
        x,y,w,h = quality.windows(pose)[key]
        span = np.s_[max(0,y//4-17):(y+h)//4+18,max(0,x//4-17):(x+w)//4+18]
        grid = planes[0]["input"][span]
        chosen = masks[key][2::4,2::4][span] & (grid[...,3]>.999)
        require(chosen.any(),"No model samples")
        baseline,first,warm = actual[(slice(None),*span)]
        frames = dict(original=baseline,firstNative=first)
        for paired in (False,True):
            values = model(grid,guide["material"][span],guide["depth"][span].astype("f8"),normals[span],
                           rows[0]["recovery"]["age"],paired)
            frames["symmetric" if paired else "independent"] = values/rows[0]["controls"]["preExposure"]
        out[key] = {n:float(np.abs(frame[chosen]-warm[chosen]).mean()) for n,frame in frames.items()}
    return out


def main(tag):
    root = capture.destination(tag)
    pins = {p:digest(p) for p in (Path(__file__).resolve(),Path(compare.__file__),Path(quality.__file__),
                                  Path(sys.modules["witness"].__file__),Path(history_host.__file__))}
    result = dict(schema="RVX.Irradiance.SpatialSupport.v1",passed=False,backend="dx12",seed=2603,
                  scope="Sparse preselection only. Different guides, precision and slopes from native.")
    original = evidence.bind("spec-bound-timeline-judge-dx",pins)
    require(original["quality"]["exceptions"]==["object-120-windowEdge-error"],"Unexpected starting point")
    summary = {}
    for pose in ("cut","object"):
        for tick in (118,120):
            summary[f"{pose}-{tick}"] = score(pins,pose,tick,original)
    capture.verify(pins)
    root.mkdir()
    result.update(observations=summary, passed=True, pins={str(p):h for p,h in pins.items()})
    capture.write_json(root/"result.json",result)
    print("Sparse, before native verification:",summary["object-120"]["windowEdge"])


if __name__=="__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("tag")
    main(**vars(cli.parse_args()))
