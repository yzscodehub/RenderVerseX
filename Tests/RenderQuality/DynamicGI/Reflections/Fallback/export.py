"""Export lossless screenshot links and a local visual audit of the room contact experiment."""
import argparse
import json
import os
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[5] / "Scripts"))
from render_evidence import load_index

import re

from PIL import Image

from motion import spatial_delta
import measure as lab
from measure import HERE, HOME, ROOT, check, inventory, np, pixels, read, sha, write

REPORT = ROOT/"build/RoomRetrace.html"
TEMPLATE = HERE/"retrace.in.html"


def bound(name,ledger,pins):
    source = HOME/name/"result.json"
    record = ledger[name]
    check(record["result"]=="passed" and record["exitCode"]==0 and
          ROOT/record["artifact"]==source and record["artifactSha256"]==sha(source),"Unbound capture "+name)
    doc = read(source)
    check(doc["backend"]==name.rsplit("-",1)[1] and doc["status"]=="measured","Unqualified result")
    pins[str(source.relative_to(ROOT).as_posix())] = sha(source)
    return doc


def frame(root,name,source,source_hash,exported):
    check(source.resolve(strict=True)==source and source.is_relative_to(ROOT/"build") and
          sha(source)==source_hash and name not in exported,"Missing, changed or duplicate capture")
    target = root/"images"/(name+".png")
    original = pixels(source)
    with target.open("xb") as f:
        Image.fromarray(original).save(f,"PNG",compress_level=3)
    with Image.open(target) as image:
        check(image.mode=="RGB" and image.size==(2560,1440) and np.array_equal(np.asarray(image),original),
              "PNG failed its same-pixel check")
    exported[name] = dict(source=source.relative_to(ROOT).as_posix(),original=source_hash,
                          path=target.relative_to(ROOT).as_posix(),sha256=sha(target))
    return "../"+exported[name]["path"]


def captures(root,key,controls,exported,*,moving=False):
    result = {}
    images,masks = {},{}
    for arm in ("copy","trace"):
        record = controls[arm]
        capture = record["capture"]
        folder = HOME/key/capture["name"]
        check(inventory(folder)==capture["files"],"Capture file set drift")
        diag = lab.check_counters((folder/"host.log").read_text(encoding="utf8",errors="replace"),capture["frame"],arm)
        masks[arm] = lab.unpack_mask((folder/"retrace.bin").read_bytes(),diag,arm)
        if not moving:
            check(diag==record["telemetry"],"Changed fixed-view readback")
        else:
            check(diag["rays"]==record["dispatch"]["rays"] and diag["regions"]["full"]["applied"]==
                  record["dispatch"]["applied"],"Changed tour readback")
        src = folder/"frame.ppm"
        images[arm]=pixels(src)
        stem = key+"-"+str(capture["tick"])+"-"+arm
        result[arm]=frame(root,stem,src,capture["files"]["frame.ppm"],exported)
    check(np.array_equal(masks["copy"]!=0,masks["trace"]!=0),"Lost eligibility match")
    return result,images,masks["trace"]


def fixed(root,key,doc,exported):
    check(doc["sameAppPath"] and doc["eligibilityExact"] and doc["quality"]["gates"]["unchangedDiffuse"] and
          not doc["quality"]["passed"],"Unexpected broad qualification")
    rows = doc["runs"]
    names,images,mask = captures(root,key,rows,exported)
    comparison = doc["reference"]
    file = "authored-living-room-deferred.ppm"
    ray = Path(comparison["directory"])/file
    check(sha(ray)==comparison["files"][file],"Changed direction reference")
    ref = pixels(ray)
    # Recompute display metrics and opening tests on the current overlap.
    detail = lab.opening_checks(images,ref,mask)
    check(detail==doc["closeups"] and doc["rois"]=={k:list(v) for k,v in lab.contact.ROIS.items()},
          "Opening, points or control rectangles no longer match")
    measures = lab.contact.compare(images["copy"],images["trace"],ref)
    check(all(all(abs(value-doc["regions"][k][name])<.0001 for name,value in row.items())
              for k,row in measures.items()),"Display metrics differ")
    diag=rows["trace"]["telemetry"]
    return dict(**names,rays=diag["rays"],eligible=diag["regions"]["full"]["eligible"],
                hit=diag["regions"]["full"]["applied"],hearth=measures["hearth"],
                mirror=measures["mirrorEdge"],opening=detail["opening"]["maxChannel"],
                accepted=doc.get("contactOnly",{}).get("passed",False),evidence="../build/G3/"+key+"/result.json")


def main(tag):
    check(Path.cwd()==ROOT and HOME.resolve(strict=True)==HOME and
          re.fullmatch("[a-z][a-z0-9-]{0,30}",tag) and not os.path.lexists(REPORT),"Expected new output")
    root=HOME/tag
    check(not os.path.lexists(root),"Use an unused export tag")
    ledger = load_index(ROOT)
    index={entry["verificationId"]:entry for entry in ledger["evidence"]}
    root.mkdir()
    (root/"images").mkdir()
    exports,data={},{}
    pins={p.relative_to(ROOT).as_posix():sha(p) for p in
          (TEMPLATE,Path(__file__).resolve(),HERE/"measure.py",lab.FINISH/"support.py",
           lab.FINISH/"contact.py",lab.FINISH/"study_finish.py",HERE/"motion.py")}
    for api in ("dx12","vulkan"):
        records=data[api]={}
        for name,stem in (("short","grazing-rt-"),("long","space-rt-")):
            key=stem+api
            doc=bound(key,index,pins)
            pair=records[name]=fixed(root,key,doc,exports)
            check((name=="short")==pair["accepted"] and (pair["opening"]<=1)==pair["accepted"],
                  "Viewer would misstate eligibility")
        check(records["long"]["hearth"]["deltaMae"] < -1 and records["long"]["mirror"]["deltaMae"]>0,
              "Unexpected comparison direction")
        key="retrace-motion-"+api
        tour=bound(key,index,pins)
        for tick in ("120","360"):
            view=tour["views"][tick]
            urls,images,mask=captures(root,key,view["controls"],exports,moving=True)
            delta=spatial_delta(images["copy"],images["trace"],mask)
            check(delta==view["comparison"],"Changed moving comparison")
            tr=view["controls"]["trace"]["dispatch"]
            records[tick]=dict(**urls,rays=tr["rays"],eligible=tr["eligible"],hit=tr["applied"],delta=delta,
                               evidence="../build/G3/"+key+"/result.json")
    template=TEMPLATE.read_text(encoding="utf8")
    check(template.count("{{ROOM_DATA}}")==1 and len(exports)==16,"Unexpected visual inventory")
    text=json.dumps(data,ensure_ascii=False,separators=(",",":"),allow_nan=False).replace("<","\\u003c")
    with REPORT.open("x",encoding="utf8",newline="\n") as f:
        f.write(template.replace("{{ROOM_DATA}}",text))
    write(root/"result.json",dict(schema="RVX.Room.RetraceDisplay.v1",html=sha(REPORT),pins=pins,
                                  images=exports,data=data,verified=True))
    print("Verified",len(exports),"2K PNGs",REPORT,sha(REPORT))


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    main(**vars(parser.parse_args()))
