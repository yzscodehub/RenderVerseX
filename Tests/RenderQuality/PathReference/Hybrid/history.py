"""Observe diffuse GI and presentation history separately at moving tick 120."""
import argparse
from collections import Counter
from hashlib import sha256
import os
from pathlib import Path
import re
import shutil
import subprocess
import traceback

import numpy as np
import alignment

import history_cook as diagnostic
import history_host as observer
import planes
import capture_series as capture
from capture_series import HOME, ROOT, STOCK, PACKAGE, digest, finish, read, require, verify, write_json

SCHEMA = "RVX.PathReference.HybridHistory.v1"
BASE = "move-120-2603-hybrid"
SEED, TICK = 2603, 120
REASONS = diagnostic.reasons
ARMS = ("control", "gi", "presentation")


def directory(tag):
    require(re.fullmatch("[a-z][a-z0-9-]{0,36}", tag), "Invalid input tag")
    path = HOME / tag
    require(path.resolve(strict=True) == path and path.is_dir(), "Redirected input")
    return path


def command(root, folder, app, backend, commit, age):
    require(backend in ("dx12", "vulkan") and re.fullmatch("[a-f0-9]{40}", commit), "Invalid replay identity")
    args = [str(app / observer.EXE), "--sample", "authored-living-room", "--backend", backend,
            "--cooked-shader-root", str(app / "Shaders"), "--pipeline", "deferred", "--render-path", "direct",
            "--quality", "high", "--view", "hero", "--smoke", "--borderless-window", "--frames", "120",
            "--capture-tick", "120", "--fixed-delta", "0.0166666666666667", "--wait-ready",
            "--ready-timeout-ms", "240000", "--ready-max-frames", "2400", "--width", "2560", "--height", "1440",
            "--screenshot", str(folder / "frame.ppm"), "--report", str(folder / "sample.json"),
            "--diagnostics", "--validation", "--showcase-profile", "cinematic", "--room-gi", "--room-gi-ssr",
            "--room-gi-seed", "2603", "--room-exposure-ev100", "1", "--exposure-qualification-probe", "--showcase-tour"]
    settings = dict(RVX_ROOM_RETRACE="copy", RVX_VALIDATION_PRESET="win_x64_release",
                    RVX_VALIDATION_RUN_ID=root.name+"-"+folder.name, RVX_VALIDATION_SOURCE_COMMIT=commit,
                    RVX_HYBRID_END="120")
    if age:
        settings["RVX_ROOM_AGE_REPORT"] = str(folder / "age.json")
    return dict(args=args, settings=settings)


