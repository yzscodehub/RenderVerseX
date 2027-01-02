"""Validate paired temporal trials with telemetry and exact capture identity.

Use the same isolated G27 camera host. A manifest names the three trial
families (reference, baseline and candidate) for each recording condition.
"""
import argparse
import json
from pathlib import Path
import struct

import numpy as np

from analyze import HOME, SEEDS, check, load, read_run, sha


HEADER = struct.Struct("<8s8I")
TRACE = np.dtype([("ids", "<u8", 12), ("pose", "<f4", 5), ("rgb", "u1", (112,140,3))])
CROP = np.s_[32:80,24:104]
ARMS = ("reference", "baseline", "candidate")


def local(name):
    if not name or Path(name).name != name or (HOME / name).resolve().parent != HOME:
        raise ValueError("Expected one local qualification directory name")
    return HOME / name


def capture(entry, mode):
    folder = local(entry["name"])
    run = read_run(folder, entry["seed"], entry["apply"], local(entry["host"]),
                   local(entry["cook"]), entry.get("partition", 0))
    launch = load(folder/"launch.json")
    assert int(launch["settings"].get("RVX_G271_SERIES", "0")) == mode
    assert launch["argv"][launch["argv"].index("--room-exposure-ev100")+1] == "1"
    assert launch["argv"][launch["argv"].index("--room-gi-view")+1] == "raw"
    assert sha(local(entry["host"])/"RoomCamera.exe") == launch["executable"]
    assert all(run["meta"][:, 0] == np.arange(120)+run["meta"][0, 0])
    run["input"] = dict(**entry, result=sha(folder/"result.json"))
    if not mode:
        return run
    raw = (folder/"trace.bin").read_bytes()
    assert HEADER.unpack_from(raw) == (b"G271RGB\0",1,mode,1800,48,140,112,16,119)
    series = np.frombuffer(raw,dtype=TRACE,offset=HEADER.size)
    assert len(series) == 104 and "trace.bin" in run["pins"]
    identity = series["ids"]
    assert np.array_equal(identity[:,0],np.arange(16,120))
    assert np.array_equal(identity[:,1],run["meta"][15:119,0])
    assert np.array_equal(identity[:,2],identity[:,0]) and np.all(identity[:,10] == 1)
    assert all(len(set(identity[:,k])) == 1 for k in (3,6,7))
    assert np.isfinite(series["pose"]).all()
    if mode == 2:
        cut = 55 - 16
        assert np.flatnonzero(np.diff(identity[:,4])).tolist() == [cut-1]
        assert identity[cut,4] == identity[cut-1,4]+1 and identity[cut,5] > identity[cut-1,5]
        assert identity[cut,9] == 0 and int(identity[cut,11]) & 32
        offset = np.linalg.norm(series["pose"][:,:3] - series["pose"][0,:3],axis=1)
        assert .0199 < offset.max() < .0201 and np.all(offset[cut:] < .00001)
        assert np.any(run["matrices"][47] != run["matrices"][39])
        assert run["meta"][54,2] == 32 and not run["meta"][54,3]
    else:
        assert len(set(identity[:,4])) == 1
    run["trace"] = series
    return run


def pair(a, b):
    # Physical startup frame numbers can differ. Compare presented logical
    # ticks only, after independently checking both physical sequences.
    assert np.array_equal(a["matrices"], b["matrices"])
    assert np.array_equal(a["mask"], b["mask"])
    assert np.array_equal(a["words"][:,14:58],b["words"][:,14:58])
    assert np.array_equal(a["lookup"][...,:3],b["lookup"][...,:3])
    assert np.array_equal(a["optical"][...,0],b["optical"][...,0])
    if "trace" in a:
        assert np.array_equal(a["trace"]["ids"][:,2:],b["trace"]["ids"][:,2:])
        assert np.array_equal(a["trace"]["pose"],b["trace"]["pose"])
        delta = np.any(a["trace"]["rgb"] != b["trace"]["rgb"],axis=-1)
        assert not delta[:, :32].any() and not delta[:, 80:].any()
        assert not delta[:, :, :24].any() and not delta[:, :, 104:].any()
    y,x = np.where(np.any(a["pixels"] != b["pixels"],axis=-1))
    assert ((x>=1824)&(x<1904)&(y>=80)&(y<128)).all()


