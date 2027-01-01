"""Compare the private joint-filter host against the four-pass layered GI reference."""
import argparse
import contextlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys

import numpy as np

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
from build_joint import HOME, ROOT, SCHEMA, UNITS
from layered import catalog
from lights import delta, measure
from probes import COOK, SOURCE, verify
from profile_probes import FRAMES, run
from response import static_detail
from room import SEEDS, check, sha, write

MODE_NAMES = ("both", "moved", "jump", "sweep", "settle")
PROGRAM = "RayTracing/DiffuseGISpatial.hlsl"
EXE = "RenderVerseSamplesCooked.exe"
SHADER_BODY = HERE/"JointSpatial.hlsli"
STANDARD = {"DiffuseGISpatial1", "DiffuseGISpatial2", "DiffuseGIPointSpatial1", "DiffuseGIPointSpatial2"}
JOINT = {"DiffuseGIJointSpatial1", "DiffuseGIJointSpatial2"}
REQUIRED_PASSES = {"RayTracedDiffuseGI", "DiffuseGIEnvironmentResolve", "DiffuseGITemporalResolve", "DiffuseGIReplacement"}
DRAW_FIELDS = ("opaqueDraws", "visibleObjects", "packetReferenceCount", "packetReferenceBytes",
               "directionalShadowDraws", "localShadowDraws")
CONTROL_THRESHOLDS = dict(maeFloor8Bit=0.001, peakFloor8Bit=1, highContrastMaeFloor8Bit=0.003,
                          gradientRatioFloor=0.001, repeatChannelMaeLimit8Bit=0.05, transportRelativeTolerance=0.001)


def read(path):
    return json.loads(path.read_bytes())


def inventory(root):
    return {file.relative_to(root).as_posix(): sha(file) for file in root.rglob("*") if file.is_file()}


def verify_host(folder):
    manifest = folder/"result.json"
    build = read(manifest)
    image = Path(build["image"])
    check(build["schema"] == SCHEMA and image == folder/EXE and image.resolve() == image and
          set(build["objects"]) == {Path(spec[0]).stem for spec in UNITS} and
          set(build["symbols"]) == {spec[3] for spec in UNITS}, "Expected the current two-TU joint-filter host")
    files = dict(build["inputs"], **build["sources"])
    files.update({str(image): build["imageSHA256"], str(image.with_suffix(".map")): build["mapSHA256"]})
    for spec in UNITS:
        source = ROOT/spec[0]
        record = build["objects"][source.stem]
        check(Path(record["source"]) == source and
              Path(record["generated"]) == folder/(source.stem+".joint.cpp") and
              Path(record["object"]) == folder/(source.stem+".joint.obj"), "Unexpected private translation unit")
        files.update({record["source"]: record["sourceSHA256"], record["generated"]: record["generatedSHA256"],
                      record["object"]: record["objectSHA256"]})
    for path, value in files.items():
        check(sha(Path(path)) == value, "Private build input changed: "+path)
    return build, sha(manifest)


def sections(path, backend):
    blob = path.read_bytes()
    check(len(blob) >= 200 and blob[:8] == b"RVXSHD2\0" and
          struct.unpack_from("<Q", blob, 32)[0] == len(blob), "Invalid shader artifact size or header")
    result = []
    for offset in (72, 88, 104, 120):
        begin, size = struct.unpack_from("<QQ", blob, offset)
        check(begin >= 200 and 0 < size <= len(blob)-begin, "Invalid shader artifact section")
        result.append(blob[begin:begin+size])
    check(result[2][:4] == (b"DXBC" if backend == "dx12" else b"\x03\x02\x23\x07"),
          "Wrong shader backend")
    return result


