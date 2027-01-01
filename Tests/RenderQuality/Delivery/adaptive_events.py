"""Check old-geometry exclusion on actual v5 lighting and mesh revision windows."""
import argparse
import json
from pathlib import Path
import re

import adaptive_map
import gorge_first_hit as first
from matrix import checked_bytes, parse, require
from radiance_events import EVENTS, event_inputs
import scene_transport as scene


def evaluate(rows, event):
    def stats(row):
        return row["sceneGI"]["sampling"]["adaptive"]

    positions = [i for i, r in enumerate(rows) if r["tick"] == event]
    require(len(positions) == 1 and positions[0] > 0, "Missing or duplicate transition")
    i = positions[0]
    before, change = rows[i-1:i+1]
    old, new = stats(before), stats(change)
    frame = change["frameSequence"]
    require(before["tick"]+1 == event and before["frameSequence"]+1 == frame, "Not a consecutive transition")
    lights = before["sceneGI"]["lightContentKey"] != change["sceneGI"]["lightContentKey"]
    counts = change["sceneGI"]["sampling"]["gather"]
    checks = dict(sceneChanged=change["sourceSceneRevision"] > before["sourceSceneRevision"],
                  lightingChangedAsExpected=lights == (event in (390,540)),
                  previousWasActive=bool(old["sourceFrame"] and old["sharedQuads"]),
                  rejectedOldGuide=not any(new[k] for k in ("sourceFrame","plannedQuads","testedQuads","sharedQuads")),
                  actualIndependentFallback=counts["fallbackReceivers"] == new["physicalFallback"] > 0,
                  sampledNoOldIrradiance=not change["diffuseGI"]["historySampled"],
                  didNotRevive=all(not stats(r)["sourceFrame"] or stats(r)["sourceFrame"] >= frame
                                   for r in rows[i+1:]))
    if event == 360:
        checks["freshTables"] = not change["sceneGI"]["tablesReused"]
    valid = [r["tick"] for r in rows[i+1:] if stats(r)["sourceFrame"] == r["frameSequence"]-1
             and stats(r)["sharedQuads"] and r["diffuseGI"]["historySampled"]]
    if rows[i+1:]:
        checks["recovered"] = bool(valid)
    return dict(event=event, checks=checks, passed=all(checks.values()), recoveredAt=valid[0] if valid else None,
                recoveryFrames=len(rows)-1-i)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", required=True)
    parser.add_argument("--backend", choices=scene.APIS, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    report = dict(schema="RVX.AdaptiveEvents.v1", prefix=args.prefix, backend=args.backend, passed=False,
                  evidenceComplete=False, observations={}, errors=[], performanceQualification=False,
                  visualApproval=False, scope="Plan bits, previous geometry exclusion and physical direction counts. "
                  "Only Northline samples post-event recovery. These runs do not certify display quality.")
    with args.output.open("x", encoding="utf8") as out:
        try:
            require(re.fullmatch("[A-Za-z0-9][A-Za-z0-9-]*",args.prefix), "Invalid experiment name")
            ledger = parse(checked_bytes(scene.ROOT / "feature_list.json"))
            product = first.product(args.prefix,args.backend,ledger)
            report["archiveSha256"] = product["archiveSha256"]
            for key, (_,end,tick,count) in EVENTS.items():
                try:
                    obs,raw,seed = event_inputs(args.prefix,key,args.backend,ledger,product,"adaptive")
                    rows = obs["frames"]
                    require(len(rows)==count and rows[-1]["tick"]==end,"Unexpected observation range")
                    adaptive_map.bind(raw,rows,"reuse",seed)
                    obs.update(evaluate(rows,tick))
                    report["observations"][key] = obs
                    print(key,obs["checks"],obs["recoveredAt"])
                except first.BAD_EVIDENCE as exc:
                    report["errors"].append(f"{key}: {type(exc).__name__}: {exc}")
            require(first.product(args.prefix,args.backend,ledger)==product, "Archive changed")
            report["evidenceComplete"] = len(report["observations"]) == len(EVENTS) and not report["errors"]
            report["passed"] = report["evidenceComplete"] and all(m["passed"] for m in report["observations"].values())
        except first.BAD_EVIDENCE as exc:
            report["errors"].append(f"{type(exc).__name__}: {exc}")
        json.dump(report,out,indent=2,allow_nan=False)
        out.write("\n")
    if not report["passed"]:
        print(report["errors"])
        raise SystemExit(1)


if __name__ == "__main__":
    main()
