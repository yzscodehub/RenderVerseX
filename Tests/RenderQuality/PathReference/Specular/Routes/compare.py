"""Report all observed 360-frame ablations, including unstable controls."""
import argparse
from pathlib import Path
import numpy as np

import probe
from probe import capture, evidence, HOME, digest, require, verify

SCHEMA="RVX.Specular.RouteMatrix.v1"
LABELS={
    "legacy":("spec-route-base","spec-sequence-base","spec-routes-delta-base"),
    "integer":("spec-route-integer","spec-sequence-integer",None),
    "precise":("spec-route-precise","spec-sequence-precise",None),
    "combined":("spec-route-combined","spec-sequence-combined","spec-routes-delta-combined"),
    "grid":("spec-grid-mixed","spec-grid-timeline","spec-grid-read"),
    "minimal":("spec-minimal-stress","spec-minimal-timeline","spec-minimal-read"),
}


def summary(pins,labels):
    probe_doc,series=[evidence.bind(k,pins) for k in labels[:2]]
    require(probe_doc["schema"]==probe.SCHEMA and series["schema"]=="RVX.Specular.Sequence.v1" and
            probe_doc["variant"]==series["variant"] and probe_doc["package"]==series["package"] and
            probe_doc["programs"]==series["programs"] and len(series["runs"])==3 and
            len(probe_doc["runs"]) in (4,6),"Different programs or trial counts")
    out=dict(paired=labels[0],timelines=labels[1],variant=series["variant"],programs=series["programs"],
             shots=len(probe_doc["runs"]),weightChanges=max(r["delta"]["weight"]["changed"] for r in probe_doc["runs"]),
             phases={})
    for r in series["runs"]:
        rows=r["rows"]
        require(len(rows)==360 and [v["tick"] for v in rows]==list(range(1,361)),"Missing continuous frame")
        q=np.array([v["one"] for v in rows]).reshape(45,8)
        diff=np.abs(np.diff(q,axis=0))
        key=str(r["samples"])
        out["phases"][key]=dict(range=int(np.ptp(q,axis=0).max()),step=int(diff.max()),
            exceptions=int((diff>230).sum()),ticks=(np.flatnonzero(diff>230)+9).tolist())
    out["repeatable"]=series["repeatable"] and probe_doc["repeatable"]
    if labels[2]:
        detail=evidence.bind(labels[2],pins)
        data=evidence.bind(detail["series"],pins)
        require(detail["schema"]=="RVX.Specular.SSRStages.v1" and data["programs"]==series["programs"] and
                data["variant"]==series["variant"],"Wrong captured subresources")
        worst=max((r["delta"] for r in detail["rows"]),key=lambda r:(r["hitTransitions"],r["route"]["changed"]))
        out["attachments"]=dict(source=labels[2],first=worst["firstChange"],transitions=worst["hitTransitions"],
            confidence=worst["confidence"]["changed"],route=worst["route"]["changed"],
            **{k:worst[k]["changed"] for k in ("constants","depth","guide","hiz0","hiz1","hiz2","hiz3","hiz4","hiz5","alpha")})
        out["repeatable"]=out["repeatable"] and data["repeatable"]
    return out


def run(tag):
    root=capture.destination(tag)
    root.mkdir()
    pins={p:digest(p) for p in (Path(__file__).resolve(),Path(probe.__file__),Path(evidence.__file__))}
    result=dict(schema=SCHEMA,passed=False,study={})
    try:
        for name,tags in LABELS.items():
            item=summary(pins,tags)
            result["study"][name]=item
            print(name,item["repeatable"],item["phases"]["8"]["range"],item["weightChanges"],
                  item.get("attachments",{}).get("transitions"))
        verify(pins)
        result.update(passed=True,pins={str(k):v for k,v in pins.items()})
    finally:
        capture.write_json(root/"result.json",result)


if __name__=="__main__":
    cli=argparse.ArgumentParser(description=__doc__)
    cli.add_argument("tag")
    run(**vars(cli.parse_args()))
