"""Blind transfer to the late tour position. Match the two actual jittered endpoints."""
import argparse
from pathlib import Path

import numpy as np

import score
from score import SEEDS,evidence,metrics,readback,require,rgb,track,verify
from capture import destination,digest,write_json

SCHEMA="RVX.Specular.LateView.v1"


def qualify(data):
    floor=data["floor"]
    a,b=floor["raw"],floor["filtered"]
    return dict(endpoint=b["endpoint"]<=a["endpoint"]+1,
                detail=b["coherentGradient"]>=.9*a["coherentGradient"],
                noise=all(v["linear"]["filtered"]["noiseRMS"]<=.75*v["linear"]["raw"]["noiseRMS"]
                          for v in data.values()),
                bias=all(abs(v["linear"]["biasY"])<=.01+.05*v["linear"]["raw"]["meanY"] for v in data.values()))


def stats(moving,hold,mask):
    a,b=moving[:,mask],hold[:,mask]
    deviation=(a-b)
    return dict(endpoint=float(np.abs(deviation).mean()),p95=float(np.percentile(np.abs(deviation),95)),
                bias=float(deviation.mean()),movingNoise=float(np.sqrt(np.var(a,axis=0,ddof=1).mean())),
                heldNoise=float(np.sqrt(np.var(b,axis=0,ddof=1).mean())))


def coherent_gradient(image):
    require(image.shape[0]==2,"Expected both seeds")
    # Independent seeds estimate shared structure. Use both axes. The
    # aperture is cropped at native resolution rather than subsampled.
    values=[]
    for axis in (1,2):
        edge=np.diff(image,axis=axis)
        values.append(float((edge[0]*edge[1]).mean()))
    return float(np.sqrt(max(0.,sum(values)/len(values))))


def run(tag,base,trial):
    root=destination(tag)
    pins={p:digest(p) for p in (Path(__file__).resolve(),Path(evidence.__file__),
            Path(score.__file__),Path(metrics.__file__),Path(readback.__file__))}
    raw,x=evidence.group(base,pins,current=True)
    cand,y=evidence.group(trial,pins,current=True)
    require(raw["mode"]==0 and raw["samples"]==16 and not raw["adaptive"] and cand["mode"]==3 and
            raw["suite"]==cand["suite"]=="late" and x.keys()==y.keys() and
            all(cand[k]==raw[k] for k in ("build","backend","package","commit")),"Mismatched late runs")
    root.mkdir()
    result=dict(schema=SCHEMA,passed=False,base=base,trial=trial,backend=raw["backend"],pairs={})
    try:
        for key in x:
            result["pairs"][x[key][0]["name"]]=score.pair(x[key],y[key],False)
        for s in SEEDS:
            a,p=x["move",360,s]; b,q=x["hold",360,s]
            m,t=track(p,a),track(q,b)
            require(m[-1]==t[-1] and len({v[33:36] for v in t})==1 and
                    len({v[33:36] for v in m})>100,"Motion and hold camera mismatch")

        active=np.ones((360,640),bool)
        moments={"raw":[],"filtered":[]}
        display={}
        for arm,rows in (("raw",x),("filtered",y)):
            display[arm]={}
            for pose in ("move","hold"):
                frames=[]
                for s in SEEDS:
                    row,path=rows[pose,360,s]
                    signal=readback.read(path)
                    active &= signal["active"]
                    frames.append(rgb(path) @ metrics.Y)
                    if pose=="move":
                        moments[arm].append(signal["history"][...,:3].astype(np.float32)/row["signal"]["exposure"])
                display[arm][pose]=np.stack(frames)
        j,i=np.mgrid[2:1440:4,2:2560:4]
        floor=active&(j>=1152)&(i>960)&(i<2050)
        results={}
        for name,mask in (("coat",active),("floor",floor)):
            values=dict(samples=int(mask.sum()),linear=metrics.linear(np.stack(moments["raw"]),
                        np.stack(moments["filtered"]),mask))
            for arm,images in display.items():
                measure=stats(images["move"][:,2::4,2::4],images["hold"][:,2::4,2::4],mask)
                if name=="floor":
                    measure["coherentGradient"]=coherent_gradient(images["move"][:,1152:,961:2050])
                values[arm]=measure
            results[name]=values
        gates=qualify(results)
        verify(pins)
        result.update(passed=True,regions=results,gates=gates,qualified=all(gates.values()),
                      pins={str(p):h for p,h in pins.items()})
        print(cand["backend"],gates,"late floor",results["floor"]["filtered"])
    finally:
        write_json(root/"result.json",result)


if __name__=="__main__":
    cli=argparse.ArgumentParser(description=__doc__)
    cli.add_argument("tag")
    cli.add_argument("--trial",required=True)
    cli.add_argument("--base",required=True)
    run(**vars(cli.parse_args()))
