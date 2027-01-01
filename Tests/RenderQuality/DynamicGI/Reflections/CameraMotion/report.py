"""Build a standalone comparison from the measured camera experiments. No external requests."""
import argparse
import base64
import hashlib
import io
import json
import re
from pathlib import Path

import numpy as np
from PIL import Image

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[4]
HOME = ROOT/"build/G3"
OUTPUT = ROOT/"ArchitectureReview/MovingRoom.html"
CASES = {"dx12": "matrix-dx12", "vulkan": "matrix-fresh-vulkan"}
# x, y, width, height in the original 2K frame
DETAIL = (1832, 852, 640, 360)
COLOURS = np.array([[16, 32, 36], [197, 104, 57], [78, 83, 82], [59, 96, 94],
                    [41, 120, 119], [37, 144, 138], [43, 163, 150], [75, 185, 160], [134, 218, 182]], "u1")


def require(result, message):
    if not result:
        raise ValueError(message)


def sha(path):
    with path.open("rb") as handle:
        return hashlib.file_digest(handle, "sha256").hexdigest()


def webp(image, lossless=False):
    content = io.BytesIO()
    image.save(content, format="WEBP", quality=94, lossless=lossless, method=5)
    return "data:image/webp;base64,"+base64.b64encode(content.getvalue()).decode("ascii")


def frames(directory, shot):
    folder = directory/shot["directory"]
    check = ("frame.ppm", "age.bin", "age.json", "sample.json", "command.json", "host.log")
    require(folder.parent == directory and folder.resolve(strict=True) == folder and
            all(sha(folder/name) == shot["files"][name] for name in check), "Unbound optical control")
    stamp = json.loads((folder/"age.json").read_bytes())
    require(stamp == shot["age"]["stamp"] and stamp["sha256"] == shot["files"]["age.bin"] and
            stamp["frame"] == shot["frame"] and stamp["tick"]+1 == shot["tick"] and
            stamp["completed"] and stamp["historyCommitted"] and stamp["mode"] == "CameraMotion",
            "Unqualified history observation")
    r = np.fromfile(folder/"age.bin", "<f2").reshape(1440,2560,2).astype("f4")
    valid = r[:,:,1] >= .999
    ages = r[:,:,0]
    require(np.isfinite(r).all() and ages.min() >= 1. and ages.max() <= 8., "Invalid time weights")
    palette = np.where(valid, np.rint(ages), 0).astype("u1")
    diagnostic = Image.fromarray(COLOURS[palette]).resize((1280,720), Image.Resampling.NEAREST)
    x, y, w, h = DETAIL
    with Image.open(folder/"frame.ppm") as frame:
        require(frame.size == (2560,1440) and frame.mode == "RGB", "Unexpected frame format")
        detail = webp(frame.crop((x,y,x+w,y+h)), True)
        full = webp(frame.resize((1280,720), Image.Resampling.LANCZOS))
    return dict(full=full, detail=detail, age=webp(diagnostic, True),
                reused=int(np.sum(valid & (ages > 1.))), mean=float(ages[valid].mean(dtype=np.float64)),
                histogram=np.bincount(palette[valid], minlength=9)[1:].tolist()), valid


def load(api, directory):
    path = directory/"result.json"
    doc = json.loads(path.read_bytes())
    require(doc["backend"] == api and doc["schema"] == "RVX.Room.Projection.v1" and
            doc["status"] == "measured" and len(doc["captures"]) == 24 and
            len(doc["poses"]) == 2 and doc["host"] == "matrix-guest", "Incomplete native pairs")
    data = {}
    for pose in doc["poses"]:
        tick = pose["tick"]
        require(tick in (120,360) and str(tick) not in data and pose["opticalControl"] and
                pose["maxRelativeWorkDifference"] <= .001, "Missing identical work or display control")
        rows = pose["camera"]["scores"]
        require({r["seed"] for r in rows} == {2603,2609,2617,2621} and len(rows) == 4, "Wrong seeds")
        selected = [r for r in doc["captures"] if r["seed"] == 2603 and r["arm"] == "move" and r["tick"] == tick]
        require(len(selected) == 2 and selected[0]["controls"] == selected[1]["controls"],
                "Camera or exposure changed")
        display = []
        support = None
        for policy, key in (("ordinary","control"), ("wide","trial")):
            record, = [s for s in selected if s["policy"] == policy]
            panel, mask = frames(directory,record)
            if support is None:
                support = mask
            require(np.array_equal(support, mask) and panel["reused"] == pose["history"][policy+"Reused"] and
                    int(mask.sum()) == pose["history"]["fullyCovered"], "Different receiver sample support")
            panel.update({field:float(np.mean([r[key][field] for r in rows]))
                          for field in ("mae","bias","p95","flatMae","edgeMae","edgeRatio")})
            panel["depth"] = pose["history"]["arithmetic"]["5"][policy]["centerRelative"]
            display.append(panel)
        data[str(tick)] = dict(pair=display, total=int(support.sum()), qualified=pose["qualified"],
                               rejected=sorted({x for r in rows for x in r["rejected"]}))
    return dict(views=data, tag=directory.name, sha256=sha(path))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--vulkan", default=CASES["vulkan"])
    options = parser.parse_args()
    require(ROOT == Path.cwd() and HOME.resolve() == HOME and re.fullmatch(r"[a-z][a-z0-9-]{0,41}", options.vulkan) and
            (HOME/options.vulkan).resolve() == HOME/options.vulkan,
            "Use the repository root and a local run name")
    cases = dict(CASES, vulkan=options.vulkan)
    payload = {api:load(api, HOME/tag) for api,tag in cases.items()}
    template = (HERE/"viewer.in.html").read_text("utf8")
    require(template.count("{{DATA}}") == 1, "Unexpected viewer template")
    serialized = json.dumps(payload, ensure_ascii=False, allow_nan=False, separators=(",",":")).replace("<", "\\u003c")
    with OUTPUT.open("x", encoding="utf8", newline="\n") as out:
        out.write(template.replace("{{DATA}}", serialized))
    print(OUTPUT, sha(OUTPUT))


if __name__ == "__main__":
    main()
