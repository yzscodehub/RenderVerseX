"""Replay the cooked Gorge's baked static source-page demand without rendering.

The route follows the sample's authored walkway, with explicit bookmark cuts
inserted by this experiment. Heavy inputs are read once and math is single-threaded.
No LOD geometry, texture data, or BLAS storage is replaced.
"""
import argparse
from collections import Counter
from dataclasses import dataclass
import hashlib
from io import BytesIO
import json
import math
import mmap
import os
from pathlib import Path
import re
import struct
import sys

for variable in ("OPENBLAS_NUM_THREADS", "MKL_NUM_THREADS", "OMP_NUM_THREADS",
                 "BLIS_NUM_THREADS", "VECLIB_MAXIMUM_THREADS", "NUMEXPR_NUM_THREADS"):
    os.environ[variable] = "1"
import numpy as np

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
import gorge
from cooked import require
from leaves import decode
from rock_cut import COMPANION, COMPANION_SHA256
from stage import ROOT, digest, save

HOME = gorge.HOME
LAYOUT = gorge.geo.PACKAGE / "Nature/layout.json"
LAYOUT_SHA = "9d5ee7551851f0f79de40e5ada02c4e89db14cdca584f9702fde9413d659cc68"
MODEL_SHA = "743d0cb04610d4c33b79b5aea2cac71e7b9a9113dfa37b2619721689ebfb84b5"
MANIFEST_SHA = "922493ceff34e95b84d311831f89ba58a2615b71a3513543ec9f99398994343a"
CAMERA_CODE = ROOT / "Samples/RenderVerseSamples/Scenes/RainfallGorgeSample.cpp"
MATERIAL_MAGIC = b"RVX_MATERIAL_ARTIFACT_V2"
MATERIAL_ABI = b"RVX_MATERIAL_ARTIFACT_WRITER_ABI_V2"
MESH_COUNT = 395
SOURCE_TRIANGLES = 2_075_964
LEAF_SIZE = 128
PAGE_SIZES = (128, 2048)
SOURCE_TICK_STRIDE = 15
MARGIN_PIXELS = 3.
GROUPS = ("all", "211", "212", "other")
PAGE_HEADER = struct.Struct("<8sIII32s32s32s")
# The asset belongs to the whole catalog. Row index is the dense page ID.
PAGE_ROW = struct.Struct("<7I6f")
TARGET_HEADER = struct.Struct("<8sII32s32s")
TARGET_FRAME = struct.Struct("<IB3xI")


@dataclass(frozen=True)
class Mesh:
    name: str
    triangles: int
    material: int
    vertex_bytes: int
    index_bytes: int
    wind: bool


@dataclass(frozen=True)
class Instance:
    node: int
    ordinal: int
    mesh: int
    world: np.ndarray


@dataclass(frozen=True)
class Page:
    mesh: int
    section: int
    ordinal: int
    material: int
    first_leaf: int
    leaf_count: int
    triangles: int
    bounds: tuple


def parse_material(blob):
    """Read only the eligibility fields from the bound CookedMaterial V2 envelope."""
    n = len(MATERIAL_MAGIC)
    require(len(blob) >= n+44 and blob[:n] == MATERIAL_MAGIC, "Wrong material envelope")
    version, size = struct.unpack_from("<IQ", blob, n)
    payload = blob[n+44:]
    require(version == 2 and size == len(payload) and
            hashlib.sha256(payload).digest() == blob[n+12:n+44], "Wrong material schema, size or digest")
    stream = BytesIO(payload)

    def string():
        header = stream.read(4)
        require(len(header) == 4, "Truncated material string header")
        size, = struct.unpack("<I", header)
        require(size <= 4096, "Oversized material string")
        value = stream.read(size)
        require(len(value) == size, "Truncated material string")
        return value

    require(string() == MATERIAL_ABI and bool(string()), "Wrong material writer ABI or identity")
    descriptor = stream.read(struct.calcsize("<6BIQ"))
    require(len(descriptor) == 18, "Truncated material descriptor")
    domain, shading, blend = descriptor[:3]
    require(bool(string()), "Missing material program family")
    require(len(stream.read(16)) == 16, "Truncated material permutation")
    fields = stream.read(119)
    require(len(fields) == 119, "Truncated material parameter block")
    alpha = fields[80]
    transmission, = struct.unpack_from("<f", fields, 115)
    require(domain == 0 and shading <= 3 and blend <= 4 and alpha <= 2 and
            math.isfinite(transmission) and 0 <= transmission <= 1, "Invalid material eligibility fields")
    return dict(domain=domain, shading=shading, blend=blend, alpha=alpha, transmission=transmission)


