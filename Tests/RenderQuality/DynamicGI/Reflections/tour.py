"""Check real-camera clearance and both tour endpoints against the original rear-wall failure."""
import argparse
from hashlib import sha256
import json
import math
from pathlib import Path
import re
import sys

import numpy as np

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[3]
RELEASE = ROOT/"build/win_x64_release"
CAPTURES = RELEASE/"RealScene/Captures"
HOST = RELEASE/"Samples/RenderVerseSamples/Release"
ASSETS = HOST/"Assets/AuthoredLivingRoomCooked"
MODEL = ASSETS/"cooked/grey-white-room-v1/living_room_extended.rva"
MESH = MODEL.parent/"living_room_extended.rvdeps/meshes.rva"
SCENE = ROOT/"Samples/RenderVerseSamples/Showcases/LivingRoom/Scene.json"
OLD_SCENE = "89ed4881417b0ea4d0eedc8ec26e2bfd0bcb1b46b93fbef28fb4e67426b5f42c"
sys.path.insert(0, str(HERE.parents[1]/"GorgeGeometry"))
import geometry_projection as geo


def require(value, message):
    if not value:
        raise ValueError(message)


def read(path):
    return json.loads(path.read_bytes())


def digest(path):
    with path.open("rb") as handle:
        return sha256(handle.read()).hexdigest()


def luma_metrics(rgb):
    require(rgb.dtype == np.uint8 and rgb.shape == (1440, 2560, 3), "Expected a complete 2K RGB8 frame")
    values = (rgb.astype(np.uint16) @ np.array([54, 183, 19], np.uint16)) >> 8
    def percentiles(area):
        counts = np.bincount(area.ravel(), minlength=256).cumsum()
        lo, hi = np.searchsorted(counts, [math.ceil(area.size*x) for x in (.05, .95)])
        return dict(p05=int(lo), p95=int(hi), spread=int(hi-lo))
    return dict(full=percentiles(values), sample=percentiles(values[8::16, 8::16]))


def camera_clearance(triangles, points, near, fov):
    # A segment between two offsets encloses every smoothstep interpolation.
    # An AABB separation is a lower bound even when closest points are not
    # on the segment or triangle itself. Include all near corners in a sphere.
    require(triangles.ndim == 3 and triangles.shape[1:] == (3, 3) and len(triangles) and
            np.isfinite(triangles).all() and np.isfinite(points).all() and len(points) > 1 and
            0 < near and 0 < fov < 180, "Invalid geometry or camera")
    low, high = triangles.min(1), triangles.max(1)
    radius = near*math.sqrt(1+(1+(16/9)**2)*math.tan(math.radians(fov)/2)**2)
    gaps = []
    for a, b in zip(points[:-1], points[1:], strict=True):
        gap = np.maximum(0., np.maximum(low-np.maximum(a, b), np.minimum(a, b)-high))
        gaps.append(float(np.linalg.norm(gap, axis=1).min()))
    return dict(nearCornerRadius=radius, gaps=gaps, minimumMargin=min(gaps)-radius)


def intersections(triangles, a, b):
    # Finite, two-sided segment. Only used for the wall-crossing witness.
    p, q, r = triangles.transpose(1, 0, 2)
    e1, e2 = q-p, r-p
    h = np.cross(b-a, e2)
    det = np.sum(e1*h, axis=1)
    valid = np.abs(det) > 1.e-12
    reciprocal = np.divide(1., det, out=np.zeros_like(det), where=valid)
    v = a-p
    cross = np.cross(v, e1)
    u = reciprocal*np.sum(v*h, axis=1)
    w = reciprocal*(cross @ (b-a))
    t = reciprocal*np.sum(e2*cross, axis=1)
    return t[valid & (u >= 0) & (w >= 0) & (u+w <= 1) & (t >= 0) & (t <= 1)]


