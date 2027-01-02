"""Audit the potential for conservative main-view rock rejection from archived DX12 data."""

import argparse
from collections import Counter, defaultdict
import json
import mmap
from pathlib import Path
import sys

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
from audit_gorge import raw_pixels
import geometry_projection as geometry
from query_rows import content_digest, read_capture, read_json, require
from run_gorge import HOME, digest, stock_control
from run_lod import CHOICES, LodTrial
from run_order import cascades


SCREEN_GUARD = 1.0
DEPTH_GUARD = float(32 * np.finfo(np.float32).eps)
BOUNDS = ("worldAabb", "orientedLocalAabb", "indexedVertexEnvelope", "idealClippedTriangles")
MESHES = (211, 212)


def canonical_depth(depth, *, reverse_z=False):
    """Normalize to near=0, far=1; invalid pixels provide no coverage."""
    depth = np.asarray(depth)
    require(depth.ndim == 2 and depth.size > 0, "expected a nonempty depth plane")
    valid = np.isfinite(depth) & (depth >= 0) & (depth <= 1)
    value = 1.-depth.astype(np.float64) if reverse_z else depth
    return np.where(valid, value, 1.)


def without_targets(depth, materials, slots):
    require(materials.shape == depth.shape and len(set(slots)) == len(MESHES), "invalid target material mask")
    return np.where(np.isin(materials, slots), 1., depth)


def farthest_pyramid(depth):
    """Reduce the actual 2x2 footprint, including partial right/bottom edges."""
    require(depth.ndim == 2 and depth.size > 0 and
            np.isfinite(depth).all() and ((depth >= 0) & (depth <= 1)).all(), "invalid canonical depth")
    levels = [depth]
    height, width = depth.shape
    while height > 1 or width > 1:
        # Replicate the last in-viewport sample to take the max of the clipped
        # footprint when there is no second row or column.
        owner = np.pad(levels[-1], ((0, height % 2), (0, width % 2)), mode="edge")
        depth = np.maximum(np.maximum(owner[0::2, 0::2], owner[0::2, 1::2]),
                           np.maximum(owner[1::2, 0::2], owner[1::2, 1::2]))
        levels.append(depth)
        height, width = depth.shape
    return levels


def pixel_rectangle(low, high, extent, near):
    # Use half-open integer texel bounds and leave an entire-pixel guard on
    # both edges. The guard accounts for the pixel center and raster snapping.
    low = np.clip(np.floor(low-SCREEN_GUARD), (0, 0), extent).astype(int)
    high = np.clip(np.ceil(high+SCREEN_GUARD), (0, 0), extent).astype(int)
    x0, y0 = map(int, low)
    x1, y1 = map(int, high)
    if x0 >= x1 or y0 >= y1:
        return dict(status="outsideViewport")
    return dict(status="testable", rect=[x0, y0, x1, y1], pixels=(x1-x0)*(y1-y0), objectNearest=near)


def screen_bounds(points, matrix, extent, *, reverse_z=False):
    """Project conservative enclosure vertices, or return a fail-open reason."""
    points, matrix = np.asarray(points, dtype=float), np.asarray(matrix, dtype=float)
    require(points.ndim == 2 and points.shape[1] == 3 and len(points) and matrix.shape == (4, 4),
            "invalid projection inputs")
    clip = points @ matrix[:, :3].T + matrix[:, 3]
    if not np.isfinite(clip).all():
        return dict(status="nonfinite")
    if (clip[:, 3] <= 0.).any():
        return dict(status="eyeOrNearPlane")
    ndc = clip[:, :3] / clip[:, 3, None]
    if not np.isfinite(ndc).all():
        return dict(status="nonfinite")
    z = 1.-ndc[:, 2] if reverse_z else ndc[:, 2]
    near = float(z.min())
    if near <= DEPTH_GUARD:
        return dict(status="eyeOrNearPlane")
    if float(z.max()) > 1.+DEPTH_GUARD:
        return dict(status="crossesFarPlane")
    screen = (ndc[:, :2] * (1., -1.) + 1.) * np.asarray(extent)/2.
    if not np.isfinite(screen).all():
        return dict(status="nonfinite")
    return pixel_rectangle(screen.min(axis=0), screen.max(axis=0), extent, near)


