"""Replay just the one altered arm. All three other modes remain pinned observations."""
import argparse
from pathlib import Path
import re
import shutil
import subprocess
import sys

import numpy as np

import capture_series as capture
import alignment
import confidence
import planes
from capture_series import HOME, ROOT, SEEDS, STOCK, cook, destination, digest, finish, read, require, verify, write_json

# RoomFinish and the CPU reference have separate modules named compare.
sys.modules.pop("compare", None)
sys.path.insert(0, str(Path(__file__).resolve().parent))
import analyze

require(Path(analyze.__file__).resolve() == Path(__file__).resolve().with_name("analyze.py") and
        Path(analyze.reference.__file__).resolve() == analyze.HERE.parent/"Coat/capture.py" and
        Path(finish.compare.__file__).resolve() == cook.GI/"Reflections/compare.py", "Wrong analysis helpers")

SCHEMA = "RVX.PathReference.StabilizedCoat.v1"


def compare_routes(previous, current, repeat=None):
    if repeat is None:
        for name in ("depth","guide","tag","eligible","before","baseline"):
            require(np.array_equal(previous[name],current[name]), "Changed receiver or primary signal: "+name)
        changed = np.zeros_like(previous["eligible"])
    else:
        changed = alignment.geometry(previous,current)
        repeat["geometry"] = int(changed.sum())
        for name in ("before","baseline"):
            repeat[name] = alignment.signal(previous[name],current[name])
    sel = current["eligible"] & ~changed
    a,b = previous["weight"], current["weight"]
    common = sel & (a>0) & (b>0)
    untouched = ~current["eligible"] & ~changed
    if repeat is None:
        require(np.array_equal(previous["traced"][common],current["traced"][common]) and
                np.array_equal(previous["scene"][untouched],current["scene"][untouched]),
                "Changed proposals or unselected surfaces")
    else:
        repeat["traced"] = alignment.signal(previous["traced"][common],current["traced"][common])
        repeat["outside"] = alignment.signal(previous["scene"][untouched],current["scene"][untouched])
    # Probes are unchanged. The no-probe branch is 1-(1-w)^2, bounded
    # by 1.5 quantization steps because both inputs are independently rounded.
    delta = np.abs(b - a*(2.0-a))
    different = ((b<a) | ((b!=a) & (delta>1.5/219+1.e-6))) & ~changed
    if repeat is not None:
        repeat["routeExceptions"] = int(different.sum())
    require(different.mean() <= (0 if repeat is None else .001), "Unexpected screen-confidence policy")
    return int(((b>a) & sel & ~different).sum())


def check_frame(folder,row,original,original_row):
    old = planes.read(original)
    header,new = planes._decode(folder)
    stats = planes._counters(header,(folder/"host.log").read_text(encoding="utf8",errors="replace"),
                             row["frame"],"hybrid")
    stats["sampled"] = planes._routes(new)
    stats["repeat"] = alignment.controls(original_row["controls"],row["controls"])
    require(stats["sampled"]["route32"]==0 and
            analyze.journal(folder,row)==analyze.journal(original,original_row), "Camera, seed, GI or SSR drift")
    stats["maxAbsError"] = planes._composition("hybrid",new)
    stats["changedWeights"] = compare_routes(old,new,stats["repeat"])
    require(stats["changedWeights"]>0,"No screen-confidence change")
    return stats


def motion_with_original_routes(paths, original, previous):
    # Retain the same sensor populations even when the new curve rounds
    # a partial hit to an all-ray fallback. The named rectangles never move.
    out = analyze.motion_quality(paths)
    end = planes.read(original)
    masks = dict(fallback=end["weight"]==1,blended=(end["weight"]>0)&(end["weight"]<1),
                 unselected=~end["eligible"])
    def grid(pose,t,s,m):
        return analyze.rgb(paths[pose,t,s][m])[2::4,2::4].astype(np.float32)
    seq = {m:np.stack([[grid("move",t,s,m) for t in analyze.TICKS] for s in SEEDS]) for m in planes.MODES}
    held = {m:np.stack([grid("hold",120,s,m) for s in SEEDS]) for m in planes.MODES}
    out["regions"].update(analyze.motion.measure(seq,held,masks)["regions"])
    require(all(v["pixels"]==previous["regions"][k]["pixels"] for k,v in out["regions"].items()),
            "Motion mask populations changed")
    out["maskSource"] = str(original)
    return out


