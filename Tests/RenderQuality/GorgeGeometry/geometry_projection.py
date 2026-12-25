"""Estimate projected triangle work for the two cooked Rainfall Gorge rock meshes."""

import argparse
from dataclasses import dataclass
from functools import lru_cache
from hashlib import sha256
from itertools import product
import json
import mmap
from pathlib import Path

import numpy as np


ROOT = Path(__file__).resolve().parents[3]
PACKAGE = ROOT / "build/win_x64_release/Samples/RenderVerseSamples/Release/Assets/RainfallGorgeCooked"
MODEL_ID = "rainfall-gorge-v1"
MESH_INDICES = (211, 212)
EXTENT = (2560, 1440)
TICKS = (22, 23, 24)
CLIP_PLANES = np.array([
    [1., 0., 0., 1.], [-1., 0., 0., 1.],
    [0., 1., 0., 1.], [0., -1., 0., 1.],
    [0., 0., 1., 0.], [0., 0., -1., 1.],
])
PLANE_BITS = 1 << np.arange(6, dtype=np.uint8)
AREA_EPSILON_PX2 = 1.e-10


@dataclass(frozen=True)
class Mesh:
    index: int
    name: str
    material_index: int
    positions: np.ndarray
    triangles: np.ndarray
    index_type: str


def _fields(header):
    return dict(line.split("=", 1) for line in header.decode("utf8").splitlines() if "=" in line)


def _locate(data, marker, start=0):
    offset = data.find(marker, start)
    if offset < 0:
        raise ValueError(f"Missing cooked mesh marker {marker!r}")
    return offset


def _read_mesh(data, index):
    key = f"mesh.{index}."
    start = _locate(data, f"RVX_MESH_{index}_BEGIN".encode())
    marker = _locate(data, f"RVX_MESH_{index}_INDEX_DATA_BEGIN".encode(), start)
    header = _fields(data[start:marker])
    if (header[key+"subMeshCount"] != "1" or header[key+"primitive"] != "Triangles"
            or header[key+"writtenLODCount"] != "1"):
        raise ValueError(f"Unexpected LOD or submesh layout for mesh {index}")
    count = int(header[key+"subMesh.0.indexCount"])
    offset = int(header[key+"subMesh.0.indexOffset"])
    vertices = int(header[key+"vertexCount"])
    if count <= 0 or count % 3 or offset < 0 or offset+count > int(header[key+"indexCount"]):
        raise ValueError(f"Invalid index range for mesh {index}")
    index_type = header[key+"indexType"]
    dtype = np.dtype({"UInt16": "<u2", "UInt32": "<u4"}[index_type])
    index_start = _locate(data, b"\n", marker) + 1 + offset*dtype.itemsize
    indices = np.frombuffer(data, dtype, count, index_start).astype(np.intp)
    indices += int(header[key+"subMesh.0.baseVertex"])
    if indices.min() < 0 or indices.max() >= vertices:
        raise ValueError(f"Vertex index outside mesh {index}")
    position_attributes = [
        f"{key}attribute.{attribute}."
        for attribute in range(int(header[key+"attributeCount"]))
        if header[f"{key}attribute.{attribute}.name"] == "position"
    ]
    if len(position_attributes) != 1:
        raise ValueError(f"Expected one position attribute in mesh {index}")
    attribute_key = position_attributes[0]
    if (header[attribute_key+"type"] != "Float" or header[attribute_key+"components"] != "3"
            or int(header[attribute_key+"byteSize"]) != vertices*12):
        raise ValueError(f"Unexpected position format in mesh {index}")
    attribute = attribute_key.split(".")[-2]
    marker = _locate(data, f"RVX_MESH_{index}_ATTRIBUTE_{attribute}_DATA_BEGIN name=position".encode(), marker)
    position_start = _locate(data, b"\n", marker) + 1
    positions = np.frombuffer(data, "<f4", vertices*3, position_start).astype(np.float64).reshape(-1, 3)
    if not np.isfinite(positions).all():
        raise ValueError(f"Non-finite position in mesh {index}")
    return Mesh(index, header[key+"name"], int(header[key+"subMesh.0.materialId"]),
                positions, indices.reshape(-1, 3), index_type)


