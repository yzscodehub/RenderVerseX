"""A local-only review page for the engine variant, never using the earlier pilot as evidence."""
import json
import argparse
from pathlib import Path

import numpy as np
from PIL import Image
import capture
from capture import LAB, ROOT, HOME, bound, destination, digest, require, verify, write_json
from compare import LUMA
from report import png

HERE=Path(__file__).resolve().parent
OUTPUT=ROOT/"ArchitectureReview/RoomClearcoat.html"


def main(tag):
    require(not OUTPUT.exists(),"Leave existing review pages in place")
    root=destination(tag)
    pins={p:digest(p) for p in (Path(__file__).resolve(),HERE/"page.in.html",HERE/"capture.py",
                                LAB/"report.py",LAB/"compare.py")}
    refs=capture.reference_patches("ref-analysis",pins)
    data={}
    root.mkdir()
    images=root/"images"
    images.mkdir()
    for api in ("dx12","vulkan"):
        book=bound(HOME/("coat-engine-"+api)/"result.json",pins)
        study=HOME/("coat-verify-"+api)
        record=bound(study/"result.json",pins)
        require(record["engine"] and record["passed"] and record["quality"]["passed"] and
                record["changed"]==book["changed"] and record["backend"]==api and
                [(r["seed"],r["arm"]) for r in record["runs"]]==list(capture.ORDER),"Unqualified candidate")
        data[api]={}
        for r in record["runs"]:
            arm,seed=r["arm"],str(r["seed"])
            expected=book["stock"] if arm=="stock" else book["shaders"]
            require(r["pair"]=={k:expected[k] for k in book["changed"]},"Unbound estimator")
            for file,h in r["capture"]["files"].items():
                pins[study/r["folder"]/file]=h
            src=study/r["folder"]/"frame.ppm"
            with Image.open(src) as img:
                rgb=np.asarray(img)
            target=images/f"{api}-{seed}-{arm}.png"
            png(target,rgb)
            for k,(x,y,w,h) in capture.REGIONS.items():
                scores=capture.values(rgb[y:y+h,x:x+w]@LUMA,refs[k])
                require(all(abs(v-r["regions"][k][name])<1.e-5 for name,v in scores.items()),"Region drift")
            pair=data[api].setdefault(seed,{})
            pair[arm]=dict(url="../"+target.relative_to(ROOT).as_posix(),metrics=r["regions"],
                           rays=r["reflectionRays"],frame=r["capture"]["frame"])
    verify(pins)
    template=(HERE/"page.in.html").read_text(encoding="utf8")
    require(template.count("{{RESULTS}}")==1,"Missing data target")
    with OUTPUT.open("x",encoding="utf8",newline="\n") as stream:
        stream.write(template.replace("{{RESULTS}}",json.dumps(data,allow_nan=False,separators=(",",":"))))
    write_json(root/"result.json",dict(passed=True,schema="RVX.PathReference.CoatDisplay.v1",
              sources={str(p):h for p,h in pins.items()},html=digest(OUTPUT),
              images={p.name:digest(p) for p in images.iterdir()}))
    print("Verified eight engine images and all fixed region readings")


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    main(**vars(parser.parse_args()))