def inputs(series, build, cook):
    old, binary, variants = (read(d / "result.json") for d in (series, build, cook))
    backend, pair, commit = old["backend"], old["shaders"], old["commit"]
    require(old["schema"] == capture.SCHEMA and old["passed"] is True and old["suite"] == "walk" and
            commit == subprocess.check_output(["git", "rev-parse", "HEAD"], text=True,
                                              creationflags=subprocess.CREATE_NO_WINDOW).strip(), "Stale walk")
    source = series / BASE
    row, = [r for r in old["runs"] if r["name"] == BASE]
    require((row["pose"], row["tick"], row["seed"], row["arm"]) == ("move", TICK, SEED, "hybrid") and
            read(source / "command.json") == command(series, source, series / "app", backend, commit, False),
            "Foreign walk command")
    package, stock, pins = diagnostic.inputs(pair, backend)
    require(variants["schema"] == diagnostic.SCHEMA and variants["passed"] is True and
            variants["pair"] == pair and variants["backend"] == backend and variants["stock"] == stock and
            tuple(variants["reasons"]) == diagnostic.REASONS and
            tuple(variants["presentation"]["labels"]) == diagnostic.LABELS, "Wrong diagnostic lineage")
    program = variants["program"]
    require(program in stock and variants["changed"] != variants["presentation"]["changed"], "Invalid TAA pair")
    packs = {"control": (package, stock)}
    for name, folder, arm in (("gi", cook, variants), ("presentation", cook / "Presentation", variants["presentation"])):
        diagnostic.check_package(stock, arm["shaders"], arm["changed"], program)
        require(digest(folder / "cooked" / program) == arm["shaders"][program] and
                diagnostic.inventory(folder / "Shaders") == arm["shaders"], "Diagnostic package drift")
        packs[name] = (folder / "Shaders", arm["shaders"])
    exe = build / observer.EXE
    require(binary["schema"] == observer.SCHEMA and Path(binary["image"]) == exe and
            exe.resolve(strict=True) == exe and binary["stock"] == digest(STOCK) and
            digest(exe) == binary["imageSHA256"] and
            set(map(Path, binary["sources"])) == set(observer.SOURCES), "Invalid history host")
    for relative, *_ in observer.UNITS:
        source = ROOT / relative
        unit = binary["objects"][source.stem]
        generated = build / (source.stem+".hybrid-age.cpp")
        require(Path(unit["source"]) == source and Path(unit["generated"]) == generated and
                generated.read_bytes() == observer.transform(source, source.read_text("utf-8-sig")).encode("utf8"),
                "Unverified history instrumentation")
        pins[source] = unit["sourceSHA256"]
        pins[generated] = unit["generatedSHA256"]
        pins[build / (source.stem+".hybrid-age.obj")] = unit["objectSHA256"]
    pins[exe.with_suffix(".map")] = binary["mapSHA256"]
    _, assets = capture.assets()
    require(all(old["pins"].get(str(p)) == h for p,h in assets.items()) and
            old["pins"][str(directory(pair) / "result.json")] == digest(directory(pair) / "result.json"),
            "Different walk package")
    for table in (old["pins"], variants["pins"], binary["sources"], assets):
        for name, value in table.items():
            path = ROOT / name
            require(path.is_relative_to(ROOT) and path.resolve(strict=True) == path and
                    pins.setdefault(path, value) == value, "Foreign or inconsistent input: "+str(path))
    for path in (series / "result.json", build / "result.json", cook / "result.json", exe, STOCK,
                 *STOCK.parent.glob("*.dll"), Path(__file__).resolve(), Path(planes.__file__), Path(alignment.__file__),
                 Path(capture.__file__), STOCK.parent / "Assets/Samples/renderverse-samples.json"):
        require(pins.setdefault(path, digest(path)) == digest(path), "Stale input: "+str(path))
    expected = {f"{pose}-{tick}-{seed}-{arm}" for pose,tick in capture.SUITES["walk"]
                for seed in capture.SEEDS for arm in capture.cook.MODES}
    require(len(old["runs"]) == len(expected) and {r["name"] for r in old["runs"]} == expected,
            "Incomplete walk inventory")
    for r in old["runs"]:
        folder = series / r["name"]
        require(folder.resolve(strict=True) == folder and finish.inventory(folder) == r["files"], "Stale walk capture")
    for file, value in row["files"].items():
        pins[series / BASE / file] = value
    for path, value in binary["inputs"].items():
        require(Path(path).is_absolute() and pins.setdefault(Path(path), value) == value, "Inconsistent host dependency")
    verify(pins)
    return backend, commit, row, exe, packs, pins


