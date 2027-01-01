"""Compare the two forced-Graphics arms, preserving both original controls."""
import argparse
import json
from pathlib import Path
import re

import gorge_graphics_control as queue
import gorge_inputs as inputs
import gorge_sampling as audit
import scene_transport as scene
from matrix import checked_bytes, digest, expect, parse, require
from scene_outliers import HOME


def read(feature, prefix, arm):
    key=f"{prefix}-graphics-{arm}-vulkan"
    root=HOME/key
    path=root/"receipt.json"
    task,=[v for v in feature["verification"] if v["id"]==key]
    proof,=[e for e in feature["evidence"] if e["verificationId"]==key]
    expect(task,required=True,expectedArtifact=path.relative_to(scene.ROOT).as_posix())
    expect(proof,command=task["command"],artifact=task["expectedArtifact"])
    payload=checked_bytes(path,proof["artifactSha256"])
    doc=parse(payload)
    # A changed result vs regular compute is retained as a failed experiment.
    expect(doc,schema="RVX.GorgeGraphicsControl.v1",runId=key,prefix=prefix,backend="vulkan",arm=arm,
           evidenceComplete=True,errors=[],workMatched=True,sameFramePassed=True,queueChanged=True)
    expect(proof,exitCode=0 if doc["passed"] else 1,result="passed" if doc["passed"] else "failed")
    require(set(doc["sha256"])==queue.FILES,"Unexpected evidence set")
    files={name:checked_bytes(root/name,sha) for name,sha in doc["sha256"].items()}
    rows=doc["graphics"]["frames"]
    require([r["tick"] for r in rows]==list(audit.TICKS),"Missing presentation")
    checks=queue.proof(files[queue.LOG],arm,rows,doc["product"]["fixedTime"]["deterministicSeed"],True)
    require(checks==doc["graphicsProof"],"Inconsistent replay or queue")
    return dict(controlSha256=digest(payload),controlMatchedRegular=doc["passed"],
                confirmedQueues=checks["queues"]),doc


def compare(prefix,report):
    require(re.fullmatch("[A-Za-z0-9-]+",prefix),"Invalid run label")
    ledger=parse(checked_bytes(scene.ROOT/"feature_list.json"))
    feature,=[f for f in ledger["features"] if f["id"]=="gfx-24"]
    controls={}
    for arm in ("shared","both"):
        report["sources"][arm],controls[arm]=read(feature,prefix,arm)
    a,b=controls["shared"],controls["both"]
    require(a["product"]==b["product"],"Changed camera or native assets")
    left,right=a["graphics"],b["graphics"]
    drift=audit.matched_inputs(left,right)
    frames=report["frames"]
    for x,y,i,j in zip(left["frames"],right["frames"],a["graphicsProof"]["frames"],
                       b["graphicsProof"]["frames"],strict=True):
        def pixels(state,row):
            return scene.image_bytes(HOME/state["run"]/row["image"],row["imageSha256"]).reshape(1440,2560,3)
        display=inputs.display_delta(pixels(left,x),pixels(right,y))
        row=inputs.compare_frame(x,y,"window",display,drift)
        constants=[s["slots"][0]["constants"] for s in (i,j)]
        row.update(classifierConstants=constants,passed=row["passed"] and constants[0]==constants[1])
        frames.append(row)
    report.update(evidenceComplete=True,passed=not drift and len(frames)==3 and all(f["passed"] for f in frames))


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix",required=True)
    parser.add_argument("--output",type=Path,required=True)
    args=parser.parse_args()
    report=dict(schema="RVX.GorgeQueuePair.v1",prefix=args.prefix,passed=False,evidenceComplete=False,
                frames=[],sources={},errors=[],performanceQualification=False,
                scope="Only compares same-density forced Graphics launches. No waiver of earlier failures.")
    with args.output.open("x",encoding="utf8") as out:
        try:
            compare(args.prefix,report)
        except Exception as exc:
            report["errors"].append(f"{type(exc).__name__}: {exc}")
        json.dump(report,out,indent=2,allow_nan=False)
        out.write("\n")
    print(report["errors"],[(r["tick"],r["firstDifference"],r["display"]["differentPixels"])
                             for r in report["frames"]])
    raise SystemExit(0 if report["passed"] else 1)