def trajectory():
    fields = geo._fields(MODEL.read_bytes())
    require((MODEL.parent/bytes.fromhex(fields["meshArtifact"]).decode()).resolve() == MESH, "Unbound room mesh")
    data = MESH.read_bytes()
    meshes = {i: geo._read_mesh(data, i) for i in range(65)}
    nodes = geo._instances(fields, meshes)
    triangles = []
    wall = None
    for record in nodes:
        mesh = meshes[record["meshIndex"]]
        matrix = np.asarray(record["worldMatrix"])
        positions = mesh.positions @ matrix[:3, :3].T + matrix[:3, 3]
        triangles.append(positions[mesh.triangles])
        if record["sourceNodeName"] == "33_Walls":
            wall = triangles[-1]
    require(wall is not None and len(nodes) == 65, "The expected cooked room is missing")
    room, = [s for s in read(ASSETS/"renderverse-samples.json")["samples"] if s["id"] == "authored-living-room"]
    hero, = [c for c in room["cameraBookmarks"] if c["id"] == "hero"]
    keys = read(SCENE)["tour"]
    require([k["tick"] for k in keys] == [0, 180, 420, 620] and room["captureTicks"] == [120, 360],
            "The tour or its legal capture ticks changed")
    # Prove that only the signs of the three X offsets changed.
    before = SCENE.read_bytes().replace(b"\r\n", b"\n")
    for key in keys[1:]:
        x = key["cameraOffset"][0]
        require(x < 0., "Camera moves behind Hero")
        before = before.replace(f"        {x},\n".encode(), f"        {-x},\n".encode(), 1)
    require(sha256(before).hexdigest() == OLD_SCENE, "Unrelated tour or style changes")
    eye = np.asarray(hero["position"])
    old = np.array([k["cameraOffset"] for k in json.loads(before)["tour"]])+eye
    new = np.array([k["cameraOffset"] for k in keys])+eye
    hits = intersections(wall, old[0], old[1])
    require(len(hits) and np.array_equal(new[0], eye), "Missing rear-wall crossing or moved static camera")
    first = float(hits.min())
    crossed = next(t for t in range(181) if (t/180)**2*(3-2*t/180) >= first)
    all_faces = np.concatenate(triangles)
    clearance = camera_clearance(all_faces, new, hero["nearPlane"], hero["verticalFieldOfViewDegrees"])
    require(crossed == 34 and clearance["minimumMargin"] > 0.0001, "Missing continuous near-plane clearance")
    return dict(sourceMeshes=len(meshes), triangles=len(all_faces), previousFirstCrossingTick=crossed,
                eyeX=float(eye[0]), wallX=float(eye[0]+first*(old[1, 0]-eye[0])), **clearance)


def capture(tag, api, tick, moving, profile, original, pins):
    folder = CAPTURES/tag
    doc = read(folder/"study.json")
    require(doc["schema"] == "RVX.RealSceneStudy" and doc["runId"] == tag and doc["backend"] == api and
            doc["configuration"] == "Release" and doc["view"] == "hero" and doc["showcaseProfile"] == profile and
            doc["captureTick"] == tick and doc.get("showcaseTour", False) is moving and
            (doc["width"], doc["height"]) == (2560, 1440), "Unexpected capture conditions")
    result, = doc["results"]
    stem = "authored-living-room-deferred"
    pins[folder/"study.json"] = digest(folder/"study.json")
    for key, suffix in (("reportSha256", ".json"), ("imageSha256", ".ppm"), ("nativeSha256", "-native.json")):
        file = folder/(stem+suffix)
        pins[file] = result[key].lower()
        require(digest(file) == pins[file], "Changed native, frame or capture evidence")
    report = read(folder/(stem+".json"))
    native = read(folder/(stem+"-native.json"))
    receipt = report["visualContractReceipt"]
    require(receipt["manifestContentSha256"].lower() == pins[ASSETS/"renderverse-samples.json"] and
            receipt["cameraBookmarkId"] == "hero" and receipt["deterministicSeed"] == 2603 and
            Path(result["catalog"]) == Path(report["catalogPath"]) == ASSETS/"catalog.json" and
            result["catalogSha256"].lower() == pins[ASSETS/"catalog.json"] and
            Path(result["report"]) == folder/(stem+".json") and Path(report["screenshotPath"]) == folder/(stem+".ppm")
            and report["showcaseProfile"] == profile and report["sampleName"] == "authored-living-room",
            "Capture and offline geometry must use the same asset, manifest, seed and camera")
    require(report["pass"] is True and report["backend"] == api and report["actualRenderPath"] == "direct" and
            report["assetLoaded"] and Path(report["assetPath"]) == MODEL and
            report["validationRunId"] == result["runId"] == tag+"-"+stem and
            report.get("showcaseTour", False) is moving and report["visualContractReceipt"]["captureTick"] == tick and
            native["available"] and native["readComplete"] and
            not any(native[k] for k in ("warningCount", "errorCount", "corruptionCount")), "Unverified room capture")
    raw = (folder/(stem+".ppm")).read_bytes()
    header = b"P6\n2560 1440\n255\n"
    require(raw.startswith(header), "Unexpected readback header")
    pixels = np.frombuffer(raw, "u1", offset=len(header)).reshape(1440, 2560, 3)
    image = luma_metrics(pixels)
    failed = original and moving
    require(all((region["spread"] < 16) == failed for region in image.values()),
            "Old collision must fail both contrast checks and corrected views must pass")
    item = dict(tag=tag, image=image, imageSha256=result["imageSha256"].lower(),
                exe=doc["executableSha256"].lower(), fixture=doc["shaderFixtureSha256"],
                shaders=sha256(json.dumps(doc["shaders"], sort_keys=True).encode()).hexdigest())
    if profile == "cinematic":
        r = report["renderDiagnostics"]
        t = r["presentedSSRTrace"]
        frame = report["presentedFrameSequence"]
        hits, rays = r["diffuseGIHits"], r["diffuseGIRays"]
        require(doc["roomGISeed"] == 2603 and doc["roomExposureEV100"] == 1. and doc["roomGISsr"] and
                doc["roomGIView"] == "beauty" and r["diffuseGIRequested"] and r["diffuseGICompleted"] and
                r["diffuseGIHistorySampled"] and r["diffuseGIHistoryCommitted"] and not r["diffuseGIInvalidSamples"] and
                r["diffuseGIFrameSequence"] == r["diffuseGIHistoryFrameSequence"] == frame == t["frameSequence"] and
                frame == report["visualContractReceipt"]["captureCarryingFrameSequence"] and
                all(t[k] for k in ("presented", "graphExecutionFinalized", "executed", "hiZBuilt", "traceScheduled"))
                and t["hiZMipCount"] == t["hiZPassCount"] == 12 and t["tracePassCount"] == t["resolvePassCount"] == 1
                and not r["litReflectionRays"] and 0 < hits <= rays and (100*hits < rays) == failed,
                "Unexpected same-frame GI, history, or reflection evidence")
        item.update(hits=hits, rays=rays, hitRatio=hits/rays, frame=frame)
    return item


