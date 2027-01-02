"""Read committed GI age and coverage at the same moving and frozen 2K receiver grid."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess

import numpy as np

import quality
import study
from study import HERE, ROOT, HOME, APP, TICKS, check, files, path_for, read, room, sha, write

CONTROL = {"dx12": "motion-recheck-dx12", "vulkan": "motion-base-vulkan"}
SEED = 2603
VARIANTS = (("base", "hold"), ("base", "move"), ("long", "move"))
ORDER = ("off", "on", "repeat")
LIMIT = .10


def check_stamp(stamp, doc, mode, backend, tick):
    v = doc["visualContractReceipt"]
    e = v["renderExecutionReceipt"]
    identity = e["frameIdentity"]
    view = e["viewIdentity"]
    pp = doc["renderDiagnostics"]["postProcessActualExecution"]
    frame = doc["presentedFrameSequence"]
    quality.bind_frame(pp, frame)
    check(stamp["schema"] == "RVX.RoomAge.Capture.v1" and stamp["backend"] == backend and
          stamp["mode"] == ("CameraMotion" if mode == "move" else "StaticGrid") and
          (stamp["width"], stamp["height"], stamp["rowBytes"], stamp["bytes"], stamp["format"]) ==
          (2560, 1440, 10240, 14745600, "RG16_FLOAT"), "Wrong GI owner mode or output format")
    check(all(stamp[key] is True for key in ("historySampled", "historyCommitted", "presented", "completed"))
          and stamp["writeIndex"] in (0, 1) and stamp["writeIndex"] == stamp["committedIndex"] and
          stamp["domain"] == "graphics" and
          all(type(stamp[key]) is int and stamp[key] > 0 for key in ("request", "graph", "recordingGeneration", "completion")),
          "Missing commit, graph identity, or completed copy")
    check(stamp["frame"] == identity["frameSequence"] == frame == v["captureCarryingFrameSequence"] and
          stamp["tick"] + 1 == tick == v["captureTick"] and stamp["seed"] == v["deterministicSeed"] == SEED and
          all(stamp[k] == identity[k] for k in ("sceneRevision","surfaceGeneration","configurationRevision")) and
          all(stamp[k] == view[k] for k in ("sceneRuntimeId","cameraEntityPacked","subViewIndex","role")) and
          view["role"] == "main" and view["subViewIndex"] == 0 and
          stamp["exposureStateContentHash"] == stamp["producerExposureHash"] != 0 and
          stamp["presentationExposureHash"] == pp["exposureStateContentHash"] != 0,
          "Stale frame, exposure, view or submitted camera")
    for key in ("currentJitterPixels", "previousJitterPixels"):
        check(len(stamp[key]) == len(pp[key]) == 2 and np.allclose(stamp[key], pp[key], atol=1.e-6, rtol=0.),
              "Mismatched jitter")


def distribution(age, coverage, cap):
    check(age.shape == coverage.shape and np.isfinite(age).all() and np.isfinite(coverage).all() and
          np.all((age >= 1.) & (age <= cap)) and np.all((coverage >= 0.) & (coverage <= 1.001)),
          "Nonfinite or invalid history mass or coverage")
    subset = age[coverage >= .999]
    check(subset.size > 0, "No fully covered samples")
    keys, counts = np.unique(subset, return_counts=True)
    histogram = {str(float(k)): int(n) for k, n in zip(keys, counts, strict=True)}
    return dict(full=int(subset.size), partial=int(age.size-subset.size),
                mean=float(np.mean(subset, dtype=np.float64)), median=float(np.median(subset)),
                p95=float(np.percentile(subset, 95)), peak=float(np.max(subset)), histogram=histogram,
                atOne=int((subset == 1).sum()), overOne=int((subset > 1).sum()),
                atLeastFour=int((subset >= 4).sum()), atLeastEight=int((subset >= 8).sum()),
                overEight=int((subset > 8).sum()))


def analyze(folder, backend, tick, variant, mode):
    binary = folder/"age.bin"
    stamp = read(folder/"age.json")
    sample = read(folder/"sample.json")
    check_stamp(stamp, sample, mode, backend, tick)
    check(binary.stat().st_size == stamp["bytes"] and sha(binary) == stamp["sha256"], "Stale GI age bytes")
    fields = np.fromfile(binary, "<f2").reshape(1440, 2560, 2).astype(np.float32)
    cap = 256 if mode == "hold" else 32 if variant == "long" else 8
    metrics = distribution(fields[:, :, 0], fields[:, :, 1], cap)
    check(metrics["full"] > 1000000, "Insufficient covered pixels to diagnose the room")
    return dict(stamp=stamp, metrics=metrics)


def stage(root, backend, variant, build):
    folder = path_for(CONTROL[backend] if variant == "base" else "motion-long-"+backend)
    original = read(folder/"result.json")
    check(original["status"] == "measured" and original["backend"] == backend and
          original["baseline"] is (variant == "base") and files(folder/"app") == original["package"],
          "Unverified moving camera reference")
    if variant == "long":
        validation = read(HOME/("motion-long-"+backend+"-audit")/"result.json")
        check(validation["status"] == "measured" and validation["variant"] == "long" and
              validation["pins"][(folder/"result.json").relative_to(ROOT).as_posix()] == sha(folder/"result.json"),
              "Wrong high-cap reference")
    app = root/variant
    shutil.copytree(folder/"app", app)
    shutil.copyfile(Path(build["image"]), app/APP)
    mounted = files(app)
    check(mounted[APP] == build["imageSHA256"] and mounted.keys() == original["package"].keys() and
          [k for k in mounted if mounted[k] != original["package"][k]] == [APP], "Unexpected asset or shader change")
    selected = {}
    for row in original["captures"]:
        if row["seed"] == SEED and row["arm"] in study.MODES:
            check(files(folder/row["name"]) == row["files"], "Missing prior optical control")
            selected[row["tick"], row["mode"]] = row
    return app, mounted, folder, selected


def run_child(root, app, ref, folder, record, backend, order):
    folder.mkdir()
    tick, mode = record["tick"], record["mode"]
    previous = ref/record["name"]
    spec = read(previous/"command.json")
    original = spec["args"]
    check(original[0] == str(ref/"app"/APP) and "--smoke" in original and "--borderless-window" in original and
          original[original.index("--backend")+1] == backend and
          original[original.index("--frames")+1] == str(tick) and
          spec["environment"]["RVX_ROOM_CAMERA_MOTION"] == mode+str(tick), "Different route or host")
    args = [str(app/APP)]+original[1:]
    for key, old, new in (("--report", previous/"sample.json", folder/"sample.json"),
                          ("--screenshot", previous/"frame.ppm", folder/"frame.ppm"),
                          ("--cooked-shader-root", ref/"app/Shaders", app/"Shaders")):
        i = args.index(key)+1
        check(args[i] == str(old), "Unexpected control argument path")
        args[i] = str(new)
    run_id = root.name+"-"+folder.name
    settings = {k:v for k,v in spec["environment"].items() if k in
                ("RVX_ROOM_CAMERA_MOTION", "RVX_VALIDATION_PRESET", "RVX_VALIDATION_SOURCE_COMMIT")}
    settings["RVX_VALIDATION_RUN_ID"] = run_id
    if order == "on":
        settings["RVX_ROOM_AGE_REPORT"] = str(folder/"age.json")
    env = {k:v for k,v in os.environ.items() if not k.upper().startswith(("RVX_", "GTEST_"))}
    write(folder/"command.json", dict(args=args, environment=settings))
    print("Launching", folder.name, flush=True)
    with (folder/"host.log").open("xb") as output:
        subprocess.run(args, cwd=folder, env={**env, **settings}, check=True, creationflags=subprocess.CREATE_NO_WINDOW,
                       timeout=360, stdout=output, stderr=subprocess.STDOUT)
    row = study.inspect(folder, app, backend, SEED, mode, tick, run_id)
    check(row["controls"] == record["controls"], "Camera, jitter, scene or exposure changed during readback")
    doc = read(folder/"sample.json")
    quality.bind_frame(doc["renderDiagnostics"]["postProcessActualExecution"], row["frame"])
    for file in ("age.json", "age.bin"):
        check((folder/file).is_file() == (order == "on"), "Readback observer escaped its designated arm")
    return row


def compare_images(paths):
    def load(p):
        return quality.luminance(p, sha(p))
    old, off, on, repeat = [load(p) for p in paths]
    mae = lambda a, b: float(np.abs(a-b).mean())
    return dict(repeat=mae(off, repeat), observer=mae(off, on), original=mae(off, old),
                identicalObserver=sha(paths[1]) == sha(paths[2]), identicalOriginal=sha(paths[0]) == sha(paths[1]))


def verify_host(folder):
    build = read(folder/"result.json")
    check(build["schema"] == "RVX.RoomAge.Host.v1" and Path(build["image"]) == folder/"RoomAge.exe" and
          build["stock"] == sha(room.BIN/APP) and build["imageSHA256"] == sha(folder/"RoomAge.exe") and
          build["mapSHA256"] == sha(folder/"RoomAge.map") and
          all(sha(Path(p)) == h for p,h in build["sources"].items()), "Unexpected age host")
    check(set(build["objects"]) == {"SampleRunner","TAA","DiffuseGIHistory","RenderSubsystem"} and
          all(sha(Path(record[key])) == record[key+"SHA256"] for record in build["objects"].values()
              for key in ("source","generated","object")), "Instrumented translation unit drift")
    return build


def main(tag, backend, host):
    root = path_for(tag)
    root.mkdir()
    doc = dict(schema="RVX.Room.MotionAgeStudy.v1", status="invalid", qualified=False, backend=backend,
               images=[], probes=[], packages={}, order=ORDER,
               scope="History mass in the committed GI target. Full coverage is current alpha >= 0.999. "
                     "A mass of one alone does not identify why a sample was rejected.")
    try:
        folder = path_for(host)
        build = verify_host(folder)
        pins = {p:sha(p) for p in (folder/"result.json", folder/"RoomAge.exe", HERE/"age_host.py",
                HERE/"AgeCapture.h", HERE/"study.py", HERE/"quality.py", Path(__file__).resolve())}
        staged = {}
        for variant, mode in VARIANTS:
            if variant not in staged:
                staged[variant] = stage(root, backend, variant, build)
            app, mounted, ref, controls = staged[variant]
            doc["packages"][variant] = mounted
            pins[ref/"result.json"] = sha(ref/"result.json")
            for tick in TICKS:
                control = controls[tick, mode]
                original = ref/control["name"]/"frame.ppm"
                pins[original] = control["files"]["frame.ppm"]
                images = [original]
                work = []
                for order in ORDER:
                    current = root/f"{variant}-{mode}-{tick}-{order}"
                    row = run_child(root, app, ref, current, control, backend, order)
                    row["directory"] = current.name
                    doc["images"].append(row)
                    work.extend(abs(row[k]-control[k])/control[k] for k in ("rays","hits"))
                    if order == "on":
                        probe = analyze(current, backend, tick, variant, mode)
                    images.append(current/"frame.ppm")
                drift = compare_images(images)
                valid = (drift["observer"] <= max(LIMIT, 2*drift["repeat"]) and
                         drift["original"] <= max(LIMIT, 2*drift["repeat"]) and max(work) <= .001)
                probe.update(variant=variant, mode=mode, tick=tick, drift=drift,
                             maxRelativeWorkDifference=max(work), qualified=valid)
                doc["probes"].append(probe)
                print(variant, mode, tick, "mean", probe["metrics"]["mean"], "bound", valid, flush=True)
        check(len(doc["images"]) == len(ORDER)*len(TICKS)*len(VARIANTS) and
              all(files(root/v) == item[1] for v,item in staged.items()) and
              all(files(root/row["directory"]) == row["files"] for row in doc["images"]) and
              all(sha(p) == value for p,value in pins.items()), "Incomplete or changed probe data")
        doc.update(status="measured", qualified=all(row["qualified"] for row in doc["probes"]),
                   pins={p.relative_to(ROOT).as_posix(): value for p,value in pins.items()})
    except Exception as error:
        doc["error"] = f"{type(error).__name__}: {error}"
        raise
    finally:
        write(root/"result.json", doc)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--backend", choices=("dx12","vulkan"), required=True)
    parser.add_argument("--host", required=True)
    main(**vars(parser.parse_args()))
