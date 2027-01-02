"""Capture static G4 surface demand with two exact adjacent GI presentation identities."""
import argparse
import json
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys

import numpy as np

from evidence import adjacent, CAPACITY, parse, STRIDE, summarize
from overlay import HERE, ROOT, SHADER_SOURCE, shader_transform

sys.path.insert(0, str(HERE.parent))
from probes import COOK, SOURCE
from room import capture, check, HEADER, SEEDS, TREE, sha, stage, write

HOME = ROOT / "build/G4"
SCHEMA = "RVX.G4.SurfaceDemand.v1"
FILE = re.compile(r"surface-(\d+)[.]bin")
STAGES = {"RayGeneration", "Miss", "AnyHit", "ClosestHit"}


def read(path):
    return json.loads(path.read_bytes())


def inventory(root):
    return {str(p.relative_to(root).as_posix()): sha(p) for p in sorted(root.rglob("*")) if p.is_file()}


def verify_host(build):
    check(build["schema"] == "RVX.G4.DemandHost.v1", "Unexpected demand host receipt")
    pins = dict(build["inputs"], **build["sources"])
    pins.update({build["image"]: build["imageSHA256"],
                 str(Path(build["image"]).with_suffix(".map")): build["mapSHA256"]})
    for path, expected in pins.items():
        check(sha(Path(path)) == expected, "Changed demand host input or output " + path)
    return pins


def sections(path, target):
    data = path.read_bytes()
    check(len(data) >= 200 and data[:8] == b"RVXSHD2\0" and
          struct.unpack_from("<Q", data, 32)[0] == len(data), "Invalid shader archive")
    records = []
    for field in (72, 88, 104, 120):
        offset, size = struct.unpack_from("<QQ", data, field)
        check(offset >= 200 and 0 < size <= len(data)-offset, "Invalid shader record")
        records.append(data[offset:offset+size])
    check(records[2][:4] == (b"DXBC" if target == "DX12" else b"\x03\x02\x23\x07"), "Wrong device program")
    return records


def cook(root, source, variant, target):
    catalog = source/"Programs.rvxshadercatalog.json"
    spec = read(catalog)
    spec["programs"] = [record for record in spec["programs"] if record["asset"] == SHADER_SOURCE and
                        not record.get("defines")]
    check(len(spec["programs"]) == len(STAGES) and {row["stage"] for row in spec["programs"]} == STAGES and
          all(target in row["backends"] for row in spec["programs"]), "Ordinary diffuse GI catalog changed")
    for row in spec["programs"]:
        row["backends"] = [target]
    subset = source/"SurfaceDemand.rvxshadercatalog.json"
    write(subset, spec)
    destination = root/(variant+"-gi")
    args = [COOK, "--source", source, "--output", destination, "--shader-catalog", subset,
            "--shader-backend", target, "--fail-on-errors"]
    write(root/(variant+"-cook.json"), [str(arg) for arg in args])
    with (root/(variant+"-cook.log")).open("xb") as stream:
        subprocess.run([str(arg) for arg in args], cwd=root, stdout=stream, stderr=subprocess.STDOUT,
                       check=True, timeout=600)
    variants = {p.name: p for p in (destination/target).glob("*.rvxshader")}
    check(len(variants) == len(STAGES), "Incomplete ordinary ray tracing program set")
    return variants


