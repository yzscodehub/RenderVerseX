"""Four controls, two seeds, one matched 2K sensor. No timing or ghost-free certification."""
import argparse
import json
from pathlib import Path
import re
import struct
import sys

import numpy as np
from PIL import Image
import motion
import planes

HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(HERE.parent), str(HERE.parent/"Coat")]
import capture as reference
from run import HOME, REGIONS, ROOT, SEEDS, destination, digest, read, require, verify, write_json
from compare import LUMA, bound

SCHEMA = "RVX.PathReference.HybridScore.v1"
MODES = planes.MODES
TICKS = (118,119,120)
JITTER = np.array([(0,-1/6),(-1/4,1/6),(1/4,-7/18),(-3/8,-1/18),
                   (1/8,5/18),(-1/8,-5/18),(3/8,1/18),(-7/16,7/18)])
# These are screen windows for the short 118..120 tour segment only.
# They are not assumed to be the same surfaces as the hero CPU patches.
TOUR = dict(leftGloss=(1140,1180,115,140),rightGloss=(1660,1180,132,140),
            mirrorEdge=(890,360,55,396),windowEdge=(1090,492,60,365),
            sofa=(2130,1000,180,120),tableFoot=(1410,1180,140,140))
RECORD = struct.Struct("<QQ16f16f4f4I")


def journal(folder, row):
    data = (folder/"camera.bin").read_bytes()
    frames = list(RECORD.iter_unpack(data))
    end, = [i+1 for i,r in enumerate(frames) if r[0] == row["frame"]]
    n = row["tick"]
    track = frames[end-n:end]
    require(len(track) == n and [r[1] for r in track] == list(range(n)) and
            all(r[0] == row["frame"]-n+1+t and r[37:] == (1000,2560,1440,4,
                (t ^ (row["seed"] * 0x9e3779b9)) & 0xffffffff) for t,r in enumerate(track)),
            "Replay tick or seed discontinuity")
    c = row["controls"]
    require(np.allclose([c["jitter"],c["previousJitter"]], JITTER[[(n-1)%8,(n-2)%8]], rtol=0,atol=1e-6) and
            abs(c["preExposure"] - 1/2.4) < 1.e-6 and track[-1][2:18] == tuple(c["camera"]["vp"]) and
            track[-1][34:37] == tuple(c["camera"]["eye"]), "Misaligned jitter, exposure or projection")
    return [r[2:38] for r in track]


def group(root, rows, pose, tick, seed, tracks, pins):
    fields = {m:rows[pose,tick,seed,m] for m in MODES}
    folders = {m:root/row["name"] for m,row in fields.items()}
    require(all(r["controls"] == fields["ssr"]["controls"] for r in fields.values()), "Unpaired inputs")
    for m,row in fields.items():
        folder = folders[m]
        require(folder.name == f"{pose}-{tick}-{seed}-{m}" and folder.resolve(strict=True)==folder and
                {p.relative_to(folder).as_posix() for p in folder.rglob("*") if p.is_file()} == set(row["files"]),
                "Unexpected frame files")
        for rel,h in row["files"].items():
            path = folder/rel
            require(path.resolve(strict=True) == path and path.is_relative_to(folder) and digest(path)==h,
                    "Capture was modified")
            pins[path] = h
        track = journal(folder,row)
        require(tracks.setdefault((pose,tick),track)==track, "Seeds or modes changed the actual camera")
    verified = planes.validate(folders,{m:r["frame"] for m,r in fields.items()},report_replay=True)
    require(verified["sampled"]["route32"]==0, "Invalid legacy SSR sample")
    return verified, folders


def confirm_motion(tracks):
    end = tracks["move",TICKS[-1]]
    hold = tracks["hold",TICKS[-1]]
    require(all(tracks["move",t] == end[:t] for t in TICKS), "Unrelated deterministic replay prefixes")
    require(hold[-1] == end[-1] and len({r[32:35] for r in hold})==1 and
            len({r[32:35] for r in end[-3:]})==3, "Moving endpoint and stationary lens must coincide")


def rgb(path):
    with Image.open(path/"frame.ppm") as im:
        require(im.size==(2560,1440) and im.mode=="RGB", "Wrong sensor")
        return np.asarray(im)


def fixed_quality(paths, reference_images):
    result = {}
    for seed in SEEDS:
        measures = {}
        for arm in MODES:
            data = rgb(paths["fixed",120,seed][arm])
            measures[arm] = {k:reference.values(data[y:y+h,x:x+w] @ LUMA,reference_images[k])
                             for k,(x,y,w,h) in REGIONS.items()}
        result[str(seed)] = measures
    return result


