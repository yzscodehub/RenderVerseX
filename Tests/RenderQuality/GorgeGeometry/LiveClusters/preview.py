"""Cook and verify a short 2K DX12 streaming preview from the staged Release Gorge asset."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import sys
from uuid import uuid4

import run_live as live
from run_live import HOME, ROOT, STOCK, TREE, audit_pages, digest, require, verify_pins, write

HERE = Path(__file__).resolve().parent
COOK = TREE/"Source/Programs/RVXCook/Release/RVXCook.exe"
MESH = audit_pages.gorge.MESH
SCREEN = "rainfall-gorge-deferred.ppm"


def outputs(tag, home=HOME):
    # The private host builder accepts 29 characters including '-app'.
    require(re.fullmatch("[a-z][a-z0-9-]{0,24}", tag) and home.resolve() == home,
            "Use a new lowercase run name with at most 25 letters, digits or hyphens")
    folders = tuple(home/(tag+suffix) for suffix in ("", "-app", "-assets"))
    require(all(not os.path.lexists(p) and p.resolve() == p for p in folders),
            "A destination exists or is redirected. Choose a new tag.")
    return folders


def checked_summary(doc):
    require(doc["passed"] is True and doc["kind"] == "preview" and doc["pageBudget"] == 12 and
            [r["tag"] for r in doc["runs"]] == ["900-source", "900-stream"] and
            [s["tick"] for s in doc["comparisons"]] == [898, 899, 900], "Missing the paired preview")
    for s in doc["comparisons"]:
        require(all(s[key] is True for key in ("csmExact", "velocityExact", "colorExact", "drawIdentityExact"))
                and set(s["pixelDifferences"]) == {"albedo", "normal", "emissive", "material", "depth"} and
                not any(s["pixelDifferences"].values()), "Preview attachment changed")
    saved = [s["savedMainTriangles"] for s in doc["comparisons"]]
    traffic = doc["runs"][1]["stream"]
    require(min(saved) >= 0 and max(saved) > 0 and traffic["pageReads"] > 0 and traffic["uploadedBytes"] > 0 and
            traffic["pageHits"] + traffic["pageReads"] == traffic["requestedPages"] and
            not traffic["statuses"].get("failed"), "Preview never consumed a complete page set")
    return dict(ticks=[898, 899, 900], savedMainTriangles=saved, hits=traffic["pageHits"],
                coldPageRequests=traffic["pageReads"], requestedBytes=traffic["readBytes"],
                uploadedIndicesBytes=traffic["uploadedBytes"])


def main(tag):
    require(os.name == "nt" and __debug__ and Path.cwd().resolve() == ROOT, "Run at the repository root on Windows")
    root, host, assets = outputs(tag)
    required = (COOK, STOCK, MESH, HERE/"build_live.py", HERE/"audit_pages.py", HERE/"run_live.py",
                Path(__file__).resolve())
    require(all(p.resolve() == p and p.is_file() for p in required),
            "Build RVXCook and RenderVerseSamplesCooked Release and stage the real Rainfall Gorge asset first")
    pins = {p:digest(p) for p in required}
    require(pins[MESH] == audit_pages.SOURCE, "Wrong cooked Gorge source")
    require(HOME.parent.is_dir() and HOME.parent.resolve() == HOME.parent, "Expected a physical build directory")
    HOME.mkdir(exist_ok=True)
    assets.mkdir()
    commands = [
        [COOK, "--virtual-geometry", MESH, assets/"v1", "128"],
        [COOK, "--virtual-geometry-pages", MESH, assets/"v2", "128"],
        [sys.executable, "-B", HERE/"build_live.py", host.name, "--kind", "attachments"],
    ]
    env = {k:v for k,v in os.environ.items() if not k.upper().startswith(("RVX_", "GTEST_"))}
    log = dict(schema="RVX.Gorge.Preview.Setup.v1", tag=tag, sources={str(k):v for k,v in pins.items()},
               commands=[], completed=False)
    try:
        for name, words in zip(("clusters", "pages", "host"), commands, strict=True):
            args = list(map(str, words))
            print(f"Preparing {name}", flush=True)
            with (assets/(name+".log")).open("xb") as output:
                r = subprocess.run(args, cwd=ROOT, env=env, stdout=output, stderr=subprocess.STDOUT,
                                   creationflags=subprocess.CREATE_NO_WINDOW, timeout=900)
            log["commands"].append(dict(args=args, exitCode=r.returncode, output=digest(assets/(name+".log"))))
            require(r.returncode == 0, f"{name} failed. See {assets/(name+'.log')}")
        verify_pins(pins)
        log["completed"] = True
    finally:
        write(assets/"setup.json", log)
    doc = live.main(tag, host.name, assets.name, "preview", page_budget=12)
    verify_pins(pins)
    summary = checked_summary(doc)
    frame = root/"900-stream"/SCREEN
    require(digest(frame) == doc["runs"][1]["files"][SCREEN], "Changed screenshot")
    summary.update(image=str(frame), report=str(root/"result.json"), setup=digest(assets/"setup.json"),
                   receipt=digest(root/"result.json"), scope="One optical window. No throughput claim.")
    write(root/"preview.json", summary)
    print("Saved main-view triangles at ticks 898, 899 and 900", summary["savedMainTriangles"])
    print("Cold requests / page hits", summary["coldPageRequests"], "/", summary["hits"])
    print("2K stream image", frame)
    print("Evidence", root/"preview.json")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag", nargs="?", default="preview-"+uuid4().hex[:12])
    main(**vars(parser.parse_args()))