def _node_transforms(fields):
    count = int(fields["nodeCount"])
    parent = [int(fields[f"node.{i}.parent"]) for i in range(count)]

    def vector(key, axes):
        return np.array([float(fields[f"{key}.{axis}"]) for axis in axes])

    @lru_cache(maxsize=None)
    def resolve(index, seen=()):
        if index in seen or not 0 <= index < count:
            raise ValueError(f"Invalid baked node hierarchy at index {index}")
        key = f"node.{index}."
        quaternion = vector(key+"rotation", "wxyz")
        length = np.linalg.norm(quaternion)
        if not np.isfinite(length) or length <= 0.:
            raise ValueError(f"Invalid baked node quaternion at index {index}")
        w, x, y, z = quaternion/length
        rotation = np.array([
            [1-2*(y*y+z*z), 2*(x*y-z*w), 2*(x*z+y*w)],
            [2*(x*y+z*w), 1-2*(x*x+z*z), 2*(y*z-x*w)],
            [2*(x*z-y*w), 2*(y*z+x*w), 1-2*(x*x+y*y)],
        ])
        local = np.eye(4)
        local[:3, :3] = rotation * vector(key+"scale", "xyz")
        local[:3, 3] = vector(key+"position", "xyz")
        if not np.isfinite(local).all():
            raise ValueError(f"Invalid baked node transform at index {index}")
        current = fields[key+"active"] == "1"
        if parent[index] == -1:
            return local, (index,), current
        upper, chain, live = resolve(parent[index], (*seen, index))
        return upper @ local, (*chain, index), current and live

    return resolve


def _aabb_corners(lo, hi):
    return np.array([[x, y, z, 1.] for x, y, z in product(*zip(lo, hi, strict=True))])


def _instances(fields, meshes):
    resolve = _node_transforms(fields)
    records = []
    for index in range(int(fields["nodeCount"])):
        key = f"node.{index}."
        for ordinal in range(int(fields[key+"meshIndexCount"])):
            mesh_index = int(fields[key+f"meshIndex.{ordinal}"])
            if mesh_index not in meshes:
                continue
            world, chain, active = resolve(index)
            if not active or fields[key+"skinIndex"] != "-1" or fields[key+"meshIndexCount"] != "1":
                raise ValueError(f"Unexpected instance type for source node {index}")
            mesh = meshes[mesh_index]
            if int(fields[key+"material.0"]) != mesh.material_index:
                raise ValueError(f"Unexpected material remap at source node {index}")
            transformed_bounds = _aabb_corners(mesh.positions.min(0), mesh.positions.max(0)) @ world.T
            determinant = float(np.linalg.det(world[:3, :3]))
            if abs(determinant) <= 1.e-12:
                raise ValueError(f"Singular transform on source node {index}")
            records.append({
                "nodeIndex": index,
                "sourceNodeName": bytes.fromhex(fields[key+"name"]).decode("utf8"),
                "sourceNodeChain": list(chain),
                "modelAssetId": MODEL_ID,
                "meshIndex": mesh_index,
                "meshOrdinal": ordinal,
                "submeshIndex": 0,
                "materialIndex": mesh.material_index,
                "worldMatrix": world.tolist(),
                "worldDeterminant": determinant,
                "worldBounds": {
                    "min": transformed_bounds[:, :3].min(0).tolist(),
                    "max": transformed_bounds[:, :3].max(0).tolist(),
                },
            })
    if {record["meshIndex"] for record in records} != set(meshes):
        raise ValueError("One or more selected meshes have no baked node instances")
    return records