def compare(group, mode):
    result = {arm:[] for arm in ARMS}
    for key in ARMS:
        entries = group[key]
        assert [v["seed"] for v in entries] == (list(SEEDS) if mode<2 else [2603])
        for entry in entries:
            assert entry["apply"] == int(key!="reference")
            result[key].append(capture(entry,mode))
    errors=[]
    for ref,old,new in zip(*result.values(), strict=True):
        pair(ref,old)
        pair(ref,new)
        assert np.array_equal(old["optical"],new["optical"])
        assert np.array_equal(old["lookup"],new["lookup"])
        if mode < 2:
            errors.append(check(new["input"]["seed"],ref,new)["peaks"])
    return result,errors


def array_for(recordings, series):
    if series:
        return np.stack([r["trace"]["rgb"][:,32:80,24:104] for r in recordings]).astype(float)
    return np.stack([r["pixels"][80:128,1824:1904] for r in recordings]).astype(float)


def metrics(stack, mask):
    values=stack[:,mask]
    return dict(mean=float(values.mean()), seedRMS=float(np.sqrt(values.var(axis=0).mean())),
                perSeed=[float(x.mean()) for x in values])


def stats(data, mode):
    seq = {}
    masks = data["reference"][0]["mask"]
    summary = {}
    for arm, items in data.items():
        assert all(np.array_equal(r["mask"],masks) for r in items)
        result = metrics(array_for(items, False), masks[-1])
        summary[arm] = {"last":result}
        if not mode:
            continue
        images = array_for(items, True)
        mask=masks[15:119]
        seq[arm]=images
        result=metrics(images,mask)
        common = mask[:-1] & mask[1:]
        changes = np.diff(images, axis=1)[:,common]
        result["frameDeltaRMS"]=float(np.sqrt(np.mean(changes**2)))
        result["traceMeans"]=[float(images[:,i,m].mean()) for i,m in enumerate(mask)]
        summary[arm]["series"]=result
    if mode:
        for arm in ARMS:
            result=summary[arm]["series"]
            drift=np.subtract(result["traceMeans"],summary["reference"]["series"]["traceMeans"])
            result["meanAbsFrameDrift"]=float(np.abs(drift).mean())
            result["peakAbsFrameDrift"]=float(np.max(np.abs(drift)))
            result["changes"]={str(t):float(np.abs(drift[t-16:t-11]).mean()) for t in [20,40,60,80,100]}
            if mode==2:
                result["movingDrift"]=float(np.abs(drift[43-16:55-16]).mean())
                assert np.array_equal(seq[arm][:,39:41],seq["reference"][:,39:41])
    if mode<2:
        last=[summary[k]["last"] for k in ARMS]
        assert abs(last[2]["mean"]-last[0]["mean"])<=1.5
        assert last[2]["seedRMS"]<min(last[0]["seedRMS"], last[1]["seedRMS"])
    if mode==1:
        g1,old,new=[summary[k]["series"] for k in ARMS]
        assert abs(new["mean"]-g1["mean"])<1.5
        for k in ("seedRMS","frameDeltaRMS"):
            assert new[k] < min(old[k],g1[k])
        assert new["meanAbsFrameDrift"]<old["meanAbsFrameDrift"]
    if mode==2:
        assert summary["candidate"]["series"]["movingDrift"] < summary["baseline"]["series"]["movingDrift"]
    return summary


