"""Receipt-bound reset comparisons. A warm replay is a convergence target, not an integrator."""
import argparse
from pathlib import Path

import numpy as np
import experiment
import quality
from experiment import capture, history_host, require, read
import evidence

HOME, digest = capture.HOME, capture.digest
STUDIES = {
    "pilot": ("pilot", "warm", 2603),
    "timeline": ("cold", "settled", 2603),
    "second": ("independent", "heldout", 2617),
    "steady": ("steady", None, 2603),
}
QUIET = ("ceiling", "wall", "sofa")
EDGES = ("mirrorEdge", "windowEdge", "tableFoot")
SCHEMA = "RVX.Specular.RecoveryComparison.v1"


def observations(label, pins, suite, enabled, seed):
    doc = evidence.bind(label, pins)
    require(doc["schema"] == experiment.SCHEMA and doc["suite"] == suite and doc["mode"] == 3 and
            doc["samples"] == 8 and doc["adaptive"] and doc["recovery"] is enabled and
            doc["sensor"] == str(capture.station.LIVE), "Wrong capture suite or sensor root")
    capture.verify(doc["pins"])
    package = evidence.bind(doc["package"], pins)
    binary = HOME/doc["build"]/"result.json"
    h = digest(binary)
    require(binary.resolve(strict=True) == binary and doc["pins"][str(binary)] == h and
            (binary.relative_to(capture.ROOT).as_posix(),h) in evidence.receipts(), "Unverified capture host")
    pins[binary] = h
    host = read(binary)
    require(host["schema"] == history_host.SCHEMA and package["grid"] and package["recovery"] and
            doc["stage"][history_host.EXE] == host["imageSHA256"] and
            all(doc["stage"]["Shaders/"+name] == sha for name,sha in package["shaders"].items()),
            "Unbound recovery experiment")
    rows = {}
    for row in doc["runs"]:
        pose, tick = row["pose"], row["tick"]
        require(row["name"] == f"{pose}-{tick}-{seed}" and row["seed"] == seed and (pose,tick) not in rows,
                "Missing or duplicate observation")
        folder = evidence.frame(HOME/label, row, pins)
        require(set(row["files"]) >= {"recovery.json", "recovery.bin"} and
                row["recovery"] == experiment.check_output(folder, row, enabled), "Mismatched recovery result")
        require(Path(read(folder/"sample.json")["assetRoot"]) == capture.station.LIVE/capture.station.ROOM and
                Path(read(folder/"command.json")["args"][0]).parent == capture.station.LIVE, "Unbound sensor")
        trace = evidence.track(folder, row)
        if pose in experiment.schedule.EVENTS:
            cam = experiment.schedule.verify(folder, row["frame"], tick, seed, pose)
            require(cam == row["controls"]["camera"], "Wrong pose or scene stamps")
        rows[pose,tick] = (row,folder,trace)
    require(list(rows) == list(experiment.SUITES[suite]), "Missing recovery trials")
    return doc, rows


def window_masks(pose):
    out = {}
    for name, (x,y,w,h) in quality.windows(pose).items():
        mask = np.zeros((1440,2560), bool)
        mask[y:y+h,x:x+w] = True
        require(mask.sum() == w*h, "ROI outside display")
        out[name] = mask
    return out


def differences(a, b):
    d = np.abs(a.astype(np.float64)-b)
    return dict(mean=float(d.mean()), peak=float(d.max()), changed=int(np.any(d != 0, axis=2).sum()))


def irradiance(planes, rows, masks):
    """Compare the exact irradiance sent to the material composite in scene-linear units."""
    y = [np.einsum("...c,c->...", p["output"][:,:,:3].astype(np.float64), quality.Y)/r["controls"]["preExposure"]
         for p,r in zip(planes, rows, strict=True)]
    valid = np.logical_and.reduce([p["output"][:,:,3]>=.999 for p in planes])
    def error(a,b):
        d = a-b
        return dict(mae=float(np.abs(d).mean()), bias=float(d.mean()), rms=float(np.sqrt(np.mean(d*d))),
                    p95=float(np.percentile(np.abs(d),95)), peak=float(np.abs(d).max()))
    out = {}
    for name,mask in masks.items():
        selected = mask[2::4,2::4] & valid
        require(name not in QUIET or selected.sum() >= 100, "Insufficient valid irradiance "+name)
        if selected.any():
            a,b,c = [v[selected] for v in y]
            out[name] = dict(pixels=int(a.size), base=error(a,c), candidate=error(b,c), referenceMean=float(c.mean()))
    return out


