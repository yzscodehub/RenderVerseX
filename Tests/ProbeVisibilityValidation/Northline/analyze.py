"""Independent offline checks for the isolated Northline RGB transport captures."""
from pathlib import Path
import argparse
import re

import numpy as np

from run import HOME, digest, read, write
from optics import check_pixels


SEEDS = (2603, 9457, 17389, 42131)
LIT = ((1, 19), (35, 49), (50, 64), (65, 89), (90, 120))


def stats(values):
    a = np.asarray(values, dtype=float)
    return dict(count=int(a.size), mean=float(a.mean()), median=float(np.median(a)),
                p95=float(np.quantile(a, .95, method="inverted_cdf")), total=float(a.sum()))


def check_light(meta, words, center):
    ticks = np.arange(1, 121)
    power = np.select([ticks < 20, ticks < 35, ticks < 50], [300, 0, 150], 300)
    values = words.view("<f4")
    assert np.array_equal(values[:, 27], power)
    d = np.array([1.9, -2.77, -1.0])
    d /= np.linalg.norm(d)
    angle = np.radians(8)
    c, s = np.cos(angle), np.sin(angle)
    turned = np.array([[c,0,s],[0,1,0],[-s,0,c]]) @ d
    expected = np.where(((ticks >= 65) & (ticks < 90))[:, None], turned, d)
    assert np.allclose(values[:, 28:31], expected, rtol=0, atol=1e-5)
    assert np.allclose(values[:, 20:27], [-1.9,3.52,1.7,7,1,.83,.64], rtol=0, atol=1e-6)
    assert np.allclose(values[:, 48:51], center, rtol=0, atol=1e-6)
    assert np.allclose(values[:, [31,51]], np.cos(np.radians([20.65,35])), atol=1e-6)
    assert np.all(values[:, 53] > 0) and np.allclose(values[1:, 53], 1/(1.2 * 2**1.35), atol=1e-5)
    assert np.array_equal(words[:, 54], words[:, 17])
    assert np.array_equal(words[:, 14], meta[:, 6])
    return ticks


def check_states(meta, words, variant, fields):
    # The cursor is measured in sites. Only completed, presented records
    # appear here, each carrying the exact graphics point and field identity.
    ticks = check_light(meta, words, [-.75,1.9,-4.8745])
    assert np.all(words[:, 52] == 0x42323831) and not np.any(words[:, [1,4]])
    assert np.all((words[:,8] > 0) & (words[:,8] <= 4096))
    if variant in ("reference","baseline"):
        assert not np.any(meta[:,6:8]) and not np.any(words[:,16:18])
        assert np.all(words[:,18] == (0 if variant=="reference" else 3))
        return []
    desired = np.where(ticks < 65, 1, np.where(ticks < 90, 2, 3 if variant=="single" else 1))
    assert np.array_equal(meta[:,6], desired)
    starts = []
    buffers = set()
    for generation in sorted(set(desired.tolist())):
        idx = np.flatnonzero(desired==generation)
        handles = set(meta[idx,7].tolist())
        assert len(handles)==1 and 0 not in handles and buffers.isdisjoint(handles)
        buffers.update(handles)
        rows = words[idx,16:19]
        assert np.array_equal(rows[:9,0], np.arange(0,81,9))
        assert np.all(rows[:9,1]==9) and np.all(rows[:9,2]==2)
        assert np.all(rows[9:,0]==81) and np.all(rows[9:,1]==0)
        first = int(np.flatnonzero(rows[:,2]==1)[0])
        assert 9 <= first <= 12
        assert np.all(rows[:first,2]==2) and np.all(rows[first:,2]==1)
        starts.append(int(ticks[idx[first]]))
        if fields is not None:
            assembled = np.vstack([fields[frame, j] for j, frame in enumerate(idx[:9])]).reshape(9,9,4)
            assert np.isfinite(assembled).all() and np.all(assembled[:,:,3]==1)
            assert np.all(assembled[:,:,:3]>=0) and np.all(assembled[:,:,:3].mean((0,1))>0)
            assert np.all(fields[idx[first:]]==assembled)
    return starts


def check_rays(words, spp):
    # Two geometry witnesses are separate from the estimator counters.
    active = words[:, 27].view("<f4") > 0
    reference = words[:, 18] != 1
    assert np.array_equal(words[:,32],np.where(active & reference,words[:,8]*spp,0))
    assert np.array_equal(words[:,40],words[:,17]*256*64)
    check_transport(words)
    assert not np.any(words[~active,0])
    assert not np.any(words[~reference,0])
    assert np.all(words[active & reference,36]>0)