def ideal_clip_bounds(archived, vertex_bounds, extent):
    """Use the already projected, clipped triangle extent as a research control."""
    if vertex_bounds["status"] != "testable":
        return vertex_bounds
    if archived is None:
        return dict(status="noProjectedTriangles")
    limits = np.asarray(archived, dtype=float)
    require(limits.shape == (2, 2) and np.isfinite(limits).all() and (limits[0] <= limits[1]).all(),
            "invalid offline clipped-triangle bounds")
    # Keep the original indexed vertex depth bound. Clipping supplies a tighter
    # screen rectangle only; it must not make the object depth less conservative.
    result = pixel_rectangle(*limits, extent, vertex_bounds["objectNearest"])
    if result["status"] == "testable":
        x0, y0, x1, y1 = result["rect"]
        bx0, by0, bx1, by1 = vertex_bounds["rect"]
        require(bx0 <= x0 < x1 <= bx1 and by0 <= y0 < y1 <= by1, "clipped rectangle enlarged the source envelope")
    return result


def query_depth(levels, bounds):
    if bounds["status"] != "testable":
        return None
    x0, y0, x1, y1 = bounds["rect"]
    width, height = x1-x0, y1-y0
    leaf = levels[0][y0:y1, x0:x1]
    require(leaf.shape == (height, width) and width > 0 and height > 0, "invalid leaf rectangle")
    mip = (max(width, height)-1).bit_length()
    mip = min(mip, len(levels)-1)
    tile = levels[mip][y0 >> mip:((y1-1) >> mip)+1, x0 >> mip:((x1-1) >> mip)+1]
    require(1 <= tile.size <= 4, "coarse query must evaluate every intersected Hi-Z texel")
    hiz_far, oracle_far = float(tile.max()), float(leaf.max())
    require(hiz_far >= oracle_far, "Hi-Z omitted a covered depth texel")
    threshold = bounds["objectNearest"] - DEPTH_GUARD
    return dict(mip=mip, sampledTiles=int(tile.size), hizFarthest=hiz_far, oracleFarthest=oracle_far,
                hizOccluded=hiz_far < threshold, oracleOccluded=oracle_far < threshold,
                oracleMargin=bounds["objectNearest"]-oracle_far, oracleFarPixels=int(np.count_nonzero(leaf == 1.)))


def read_input(path, sha, pins):
    require(pins[str(path)] == sha and digest(path) == sha, f"unpinned or changed study input {path}")


def scene_geometry(projection, launch):
    inputs, pins = projection["inputs"], launch["inputPins"]
    for key in ("manifest", "model", "mesh", "window"):
        read_input(Path(inputs[key]), inputs[key+"Sha256"], pins)
    model = geometry._fields(Path(inputs["model"]).read_bytes())
    mesh_path = Path(inputs["model"]).parent / bytes.fromhex(model["meshArtifact"]).decode("utf8")
    require(mesh_path == Path(inputs["mesh"]), "cooked model references another mesh artifact")
    source = next(s for s in read_json(Path(inputs["manifest"]).read_bytes())["samples"] if s["id"] == "rainfall-gorge")
    camera = next(b for b in source["cameraBookmarks"] if b["id"] == projection["camera"]["id"])
    require(camera == projection["camera"], "projection camera differs from its cooked bookmark")
    base = geometry._view_projection(camera, geometry.EXTENT)
    require(np.array_equal(base.T, projection["unjitteredViewProjection"]), "unexpected unjittered camera matrix")
    with mesh_path.open("rb") as stream, mmap.mmap(stream.fileno(), 0, access=mmap.ACCESS_READ) as data:
        meshes = {mesh: geometry._read_mesh(data, mesh) for mesh in MESHES}
    records = geometry._instances(model, meshes)
    require(records == projection["instances"], "projected instances differ from the cooked model and mesh")
    source_sha = content_digest(meshes[211].triangles.astype("<u4").tobytes())
    require(source_sha == CHOICES["original"][1], "wall bound is not from the captured index stream")
    indexed, bounds = {}, {}
    for mesh, record in meshes.items():
        positions = record.positions[np.unique(record.triangles)]
        indexed[mesh] = positions
        # The full local vertex bounds deliberately enclose the actual indexed
        # mesh. The indexed envelope below uses only vertices this draw submits.
        bounds[mesh] = geometry._aabb_corners(record.positions.min(axis=0), record.positions.max(axis=0))[:, :3]
    return base, records, indexed, bounds