def motion_quality(paths):
    # Preserve the native pixels. Compact only the unmeasured outside area.
    # Eligibility and fallback masks are defined by the final camera, not by
    # hand-selecting a bright point or comparing the resulting image colors.
    last = planes.read(paths["move",120,SEEDS[0]]["hybrid"])
    masks = {}
    for n,(x,y,w,h) in TOUR.items():
        a = np.zeros((1440,2560),bool)
        a[y:y+h,x:x+w] = True
        masks[n] = a
    for key,match in (("fallback",last["weight"]==1),
                      ("blended",(last["weight"]>0)&(last["weight"]<1)),
                      ("unselected",~last["eligible"])):
        a = np.zeros((1440,2560),bool)
        a[2::4,2::4] = match
        masks[key] = a
    union = np.logical_or.reduce(list(masks.values()))
    compact = {n:a[union][None,:] for n,a in masks.items()}
    def sample(pose,t,seed,mode):
        return rgb(paths[pose,t,seed][mode])[union][None,:].astype(np.float32)
    seq,held = {},{}
    for m in MODES:
        seq[m] = np.stack([[sample("move",t,s,m) for t in TICKS] for s in SEEDS])
        held[m] = np.stack([sample("hold",120,s,m) for s in SEEDS])
    out = motion.measure(seq,held,compact)
    out.update(width=2560,height=1440,ticks=TICKS,windows=TOUR)
    return out


def grade(fixed, moving):
    # Keep evidence validation distinct from the product-quality gates.
    # One code value allows display quantization. No pass grants a default change.
    checks = {}
    for s,q in fixed.items():
        checks["gloss"+s] = all(q["hybrid"][n]["mae"] < q["ssr"][n]["mae"] for n in reference.FOCUS)
        checks["protected"+s] = all(q["hybrid"][n]["mae"] <= q["ssr"][n]["mae"] + 1
                                     for n in REGIONS if n not in reference.FOCUS)
    for n,row in moving["regions"].items():
        v = row["modes"]
        a,b,f = v["ssr"],v["hybrid"],v["full"]
        if n in reference.FOCUS:
            checks[n+"FullGap"] = b["fullMAE"] < a["fullMAE"]
        checks[n+"Flicker"] = b["flickerRMS"] <= f["flickerRMS"] + 1
        checks[n+"Endpoint"] = b["endpointMAE"] <= f["endpointMAE"] + 1
    return dict(checks=checks,passed=all(checks.values()))


def run(tag, fixed, walk):
    root = destination(tag)
    root.mkdir()
    pins = {p:digest(p) for p in [Path(__file__).resolve(),HERE/"planes.py",HERE/"motion.py",HERE/"alignment.py",
            HERE.parent/"Coat/capture.py",HERE.parent/"compare.py",HERE.parent/"run.py"]}
    report = dict(schema=SCHEMA,passed=False,series=[fixed,walk],frames={})
    tracks, paths = {},{}
    try:
        refs = reference.reference_patches("ref-analysis",pins)
        for label,suite,views in ((fixed,"fixed",[("fixed",120)]),
                                  (walk,"walk",[("move",t) for t in TICKS]+[("hold",120)])):
            require(re.fullmatch("[a-z][a-z0-9-]{0,36}",label), "Bad capture label")
            base = HOME/label
            cap = bound(base/"result.json",pins)
            require(cap["schema"]=="RVX.PathReference.HybridSeries.v1" and cap["passed"] and cap["suite"]==suite and
                    all(report.setdefault(k,cap[k])==cap[k] for k in ("backend","host","shaders","commit")),
                    "Unrelated series or mixed backends")
            for k,h in cap["pins"].items():
                require(pins.setdefault(Path(k),h)==h,"Mixed versions")
            rows = {(r["pose"],r["tick"],r["seed"],r["arm"]):r for r in cap["runs"]}
            require(len(rows)==len(cap["runs"])==len(views)*len(SEEDS)*4,"Missing/duplicate observation")
            for pose,tick in views:
                for seed in SEEDS:
                    details,folders = group(base,rows,pose,tick,seed,tracks,pins)
                    report["frames"][f"{pose}-{tick}-{seed}"] = details
                    paths[pose,tick,seed] = folders
        confirm_motion(tracks)
        report["fixed"] = fixed_quality(paths,refs)
        report["moving"] = motion_quality(paths)
        report["quality"] = grade(report["fixed"],report["moving"])
        verify(pins)
        report.update(passed=True,pins={str(p):v for p,v in pins.items()})
        print(report["backend"],"matched",len(paths)*4,"frames. Quality exceptions",
              [n for n,v in report["quality"]["checks"].items() if not v])
    finally:
        write_json(root/"result.json",report)


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--fixed",required=True)
    parser.add_argument("--walk",required=True)
    run(**vars(parser.parse_args()))
