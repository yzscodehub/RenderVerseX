"""Compare isolated GI reconstructions at the authored room's 20-frame settle point."""
import argparse
import json
from pathlib import Path
import re
import shutil
import struct
import subprocess
import time

import numpy as np

from lights import delta, measure
from probes import COOK, HERE, HOME, SOURCE, patch, sections, verify
from room import ROOT, SEEDS, check, sha, stage, write


VARIANTS = {"broad": 1, "adaptive": 2, "age": 3, "early": 4}
MODES = ("both", "moved", "jump", "sweep", "settle")
WIDTH, HEIGHT = 2560, 1440
SPATIAL = "RayTracing/DiffuseGISpatial.hlsl"
TEMPORAL = "PostProcess/TAA.hlsl"
THRESHOLDS = {
    "counterRelativeTolerance": 0.001,
    "changedBlueThreshold8Bit": 8,
    "staticHighContrastLumaThreshold8Bit": 8,
    "staticChannelMaeLimit8Bit": 1.0,
    "staticLumaMeanBiasLimit8Bit": 0.5,
    "staticHighContrastLumaMaeLimit8Bit": 2.0,
    "staticHighContrastGradientRatio": [0.90, 1.10],
    "lateBlueMaeSlack8Bit": 0.05,
    "highContrastMaeSlack8Bit": 0.1,
    "historyResetMaeLimit8Bit": 0.05,
}


def files(directory):
    return {p.relative_to(directory).as_posix(): sha(p) for p in directory.rglob("*") if p.is_file()}


def cook(run, variant):
    snapshot = run/"source"
    source_inventory = files(SOURCE)
    shutil.copytree(SOURCE, snapshot)
    check(files(snapshot) == source_inventory, "Shader source changed during staging")
    temporal = variant in ("age", "early")
    program = TEMPORAL if temporal else SPATIAL
    shader = snapshot/program
    include = shader.with_name("ResponseHistory.hlsli" if temporal else "ResponseSpatial.hlsli")
    check(not include.exists(), "Experiment would shadow a production file")
    shutil.copyfile(HERE/include.name, include)
    if temporal:
        patch(shader, "struct TAAResolveOutput", f'#define RVX_RECOVER_RADIAL {int(variant == "early")}\n'
              '#include "ResponseHistory.hlsli"\nstruct TAAResolveOutput')
        patch(shader, "    float stochasticCount = 1.0;", """    float stochasticCount = 1.0;
    float giExposure = 0.0;""")
        patch(shader, "            const bool accepted = stationaryReceiverMatches || movingFootprintMatches;",
              """            const bool accepted = stationaryReceiverMatches || movingFootprintMatches;
            if (staticGI && stationaryReceiverMatches && currentSample.a >= 0.999 &&
                all(isfinite(historySample)) && all(isfinite(currentSample)) && all(historySample.rgb >= 0.0))
                giExposure = historyRescale;""")
        patch(shader, "    TAAResolveOutput output;", """    [branch] if (giExposure > 0.0)
        resolved = RVXReconstructYoungGI(pixel, extent, resolved, currentDepth, stochasticCount, giExposure);
    TAAResolveOutput output;""")
    else:
        patch(shader, "[numthreads(8,8,1)]\nvoid CSMain(uint3 id:SV_DispatchThreadID)",
              "void RVXReferenceSpatial(uint3 id)")
        with shader.open("a", encoding="utf-8") as stream:
            stream.write(f'\n#define RVX_RESPONSE_VARIANT {VARIANTS[variant]}\n#include "{include.name}"\n')

    cooked = run/"cooked"
    args = [COOK, "--source", snapshot, "--output", cooked, "--shader-catalog",
            snapshot/"Programs.rvxshadercatalog.json", "--shader-backend", "Vulkan", "--fail-on-errors"]
    write(run/"cook-command.json", [str(arg) for arg in args])
    tracked = [COOK, shader, include, HERE/include.name, HERE/"response.py",
               HERE/"room.py", HERE/"lights.py", HERE/"probes.py"]
    pinned_sources = {p.relative_to(ROOT).as_posix(): sha(p) for p in tracked}
    compile_inputs = files(snapshot)
    with (run/"cook.log").open("xb") as log:
        subprocess.run(args, cwd=run, stdout=log, stderr=subprocess.STDOUT, check=True, timeout=600)
    check(files(snapshot) == compile_inputs, "Compile inputs changed during cook")

    baseline = stage(run/"baseline")
    check(stage(run/"candidate") == baseline, "Different host, assets or initial shader packages")
    normal_root = run/"baseline/Shaders/Vulkan"
    cooked_root = cooked/"Vulkan"
    programs = {p.name for p in normal_root.glob("*.rvxshader")}
    check(programs and programs == {p.name for p in cooked_root.glob("*.rvxshader")},
          "Cooked shader program inventory changed")
    changed = {}
    for name in sorted(programs):
        a, b = sections(normal_root/name), sections(cooked_root/name)
        check(a[:2] == b[:2] and a[3] == b[3], "Shader identity, permutation or reflection changed: "+name)
        if a[2] != b[2]:
            size, = struct.unpack_from("<I", a[0])
            changed[name] = a[0][4:4+size].decode("utf-8")
    check(list(changed.values()) == [program], f"Expected exactly one different SPIR-V program, got {changed}")
    name = next(iter(changed))
    shader_path = f"Shaders/Vulkan/{name}"
    shutil.copyfile(cooked_root/name, run/"candidate"/shader_path)
    candidate = files(run/"candidate")
    check(set(candidate) == set(baseline) and
          {key for key, value in baseline.items() if candidate[key] != value} == {shader_path},
          "Unrelated executable, asset or shader changes in isolated package")
    pins = dict(binaries={"baseline": baseline, "candidate": candidate},
                changes=changed, sources=pinned_sources, originalShaderSources=source_inventory,
                compileInputs=compile_inputs)
    write(run/"inputs.json", pins)
    return pins