def captured_depth_convention(camera, matrix):
    eye = np.array(camera["position"], dtype=float)
    direction = np.array(camera["target"], dtype=float)-eye
    direction /= np.linalg.norm(direction)
    z = np.array([camera["nearPlane"], camera["farPlane"]])
    points = eye + z[:, None]*direction
    clip = points @ matrix[:, :3].T + matrix[:, 3]
    ndc = clip[:, 2]/clip[:, 3]
    if np.allclose(ndc, [0., 1.], atol=DEPTH_GUARD, rtol=0.):
        return False
    require(np.allclose(ndc, [1., 0.], atol=DEPTH_GUARD, rtol=0.), "unproven device-depth convention")
    return True


def check_archive(directory, view, projection):
    receipt_path = directory/"result.json"
    receipt_bytes = receipt_path.read_bytes()
    receipt = read_json(receipt_bytes)
    pins = receipt["files"]
    require(receipt["passed"] is True and receipt["mode"] == "stats" and not receipt["changedPrograms"] and
            receipt["view"] == view and receipt["imageParity"]["status"] == "matched", "unexpected stock-index capture")
    require(set(pins) | {"result.json"} == {p.name for p in directory.iterdir() if p.is_file()}, "mixed file inventory")
    for name, sha in pins.items():
        require(Path(name).name == name and digest(directory/name) == sha, f"capture digest mismatch: {name}")
    launch = read_json((directory/"launch.json").read_bytes())
    settings = launch["settings"]
    index_path = HOME/"lod-data/original.bin"
    require(settings["RVX_N0_RASTER_SCOPE"] == "main" and Path(settings["RVX_N0_INDEX_FILE"]) == index_path and
            settings["RVX_N1_LOD_SHA"] == CHOICES["original"][1], "wrong LOD baseline")
    read_input(index_path, CHOICES["original"][1], launch["inputPins"])
    stock_control.validate_native(directory)
    queries = read_capture(directory, projection)
    require(queries["receiptSha256"] == content_digest(receipt_bytes), "capture receipt changed during audit")
    sequences = [f["frameSequence"] for f in receipt["frames"]]
    require(LodTrial("original").check(directory, view, sequences, receipt["frames"]) <= pins.keys(),
            "capture lacks pinned index, visibility or cascade records")
    return receipt, launch, queries


def counter_class(counters):
    if counters["clipOut"] == 0:
        require(counters["samples"] == 0, "a clipped draw unexpectedly passed samples")
        return "noClippedPrimitives"
    return "noPassingSamples" if counters["samples"] == 0 else "passedSamples"