def _view_projection(bookmark, extent):
    eye = np.asarray(bookmark["position"], dtype=float)
    forward = np.asarray(bookmark["target"], dtype=float) - eye
    forward /= np.linalg.norm(forward)
    right = np.cross(forward, [0., 1., 0.])
    right /= np.linalg.norm(right)
    up = np.cross(right, forward)
    near, far = bookmark["nearPlane"], bookmark["farPlane"]
    focal_y = 1./np.tan(np.deg2rad(bookmark["verticalFieldOfViewDegrees"])/2.)
    focal_x = focal_y*extent[1]/extent[0]
    linear = np.column_stack((right*focal_x, up*focal_y, forward*far/(far-near), forward))
    return np.vstack((linear, -eye @ linear + [0., 0., -near*far/(far-near), 0.]))


def _apply_jitter(matrix, pixel_offset, extent):
    adjusted = matrix.copy()
    # ApplyRenderTemporalJitter adds its NDC offset to the projection's
    # view-Z column. The canonical RH view has view Z == -clip W.
    adjusted[:, :2] -= matrix[:, 3, None] * (2.*np.asarray(pixel_offset)/extent)
    return adjusted


def _frustum_relation(world_bounds, view):
    corners = _aabb_corners(world_bounds["min"], world_bounds["max"])
    values = corners @ view @ CLIP_PLANES.T
    if (values < 0.).all(0).any():
        return "outside"
    return "inside" if (values >= 0.).all() else "intersecting"


def _clip_homogeneous(polygon):
    for plane in CLIP_PLANES:
        distance = polygon @ plane
        inside = distance >= 0.
        if inside.all():
            continue
        if not inside.any():
            return None
        clipped = []
        for i, a in enumerate(polygon):
            j = (i+1) % len(polygon)
            if inside[i]:
                clipped.append(a)
            if inside[i] != inside[j]:
                clipped.append(a + (polygon[j]-a)*(distance[i]/(distance[i]-distance[j])))
        polygon = np.array(clipped)
    return polygon if len(polygon) >= 3 else None


def _screen(clip, extent):
    return (clip[..., :2]/clip[..., 3:4]*[1., -1.] + 1.) * np.asarray(extent)/2.


def _triangle_projection(clip, indices, extent):
    """Return original-triangle signed areas, clipped pixel bounds and classification counts."""
    vertex_codes = ((clip @ CLIP_PLANES.T < 0.) * PLANE_BITS).sum(1).astype(np.uint8)
    codes = vertex_codes[indices]
    inside = np.bitwise_or.reduce(codes, axis=1) == 0
    rejected = np.bitwise_and.reduce(codes, axis=1) != 0
    crossing = ~inside & ~rejected
    points = _screen(clip[indices[inside]], extent)
    a, b = points[:, 1]-points[:, 0], points[:, 2]-points[:, 0]
    signed = .5*(a[:, 0]*b[:, 1]-a[:, 1]*b[:, 0])
    positive = np.abs(signed) > AREA_EPSILON_PX2
    pixel_sets = [points[positive].reshape(-1, 2)]
    clipped_areas = []
    failed_clip = degenerate_clip = 0
    for triangle in indices[crossing]:
        polygon = _clip_homogeneous(clip[triangle])
        if polygon is None:
            failed_clip += 1
            continue
        pixels = _screen(polygon, extent)
        # Translation by the first point avoids subtracting large pixel
        # coordinates when evaluating a tiny clipped polygon.
        xy = pixels-pixels[0]
        area = .5*np.sum(xy[:, 0]*np.roll(xy[:, 1], -1) - xy[:, 1]*np.roll(xy[:, 0], -1))
        if abs(area) <= AREA_EPSILON_PX2:
            degenerate_clip += 1
            continue
        clipped_areas.append(area)
        pixel_sets.append(pixels)
    xy = np.concatenate(pixel_sets)
    bounds = None if not len(xy) else [xy.min(0).tolist(), xy.max(0).tolist()]
    return np.concatenate((signed[positive], clipped_areas)), bounds, {
        "unclipped": int(inside.sum()),
        "trivialReject": int(rejected.sum()),
        "straddling": int(crossing.sum()),
        "emptyAfterClip": failed_clip,
        "degenerate": int((~positive).sum()) + degenerate_clip,
        "projectedAfterClip": len(clipped_areas),
    }


