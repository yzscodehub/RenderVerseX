"""Offline audit of matched G1 and live resident Hero frames. Requires NumPy."""
from functools import lru_cache
import hashlib
import json
import math
from pathlib import Path
import re
import sys

import numpy as np


HOME = Path(__file__).resolve().parents[3] / "build/G27"
SEEDS = (2603, 9457, 17389, 42131)
SLOTS = (20, 40, 60, 80, 100)


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def load(path):
    return json.loads(path.read_bytes())


@lru_cache(maxsize=32)
def integral(x_bytes, z_bytes, lamp, order):
    # Polar Gauss-Legendre quadrature, independent of the DXR tile grid.
    # This covers only the unoccluded wall in the pinned room.
    x, z = [np.frombuffer(v, dtype="<f4").astype(float) for v in (x_bytes, z_bytes)]
    wall = -3.63279891
    gap = -3.45 - wall
    nodes, weights = np.polynomial.legendre.leggauss(order)
    radius = math.sqrt(.34 ** 2 - gap ** 2)
    r = (nodes[:, None] + 1) * radius / 2
    angles = np.arange(4 * order) * math.tau / (4 * order)
    wx = lamp + r * np.cos(angles)
    h = 2.879000902 - (2.32 + r * np.sin(angles))
    area = r * weights[:, None] * radius / 2 * math.tau / (4 * order)
    d2 = r * r + gap * gap
    incident = (1 - d2 / .34 ** 2) ** 2 * gap / d2 ** 1.5
    base = .1 * .578596 / math.pi ** 2 * area * h * incident
    return np.array([np.sum(base * (v - wall) / ((u - wx)**2 + (v - wall)**2 + h*h)**2)
                     for u, v in zip(x, z)])


def read_run(folder, seed, apply, image, cook, partition=0):
    pins = load(folder / "result.json")
    for name, value in pins.items():
        assert Path(name).name == name and sha(folder / name) == value
    launch = load(folder / "launch.json")
    assert launch["host"] == sha(image / "result.json") and launch["cook"] == sha(cook / "result.json")
    assert launch["executable"] == sha(image / "RoomCamera.exe")
    assert int(launch["settings"].get("RVX_G27_PARTITION","0")) == partition
    assert launch["settings"]["RVX_G27_PULSE"] == "1" and launch["settings"]["RVX_G27_APPLY"] == str(apply)
    assert launch["argv"][launch["argv"].index("--room-gi-seed")+1] == str(seed)
    sample = load(folder / "sample.json")
    assert sample["pass"] and not sample["fallbackReasons"] and load(folder / "native.json")["passed"]
    assert sample["width"] == 2560 and sample["height"] == 1440 and sample["backend"] == "dx12"
    assert sample["validationRunId"] == launch["settings"]["RVX_VALIDATION_RUN_ID"]
    log = (folder / "stdout.log").read_text(encoding="utf8")
    ticks = [(int(a), int(b)) for a, b in re.findall(r"G27Tick (\d+) (\d+)", log)]
    assert [v[0] for v in ticks] == list(range(1,121)) and ticks[-1][1] == sample["presentedFrameSequence"]
    assert np.all(np.diff([v[1] for v in ticks]) == 1)
    records = np.fromfile(folder / "frames.bin", "u1").reshape(-1, 127856)
    seqs = list(map(int, records[:, :8].copy().view("<u8").ravel()))
    assert len(set(seqs)) == len(seqs)
    records = records[[seqs.index(seq) for tick, seq in ticks]]
    meta = records[:, :32].copy().view("<u8")
    assert np.array_equal(meta[:, 1], np.arange(120))
    assert np.all(meta[:, 2] <= 32) and np.all(meta[:, 3] <= 1)
    matrices = records[:, 32:96].copy().view("<f4")
    words = records[:, 96:352].copy().view("<u4")
    assert np.all(words[:, [1, 4, 20, 27, 30]] == 0)
    assert np.all(words[:, 12] == 0x32425047) and np.array_equal(words[:, 13], meta[:, 0])
    assert np.all(words[:, 44:47] == [2560,1440,4])
    assert np.array_equal(words[:, 47], np.arange(120, dtype="uint32") ^ ((seed * 0x9e3779b9) & 0xffffffff))
    assert np.all(words[:, 58:60] == [0x47323731, apply])
    assert np.all(words[:, 61:64] == [2560,1440,partition]) and np.array_equal(words[:, 60], meta[:, 3])
    lamps = words[:, 36:44].copy().view("<f4")
    field = records[:, 352:4976].copy().view("<f4").reshape(-1,289,4)
    lookup = records[:, 4976:66416].copy().view("<f4").reshape(-1,48,80,4)
    optical = records[:, 66416:].copy().view("<f4").reshape(-1,48,80,4)
    assert all(np.isfinite(x).all() for x in (matrices, field, lookup, optical))
    mask = lookup[:, :, :, 0] > 0
    assert np.all(lookup[~mask] == 0)
    assert np.array_equal(mask.sum((1,2)), words[:, 16]) and np.all(words[:, 16] > 0)
    assert np.all(words[:, 17] == words[:, 16] * 4)
    ppm = (folder / "authored-living-room-deferred.ppm").read_bytes()
    assert ppm.startswith(b"P6\n2560 1440\n255\n")
    pixels = np.frombuffer(ppm, "u1", offset=17).reshape(1440, 2560, 3)
    return dict(pins=pins, words=words, meta=meta, matrices=matrices, lamps=lamps,
                field=field, lookup=lookup, optical=optical, mask=mask, pixels=pixels)


