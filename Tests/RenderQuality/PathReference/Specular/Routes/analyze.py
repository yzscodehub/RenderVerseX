"""Identify the first diverging reflection stage in a single submitted graph."""
from pathlib import Path
import argparse

import probe
from probe import HOME, capture, evidence, np, require, digest, readback, verify
from capture import destination, write_json


def delta(x,y):
    require(x.shape==y.shape and x.dtype==y.dtype,"Mismatched signal format")
    d=np.abs(x.astype(np.float32)-y.astype(np.float32))
    nz=d!=0
    return dict(changed=int(nz.sum()),peak=float(d.max()),mae=float(d.mean(dtype=np.float64)))


def check_planes(full,folder,row):
    inputs=readback.read(folder)
    for k in ("depth","guide"):
        require(np.array_equal(full[k][2::4,2::4],inputs[k]),"Unrelated sensor "+k)
    require(np.array_equal(full["route"][2::4,2::4],np.rint(inputs["route"]*255).astype(np.uint8)),
            "R8 route was not read from the same resolve")
    require(all(np.isfinite(v).all() for v in full.values()),"Nonfinite intermediate surface")
    constants=full["constants"].view("<f4")
    camera=row["controls"]["camera"]
    for i,name in ((460,"inverse"),(476,"vp")):
        require(np.all(constants[:,i:i+16]==np.asarray(camera[name],dtype=np.float32)), "Camera mismatch in SSR")
    require(np.all(constants[:,16:19]==np.array(camera["eye"],dtype=np.float32)) and
            np.all(constants[12:,:2]==[2560,1440]) and np.all(constants[12:,4:6]==[1280,720]),
            "Not the full/high sensor and half-resolution trace")
    flags=full["constants"].view("<u4")[12,15]
    z=full["depth"]
    expected=full["hiz0"]
    require(np.all((z>=0)&(z<=1)) and np.all((expected>=0)&(expected<=constants[12,8])),"Invalid Hi-Z base")
    for i in range(1,6):
        h,w=expected.shape
        expected=expected.reshape(h//2,2,w//2,2).min(axis=(1,3))
        require(np.array_equal(expected,full[f"hiz{i}"]),"Hi-Z reduction is not conservative")
    background=(z<=1.e-6 if flags&1 else z>=1-1.e-6)
    predicted=np.where(background,0,full["hiz0"])[1::2,1::2]
    alpha=full["raw"][...,3].astype(np.float32)
    precision=2**-10*np.maximum(np.abs(predicted),2**-14)+1.e-7
    confidence=full["confidence"]
    return dict(oddPixelAlphaExceptions=int(np.count_nonzero(np.abs(alpha-predicted)>precision)),
                nonzero=int((confidence>0).sum()),near=int((alpha>0).sum()),flag=int(flags),
                thresholds=constants[12,8:12].tolist())


def differences(a,b):
    result={k:delta(a[k],b[k]) for k in ("depth","guide","hiz0","hiz1","hiz2","hiz3","hiz4","hiz5",
                                       "constants","confidence","route")}
    result["alpha"]=delta(a["raw"][...,3],b["raw"][...,3])
    result["traceRGB"]=delta(a["raw"][...,:3],b["raw"][...,:3])
    result["hitTransitions"]=int(np.count_nonzero((a["confidence"]>0)!=(b["confidence"]>0)))
    result["oddDepthMismatch"]=int(np.count_nonzero(a["depth"][1::2,1::2]!=b["depth"][1::2,1::2]))
    result["oddGuideMismatch"]=int(np.any(a["guide"][1::2,1::2]!=b["guide"][1::2,1::2],axis=-1).sum())
    result["firstChange"]=next((k for k in ("constants","depth","guide","hiz0","hiz1","hiz2","hiz3",
        "hiz4","hiz5","alpha","confidence","route") if result[k]["changed"]),None)
    return result


def run(tag,series):
    host=probe.observer()
    pins={p:digest(p) for p in (Path(__file__).resolve(),Path(probe.__file__),Path(host.__file__))}
    item=evidence.bind(series,pins)
    require(item["schema"]==probe.SCHEMA and item["suite"]=="stages" and len(item["runs"])==4,
            "Not the paired full readbacks")
    root=destination(tag)
    root.mkdir()
    result=dict(schema="RVX.Specular.SSRStages.v1",passed=False,series=series,variant=item["variant"],rows=[])
    try:
        base=None
        for row in item["runs"]:
            folder=evidence.frame(HOME/series/row["folder"],row,pins)
            full=host.read(folder,row["frame"])
            if base is None: base=full
            current=dict(label=row["folder"],frame=row["frame"],routeHash=row["routeHash"],
                         audit=check_planes(full,folder,row),delta=differences(base,full))
            print(current["label"],current["audit"]["oddPixelAlphaExceptions"],
                  *(current["delta"][k]["changed"] for k in ("constants","depth","guide","hiz0","alpha","confidence","route")),
                  flush=True)
            result["rows"].append(current)
        verify(pins)
        result.update(passed=True,pins={str(p):v for p,v in pins.items()})
    finally:write_json(root/"result.json",result)


if __name__=="__main__":
    cli=argparse.ArgumentParser(description=__doc__)
    cli.add_argument("tag")
    cli.add_argument("--series",required=True)
    run(**vars(cli.parse_args()))