def reflection(payload):
    valid, count = struct.unpack_from("<II", payload)
    check(valid == 1 and 0 < count <= 16, "Invalid spatial shader reflection")
    resources, offset = set(), 8
    for _ in range(count):
        size, = struct.unpack_from("<I", payload, offset)
        offset += 4
        check(0 < size <= len(payload)-offset-16, "Invalid reflected resource")
        name = payload[offset:offset+size].decode("utf-8")
        offset += size
        row = (name, *struct.unpack_from("<4I", payload, offset))
        check(row not in resources, "Duplicate spatial reflection binding")
        resources.add(row)
        offset += 16
    return resources, payload[offset:]


def cook_spatial(root, backend):
    target = "DX12" if backend == "dx12" else "Vulkan"
    base = root/"private-source"
    source_pins = inventory(SOURCE)
    shutil.copytree(SOURCE, base)
    check(inventory(base) == source_pins, "Shader sources drifted while staging")
    shader = base/PROGRAM
    original = shader.read_text(encoding="utf-8-sig")
    anchor = "[numthreads(8,8,1)]\nvoid CSMain(uint3 id:SV_DispatchThreadID)"
    check(original.count(anchor) == 1, "Original spatial program changed")
    shader.write_text(original[:original.index(anchor)] + SHADER_BODY.read_text(encoding="utf-8"),
                      encoding="utf-8", newline="\n")
    staged_sources = inventory(base)
    check(staged_sources.keys() == source_pins.keys() and
          {key for key in source_pins if staged_sources[key] != source_pins[key]} == {PROGRAM},
          "Joint shader staging changed an unrelated source")

    spec = read(base/"Programs.rvxshadercatalog.json")
    spec["programs"] = [row for row in spec["programs"] if row["asset"] == PROGRAM and
                        row["stage"] == "Compute" and row["entry"] == "CSMain" and target in row["backends"]]
    check(len(spec["programs"]) == 1 and not spec["programs"][0].get("defines"), "Spatial catalog entry changed")
    spec["programs"][0]["backends"] = [target]
    catalog_path = root/"joint.rvxshadercatalog.json"
    write(catalog_path, spec)
    cooked = root/"joint-shader"
    argv = [str(x) for x in (COOK, "--source", base, "--output", cooked, "--shader-catalog", catalog_path,
                            "--shader-backend", target, "--fail-on-errors")]
    write(root/"joint-cook-command.json", argv)
    with (root/"joint-cook.log").open("xb") as log:
        subprocess.run(argv, cwd=root, stdout=log, stderr=subprocess.STDOUT, check=True, timeout=500)
    check(inventory(base) == staged_sources and inventory(SOURCE) == source_pins, "Shader compile inputs drifted")
    paths = list((cooked/target).glob("*.rvxshader"))
    check(len(paths) == 1, "Expected precisely one private shader artifact")
    return paths[0], target, staged_sources


def stage(root, host, backend):
    build, build_digest = verify_host(host)
    pins = catalog(root, backend)
    verify(root, pins)
    program, target, staged_sources = cook_spatial(root, backend)
    relative = f"Shaders/{target}/{program.name}"
    baseline = pins["binaries"]["baseline"]
    check(relative in baseline and baseline[EXE] == build["stock"] and build["stock"] != build["imageSHA256"],
          "Private host, sample build, or cooked program keys differ")
    original = sections(root/"baseline"/relative, backend)
    variant = sections(program, backend)
    length, = struct.unpack_from("<I", variant[0])
    check(variant[0][4:4+length].decode("utf-8") == PROGRAM and
          variant[:2] == original[:2] and variant[2] != original[2], "Spatial shader identity or bytecode drift")
    before_bindings, before_tail = reflection(original[3])
    after_bindings, after_tail = reflection(variant[3])
    expected_additions = {("PointIrradiance", 0, 6, 4, 1), ("PointOutput", 0, 7, 5, 1)}
    check(before_tail == after_tail and not before_bindings.intersection(expected_additions) and
          after_bindings == before_bindings | expected_additions, "Unexpected spatial shader interface changes")
    for arm in ("baseline", "candidate"):
        shutil.copyfile(build["image"], root/arm/EXE)
    baseline = inventory(root/"baseline")
    shutil.copyfile(program, root/"candidate"/relative)
    fused = inventory(root/"candidate")
    check(baseline.keys() == fused.keys() and {key for key in baseline if baseline[key] != fused[key]} == {relative} and
          fused[EXE] == build["imageSHA256"] and fused[relative] == sha(program), "Unrelated staged input changed")

    shutil.copytree(root/"baseline", root/"active")
    return dict(binaries=dict(baseline=baseline, candidate=fused), sources=pins["sources"], backend=backend,
                changedProgram=relative, addedBindings=sorted(expected_additions), generatedSources=staged_sources,
                buildReceiptSha256=build_digest, baseCatalogReceiptSha256=sha(root/"inputs.json"))


