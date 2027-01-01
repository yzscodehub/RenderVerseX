"""Independent object-event geometry at the actual four jittered Hero sensors.

The CPU sees both poses at each sensor. The GPU sees the old pose at 117 and
the moved pose at 118..120. A central mirror ray is a geometric witness only:
it cannot verify a stochastic GGX path, radiance, shadow or glass transport.
"""
import argparse
import json
from pathlib import Path
import subprocess
import sys

import numpy as np


HERE = Path(__file__).resolve().parent
REF = HERE.parent
EXE = "RoomWitness.exe"
BUILD = "RVX.Specular.WitnessBuild.v1"
TICKS = (117, 118, 119, 120)
SHAPE = (360, 640)
MISS = 0xffffffff
THIN, COAT, INTERIOR = 1, 2, 4
GROUPS = ("primaryReveal", "primaryOcclude", "reflectionReveal", "reflectionOcclude")
SURFACE = np.dtype([("mesh", "<u4"), ("material", "<u4"), ("distance", "<f4"), ("depth", "<f4"),
                    ("normal", "<f4", (3,)), ("flags", "<u4")])
PIXEL = np.dtype([("primary", SURFACE), ("reflected", SURFACE)])


def check(ok, message):
    if not ok:
        raise ValueError(message)


def build(tag):
    sys.path.insert(0, str(REF))
    import build_ref as ref
    tools = ref.tools
    work = ref.destination(tag)
    work.mkdir(parents=True)
    sources = [HERE/"Witness.cpp", *(REF/(name+".cpp") for name in ref.UNITS if name != "Main")]
    log = tools.tlog(ref.SAMPLES, ref.LINK_TARGET, "link")
    pins = {str(p): ref.digest(p) for p in (*sources, Path(__file__).resolve(), Path(ref.__file__),
            ref.SHARED/"build.py", ref.SHARED/"instrument.py", log)}
    cl, link, libraries, env = tools.msbuild_environment(
        ref.TREE/"CMakeCache.txt", ref.SAMPLES/f"{ref.LINK_TARGET}.vcxproj", work, pins)
    links = [s for s in tools.collect_link_args(log, libraries, pins, []) if not s.lower().endswith(".obj")]
    check(any(Path(s).name == "RVX_ResourceRuntime.lib" for s in links), "Missing Cooked reader")
    includes = [ref.ROOT/"Source/Runtime"/name/"Include" for name in
                ("ResourceRuntime", "AssetContracts", "Core", "Animation", "Geometry", "RenderContracts",
                 "ShaderContracts", "RHI", "HAL")]
    flags = ["/c", "/nologo", "/W4", "/O2", "/Ob2", "/MD", "/GS", "/fp:precise", "/EHsc", "/utf-8",
             "/std:c++20", "/Zc:__cplusplus", "/permissive-", "/DNDEBUG", "/DNOMINMAX", "/DWIN32_LEAN_AND_MEAN",
             "/DWIN32", "/D_WINDOWS", "/DRVX_PLATFORM_WINDOWS=1", "/DSPDLOG_SHARED_LIB", "/DSPDLOG_COMPILED_LIB",
             "/DSPDLOG_FMT_EXTERNAL", "/DFMT_SHARED", "/external:W0", "/external:I",
             str(ref.TREE/"vcpkg_installed/x64-windows/include"), *("/I"+str(p) for p in includes)]
    commands, objects = {}, []
    for source in sources:
        obj, deps = work/(source.stem+".obj"), work/(source.stem+".includes.json")
        args = [*flags, "/sourceDependencies", str(deps), "/Fo"+str(obj), str(source)]
        tools.invoke(cl, subprocess.list2cmdline(args), source.stem, work, env, commands)
        objects.append(obj)
        for file in json.loads(deps.read_text("utf-8-sig"))["Data"]["Includes"]:
            path = Path(file).resolve(strict=True)
            if path.is_relative_to(ref.ROOT) and str(path) not in pins:
                pins[str(path)] = ref.digest(path)
    exe = work/EXE
    tools.invoke(link, subprocess.list2cmdline(["/OUT:"+str(exe), *map(str, objects), *links]),
                 "link", work, env, commands)
    ref.verify(pins)
    ref.write_json(work/"result.json", dict(schema=BUILD, passed=True, image=EXE, sha256=ref.digest(exe),
                   sources=pins, objects={p.name: ref.digest(p) for p in objects}, commands=commands))