def read_materials(model, pins):
    result = []
    for i in range(int(model["materialArtifactCount"])):
        key = f"materialArtifact.{i}."
        relative = Path(bytes.fromhex(model[key+"path"]).decode("utf8"))
        path = gorge.MODEL.parent/relative
        require(not relative.is_absolute() and ".." not in relative.parts and path.resolve(strict=True) == path,
                "Invalid material artifact path")
        expected = model[key+"contentHash"]
        blob = path.read_bytes()
        require(hashlib.sha256(blob).hexdigest() == expected, "Material artifact identity changed")
        pins[path] = expected
        result.append(parse_material(blob))
    return result


def mesh_inventory(data):
    header_end = gorge.geo._locate(data, b"\nRVX_MESH_0_BEGIN\n")
    header = gorge.geo._fields(data[:header_end])
    require(data[:len(b"RVX_MESH_PREBAKE_V1\n")] == b"RVX_MESH_PREBAKE_V1\n" and int(header["meshCount"]) == MESH_COUNT,
            "Wrong cooked mesh archive inventory")
    result = []
    previous = 0
    for i in range(MESH_COUNT):
        key = f"mesh.{i}."
        start = gorge.geo._locate(data, f"\nRVX_MESH_{i}_BEGIN\n".encode(), previous)
        end = gorge.geo._locate(data, f"RVX_MESH_{i}_INDEX_DATA_BEGIN".encode(), start)
        f = gorge.geo._fields(data[start:end])
        vertices, indices = int(f[key+"vertexCount"]), int(f[key+"indexCount"])
        stride = {"UInt16": 2, "UInt32": 4}.get(f[key+"indexType"])
        require(f[key+"writtenLODCount"] == f[key+"subMeshCount"] == "1" and
                f[key+"primitive"] == "Triangles" and vertices > 0 and indices > 0 and indices % 3 == 0 and
                f[key+"subMesh.0.baseVertex"] == f[key+"subMesh.0.indexOffset"] == "0" and
                int(f[key+"subMesh.0.indexCount"]) == indices and stride and
                int(f[key+"indexDataSize"]) == indices*stride, f"Unsupported source mesh {i}")
        names, storage, wind = set(), 0, False
        for index in range(int(f[key+"attributeCount"])):
            attr = f"{key}attribute.{index}."
            name = f[attr+"name"]
            size = int(f[attr+"byteSize"])
            names.add(name)
            require(size > 0, "Empty source vertex stream")
            storage += size
            if name in ("uv", "uv0", "uv1"):
                require(f[attr+"type"] == "Float" and f[attr+"components"] == "2" and size == vertices*8,
                        "Cannot rule out deformation in an unknown UV format")
                marker = f"RVX_MESH_{i}_ATTRIBUTE_{index}_DATA_BEGIN name={name}".encode()
                uv = gorge.geo._locate(data, marker, end)
                uv = gorge.geo._locate(data, b"\n", uv) + 1
                stream = np.frombuffer(data, dtype="<f4", count=vertices*2, offset=uv)[::2]
                require(np.isfinite(stream).all(), f"Nonfinite UV in mesh {i}")
                wind |= bool(np.any(stream == -32768.0))
        require("position" in names and not {"bone_indices", "bone_weights"} & names, "Unexpected deforming mesh layout")
        result.append(Mesh(f[key+"name"], indices//3, int(f[key+"subMesh.0.materialId"]), storage, indices*stride, wind))
        previous = end
    require(sum(m.triangles for m in result) == SOURCE_TRIANGLES, "Source triangle population changed")
    return result


def instances(model, meshes, materials):
    require(model["animationPresent"] == "0", "Expected a static baked model")
    resolve = gorge.geo._node_transforms(model)
    admitted, rejected = [], Counter()
    for node in range(int(model["nodeCount"])):
        key = f"node.{node}."
        for ordinal in range(int(model[key+"meshIndexCount"])):
            index = int(model[key+f"meshIndex.{ordinal}"])
            require(0 <= index < len(meshes), "Unknown source instance mesh")
            mesh = meshes[index]
            world, _, active = resolve(node)
            material = int(model.get(key+f"material.{ordinal}", "-1"))
            require(0 <= material < len(materials), "Unknown source instance material")
            mode = materials[material]
            if not active:
                rejected["inactive"] += 1
            elif model[key+"skinIndex"] != "-1":
                rejected["skin"] += 1
            elif mesh.name.startswith("Landscape LOD"):
                rejected["runtime-landscape-lod"] += 1
            elif mesh.wind:
                rejected["wind-uv-marker"] += 1
            elif material != mesh.material:
                rejected["material-remap"] += 1
            elif mode["blend"] or mode["alpha"] or mode["shading"] == 3 or mode["transmission"] != 0:
                rejected["non-opaque-material"] += 1
            elif np.linalg.det(world[:3, :3]) <= 1e-12:
                rejected["mirrored-or-singular"] += 1
            else:
                admitted.append(Instance(node, ordinal, index, world.astype("<f4").astype(float)))
    require(Counter(x.mesh for x in admitted if x.mesh in (211, 212)) == {211: 9, 212: 15},
            "Expected the known opaque, undeformed rock population")
    return admitted, dict(rejected)


def cluster_rows(blob, source, expected_companion, meshes):
    require(hashlib.sha256(blob).hexdigest() == expected_companion, "Wrong V1 companion identity")
    table, ordinals = decode(blob, source, LEAF_SIZE, sum(mesh.triangles for mesh in meshes),
                             material_table=[m.material for m in meshes])
    boxes = table[:, 5:].view("<f4")
    require(np.isfinite(boxes).all() and np.all(boxes[:, :3] <= boxes[:, 3:]), "Invalid source leaf bounds")
    require(np.all(table[:, 0] < len(meshes)) and np.all(table[1:, 0] >= table[:-1, 0]), "Invalid source mesh order")
    for i, mesh in enumerate(meshes):
        leaves = table[table[:, 0] == i]
        require(len(leaves) == (mesh.triangles+LEAF_SIZE-1)//LEAF_SIZE and
                int(leaves[:, 4].sum()) == mesh.triangles and np.all(leaves[:-1, 4] == LEAF_SIZE),
                "Missing source mesh leaves")
        start = int(leaves[0, 3])
        require(np.array_equal(np.sort(ordinals[start:start+mesh.triangles]), np.arange(mesh.triangles)),
                "Missing or duplicate source triangle")
    return table


def pages_for(table, eligible, size):
    require(size in PAGE_SIZES, "Unsupported page size")
    per_page = size//LEAF_SIZE
    catalog = []
    ranges = {}
    for mesh in sorted(eligible):
        leaves = np.flatnonzero(table[:, 0] == mesh)
        require(len(leaves) and int(leaves[-1]-leaves[0]+1) == len(leaves), "Missing or interleaved leaves")
        first = len(catalog)
        for ordinal, start in enumerate(range(0, len(leaves), per_page)):
            ids = leaves[start:start+per_page]
            group = table[ids]
            require(np.all(group[:, 1:3] == group[0, 1:3]), "Page crosses material or section")
            boxes = group[:, 5:].view("<f4")
            bounds = (*boxes[:, :3].min(axis=0).tolist(), *boxes[:, 3:].max(axis=0).tolist())
            triangles = int(group[:, 4].sum())
            require(0 < triangles <= size, "Oversized or empty page")
            catalog.append(Page(mesh, int(group[0, 1]), ordinal, int(group[0, 2]),
                                int(ids[0]), len(ids), triangles, bounds))
        ranges[mesh] = slice(first, len(catalog))
    # Independently verify the framing exactly covers every eligible V1 leaf.
    got = [i for p in catalog for i in range(p.first_leaf, p.first_leaf+p.leaf_count)]
    want = np.flatnonzero(np.isin(table[:, 0], list(eligible))).tolist()
    require(got == want and len(catalog), "Omitted or duplicated eligible source leaf")
    return catalog, ranges


def view_planes(clip_rows):
    """Widen the four side planes to a conservative +/-3 pixel jitter window."""
    x, y, z, w = np.asarray(clip_rows, dtype=np.float64)
    dx, dy = (2*MARGIN_PIXELS/d for d in gorge.geo.EXTENT)
    require(np.isfinite([x, y, z, w]).all(), "Nonfinite camera matrix")
    # For w>=0 the enlarged side planes enclose every covered point.
    # For w<0 the widening is stronger than the near/far tested region needs,
    # because z>=0 and w-z>=0 already imply w>=0 for a visible point.
    return np.array([(1+dx)*w+x, (1+dx)*w-x, (1+dy)*w+y, (1+dy)*w-y, z, w-z])


def select(planes, world, bounds):
    """Positive corner plane test in local coordinates with product error margins."""
    # Sum coefficient multiplications manually through einsum rather than
    # spawning BLAS jobs for small matrices. Follow ClusterReplay's magnitude
    # bound, including a constant lower tolerance for cancellation.
    cof = np.einsum("ij,jk->ik", planes, world)
    mag = np.einsum("ij,jk->ik", abs(planes), abs(world))
    low, high = bounds[:, :3], bounds[:, 3:]
    pure = np.maximum(abs(low), abs(high))
    all_inside = np.ones(len(bounds), dtype=bool)
    for v, m in zip(cof, mag, strict=True):
        farthest = np.einsum("ij,j->i", np.where(v[:3] >= 0, high, low), v[:3])+v[3]
        rounding = 1.e-5 + 64*np.finfo(np.float32).eps*(np.einsum("ij,j->i", pure, m[:3])+m[3])
        all_inside &= farthest >= -rounding
    return all_inside


def demand(catalog, ranges, actors, clip_rows):
    planes = view_planes(clip_rows)
    bounds = np.asarray([p.bounds for p in catalog], dtype=np.float64)
    output = np.zeros(len(catalog), dtype=bool)
    seen = set()
    instance_considered = 0
    instance_visible = np.zeros(3, dtype=np.uint64)
    for actor in actors:
        key = (actor.node, actor.ordinal)
        require(key not in seen and actor.mesh in ranges, "Duplicate instance identity or unknown mesh")
        seen.add(key)
        part = ranges[actor.mesh]
        require(actor.world.shape == (4, 4) and np.isfinite(actor.world).all() and
                np.array_equal(actor.world[3], [0, 0, 0, 1]), "Invalid instance transform")
        visible = select(planes, actor.world, bounds[part])
        output[part] |= visible
        instance_considered += len(visible)
        group = 0 if actor.mesh == 211 else 1 if actor.mesh == 212 else 2
        instance_visible[group] += int(np.count_nonzero(visible))
    return np.flatnonzero(output).astype("<u4"), instance_considered, instance_visible.tolist()


def walk_pose(layout, source_tick, bookmark):
    walk = layout["walkthrough"]
    points = np.asarray(walk["waypoints"], dtype=np.float64)
    river = np.asarray(layout["river"], dtype=np.float64)
    speed = float(walk["speedZ"])
    require(points.ndim == 2 and points.shape[1] == 3 and len(points) >= 2 and
            river.ndim == 2 and river.shape[1] == 4 and len(river) >= 2 and
            np.isfinite(points).all() and np.isfinite(river).all() and
            np.all(np.diff(points[:, 2]) < 0) and np.all(np.diff(river[:, 0]) > 0) and
            math.isfinite(speed) and speed > 0 and source_tick >= 0, "Invalid authored walkway")
    z = max(points[0, 2]-source_tick/60*speed, points[-1, 2])
    i = max(0, min(len(points)-2, np.searchsorted(-points[:, 2], -z, side="right")-1))
    a, b = points[i:i+2]
    distance = b[2]-a[2]
    t = (z-a[2])/distance

    def slope(k):
        lo, hi = points[max(0, k-1)], points[min(len(points)-1, k+1)]
        return (hi-lo)/(hi[2]-lo[2])

    position = ((2*t**3-3*t**2+1)*a + (t**3-2*t**2+t)*distance*slope(i)
                + (-2*t**3+3*t**2)*b + (t**3-t**2)*distance*slope(i+1))
    position[2] = z
    look_z = max(z-16., river[0, 0])
    target = np.array([np.interp(look_z, river[:, 0], river[:, 1]),
                       np.interp(look_z, river[:, 0], river[:, 2])+1., look_z])
    r = np.clip((-z-60.)/43., 0., 1.)
    turn = r*r*(3.-2.*r)
    if turn > 0:
        a, b = target-position, np.array([-6., 4.6, -68.])-position
        heading = (1-turn)*math.atan2(a[0], -a[2])+turn*math.atan2(b[0], -b[2])
        rise = (1-turn)*a[1]/math.hypot(a[0], a[2])+turn*b[1]/math.hypot(b[0], b[2])
        target = position + [math.sin(heading), rise, -math.cos(heading)]
    return dict(bookmark, position=position.tolist(), target=target.tolist())


def route(layout, bookmarks):
    points = layout["walkthrough"]["waypoints"]
    last = math.ceil((points[0][2]-points[-1][2])*60/layout["walkthrough"]["speedZ"])
    require(0 < last < 10_000, "Unexpected authored route duration")
    frames = []

    def append(name, cut, tick, pose):
        proj = gorge.geo._view_projection(pose, gorge.geo.EXTENT).T
        require(np.isfinite(proj).all(), "Invalid camera pose")
        frames.append(dict(step=len(frames), label=name, cut=cut, sourceTick=tick,
                           pose={k:pose[k] for k in ("position", "target", "nearPlane", "farPlane",
                                                      "verticalFieldOfViewDegrees")},
                           clipRows=proj.astype("<f4").tolist()))

    for name in ("hero", "forest"):
        append(name, True, None, bookmarks[name])
    for tick in [*range(0, last, SOURCE_TICK_STRIDE), last]:
        append("walkthrough", tick == 0, tick, walk_pose(layout, tick, bookmarks["walkthrough"]))
    append("hero-return", True, None, bookmarks["hero"])
    return frames


def encode_catalog(pages, size, source, companion, model):
    require(size in PAGE_SIZES and len(pages) > 0, "Invalid page catalog")
    buffer = bytearray(PAGE_HEADER.pack(b"RVXPGD01", 1, size, len(pages), bytes.fromhex(source),
                                       bytes.fromhex(companion), bytes.fromhex(model)))
    for p in pages:
        buffer.extend(PAGE_ROW.pack(p.mesh, p.section, p.ordinal, p.material, p.first_leaf,
                                    p.leaf_count, p.triangles, *p.bounds))
    return buffer


def verify_catalog(data, size, source, companion, model, expected):
    """Verify the serialized dense IDs against the exact V1-derived page sequence."""
    require(len(data) == PAGE_HEADER.size+len(expected)*PAGE_ROW.size, "Wrong catalog length")
    magic, version, limit, count, mesh_hash, v1_hash, model_hash = PAGE_HEADER.unpack_from(data)
    require((magic, version, limit, count, mesh_hash.hex(), v1_hash.hex(), model_hash.hex()) ==
            (b"RVXPGD01", 1, size, len(expected), source, companion, model), "Wrong catalog identity")
    for row, page in zip(PAGE_ROW.iter_unpack(memoryview(data)[PAGE_HEADER.size:]), expected, strict=True):
        require(Page(*row[:7], row[7:]) == page, "Missing or changed catalog page")


def encode_targets(catalog_sha, route_sha, page_count, rows):
    require(rows and len(rows) <= 10_000, "Invalid target frame count")
    data = bytearray(TARGET_HEADER.pack(b"RVXTGT01", 1, len(rows), bytes.fromhex(catalog_sha), bytes.fromhex(route_sha)))
    for step, (cut, ids) in enumerate(rows):
        require(type(cut) is bool and (step != 0 or cut) and ids.dtype == np.dtype("<u4") and ids.ndim == 1 and
                (not len(ids) or (ids[-1] < page_count and np.all(ids[1:] > ids[:-1]))), "Invalid target page IDs")
        data.extend(TARGET_FRAME.pack(step, cut, len(ids)))
        data.extend(ids.tobytes())
    return data


def decode_targets(data, catalog_sha, route_sha, page_count, expected=None):
    require(len(data) >= TARGET_HEADER.size, "Truncated target header")
    magic, version, count, catalog, route_digest = TARGET_HEADER.unpack_from(data)
    require((magic, version, catalog.hex(), route_digest.hex()) == (b"RVXTGT01", 1, catalog_sha, route_sha) and
            0 < count <= 10_000 and (expected is None or count == len(expected)), "Wrong target source identity")
    offset = TARGET_HEADER.size
    output = []
    for step in range(count):
        require(offset+TARGET_FRAME.size <= len(data), "Truncated target frame")
        ordinal, cut, active = TARGET_FRAME.unpack_from(data, offset)
        require(data[offset+5:offset+8] == bytes(3) and ordinal == step and cut in (0, 1) and
                (step != 0 or cut) and active <= page_count, "Invalid target frame stamp or count")
        offset += TARGET_FRAME.size
        require(offset+4*active <= len(data), "Truncated target page list")
        ids = np.frombuffer(data, dtype="<u4", count=active, offset=offset)
        require(not active or (ids[-1] < page_count and np.all(ids[1:] > ids[:-1])),
                "Duplicate, unsorted or out-of-range target ID")
        if expected is not None:
            require((bool(cut) == expected[step][0]) and np.array_equal(ids, expected[step][1]),
                    "Omitted or extra target page")
        output.append((bool(cut), ids))
        offset += 4*active
    require(offset == len(data), "Trailing target bytes")
    return output


def classify_catalog(catalog):
    meshes = np.array([p.mesh for p in catalog])
    return (np.ones(len(catalog), dtype=bool), meshes == 211, meshes == 212, (meshes != 211) & (meshes != 212))


def totals(triangles, mask):
    n = int(triangles[mask].sum(dtype=np.uint64))
    return dict(pages=int(np.count_nonzero(mask)), triangles=n, rawIndexBytes=12*n, rawOrdinalBytes=4*n)


def summarize(catalog, targets, frames, actors, meshes):
    triangles = np.array([p.triangles for p in catalog], dtype=np.uint64)
    use = classify_catalog(catalog)
    previous = np.zeros(len(catalog), dtype=bool)
    cumulative = previous.copy()
    rows = []
    seen_meshes = sorted({a.mesh for a in actors})
    summaries = {}
    for name, group in zip(GROUPS, use, strict=True):
        meshes_at_level = {p.mesh for p, member in zip(catalog, group, strict=True) if member}
        summaries[name] = dict(catalog=totals(triangles, group), assets=1 if meshes_at_level else 0,
                               meshes=len(meshes_at_level), instances=sum(a.mesh in meshes_at_level for a in actors),
                               retainedSourceL0=dict(indexBytes=sum(meshes[m].index_bytes for m in meshes_at_level),
                                                     vertexBytes=sum(meshes[m].vertex_bytes for m in meshes_at_level)))
    require(seen_meshes == sorted({p.mesh for p in catalog}), "Page and admitted mesh populations differ")

    for state, ids in zip(frames, targets, strict=True):
        visible = np.zeros(len(catalog), dtype=bool)
        visible[ids] = True
        entering = visible & ~previous
        first_use = visible & ~cumulative
        row = dict(step=state["step"], label=state["label"], cut=state["cut"], cohorts={})
        for name, group in zip(GROUPS, use, strict=True):
            row["cohorts"][name] = dict(demand=totals(triangles, group & visible),
                                         enteredSincePrevious=totals(triangles, group & entering),
                                         droppedSincePrevious=totals(triangles, group & previous & ~visible),
                                         firstUseNoEviction=totals(triangles, group & first_use),
                                         coldAfterCut=totals(triangles, group & visible) if state["cut"] else None)
        rows.append(row)
        cumulative |= visible
        previous = visible
    for name, group in zip(GROUPS, use, strict=True):
        report = summaries[name]
        report["routeUnionNoEviction"] = totals(triangles, group & cumulative)
        region = [(row["step"], row["cohorts"][name]["demand"]) for row in rows]
        peak_pages, peak_payload = (max(region, key=lambda pair:pair[1][k]) for k in ("pages", "rawIndexBytes"))
        size = report["catalog"]["rawIndexBytes"]
        report.update(peakPages=dict(step=peak_pages[0], **peak_pages[1]),
                      peakPayload=dict(step=peak_payload[0], **peak_payload[1]),
                      peakIndexPayloadFraction=peak_payload[1]["rawIndexBytes"]/size if size else None,
                      unionIndexPayloadFraction=report["routeUnionNoEviction"]["rawIndexBytes"]/size if size else None)
        samples = [row["cohorts"][name] for row in rows]
        report["additionalIndexOnlySidecar"] = dict(
            fullPayloadBytes=size, peakDemandBytes=peak_payload[1]["rawIndexBytes"],
            coldStartReadBytes=samples[0]["demand"]["rawIndexBytes"],
            noEvictionReadBytes=report["routeUnionNoEviction"]["rawIndexBytes"],
            previousFrameOnlyReadBytes=sum(s["enteredSincePrevious"]["rawIndexBytes"] for s in samples),
            flushOnCutPreviousFrameOnlyReadBytes=sum(
                (s["coldAfterCut"] or s["enteredSincePrevious"])["rawIndexBytes"] for s in samples))
    return summaries, rows


def main(tag):
    require(HOME.resolve() == HOME and re.fullmatch(r"[a-z][a-z0-9-]{0,40}", tag), "Expected a fresh DXRecovery tag")
    directory = HOME/tag
    model_digest = digest(gorge.MODEL)
    require(model_digest == MODEL_SHA and digest(gorge.MANIFEST) == MANIFEST_SHA,
            "Wrong Gorge model or camera manifest identity")
    model = gorge.geo._fields(gorge.MODEL.read_bytes())
    source = bytes.fromhex(model["meshArtifact"]).decode("utf8")
    require(source == "scene.rvdeps/meshes.rva" and (gorge.MODEL.parent/source).resolve(strict=True) == gorge.MESH,
            "Wrong cooked mesh artifact path")
    pins = {gorge.MODEL:model_digest, gorge.MESH:gorge.SOURCE, COMPANION:COMPANION_SHA256, LAYOUT:LAYOUT_SHA,
            gorge.MANIFEST:MANIFEST_SHA}
    for path in (CAMERA_CODE, Path(__file__).resolve(), Path(gorge.__file__).resolve(),
                 Path(gorge.geo.__file__).resolve(), HERE.parent/"leaves.py", HERE.parent/"rock_cut.py"):
        pins[path] = digest(path)
    materials = read_materials(model, pins)
    with gorge.MESH.open("rb") as stream, mmap.mmap(stream.fileno(), 0, access=mmap.ACCESS_READ) as data:
        require(hashlib.sha256(data).hexdigest() == gorge.SOURCE, "Wrong cooked mesh source identity")
        meshes = mesh_inventory(data)
    actors, rejected = instances(model, meshes, materials)
    table = cluster_rows(COMPANION.read_bytes(), gorge.SOURCE, COMPANION_SHA256, meshes)
    eligible = {a.mesh for a in actors}
    require(len(eligible) > 2, "Expected blacklisted and eligible static meshes beyond the two rocks")
    require(digest(LAYOUT) == LAYOUT_SHA, "Unexpected authored walkway identity")
    layout = json.loads(LAYOUT.read_bytes())
    require(layout["schema"] == "RVX.RainfallGorgeLayout" and layout["version"] == 1, "Unknown map layout schema")
    doc = json.loads(gorge.MANIFEST.read_bytes())
    matches = [sample for sample in doc["samples"] if sample["id"] == "rainfall-gorge"]
    require(len(matches) == 1 and gorge.geo.MODEL_ID in matches[0]["cookedAssetIds"], "Wrong authored sample manifest")
    entries = matches[0]["cameraBookmarks"]
    bookmarks = {b["id"]:b for b in entries}
    require(len(entries) == len(bookmarks) and {"hero", "forest", "walkthrough"} <= bookmarks.keys(), "Missing bookmark")
    frames = route(layout, bookmarks)
    directory.mkdir()
    route_path = directory/"route.json"
    save(route_path, dict(schema="RVX.Gorge.OfflineCameraRoute.v1", asset=gorge.geo.MODEL_ID,
                          description="Authored Gorge walkway and lens modeled offline from layout.json and sample C++."
                                      " Hero, Forest, walkthrough entry and Hero return are explicit experiment cuts."
                                      " Not captured camera matrices or full-rate runtime presentation.",
                          extent=gorge.geo.EXTENT, rows="Matrix rows multiply a column-vector world point",
                          sourceFixedTime=[1, 60], tickStride=SOURCE_TICK_STRIDE, jitterMarginPixels=MARGIN_PIXELS,
                          layoutSha256=LAYOUT_SHA, modelSha256=model_digest, frames=frames))
    route_sha = digest(route_path)
    layouts = {}
    artifacts = {route_path.name:route_sha}

    for size in PAGE_SIZES:
        catalog, ranges = pages_for(table, eligible, size)
        catalog_path = directory/f"pages-{size}.bin"
        catalog_path.write_bytes(encode_catalog(catalog, size, gorge.SOURCE, COMPANION_SHA256, model_digest))
        verify_catalog(catalog_path.read_bytes(), size, gorge.SOURCE, COMPANION_SHA256, model_digest, catalog)
        catalog_sha = digest(catalog_path)
        ids, count = [], []
        for state in frames:
            requested, considered, expanded = demand(catalog, ranges, actors, state["clipRows"])
            ids.append(requested)
            count.append(dict(allInstancePages=considered, visibleInstancePages=dict(zip(GROUPS[1:], expanded, strict=True))))
        targets_path = directory/f"targets-{size}.bin"
        rows = [(state["cut"], selected) for state, selected in zip(frames, ids, strict=True)]
        targets_path.write_bytes(encode_targets(catalog_sha, route_sha, len(catalog), rows))
        decode_targets(targets_path.read_bytes(), catalog_sha, route_sha, len(catalog), expected=rows)
        summaries, frame_stats = summarize(catalog, ids, frames, actors, meshes)
        for row, expanded in zip(frame_stats, count, strict=True):
            row.update(expanded)
        layouts[str(size)] = dict(pageCatalog=catalog_path.name, targetStream=targets_path.name,
                                  summary=summaries, frames=frame_stats)
        artifacts[catalog_path.name], artifacts[targets_path.name] = catalog_sha, digest(targets_path)
        print(size, "triangles/page,", len(catalog), "pages;",
              summaries["all"]["peakPayload"]["rawIndexBytes"], "of",
              summaries["all"]["catalog"]["rawIndexBytes"], "peak raw index bytes", flush=True)
    require(all(digest(path) == sha for path, sha in pins.items()), "Source drifted during page demand estimation")
    save(directory/"result.json", dict(schema="RVX.Gorge.PageDemand.v1", asset=gorge.geo.MODEL_ID, layouts=layouts,
         inputSha256={path.relative_to(ROOT).as_posix():sha for path, sha in pins.items()}, artifactsSha256=artifacts,
         source=dict(modelAssets=1, meshes=len(meshes), triangles=SOURCE_TRIANGLES, archiveBytes=gorge.MESH.stat().st_size,
                     v1CompanionBytes=COMPANION.stat().st_size,
                     fullSourceL0=dict(indexBytes=sum(m.index_bytes for m in meshes),
                                       vertexBytes=sum(m.vertex_bytes for m in meshes)),
                     modelNodes=int(model["nodeCount"]), eligibleMeshes=len(eligible), eligibleInstances=len(actors),
                     excludedInstanceReasons=rejected),
         formats=dict(pageCatalog="LE <8sIII32s32s32s>: RVXPGD01,version,pageSize,count,mesh/companion/model SHA256;"
                                 " count rows <7I6f>: mesh,section,ordinal,material,firstV1Leaf,leafCount,triangles,loXYZ,hiXYZ."
                                 " Implicit dense uint32 page IDs, asset bound by result.json.",
                      targetStream="LE <8sII32s32s>: RVXTGT01,version,count,catalog/route SHA256;"
                                   " each frame <IB3xI>: step,cut,zero pad,count; sorted count x uint32 page IDs."),
         caveats=["Offline frustum bounds only. No occlusion, raster/dispatch proof, actual read calls, cache policy or GPU memory claim.",
                  "Mesh/section page groups use the union of the V1 leaf bounds. Triangles stay referenced by the original leaf permutation.",
                  "rawIndexBytes assumes three uint32 indices per source triangle. rawOrdinalBytes is separate optional source-order metadata.",
                  "I/O fields are logical payload requested, with no allocation alignment, decompressor, staging, cache reloads or metadata bytes.",
                  "Retained L0 fields describe source stream bytes once per eligible mesh. Original shadow, velocity and BLAS/RT shading data remain.",
                  "Landscapes managed by runtime LOD, non-opaque/skin/wind/remapped cases and procedural runtime scene content are outside this cohort."]))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    main(**vars(parser.parse_args()))
