"""Publish an offline viewer for the registered, reproducible first-batch baseline."""

import argparse
import json
from pathlib import Path
import re
import sys

from PIL import Image

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[3]
sys.path.insert(0, str(HERE.parent))
import matrix as audit
from matrix import checked_bytes, digest, expect, parse, require


BATCH = Path("build/RVXBatch01")
MATRIX = BATCH / "matrix.json"
BUILD = Path("build/win_x64_release")
PREFIX = "delivery01"
PAGE = Path("ArchitectureReview/RenderingBaseline.html")
TEMPLATE = HERE / "view.html.in"
SCENES = {"authored-living-room": "灰白客厅", "roadside-station": "北线车间",
          "rainfall-gorge": "雨落峡谷", "bistro-showcase": "暮色餐馆"}
APIS = ("dx12", "vulkan")
PROFILES = ("realtime", "cinematic")


def registered(raw):
    ledger = parse(checked_bytes(ROOT / "feature_list.json"))
    feature, = [f for f in ledger["features"] if f["id"] == "gfx-24"]
    plan, = [v for v in feature["verification"] if v["id"] == "delivery-matrix"]
    entry, = [v for v in feature["evidence"] if v["verificationId"] == plan["id"]]
    expect(plan, expectedArtifact=MATRIX.as_posix(), required=True)
    command = f"Tests/RenderQuality/Delivery/matrix.py --build {BUILD.as_posix()} --prefix {PREFIX} --output {MATRIX.as_posix()}"
    require(plan["command"].endswith(" " + command), "Unexpected matrix command")
    expect(entry, result="passed", exitCode=0, artifact=plan["expectedArtifact"], command=plan["command"])
    require(audit.checksum(entry["artifactSha256"], "matrix") == digest(raw), "Unregistered matrix digest")


def encode(data):
    return json.dumps(data, allow_nan=False, separators=(",", ":"), sort_keys=True)


def verified(path):
    require(ROOT / path == ROOT / MATRIX, "Use the registered matrix path")
    raw = checked_bytes(ROOT / MATRIX)
    registered(raw)
    data = parse(raw)
    expect(data, schema="RVX.DeliveryBaseline", schemaVersion=1, prefix=PREFIX, build=str(ROOT / BUILD),
           minimumFps=60, frameBudgetMs=16.67, passed=True, visualApproval=False)
    # Compare serialized types too. Python equality alone accepts 1 == True.
    require(encode(audit.collect(ROOT / BUILD, PREFIX)) == encode(data), "Matrix differs from source evidence")
    return data, digest(raw)


def convert(source, sha, dest):
    raw = checked_bytes(source, sha)
    pixels = raw[len(audit.HEADER):]
    require(raw.startswith(audit.HEADER) and len(pixels) == 2560 * 1440 * 3, "Invalid 2K P6 input")
    with Image.frombytes("RGB", (2560, 1440), pixels) as image, dest.open("xb") as stream:
        image.save(stream, format="PNG", compress_level=4)
    with Image.open(dest) as stored:
        require(stored.format == "PNG" and stored.mode == "RGB" and stored.size == (2560, 1440)
                and stored.tobytes() == pixels, "PNG changed RGB bytes")
    return digest(checked_bytes(dest))


def local_url(path):
    return "../" + path.relative_to(ROOT).as_posix()


def model(data, images):
    captures, rounds = {}, {}
    for item in data["captures"]:
        key = (item["scene"], item["backend"], item["profile"])
        require(key not in captures, "Duplicate capture")
        captures[key] = item
    for run in data["rounds"]:
        key = (run["scene"], run["backend"], run["motion"], run["pair"])
        require(key not in rounds, "Duplicate measurement")
        rounds[key] = run
    require(len(captures) == 16 and len(rounds) == 64, "Incomplete baseline")
    scenes, sources = [], {}
    for scene, title in SCENES.items():
        views, series = {}, {}
        for api in APIS:
            for profile in PROFILES:
                item = captures[scene, api, profile]
                mode = f"{api}-{profile}"
                name = f"{scene}-{mode}.png"
                source = Path(item["image"])
                sources[name] = (source, item["imageSha256"])
                views[mode] = dict(png=local_url(images / name), ppm=local_url(source),
                                   frame=item["execution"]["presentedFrame"])
            series[api] = []
            for motion in (False, True):
                for pair in range(1, 5):
                    run = rounds[scene, api, motion, pair]
                    t = run["timings"]
                    interval = t["presentReturnIntervalMs"]
                    series[api].append(dict(pair=pair, motion=motion, fps=t["meanFps"], mean=interval["mean"],
                                            p95=interval["p95"], p99=interval["p99"], peak=interval["max"],
                                            over=t["overBudgetFrames"], fpsOk=t["meetsMeanFps"], p95Ok=t["meetsP95"]))
        scenes.append(dict(id=scene, title=title, views=views, series=series))
    return dict(scenes=scenes, commit=data["sourceCommit"], gpu=audit.GPU,
                misses=len(data["budgetByBackend"]["dx12"]["budgetMisses"])), sources


def publish(matrix, tag):
    require(re.fullmatch(r"delivery-[a-z0-9-]{1,36}", tag), "Invalid export tag")
    root, page = ROOT / BATCH / tag, ROOT / PAGE
    require(not root.exists() and not page.exists(), "Preserve previous exports")
    require(all(p.resolve(strict=True) == p for p in (root.parent, page.parent)), "Redirected output")
    data, sha = verified(matrix)
    images = root / "images"
    payload, sources = model(data, images)
    template = checked_bytes(TEMPLATE)
    require(template.count(b"__DATA__") == 1, "Missing or duplicate template placeholder")
    body = template.decode("utf-8").replace("__DATA__", encode(payload).replace("<", r"\u003c"))
    result = dict(schema="RVX.DeliveryViewer.v1", passed=False, matrixSha256=sha,
                  publisherSha256=digest(checked_bytes(HERE / "publish.py")), templateSha256=digest(template),
                  auditSha256=digest(checked_bytes(Path(audit.__file__))), images={}, sources={}, pages={})
    root.mkdir()
    try:
        images.mkdir()
        for name, (source, pin) in sources.items():
            result["images"][name] = convert(source, pin, images / name)
            result["sources"][name] = dict(path=source.relative_to(ROOT).as_posix(), sha256=pin.lower())
        registered(checked_bytes(ROOT / MATRIX, sha))
        with page.open("xb") as stream:
            stream.write(body.encode("utf-8"))
        result["pages"][page.name] = digest(checked_bytes(page))
        result["passed"] = True
    finally:
        with (root / "result.json").open("x", encoding="utf-8") as stream:
            json.dump(result, stream, indent=2, allow_nan=False)
            stream.write("\n")
    print(f"{page}: {len(sources)} verified PNGs, {len(data['rounds'])} timing rounds")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--matrix", type=Path, required=True)
    parser.add_argument("--tag", required=True)
    publish(**vars(parser.parse_args()))