def room_transform(path, stamp):
    """Translation of a direct child equals a world delta only under this identity root."""
    fields = {}
    for line in path.read_bytes().splitlines():
        if line.startswith(b"node."):
            k, v = line.decode("ascii").split("=", 1)
            check(k not in fields, "Duplicate scene property")
            fields[k] = v
    def vector(prefix, axes="xyz"):
        return np.array([float(fields[prefix+"."+c]) for c in axes], dtype=np.float32)
    check(fields["node.0.parent"] == "-1" and np.array_equal(vector("node.0.position"), [0]*3) and
          np.array_equal(vector("node.0.scale"), [1]*3) and
          np.array_equal(vector("node.0.rotation", "wxyz"), [1, 0, 0, 0]), "Nonidentity Cooked root")
    names = ("Glass", "BottleCap", "Glass", "Glass", "TableWood", "TableWood", "TableWood")
    check(stamp["delta"] == [0, 0, .8] and stamp["tick"] == 118, "Unexpected event delta")
    for mesh, (name, row) in enumerate(zip(names, stamp["entities"], strict=True), 58):
        key = f"node.{mesh+1}."
        check(row["mesh"] == mesh and fields[key+"parent"] == "0" and
              fields[key+"meshIndex.0"] == str(mesh) and fields[key+"meshIndexCount"] == "1" and
              bytes.fromhex(fields[key+"name"]).decode() == f"{mesh}_{name}" and
              np.array_equal(vector(key+"position"), np.array(row["before"], np.float32)),
              "ECS and Cooked object sources differ")


def validate_grid(data):
    for kind in ("primary", "reflected"):
        s = data[kind]
        hit = s["mesh"] != MISS
        check(np.array_equal(hit, s["material"] != MISS) and np.all(s["material"][hit] < 19) and
              np.all(s["mesh"][hit] < 65) and np.all(s["flags"] <= 7) and not s["flags"][~hit].any() and
              np.isfinite(s["distance"]).all() and np.isfinite(s["depth"]).all() and
              np.isfinite(s["normal"]).all() and (s["distance"][hit] > 0).all() and
              not s["distance"][~hit].any() and np.allclose(np.linalg.norm(s["normal"][hit], axis=-1), 1,
                                                             rtol=0, atol=2.e-5), "Invalid CPU surface")
        if kind == "primary":
            check(((s["depth"] >= 0) & (s["depth"] <= 1)).all(), "Invalid projected depth")
        else:
            check(not s["depth"].any() and ((data["primary"]["flags"][hit] & (COAT | THIN)) == COAT).all(),
                  "Secondary hit without an opaque coat")


def opaque(s):
    return (s["mesh"] != MISS) & ((s["flags"] & THIN) == 0)


def moving(s):
    return (s["mesh"] >= 58) & (s["mesh"] <= 64)


def classify(a, b):
    """Membership swap, excluding self-motion and ambiguous surface boundaries."""
    p, q = a["primary"], b["primary"]
    x, y = a["reflected"], b["reflected"]
    inside = opaque(p) & opaque(q) & ((p["flags"] & q["flags"] & INTERIOR) != 0)
    same = inside & ~moving(p) & (p["mesh"] == q["mesh"]) & (p["material"] == q["material"]) & (
        np.abs(p["distance"] - q["distance"]) <= 1e-5) & ((p["flags"] & q["flags"] & COAT) != 0)
    same &= np.sum(p["normal"]*q["normal"], axis=-1) > .99999
    mirror = same & opaque(x) & opaque(y)
    return dict(primaryReveal=inside & moving(p) & ~moving(q) & (p["distance"] < q["distance"]),
                primaryOcclude=inside & ~moving(p) & moving(q) & (p["distance"] > q["distance"]),
                reflectionReveal=mirror & moving(x) & ~moving(y) & (x["distance"] < y["distance"]),
                reflectionOcclude=mirror & ~moving(x) & moving(y) & (x["distance"] > y["distance"]),
                thinPrimary=((p["flags"] | q["flags"]) & THIN) != 0,
                thinReflection=same & (((x["flags"] | y["flags"]) & THIN) != 0),
                skyReflection=same & ((x["mesh"] == MISS) | (y["mesh"] == MISS)),
                unchanged=same & (x["mesh"] == y["mesh"]) & ~moving(x))


def oct_normal(guide):
    xy = guide[..., :2].astype(np.float64)*2-1
    z = 1 - np.abs(xy).sum(axis=-1, keepdims=True)
    n = np.concatenate([np.where(z < 0, (1-np.abs(xy[..., ::-1]))*np.where(xy >= 0, 1, -1), xy), z], axis=-1)
    return n/np.linalg.norm(n, axis=-1, keepdims=True)


def stats(values):
    if not values.size:
        return {"count": 0}
    return dict(count=int(values.size), mean=float(values.mean(dtype=np.float64)),
                p95=float(np.percentile(values, 95)), peak=float(values.max()))