def main(tag,score,variant):
    root = destination(tag)
    require(all(re.fullmatch("[a-z][a-z0-9-]{0,36}",t) for t in (score,variant)),"Invalid evidence tag")
    pins = {}
    prev,trial = [analyze.bound(HOME/t/"result.json",pins) for t in (score,variant)]
    require(prev["schema"] == analyze.SCHEMA and trial["schema"] == confidence.SCHEMA and
            prev["passed"] and trial["passed"] and trial["pair"] == prev["shaders"] and
            prev["backend"]==trial["backend"],"Unrelated series")
    for table in (prev["pins"],trial["pins"]):
        for name,h in table.items():
            require(pins.setdefault(Path(name),h)==h,"Mixed evidence")
    for p in (Path(__file__).resolve(),Path(capture.__file__),Path(analyze.__file__)):
        require(pins.setdefault(p,digest(p))==digest(p),"Changed scoring tool")
    verify(pins)
    commit = subprocess.check_output(["git","rev-parse","HEAD"],text=True,creationflags=subprocess.CREATE_NO_WINDOW).strip()
    binary = read(HOME/prev["host"]/"result.json")
    exe = HOME/prev["host"]/capture.host.EXE
    original = read(HOME/prev["shaders"]/"result.json")
    shaders = HOME/variant/"Shaders"
    key = original["resolve"]
    require(commit==prev["commit"] and digest(exe)==binary["imageSHA256"] and
            binary["stock"] == digest(STOCK) and trial["shaders"]==cook.inventory(shaders) and
            trial["resolve"]==key and trial["shaders"]==
            {**original["arms"]["hybrid"]["shaders"],key:digest(shaders/key)} and
            trial["shaders"][key]!=original["arms"]["hybrid"]["shaders"][key],"Unexpected variant")
    refs = analyze.reference.reference_patches("ref-analysis",pins)
    root.mkdir()
    report = dict(schema=SCHEMA,passed=False,score=score,backend=prev["backend"],variant=variant,
                  series=prev["series"],runs=[],frames={})
    paths = {}
    try:
        app = root/"app"
        files = finish.room.stage(app,shaders)
        shutil.copyfile(exe,app/exe.name)
        files[exe.name]=digest(exe)
        require(files==finish.inventory(app) and all(
                files["Assets/AuthoredLivingRoomCooked/"+p.relative_to(capture.PACKAGE).as_posix()]==h
                for p,h in pins.items() if p.is_relative_to(capture.PACKAGE)), "Unexpected stage")
        for label in prev["series"]:
            base = HOME/label
            series = read(base/"result.json")
            for r in series["runs"]:
                group = (r["pose"],r["tick"],r["seed"])
                paths.setdefault(group,{})[r["arm"]] = base/r["name"]
                if r["arm"]!="hybrid":
                    continue
                row = capture.launch(root,app,prev["backend"],*group,"hybrid",commit)
                name = row["name"]
                report["frames"][name] = check_frame(root/name,row,base/r["name"],r)
                report["runs"].append(row)
                paths[group]["hybrid"] = root/name
                require(files==finish.inventory(app),"Application drift")
        require(len(paths)==len(report["runs"])==10 and all(
                finish.inventory(root/r["name"])==r["files"] for r in report["runs"]), "Changed sequence")
        report["fixed"] = analyze.fixed_quality(paths,refs)
        report["moving"] = motion_with_original_routes(
            paths, HOME/prev["series"][1]/f"move-120-{SEEDS[0]}-hybrid",prev["moving"])
        report["quality"] = analyze.grade(report["fixed"],report["moving"])
        verify(pins)
        report.update(passed=True,pins={str(p):h for p,h in pins.items()})
        print(report["backend"],"confidence trial, quality exceptions",
              [n for n,v in report["quality"]["checks"].items() if not v])
    finally:
        write_json(root/"result.json",report)


if __name__=="__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("tag")
    cli.add_argument("--score",required=True)
    cli.add_argument("--variant",required=True)
    main(**vars(cli.parse_args()))