def inspect(folder, app, backend, cmd, age):
    log = (folder / "host.log").read_text(encoding="utf8", errors="replace")
    require(read(folder / "command.json") == cmd and re.findall(r"Selected GPU: ([^\r\n]+)", log) == [finish.compare.TARGET]
            and not re.search(r"\[(?:error|critical)\]", log, re.I), "Command, hardware or log mismatch")
    doc = read(folder / "sample.json")
    d, receipt = doc["renderDiagnostics"], doc["visualContractReceipt"]
    e, frame = receipt["renderExecutionReceipt"], doc["presentedFrameSequence"]
    pp = d["postProcessActualExecution"]
    require(doc["pass"] and doc["sampleName"] == capture.SCENE and doc["showcaseProfile"] == "cinematic" and
            doc["requestedBackend"] == doc["backend"] == backend and doc["showcaseTour"] and
            (doc["width"], doc["height"]) == (2560,1440) and doc["quality"] == "high" and
            doc["actualRenderPath"] == doc["requestedRenderPath"] == "direct" and not doc["fallbackReasons"] and
            doc["validationRunId"] == cmd["settings"]["RVX_VALIDATION_RUN_ID"] and doc["assetLoaded"] and
            Path(doc["assetRoot"]) == app / "Assets/AuthoredLivingRoomCooked" and
            Path(doc["runtimeComposition"]["cookedShaderRoot"]) == app / "Shaders" and
            not doc["runtimeComposition"]["sourceShaderFallbackEnabled"] and receipt["satisfied"] and
            receipt["manifestContentSha256"] == digest(PACKAGE / "renderverse-samples.json") and
            receipt["cameraBookmarkId"] == "hero" and receipt["deterministicSeed"] == SEED and
            receipt["captureTick"] == TICK and frame == receipt["captureCarryingFrameSequence"] ==
            e["frameIdentity"]["frameSequence"] and e["presented"] and e["executionSucceeded"] and
            len(doc["assets"]) == 2 and all(a["verified"] for a in doc["assets"]), "Unbound capture")
    require(all(d["nativeValidation"+k] for k in ("Available","Enabled","ReadComplete")) and
            not any(d["nativeValidation"+k+"Count"] for k in ("Warning","Error","Corruption")) and
            d["diffuseGIFrameSequence"] == d["diffuseGIHistoryFrameSequence"] == frame and d["diffuseGICompleted"] and
            d["diffuseGIHistorySampled"] and d["diffuseGIHistoryCommitted"] and
            0 < d["diffuseGIHits"] <= d["diffuseGIRays"] and not d["diffuseGIInvalidSamples"] and
            not d["renderSceneLightCount"] and not d["renderSceneValueLightCount"], "Native or GI mismatch")
    finish.check_local(d, frame, True)
    REASONS.quality.bind_frame(pp, frame)
    require(pp["targetEV100"] == pp["adaptedEV100"] == 1 and pp["taaExecuted"] and pp["historySampled"] and
            pp["historyCommitted"] and not pp["historyResetReasons"], "Presentation history unavailable")
    passes = [p for f in e["features"] for p in f["graphPassNames"]]
    require(all(f["selected"] and not f["fallbackUsed"] and f["executedGraphPassCount"] ==
                f["graphPassCount"] == len(f["graphPassNames"]) for f in e["features"]) and
            [p for p in passes if p in capture.REQUIRED] == capture.REQUIRED and
            passes.count("DiffuseGITemporalResolve") == passes.count("TAAResolve") == 1 and
            finish.compare.ssr_trace(d, doc["enabledFeatures"], Counter(passes), frame, True)["hiZMipCount"] == 12,
            "Incomplete render graph")
    controls = dict(**finish.compare.exposure(pp), camera=capture.camera(folder, frame, TICK, SEED, "move", log),
                    primaryRays=d["diffuseGIRays"], primaryHits=d["diffuseGIHits"])
    rows = list(capture.CAMERA.iter_unpack((folder / "camera.bin").read_bytes()))
    end, = [i+1 for i,r in enumerate(rows) if r[0] == frame]
    trajectory = sha256(b"".join(capture.CAMERA.pack(*r)[8:] for r in rows[end-TICK:end])).hexdigest()
    header, fields = planes._decode(folder)
    counters = planes._counters(header, log, frame, "hybrid")
    planes._routes(fields)
    planes._composition("hybrid", fields)
    identity = dict(trajectory=trajectory, view=e["viewIdentity"], controls=controls,
                    assets=[a["observedContentIdentity"]["digest"] for a in doc["assets"]],
                    counts=list(header[3:]), passes=[p for p in passes if p != "RoomAgeReadback"])
    record = dict(frame=frame, counts=counters, controls=controls, files=finish.inventory(folder))
    require(all((folder / f).is_file() == age for f in ("age.json", "age.bin")), "Unexpected observation files")
    if age:
        stamp = read(folder / "age.json")
        REASONS.ages.check_stamp(stamp, doc, "move", backend, TICK)
        require((stamp["frame"], stamp["request"], stamp["completion"]) == header[:3] and
                (folder / "age.bin").stat().st_size == stamp["bytes"] and digest(folder / "age.bin") == stamp["sha256"],
                "History and stage readbacks not from one submission")
        record["stamp"] = stamp
    return record, identity, fields