def captured(run, arm, seed, mode, tag, controls, evidence, *, layers=False, backend="vulkan", samples=None,
             shared=False):
    directory = run/f"{seed}-{arm}-{tag}"
    host = run/("baseline" if shared else arm)
    started = time.monotonic()
    actual, record, image = measure(host, directory, seed, "history", mode, layers=layers, backend=backend,
                                    samples=samples)
    report = json.loads((directory/"report.json").read_bytes())
    runtime = report["runtimeComposition"]
    check(runtime["qualifiedCookedShaderProvider"] and not runtime["sourceShaderFallbackEnabled"] and
          Path(runtime["cookedShaderRoot"]).resolve() == (host/"Shaders").resolve(),
          "Host did not consume its isolated shader package")
    receipt = report["visualContractReceipt"]
    execution = receipt["renderExecutionReceipt"]
    check(execution["succeeded"] and execution["presented"] and execution["backend"] == backend and
          execution["frameIdentity"]["frameSequence"] == record["frame"] and
          (receipt["fixedTimeNumerator"], receipt["fixedTimeDenominator"]) == (1, 60),
          "Capture or execution receipt identity drift")
    work = {name for feature in execution["features"] for name in feature["graphPassNames"]}
    check({"RayTracedDiffuseGI", "DiffuseGISpatial1", "DiffuseGISpatial2", "DiffuseGITemporalResolve"} <= work,
          "GI binding or spatial pass missing from the observed graph")
    extra = {"DiffuseGIPointSpatial1", "DiffuseGIPointSpatial2", "DiffuseGIEnvironmentResolve"}
    check(extra <= work if layers else not extra.intersection(work), "Unexpected layered GI graph")
    updates = {"jump": 1, "sweep": 40, "settle": 40}.get(mode)
    if updates is not None:
        check(f"GI motion tick=120 blue light updates={updates}" in report["resourceDiagnostics"],
              "Incorrect number of ECS light updates")
    check(record["historySampled"] == (mode != "jump") and record["historyCommitted"],
          "Unexpected history state on light transition")
    # Scene revision is reported separately to retain legitimate light motion.
    revision = actual.pop("sceneRevision")
    actual.update(fixedTime=[1, 60], camera=receipt["captureCameraEntityPacked"],
                  surfaceGeneration=receipt["captureSurfaceGeneration"])
    if controls:
        check(actual == controls, "Camera, jitter, surface, exposure or adapter drift")
    else:
        controls.update(actual)
    record.update(sceneRevision=revision, elapsedCaptureWallSeconds=time.monotonic()-started,
                  captureTick=120, motionUpdates=updates,
                  stableFrames={"jump": 0, "sweep": 20, "settle": 60}.get(mode),
                  spatialPasses=sorted(work & {"DiffuseGISpatial1", "DiffuseGISpatial2"}))
    evidence.append(dict(record, arm=arm, host=host.name, tag=tag, directory=directory.name))
    return record, image