def check(seed, a, b):
    assert np.array_equal(a["matrices"], b["matrices"])
    assert np.array_equal(a["lookup"][:,:,:,:3], b["lookup"][:,:,:,:3])
    assert np.array_equal(a["words"][:, 14:58], b["words"][:, 14:58])
    assert np.array_equal(a["optical"][:,:,:,0], b["optical"][:,:,:,0])
    assert np.array_equal(a["optical"][:,:,:,2], b["optical"][:,:,:,2])
    frames = []
    peak = dict(linear=0., interpolation=0., quadrature=0., composite=0., relative=0.)
    for index in range(120):
        tick = index + 1
        active = bool(b["meta"][index,3])
        mask = b["mask"][index]
        x,z,reference,estimate = b["lookup"][index,mask].T
        before,after,response,composite = b["optical"][index,mask].T
        assert np.all(reference >= 0) and np.all(response > 0)
        assert np.all(np.abs(x-1.05) <= .060001) and np.all(np.abs(z+3.03) <= .060001)
        assert np.array_equal(before, a["optical"][index,mask,1])
        lamp = 2.05 if 80 <= tick < 100 else 1.05
        if 77 <= tick < 80:
            lamp = 1.05 + .25 * (tick - 76)
        power = 0 if 20 <= tick < 40 else 40 if 60 <= tick < 80 else 20
        assert np.allclose(b["lamps"][index], [lamp,2.32,-3.45,.34,1,1,1,power], atol=1e-6, rtol=0)
        assert abs(float(reference.mean()) - int(b["words"][index,21])/32768/len(x)) < 2e-5
        if tick in (*SLOTS,77,78,79):
            assert not active
        if tick in (77,78,79,80,100):
            assert b["meta"][index,2] == 32
        if 20 <= tick < 77:
            assert b["meta"][index,2] == 0
        if not active:
            assert np.all(estimate == -1) and np.array_equal(before, after)
        else:
            f = b["field"][index]
            assert np.all(f[:,2:] == [0,1024]) and np.all(f[:,0] >= 0)
            assert b["meta"][index,2] == 0
            i,j = np.clip((x-.99)/.0075,0,16),np.clip((z+3.09)/.0075,0,16)
            ix,iz = np.minimum(i.astype(int),15),np.minimum(j.astype(int),15)
            u,v = i-ix,j-iz
            n = ix*17+iz
            predicted = ((1-u)*f[n,0]+u*f[n+17,0])*(1-v) + ((1-u)*f[n+1,0]+u*f[n+18,0])*v
            peak["interpolation"] = max(peak["interpolation"],float(abs(predicted-estimate).max()))
            peak["linear"] = max(peak["linear"],float(abs(after-before-estimate+reference).max()))
            if not power:
                assert not np.any(estimate) and not np.any(reference)
            else:
                args = (x.tobytes(),z.tobytes(),lamp)
                exact = integral(*args,16) * power
                peak["quadrature"] = max(peak["quadrature"],float(abs(integral(*args,12)*power/exact-1).max()))
                peak["relative"] = max(peak["relative"],float(abs(estimate/exact-1).max()))
        scale = 1 if tick == 1 else 5/12
        peak["composite"] = max(peak["composite"],float((abs(composite-after*scale)/np.maximum(.001, after*scale)).max()))
        frames.append(dict(tick=tick, ready=active, count=len(x), x=lamp, power=power,
                           g1=float(reference.mean()), probe=float(estimate.mean()) if active else None,
                           before=float(before.mean()), after=float(after.mean()), composed=float(composite.mean())))
    assert peak["linear"] < 1e-5 and peak["interpolation"] < 1e-6
    assert peak["quadrature"] < 1e-6 and peak["relative"] < .015 and peak["composite"] < .002, peak
    first = [next(t["tick"] for t in frames[n-1:] if t["ready"]) for n in SLOTS]
    assert all(0 < i-j < 10 for i,j in zip(first,SLOTS))
    delta = np.abs(a["pixels"].astype("i2")-b["pixels"].astype("i2")).max(2)
    yy,xx = np.nonzero(delta)
    assert len(xx) and xx.min() >= 1824 and xx.max() < 1904 and yy.min() >= 80 and yy.max() < 128
    return dict(seed=seed, peaks=peak, first=first, changed=len(xx), maxCode=int(delta.max()),
                bounds=[int(xx.min()),int(yy.min()),int(xx.max()+1),int(yy.max()+1)],frames=frames)