def region_counts(labels, gi, eligible):
    depth = gi == diagnostic.REASONS.index("depthMismatch")
    def counts(result, mismatch):
        frequencies = np.bincount(result.ravel(), minlength=3)
        require(len(frequencies) == 3 and result.size > 0, "Invalid presentation region")
        return dict(zip(diagnostic.LABELS, map(int, frequencies), strict=True),
                    pixels=int(result.size), rejected=int((result != 0).sum()),
                    giDepthMismatch=int(mismatch.sum()), rejectedAndGiDepthMismatch=int(((result != 0) & mismatch).sum()),
                    depthOrViewportAndGiDepthMismatch=int(((result == 1) & mismatch).sum()))
    grid, subset = labels[2::4,2::4], depth[2::4,2::4]
    require(labels.shape == gi.shape and eligible.shape == grid.shape and eligible.dtype == np.bool_, "Unaligned grid")
    return dict(full=counts(labels, depth), grid=counts(grid, subset),
                eligible=counts(grid[eligible], subset[eligible]), ineligible=counts(grid[~eligible], subset[~eligible]))


def launch(root, name, backend, commit, exe, package, shaders):
    folder, app = root / name, root / (name+"-app")
    folder.mkdir()
    files = finish.room.stage(app, package)
    require(files[observer.EXE] == digest(STOCK) and diagnostic.inventory(app / "Shaders") == shaders,
            "Unbound private stage")
    _, assets = capture.assets()
    require(all(files["Assets/AuthoredLivingRoomCooked/"+p.relative_to(PACKAGE).as_posix()] == h
                for p,h in assets.items()), "Staged Cooked input changed")
    shutil.copyfile(exe, app / observer.EXE)
    files[observer.EXE] = digest(exe)
    require(finish.inventory(app) == files, "Changed stage")
    age = name != "presentation"
    cmd = command(root, folder, app, backend, commit, age)
    write_json(folder / "command.json", cmd)
    env = {k:v for k,v in os.environ.items() if not k.upper().startswith(("RVX_", "GTEST_"))}
    print("Capturing", name, backend, flush=True)
    with (folder / "host.log").open("xb") as out:
        subprocess.run(cmd["args"], cwd=folder, stdout=out, stderr=subprocess.STDOUT,
                       env={**env, **cmd["settings"]}, creationflags=subprocess.CREATE_NO_WINDOW,
                       timeout=420, check=True)
    require(finish.inventory(app) == files, "Changed private stage after capture")
    return inspect(folder, app, backend, cmd, age)


