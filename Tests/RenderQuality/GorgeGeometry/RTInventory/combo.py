"""Four paired DX12 Gorge captures, with independently audited raster and packed RT work."""
import argparse
from pathlib import Path
import re
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[4] / "Scripts"))
from render_evidence import load_index


import numpy as np

HERE = Path(__file__).resolve().parent
LIVE = HERE.parent/"LiveClusters"
previous = sys.path.copy()
# Both diagnostics have a private pack.py. Keep their imports distinct.
old_pack = sys.modules.pop("pack", None)
try:
    sys.path.insert(0, str(LIVE))
    import run_live as live
    from run_live import HOME, ROOT, digest, gorge, inventory, read, require, verify_pins, write
    sys.modules.pop("pack")
    sys.path.insert(0, str(HERE))
    import native
finally:
    sys.path[:] = previous
    if old_pack is not None:
        sys.modules["pack"] = old_pack
require(all(Path(m.__file__).resolve() == path for m,path in (
    (live,LIVE/"run_live.py"), (live.walk.pages,HERE.parent/"MotionReplay/pack.py"),
    (native,HERE/"native.py"), (native.pack,HERE/"pack.py"),
    (gorge,HERE.parent/"run_gorge.py"), (sys.modules["run"],ROOT/"Tests/ProbeVisibilityValidation/Northline/run.py")
)), "Wrong shared capture or address helper")

END = 900
BUDGET = 12
TICKS = [898,899,900]
SCENE = (*native.SCENE, "transparentDraws", "transparentOrderHash", "localShadowDraws",
         "executedObjectIdHash", "taaExecuted", "stationaryRasterCoverage")


def bind(item):
    frames, evidence = item["window"], item["evidence"]
    gi, probes = item["transport"]["gi"], item["transport"]["probes"]
    enabled = item["enabled"]
    require([f["tick"] for f in frames] == TICKS and gi["frame"] == frames[-1]["frameSequence"] and
            len(probes) == (3 if enabled else 0) and
            (gi["history"] and 0 < gi["hits"] <= gi["rays"] if enabled else gi["rays"] == gi["hits"] == 0),
            "Missing GI window or foreign presentation")
    last = 0
    for i,(frame,row) in enumerate(zip(frames,evidence,strict=True)):
        f = row["telemetry"]
        sequence = frame["frameSequence"]
        require(sequence == row["sequence"] == f["frame"] and f["completion"] > last and
                f["qualified"] == 1 and f["tick"]+1 == frame["tick"] and
                row["motion"]["color"] == frame["imageSha256"].lower(), "Unbound optical evidence")
        last = f["completion"]
        if enabled:
            p = probes[i]
            require((p["sequence"],p["request"],p["completion"]) == (sequence,frame["requestId"],last) and
                    p["bindings"] == 887 and p["slots"] == [1]*4 and p["ranges"] == 267*4 and
                    p["masked"] == 388 and len(p["bytes"]) == 4 and min(p["bytes"]) > 0 and
                    re.fullmatch("[0-9a-f]{64}",p["addressSha256"]), "Foreign packed submission or inventory")


def work(item,row):
    # Compare the actual slice, independent of process-local buffers and publication generations.
    selected = {}
    resident = row["telemetry"]["resident"]
    if resident > 0:
        request = item["upload"]["requests"][resident-1]
        selected = {r["node"]:r["omissions"] for r in request["ranges"]}
    return sorted((d["node"],d["mesh"],d["inputCount"],d["submittedCount"],d["firstIndex"],
                   selected[d["node"]] if d["decision"]=="selected" else "") for d in row["draws"])


def color_delta(a,b):
    require(a.shape == b.shape and a.ndim == 3 and a.shape[2] == 3 and a.dtype == b.dtype == np.uint8,
            "Unaligned display samples")
    diff = np.abs(a.astype(np.int16)-b)
    return dict(changedPixels=int(np.any(diff,axis=2).sum()),changedChannels=int(np.count_nonzero(diff)),
                meanAbsRGB=float(diff.mean()),peak=int(diff.max()),afterRange=int(np.ptp(b)))


