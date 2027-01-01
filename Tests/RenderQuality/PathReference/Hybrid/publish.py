"""Publish a local, lossless 2K viewer only from bound, verified PPM captures."""
import argparse
import json
import os
from pathlib import Path

from PIL import Image

import analyze
from analyze import HOME, ROOT, SEEDS, MODES, bound, destination, digest, require, verify, write_json

HERE = Path(__file__).resolve().parent
PAGE = ROOT/"ArchitectureReview/RoomHybrid.html"
TEMPLATE = HERE/"view.html.in"
ARMS = (*MODES,"stable")
FOCUS = ("leftGloss","rightGloss")


def attach(pins,label):
    proof = bound(HOME/label/"result.json",pins)
    require(proof["passed"], "Ineligible measurement "+label)
    for p,h in proof["pins"].items():
        require(pins.setdefault(Path(p),h)==h, "Mismatched proof inputs")
    return proof


def metrics(score,policy,late):
    data = dict(fixed={str(s):{} for s in SEEDS},motion={},late={})
    for k in ARMS:
        measurement = policy if k=="stable" else score
        arm = k if k!="stable" else "hybrid"
        for seed in data["fixed"]:
            data["fixed"][seed][k] = [measurement["fixed"][seed][arm][n]["mae"] for n in FOCUS]
        data["motion"][k] = [measurement["moving"]["regions"][n]["modes"][arm]["endpointMAE"] for n in FOCUS]
        data["late"][k] = [late["results"][k][n]["endpointMAE"] for n in ("floor","coat")]
    return data


def publish(tag):
    root = destination(tag)
    pins = {p:digest(p) for p in (Path(__file__).resolve(),TEMPLATE,Path(analyze.__file__))}
    require(not os.path.lexists(PAGE) and PAGE.parent.resolve(strict=True)==PAGE.parent, "Viewer already exists")
    data = dict(base="../build/Reference/"+tag+"/images/")
    source = {}
    for s,api in (("dx","dx12"),("vk","vulkan")):
        trial,late = "hybrid-policy-"+s,"hybrid-check-"+s
        policy = attach(pins,trial)
        score = attach(pins,policy["score"])
        transfer = attach(pins,late)
        require(score["schema"]==analyze.SCHEMA and
                policy["schema"]=="RVX.PathReference.StabilizedCoat.v1" and
                transfer["schema"]=="RVX.PathReference.CoatTransfer.v1" and
                policy["variant"]==transfer["variant"] and policy["series"]==score["series"] and
                all(d["backend"]==api for d in (policy,score,transfer)), "Mixed reports")
        data[s] = metrics(score,policy,transfer)
        for label in (*score["series"],transfer["series"],trial,late):
            group = attach(pins,label)
            require(group["backend"]==api,"Wrong image backend")
            for row in group["runs"]:
                m = "stable" if label in (trial,late) else row["arm"]
                name = f'{s}-{row["pose"]}-{row["tick"]}-{row["seed"]}-{m}.png'
                frame = HOME/label/row["name"]/"frame.ppm"
                require(frame.resolve(strict=True)==frame and frame.is_relative_to(HOME/label) and
                        name not in source and pins.setdefault(frame,row["files"]["frame.ppm"])==row["files"]["frame.ppm"],
                        "Unbound or duplicate capture")
                source[name] = frame
    expected = {f"{api}-{pose}-{s}-{arm}.png" for api in ("dx","vk") for pose in
                ("fixed-120","move-118","move-119","move-120","hold-120","move-360","hold-360")
                for s in (SEEDS[:1] if pose.endswith("360") else SEEDS) for arm in ARMS}
    require(set(source)==expected, "Incomplete viewer")
    verify(pins)
    images = root/"images"
    images.mkdir(parents=True)
    report = dict(schema="RVX.PathReference.HybridDisplay.v1",passed=False,images={},
                  source={k:str(p) for k,p in source.items()},pins={str(p):h for p,h in pins.items()})
    try:
        for name,path in source.items():
            dest = images/name
            with Image.open(path) as raw:
                require(raw.size==(2560,1440) and raw.mode=="RGB","Bad image dimensions")
                raw.save(dest,format="PNG",compress_level=2)
                with Image.open(dest) as stored:
                    require(stored.tobytes()==raw.tobytes(),"Pixel drift in export")
            report["images"][name]=digest(dest)
        verify(pins)
        template = TEMPLATE.read_text(encoding="utf8")
        require(template.count("__DATA__")==1,"Changed template")
        with PAGE.open("x",encoding="utf8",newline="\n") as out:
            out.write(template.replace("__DATA__",json.dumps(data,allow_nan=False)))
        report.update(passed=True,html=digest(PAGE))
        print(PAGE,len(source),"verified lossless 2K frames")
    finally:
        write_json(root/"result.json",report)


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    publish(**vars(parser.parse_args()))