def counters(reference, record):
    for key in ("rays", "hits", "emitted", "visible"):
        check(abs(reference[key]-record[key]) <= THRESHOLDS["counterRelativeTolerance"]*reference[key],
              f"Unexpected transport drift in {key}")


def static_detail(reference, candidate):
    weights = np.array([0.2126, 0.7152, 0.0722], dtype=np.float32)
    a, b = [(frame @ weights).reshape(HEIGHT, WIDTH) for frame in (reference, candidate)]
    difference = b-a
    dx = np.abs(np.diff(a, axis=1))
    dy = np.abs(np.diff(a, axis=0))
    x_edges = dx >= THRESHOLDS["staticHighContrastLumaThreshold8Bit"]
    y_edges = dy >= THRESHOLDS["staticHighContrastLumaThreshold8Bit"]
    edges = np.zeros(a.shape, dtype=bool)
    edges[:, :-1] |= x_edges
    edges[:, 1:] |= x_edges
    edges[:-1, :] |= y_edges
    edges[1:, :] |= y_edges
    check(edges.any(), "No high-contrast pixels in the shared reference")
    edge_signal = dx[x_edges].sum(dtype=np.float64)+dy[y_edges].sum(dtype=np.float64)
    observed_signal = (np.abs(np.diff(b, axis=1))[x_edges].sum(dtype=np.float64) +
                       np.abs(np.diff(b, axis=0))[y_edges].sum(dtype=np.float64))
    return dict(rgb=delta(candidate, reference), lumaMae=float(np.abs(difference).mean()),
                lumaMeanBias=float(difference.mean(dtype=np.float64)),
                highContrastPixels=int(edges.sum()), highContrastRGB=delta(candidate[edges.ravel()],
                                                                           reference[edges.ravel()]),
                highContrastLumaMae=float(np.abs(difference[edges]).mean()),
                highContrastGradientRatio=float(observed_signal/edge_signal))