def check_transport(words):
    for offset in (32,40):
        primary,shadow,blocked,unsupported,lit,missed,coat,trans = words[:,offset:offset+8].T.astype(np.int64)
        assert np.all((shadow<=primary) & (blocked+lit<=shadow))
        assert np.all(unsupported==coat+trans)
        assert np.all(missed+unsupported+lit+blocked<=primary)
    assert np.array_equal(words[:,0],words[:,32]+words[:,33]+words[:,40]+words[:,41])
    assert np.array_equal(words[:,2],words[:,32]+words[:,40]-words[:,37]-words[:,45])


def cart_records(path):
    # MSVCRT can flush printf's 4 KiB buffer in the middle of a tick or
    # pose. Remove only complete timestamped logger writes. No missing
    # sample, digit or line break is reconstructed here.
    stamped = rb"\[\d\d:\d\d:\d\d\] \[[A-Za-z0-9_]+\] \[[a-z]+\] [^\r\n]*\r?\n"
    data = re.sub(stamped, b"", path.read_bytes()).decode("utf8")
    grammar = (r"G28Lamp \d+ \d+ \d+|G292Cart \d+ \d+ \d+|G28Tick \d+ \d+|"
               r"G292Pose(?: \d+){6}(?: [-+0-9.eE]+){6}")
    rows = data.splitlines()
    assert len(rows) == 242 and all(re.fullmatch(grammar, row) for row in rows), "incomplete cart trace"
    return data


