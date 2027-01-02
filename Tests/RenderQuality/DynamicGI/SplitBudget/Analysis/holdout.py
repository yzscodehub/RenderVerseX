"""Leave one seed out when estimating the endpoint of the point-light translation."""
import argparse
import json
import os
from pathlib import Path
import re
import sys

for key in ("OPENBLAS_NUM_THREADS","OMP_NUM_THREADS","MKL_NUM_THREADS"):
    os.environ[key] = "1"
import numpy as np

HERE = Path(__file__).resolve().parent
sys.path.insert(0,str(HERE.parents[1]))
from room import HEADER, ROOT, SEEDS, sha, write, check

HOME = ROOT/"build/G3"
ARMS = ("fixed","coupled","split")
MODES = ("moved","sweep","settle")
PREFIX_ARMS = (*ARMS,"prefix")
PREFIX_MODES = ("both","moved","jump","sweep","settle")


def heldout_endpoints(controls, excluded):
    check(len(controls)==4 and excluded in controls,"Expected four independent control seeds")
    items = [x for key,x in controls.items() if key!=excluded]
    check(all(x.dtype==np.uint8 and x.shape==items[0].shape and x.shape[-1]==3 for x in items),
          "Control shape or representation changed")
    # Retain an integer numerator so the endpoint is not rounded to a code.
    return np.add.reduce(items,axis=0,dtype=np.int16)


def masks(initial,endpoint,threshold):
    roi = np.abs(initial[:,:,2]-endpoint[:,:,2]) >= 3*threshold
    luma = (endpoint[:,:,0]*0.2126+endpoint[:,:,1]*0.7152+endpoint[:,:,2]*0.0722)/3.
    edges = np.zeros(roi.shape,dtype=bool)
    x = np.abs(np.diff(luma,axis=1))>=8
    y = np.abs(np.diff(luma,axis=0))>=8
    edges[:,1:] |= x
    edges[:,:-1] |= x
    edges[1:,:] |= y
    edges[:-1,:] |= y
    check(roi.any() and not roi.all() and edges.any(),"Uninformative independent reference")
    return roi,edges


def score(image,endpoint,roi,edges):
    check(image.dtype==np.uint8 and image.shape==endpoint.shape,"Mismatched capture")
    diff = image.astype(np.int16)*3-endpoint
    blue = np.abs(diff[:,:,2])
    y = (diff[:,:,0]*0.2126+diff[:,:,1]*0.7152+diff[:,:,2]*0.0722)/3.
    return dict(blue=float(blue.mean()/3),lightRegionBlue=float(blue[roi].mean()/3),
                backgroundBlue=float(blue[~roi].mean()/3),meanLumaShift=float(y.mean()),
                lumaMae=float(np.abs(y).mean()),edgeLumaMae=float(np.abs(y[edges]).mean()))


def image(root,entry):
    target = root/entry["directory"]
    check(target.resolve(strict=True)==target and target.parent==root,"Foreign capture")
    path = target/"frame.ppm"
    check(sha(path)==entry["files"]["frame.ppm"],"Changed image")
    blob = path.read_bytes()
    check(blob.startswith(HEADER) and len(blob)==len(HEADER)+2560*1440*3,"Wrong fixed camera extent")
    return np.frombuffer(blob,dtype=np.uint8,offset=len(HEADER)).reshape(1440,2560,3)