def _area_statistics(area):
    return {
        "triangles": len(area),
        "underQuarterPx2": int(np.count_nonzero(area < .25)),
        "underOnePx2": int(np.count_nonzero(area < 1.)),
        "underFourPx2": int(np.count_nonzero(area < 4.)),
        "summedPx2": float(area.sum()),
        "p10p50p90Px2": np.quantile(area, [.1, .5, .9]).tolist() if len(area) else None,
    }


def _capture_frames(view, window, report):
    if (window["schema"] != "RVX.TemporalCaptureWindow" or window["schemaVersion"] != 1
            or (window["width"], window["height"]) != EXTENT):
        raise ValueError("Expected the 2K temporal capture window")
    contract = report["visualContractReceipt"]
    if (not report["pass"] or not contract["satisfied"]
            or contract["cameraBookmarkId"] != view or contract["captureTick"] != TICKS[-1]
            or report["sampleName"] != "rainfall-gorge" or report["actualRenderPath"] != "direct"
            or report["backend"] != "dx12" or contract["observedPipeline"] != "deferred"
            or report["quality"] != "high" or report["showcaseProfile"] != "realtime"
            or (report["width"], report["height"]) != EXTENT):
        raise ValueError("Main report does not match the requested N0 camera and render contract")
    frames = window["frames"]
    if tuple(frame["tick"] for frame in frames) != TICKS:
        raise ValueError(f"Expected capture ticks {TICKS}")
    end_sequence = contract["captureCarryingFrameSequence"]
    identity = [
        contract["captureSceneRuntimeId"], contract["captureCameraEntityPacked"],
        contract["captureSceneRevision"], contract["captureSurfaceGeneration"],
        contract["captureConfigurationRevision"],
    ]
    for ordinal, frame in enumerate(frames):
        matched = [
            frame["sceneRuntimeId"], frame["cameraIdentity"], frame["sourceSceneRevision"],
            frame["surfaceGeneration"], frame["configurationRevision"],
        ]
        jitter = np.array([frame["jitterX"], frame["jitterY"]])
        if (matched != identity or frame["frameSequence"] != end_sequence-2+ordinal
                or frame["fallbackUsed"] or not frame["taaExecuted"]
                or frame["submission"]["executedTier"] != "Direct"
                or not (np.abs(jitter) <= .5).all()):
            raise ValueError(f"Invalid presented frame or camera identity for tick {frame['tick']}")
    return frames


