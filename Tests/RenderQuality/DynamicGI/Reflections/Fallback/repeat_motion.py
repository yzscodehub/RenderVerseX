"""Compare original and reversed replays of the same mounted 360-tick room."""
import argparse
from itertools import combinations
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[5] / "Scripts"))
from render_evidence import load_index

import re

from motion import HOME, ROOT, check, exact, finish, inventory, lab, np, pixels, read, sha, spatial_delta, write


def main(tag,backend,source):
    check(Path.cwd()==ROOT and HOME.resolve(strict=True)==HOME and source=="retrace-motion-"+backend and
          re.fullmatch("[a-z][a-z0-9-]{0,30}",tag) and tag!=source,"Only a local checked endpoint is allowed")
    old,root=HOME/source,HOME/tag
    app=old/"app"
    ledger = load_index(ROOT)
    receipt=next(e for e in ledger["evidence"] if e["verificationId"]==source)
    check(receipt["result"]=="passed" and ROOT/receipt["artifact"]==old/"result.json" and
          receipt["artifactSha256"]==sha(old/"result.json"),"Unbound original trial")
    base=read(old/"result.json")
    pins=dict(base["pins"])
    pins.update({str(old/"result.json"):receipt["artifactSha256"],str(Path(__file__).resolve()):sha(Path(__file__))})
    check(base["status"]=="measured" and base["backend"]==backend and app.resolve(strict=True)==app and
          inventory(app)==base["files"] and all(sha(Path(k))==v for k,v in pins.items()),"Changed baseline")
    view=base["views"]["360"]
    check(view["order"]==["trace","copy"] and set(view["controls"])==set(view["order"]),"Missing original pair")
    root.mkdir()
    series,masks,frames={},{},{}
    report=dict(schema="RVX.Room.RepeatedEndpoint.v1",backend=backend,source=source,pins=pins,status="invalid",
                runs=series,comparisons={},tick=360)
    try:
        prev=view["controls"]["trace"]
        for n,order in enumerate((view["order"],["copy","trace"],["trace","copy"])):
            parent=old if not n else root/("trial-"+str(n))
            if n:
                parent.mkdir()
            for arm in order:
                key=arm+str(n)
                if n:
                    capture=finish.launch(parent,app,backend,360,True,True,True,production=True,
                                          retrace=arm,label="-tour-"+arm)
                    capture.pop("scores")
                else:
                    capture=view["controls"][arm]["capture"]
                directory=parent/capture["name"]
                check(inventory(directory)==capture["files"],"Changed original capture")
                dispatch,mask=exact(directory,arm,capture["frame"],360)
                check(dispatch["identity"]==prev["dispatch"]["identity"] and
                      all(capture[k]==prev["capture"][k] for k in ("rays","hits","controls")) and
                      read(directory/"command.json")["args"][0]==str(app/lab.EXE),
                      "Mixed camera, primary GI, or stage path")
                if not n:
                    check(dispatch==view["controls"][arm]["dispatch"],"Original readback changed")
                masks[key],frames[key]=mask,pixels(directory/"frame.ppm")
                series[key]=dict(folder=directory.relative_to(ROOT).as_posix(),capture=capture,dispatch=dispatch)
        reference=masks["trace0"]
        for key,mask in masks.items():
            check(np.array_equal(reference>0,mask>0),"Selection changed across repetitions")
            check(not key.startswith("trace") or np.array_equal(reference,mask),"Actual interventions changed")
        for l,r in combinations(series,2):
            metrics=spatial_delta(frames[l],frames[r],reference)
            metrics["sameMode"]=l[:-1]==r[:-1]
            report["comparisons"][l+"-"+r]=metrics
            print(l,r,metrics["changedOverOne"],metrics["fartherThanThree"],metrics["maxFar"],flush=True)
        check(inventory(app)==base["files"] and all(sha(Path(k))==v for k,v in pins.items()) and
              all(inventory(ROOT/r["folder"])==r["capture"]["files"] for r in series.values()),"Replay evidence drift")
        report["status"]="measured"
    except Exception as exc:
        report["failure"]=f"{type(exc).__name__}: {exc}"
        raise
    finally:
        write(root/"result.json",report)


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--source",required=True)
    parser.add_argument("--backend",choices=("dx12","vulkan"),required=True)
    main(**vars(parser.parse_args()))