def activate(root, arm):
    # Keep the full path of the executable, assets and shader library fixed.
    # Only the private working copy changes between completed processes.
    host = root/"active"
    pins = read(root/"joint-inputs.json")
    relative = pins["changedProgram"]
    out = host/relative
    check(host.resolve() == host and out.resolve() == out and out.is_relative_to(host) and
          out.suffix == ".rvxshader" and out.stat().st_nlink == 1, "Unsafe staged shader path")
    expected = pins["binaries"][arm]
    observed = sha(out)
    check(observed in {r[relative] for r in pins["binaries"].values()}, "Unknown shader state")
    if observed != expected[relative]:
        shutil.copyfile(root/arm/relative, out)
    check(sha(out) == expected[relative] and sha(host/EXE) == expected[EXE], "Mixed joint-filter inputs")
    return host


@contextlib.contextmanager
def filter_mode(arm):
    check(arm in ("baseline", "candidate"), "Invalid filter arm")
    key = "RENDERVERSE_JOINT_FILTER"
    previous = os.environ.get(key)
    try:
        os.environ[key] = "1" if arm == "candidate" else "0"
        yield
    finally:
        if previous is None:
            os.environ.pop(key, None)
        else:
            os.environ[key] = previous


def capture(root, arm, seed, mode, label, backend, evidence):
    host = activate(root, arm)
    path = root/f"{seed}-{arm}-{mode}-{label}"
    with filter_mode(arm):
        controls, record, image = measure(host, path, seed, "history", mode, layers=True, backend=backend, samples=4)
    report = read(path/"report.json")
    runtime = report["runtimeComposition"]
    receipt = report["visualContractReceipt"]
    execution = receipt["renderExecutionReceipt"]
    check(runtime["qualifiedCookedShaderProvider"] and not runtime["sourceShaderFallbackEnabled"] and
          Path(runtime["cookedShaderRoot"]).resolve() == (host/"Shaders").resolve() and
          execution["succeeded"] and execution["presented"] and execution["backend"] == backend and
          execution["frameIdentity"]["frameSequence"] == record["frame"] and
          (receipt["fixedTimeNumerator"], receipt["fixedTimeDenominator"]) == (1, 60),
          "Wrong cooked host, frame identity, or fixed tick")
    work = {name for feature in execution["features"] for name in feature["graphPassNames"]}
    expected = JOINT if arm == "candidate" else STANDARD
    check(REQUIRED_PASSES <= work and work.intersection(STANDARD | JOINT) == expected,
          "Unexpected spatial or temporal passes in this capture")
    updates = {"jump": 1, "sweep": 40, "settle": 40}.get(mode)
    if updates is not None:
        check(f"GI motion tick=120 blue light updates={updates}" in report["resourceDiagnostics"],
              "Incorrect number of light transform updates")
    # room.capture verifies the exposure buffer, TAA and tone mapping use
    # the same hash within each frame. Absolute present IDs can differ
    # between launches; retain the hash in record and pair the physical EV.
    controls.update(camera=receipt["captureCameraEntityPacked"], surfaceGeneration=receipt["captureSurfaceGeneration"])
    record.update(arm=arm, label=label, directory=path.name, spatialPasses=sorted(expected), controls=controls,
                  captureTick=120, motionUpdates=updates, samplesPerPixel=4)
    evidence.append(record)
    return record, image


