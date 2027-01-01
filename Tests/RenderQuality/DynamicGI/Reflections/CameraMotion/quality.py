"""Leave-one-seed-out display errors at two identical stationary and moving room poses."""
import argparse
from pathlib import Path

import numpy as np

from study import HERE, ROOT, SEEDS, TICKS, HEADER, check, evidence, files, path_for, read, sha, write
from cook import PROGRAM, VARIANTS, change
from probes import SOURCE


LIMITS = dict(workRelative=.001, minimumImprovement=.05, edgeSlack=.10, minimumEdgeRatio=.90,
              maximumEdgeRatio=1.10, heldDrift=.10, maxBiasIncrease=.10, motionRepeatFactor=2.)
LUMA = np.array([.2126, .7152, .0722], np.float32)


def luminance(path, stamp):
    check(sha(path) == stamp, "Changed frame")
    data = path.read_bytes()
    check(data.startswith(HEADER) and len(data) == len(HEADER)+2560*1440*3, "Unexpected frame")
    return np.frombuffer(data, np.uint8, offset=len(HEADER)).reshape(1440, 2560, 3) @ LUMA


def gradient(values):
    # Both sides of an edge are included. Never wrap a border.
    gx = np.abs(np.diff(values, axis=1))
    gy = np.abs(np.diff(values, axis=0))
    g = np.zeros_like(values)
    g[:, :-1] = gx
    np.maximum(g[:, 1:], gx, out=g[:, 1:])
    np.maximum(g[:-1], gy, out=g[:-1])
    np.maximum(g[1:], gy, out=g[1:])
    return g


def stats(frame, ref):
    edge = gradient(ref)
    high = edge >= 8.
    flat = edge <= 2.
    check(high.any() and flat.any() and np.isfinite(frame).all() and np.isfinite(ref).all(),
          "Uninformative reference or invalid frame")
    residual = frame-ref
    absolute = np.abs(residual)
    return dict(mae=float(absolute.mean()), bias=float(residual.mean()), p95=float(np.percentile(absolute, 95)),
                edgeMae=float(absolute[high].mean()), flatMae=float(absolute[flat].mean()),
                edgePixels=int(high.sum()), flatPixels=int(flat.sum()),
                edgeRatio=float(gradient(frame)[high].mean() / edge[high].mean()))


def reject(old, new, repeat):
    # Evaluate all gates independently. Averaging never hides a failed view.
    return [reason for reason, ok in (
        ("image", new["mae"] <= old["mae"]*(1-LIMITS["minimumImprovement"])),
        ("flat", new["flatMae"] < old["flatMae"]),
        ("repeat", old["mae"]-new["mae"] > repeat*LIMITS["motionRepeatFactor"]),
        ("edge", new["edgeMae"] <= old["edgeMae"]+LIMITS["edgeSlack"]),
        ("edge contrast", LIMITS["minimumEdgeRatio"] <= new["edgeRatio"] <= LIMITS["maximumEdgeRatio"]),
        ("bias", abs(new["bias"]) <= abs(old["bias"])+LIMITS["maxBiasIncrease"]),
        ("tail", new["p95"] <= old["p95"])) if not ok]


def reference(holds, omitted):
    check(len(holds) == len(SEEDS) and 0 <= omitted < len(holds), "Incomplete reference")
    return np.mean(np.delete(holds, omitted, axis=0), axis=0)


def report_pose(tick, before, after, lookup):
    def image(rows, seed, arm):
        return lookup(rows[tick,seed,arm])
    holds = np.stack([image(before, s, "hold") for s in SEEDS])
    baseline = np.stack([image(before, s, "move") for s in SEEDS])
    candidate = np.stack([image(after, s, "move") for s in SEEDS])
    repeats = [float(np.mean(abs(image(table, SEEDS[0], "move-repeat")-group[0])))
               for table, group in ((before,baseline), (after,candidate))]
    drift = float(np.mean(abs(image(after, SEEDS[0], "hold")-holds[0])))
    scores = []
    for i, seed in enumerate(SEEDS):
        held = reference(holds, i)
        a, b = stats(baseline[i], held), stats(candidate[i], held)
        rejected = reject(a, b, max(repeats))
        scores.append(dict(seed=seed, control=a, trial=b, held=stats(holds[i], held), rejected=rejected))
    def spread(group):
        return float(np.sqrt(np.var(group, axis=0, ddof=1).mean()))
    before_rms, after_rms = spread(baseline), spread(candidate)
    return dict(tick=tick, scores=scores, repeatMae=repeats, heldDriftMae=drift, controlSeedRms=before_rms,
                trialSeedRms=after_rms, heldSeedRms=spread(holds),
                qualified=bool(all(not r["rejected"] for r in scores) and drift <= LIMITS["heldDrift"] and
                               after_rms < before_rms))


