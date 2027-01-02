"""Keep repeat-run drift separate from the debit of the finite-light support test."""
import argparse
import json
from pathlib import Path
import re
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0,str(HERE.parent))
import compare_support as support
from compare_support import check, edge, read, sha, write
from package_support import HOME, ROOT


def rows(root, trial):
    folder = root/trial["directory"]
    def load(name,columns):
        path = folder/name
        check(sha(path)==trial["files"][name],"Changed ledger "+name)
        with path.open(encoding="ascii",newline="") as data:
            return edge.decode(data,columns)

    presents = load("present.csv",edge.PRESENT)
    selected = presents[-240:]
    check(len(selected)==240 and [x["tick"] for x in selected]==list(range(240)) and
          selected[-1]["frame"]==trial["endpoint"]["frame"],"Missing fixed timeline")
    ledger = support.bind(trial["arm"],"timing",presents,load("env-plan.csv",support.split.PLAN),
                          load("edge.csv",edge.COLUMNS),load("env-rays.csv",support.split.RAYS),
                          load("prefix.csv",support.split.PREFIX),load("support.csv",support.SUPPORT),selected)
    # JSON object keys in persisted per-budget histograms are strings.
    measured = json.loads(json.dumps(support.summarize(ledger[60:]),allow_nan=False))
    check(measured==trial["measuredWork"],"Measured work differs from original report")
    return ledger[60:]


def compare(a,b,active):
    keys = ("rays","hits","terminated","visible","receivers","directions","directionsEnv","skipped")
    selected = [(x,y) for x,y in zip(a,b,strict=True) if bool(x["pointOnlyDirections"])==active]
    check(len(selected)==(103 if active else 77) and
          all(x["tick"]==y["tick"] and x["phase"]==y["phase"] and
              x["pointOnlyDirections"]==y["pointOnlyDirections"] for x,y in selected),
          "Changed workload, phase or sampling schedule")
    return dict(frames=len(selected),
                different=[x["tick"] for x,y in selected if any(x[k]!=y[k] for k in keys)],
                metrics={k:support.split.drift([(x[k],y[k])for x,y in selected]) for k in keys})


def analyze(tag,backend):
    root = HOME/tag
    path = root/"result.json"
    fingerprint = sha(path)
    report = read(path)
    check(report["schema"]=="RVX.G3.RaySupport.v1" and report["status"]=="measured" and
          report["backend"]==backend and [t["arm"]for t in report["timing"]]==["control","cull","cull","control"],
          "Need a complete ABBA study")
    runs = [rows(root,t) for t in report["timing"]]
    def phases(i,j):
        return dict(inactive=compare(runs[i],runs[j],False),active=compare(runs[i],runs[j],True))
    pairs = []
    for pair,(i,j) in zip(report["pairs"],((0,1),(3,2)),strict=True):
        mismatches = pair["transport"]["debitMismatchTicks"]
        fields = phases(i,j)
        phases_by_tick = {r["tick"]:bool(r["pointOnlyDirections"]) for r in runs[i]}
        check(set(mismatches)<=phases_by_tick.keys(),"Missing mismatching tick")
        pairs.append(dict(inactive=fields["inactive"],activeDebitMismatches=sum(phases_by_tick[t] for t in mismatches),
                          inactiveDebitMismatches=sum(not phases_by_tick[t] for t in mismatches)))
    check(sha(path)==fingerprint,"Source study changed")
    return dict(study=tag,identity=fingerprint,firstSequence=[s[0]["frame"] for s in runs],
                originalDecision=report["qualified"],control=phases(0,3),cull=phases(1,2),pairs=pairs)


def main(tag):
    check(ROOT==Path.cwd().resolve() and HOME.resolve()==HOME and re.fullmatch("[a-z][a-z0-9-]{0,36}",tag),
          "Use a fresh local run directory")
    root = HOME/tag
    root.mkdir()
    reports = {api:analyze(source,api) for api,source in
               (("dx12","support-fresh-dx12"),("vulkan","support-vulkan"))}
    write(root/"result.json",dict(schema="RVX.LightSupport.Repeats.v1",studies=reports,driver=sha(Path(__file__)),
                                 scope="Repeated logical ticks. No qualification override or cause inferred."))
    for api,report in reports.items():
        print(api,{arm:{k:len(v["different"]) for k,v in report[arm].items()} for arm in ("control","cull")})


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    main(parser.parse_args().tag)
