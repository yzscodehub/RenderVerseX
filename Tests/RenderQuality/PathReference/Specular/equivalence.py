"""Refactor acceptance on unchanged optics. Preserve population and report every outlier."""
import argparse
import sys
from pathlib import Path

import numpy as np

import evidence
from evidence import capture, group, readback, require, rgb, track, verify

sys.path.insert(0,str(capture.HYBRID))
import alignment


def check(previous, current):
    a,folder = previous
    b,other = current
    require(track(folder,a)==track(other,b), "Trajectory changed")
    drift=alignment.controls(a["controls"],b["controls"])
    old,new=readback.read(folder),readback.read(other)
    geom=alignment.geometry(old,new)
    routes=(old["weight"]!=new["weight"]) | (old["route"]!=new["route"])
    require((routes|geom).mean()<=.001, "Different selection or SSR route")
    drift.update(geometry=int(geom.sum()),routes=int(routes.sum()))
    drift["material"]=int(np.count_nonzero(old["material"]!=new["material"]))
    require(drift["material"]<=.001*old["material"].size,"Changed material population")
    for k in ("baseline","scene","raw","spatial","history","output"):
        drift[k]=alignment.signal(old[k][...,:3],new[k][...,:3])
    for k in ("rays","hits","active","reuse","proposals"):
        drift[k]=abs(a["signal"][k]/b["signal"][k]-1)
        require(drift[k]<=.001,"Different workload or reuse: "+k)
    delta=np.abs(rgb(folder).astype(np.int16)-rgb(other))
    peak=delta.max(axis=2)
    drift["display"]=dict(mae=float(delta.mean()),changed=int((peak>0).sum()),overOne=int((peak>1).sum()),
                          overSixteen=int((peak>16).sum()),peak=int(peak.max()),p99=float(np.percentile(peak,99)))
    require(drift["display"]["mae"]<=.10,"Display drift beyond room repeatability")
    return drift


def main(tag):
    root=capture.destination(tag)
    pins={p:capture.digest(p) for p in (Path(__file__).resolve(),Path(evidence.__file__),Path(alignment.__file__))}
    result=dict(schema="RVX.Specular.Equivalence.v1",passed=False,series={})
    root.mkdir()
    try:
        for suffix,prior in (("dx","spec-before-dx"),("vk","spec-queue-vk")):
            a,x=group(prior,pins)
            b,y=group("spec-rebuilt-"+suffix,pins,current=True)
            require(a["backend"]==b["backend"] and a["commit"]==b["commit"] and
                    a["mode"]==b["mode"]==3 and a["samples"]==b["samples"]==16 and
                    not a["adaptive"] and not b["adaptive"] and x.keys()==y.keys(),"Different controls")
            values={x[k][0]["name"]:check(x[k],y[k]) for k in x}
            result["series"][suffix]=values
            print(suffix,"max RGB8 MAE",max(r["display"]["mae"] for r in values.values()),
                  "max HDR MAE",max(r["output"]["mae"] for r in values.values()))
        verify(pins)
        result.update(passed=True,pins={str(p):h for p,h in pins.items()})
    finally:
        capture.write_json(root/"result.json",result)


if __name__=="__main__":
    cli=argparse.ArgumentParser(description=__doc__)
    cli.add_argument("tag")
    main(**vars(cli.parse_args()))