def compare(camera, visible, gpu):
    # w_clip is view depth here. Recover the same scalar from GPU device
    # depth using the verified perspective matrix, not a linear z threshold.
    vp = np.array(camera["vp"]).reshape(4, 4).T
    scale = np.dot(vp[2, :3], vp[3, :3])/np.dot(vp[3, :3], vp[3, :3])
    offset = vp[2, 3] - scale*vp[3, 3]
    check(np.allclose(vp[2, :3], scale*vp[3, :3], atol=1.e-6, rtol=0) and offset < 0,
          "Expected a perspective device-depth projection")
    def linear(z):
        denom = z.astype(np.float64) - scale
        return np.divide(offset, denom, out=np.zeros_like(denom), where=denom < 0)
    cpu_z, gpu_z = linear(visible["depth"]), linear(gpu["depth"])
    error = np.abs(cpu_z - gpu_z)
    valid = opaque(visible) & ((visible["flags"] & INTERIOR) != 0)
    guide = gpu["guide"]
    normal = np.sum(oct_normal(guide)*visible["normal"], axis=-1)
    use_normal = (guide[..., 3] > 0) & valid
    # 2 mm absolute near-field floor and 0.1% at distance. The angular
    # agreement bound allows for octahedral quantization in the raster guide.
    matched = valid & (gpu["depth"] < 1) & (gpu_z > 0) & (error <= np.maximum(.002, .001*cpu_z))
    matched &= ~use_normal | (normal >= .995)
    report = dict(opaque=int(opaque(visible).sum()), interior=int(valid.sum()), matched=int(matched.sum()),
                  coverage=float(matched.sum()/max(1, valid.sum())), depthMeters=stats(error[valid]),
                  matchedDepthMeters=stats(error[matched]), normalDegrees=stats(
                      np.rad2deg(np.arccos(np.clip(normal[use_normal], -1, 1)))))
    return matched, gpu_z, report


def common_masks(cases, matched, depths, materials, active):
    """Persistent CPU event classes intersected with independently measured receptor support."""
    check(len(cases) == len(matched) == len(depths) == len(materials) == len(active) == 4,
          "Need all four object ticks")
    supported = np.logical_and.reduce(matched)
    stable_slot = np.all(np.asarray(materials) == materials[0], axis=0)
    # Primary events must be visible in measured depth in the corresponding
    # direction, not just in a CPU render. Check the three later frames.
    delta = np.asarray(depths[1:]) - depths[0]
    checks = dict(primaryReveal=(delta > .002).all(axis=0),
                  primaryOcclude=(delta < -.002).all(axis=0))
    # Shader material IDs are runtime slots, not Cooked material indices.
    # Only compare the slot to itself over the four actual presentations.
    reflection = stable_slot & np.logical_and.reduce(active)
    masks, summary = {}, {}
    for name in GROUPS:
        stable = np.logical_and.reduce([c[name] for c in cases])
        common = stable & supported
        verified = common & checks.get(name, reflection)
        masks[name] = verified
        summary[name] = dict(stableCPU=int(stable.sum()), commonOpaque=int(common.sum()),
                             verified=int(verified.sum()), gpuDepthShiftMeters=stats(np.abs(delta[:, verified])))
    check((masks["primaryReveal"] | masks["primaryOcclude"]).any(), "No verified primary visibility change")
    check((masks["reflectionReveal"] | masks["reflectionOcclude"]).any(),
          "No verified unchanged receiver with an ideal reflected-object transition")
    return masks, summary


def describe(gpu, mask):
    counts = np.bincount(gpu["reason"][mask], minlength=8)
    used = mask & gpu["active"]
    return dict(pixels=int(mask.sum()), active=int(used.sum()), reasons=counts.tolist(),
                beta=stats(gpu["beta"][used]), age=stats(gpu["history"][..., 3][used]),
                gpuThinNearest=int((used & (gpu["raw"][..., 3] < 0) & (gpu["raw"][..., 3] > -65504)).sum()))


