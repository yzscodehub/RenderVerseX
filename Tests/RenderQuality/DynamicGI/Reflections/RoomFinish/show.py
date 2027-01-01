"""Produce an offline before/after room viewer from verified release captures, with exact PNG exports."""
import argparse
import base64
import io
import json
from pathlib import Path
import re

from PIL import Image

from study_finish import HERE, ROOT, HOME, read, check, sha, write

TARGET = ROOT/"ArchitectureReview/RoomFinish.html"


def preview(value, proof, output=None):
    path = ROOT/value
    check(path.resolve(strict=True) == path and HOME.parent in path.parents and
          sha(path) == proof["pins"][value], "Unexpected room evidence")
    with Image.open(path) as frame:
        check(frame.size == (2560,1440) and frame.mode == "RGB", "Wrong frame extent")
        if output is not None:
            with output.open("xb") as stream:
                frame.save(stream, "PNG", compress_level=4)
            with Image.open(output) as verified:
                check(verified.tobytes() == frame.tobytes(), "PNG differs from the actual renderer")
        buf = io.BytesIO()
        frame.resize((1440,810),Image.Resampling.LANCZOS).save(buf,"WEBP",quality=95,method=5)
    return "data:image/webp;base64,"+base64.b64encode(buf.getvalue()).decode("ascii")


def data(tag):
    check(Path.cwd() == ROOT and HOME.resolve() == HOME and re.fullmatch("[a-z][a-z0-9-]{0,40}",tag),
          "Use a checked local study")
    source = HOME/tag/"result.json"
    proof = read(source)
    check(proof["status"] == "measured" and proof["schema"] == "RVX.Room.Integrated.v1", "Invalid study")
    exports = source.parent/"display"
    exports.mkdir()
    checks = {}
    result = {}
    for api in ("dx12","vulkan"):
        rows = proof["backends"][api]
        available = {}
        for v in rows["views"]:
            key = str(v["tick"]) if v["moving"] else "hero"
            image = exports/f"{api}-{key}.png"
            after = v["after"]
            check(v["pilotDifference"] <= .1 and after["key"].endswith(api), "Unexpected integrated frame")
            current = preview(after["image"], proof, image)
            href = "../"+image.relative_to(ROOT).as_posix()
            checks[image.name] = dict(sha256=sha(image), source=after["image"], original=proof["pins"][after["image"]])
            available[key] = dict(left=preview(v["before"],proof),right=current,frame=after["frame"],
                                  before=v["control"],after=after["scores"],href=href)
        check(set(available) == {"hero","120","360"}, "Missing poses")
        ray = rows["lit"]
        available["ray"] = dict(left=preview(ray["image"],proof),right=available["hero"]["right"],
                                before=ray["scores"],after=available["hero"]["after"],
                                href=available["hero"]["href"],frame=available["hero"]["frame"])
        result[api] = available
    write(exports/"inventory.json",dict(source=sha(source),images=checks))
    return result


def main(tag):
    check(not TARGET.exists(), "Viewer already exists")
    values = data(tag)
    template = (HERE/"finish.in.html").read_text(encoding="utf8")
    check(template.count("{{FRAMES}}") == 1, "Expected one frame slot")
    embedded = json.dumps(values,ensure_ascii=False,allow_nan=False,separators=(",",":")).replace("<","\\u003c")
    with TARGET.open("x",encoding="utf8",newline="\n") as f:
        f.write(template.replace("{{FRAMES}}",embedded))
    print(TARGET,sha(TARGET))


if __name__=="__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--study",default="room-fix-accept")
    main(parser.parse_args().study)
