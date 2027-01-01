"""Revalidate the last measured binary16 outputs after tightening the zero spacing."""
import argparse
from pathlib import Path
import numpy as np

import capture
import evidence
import readback
from capture import HOME,ROOT,require,digest,verify


def controls():
    # Every nonnegative finite half except the maximum has a finite successor.
    positive=np.arange(0,0x7bff,dtype=np.uint16)
    half=positive.view("<f2")
    interval=(positive+np.uint16(1)).view("<f2").astype("f8")-half.astype("f8")
    require(np.array_equal(readback.half_spacing(half),interval) and
            np.array_equal(readback.half_spacing(-half.astype("f8")),interval) and
            float(readback.half_spacing(-0.0))==2.**-24, "Incorrect binary16 tolerance")
    return len(half)


def main(tag):
    root=capture.destination(tag)
    pins={p:digest(p) for p in (Path(__file__).resolve(),Path(evidence.__file__),Path(readback.__file__))}
    labels=[]
    for t in ("dx","vk"):
        labels.extend(f"spec-fixed-{kind}-{t}" for kind in ("raw","smooth","fast","late-raw","late-fast"))
        for suite in ("steady","timeline","second"):
            for arm in (("base","on") if suite=="steady" else ("base","on","warm")):
                name=f"spec-pair-{suite}-{arm}-{t}"
                labels.append("spec-pair-steady-retry-dx" if name=="spec-pair-steady-on-dx" else name)
        labels.append("spec-glass-pilot-"+t)
    out=dict(schema="RVX.Specular.Spacing.v1",passed=False,controls=controls(),samples=0,groups={})
    root.mkdir()
    try:
        for label in labels:
            doc=evidence.bind(label,pins)
            # These are intentionally frozen older validation inputs. No
            # claim is made that the earlier scripts are the current tools.
            group = out["groups"][label] = dict(validator=doc["pins"][str(Path(readback.__file__))],count=0)
            for row in doc["runs"]:
                folder=evidence.frame(HOME/label,row,pins)
                actual=readback.validate(folder,row["frame"],doc["mode"],doc["samples"],doc["adaptive"])
                require(actual==row["signal"],"Different result from "+str(folder))
                out["samples"]+=int(actual["records"])
                group["count"]+=1
        verify(pins)
        out.update(passed=True,pins={str(p):h for p,h in pins.items()})
        print(len(labels),sum(s["count"] for s in out["groups"].values()),out["samples"])
    finally:
        capture.write_json(root/"result.json",out)


if __name__=="__main__":
    cli=argparse.ArgumentParser(description=__doc__)
    cli.add_argument("tag")
    main(**vars(cli.parse_args()))