def main(tag):
    require(Path.cwd().resolve() == ROOT and re.fullmatch("[a-z][a-z0-9-]{0,45}", tag), "Use a fresh local tag")
    root = ROOT/"build/G3"/tag
    require(root.parent.resolve() == root.parent, "Redirected result root")
    root.mkdir()
    pins = {p: digest(p) for p in (MODEL, MESH, ASSETS/"renderverse-samples.json", ASSETS/"catalog.json", SCENE,
                                   HOST/"RenderVerseSamplesCooked.exe", Path(__file__).resolve(),
                                   Path(geo.__file__).resolve(), ROOT/"Samples/Common/Private/SampleRunner.cpp",
                                   ROOT/"Samples/RenderVerseSamples/Tools/CaptureRealScenes.ps1")}
    doc = dict(schema="RVX.Room.Tour.v1", passed=False, runs={})
    try:
        doc["geometry"] = trajectory()
        for api in ("dx12", "vulkan"):
            items = doc["runs"][api] = {}
            for original in (True, False):
                prefix = "ssr" if original else "inside"
                for tick, moving in ((120, False), (120, True), (360, True)):
                    name = "tour" if moving else "static" if original and api == "dx12" else "fixed"
                    key = f"{prefix}-{name}-{tick}-{api}"
                    items[key] = capture(key, api, tick, moving, "cinematic", original, pins)
            for tick in (120, 360):
                key = f"inside-realtime-{tick}-{api}"
                items[key] = capture(key, api, tick, True, "realtime", False, pins)
            require(len({(row["fixture"], row["shaders"]) for row in items.values()}) == 1 and
                    all(row["exe"] == pins[HOST/"RenderVerseSamplesCooked.exe"] for key, row in items.items()
                        if key.startswith("inside-")) and
                    len({row["exe"] for key, row in items.items() if key.startswith("ssr-")}) == 1 and
                    len({row["imageSha256"] for key, row in items.items() if key.startswith("inside-")}) == 5,
                    "Missing distinct views or drifted program identity")
        require(all(p.resolve(strict=True) == p and digest(p) == value for p, value in pins.items()), "Evidence drift")
        doc["pins"] = {p.relative_to(ROOT).as_posix(): h for p, h in pins.items()}
        doc["passed"] = True
    except Exception as error:
        doc["error"] = str(error)
        raise
    finally:
        with (root/"result.json").open("x", encoding="utf8") as out:
            json.dump(doc, out, allow_nan=False, indent=2)
    print("Verified room clearance and 16 paired capture controls", root/"result.json")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    main(**vars(parser.parse_args()))