def run_seed(run, seed, index, controls, evidence, *, layered=False, backend="vulkan"):
    records, images = {}, {}
    for arm in (("candidate", "baseline") if index % 2 else ("baseline", "candidate")):
        records[arm], images[arm] = {}, {}
        for mode in MODES:
            record, image = captured(run, arm, seed, mode, mode, controls, evidence,
                                     layers=layered and arm == "candidate", backend=backend, shared=layered)
            records[arm][mode], images[arm][mode] = record, image
    repeat, repeated_moved = captured(run, "baseline", seed, "moved", "moved-repeat", controls, evidence,
                                      backend=backend, shared=layered)
    original, candidate = records["baseline"], records["candidate"]
    counters(original["moved"], repeat)
    for mode in MODES:
        counters(original[mode], candidate[mode])
        check(original[mode]["sceneRevision"] == candidate[mode]["sceneRevision"],
              "Candidate changed the capture scene revision")
    for arm in records.values():
        for mode in ("jump", "sweep", "settle"):
            counters(arm["moved"], arm[mode])
            for key in ("emitted", "visible"):
                check(abs(arm[mode][key]-arm["moved"][key]) < abs(arm[mode][key]-arm["both"][key]),
                      "Moving fixture did not reach the static destination")

    # One common moved reference and one common mask for both arms.
    reference = images["baseline"]["moved"]
    mask = np.abs(images["baseline"]["both"][:, 2].astype(np.int16)-reference[:, 2]) >= THRESHOLDS[
        "changedBlueThreshold8Bit"]
    check(mask.any() and not mask.all(), "Missing common light-change mask")
    scores = {}
    for arm in images:
        scores[arm] = {mode:dict(full=delta(image, reference), changedRegion=delta(image[mask], reference[mask]),
                                 remaining=delta(image[~mask], reference[~mask]))
                       for mode, image in images[arm].items()}
    quality = {mode:static_detail(images["baseline"][mode], images["candidate"][mode])
               for mode in ("both", "moved")}
    transient = {arm:static_detail(reference, images[arm]["sweep"]) for arm in images}
    immediate = delta(images["candidate"]["jump"], images["baseline"]["jump"])
    original, candidate = scores["baseline"], scores["candidate"]

    def blue(score, mode, region="full"):
        return score[mode][region]["mae"][2]

    early, late = blue(candidate, "sweep"), blue(candidate, "settle")
    lower, upper = THRESHOLDS["staticHighContrastGradientRatio"]
    gates = dict(
        recovered20=early < min(blue(original, "both"), blue(original, "sweep"), blue(candidate, "both")),
        recovered60=late < min(early, blue(original, "both"), blue(candidate, "both")) and
            late <= blue(original, "settle")+THRESHOLDS["lateBlueMaeSlack8Bit"],
        immediateChangedRegion=blue(candidate, "jump", "changedRegion") <
            blue(original, "both", "changedRegion"),
        sweepDetail=transient["candidate"]["highContrastLumaMae"] <=
            transient["baseline"]["highContrastLumaMae"] + THRESHOLDS["highContrastMaeSlack8Bit"] and
            lower <= transient["candidate"]["highContrastGradientRatio"] <= upper,
        staticQuality=all(max(value["rgb"]["mae"]) <= THRESHOLDS["staticChannelMaeLimit8Bit"] and
                          abs(value["lumaMeanBias"]) <= THRESHOLDS["staticLumaMeanBiasLimit8Bit"] and
                          value["highContrastLumaMae"] <= THRESHOLDS["staticHighContrastLumaMaeLimit8Bit"] and
                          lower <= value["highContrastGradientRatio"] <= upper for value in quality.values()))
    print(seed, "blue sweep/settle", round(early, 4), round(late, 4), gates, flush=True)
    return dict(seed=seed, commonChangedPixels=int(mask.sum()), scores=scores, staticQuality=quality,
                sweepDetail=transient, immediateDifference=immediate,
                referenceRepeat=delta(repeated_moved, reference), gates=gates)


def main(tag, variant, pilot):
    check(HOME.resolve() == HOME and re.fullmatch(r"[a-z][a-z0-9-]{0,32}", tag), "Bad local tag")
    run = HOME/tag
    run.mkdir(parents=True)
    controls, evidence, rows = {}, [], []
    result = dict(schema="RVX.G3.Response.v1", variant=variant, pilot=pilot, passed=False,
                  thresholds=THRESHOLDS, controls=controls, evidence=evidence, seeds=rows,
                  units="8-bit display code values after exposure and TAA")
    try:
        pins = cook(run, variant)
        result["inputsSha256"] = sha(run/"inputs.json")
        verify(run, pins)
        for index, seed in enumerate(SEEDS[:1] if pilot else SEEDS):
            row = run_seed(run, seed, index, controls, evidence)
            if variant in ("age", "early"):
                row["gates"]["resetUnchanged"] = max(row["immediateDifference"]["mae"]) <= THRESHOLDS[
                    "historyResetMaeLimit8Bit"]
            rows.append(row)
        verify(run, pins)
        check(files(run/"source") == pins["compileInputs"] and
              files(SOURCE) == pins["originalShaderSources"], "Shader source or compile input drift")
        eligible = all(all(row["gates"].values()) for row in rows)
        result["status"] = "pilot-only" if pilot else "passed" if eligible else "failed-metrics"
        result["passed"] = not pilot and eligible and len(rows) == len(SEEDS)
    except Exception as error:
        result.update(status="invalid-evidence", error=str(error))
        raise
    finally:
        write(run/"result.json", result)
    if not pilot:
        check(result["passed"], f"Response gates failed. Evidence is in {run/'result.json'}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--variant", choices=VARIANTS, required=True)
    parser.add_argument("--pilot", action="store_true", help="Only run seed 2603. Never records a pass.")
    main(**vars(parser.parse_args()))
