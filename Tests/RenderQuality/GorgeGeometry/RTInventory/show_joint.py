"""Export the exact four joint frame windows and static paired views to lossless PNG."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[4] / "Scripts"))
from render_evidence import load_index

import re

import numpy as np
from PIL import Image

HERE=Path(__file__).resolve().parent
ROOT=HERE.parents[3]
HOME=ROOT/"build/N0"
PAGE=ROOT/"build/GorgeJoint.html"
TEMPLATE=HERE/"joint.in.html"


def check(condition,reason):
    if not condition:
        raise ValueError(reason)


def read(path):
    return json.loads(path.read_text(encoding="utf-8-sig"))


def digest(path):
    with path.open("rb") as src:
        return hashlib.file_digest(src,"sha256").hexdigest()


def source(ledger,tag,pins):
    path=HOME/tag/"result.json"
    e=ledger[tag]
    check(e["result"]=="passed" and e["exitCode"]==0 and ROOT/e["artifact"]==path and
          e["artifactSha256"]==digest(path),"Unknown evidence "+tag)
    pins[path.relative_to(ROOT).as_posix()]=digest(path)
    return read(path)


def decoded_rgb(path):
    with Image.open(path) as frame:
        check(frame.mode=="RGB" and frame.size==(2560,1440),"Wrong optical capture")
        return frame.tobytes()


def capture(folder,frame,files,output,paths):
    key=frame["image"]
    raw=folder/key
    check(raw.resolve(strict=True)==raw and raw.parent==folder and
          digest(raw)==frame["imageSha256"].lower()==files[key],"Wrong image or binding")
    payload=decoded_rgb(raw)
    filename=frame["imageSha256"].lower()[:24]+".png"
    target=output/filename
    if not target.exists():
        with Image.open(raw) as image, target.open("xb") as out:
            image.save(out,"PNG",compress_level=3)
    check(decoded_rgb(target)==payload,"Lossless conversion differs")
    paths[raw.relative_to(ROOT).as_posix()]=dict(source=digest(raw),path=target.relative_to(ROOT).as_posix(),
                                                 png=digest(target))
    return ("../"+target.relative_to(ROOT).as_posix(),np.frombuffer(payload,np.uint8).reshape(-1,3))


def main(tag):
    check(__debug__ and Path.cwd()==ROOT and HOME.resolve(strict=True)==HOME and not os.path.lexists(PAGE)
          and re.fullmatch("[a-z][a-z0-9-]{0,32}",tag),"Choose a fresh report")
    entry = load_index(ROOT)
    ledger={r["verificationId"]:r for r in entry["evidence"]}
    root=HOME/tag
    check(not os.path.lexists(root),"Existing optical output")
    images=root/"images"
    pins={p.relative_to(ROOT).as_posix():digest(p) for p in (TEMPLATE,Path(__file__).resolve())}
    doc=source(ledger,"joint-lighting",pins)
    check(doc["passed"] and [p["enabled"] for p in doc["geometry"]]==[False,True] and
          not any(doc["geometry"][1]["transportDifferences"].values()) and
          not any(doc["geometry"][1]["tableDifferences"]) and len(doc["runs"])==4,
          "Unqualified primary result")
    root.mkdir()
    images.mkdir()
    data,paths={},{}
    for i,tick in enumerate((898,899,900)):
        cam=data[str(tick)]={"frames":{}}
        decoded={}
        for run in doc["runs"]:
            key=run["arm"]+("-on" if run["enabled"] else "-off")
            frame=run["window"][i]
            check(frame["tick"]==tick and key not in decoded,"Foreign tick or duplicate variant")
            name,rgb=capture(HOME/"joint-lighting"/run["tag"],frame,run["files"],images,paths)
            decoded[key]=rgb
            cam["frames"][key]=name
            if key=="stream-on":
                shot=run["transport"]["probes"][i]
                check(shot["sequence"]==frame["frameSequence"] and shot["tick"]==tick and shot["bindings"]==887,
                      "Unbound packed result")
                cam.update(bindings=shot["bindings"],packed=sum(shot["bytes"]),hits=run["stream"]["pageHits"],
                           reads=run["stream"]["pageReads"])
        for pair in doc["geometry"]:
            proof=pair["exact"][i]
            mode="on" if pair["enabled"] else "off"
            check(pair["passed"] and proof["tick"]==tick and all(proof[k] for k in
                  ("colorExact","velocityExact","csmExact","drawIdentityExact")) and
                  not any(proof["pixelDifferences"].values()) and
                  np.array_equal(decoded["source-"+mode],decoded["stream-"+mode]),"Observed geometry drift")
        cam["saved"]=doc["geometry"][1]["exact"][i]["savedMainTriangles"]
        check(cam["saved"]>0 and cam["saved"]==doc["geometry"][0]["exact"][i]["savedMainTriangles"],
              "No verified reduction at this tick")
        changed=int(np.count_nonzero(np.any(decoded["stream-off"]!=decoded["stream-on"],axis=1)))
        for kind in ("source","stream"):
            light=doc["lighting"][kind][i]
            check(light["matchedWork"] and light["color"]["changedPixels"]==changed>0,
                  "Lighting isolation failed")
        cam.update(changed=changed,evidence="../build/N0/joint-lighting/result.json")
    for view in ("hero","forest"):
        key="pack-order-"+view
        record=source(ledger,key,pins)
        check(record["status"]=="measured" and record["view"]==view,"Unknown camera")
        frames={}
        rgb=[]
        for arm,name in (("off","source-off"),("packed","source-on")):
            run=record["runs"][arm]
            frame=run["frames"][-1]
            check(frame["tick"]==24,"Unexpected fixed frame")
            url,payload=capture(HOME/key/arm,frame,run["files"],images,paths)
            frames[name]=url
            rgb.append(payload)
        changed=int(np.count_nonzero(np.any(rgb[0]!=rgb[1],axis=1)))
        check(changed==record["comparison"][-1]["changedPixels"]>0,"Wrong displayed change")
        probe=record["runs"]["packed"]["probes"][-1]
        data[view]=dict(frames=frames,bindings=probe["bindings"],packed=sum(probe["bytes"]),changed=changed,
                        evidence="../build/N0/"+key+"/result.json")
    template=TEMPLATE.read_text(encoding="utf8")
    check(len(paths)==16 and template.count("{{GALLERY}}")==1,"Incomplete display controls")
    payload=json.dumps(data,separators=(",",":"),allow_nan=False).replace("<","\\u003c")
    with PAGE.open("x",encoding="utf8",newline="\n") as page:
        page.write(template.replace("{{GALLERY}}",payload))
    with (root/"result.json").open("x",encoding="utf8") as fp:
        json.dump(dict(schema="RVX.Gorge.JointDisplay.v1",pins=pins,images=paths,data=data,
                       html=digest(PAGE),passed=True),fp,sort_keys=True,indent=2)
    print("Matched 16 original readbacks, unique images",len(list(images.iterdir())),digest(PAGE))


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    main(**vars(parser.parse_args()))