def compare_frames(root,a,b):
    def pixels(item,frame):
        blob = (root/item["tag"]/frame["image"]).read_bytes()
        return np.frombuffer(blob,dtype=np.uint8,offset=len(gorge.stock_control.PPM_HEADER)).reshape(1440,2560,3)
    rows = []
    for fa,fb,x,y in zip(a["window"],b["window"],a["evidence"],b["evidence"],strict=True):
        delta = color_delta(pixels(a,fa),pixels(b,fb))
        xa,xb = work(a,x),work(b,y)
        rows.append(dict(tick=fa["tick"],color=delta,sceneDifferences=[k for k in SCENE if fa[k]!=fb[k]],
                         matrixExact=x["telemetry"]["viewHash"] == y["telemetry"]["viewHash"],
                         layersExact=x["layers"] == y["layers"],csmExact=x["csm"] == y["csm"],
                         velocityExact=all(x["motion"][k]==y["motion"][k] for k in ("tick","velocity","active","draws")),
                         attachmentsExact=x["attachments"] == y["attachments"],geometryWorkExact=xa==xb,
                         submittedIndices=[sum(d[3] for d in group) for group in (xa,xb)],
                         savedMainTriangles=sum(d[2]-d[3] for d in xb)//3))
    return rows


def lighting(rows,arm):
    for r in rows:
        require(not r["sceneDifferences"] and all(r[k] for k in
                ("matrixExact","layersExact","csmExact","velocityExact","attachmentsExact")),
                f"Camera or raster evidence changed at {r['tick']}")
        require(r["color"]["changedPixels"] > 0 and r["color"]["afterRange"] > 16,
                "No usable display response")
        require(r["geometryWorkExact"] or arm=="stream","Source submission changed across GI modes")
        r["matchedWork"] = r["geometryWorkExact"]
        if not r["matchedWork"]:
            r["limitation"] = "Different submitted 211 slices. This pair cannot isolate the lighting change."


def comparisons(root,arms,result):
    failures = []
    for enabled in (False,True):
        a,b = arms["source",enabled],arms["stream",enabled]
        pair = dict(enabled=enabled,frames=compare_frames(root,a,b),passed=False)
        result["geometry"].append(pair)
        if enabled:
            left,right = a["transport"],b["transport"]
            pair["transportDifferences"] = {k:right["gi"][k]-left["gi"][k] for k in ("rays","hits")}
            pair["tableDifferences"] = [[k for k in ("bytes","addressSha256","metadataSha256","landscape")
                                         if x[k]!=y[k]] for x,y in zip(left["probes"],right["probes"],strict=True)]
        try:
            pair["exact"] = live.compare(root,a,b)
            require(any(r["savedMainTriangles"]>0 and r["selected"] for r in pair["exact"]),
                    "No actual shortened captured draw")
            require(not enabled or not any(pair["tableDifferences"]), "Packed geometry changed across arms")
            pair["passed"] = True
        except ValueError as exc:
            pair["error"] = str(exc)
            failures.append(f"GI={enabled}: {exc}")
    for arm in ("source","stream"):
        rows = compare_frames(root,arms[arm,False],arms[arm,True])
        result["lighting"][arm] = rows
        try:
            lighting(rows,arm)
        except ValueError as exc:
            failures.append(f"{arm}: {exc}")
    result["failures"] = failures
    require(not failures, " | ".join(failures))


def main(tag,host,archive):
    labels = (tag,host,archive)
    require(__debug__ and Path.cwd().resolve()==ROOT and HOME.resolve(strict=True)==HOME and
            len(set(labels))==3 and all(re.fullmatch(gorge.NAME_PATTERN,s) for s in labels),
            "Expected three separate local tags")
    root = HOME/tag
    location = HOME/archive/"v2/geometry.rvpages"
    companion = HOME/archive/"v1/geometry.rvvg"
    require(all(p.resolve(strict=True)==p for p in (location,companion,HOME/host)), "Redirected joint inputs")
    root.mkdir()
    result = dict(schema="RVX.Gorge.JointLighting.v1",host=host,archive=archive,pageBudget=BUDGET,
                  passed=False,runs=[],geometry=[],lighting={},
                  scope="DX12 three-frame optical diagnostic. No speed, full trajectory or lighting accuracy claim.")
    try:
        src,exe,shaders,pins = live.inputs(host,location,False,companion=companion,joint=True)
        src.budget = BUDGET
        feature = load_index(ROOT)
        receipt = next(e for e in feature["evidence"] if e["verificationId"]=="gorge-pack-run")
        require(receipt["result"]=="passed" and ROOT/receipt["artifact"]==native.PACK and
                digest(native.PACK)==receipt["artifactSha256"], "Unbound offline address proof")
        pins[native.PACK] = receipt["artifactSha256"]
        for name,checksum in read(native.PACK)["pins"].items():
            require(pins.setdefault(ROOT/name,checksum)==checksum, "Mixed offline and native inputs")
        for mod in (sys.modules[__name__],native,native.parent,native.builder,native.pack,native.pack.ws):
            path = Path(mod.__file__).resolve()
            pins.setdefault(path,digest(path))
        verify_pins(pins)
        commit = gorge.revision()
        result.update(sourceCommit=commit,audit=src.info,executable=str(exe),pins={str(p):h for p,h in pins.items()})
        arms = {}
        for enabled in (False,True):
            for arm in ("source","stream"):
                folder = root/f"{END}-{arm}-{'on' if enabled else 'off'}"
                item = dict(tag=folder.name,arm=arm,enabled=enabled)
                arms[arm,enabled] = item
                result["runs"].append(item)
                settings,start,end = live.launch(folder,exe,shaders,pins,commit,location,arm,END,BUDGET,packed=enabled)
                require(settings["RVX_GORGE_PACK"]==str(int(enabled)) and settings["RVX_LIVE_MODE"]==arm and
                        settings["RVX_LIVE_PAGE_BUDGET"]==str(BUDGET), "Wrong launch arm")
                report = read(folder/"live.json")
                item.update(wallStartNs=start,wallEndNs=end,upload=report)
                frames,draws = live.trace(live.numbers(folder/"frames.csv",live.FRAMES),
                                          live.numbers(folder/"draws.csv",live.DRAWS),report,src,arm)
                item["stream"] = live.stats(frames,draws,report["requests"])
                live.optical(folder,settings,shaders,END,frames,draws,item)
                item["transport"] = native.check_window(folder,item["window"],enabled)
                item["files"] = inventory(folder)
                bind(item)
        comparisons(root,arms,result)
        verify_pins(pins)
        require(commit==gorge.revision() and all(inventory(root/r["tag"])==r["files"] for r in result["runs"]),
                "Changed capture or commit")
        result["passed"] = True
    except Exception as exc:
        result["error"] = f"{type(exc).__name__}: {exc}"
        raise
    finally:
        write(root/"result.json",result)
    print("Verified",root/"result.json",flush=True)
    return result


if __name__=="__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--host",required=True)
    parser.add_argument("--archive",required=True)
    main(**vars(parser.parse_args()))