def stage_pair(root, host, backend="vulkan"):
    target = {"vulkan":"Vulkan", "dx12":"DX12"}[backend]
    original, instrumented = root/"stock-source", root/"instrumented-source"
    original_pins = inventory(SOURCE)
    shutil.copytree(SOURCE, original)
    check(inventory(original) == original_pins, "Shader sources changed during copy")
    shutil.copytree(original, instrumented)
    shader = instrumented/SHADER_SOURCE
    text = shader.read_text(encoding="utf-8-sig")
    shader.write_text(shader_transform(text), encoding="utf-8", newline="\n")
    include = shader.with_name("SurfaceDemand.hlsl")
    check(not include.exists(), "Demand overlay shadows a renderer shader")
    shutil.copyfile(HERE/include.name, include)
    stock, demand = cook(root, original, "control", target), cook(root, instrumented, "demand", target)
    check(stock.keys() == demand.keys(), "Demand ray program set changed")
    changed = []
    for name in stock:
        a, b = sections(stock[name], target), sections(demand[name], target)
        check(a[:2] == b[:2] and a[3] == b[3], "Demand shader ABI or reflection changed: " + name)
        if a[2] != b[2]:
            changed.append(name)
    check(changed, "Demand trace is not instrumented")
    control, probe = root/"control", root/"probe"
    shaders = TREE/"Tests/Fixtures/Gfx25CandidateShaders"/target
    pins = stage(control, shaders)
    check(stage(probe, shaders) == pins, "Control and probe manifest inputs differ")
    exe = "RenderVerseSamplesCooked.exe"
    check(pins[exe] == host["stock"] and sha(Path(host["image"])) == host["imageSHA256"],
          "Control did not use the instrumented host's original executable")
    for k, variants in ((control, stock), (probe, demand)):
        for name, program in variants.items():
            destination = k/"Shaders"/target/name
            check(destination.is_file(), "Cooked program overrides a different layout")
            shutil.copyfile(program, destination)
    shutil.copyfile(host["image"], probe/exe)
    control_pins, probe_pins = inventory(control), inventory(probe)
    check(control_pins.keys() == probe_pins.keys() and
          {k for k, h in control_pins.items() if probe_pins[k] != h} ==
          {exe, *("Shaders/"+target+"/"+name for name in changed)}, "Unexpected staged program drift")
    return dict(control=control_pins, probe=probe_pins, originalShaders=original_pins,
                controlSources=inventory(original), demandSources=inventory(instrumented), changedPrograms=sorted(changed))


def capture_pair(root, seed, view):
    runs = {}
    reference = None
    for tag, host in (("reference-first", "control"), ("tracked", "probe"), ("reference-last", "control")):
        _, controls, record = capture(root/host, root/tag, seed, view)
        if reference is None:
            reference = controls
        check(controls == reference, "Exact camera/exposure/readiness controls drifted")
        check(record["frame"] > 1 and record["rays"] > 0 and record["hits"] > 0, "Bad physical capture")
        runs[tag] = record
    return runs, reference


def image_delta(first, second):
    def rgba(path):
        blob = path.read_bytes()
        check(blob[:len(HEADER)] == HEADER and len(blob) == len(HEADER) + 2560*1440*3,
              "Mismatch in 2K RGB evidence")
        return np.frombuffer(blob, dtype=np.uint8, offset=len(HEADER)).reshape(-1, 3)
    diff = np.abs(rgba(first).astype(np.int16)-rgba(second))
    return dict(mae=diff.mean(axis=0, dtype=np.float64).tolist(), max=diff.max(axis=0).tolist(),
                changedPixels=int(np.any(diff, axis=1).sum()))


def check_image(root, runs):
    a, b, a2 = (root/tag/"frame.ppm" for tag in ("reference-first", "tracked", "reference-last"))
    probe, repeat = image_delta(a, b), image_delta(a, a2)
    for field in ("rays", "hits"):
        x, y, z = [runs[tag][field] for tag in ("reference-first", "tracked", "reference-last")]
        check(x > 0 and abs(y-x) <= max(abs(z-x), 0.0001*x), "Trace changed source work beyond repeatability")
    check(np.all(np.asarray(probe["mae"]) <= np.maximum(np.asarray(repeat["mae"]), .001)) and
          np.all(np.asarray(probe["max"]) <= np.maximum(np.asarray(repeat["max"]), 1)),
          "Traced output changed the 2K display beyond the repeated-control envelope")
    return dict(probe=probe, repeat=repeat)