def frame_study(frame, query, projection, records, indexed, boxes, depth, material, slots, reverse_z):
    require(frame["tick"] == projection["tick"] == query["tick"] and
            frame["frameSequence"] == query["frameSequence"] and frame["requestId"] == query["requestId"],
            "projection, attachment and query frames disagree")
    # The projection was built in the matched control process. Camera jitter
    # and source state are shared; the physical frame and request remain local.
    require([frame["jitterX"], frame["jitterY"]] == projection["jitterPixels"] and
            all(frame[k] == projection["captureIdentity"][k] for k in
                ("sourceSceneRevision", "surfaceGeneration", "configurationRevision", "executedObjectIdHash")),
            "jitter, scene provenance or executed objects changed")
    require(depth.shape == (geometry.EXTENT[1], geometry.EXTENT[0]) and material.shape == depth.shape,
            "wrong captured attachment extent")
    full = canonical_depth(depth, reverse_z=reverse_z)
    masked = without_targets(full, material, slots)
    surfaces = {"fullDepthRetrospective": farthest_pyramid(full), "withoutTargetSlots": farthest_pyramid(masked)}
    matrix = np.asarray(projection["viewProjection"], dtype=float)
    projected = {i["nodeIndex"]: i for i in projection["instances"]}
    draws = []
    for mesh in MESHES:
        for draw in query["layers"]["gbuffer"]["byMesh"][str(mesh)]["draws"]:
            node = draw["sourceNodeIndex"]
            instance = records[node]
            info = projected[node]
            require(instance["meshIndex"] == info["meshIndex"] == mesh and info["frustumCandidate"] is True,
                    "draw is not the projected frustum candidate")
            transform = np.asarray(instance["worldMatrix"], dtype=float)

            def world(points):
                return points @ transform[:3, :3].T + transform[:3, 3]

            world_box = instance["worldBounds"]
            vertices = (geometry._aabb_corners(world_box["min"], world_box["max"])[:, :3],
                        world(boxes[mesh]), world(indexed[mesh]))
            projected_bounds = [screen_bounds(positions, matrix, geometry.EXTENT, reverse_z=reverse_z)
                                for positions in vertices]
            projected_bounds.append(ideal_clip_bounds(info["projectedPixelBounds"], projected_bounds[-1], geometry.EXTENT))
            results = {}
            for kind, bounds in zip(BOUNDS, projected_bounds, strict=True):
                tests = {key: query_depth(pyramid, bounds) for key, pyramid in surfaces.items()}
                a, b = tests.values()
                if a is not None:
                    require(b["oracleFarthest"] >= a["oracleFarthest"] and b["hizFarthest"] >= a["hizFarthest"],
                            "removing target coverage manufactured an occluder")
                results[kind] = dict(bounds=bounds, **tests)
            counters = {key: draw["counters"][key] for key in ("iaPrimitives", "vs", "clipOut", "samples")}
            # Nonzero draw-time samples do not establish final visibility.
            # Such overlaps must go to a native omit-one or final owner control.
            classification = counter_class(counters)
            if results["indexedVertexEnvelope"]["bounds"]["status"] == "outsideViewport":
                require(classification == "noClippedPrimitives", "CPU-offscreen draw has native clipped output")
            draws.append(dict(meshIndex=mesh, sourceNodeIndex=node, sourceNodeName=draw["sourceNodeName"],
                              drawOrdinal=draw["draw"], unjitteredWorldAabb=world_box,
                              unjitteredFrustum=info["frustumRelation"], nativeVisibility=classification,
                              counters=counters, variants=results))
    require(len(draws) == query["layers"]["gbuffer"]["targetDrawCount"], "missing main-view draw evidence")
    return dict(tick=frame["tick"], requestId=frame["requestId"], frameSequence=query["frameSequence"],
                completionValue=query["completionValue"], jitterPixels=projection["jitterPixels"],
                masks={str(mesh): int((material == slot).sum()) for mesh, slot in zip(MESHES, slots, strict=True)},
                fullDepthUnknownPixels=int((full == 1.).sum()), maskedDepthUnknownPixels=int((masked == 1.).sum()),
                draws=sorted(draws, key=lambda draw: draw["drawOrdinal"]))


def summarize(frames):
    draws = [draw for frame in frames for draw in frame["draws"]]
    results = {}
    for kind in BOUNDS:
        measures = {}
        for arm in ("fullDepthRetrospective", "withoutTargetSlots"):
            for key in ("hizOccluded", "oracleOccluded"):
                per_mesh = defaultdict(Counter)
                for item in draws:
                    variant = item["variants"][kind][arm]
                    if not variant or not variant[key]:
                        continue
                    row = per_mesh[str(item["meshIndex"])]
                    row["drawTicks"] += 1
                    row["vsInvocationsObserved"] += item["counters"]["vs"]
                    row["submittedTrianglesObserved"] += item["counters"]["iaPrimitives"]
                    row[item["nativeVisibility"] + "DrawTicks"] += 1
                measures[f"{arm}.{key}"] = dict(per_mesh)
        results[kind] = measures
    return dict(drawTicks=len(draws), byVisibility=dict(Counter(d["nativeVisibility"] for d in draws)), bounds=results)


