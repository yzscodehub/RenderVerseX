"""Separate display-space endpoint disagreement from residual light response."""
import argparse
import json
from pathlib import Path
import re
import sys

import numpy as np

HERE = Path(__file__).resolve().parent
sys.path.insert(0,str(HERE.parents[1]))
from room import HEADER, ROOT, SEEDS, check, sha, write

HOME = ROOT/"build/G5"
MODES = ("both","moved","jump","sweep","settle")


def metrics(x):
    check(x.size and np.isfinite(x).all(),"Invalid signed residual")
    a = np.abs(x)
    return dict(mae=float(a.mean()), signedMean=float(x.mean()), max=int(a.max()),
                overTwo=int(np.count_nonzero(a>2)), count=int(x.size))


def separate(source, cached, end, cached_end):
    # Work with signed channel differences. Absolute errors do not add.
    a,b,c,d = [np.asarray(x,dtype=np.int16) for x in (source,cached,end,cached_end)]
    check(a.shape==b.shape==c.shape==d.shape,"Mismatched image extents")
    residual, candidate, offset = a-c,b-d,d-c
    check(np.array_equal(candidate + offset,b-c),"Broken endpoint decomposition")
    return dict(directToDirect=metrics(residual),reuseToReuse=metrics(candidate),endpointShift=metrics(offset),
                reuseToDirect=metrics(b-c),changeDifference=metrics(candidate-residual))


def read_record(root,entry,api,seed,arm,mode):
    name = f"{seed}-{arm}-{mode}"
    check(entry["directory"]==name and entry["seed"]==seed and entry["mode"]==mode and
          entry["cacheMode"]==arm and entry["captureTick"]==120, "Foreign grid capture")
    folder = root/name
    check(folder.resolve(strict=True)==folder and
          all(sha(folder/k)==value for k,value in entry["files"].items()), "Changed grid evidence")
    doc = json.loads((folder/"report.json").read_bytes())
    check(doc["pass"] and doc["backend"]==api and doc["presentedFrameSequence"]==entry["frame"] and
          doc["visualContractReceipt"]["deterministicSeed"]==seed,"Mismatched grid input")
    raw = (folder/"frame.ppm").read_bytes()
    check(raw.startswith(HEADER) and len(raw)==len(HEADER)+2560*1440*3,"Expected 2K PPM")
    return np.frombuffer(raw,np.uint8,offset=len(HEADER)).reshape(-1,3)[:,2].copy()


def evaluate(root,doc,api):
    check(doc["schema"]=="RVX.G5.WorldCacheComparison.v1" and doc["status"]=="measured" and
          doc["backend"]==api and not doc["pilot"] and doc["allQualityWindowsUsedCache"] and
          len(doc["quality"])==len(SEEDS), "Missing measured cache responses")
    result = []
    for seed in SEEDS:
        native, = [x for x in doc["quality"] if x["seed"]==seed]
        data = {}
        for arm in ("source","reuse"):
            data[arm] = {}
            for mode in MODES:
                row, = [x for x in doc["evidence"] if x["seed"]==seed and x["mode"]==mode and x["cacheMode"]==arm]
                data[arm][mode] = read_record(root,row,api,seed,arm,mode)
        first,second = data["source"],data["reuse"]
        roi = abs(first["both"].astype(np.int16)-first["moved"]) >= doc["thresholds"]["changedBlueThreshold8Bit"]
        check(0 < roi.sum()==native["changedPixels"] < roi.size,"Unbound moving-light ROI")
        regions = {}
        for label,mask in (("full",slice(None)),("changed",roi),("rest",~roi)):
            response = {}
            for mode in ("jump","sweep","settle"):
                terms = separate(first[mode][mask],second[mode][mask],first["moved"][mask],second["moved"][mask])
                for arm,metric in (("source","directToDirect"),("reuse","reuseToDirect")):
                    check(terms[metric]["mae"] == native["response"][arm][mode][label]["mae"][2],
                          "New decomposition disagrees with the original comparison")
                response[mode] = terms
            regions[label] = response
        result.append(dict(seed=seed,changedPixels=int(roi.sum()),regions=regions))
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--backend",choices=("dx12","vulkan"),required=True)
    args = parser.parse_args()
    check(Path.cwd().resolve()==ROOT and HOME.resolve()==HOME and re.fullmatch("[a-z][a-z0-9-]{0,32}",args.tag),
          "Expected a local analysis tag")
    root = HOME/("g5-"+args.backend)
    path = root/"result.json"
    original = sha(path)
    doc = json.loads(path.read_bytes())
    rows = evaluate(root,doc,args.backend)
    check(sha(path)==original,"Changed input report")
    directory = HOME/args.tag
    directory.mkdir()
    write(directory/"result.json",dict(schema="RVX.G5.ResponseShift.v1",backend=args.backend,measurement=original,
                                      runner=sha(Path(__file__)),cases=rows,originalQualified=doc["qualified"],
                                      scope="Blue channel, 8-bit display values. Static endpoint and movement per estimator."))
    print(args.backend,[(r["seed"],round(r["regions"]["full"]["sweep"]["reuseToReuse"]["mae"],4))
                        for r in rows])