def compare(cases):
    rows, dirs, tracks = zip(*cases, strict=True)
    first = rows[0]
    require(tracks[0] == tracks[1] and rows[0]["controls"]["preExposure"] == rows[1]["controls"]["preExposure"] and
            all(t[-1] == tracks[0][-1] for t in tracks), "Changed sensor, exposure, deterministic seed or ray budget")
    planes = [history_host.read(d, r["frame"])[1] for d,r in zip(dirs,rows,strict=True)]
    coat = [capture.readback.read(d) for d in dirs]
    for channel in ("material", "guide", "depth"):
        require(all(np.array_equal(coat[0][channel], s[channel]) for s in coat), "Changed guide "+channel)
    require(all(np.array_equal(planes[0]["depth"], p["depth"]) for p in planes), "Unmatched GI depth")
    require(first["recovery"]["age"] == rows[1]["recovery"]["age"], "Unmatched history clocks")
    hashes = [r["recovery"]["hashes"] for r in rows]
    shared = {k: hashes[0][k] == hashes[1][k] for k in ("depth","candidate","input","output")}
    presentation = [evidence.rgb(d) for d in dirs]
    result = dict(age=first["recovery"]["age"], passes=rows[1]["recovery"]["passes"],
                  trigger=first["pose"], tick=first["tick"], seed=first["seed"], equal=shared,
                  producer=[r["controls"]["preExposure"] for r in rows],
                  changed=rows[1]["recovery"]["changed"],
                  delta={k:differences(planes[0][k],planes[1][k]) for k in ("input","candidate","output")},
                  finalDelta=differences(*presentation[:2]))
    if len(rows) == 3:
        require(rows[2]["recovery"]["age"] == 17 and rows[2]["recovery"]["history"] and
                rows[2]["pose"] == "warm"+first["pose"] and
                first["controls"]["jitter"] == rows[2]["controls"]["jitter"],
                "Reference is not accumulated at the matching endpoint")
        masks = window_masks(first["pose"])
        result["display"] = quality.measure(*presentation, masks)["regions"]
        result["linear"] = irradiance(planes, rows, masks)
    return result


def evaluate(entries):
    checks, reductions = {}, {}
    for key,item in entries.items():
        equal = item["equal"]
        checks[key+"-isolated"] = all(equal[k] for k in ("candidate","input","depth"))
        if item["age"]==17:
            checks[key+"-retired"] = equal["output"] and not item["passes"] and item["changed"]==0
            continue
        if "display" not in item:
            raise ValueError("Steady case must retire")
        if item["tick"] > 120:
            continue
        def stats(domain,metric):
            regions = item[domain]
            return [float(np.mean([regions[n][arm][metric] for n in QUIET])) for arm in ("base","candidate")]
        result = reductions[key] = {}
        for domain,metric in (("display","mae"),("display","p95"),("linear","mae")):
            a,b = stats(domain,metric)
            name = domain+"-"+metric
            result[name] = dict(base=a, candidate=b, reduction=1-b/a if a else None)
            if item["tick"] == 118:
                checks[key+"-"+name] = bool(a > 0 and (b <= .7*a if domain=="display" else b < a))
            elif domain=="display" and metric=="mae":
                checks[key+"-"+name] = b <= a
        for edge in EDGES:
            base,trial = [item["display"][edge][name] for name in ("base","candidate")]
            checks[key+"-"+edge+"-contrast"] = trial["strongGradientGain"] >= base["strongGradientGain"] - .10
            checks[key+"-"+edge+"-error"] = trial["mae"] <= base["mae"] + 1.0
    return dict(checks=checks, reductions=reductions, exceptions=[k for k,v in checks.items() if not v],
                qualified=bool(checks) and all(checks.values()))


def main(tag, study, control, trial, warm):
    root = capture.destination(tag)
    suite,reference,seed = STUDIES[study]
    require(bool(warm) == bool(reference), "Unexpected warm comparator")
    deps = (Path(__file__).resolve(), Path(quality.__file__), Path(experiment.__file__), Path(evidence.__file__))
    pins = {p:digest(p) for p in deps}
    cfg = [(control,suite,False),(trial,suite,True)] + ([(warm,reference,False)] if reference else [])
    arms = [observations(label,pins,shots,enabled,seed) for label,shots,enabled in cfg]
    first = arms[0][0]
    require(all(all(doc[k] == first[k] for k in ("backend","build","stage","package","commit","pins")) for doc,_ in arms),
            "Changed build, package, capture code or inputs")
    root.mkdir()
    report = dict(schema=SCHEMA, backend=first["backend"], control=control, trial=trial, warm=warm, seed=seed,
                  study=study, windows={p:quality.windows(p) for p in ("cut","object")}, passed=False, entries={})
    try:
        for pose,tick in experiment.SUITES[suite]:
            cases = [rows[("warm"+pose if i==2 else pose,tick)] for i,(_,rows) in enumerate(arms)]
            name = f"{pose}-{tick}"
            item = report["entries"][name] = compare(cases)
            print(name, item["age"], item["equal"], round(item["finalDelta"]["mean"],4), flush=True)
        capture.verify(pins)
        report.update(quality=evaluate(report["entries"]), pins={str(p):h for p,h in pins.items()}, passed=True)
        print("exceptions", report["quality"]["exceptions"])
    except Exception as exc:
        report["failure"] = f"{type(exc).__name__}: {exc}"
        raise
    finally:
        capture.write_json(root/"result.json", report)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--study", required=True, choices=STUDIES)
    for name in ("control","trial","warm"):
        parser.add_argument("--"+name, required=name!="warm")
    main(**vars(parser.parse_args()))