def analyze_view(view):
    directory = HOME/f"lod-original-{view}"
    projection_path = HOME/f"post-projection-{view}.json"
    projection_bytes = projection_path.read_bytes()
    projection = read_json(projection_bytes)
    receipt, launch, queries = check_archive(directory, view, projection)
    base, records, indexed, boxes = scene_geometry(projection, launch)
    reverse_z = captured_depth_convention(projection["camera"], base.T)
    slots = tuple(queries["targetMaterials"][str(mesh)]["materialSlot"] for mesh in MESHES)
    require(slots == (453, 454), "material ownership differs from the qualified draw capture")
    by_node = {r["nodeIndex"]: r for r in records}
    frames = []
    for f, q, p in zip(receipt["frames"], queries["frames"], projection["frames"], strict=True):
        view_matrix = geometry._apply_jitter(base, p["jitterPixels"], geometry.EXTENT).T
        require(np.array_equal(view_matrix, p["viewProjection"]), "unexpected jittered VP")
        request = f["requestId"]
        attachments = raw_pixels(directory, request)
        frame = frame_study(f, q, p, by_node, indexed, boxes, attachments[4].view("<f4"), attachments[3], slots, reverse_z)
        frame["attachmentSha256"] = {"d32": receipt["files"][f"gbuffer-{request}-4.bin"],
                                     "material": receipt["files"][f"gbuffer-{request}-3.bin"]}
        frame["shadowCascadeEvidence"] = cascades(directory/f"csm-{request}.csv")
        frames.append(frame)
    return dict(projectionSha256=content_digest(projection_bytes), receiptSha256=queries["receiptSha256"],
                drawSignature=queries["drawSignature"], modelSha256=projection["inputs"]["modelSha256"],
                meshSha256=projection["inputs"]["meshSha256"], index211Sha256=CHOICES["original"][1],
                reverseZ=reverse_z, targetMaterialSlots=list(slots), frames=frames, summary=summarize(frames))


def analyze():
    return dict(schema="RVX.GorgeGeometry.ObjectHiZ.v1", extent=list(geometry.EXTENT),
                assumptions=dict(screenGuardPixels=SCREEN_GUARD, deviceDepthGuard=DEPTH_GUARD,
                                 fullDepthRetrospective="Optimistic after-the-fact bound for each tested footprint. Includes original target depth.",
                                 withoutTargetSlots="Removes all pixels owned by either target material. Other recorded geometry includes dynamic objects and is not a proven static prior.",
                                 indexedVertexEnvelope="One tight screen rectangle and nearest depth over the indexed vertices. No silhouette-level coverage claim.",
                                 idealClippedTriangles="Uses archived offline triangle clipping for a tighter screen rectangle and keeps the same nearest vertex bound. This research control has per-triangle cost and omits degenerate projected triangles.",
                                 performance="Archived draw counts and work exposed to savings. No new measured GPU or wall time.",
                                 cameraScope="Three original jittered frames per view; no cross-frame reuse claim.",
                                 visibility="Draw-time positive samples may be covered later. Confirm early-vs-final cases by omitting the draw in a native main-view-only comparison."),
                views={view: analyze_view(view) for view in ("hero", "forest")})


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    require(Path.cwd() == geometry.ROOT and args.output.resolve().parent == HOME,
            "run from the repository root with an output in build/N0")
    if args.output.exists():
        raise FileExistsError(args.output)
    result = analyze()
    with args.output.open("x", encoding="utf-8") as stream:
        json.dump(result, stream, indent=2, ensure_ascii=False, allow_nan=False)
        stream.write("\n")


if __name__ == "__main__":
    main()