def compare_mode(first, candidate, repeat):
    base_record, base = first
    new_record, new = candidate
    repeat_record, repeated_base = repeat
    t = CONTROL_THRESHOLDS
    check(base_record["controls"] == new_record["controls"] == repeat_record["controls"], "Capture controls changed")
    fields = ("rays", "hits", "emitted", "visible")
    counters_exact = True
    for field in fields:
        reference = base_record[field]
        candidate_shift = abs(new_record[field]-reference)
        repeat_shift = abs(repeat_record[field]-reference)
        check(max(candidate_shift, repeat_shift) <= t["transportRelativeTolerance"]*reference,
              "Unpaired transport work: "+field)
        counters_exact &= candidate_shift == repeat_shift == 0
    for field in ("historySampled", "historyCommitted", "environmentCommitted", "environmentSampled", "truncated", "lights"):
        check(base_record[field] == new_record[field] == repeat_record[field], "Layered history state changed: "+field)

    changed, repeated = static_detail(base, new), static_detail(base, repeated_base)
    check(max(repeated["rgb"]["mae"]) <= t["repeatChannelMaeLimit8Bit"], "Reference did not repeat")
    channels = np.asarray(changed["rgb"]["mae"]) <= np.maximum(repeated["rgb"]["mae"], t["maeFloor8Bit"])
    valid = (channels.all() and changed["rgb"]["maximum"] <= max(repeated["rgb"]["maximum"], t["peakFloor8Bit"]) and
             changed["highContrastLumaMae"] <= max(repeated["highContrastLumaMae"], t["highContrastMaeFloor8Bit"]) and
             abs(changed["highContrastGradientRatio"]-1) <=
             max(abs(repeated["highContrastGradientRatio"]-1), t["gradientRatioFloor"]))
    return dict(candidate=changed, referenceRepeat=repeated, exactTransportCounters=counters_exact, passed=bool(valid))


def quality(root, seed, backend, evidence):
    modes, scores, references, candidates = {}, {}, {}, {}
    for mode in MODE_NAMES:
        base = capture(root, "baseline", seed, mode, "first", backend, evidence)
        candidate = capture(root, "candidate", seed, mode, "joint", backend, evidence)
        repeat = capture(root, "baseline", seed, mode, "repeat", backend, evidence)
        modes[mode] = compare_mode(base, candidate, repeat)
        references[mode] = base[1]
        candidates[mode] = candidate[1]

    destination = references["moved"]
    changed = np.abs(references["both"][:, 2].astype(np.int16)-destination[:, 2]) >= 8
    check(changed.any() and not changed.all(), "Missing moving-light reference region")
    for arm, images in (("baseline", references), ("candidate", candidates)):
        scores[arm] = {mode: dict(full=delta(image, destination), changed=delta(image[changed], destination[changed]),
                                  rest=delta(image[~changed], destination[~changed])) for mode, image in images.items()}

    def converged(record):
        blue = [record[mode]["full"]["mae"][2] for mode in ("both", "sweep", "settle")]
        return blue[2] < blue[1] < blue[0] and record["jump"]["changed"]["mae"][2] < record["both"]["changed"]["mae"][2]

    result = dict(seed=seed, modes=modes, changedPixels=int(changed.sum()), response=scores,
                  passed=all(row["passed"] for row in modes.values()) and all(converged(row) for row in scores.values()))
    print(seed, "joint display gate", result["passed"],
          {name: row["candidate"]["rgb"]["mae"] for name, row in modes.items()}, flush=True)
    return result


