"""Bind result identities, actual displayed frames and recorded observations."""
from functools import lru_cache
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[4] / "Scripts"))
from render_evidence import load_index

import re

import numpy as np
from PIL import Image

import capture
from capture import HERE, ROOT, HOME, read, require, digest, verify, readback


@lru_cache(maxsize=1)
def receipts():
    try:
        feature = load_index(ROOT)
    except ValueError as error:
        raise RuntimeError("Invalid specular measurement evidence") from error
    return {(v["artifact"],v["artifactSha256"]) for v in feature["evidence"]
            if v.get("artifact") and v["result"]=="passed" and v["exitCode"]==0}


def bind(label, pins):
    require(re.fullmatch("[a-z][a-z0-9-]{0,36}",label),"Expected local label")
    path = HOME/label/"result.json"
    require(path.resolve(strict=True)==path, "Redirected measurement")
    h = digest(path)
    require((path.relative_to(ROOT).as_posix(),h) in receipts(),"Measurement lacks passed evidence: "+label)
    doc = read(path)
    require(doc["passed"] is True,"Unqualified observation")
    pins[path]=h
    return doc


def frame(root, row, pins):
    folder = root/row["name"]
    require(folder.parent==root and folder.resolve(strict=True)==folder and
            set(row["files"])=={p.name for p in folder.iterdir() if p.is_file()} and
            {"host.log","sample.json","camera.bin","retrace.bin","command.json","frame.ppm"}<=row["files"].keys(),
            "Expected one complete observation")
    for name,h in row["files"].items():
        path=folder/name
        require(path.resolve(strict=True)==path and digest(path)==h,"Changed observation "+str(path))
        pins[path]=h
    return folder


def rgb(folder):
    with Image.open(folder/"frame.ppm") as im:
        require(im.size==(2560,1440) and im.mode=="RGB", "Wrong film")
        return np.asarray(im)


def track(folder, row):
    records = list(capture.parent.CAMERA.iter_unpack((folder/"camera.bin").read_bytes()))
    end, = [i+1 for i,r in enumerate(records) if r[0]==row["frame"]]
    n=row["tick"]
    require(n<=end, "Missing deterministic epoch")
    sequence=records[end-n:end]
    for t,r in enumerate(sequence):
        require(r[:2]==(row["frame"]-n+t+1,t) and r[37:]==
                (1000,2560,1440,4,(t^(row["seed"]*0x9e3779b9))&0xffffffff) and np.isfinite(r[2:38]).all(),
                "Camera discontinuity, seed or sample drift")
    require(tuple(row["controls"]["camera"]["vp"])==sequence[-1][2:18] and
            tuple(row["controls"]["camera"]["eye"])==sequence[-1][34:37],"Wrong sensor endpoint")
    return [r[1:] for r in sequence]


def group(label, pins, current=False):
    root=HOME/label
    doc=bind(label,pins)
    require(doc["schema"]==capture.SCHEMA and doc["suite"] in capture.SUITES,"Wrong signal experiment")
    if current:
        # Archive comparisons intentionally keep older code isolated. Only
        # a claim for the live implementation requires all build inputs here.
        verify(doc["pins"])
    seeds=capture.SEEDS if doc["suite"] in capture.PAIRED else capture.SEEDS[:1]
    expected={(p,t,s) for p,t in capture.SUITES[doc["suite"]] for s in seeds}
    rows={}
    for row in doc["runs"]:
        key=row["pose"],row["tick"],row["seed"]
        require(key in expected and key not in rows and row["name"]=="{}-{}-{}".format(*key),"Wrong frame label")
        folder=frame(root,row,pins)
        signal=readback.validate(folder,row["frame"],doc["mode"],doc["samples"],doc["adaptive"])
        require(signal==row["signal"] and signal["sampled"]["route32"]==0,"Unmatched sensor data")
        diag=read(folder/"sample.json")
        d=diag["renderDiagnostics"]
        require(diag["pass"] and diag["presentedFrameSequence"]==row["frame"] and
                diag["visualContractReceipt"]["captureCarryingFrameSequence"]==row["frame"] and
                diag["backend"]==doc["backend"] and d["nativeValidationReadComplete"] and not any(
                d["nativeValidation"+n+"Count"] for n in ("Error","Warning","Corruption")),
                "Unpresented or dirty frame")
        rows[key]=(row,folder)
    require(set(rows)==expected,"Missing observation")
    return doc,rows