def read_capture(home, name, variant, seed, spp, record_bytes, panel=None, *, motion=False, parked=False, layers=False):
    if not re.fullmatch("[a-z0-9-]+",name):
        raise ValueError(name)
    directory=home/name
    pins=read(directory/"result.json")
    assert set(pins) >= {"frames.bin","bay.ppm","bay.json","native.json","launch.json","stdout.log"}
    for file, value in pins.items():
        assert Path(file).name==file and digest(directory/file)==value
    launch=read(directory/"launch.json")
    cfg=launch["settings"]
    assert cfg["RVX_G28_VARIANT"]==variant
    assert cfg["RVX_G28_MODE"] == ("static" if motion else "cycle")
    assert int(cfg["RVX_G28_SEED"])==seed
    assert digest(launch["executable"])==launch["host"]
    cook = Path(launch["args"][launch["args"].index("--cooked-shader-root")+1]).parent
    assert cook.parent==home and read(cook/"result.json")["samplesPerPixel"]==spp
    if panel is not None:
        if layers:
            assert not motion and not parked and "layers.bin" in pins
            schema, prefix = "RVX.BayLayer", "g293-"
        else:
            schema = "RVX.BayMotion" if motion else "RVX.BayCoverage"
            prefix = "g292-" if motion else "g291-"
        assert cfg["RVX_G291_PANEL"] == panel and cfg["RVX_VALIDATION_RUN_ID"] == prefix + name
        assert Path(cfg["RVX_G28_OUTPUT"]) == directory
        assert Path(launch["executable"]).parent.parent == home
        host_kind = "ParkedHost" if parked else "Host"
        for receipt, kind in ((cook, "Cook"), (Path(launch["executable"]).parent, host_kind)):
            assert read(receipt/"result.json")["schema"] == f"{schema}.{kind}.v1"
            assert launch["inputs"][str(receipt/"result.json")] == digest(receipt/"result.json")
    for path, value in launch["inputs"].items():
        # argv[0] anchors asset discovery. Only the explicitly launched
        # instrumented image participates in this archived replay.
        if Path(path).name.lower()!="renderversesamplescooked.exe":
            assert digest(path)==value
    log=(directory/"stdout.log").read_text(encoding="utf-8")
    assert "Selected GPU: NVIDIA GeForce RTX 4070 Ti" in log and "SwapChain created: 2560x1440" in log
    # The final evidence must use the normal graph planner. Reject any
    # depth-pinned investigation host even if its optical data is valid.
    host = read(Path(launch["executable"]).parent / "result.json")
    assert set(host["objects"]) == {"RoadsideStationSample","SampleRunner","DiffuseGI","RayTracingPipelines"}
    assert "G28Depth graphics pass=" not in log
    assert any(Path(path).name.lower()=="rvx_rendergraph.lib" for path in host["inputs"])
    records=cart_records(directory/"stdout.log") if motion else log
    lights=re.findall(r"G28Lamp (\d+) (\d+) (\d+)",records)
    assert len(lights)==1
    scene,entity,light=map(int,lights[0])
    assert scene and entity and light
    ticks=[(int(x),int(y)) for x,y in re.findall(r"G28Tick (\d+) (\d+)",records)]
    assert [x for x,_ in ticks]==list(range(1,121))
    physical=np.array([y for _,y in ticks])
    assert np.all(np.diff(physical)==1)
    sample=read(directory/"bay.json")
    native=read(directory/"native.json")
    assert sample["pass"] and not sample["fallbackReasons"] and native["passed"]
    assert native["readComplete"] and native["debugLayerEnabled"] and not native["messageCount"]
    assert sample["validationRunId"]==cfg["RVX_VALIDATION_RUN_ID"] and sample["backend"]=="dx12"
    assert sample["visualContractReceipt"]["captureCarryingFrameSequence"]==physical[-1]
    assert sample["renderDiagnostics"]["diffuseGIFrameSequence"]==physical[-1]
    assert sample["visualContractReceipt"]["cameraBookmarkId"]=="bay"
    assert sample["visualContractReceipt"]["deterministicSeed"]==2611
    data=np.memmap(directory/"frames.bin", "u1", "r").reshape(120,record_bytes)
    meta=data[:,:96].copy().view("<u8")
    view=data[:,96:160].copy().view("<f4")
    words=data[:,160:min(record_bytes,672)].copy().view("<u4")
    assert np.array_equal(meta[:,0],physical) and np.array_equal(meta[:,1],np.arange(120))
    assert np.all(meta[:,2]==scene) and np.all(meta[:,3]==light)
    # A rigid cart changes world content but keeps the TLAS structure.
    static_columns = (4,5,10) if motion else (4,5,10,11)
    assert all(np.all(meta[:,j]>0) and len(set(meta[:,j]))==1 for j in static_columns)
    assert np.all(meta[:,11] > 0)
    assert np.all(meta[:,8]>0) and np.all(meta[1:,8]>meta[:-1,8])
    assert np.all(meta[:,9]>0)
    assert np.array_equal(words[:,12].astype("u8")+(words[:,13].astype("u8")<<32),physical)
    assert np.array_equal(words[:,15],meta[:,1]) and np.all(words[:,19]==seed)
    assert np.isfinite(view).all()
    signature=(r"G28Tables seq=(\d+) instances=160 skip=0 materials=160 rejected=2 "
               r"textures=53 indices=160 uvs=160 normals=160 tangents=43 lamp=(\d+) cd=(\d+) selected=true")
    plans=[list(map(int,m)) for m in re.findall(signature,log)]
    assert len(plans)==120
    assert all(row==[int(s),light,int(p)] for row,s,p in zip(plans,physical,words[:,27].view("<f4"),strict=True))
    return data, meta, view, words, launch, (scene,entity,light)


def capture(name, variant, seed, spp=128):
    slim = variant == "lean"
    directory = HOME/name
    data, meta, view, words, launch, (scene,entity,light) = read_capture(
        HOME, name, variant, seed, spp, 384 if slim else 264112)
    pixels=None if slim else data[:,1968:].copy().view("<f4").reshape(120,4096,16)
    grid=None if slim else data[:,672:1968].copy().view("<f4").reshape(120,9,9,4)
    starts=check_states(meta,words,variant,grid)
    check_rays(words,spp)
    optical={} if slim else check_pixels(words,grid,pixels)
    details=dict(name=name,seed=seed,mode=variant,lightId=light,scene=scene,entity=entity,
                 result=digest(directory/"result.json"),host=launch["host"],ready=starts,
                 optical=optical,primary=int(words[:,32].sum()),shadow=int(words[:,33].sum()),
                 updates=int((words[:,17]>0).sum()),gridPrimary=int(words[:,40].sum()),
                 gridShadow=int(words[:,41].sum()),traced=int(words[:,0].sum()),
                 gpu=stats(meta[:,9]*1e-6))
    return dict(view=view,words=words,pixels=pixels,grid=grid,meta=meta,ms=meta[:,9]*1e-6,
                details=details,ppm=(directory/"bay.ppm").read_bytes())


