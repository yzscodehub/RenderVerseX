"""Untuned 360-tick camera transfer. One seed, paired endpoints, no flicker claim."""
import argparse
from pathlib import Path
import re
import shutil
import subprocess

import numpy as np

import stabilize as trial
from stabilize import (HOME, STOCK, analyze, capture, confidence, cook, destination, digest, finish,
                       planes, read, require, verify, write_json)

SCHEMA = "RVX.PathReference.CoatTransfer.v1"


def evaluate(paths):
    end = planes.read(paths["move"]["ssr"])
    cover = end["eligible"]
    result = {}
    for k in ("ssr","hybrid","stable","full","off"):
        a,b = [analyze.rgb(paths[q][k])[2::4,2::4] @ analyze.LUMA for q in ("move","hold")]
        full = analyze.rgb(paths["move"]["full"])[2::4,2::4] @ analyze.LUMA
        out = {}
        y,x = np.mgrid[2:1440:4,2:2560:4]
        for scope,mask in (("coat",cover),("unselected",~cover),
                           ("floor",cover & (y>=1152) & (x>960) & (x<2050))):
            err = np.abs(a[mask]-b[mask])
            out[scope] = dict(count=int(mask.sum()),endpointMAE=float(err.mean()),
                              endpointP95=float(np.percentile(err,95)),
                              fullMAE=float(np.abs(a[mask]-full[mask]).mean()))
        result[k] = out
    return result


def run(tag, series, variant):
    root = destination(tag)
    require(all(re.fullmatch("[a-z][a-z0-9-]{0,36}",s) for s in (series,variant)), "Invalid label")
    base = HOME/series
    pins = {}
    cap = analyze.bound(base/"result.json",pins)
    policy = analyze.bound(HOME/variant/"result.json",pins)
    require(cap["passed"] and cap["schema"]==capture.SCHEMA and cap["suite"]=="turn" and
            policy["passed"] and policy["schema"]==confidence.SCHEMA and cap["backend"]==policy["backend"],
            "Wrong camera or variant")
    for table in (cap["pins"],policy["pins"]):
        for key,h in table.items():
            require(pins.setdefault(Path(key),h)==h,"Inconsistent input")
    for module in (trial,analyze,planes,trial.alignment,analyze.motion):
        p=Path(module.__file__).resolve()
        pins[p]=digest(p)
    pins[Path(__file__).resolve()] = digest(Path(__file__))
    verify(pins)
    shaders = HOME/variant/"Shaders"
    refreshed = read(HOME/cap["shaders"]/"result.json")
    original = read(HOME/policy["pair"]/"result.json")
    key = policy["resolve"]
    target = {"dx12":"DX12","vulkan":"Vulkan"}[cap["backend"]]
    # Cook container provenance includes the complete source inventory.
    # The added policy include is unused in these four original modes.
    # Require identical compiled program, key, permutation and reflection.
    for mode in planes.MODES:
        a,b = (d["arms"][mode] for d in (refreshed,original))
        left,right = (HOME/t/mode/"Shaders" for t in (cap["shaders"],policy["pair"]))
        require(a["shaders"]==cook.inventory(left) and b["shaders"]==cook.inventory(right) and
                a["shaders"].keys()==b["shaders"].keys() and a["mode"]==b["mode"] and
                a["secondarySource"]==b["secondarySource"] and a["changed"].keys()==b["changed"].keys(),
                "Unpaired shader inventories")
        for k,h in a["shaders"].items():
            if b["shaders"][k]!=h:
                require(k in a["changed"] and cook.parts(left/k,target)==cook.parts(right/k,target),
                        "Compiled control drift")
                pins[left/k],pins[right/k] = h,b["shaders"][k]
    require(refreshed["passed"] and refreshed["schema"]==cook.SCHEMA and
            refreshed["originalSources"]==cook.inventory(cook.SOURCE) and
            cook.inventory(shaders)==policy["shaders"] and
            policy["shaders"]=={**original["arms"]["hybrid"]["shaders"],key:policy["shaders"][key]},
            "Transfer needs identical original programs and a single isolated resolve change")
    commit = subprocess.check_output(["git","rev-parse","HEAD"],text=True,creationflags=subprocess.CREATE_NO_WINDOW).strip()
    exe = HOME/cap["host"]/capture.host.EXE
    require(commit==cap["commit"] and digest(exe)==pins[exe] and digest(STOCK)==pins[STOCK],"Changed host")
    rows = {(r["pose"],r["tick"],r["seed"],r["arm"]):r for r in cap["runs"]}
    require(len(rows)==len(cap["runs"])==8,"Incomplete second view")
    tracks, paths, frames = {},{},{}
    for q in ("move","hold"):
        frames[q],paths[q] = analyze.group(base,rows,q,360,2603,tracks,pins)
    require(tracks["move",360][-1]==tracks["hold",360][-1] and
            len({r[32:35] for r in tracks["hold",360]})==1 and
            len({r[32:35] for r in tracks["move",360]})>100,"Bad 360 motion or hold")
    root.mkdir()
    report = dict(schema=SCHEMA,passed=False,backend=cap["backend"],series=series,variant=variant,
                  pins={str(p):h for p,h in pins.items()},runs=[],frames=frames)
    try:
        app = root/"app"
        files = finish.room.stage(app,shaders)
        shutil.copyfile(exe,app/exe.name)
        files[exe.name] = digest(exe)
        require(all(files["Assets/AuthoredLivingRoomCooked/"+p.relative_to(capture.PACKAGE).as_posix()]==h
                    for p,h in pins.items() if p.is_relative_to(capture.PACKAGE)) and
                finish.inventory(app)==files,"Asset or stage mismatch")
        for q in ("move","hold"):
            row = capture.launch(root,app,cap["backend"],q,360,2603,"hybrid",commit)
            paths[q]["stable"] = root/row["name"]
            frames[q]["stable"] = trial.check_frame(paths[q]["stable"],row,paths[q]["hybrid"],
                                                    rows[q,360,2603,"hybrid"])
            report["runs"].append(row)
            require(finish.inventory(app)==files,"Transfer inputs changed")
        report["results"]=evaluate(paths)
        verify(pins)
        require(all(finish.inventory(root/r["name"])==r["files"] for r in report["runs"]),"Changed readback")
        report["passed"]=True
        print(cap["backend"],"late floor",[(m,round(a["floor"]["endpointMAE"],3))
                                           for m,a in report["results"].items()])
    finally:
        write_json(root/"result.json",report)


if __name__=="__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("tag")
    cli.add_argument("--series",required=True)
    cli.add_argument("--variant",required=True)
    run(**vars(cli.parse_args()))
