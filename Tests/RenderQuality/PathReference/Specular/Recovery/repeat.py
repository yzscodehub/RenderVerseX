"""Within-policy reproducibility and between-policy differences at ordinary steady state."""
import argparse
import itertools
from pathlib import Path
import numpy as np
import compare_recovery as metrics
from compare_recovery import capture,evidence,require,digest,HOME


def main(tag,api):
    root=capture.destination(tag)
    pins={p:digest(p) for p in (Path(__file__).resolve(),Path(metrics.__file__),Path(evidence.__file__))}
    entries={}
    names = {group+"-"+key: "spec-"+group+"-steady-"+key+"-"+api
             for group in ("bound","repeat") for key in ("on","base")}
    trials = {s:metrics.observations(label,pins,"steady",s.endswith("-on"),2603) for s,label in names.items()}
    require(all(all(trial[k]==trials["bound-on"][0][k] for k in ("backend","build","stage","package","commit","pins"))
                for trial,_ in trials.values()),"Unmatched repeated measurement")
    for pose in ("fixed","move"):
        pairs=entries[pose]={}
        for a,b in itertools.combinations(names,2):
            lhs,rhs=(trials[k][1][pose,120] for k in (a,b))
            result=metrics.compare([lhs,rhs])
            require(not result["passes"] and not result["changed"] and result["age"]==17,
                    "Recovery should be inactive")
            pairs[a+"/"+b] = dict(samePolicy=a.split("-")[1]==b.split("-")[1],**result)
            print(pose,a,b,result["delta"]["input"]["changed"],result["finalDelta"]["mean"])
    capture.verify(pins)
    root.mkdir()
    capture.write_json(root/"result.json",dict(schema="RVX.Irradiance.OrdinaryReplay.v1",passed=True,labels=names,
                        entries=entries,pins={str(p):h for p,h in pins.items()}))


if __name__=="__main__":
    cli=argparse.ArgumentParser(description=__doc__)
    cli.add_argument("tag")
    cli.add_argument("--api",choices=("dx","vk"),required=True)
    main(**vars(cli.parse_args()))