def check_view(row):
    # Project each accepted reconstructed world-space point back to the
    # actual jittered pixel, independently of the shader's membership test.
    peak=0.
    for view,pixels in zip(row["view"],row["pixels"],strict=True):
        i=np.flatnonzero(pixels[:,3])
        point=pixels[i,:4].astype(float) @ view.reshape(4,4)
        assert np.all(point[:,3]>0)
        pixel=(point[:,:2]/point[:,3:] * [1,-1]+1)*[1280,720]
        expected=np.column_stack([456.5+i%64,200.5+i//64])
        peak=max(peak,float(np.max(np.abs(pixel-expected))))
    assert peak < .15,peak
    return peak


def matched(a,b):
    assert a["details"]["host"]==b["details"]["host"]
    assert np.array_equal(a["view"], b["view"])
    assert np.array_equal(a["words"][:,20:32], b["words"][:,20:32])
    assert np.array_equal(a["words"][:,48:54], b["words"][:,48:54])
    assert np.array_equal(a["words"][:,8],b["words"][:,8])
    if b["pixels"] is not None:
        assert np.array_equal(a["pixels"][:,:,:12],b["pixels"][:,:,:12])


def view_diff(a,b):
    def decode(row):
        assert row["ppm"].startswith(b"P6\n2560 1440\n255\n")
        return np.frombuffer(row["ppm"],"u1",offset=17).reshape(1440,2560,3).astype(np.int16)
    delta=np.abs(decode(a)-decode(b))
    region=delta[200:264,456:520]
    inside=int(np.any(region,axis=2).sum())
    total=int(np.any(delta,axis=2).sum())
    return dict(total=total,window=inside,outside=total-inside,peak=int(delta.max()),
                windowPeak=int(region.max()),windowMean=float(region.mean()))


def phase(ref,test,start,end):
    idx=np.arange(start-1,end)
    active=idx[test["words"][idx,18]==1]
    assert len(active)>0
    a=ref["pixels"][active]
    b=test["pixels"][active]
    # Only compare receiver samples on ticks with a usable resident field.
    mask=a[:,:,3]==1
    rgb=a[mask][:,12:15].astype(float)
    candidate=b[mask][:,12:15].astype(float)
    ref_mean=rgb.mean(0)
    actual=candidate.mean(0)
    relative=np.abs(actual/ref_mean-1)
    assert np.all(relative<.05),(start,end,relative)
    # Uniform 4 x 4 bins in actual world space, not fixed screen bins.
    ij=np.clip(((a[mask][:,:2]-[-.81,1.84])/.03).astype(int),0,3)
    lanes=ij[:,0]+4*ij[:,1]
    assert np.all(np.bincount(lanes,minlength=16)>0)
    bins=np.array([np.concatenate((rgb[lanes==n].sum(0),candidate[lanes==n].sum(0)))
                   for n in range(16)])
    return dict(start=start,end=end,first=int(active[0]+1),observations=int(mask.sum()),
                reference=ref_mean.tolist(),resident=actual.tolist(),error=relative.tolist(),
                bins=bins.tolist())


def pair_summary(ref,cache):
    matched(ref,cache)
    fallback=cache["words"][:,18]==2
    assert np.array_equal(ref["pixels"][fallback],cache["pixels"][fallback])
    warm=~fallback & (cache["words"][:,27]!=0)
    assert np.all(cache["words"][warm,0]==0)
    difference=view_diff(ref,cache)
    return dict(seed=cache["details"]["seed"],image=difference,
        errors=[phase(ref,cache,a,b) for a,b in LIT],
        eligibleFrames=int(warm.sum()),projectionMaxPixels=check_view(cache))


def combined(pairs):
    groups=[]
    for rows in zip(*(p["errors"] for p in pairs),strict=True):
        sums=np.sum([s["bins"] for s in rows],axis=0)
        n=sum(s["observations"] for s in rows)
        rgb=sums.sum(0)/n
        relative=np.abs(rgb[3:]/rgb[:3]-1)
        assert np.max(relative)<=.03
        bins=np.abs(sums[:,3:]/sums[:,:3]-1)
        groups.append(dict(start=rows[0]["start"],end=rows[0]["end"],
            observations=n,reference=rgb[:3].tolist(),resident=rgb[3:].tolist(),
            error=relative.tolist(),binMaxRelative=bins.max(0).tolist()))
    return groups


def compare(prefix):
    def get(label,variant,seed=2603,spp=128):
        return capture(prefix+label,variant,seed,spp)
    pairs=[]
    reference=[]
    fields=[]
    for seed in SEEDS:
        ref=get(f"reference-{seed}","reference",seed)
        cache=get(f"cache-{seed}","cache",seed)
        pairs.append(pair_summary(ref,cache))
        reference.append(ref)
        fields.append(cache)
    a=reference[0]
    b=fields[0]
    single=get("single","single")
    lean=get("lean","lean")
    baseline=get("baseline","baseline")
    high=get("hi","reference",spp=512)
    repeated=get("repeat","reference",9457)
    for row in (single,lean,baseline,high):
        matched(a,row)
    matched(reference[1],repeated)
    assert np.array_equal(baseline["pixels"],a["pixels"])
    assert np.any(baseline["words"][:,32])
    assert not np.any(lean["words"][lean["words"][:,18]==1,0])
    assert np.allclose(lean["words"][:,27].view("<f4"),b["words"][:,27].view("<f4"))
    lean_image=view_diff(b,lean)
    assert lean_image["total"] == 0
    # Physical frame sequences are verified against each run's own
    # presentation receipt. Startup can take a different number of ticks.
    assert np.array_equal(lean["words"][:,:12], b["words"][:,:12])
    assert np.array_equal(lean["words"][:,14:], b["words"][:,14:56])
    assert np.array_equal(lean["meta"][:,6],b["meta"][:,6])
    signal=view_diff(a,baseline)
    assert signal["window"]>0
    assert np.array_equal(b["grid"][18],b["grid"][-1])
    assert np.all(single["words"][89:98,18]==2) and np.all(b["words"][89:98,18]==1)
    assert np.allclose(b["grid"][18],single["grid"][-1],rtol=1e-5,atol=1e-8)
    assert not np.array_equal(b["grid"][18],b["grid"][88])
    ref_ms=np.stack([r["ms"] for r in reference])
    cache_ms=np.stack([r["ms"] for r in fields])
    flags=np.stack([r["words"][:,18] for r in fields])
    lit=np.stack([r["words"][:,27]!=0 for r in fields])
    warm=(flags==1)&lit
    fallback=flags==2
    assert np.all(cache_ms.mean(1)<ref_ms.mean(1))
    assert cache_ms[warm].mean()<ref_ms[warm].mean()
    stats_gpu=dict(fullReference=stats(ref_ms),fullCache=stats(cache_ms),
        warmReference=stats(ref_ms[warm]),warmCache=stats(cache_ms[warm]),
        fallback=stats(cache_ms[fallback]),fallbackReference=stats(ref_ms[fallback]),
        returnSingle=stats(single["ms"][89:99]),returnDual=stats(b["ms"][89:99]))
    counts=np.sum([r["words"][:,32:40].astype("u8").sum(0)for r in reference],axis=0)
    totals=dict(zip(("primary","shadow","blocked","unsupported","lit","missed","coat","transmission"),
                    map(int,counts),strict=True))
    totals["cacheTraced"]=sum(r["details"]["traced"]for r in fields)
    runs=[r["details"] for r in [*reference,*fields,single,lean,baseline,high,repeated]]
    result=dict(runs=runs,groups=combined(pairs),paired=pairs,
        high=[phase(high,b,start,end) for start,end in LIT],
        counts=totals,dispatchMs=stats_gpu,
        noAdd=signal,leanImage=lean_image,repeatedImage=view_diff(reference[1],repeated),
        leanReady=lean["details"]["ready"],leanBytes=224,fullBytes=263952)
    print("Reference and warm shots",stats_gpu)
    print("RGB errors",[r["error"]for r in result["groups"]])
    print("Counts",totals,"image deltas",signal,lean_image)
    return result


if __name__ == "__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("prefix")
    parser.add_argument("output")
    args=parser.parse_args()
    if not __debug__ or not re.fullmatch("[a-z0-9-]+",args.output):
        raise ValueError("Assertions and a fresh output tag are required")
    result=compare(args.prefix)
    result["analysis"]=digest(Path(__file__))
    result["optics"]=digest(Path(__file__).with_name("optics.py"))
    write(HOME/(args.output+".json"),result)
