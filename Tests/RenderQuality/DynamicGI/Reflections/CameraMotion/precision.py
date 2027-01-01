"""Measure the depth impact of the actual GI clip transform before and after wider CPU math."""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess

import numpy as np

import ages
import quality
import reasons
import study
from study import APP, HERE, ROOT, SEEDS, TICKS, check, files, path_for, read, sha, write

POLICIES = ("ordinary", "wide")


def matrix(words):
    check(len(words) == 16 and np.isfinite(words).all(), "Invalid camera matrix")
    return np.asarray(words, "<f4").astype(float).reshape(4, 4, order="F")


def depth_error(value, target, projection, distance):
    # Hold the lens fixed and isolate the difference in the uploaded
    # coefficients. Evaluate both matrix-vector products in float64 here.
    a, b, c, d = projection
    z = (b-a*distance)/(d-c*distance)
    x, y = np.meshgrid(np.linspace(-.96, .96, 13), np.linspace(-.92, .92, 9))
    grid = np.stack((x.ravel(), y.ravel(), np.full(x.size, z), np.ones(x.size)))
    def project(transform):
        clip = transform @ grid
        check(np.isfinite(clip).all() and np.all(clip[3] > 0.), "Invalid probe depth")
        ndc = clip[:3] / clip[3]
        depth = np.abs((b-ndc[2]*d)/(ndc[2]*c-a))
        check(np.isfinite(depth).all() and np.all(depth > 0.), "Invalid linearization")
        return ndc, depth
    actual, actual_depth = project(value)
    expected, expected_depth = project(target)
    error = (actual_depth-expected_depth)/expected_depth
    # The shader uses the projected depth as its denominator. Here the
    # ideal plane supplies the previous depth. There is no real visibility
    # or viewport test in this arithmetic check.
    outside = np.abs(actual_depth-expected_depth) > np.maximum(.0005, .01*actual_depth)
    return dict(points=x.size, overOnePercent=int((np.abs(error) > .01).sum()),
                outsidePlaneTolerance=int(outside.sum()),
                centerRelative=float(error[len(error)//2]), peakRelative=float(np.max(np.abs(error))),
                peakXYpixels=float(np.max(np.hypot((actual[0]-expected[0])*1280, (actual[1]-expected[1])*720))))


def matrices(stamp, policy, frame):
    check(stamp["policy"] == policy and policy in POLICIES and stamp["frame"] == frame,
          "Foreign matrix observation")
    prev, current, inverse, ordinary, wide, used = [matrix(stamp[k]) for k in
                                                  ("previous","current","inverse","ordinary","wide","used")]
    depth = np.asarray(stamp["previousDepthProjection"], "<f4").astype(float)
    check(len(depth) == 4 and np.isfinite(depth).all() and not np.array_equal(prev, current),
          "Missing moving projection")
    check(np.max(abs(current @ inverse-np.eye(4))) < .002, "Invalid supplied inverse")
    reference = prev @ np.linalg.inv(current)
    check(np.max(abs(reference-wide)) < 1.e-7 and np.all(
          abs(prev @ inverse-ordinary) <= 8*np.finfo(np.float32).eps*(abs(prev) @ abs(inverse))+1.e-8) and
          np.array_equal(used, ordinary if policy == "ordinary" else wide), "Wrong matrix product or branch")
    return {str(depth_m): {k:depth_error(m, reference, depth, depth_m)
                           for k,m in (("ordinary",ordinary),("wide",wide))}
            for depth_m in (1, 2, 5, 10)}


def host_record(folder):
    proof = read(folder/"result.json")
    check(proof["schema"] == "RVX.RoomProjection.Host.v1" and
          Path(proof["image"]) == folder/"RoomProjection.exe" and
          proof["imageSHA256"] == sha(folder/"RoomProjection.exe") and proof["stock"] == sha(study.room.BIN/APP)
          and proof["mapSHA256"] == sha(folder/"RoomProjection.map") and
          all(sha(Path(p)) == h for p,h in proof["sources"].items()) and
          set(proof["objects"]) == {"SampleRunner","TAA","DiffuseGIHistory","RenderSubsystem"} and
          all(sha(Path(obj[k])) == obj[k+"SHA256"] for obj in proof["objects"].values()
              for k in ("source","generated","object")), "Unbound projection program")
    return proof


def launch(app, folder, backend, tick, arm, seed, policy, prior):
    folder.mkdir()
    mode = arm.split("-")[0]
    observe = mode == "move" and seed == SEEDS[0] and arm == "move"
    args = [str(app/APP), "--sample", "authored-living-room", "--backend", backend,
            "--cooked-shader-root", str(app/"Shaders"), "--pipeline", "deferred",
            "--render-path", "direct", "--quality", "high", "--view", "hero", "--frames", str(tick),
            "--capture-tick", str(tick), "--smoke", "--borderless-window",
            "--fixed-delta", "0.0166666666666667", "--wait-ready", "--ready-timeout-ms", "240000",
            "--ready-max-frames", "2400", "--width", "2560", "--height", "1440", "--screenshot",
            str(folder/"frame.ppm"), "--report", str(folder/"sample.json"), "--diagnostics", "--validation",
            "--showcase-profile", "cinematic", "--showcase-tour", "--room-gi", "--room-gi-ssr",
            "--room-gi-seed", str(seed), "--room-exposure-ev100", "1", "--exposure-qualification-probe"]
    run_id = folder.parent.name+"-"+folder.name
    settings = dict(RVX_VALIDATION_RUN_ID=run_id, RVX_VALIDATION_PRESET="win_x64_release",
                    RVX_VALIDATION_SOURCE_COMMIT=subprocess.check_output(["git", "rev-parse", "HEAD"],
                        creationflags=subprocess.CREATE_NO_WINDOW, text=True).strip(),
                    RVX_ROOM_CAMERA_MOTION=mode+str(tick), RVX_ROOM_TAA_PRECISION=policy)
    if observe:
        settings["RVX_ROOM_AGE_REPORT"] = str(folder/"age.json")
    write(folder/"command.json", dict(args=args, environment=settings))
    env = {k:v for k,v in os.environ.items() if not k.upper().startswith(("RVX_", "GTEST_"))}
    print("Launching", folder.name, flush=True)
    with (folder/"host.log").open("xb") as log:
        subprocess.run(args, cwd=folder, env={**env, **settings}, stdout=log, stderr=subprocess.STDOUT,
                       check=True, timeout=360, creationflags=subprocess.CREATE_NO_WINDOW)
    row = study.inspect(folder, app, backend, seed, mode, tick, run_id)
    check(row["controls"] == prior["controls"], "Changed camera, exposure, asset, or jitter")
    row.update(policy=policy, directory=folder.name, arm=arm)
    stamps = re.findall(r"^RVX_ROOM_PROJECTION (\{[^\r\n]+\})\r?$",
                        (folder/"host.log").read_text("utf8"), re.M)
    check(len(stamps) == int(observe) and all((folder/k).exists() == observe for k in ("age.bin","age.json")),
          "Unexpected matrix records or copy count")
    if observe:
        row["age"] = ages.analyze(folder, backend, tick, "base", mode)
        row["matrices"] = json.loads(stamps[0])
        row["errors"] = matrices(row["matrices"], policy, row["frame"])
    return row


def check_pair(root, tick, trials, previous):
    views = [rows[tick, SEEDS[0], "move"] for rows in trials]
    for key in ("previous", "current", "inverse", "ordinary", "wide", "previousDepthProjection"):
        check(views[0]["matrices"][key] == views[1]["matrices"][key],
              "The projection controls used different camera matrices")
    original, covered, support = reasons.reference_controls(previous, root_backend(previous), tick)
    actual = [reasons.lane(root/r["directory"]) for r in views]
    check(all(np.array_equal(v[:,:,1] >= .999, covered) for v in actual), "Receiver support changed between policies")
    old_age = actual[0][:,:,0]
    new_age = actual[1][:,:,0]
    check(np.array_equal(original, old_age), "The ordinary host no longer reproduces the source GI age")
    over = lambda a: int(np.count_nonzero(covered & (a > 1.)))
    return dict(fullyCovered=int(covered.sum()), ordinaryReused=over(old_age), wideReused=over(new_age),
                baseline=support, arithmetic=views[0]["errors"])


def root_backend(previous):
    backend = read(previous/"result.json")["backend"]
    check(backend in ("dx12", "vulkan"), "Unknown backend")
    return backend


def run(tag, backend, host, reference):
    root = path_for(tag)
    root.mkdir()
    rows, poses = [], []
    doc = dict(schema="RVX.Room.Projection.v1", status="invalid", qualified=False, backend=backend,
               host=host, reference=reference, captures=rows, poses=poses,
                scope="Same executable and stock shaders. Held-out stationary displays are fixed endpoint comparisons. "
                      "Seed 2603 repeats disable the readback. Their deltas bound combined probe and repeat drift. "
                      "Plane tolerance is arithmetic only. Actual rejection counts require the separate shader probe.")
    try:
        home = path_for(host)
        build = host_record(home)
        previous = path_for(reference)
        check(root_backend(previous) == backend, "Wrong prior readback")
        app, package, control_root, _ = ages.stage(root, backend, "base", build)
        prior = study.evidence(read(control_root/"result.json"), control_root)
        pins = {p:sha(p) for p in (home/"result.json", home/"RoomProjection.exe", previous/"result.json",
                control_root/"result.json", HERE/"precision_host.py", HERE/"AgeCapture.h", HERE/"age_host.py",
                HERE/"host.py", HERE/"ages.py", HERE/"quality.py", HERE/"study.py", HERE/"reasons.py",
                Path(__file__).resolve())}
        doc.update(package=package, limits=quality.LIMITS)
        tables = {p:{} for p in POLICIES}
        for tick in TICKS:
            schedules = [(s, "move", (POLICIES if i%2 == 0 else POLICIES[::-1])) for i,s in enumerate(SEEDS)]
            schedules += [(SEEDS[0], "hold", POLICIES[::-1]), (SEEDS[0], "move-repeat", POLICIES)]
            for seed, arm, order in schedules:
                key = (tick,seed,arm)
                for policy in order:
                    name = f"{tick}-{seed}-{arm}-{policy}"
                    row = launch(app, root/name, backend, tick, arm, seed, policy, prior[key])
                    rows.append(row)
                    tables[policy][key] = row
            ordinary, wide = (tables[p] for p in POLICIES)
            original = dict(ordinary)
            for s in SEEDS:
                original[tick,s,"hold"] = prior[tick,s,"hold"]

            def load(item):
                path = root/item["directory"] if "directory" in item else control_root/item["name"]
                return quality.luminance(path/"frame.ppm", item["files"]["frame.ppm"])

            camera = quality.report_pose(tick, original, wide, load)
            stats = check_pair(root, tick, [ordinary, wide], previous)
            work = max(abs(wide[k][col]-ordinary[k][col])/ordinary[k][col]
                       for k in ordinary if k[0] == tick for col in ("rays","hits"))
            drift = {}
            for arm in ("move","hold"):
                k = (tick,SEEDS[0],arm)
                drift[arm] = float(np.mean(np.abs(load(prior[k])-load(ordinary[k]))))
            intra = float(np.mean(np.abs(load(ordinary[tick,SEEDS[0],"hold"])-load(wide[tick,SEEDS[0],"hold"]))))
            controls = max(*camera["repeatMae"], intra, *drift.values()) <= quality.LIMITS["heldDrift"]
            score = dict(tick=tick, history=stats, camera=camera, maxRelativeWorkDifference=work,
                         priorDrift=drift, sameExeStaticDrift=intra, opticalControl=controls,
                         qualified=bool(camera["qualified"] and controls and work <= quality.LIMITS["workRelative"] and
                                        stats["wideReused"] > stats["ordinaryReused"]))
            poses.append(score)
            print("Tick",tick,stats["ordinaryReused"],"->",stats["wideReused"],"passed",score["qualified"],
                  [r["rejected"] for r in camera["scores"]],flush=True)

        check(len(rows) == 24 and len(poses) == 2 and files(app) == package and
              all(sha(p) == value for p,value in pins.items()) and
              all(files(root/r["directory"]) == r["files"] for r in rows), "Changed measurement or inputs")
        doc.update(status="measured", qualified=all(r["qualified"] for r in poses),
                   pins={p.relative_to(ROOT).as_posix():h for p,h in pins.items()})
    except Exception as exc:
        doc["error"] = f"{type(exc).__name__}: {exc}"
        raise
    finally:
        write(root/"result.json", doc)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--backend", choices=("dx12","vulkan"), required=True)
    parser.add_argument("--host", required=True)
    parser.add_argument("--reference", required=True)
    run(**vars(parser.parse_args()))