def evaluate(label, host, cook):
    stacks=[[],[]]
    proofs=[]
    mask=None
    for seed in SEEDS:
        a,b=[read_run(HOME/f"{label}-{seed}-{i}",seed,i,HOME/host,HOME/cook)for i in (0,1)]
        proof=check(seed,a,b)
        proof["pins"]=[s["pins"] for s in (a,b)]
        proofs.append(proof)
        if mask is None:
            mask=b["mask"][-1]
        assert np.array_equal(mask,b["mask"][-1])
        for stack,run in zip(stacks,(a,b)):
            stack.append(run["pixels"][80:128,1824:1904][mask].astype(float))
    def stats(values):
        return dict(mean=float(np.mean(values)),rms=float(np.sqrt(np.var(values,axis=0).mean())))
    summary=dict(reference=stats(stacks[0]),lookup=stats(stacks[1]),
                 maxErrors={key:max(s["peaks"][key] for s in proofs)for key in proofs[0]["peaks"]},
                 countRange=[fn(t["count"]for s in proofs for t in s["frames"])for fn in (min,max)],
                 changed=[s["changed"]for s in proofs],readyTicks=[s["first"]for s in proofs],
                 intervals={})
    for start,end in [(5,19),(25,39),(45,59),(65,76),(85,99),(105,120)]:
        values=[v for q in proofs for v in q["frames"][start-1:end]]
        assert all(v["ready"] for v in values)
        summary["intervals"][str(start)]={k:float(np.mean([v[k]for v in values]))for k in ["g1","probe","before","after"]}
    print(label,summary)
    return dict(summary=summary,runs=proofs)


if __name__ == "__main__":
    if not __debug__ or not re.fullmatch("[a-z0-9-]+",sys.argv[1]):
        raise ValueError("Require a fresh report label and assertions")
    if len(sys.argv) == 5:
        label, host, cook = sys.argv[2:]
        assert all(re.fullmatch("[a-z0-9-]+", value) for value in (label,host,cook))
        reports={label:evaluate(label,host,cook)}
    elif len(sys.argv) == 2:
        reports={label:evaluate(label,"host3",cook) for label,cook in (("audit","cook2"),("rawtaa","unclip"))}
    else:
        raise ValueError("Expected report name and optional capture prefix, host, shader package")
    with (HOME/(sys.argv[1]+".json")).open("x",encoding="utf8")as out:
        json.dump(dict(analysis=sha(Path(__file__)),variants=reports),out,indent=2,allow_nan=False)