def run(tag, host, series):
    import evidence
    from evidence import capture, readback, verify, digest
    import run as reference
    check(Path(reference.__file__).resolve() == REF/"run.py", "Wrong CPU runner")
    folder = capture.destination(tag)
    pins = {p: digest(p) for p in (Path(__file__).resolve(), Path(evidence.__file__), Path(capture.__file__),
            Path(capture.events.__file__), Path(readback.__file__), Path(reference.__file__), HERE/"ObjectEvent.h")}
    proof = evidence.bind(host, pins)
    exe = capture.HOME/host/EXE
    check(proof["schema"] == BUILD and proof["image"] == EXE and digest(exe) == proof["sha256"] and
          exe.resolve(strict=True) == exe and not list(exe.parent.glob("*.dll")), "Unverified witness executable")
    pins[exe] = proof["sha256"]
    pins.update({Path(k): v for k, v in proof["sources"].items()})
    pins.update({p: digest(p) for p in capture.STOCK.parent.glob("*.dll")})
    doc, rows = evidence.group(series, pins)
    check(doc["suite"] == "object" and doc["backend"] in ("dx12", "vulkan"), "Expected an object series")
    package = capture.HOME/series/"app/Assets/AuthoredLivingRoomCooked"
    _, assets = capture.assets()
    for original, sha in assets.items():
        staged = package/original.relative_to(capture.PACKAGE)
        check(staged.resolve(strict=True) == staged and doc["pins"][str(original)] == sha, "Foreign Cooked data")
        pins[staged] = sha
    verify(pins)
    camera_records, cameras, inputs = [], [], []
    prefix = []
    for tick in TICKS:
        row, source = rows["object", tick, capture.SEEDS[0]]
        track = evidence.track(source, row)
        check(track[:len(prefix)] == prefix, "Object replay changed the earlier camera trajectory")
        prefix = track
        camera = capture.events.verify(source, row["frame"], tick, row["seed"], "object")
        check(camera == row["controls"]["camera"] and
              Path(capture.read(source/"sample.json")["assetRoot"]) ==
              (Path(doc["sensor"])/"Assets/AuthoredLivingRoomCooked" if "sensor" in doc else package),
              "Unbound object camera")
        if tick >= 118:
            room_transform(package/"cooked/grey-white-room-v1/living_room_extended.rva", camera["objects"][0])
        camera_records.append(capture.events.RECORD.pack(row["frame"], *track[-1]))
        cameras.append(camera)
        inputs.append((row, source))
    folder.mkdir()
    result = dict(schema="RVX.Specular.Witness.v1", passed=False, series=series, host=host, backend=doc["backend"],
                  ticks=TICKS, frames={}, grid=[360, 640], pixelOffset=[2, 2], stride=4,
                  scope="Ideal central mirror geometry only. Matched primary visibility does not prove secondary "
                        "GGX hits, irradiance, shadow response or transmission. Thin/sky transitions excluded.",
                  pins={str(p): v for p, v in pins.items()})
    try:
        journal, output = folder/"sensors.bin", folder/"geometry.bin"
        journal.write_bytes(b"".join(camera_records))
        result["command"] = list(map(str, [exe, package, journal, output]))
        reference.launch(folder, "witness", result["command"])
        check(output.stat().st_size == 2*len(TICKS)*np.prod(SHAPE)*PIXEL.itemsize and
              journal.read_bytes() == b"".join(camera_records), "Changed sensor or geometry extent")
        data = np.memmap(output, mode="r", dtype=PIXEL, shape=(2, len(TICKS), *SHAPE))
        cases, matched, depths, slots, active = [], [], [], [], []
        for i, (row, source) in enumerate(inputs):
            tick = row["tick"]
            validate_grid(data[:, i])
            case = classify(data[0, i], data[1, i])
            visible = data[int(tick >= 118), i]["primary"]
            gpu = readback.read(source)
            common, z, report = compare(cameras[i], visible, gpu)
            cases.append(case)
            matched.append(common)
            depths.append(z)
            slots.append(gpu["material"])
            active.append(gpu["active"])
            result["frames"][str(tick)] = dict(frame=row["frame"], pose="before" if tick < 118 else "after",
                support=report, cpu={k: int(mask.sum()) for k, mask in case.items()},
                gpuMaterialSlots=int(np.unique(gpu["material"][common]).size))
        masks, result["groups"] = common_masks(cases, matched, depths, slots, active)
        for row, source in inputs:
            gpu = readback.read(source)
            result["frames"][str(row["tick"])]["groups"] = {k: describe(gpu, m) for k, m in masks.items()}
        layers = {"cpu_"+name: np.stack([c[name] for c in cases]) for name in cases[0]}
        np.savez_compressed(folder/"masks.npz", **layers, **masks, matched=np.stack(matched))
        result["files"] = {p.name: digest(p) for p in (journal, output, folder/"masks.npz", folder/"witness.log")}
        verify(pins)
        result["passed"] = True
    except Exception as exc:
        result["failure"] = f"{type(exc).__name__}: {exc}"
        raise
    finally:
        capture.write_json(folder/"result.json", result)


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("tag")
    cli.add_argument("--build", action="store_true")
    cli.add_argument("--host")
    cli.add_argument("--series")
    args = cli.parse_args()
    if args.build and not (args.host or args.series):
        build(args.tag)
    elif not args.build and args.host and args.series:
        run(args.tag, args.host, args.series)
    else:
        cli.error("Use either --build or --host BUILD --series OBJECT")
