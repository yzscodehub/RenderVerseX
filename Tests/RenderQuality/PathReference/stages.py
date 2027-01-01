"""Read the fixed Hero post-SSR surface via the pinned G3 pass-through probe."""
import argparse
import importlib.util
from pathlib import Path
import shutil
import sys

import numpy as np

HERE = Path(__file__).resolve().parent
GI = HERE.parent/"DynamicGI"
PROOF = GI/"Reflections/Fallback/StageProof"


def dependencies():
    # Both suites import siblings by unqualified name. Keep the caller's modules intact.
    names = ("run", "build_ref", "build", "instrument", "replay", "room", "lights", "probes", "response",
             "layered", "compare", "study_finish", "catalog_parity", "contact", "study", "cook", "support", "measure")
    original = {name: sys.modules.pop(name, None) for name in names}
    previous = sys.path.copy()
    try:
        loaded = []
        for path in (HERE/"run.py", PROOF/"replay.py"):
            sys.path.insert(0, str(path.parent))
            spec = importlib.util.spec_from_file_location(path.stem, path)
            module = importlib.util.module_from_spec(spec)
            sys.modules[path.stem] = module
            spec.loader.exec_module(module)
            loaded.append(module)
        paths = [Path(sys.modules[name].__file__).resolve() for name in names]
        return *loaded, paths
    finally:
        sys.path[:] = previous
        for name, module in original.items():
            sys.modules.pop(name, None)
            if module is not None:
                sys.modules[name] = module


reference, replay, MODULES = dependencies()
check, sha, read = replay.check, replay.sha, replay.read
WIDTH, HEIGHT = replay.WIDTH, replay.HEIGHT
FOLDER = "fixed-120-local-wide-copy"
HOST = "8ac199cf2c46730f22eb3e94d33b0aef2a647050f4d0aa7dfc6bd26aba3a7175"
COOK = {"dx12": "b855d7cbba8768692dec6d42a8bfa47203859bc70db273ab3a60c668fbe80676",
        "vulkan": "82677bbfddffaa77e45c67d76aa640b91d62e53d41b372d75a8679ceb524c705"}
JITTER = np.array([(0, -1/6), (-1/4, 1/6), (1/4, -7/18), (-3/8, -1/18),
                   (1/8, 5/18), (-1/8, -5/18), (3/8, 1/18), (-7/16, 7/18)])


def inputs(backend):
    host, cook = replay.HOME/"split-host", replay.HOME/("split-cook-"+backend)
    check(host.resolve(strict=True) == host and cook.resolve(strict=True) == cook and
          sha(host/"result.json") == HOST and sha(cook/"result.json") == COOK[backend], "Unverified split probe")
    program, shaders, pins = replay.setup(host, cook, backend)
    camera, assets = reference.assets()
    pins.update(assets)
    pins.update({p: sha(p) for p in [*MODULES, Path(__file__).resolve(), reference.PACKAGE/".rvx-authored-scene-ready",
                                    replay.BIN/"Assets/Samples/renderverse-samples.json", *replay.BIN.glob("*.dll")]})
    pins.update({cook/"Shaders"/k: h for k, h in shaders.items()})
    reference.verify(pins)
    return program, cook, shaders, camera, pins


def hero_matrix(camera):
    eye = np.array(camera["position"])
    forward = np.array(camera["target"]) - eye
    forward /= np.linalg.norm(forward)
    right = np.cross(forward, [0, 1, 0])
    right /= np.linalg.norm(right)
    up = np.cross(right, forward)
    focal = 1/np.tan(np.deg2rad(camera["verticalFieldOfViewDegrees"])/2)
    near, far = camera["nearPlane"], camera["farPlane"]
    rows = np.array([right*focal*HEIGHT/WIDTH, up*focal, forward*far/(far-near), forward])
    matrix = np.column_stack((rows, -rows@eye))
    matrix[2, 3] -= near*far/(far-near)
    return matrix


def cameras(raw, frame, camera, controls):
    check(raw and len(raw) % replay.CAMERA.size == 0, "Truncated journal")
    records = list(replay.CAMERA.iter_unpack(raw))
    seq = [row[0] for row in records]
    check(seq[0] > 0 and all(a < b for a, b in zip(seq, seq[1:])) and frame in seq, "Unbound camera")
    end = seq.index(frame)+1
    check(end >= 120 and seq[end-120:end] == list(range(frame-119, frame+1)) and
          [r[1] for r in records[end-120:end]] == list(range(120)), "Missing deterministic interval")
    base = hero_matrix(camera)
    for i, row in enumerate(records):
        tick = row[1]
        check(np.isfinite(row[2:38]).all() and row[37:] ==
              (1000, WIDTH, HEIGHT, 4, (tick ^ (2603*0x9e3779b9)) & 0xffffffff), "Invalid lens range, seed or spp")
        vp = np.array(row[2:18]).reshape(4, 4).T
        inv = np.array(row[18:34]).reshape(4, 4).T
        check(np.max(np.abs(vp@inv-np.eye(4))) < 0.0005, "Inconsistent inverse projection")
        if i < end-120:
            continue  # Residency warmup can use the uninitialized scene's default camera.
        expected = base.copy()
        expected[:2] -= (JITTER[tick % 8] / [WIDTH/2, HEIGHT/2])[:, None]*base[3]
        check(np.max(np.abs(vp-expected)) < 0.00001 and
              np.max(np.abs(np.array(row[34:37])-camera["position"])) < 1.e-6, "Hero view drift")
    check(all(np.allclose(controls[k], JITTER[j], rtol=0, atol=1.e-6)
              for k, j in (("jitter", -1), ("previousJitter", -2))), "Receipt jitter mismatch")
    row = records[end-1]
    return dict(frame=frame, simulationTick=row[1], preRoll=end-120, tail=len(records)-end,
                vp=np.array(row[2:18]).reshape(4, 4).T.tolist(),
                inverseVP=np.array(row[18:34]).reshape(4, 4).T.tolist(), eye=list(row[34:37]))