def benchmark(root, backend, timing):
    reference, controls, adapter = None, None, None
    for index, arm in enumerate(("baseline", "candidate", "candidate", "baseline")):
        directory = root/f"time-{index}-{arm}"
        host = activate(root, arm)
        with filter_mode(arm):
            result, work = run(host, directory, backend=backend, lights=True, layers=True, samples=4)
        result["mode"] = arm
        if reference is None:
            reference, controls, adapter = work, result["controls"], result["adapter"]
        check(controls == result["controls"] and adapter == result["adapter"] and
              all(a[key] == b[key] for a, b in zip(reference, work, strict=True) for key in DRAW_FIELDS),
              "Benchmark scene, device, or settings drift")
        result.update(directory=directory.name, expectedSpatialPassCount=2 if arm == "candidate" else 4,
                      memoryWorkDifferences={
                          key: sum(a[key] != b[key] for a, b in zip(reference, work, strict=True))
                          for key in ("gpuSceneAllocationBytes", "gpuSceneUploadBytes")})
        timing.append(result)
    deltas = []
    for before, after in ((timing[0], timing[1]), (timing[3], timing[2])):
        row = {key: after[key]-before[key] for key in ("meanGpuMs", "gpuP95", "presentP95", "peakLocalBytes", "fps")}
        row["peakLocalMiB"] = row["peakLocalBytes"]/(1024**2)
        deltas.append(row)
    return deltas


def main(tag, backend, host, pilot):
    check(HOME.resolve() == HOME and all(re.fullmatch(r"[a-z][a-z0-9-]{0,40}", text) for text in (tag, host)) and
          tag != host, "Expected distinct local replay and host tags")
    root, built = HOME/tag, HOME/host
    root.mkdir(exist_ok=False)
    sources = (Path(__file__).resolve(), SHADER_BODY, HERE/"build_joint.py", HERE/"Filter.cpp.in",
               *(HERE.parent/f"{name}.py" for name in ("room", "lights", "response", "profile_probes", "layered", "probes")))
    records, rows, timing = [], [], []
    tools = {str(path.relative_to(ROOT)): sha(path) for path in sources}
    result = dict(schema="RVX.G3.JointFilterComparison.v1", backend=backend, host=host, pilot=pilot, status="invalid",
                  comparison="One private host and asset path, two histories and 4 spp. Display code units.",
                  timingScope="All reported GPU intervals bracket the full frame on the graphics queue.",
                  thresholds=CONTROL_THRESHOLDS, tools=tools, framesPerTimingRun=FRAMES,
                  quality=rows, captures=records, timing=timing)
    try:
        pins = stage(root, built, backend)
        manifest = root/"joint-inputs.json"
        write(manifest, pins)
        result["inputs"] = sha(manifest)
        verify(root, pins)
        for seed in SEEDS[:1] if pilot else SEEDS:
            rows.append(quality(root, seed, backend, records))
        check(all(row["passed"] for row in rows), "Joint spatial output exceeded the repeated-control envelope")
        verify(root, pins)
        result["delta"] = benchmark(root, backend, timing)
        check(inventory(root/"active") == pins["binaries"]["baseline"], "Changed active inputs after ABBA")
        verify(root, pins)
        _, build_digest = verify_host(built)
        check(build_digest == pins["buildReceiptSha256"] and sha(root/"inputs.json") == pins["baseCatalogReceiptSha256"] and
              sha(manifest) == result["inputs"] and pins["generatedSources"] == inventory(root/"private-source"),
              "Mixed joint-filter inputs after replay")
        check(all(sha(ROOT/path) == value for path, value in tools.items()), "Changed joint-filter runner")
        for item in (*records, *timing):
            check(all(sha(root/item["directory"]/name) == value for name, value in item["files"].items()),
                  "Changed joint-filter output")
        result["status"] = "pilot-measured" if pilot else "measured"
        result["meanGpuFasterBothOrders"] = all(row["meanGpuMs"] < 0 for row in result["delta"])
        print("ABBA deltas", result["delta"], flush=True)
    except Exception as error:
        result["error"] = str(error)
        raise
    finally:
        write(root/"result.json", result)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--backend", choices=("dx12", "vulkan"), required=True)
    parser.add_argument("--host", required=True)
    parser.add_argument("--pilot", action="store_true", help="Replay the first seed before the same ABBA timing runs")
    main(**vars(parser.parse_args()))
