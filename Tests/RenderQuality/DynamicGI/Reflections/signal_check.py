"""Recheck full SSR reports and distinguish trace completion, visual signal and matched counters."""
import argparse
from collections import Counter
import json
from pathlib import Path
import re

import numpy as np

import compare as c


def validate_series(root,backend,final):
    path = root/"result.json"
    identity = c.sha(path)
    doc = json.loads(path.read_bytes())
    c.check(doc["backend"]==backend and doc["passed"] and
            doc["schema"]==("RVX.LayeredReflection.Controls.v1" if final else "RVX.G3.LayerSSR.v1") and
            c.sha(root/"inputs.json")==doc["inputs"],"Foreign or incomplete SSR report")
    manifest = json.loads((root/"inputs.json").read_bytes())
    c.check(manifest["backend"]==backend and manifest["sharedRoot"] and
            set(manifest["binaries"])=={"baseline"}, "Foreign or unshared staged program")
    c.verify(root,manifest)
    assets = dict(manifest["binaries"]["baseline"])
    executable = assets.pop("RenderVerseSamplesCooked.exe")
    c.check(assets and any(k.startswith("Shaders/") for k in assets) and
            any(k.startswith("Assets/") for k in assets), "Missing shader or scene bindings")
    expected = ([(2603,m,"ssr",False,n) for m,n in (("off",4),("red",4),("blue",4),("both",1),("jump",2))]
                + [(2603,"moved",a,False,4) for a in c.ARMS]) if final else [
                    (s,m,a,r,4) for i,s in enumerate(c.SEEDS) for m,a,r in c.schedule(i)]
    entries = doc["evidence"]
    c.check(len(entries)==len(expected)==len(set(r["directory"] for r in entries)) and
            Counter((r["seed"],r["mode"],r["arm"],r["repeat"],r["samples"]) for r in entries)==Counter(expected),
            "Incomplete control, duplicate result or missing repeat")
    moved = {}
    revisions = set()
    paired = {}
    for item in entries:
        seed,mode,arm,samples = (item[k] for k in ("seed","mode","arm","samples"))
        folder = root/item["directory"]
        host = root/"baseline"
        c.check(folder.resolve().parent==root and item["validated"] and
                set(item["files"])=={"command.json","frame.ppm","report.json","host.log"} and
                all(c.sha(folder/k)==v for k,v in item["files"].items()) and
                json.loads((folder/"command.json").read_bytes())==c.command(host,folder,backend,seed,mode,arm,samples),
                "Changed executable arguments or result files")
        real = json.loads((folder/"report.json").read_bytes())
        controls,result = c.inspect(real,host,backend,seed,mode,arm,samples)
        c.check(controls==doc["controls"] and all(item[k]==v for k,v in result.items()),
                "Counters, native validation, histories or frame identity drifted")
        if not item["repeat"]:
            paired.setdefault((seed,mode),{})[arm] = tuple(result[k] for k in c.COUNTERS)
        if mode=="moved" and seed==c.SEEDS[0]:
            moved[(arm,item["repeat"])] = c.image(folder/"frame.ppm")
            revisions.add(tuple(result["identity"][k] for k in
                                ("sceneRevision","surfaceGeneration","configurationRevision")))
    c.check(len(revisions)==1,"The moved endpoint changed scene, surface or configuration")
    matched = [a["ssr"]==a["control"] for a in paired.values() if len(a)==2]
    c.check(len(matched)==(1 if final else 20),"Missing paired counters")
    c.check(c.sha(path)==identity,"Original comparison changed")
    return identity,moved,sum(matched),dict(executable=executable,assets=assets,
                                          controls=doc["controls"],revision=revisions.pop())


def verify_rebuild(first,second):
    c.check(first["executable"]!=second["executable"],"Same executable cannot prove a rebuild")
    for key in ("assets","controls","revision"):
        c.check(first[key]==second[key],"Mismatched cross-build "+key)


def metric(a,b):
    diff = a.astype(np.float64)-b
    return dict(pixels=int(np.any(diff!=0,axis=1).sum()),
                blue=float(np.abs(diff[:,2]).mean()),
                luma=float(np.abs(diff[:,0]*.2126+diff[:,1]*.7152+diff[:,2]*.0722).mean()))


def analyze(backend):
    study,a,matches,first = validate_series(c.HOME/("layer-ssr-"+backend),backend,False)
    final,b,last,second = validate_series(c.HOME/("ssr-final-"+backend),backend,True)
    verify_rebuild(first,second)
    repeat = {k:metric(a[k,False],a[k,True]) for k in c.ARMS}
    stable = {k:metric(a[k,False],b[k,False]) for k in c.ARMS}
    signal = metric(a["control",False],a["ssr",False])
    check = metric(b["control",False],b["ssr",False])
    separates = all(min(signal[k],check[k])>max(r[k] for r in [*repeat.values(),*stable.values()])
                    for k in ("blue","luma"))
    return dict(study=study,final=final,seriesCountersExact=matches,finalCountersExact=bool(last),
                executables=[first["executable"],second["executable"]],revision=first["revision"],
                matchedAssetFiles=len(first["assets"]),
                visualSignal=signal,finalSignal=check,repeats=repeat,sameArmAcrossBuilds=stable,
                aboveRepeat=separates,matchedDisplayContrast=bool(separates and matches==20 and last))


def main(tag):
    c.check(c.ROOT==Path.cwd().resolve() and c.HOME.resolve()==c.HOME and
            re.fullmatch("[a-z][a-z0-9-]{0,32}",tag),"Expected fresh local directory")
    root = c.HOME/tag
    root.mkdir()
    evidence = {api:analyze(api) for api in ("dx12","vulkan")}
    c.write(root/"result.json",dict(schema="RVX.LayerSSR.Signal.v1",studies=evidence,
            driver=c.sha(Path(__file__)),inspector=c.sha(Path(c.__file__)),
            scope="Display-code signal at one moved endpoint versus within-arm repeats and rebuild drift. No hit-rate or physical reference."))
    for api,result in evidence.items():
        print(api,"signal",result["aboveRepeat"],"full counter pairs",result["seriesCountersExact"],
              "matched contrast",result["matchedDisplayContrast"])


if __name__=="__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    main(parser.parse_args().tag)