def arrays(planes, journal, exposure):
    check(abs(exposure-1/2.4) < 1.e-6, "Expected EV100 1")
    depth = planes["depth"][:, :, 0].astype(np.float32)
    color = planes["postSSR"][:, :, :3].astype(np.float32)/np.float32(exposure)
    check(depth.shape == (360, 640) and color.shape == (360, 640, 3) and np.isfinite(color).all() and
          np.isfinite(depth).all() and 0 <= depth.min() <= depth.max() <= 1, "Invalid stage values")
    # StageReadback.hlsli selects (pixel & 3) == 2. Unproject the exact raster
    # texel centers with RayTracedDiffuseGI.hlsl's top-down UV and ZO depth.
    y, x = np.mgrid[2:HEIGHT:4, 2:WIDTH:4]
    clip = np.stack(((x+.5)*2/WIDTH-1, 1-(y+.5)*2/HEIGHT, depth, np.ones_like(depth)), axis=-1)
    world = clip @ np.asarray(journal["inverseVP"]).T
    valid = (depth < 1) & (np.abs(world[:, :, 3]) > 1.e-10)
    distance = np.zeros_like(depth)
    distance[valid] = np.linalg.norm(world[valid, :3]/world[valid, 3:4]-journal["eye"], axis=1)
    check(np.isfinite(distance).all(), "Nonfinite surface distance")
    return dict(postSSR=color, depth=depth, distance=distance)


def validate(folder, app, capture):
    command = read(folder/"command.json")
    diagnostic = read(folder/"sample.json")
    d, v = diagnostic["renderDiagnostics"], diagnostic["visualContractReceipt"]
    execution = v["renderExecutionReceipt"]
    passes = [p for f in execution["features"] for p in f["graphPassNames"]]
    check(command["args"][0] == str(app/replay.EXE) and command["settings"]["RVX_ROOM_RETRACE"] == "copy" and
          all(passes.count(k) == 1 for k in replay.lab.PASSES) and
          execution["viewIdentity"]["cameraEntityPacked"] == v["captureCameraEntityPacked"] and
          v["captureCarryingFrameSequence"] == capture["frame"] == diagnostic["presentedFrameSequence"],
          "Different pass or camera")
    check(all(d[k] == 0 for k in ("renderSceneLightCount", "renderSceneValueLightCount",
                                  "pointLightRequestedCount", "spotLightRequestedCount",
                                  "nativeValidationWarningCount", "nativeValidationErrorCount",
                                  "nativeValidationCorruptionCount")), "Unexpected lights or dirty diagnostics")
    catalog = read(reference.PACKAGE/"catalog.json")
    check(len(diagnostic["assets"]) == 2 and
          {a["id"]: a["observedContentIdentity"] for a in diagnostic["assets"]} ==
          {a["id"]: a["contentIdentity"] for a in catalog["assets"]}, "Asset identity mismatch")


def main(tag, backend):
    root = reference.destination(tag)
    program, cook, shaders, camera, pins = inputs(backend)
    root.mkdir(parents=True)
    report = dict(schema="RVX.PathReference.Stages.v1", passed=False, backend=backend, camera=camera,
                  sourceFolder=FOLDER, pins={str(k): v for k, v in pins.items()},
                  grid=dict(x=2, y=2, stride=4, samples=360*640, width=WIDTH, height=HEIGHT))
    try:
        app = root/"app"
        files = replay.room.stage(app, cook/"Shaders")
        expected = {p.relative_to(replay.BIN).as_posix(): h for p, h in pins.items() if p.is_relative_to(replay.BIN)}
        expected.update({"Shaders/"+k: h for k, h in shaders.items()})
        check(files == expected, "Stage diverged from Release")
        shutil.copyfile(program, app/replay.EXE)
        expected[replay.EXE] = pins[program]
        check(replay.inventory(app) == expected, "Unexpected staged inputs")
        capture = replay.finish.launch(root, app, backend, 120, False, True, True, production=True,
                                       label="-copy", retrace="copy")
        folder = root/FOLDER
        check(capture["name"] == FOLDER and replay.inventory(folder) == capture["files"], "Unexpected capture")
        validate(folder, app, capture)
        frame, controls = capture["frame"], capture["controls"]
        journal = cameras((folder/"camera.bin").read_bytes(), frame, camera, controls)
        planes, readback = replay.decode((folder/"retrace.bin").read_bytes(),
                                        (folder/"host.log").read_text(encoding="utf8", errors="replace"), frame)
        for name, data in arrays(planes, journal, controls["preExposure"]).items():
            with (root/(name+".npy")).open("xb") as out:
                np.save(out, data, allow_pickle=False)
        reference.verify(pins)
        check(replay.inventory(app) == expected and replay.inventory(folder) == capture["files"], "Changed readback")
        report.update(frame=frame, preExposure=controls["preExposure"], jitter=controls["jitter"],
                      readback=readback, journal=journal, capture=capture, files=replay.inventory(root), passed=True)
    except Exception as exc:
        report["failure"] = f"{type(exc).__name__}: {exc}"
        raise
    finally:
        replay.write(root/"result.json", report)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--backend", choices=tuple(COOK), required=True)
    main(**vars(parser.parse_args()))