def bind_frame(pp, frame):
    check(pp["mainView"] is True and pp["presentedFrameAligned"] is True and
          pp["frameFeatureSequence"] == pp["receiptFrameSequence"] == pp["lastPresentedFrameSequence"] ==
          frame > 0, "Stale or non-primary post-process exposure evidence")


def bind_shader(current, shader, baseline):
    check(shader["schema"] == "RVX.Room.MotionShader.v1" and shader["passed"] is True and
          shader["variant"] in VARIANTS and len(shader["changed"]) == 1 and
          shader["backend"] == current["backend"], "Unexpected shader proof")
    name, stamp = next(iter(shader["changed"].items()))
    key = "Shaders/"+name
    check(current["package"][key] == stamp != baseline["package"][key] == shader["baseline"][name],
          "The measured TAA program differs from its cooked variant")
    return name, stamp


def verify_alignment(directory, rows):
    for row in rows:
        sample = read(directory/row["name"]/"sample.json")
        check(row["frame"] == sample["presentedFrameSequence"] ==
              sample["visualContractReceipt"]["captureCarryingFrameSequence"], "Changed capture identity")
        bind_frame(sample["renderDiagnostics"]["postProcessActualExecution"], row["frame"])


def main(tag, trial):
    root = path_for(tag)
    root.mkdir()
    folder = path_for(trial)
    current = read(folder/"result.json")
    source = path_for(current["reference"])
    old = read(source/"result.json")
    package = path_for(current["shader"])
    shader = read(package/"result.json")
    for path in (source/"result.json", package/"result.json"):
        check(current["pins"][path.relative_to(ROOT).as_posix()] == sha(path), "Changed motion or shader receipt")
    check(all(sha(ROOT/k) == value for d in (current, old, shader) for k, value in d["pins"].items()),
          "Changed shader inputs or measurement tools")
    name, stamp = bind_shader(current, shader, old)
    check(sha(package/"cooked"/name) == stamp and sha(package/"control"/name) == shader["controlSha256"] and
          sha(package/"source"/PROGRAM) == shader["sourceSha256"] and
          (package/"source"/PROGRAM).read_text(encoding="utf8") ==
          change((SOURCE/PROGRAM).read_text(encoding="utf8"), shader["variant"]), "Unbound trial shader policy")
    check(current["status"] == "measured" and not current["baseline"] and
          current["hostSha256"] == old["hostSha256"] and current["backend"] == old["backend"] == shader["backend"] and
          files(folder/"app") == current["package"] and old["package"].keys() == current["package"].keys() and
          {key for key in current["package"] if current["package"][key] != old["package"][key]} ==
          {"Shaders/"+k for k in shader["changed"]} and len(shader["changed"]) == 1,
          "Mixed control program or inputs")
    before = evidence(old, source)
    after = {}
    work = []
    for row in current["captures"]:
        tick, seed, arm = key = row["tick"], row["seed"], row["arm"]
        check(key in before and key not in after and row["name"] == "-".join(map(str,key)) and
              files(folder/row["name"]) == row["files"] and row["controls"] == before[key]["controls"] and
              row["controls"] == before[tick,seed,"hold"]["controls"], "Unmatched camera capture")
        for measure in ("rays","hits"):
            work.append(abs(row[measure]-before[key][measure])/before[key][measure])
        after[key] = row
    check(set(after) == {(t,s,"move") for t in TICKS for s in SEEDS} |
          {(t,SEEDS[0],a) for t in TICKS for a in ("hold","move-repeat")}, "Incomplete motion study")
    verify_alignment(source, before.values())
    verify_alignment(folder, after.values())

    def load(row):
        key = (row["tick"], row["seed"], row["arm"])
        base = folder if row is after.get(key) else source
        return luminance(base/row["name"]/"frame.ppm", row["files"]["frame.ppm"])

    poses = [report_pose(t, before, after, load) for t in TICKS]
    paths = [folder/"result.json", source/"result.json", package/"result.json", Path(__file__).resolve(),
             HERE/"study.py", HERE/"cook.py", HERE/"host.py"]
    doc = dict(schema="RVX.Room.CameraMotionQuality.v1", trial=trial, variant=shader["variant"],
               backend=current["backend"], status="measured", poses=poses, limits=LIMITS,
               maxRelativeWorkDifference=max(work), exactWork=not any(work),
               qualified=all(p["qualified"] for p in poses) and max(work) <= LIMITS["workRelative"],
               pins={p.relative_to(ROOT).as_posix():sha(p) for p in paths},
               scope="2K display luma code values, stationary other-seed reference. No temporal flicker or speed claim.")
    write(root/"result.json", doc)
    for pose in poses:
        means = [round(float(np.mean([r[k]["mae"] for r in pose["scores"]])),4) for k in ("control","trial")]
        print(pose["tick"], means, "qualified", pose["qualified"], "rejected", [r["rejected"] for r in pose["scores"]])
    print("All pose and work gates", doc["qualified"])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--trial", required=True)
    main(**vars(parser.parse_args()))