def native_evidence(root, runs, camera, seed):
    directory = root/"tracked"
    record = runs["tracked"]
    manifests = {}
    native = {}
    for p in sorted(directory.glob("surface-*.bin")):
        match = FILE.fullmatch(p.name)
        check(match and p.is_file() and not p.is_symlink() and p.stat().st_size < 12*1024*1024,
              "Unexpected private native capture artifact")
        decoded = parse(p.read_bytes())
        frame = decoded["identity"]["frame"]
        check(int(match[1]) == frame and frame not in native, "Duplicate or misnamed native frame")
        native[frame] = decoded
        manifests[p.name] = dict(sha256=sha(p), bytes=p.stat().st_size, identity=decoded["identity"],
                                 tokens=decoded["tokens"], shaderCounters=decoded["gpuCounters"][12:])
    check(2 <= len(native) <= 5, "Missing bounded native evidence")
    captured = record["frame"]
    check(captured in native and captured-1 in native, "Two adjacent exact presented frames are unavailable")
    a, b = native[captured-1], native[captured]
    adjacent(a, b, captured, seed)
    # The GI producer uses prior-presented exposure, while the sample reports
    # the newly adapted tone-map candidate from the same frame. Bind both to
    # the exact presentation and require fixed manual EV in room.capture.
    check(b["gpuCounters"][0] == record["rays"] and b["gpuCounters"][2] == record["hits"] and
          b["identity"]["sceneRevision"] == camera["sceneRevision"],
          "Native GPU capture does not match the presented sample receipt")
    return dict(records=manifests, pair=[a["identity"], b["identity"]],
                instanceCount=len(b["instances"]), textureCount=len(b["textures"]),
                result=summarize(a, b))


def run(tag, host_tag, seed, view):
    check(Path.cwd().resolve() == ROOT and HOME.resolve() == HOME and
          all(re.fullmatch(r"[a-z][a-z0-9-]{0,28}", x) for x in (tag, host_tag)) and tag != host_tag,
          "Use fresh isolated G4 tags")
    root = HOME/tag
    host_record = HOME/host_tag/"result.json"
    host = read(host_record)
    check(Path(host["image"]).parent == host_record.parent, "Unpaired demand executable")
    verify_host(host)
    root.mkdir(exist_ok=False)
    cook_hash = sha(COOK)
    tools = {p.name: sha(p) for p in sorted(HERE.glob("*.py"))}
    receipt = sha(host_record)
    evidence = dict(schema=SCHEMA, passed=False, mode="diagnostic-only", backend="Vulkan",
                    host=host_tag, seed=seed, view=view, sampleKey="instance + primitive + 64x64 barycentric cell",
                    samplePeriod=2048, gpuRecordBytes=STRIDE, capacity=CAPACITY, hostReceipt=receipt,
                    capacityBytes=68+STRIDE*CAPACITY, measuredScope="static authored room, base color mip 0",
                    bounds="Reuse is an offline sampled upper bound. Demand instrumentation was not timed.")
    try:
        pins = stage_pair(root, host)
        evidence["programChanges"] = pins["changedPrograms"]
        write(root/"inputs.json", dict(pins, cook=cook_hash, scripts=tools, hostReceipt=receipt))
        runs, camera = capture_pair(root, seed, view)
        evidence.update(captures=runs, camera=camera)
        evidence["displayComparison"] = check_image(root, runs)
        evidence["demand"] = native_evidence(root, runs, camera, seed)
        for arm in ("control", "probe"):
            check(inventory(root/arm) == pins[arm], "Staged input changed for " + arm)
        check(sha(COOK) == cook_hash and sha(host_record) == receipt and inventory(SOURCE) == pins["originalShaders"],
              "Changed shader sources, compiler or host receipt")
        check(inventory(root/"stock-source") == pins["controlSources"] and
              inventory(root/"instrumented-source") == pins["demandSources"] and
              all(sha(HERE/name) == h for name, h in tools.items()), "Overlay inputs changed")
        verify_host(host)
        evidence["passed"] = True
    except Exception as error:
        evidence.update(error=str(error), passed=False)
        raise
    finally:
        write(root/"result.json", evidence)
    print("G4 strictly paired demand evidence:", root/"result.json", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--host", default="demand-host")
    parser.add_argument("--seed", type=int, choices=SEEDS, default=SEEDS[0])
    parser.add_argument("--view", choices=("raw", "history"), default="raw")
    options = parser.parse_args()
    run(options.tag, options.host, options.seed, options.view)