def run(tag, series, build, diagnostic_tag):
    root = capture.destination(tag)
    root.mkdir()
    report = dict(schema=SCHEMA, passed=False, series=series, build=build, diagnostic=diagnostic_tag, runs={})
    try:
        origin = directory(series)
        backend, commit, row, exe, packs, pins = inputs(origin, directory(build), directory(diagnostic_tag))
        report.update(backend=backend, commit=commit, pins={str(p):h for p,h in pins.items()})
        folder, app = origin / BASE, origin / "app"
        original, identity, fields = inspect(folder, app, backend, command(origin, folder, app, backend, commit, False), False)
        require(row["controls"] == identity["controls"] and row["counts"] == identity["counts"][:17] and
                row["frame"] == original["frame"], "Original walk identity changed")
        report["reference"] = identity
        beauty = finish.pixels(folder / "frame.ppm")
        for name in ARMS:
            record, actual, observed = launch(root, name, backend, commit, exe, *packs[name])
            report["runs"][name] = record
            require(all(actual[k]==identity[k] for k in ("trajectory","view","assets","passes")),
                    "Changed replay trajectory, view, assets or graph: "+name)
            drift = record["repeat"] = alignment.controls(identity["controls"],actual["controls"])
            drift.update(alignment.paired(fields,observed))
            for k in ("traced","output"):
                drift[k] = alignment.signal(fields[k],observed[k])
            for i,k in ((8,"rays"),(9,"hits")):
                drift[k] = abs(actual["counts"][i]/identity["counts"][i]-1)
                require(drift[k]<=.001,"Different secondary workload")
            rgb = finish.pixels(root / name / "frame.ppm")
            if name != "presentation":
                record["rgbMae"] = float(np.abs(rgb.astype(np.int16)-beauty).mean())
                require(record["rgbMae"] <= .10, "RGB8 drift: "+name)
                if name == "gi":
                    control = finish.pixels(root / "control/frame.ppm")
                    record["controlRgbMae"] = float(np.abs(rgb.astype(np.int16)-control).mean())
                    require(record["controlRgbMae"] <= .10, "GI diagnostic changed display RGB8")
            else:
                labels = diagnostic.classify_presentation(rgb)
        base, values = (REASONS.lane(root / n) for n in ("control", "gi"))
        mass, coverage = base[...,0], base[...,1]
        dist = REASONS.ages.distribution(mass, coverage, 8)
        # Test every label against the mass committed by its OWN invocation.
        # Count any observer/control drift separately, as with the HDR signals.
        drift = dict(mass=int(np.count_nonzero(values[...,0]!=mass)),
                     coverage=int(np.count_nonzero((values[...,1]!=1)!=(coverage>=.999))))
        require(max(drift.values())<=.001*mass.size,"Different diagnostic receiver history")
        committed, labelsGI = values[...,0], values[...,1]
        require(np.isfinite(values).all() and np.all((committed >= 1) & (committed <= 8)) and
                np.all((labelsGI >= 0) & (labelsGI < len(diagnostic.REASONS)) &
                       (labelsGI == np.floor(labelsGI))) and not np.any(labelsGI == 14) and
                np.array_equal(labelsGI == 0, committed > 1),
                "Reported GI rejection and committed accumulation disagree")
        freqs = np.bincount(labelsGI[labelsGI != 1].astype(np.int32), minlength=len(diagnostic.REASONS))
        counts = {key:int(n) for key,n in zip(diagnostic.REASONS, freqs, strict=True)}
        require(abs(sum(counts.values())-dist["full"])<=drift["coverage"] and dist["full"]>1000000,
                "Insufficient covered GI receivers")
        report["gi"] = dict(distribution=dist, reasons=counts, replayDifferences=drift)
        report["regions"] = region_counts(labels, values[...,1], fields["eligible"])
        require(report["regions"]["full"]["accepted"] and report["regions"]["full"]["rejected"],
                "No presentation label contrast")
        verify(pins)
        require(all(finish.inventory(root / name) == row["files"] for name,row in report["runs"].items()),
                "Capture files changed")
        report["passed"] = True
        print(backend, report["regions"], flush=True)
    except Exception as exc:
        report["failure"] = f"{type(exc).__name__}: {exc}"
        (root / "failure.log").write_text(traceback.format_exc(), encoding="utf8")
        raise
    finally:
        write_json(root / "result.json", report)


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("tag")
    for opt in ("series", "build"):
        cli.add_argument("--"+opt, required=True)
    cli.add_argument("--diagnostic", dest="diagnostic_tag", required=True)
    run(**vars(cli.parse_args()))