def partition(group):
    triples = [capture(group[arm][0],1) for arm in ARMS]
    a,b,c=triples
    pair(a,b)
    pair(a,c)
    assert np.array_equal(b["lookup"],c["lookup"])
    assert np.array_equal(b["optical"],c["optical"])
    mask=c["mask"]
    dark=mask & ((c["lookup"][...,0]<np.float32(1.07742)) !=
                 (c["lamps"][:,0,None,None]<np.float32(1.07742)))
    assert np.all(c["lookup"][...,2][dark] == 0)
    assert np.all(c["lookup"][...,3][dark] <= 0)
    assert np.all(c["optical"][...,0][dark] == c["optical"][...,1][dark])
    active=mask & (c["meta"][:,3,None,None]==1)
    assert np.any(active & dark) and np.any(c["lookup"][...,3]==-2)
    out=dict(darkActive=int((active&dark).sum()),mixedFallback=int((c["lookup"][...,3]==-2).sum()),
             darkLinearLeaks=0)
    for k,trial in zip(ARMS,triples,strict=True):
        delta = np.abs(array_for([trial],True)-array_for([a],True))[0][dark[15:119]]
        out[k]=dict(darkRgbMae=float(delta.mean()),darkRgbMax=float(delta.max()))
    assert out["candidate"]["darkRgbMae"] <= out["baseline"]["darkRgbMae"]
    assert out["candidate"]["darkRgbMax"] <= out["baseline"]["darkRgbMax"]
    return out


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("manifest",type=Path)
    parser.add_argument("output",type=Path)
    args=parser.parse_args()
    config=load(args.manifest)
    selected=[]
    for phase in ("series","single","motion","wall"):
        for arm in ARMS:
            selected.extend((row,arm == "candidate") for row in config[phase][arm])
    selected.append((config["disabled"],True))
    assert len(selected)==len({entry["name"] for entry,_ in selected})==31
    assert len({entry["host"] for entry,_ in selected})==1
    candidates={entry["cook"] for entry,new in selected if new}
    references={entry["cook"] for entry,new in selected if not new}
    assert len(candidates)==len(references)==1
    original=load(local(next(iter(references)))/"result.json")
    candidate=load(local(next(iter(candidates)))/"result.json")
    assert candidate["temporal"]=="residual" and not candidate["noPresentClamp"]
    assert not original["noPresentClamp"] and not original.get("temporal")
    assert original["dxil"]==candidate["dxil"]
    assert original["shaderInputs"]==candidate["shaderInputs"]
    delta={k for k in set(original["variantSource"]) | set(candidate["variantSource"])
           if original["variantSource"].get(k)!=candidate["variantSource"].get(k)}
    assert delta=={"PostProcess/RoomTemporal.hlsli","PostProcess/TAA.hlsl","RayTracing/DiffuseGIComposite.hlsl"}
    report=dict(manifest=sha(args.manifest),analyzer=sha(Path(__file__)),
                inputs={v["name"]:sha(local(v["name"])/"result.json") for v,_ in selected})
    for label,mode in [("series",1),("motion",2),("single",0)]:
        data,errors=compare(config[label],mode)
        report[label]=dict(stats=stats(data,mode),opticalErrors=errors,
                           inputs={k:[v["input"] for v in arm]for k,arm in data.items()})
        if mode==1:
            off=capture(config["disabled"],1)
            original=data["reference"][0]
            pair(original,off)
            assert np.array_equal(original["trace"]["rgb"],off["trace"]["rgb"])
            assert np.array_equal(original["pixels"],off["pixels"])
            report["disabledIdentical"]=True
        print(label,{k:v["last"]for k,v in report[label]["stats"].items()})
    report["partition"]=partition(config["wall"])
    print(report["partition"])
    with args.output.open("x",encoding="utf8") as f:
        json.dump(report,f,allow_nan=False,indent=2)


if __name__ == "__main__":
    if not __debug__:
        raise RuntimeError("Assertions are required")
    main()