def _project_frame(frame, matrix, meshes, records):
    jitter = [frame["jitterX"], frame["jitterY"]]
    adjusted = _apply_jitter(matrix, jitter, EXTENT)
    projected = []
    all_areas = {index: [] for index in meshes}
    for record in records:
        mesh = meshes[record["meshIndex"]]
        world = np.array(record["worldMatrix"])
        local = np.column_stack((mesh.positions, np.ones(len(mesh.positions))))
        clip = local @ (world.T @ adjusted)
        areas, pixel_bounds, clipped = _triangle_projection(clip, mesh.triangles, EXTENT)
        # Counter-clockwise in the DX12 framebuffer, toggled by engine
        # reverse-winding policy when the world determinant is negative.
        oriented = areas if record["worldDeterminant"] > 0. else -areas
        all_areas[mesh.index].append(oriented)
        relation = _frustum_relation(record["worldBounds"], matrix)
        candidate = relation != "outside"
        projected.append({
            **{key: record[key] for key in ("nodeIndex", "meshIndex", "submeshIndex")},
            "frustumRelation": relation,
            "frustumCandidate": candidate,
            "boundsOnlyCandidate": candidate and not len(areas),
            "boundsCandidateTriangles": len(mesh.triangles) if candidate else 0,
            "projectedPixelBounds": pixel_bounds,
            "viewDepthRangeMeters": [float(clip[:, 3].min()), float(clip[:, 3].max())],
            "clipping": clipped,
            "area": _area_statistics(np.abs(areas)),
            "frontArea": _area_statistics(-oriented[oriented < 0.]),
            "backArea": _area_statistics(oriented[oriented > 0.]),
        })
    by_mesh = {}
    for index, arrays in all_areas.items():
        areas = np.concatenate(arrays)
        instances = [item for item in projected if item["meshIndex"] == index]
        by_mesh[str(index)] = {
            "frustumCandidateNodes": [item["nodeIndex"] for item in instances if item["frustumCandidate"]],
            "boundsOnlyCandidateNodes": [item["nodeIndex"] for item in instances if item["boundsOnlyCandidate"]],
            "boundsCandidateTriangles": sum(item["boundsCandidateTriangles"] for item in instances),
            "area": _area_statistics(np.abs(areas)),
            "frontArea": _area_statistics(-areas[areas < 0.]),
            "backArea": _area_statistics(areas[areas > 0.]),
        }
    return {
        "tick": frame["tick"],
        "frameSequence": frame["frameSequence"],
        "captureIdentity": {key: frame[key] for key in (
            "sceneRuntimeId", "cameraIdentity", "sourceSceneRevision",
            "surfaceGeneration", "configurationRevision", "executedObjectIdHash",
        )},
        "observedSceneDrawTotals": {"opaque": frame["opaqueDraws"], "shadow": frame["shadowDraws"]},
        "jitterPixels": jitter,
        "viewProjection": adjusted.T.tolist(),
        "instances": projected,
        "byMesh": by_mesh,
    }


def _verify_launch_pins(launch, expected):
    pins = launch.get("inputPins")
    if not isinstance(pins, dict):
        raise ValueError("Capture has no launch input pins")
    for path, checksum in expected.items():
        matches = [pinned for name, pinned in pins.items() if Path(name) == path]
        if len(matches) != 1:
            raise ValueError(f"Expected one capture pin for real path {path}")
        if matches[0] != checksum:
            raise ValueError(f"Capture input pin differs for {path}")


def _verify_capture_receipt(receipt, launch, view, run_id, file_hashes):
    if (receipt["schema"] != "RVX.GorgeGeometry.Capture.v1" or not receipt["passed"]
            or receipt["view"] != view or launch.get("view") != view
            or launch["settings"]["RVX_VALIDATION_RUN_ID"] != run_id):
        raise ValueError("Launch and receipt do not identify the requested N0 capture")
    for name, checksum in file_hashes.items():
        if receipt["files"].get(name) != checksum:
            raise ValueError(f"Capture receipt hash differs for {name}")