def inventory(doc,backend,prefix=False):
    arms = PREFIX_ARMS if prefix else ARMS
    check(doc["schema"]=="RVX.G3.SplitBudget.v1" and doc["status"]=="measured" and doc["backend"]==backend and
          doc.get("prefix",False) is prefix and sorted(x["seed"] for x in doc["quality"])==sorted(SEEDS),
          "Missing full paired data")
    records = {(r["seed"],r["arm"],r["mode"]):r for r in doc["evidence"]}
    expected = {(s,a,m) for s in SEEDS for a in arms for m in PREFIX_MODES}
    check(records.keys()==expected and len(doc["evidence"])==len(expected) and
          len({r["directory"] for r in records.values()})==len(expected) and
          all(r["captureTick"]==120 and r["lights"]==2 for r in records.values()),
          "Repeated or missing capture")
    if prefix:
        for (seed,arm,mode),r in records.items():
            env = r["environment"]
            check(r["directory"]==f"{seed}-{arm}-{mode}" and "prefix.csv" in r["files"] and
                  env["RENDERVERSE_PREFIX_REUSE"]==str(int(arm=="prefix")) and
                  env["RENDERVERSE_SPLIT_BUDGET"]==str(int(arm in ("prefix","split"))) and
                  env["RENDERVERSE_ADAPTIVE"]==str(int(arm!="fixed")), "Wrong paired prefix capture")
    return records


def analyze(root,backend,prefix=False):
    path = root/"result.json"
    identity = sha(path)
    doc = json.loads(path.read_bytes())
    records = inventory(doc,backend,prefix)
    arms = PREFIX_ARMS if prefix else ARMS
    modes = PREFIX_MODES if prefix else MODES
    if prefix:
        for r in records.values():
            for name in ("present.csv","edge.csv","env-plan.csv","env-rays.csv","prefix.csv","report.json","command.json"):
                check(sha(root/r["directory"]/name)==r["files"][name],"Changed prefix input "+name)
    def get(seed,arm,mode):
        return image(root,records[(seed,arm,mode)])

    static = {s:get(s,"fixed","moved") for s in SEEDS}
    start = {s:get(s,"fixed","both") for s in SEEDS}
    rows = []
    for seed in SEEDS:
        endpoint = heldout_endpoints(static,seed)
        roi,edges = masks(heldout_endpoints(start,seed),endpoint,doc["thresholds"]["changedBlueThreshold8Bit"])
        observed = {arm:{mode:score(get(seed,arm,mode),endpoint,roi,edges) for mode in modes} for arm in arms}
        rows.append(dict(seed=seed,referenceSeeds=[s for s in SEEDS if s!=seed],changedPixels=int(roi.sum()),
                         edgePixels=int(edges.sum()),scores=observed))
    means = {arm:{mode:{key:sum(x["scores"][arm][mode][key] for x in rows)/len(rows)
                        for key in rows[0]["scores"][arm][mode]} for mode in modes} for arm in arms}
    check(sha(path)==identity,"Original report drift")
    result = dict(schema="RVX.G3.BudgetHoldout.v1",passed=True,backend=backend,source=identity,cases=rows,
                  means=means,originalDecision=doc["qualified"],driver=sha(Path(__file__)),
                  scope="Display-code error against the other three fixed 4-spp moved endpoints. The original qualification stands.")
    if prefix:
        def difference(scores):
            return {m:{k:v-scores["split"][m][k] for k,v in scores["prefix"][m].items()} for m in modes}
        for row in rows:
            row["prefixMinusSplit"] = difference(row["scores"])
        result.update(prefix=True,prefixMinusSplit=difference(means))
    return result


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--backend",required=True,choices=("dx12","vulkan"))
    parser.add_argument("--prefix",action="store_true")
    parser.add_argument("--source",help="Existing complete, independently tagged comparison")
    args=parser.parse_args()
    check(ROOT==Path.cwd().resolve() and HOME.resolve()==HOME and re.fullmatch("[a-z][a-z0-9-]{0,40}",args.tag),
          "Expected fresh local output")
    source=args.source or ("prefix-" if args.prefix else "separate-")+args.backend
    check(re.fullmatch("[a-z][a-z0-9-]{0,40}",source) and (HOME/source).resolve()==HOME/source and
          source!=args.tag, "Expected distinct local source and output tags")
    report=analyze(HOME/source,args.backend,args.prefix)
    report["sourceTag"]=source
    output=HOME/args.tag
    output.mkdir()
    write(output/"result.json",report)
    print({a:[round(row["blue"],5) for row in modes.values()] for a,modes in report["means"].items()})