def analyze(view: str, window_path: Path, package: Path = PACKAGE) -> dict:
    """Reconstruct the view against the asset bytes pinned by the N0 capture."""
    manifest_path = (package/"renderverse-samples.json").resolve(strict=True)
    manifest_bytes = manifest_path.read_bytes()
    manifest_hash = sha256(manifest_bytes).hexdigest()
    sample = next(item for item in json.loads(manifest_bytes)["samples"] if item["id"] == "rainfall-gorge")
    bookmarks = {item["id"]: item for item in sample["cameraBookmarks"]}
    if view not in ("hero", "forest") or view not in bookmarks:
        raise ValueError(f"Unsupported cooked Rainfall Gorge bookmark {view!r}")
    window_path = window_path.resolve(strict=True)
    if not window_path.name.endswith("-window.json"):
        raise ValueError("Expected a -window.json and its neighboring main report")
    report_path = window_path.with_name(window_path.name.removesuffix("-window.json") + ".json")
    launch_path = window_path.parent/"launch.json"
    launch_bytes = launch_path.read_bytes()
    launch = json.loads(launch_bytes)
    window_bytes = window_path.read_bytes()
    report_bytes = report_path.read_bytes()
    file_hashes = {
        path.name: sha256(data).hexdigest() for path, data in (
            (launch_path, launch_bytes), (window_path, window_bytes), (report_path, report_bytes),
        )
    }
    report = json.loads(report_bytes)
    frames = _capture_frames(view, json.loads(window_bytes), report)
    model_path = (package/"cooked"/MODEL_ID/"scene.rva").resolve(strict=True)
    model_bytes = model_path.read_bytes()
    model_hash = sha256(model_bytes).hexdigest()
    asset = next(value for value in report["assets"] if value["role"] == "model" and value["id"] == MODEL_ID)
    if (report["visualContractReceipt"]["manifestContentSha256"] != manifest_hash
            or Path(report["assetPath"]).resolve(strict=True) != model_path
            or not asset["verified"] or asset["observedContentIdentity"]["digest"] != model_hash):
        raise ValueError("Current cooked manifest or model identity differs from capture")
    model = _fields(model_bytes)
    mesh_path = (model_path.parent/bytes.fromhex(model["meshArtifact"]).decode("utf8")).resolve(strict=True)
    with mesh_path.open("rb") as file, mmap.mmap(file.fileno(), 0, access=mmap.ACCESS_READ) as data:
        mesh_hash = sha256(data).hexdigest()
        _verify_launch_pins(launch, {manifest_path: manifest_hash, model_path: model_hash, mesh_path: mesh_hash})
        receipt_bytes = (window_path.parent/"result.json").read_bytes()
        _verify_capture_receipt(json.loads(receipt_bytes), launch, view, report["validationRunId"], file_hashes)
        meshes = {index: _read_mesh(data, index) for index in MESH_INDICES}
    records = _instances(model, meshes)
    matrix = _view_projection(bookmarks[view], EXTENT)
    return {
        "schema": "RVX.N0.GeometryProjection.v1",
        "resultKind": "CPU projection estimate",
        "coverage": "Clipped area before depth and other occluders. Summed area includes overlap.",
        "matrixConvention": "Nested rows multiply column vectors. DX12 clip depth is [0,1].",
        "boundsConvention": "World AABB from transformed local AABB. Candidate test uses the unjittered view.",
        "extent": list(EXTENT),
        "camera": bookmarks[view],
        "unjitteredViewProjection": matrix.T.tolist(),
        "inputs": {
            "window": str(window_path),
            "windowSha256": file_hashes[window_path.name],
            "reportSha256": file_hashes[report_path.name],
            "launchSha256": file_hashes[launch_path.name],
            "captureResultSha256": sha256(receipt_bytes).hexdigest(),
            "manifest": str(manifest_path),
            "manifestSha256": manifest_hash,
            "model": str(model_path),
            "modelSha256": model_hash,
            "mesh": str(mesh_path),
            "meshSha256": mesh_hash,
        },
        "meshes": [
            {
                "meshIndex": mesh.index,
                "meshName": mesh.name,
                "materialIndex": mesh.material_index,
                "vertices": len(mesh.positions),
                "triangles": len(mesh.triangles),
                "indexType": mesh.index_type,
            }
            for mesh in meshes.values()
        ],
        "instances": records,
        "frames": [_project_frame(frame, matrix, meshes, records) for frame in frames],
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--view", choices=("hero", "forest"), required=True)
    parser.add_argument("--window", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    result = analyze(args.view, args.window)
    output = json.dumps(result, indent=2, allow_nan=False) + "\n"
    with args.out.open("x", encoding="utf8", newline="\n") as destination:
        destination.write(output)


if __name__ == "__main__":
    main()
