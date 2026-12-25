"""Generate a conservative local-space directional enclosure for cooked Gorge mesh 211."""

import argparse
from hashlib import sha256
from itertools import product
import json
from pathlib import Path
import sys

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
import geometry_projection as geometry
import index_order
from query_rows import read_capture


HOME = geometry.ROOT/"build/N0"
OUTPUT = HOME/"supports"
HEADER = "GorgeSupportData.h"
DIRECTIONS = tuple(product((-1, 0, 1), repeat=3))
PLANES = ("left", "right", "bottom", "top", "near", "far")
MARGIN_SCALE = 1.e-4


def _direction_index(direction):
    x, y, z = direction
    return int((x+1)*9+(y+1)*3+z+1)


def build_support(positions):
    """Enclose all authored float32 vertex positions, evaluated in float64."""
    points = np.asarray(positions, dtype=np.float64)
    if points.ndim != 2 or points.shape[1] != 3 or not len(points) or not np.isfinite(points).all():
        raise ValueError("Expected finite three-component cooked positions")
    if not np.array_equal(points, points.astype(np.float32).astype(np.float64)):
        raise ValueError("Expected original float32 positions")
    table = np.zeros(27)
    for direction in DIRECTIONS:
        if direction == (0, 0, 0):
            continue
        x, y, z = (points*np.asarray(direction)).T
        # ±float32 coordinates are exact in double. Round each addition
        # outward, including the intermediate sum when two axes cancel.
        upper = np.nextafter(np.nextafter(x+y, np.inf)+z, np.inf)
        table[_direction_index(direction)] = float(upper.max())
    return table


def support_upper(table, normal):
    """Use subadditivity along the three nested signed directions."""
    order = np.argsort(-np.abs(normal), kind="stable")
    magnitudes = np.abs(normal)[order]
    directions = np.eye(3, dtype=int)[order]*np.sign(normal[order, None]).astype(int)
    u, v, w = directions
    a, b, c = magnitudes
    return ((a-b)*table[_direction_index(u)] +
            (b-c)*table[_direction_index(u+v)] +
            c*table[_direction_index(u+v+w)])


def guarded_planes(view_projection, extent):
    width, height = extent
    if not np.isfinite(extent).all() or width <= 0 or height <= 0:
        raise ValueError("Expected a positive finite camera extent")
    row0, row1, row2, row3 = view_projection
    horizontal = (1.+2./width)*row3
    vertical = (1.+2./height)*row3
    return np.array((horizontal+row0, horizontal-row0, vertical+row1, vertical-row1, row2, row3-row2))


def refine(table, view_projection, extent, world):
    """Fail open unless a guarded clip plane proves full rejection."""
    table = np.asarray(table, dtype=np.float64)
    view_projection = np.asarray(view_projection, dtype=np.float64)
    world = np.asarray(world, dtype=np.float64)
    invalid = {"rejected": False, "failOpen": "nonfinite", "planes": []}
    if (table.shape != (27,) or world.shape != (4, 4) or view_projection.shape != (4, 4)
            or len(extent) != 2 or not all(np.isfinite(x).all() for x in (table, world, view_projection, extent))
            or any(n <= 0. for n in extent)):
        return invalid
    with np.errstate(over="ignore", invalid="ignore"):
        local_planes = guarded_planes(view_projection, extent) @ world
        if not np.isfinite(local_planes).all():
            return invalid
        upper = np.array([support_upper(table, normal) for normal in local_planes[:, :3]])
        offset = local_planes[:, 3]
        combined = upper+offset
        margins = MARGIN_SCALE*(1.+np.abs(offset)+np.abs(upper))
        # Require a positive conservative near-plane distance before using
        # supplementary rejection. Camera crossings and near ambiguity stay visible.
        negative_near_upper = support_upper(table, -local_planes[4, :3])
        near_lower = offset[4]-negative_near_upper
        near_margin = MARGIN_SCALE*(1.+abs(offset[4])+abs(negative_near_upper))
    if not all(np.isfinite(x).all() for x in (upper, combined, margins, near_lower, near_margin)):
        return invalid
    near_guard = near_lower <= near_margin
    tests = [
        {
            "plane": name,
            "localNormal": local_planes[i, :3].tolist(),
            "offset": float(offset[i]),
            "supportUpper": float(upper[i]),
            "upperWithOffset": float(combined[i]),
            "margin": float(margins[i]),
            "rejected": bool(not near_guard and combined[i] < -margins[i]),
        }
        for i, name in enumerate(PLANES)
    ]
    return {
        "rejected": any(plane["rejected"] for plane in tests),
        "failOpen": "nearPlane" if near_guard else None,
        "nearLowerBound": float(near_lower),
        "nearMargin": float(near_margin),
        "planes": tests,
    }


def _oracle_frame(world_points, frame):
    """Visit every projected vertex, independently of the support representation."""
    clip = world_points @ np.asarray(frame["viewProjection"]).T
    if not np.isfinite(clip).all():
        raise ValueError("Nonfinite clip vertices in the pinned scene")
    plane_values = clip @ geometry.CLIP_PLANES.T
    max_values = plane_values.max(0)
    w = clip[:, 3]
    # Cartesian H/W extrema are useful diagnostics only for all-positive W.
    ndc = clip[:, :3]/w[:, None] if np.all(w > 0.) else None
    return {
        "tick": frame["tick"],
        "frameSequence": frame["frameSequence"],
        "jitterPixels": frame["jitterPixels"],
        "clipWRange": [float(w.min()), float(w.max())],
        "ndcBounds": None if ndc is None else [ndc.min(0).tolist(), ndc.max(0).tolist()],
        "planes": {name: {"exactVertexMax": float(max_values[i]), "rejected": bool(max_values[i] < 0.)}
                   for i, name in enumerate(PLANES)},
    }


def _study(projection, mesh, table):
    base = np.asarray(projection["unjitteredViewProjection"])
    extent = projection["extent"]
    points = np.column_stack((mesh.positions, np.ones(len(mesh.positions))))
    guarded = guarded_planes(base, extent)
    nodes = []
    for instance in projection["instances"]:
        if instance["meshIndex"] != mesh.index:
            continue
        node = instance["nodeIndex"]
        world = np.asarray(instance["worldMatrix"])
        result = refine(table, base, extent, world)
        if result["failOpen"] == "nonfinite":
            raise ValueError(f"Nonfinite geometry in pinned node {node}")
        world_points = points @ world.T
        guarded_max = (world_points @ guarded.T).max(0)
        oracles = [_oracle_frame(world_points, frame) for frame in projection["frames"]]
        for plane, exact in zip(result["planes"], guarded_max, strict=True):
            tolerance = 64*np.finfo(np.float64).eps*(1.+abs(plane["offset"])+abs(plane["supportUpper"]))
            if plane["upperWithOffset"] + tolerance < exact:
                raise ValueError(f"Support excludes a vertex of node {node} on {plane['plane']}")
            if plane["rejected"] and not all(frame["planes"][plane["plane"]]["rejected"] for frame in oracles):
                raise ValueError(f"Unsafe jittered rejection for node {node} on {plane['plane']}")
            plane["exactVertexMax"] = float(exact)
        flags = [
            next(item["frustumCandidate"] for item in frame["instances"] if item["nodeIndex"] == node)
            for frame in projection["frames"]
        ]
        if len(set(flags)) != 1:
            raise ValueError(f"Unjittered frustum candidate changed for node {node}")
        nodes.append({
            "nodeIndex": node,
            "sourceNodeName": instance["sourceNodeName"],
            "frustumCandidate": flags[0],
            **result,
            "oracleFrames": oracles,
        })
    return {
        "rejectedNodes": [row["nodeIndex"] for row in nodes if row["rejected"]],
        "newlyRejectedNodes": [row["nodeIndex"] for row in nodes if row["rejected"] and row["frustumCandidate"]],
        "nodes": nodes,
    }


def _read_projection(view):
    path = HOME/f"post-projection-{view}.json"
    raw = path.read_bytes()
    data = json.loads(raw)
    window = HOME/f"post-{view}/rainfall-gorge-deferred-window.json"
    replay = geometry.analyze(view, window)
    for key in ("schema", "extent", "camera", "instances", "inputs", "unjitteredViewProjection", "frames"):
        if data[key] != replay[key]:
            raise ValueError(f"Stored projection does not reproduce the pinned {view} input: {key}")
    return data, sha256(raw).hexdigest()


def _original_capture(projection):
    directory = HOME/"lod-original-hero"
    receipt_bytes = (directory/"result.json").read_bytes()
    receipt = json.loads(receipt_bytes)
    queries = read_capture(directory, projection)
    raw = (directory/"index.json").read_bytes()
    proof = json.loads(raw)
    materials = queries["targetMaterials"]["211"]
    original = index_order.SOURCE_INDEX_SHA256
    if (queries["receiptSha256"] != sha256(receipt_bytes).hexdigest() or queries["mode"] != "stats"
            or receipt["imageParity"]["status"] != "matched"
            or sha256(raw).hexdigest() != receipt["files"]["index.json"]
            or proof.get("schema") != "RVX.GorgeIndex.v1" or not proof["valid"]
            or proof["bytes"] != 4*index_order.INDICES
            or proof["sourceSha256"] != original or proof["selectedSha256"] != original
            or proof["assetId"] != materials["geometryAsset"]
            or proof["handle"] != {"slot": materials["meshSlot"], "generation": materials["meshGeneration"]}):
        raise ValueError("Expected the presented original mesh 211 upload and draw identity")
    return {
        "receiptSha256": queries["receiptSha256"],
        "indexProofSha256": sha256(raw).hexdigest(),
        "sourceIndexSha256": original,
        "sourceAssetId": proof["assetId"],
    }


def _render_header(table):
    # Hexfloat literals round-trip the outward-expanded endpoints exactly.
    values = [float(item).hex() for item in table]
    rows = [", ".join(values[i:i+3]) for i in range(0, 27, 3)]
    return ("#pragma once\n\nnamespace RVX::GorgeLab\n{\n"
            "inline constexpr double kRockSupport[27] = {\n"
            + ",\n".join("    "+row for row in rows) +
            "\n};\n}\n").encode("ascii")


def prepare_support() -> tuple[bytes, dict]:
    hero, hero_hash = _read_projection("hero")
    forest, forest_hash = _read_projection("forest")
    inputs = hero["inputs"]
    if any(inputs[key] != forest["inputs"][key] for key in ("manifestSha256", "modelSha256", "meshSha256")):
        raise ValueError("Hero and Forest source assets differ")
    capture = _original_capture(hero)
    mesh, _ = index_order._load_wall(inputs)
    table = build_support(mesh.positions)
    header = _render_header(table)
    return header, {
        "schema": "RVX.GorgeGeometry.DopSupport.v1",
        "passed": True,
        "meshIndex": mesh.index,
        "vertexCount": len(mesh.positions),
        "supportIndex": "(x+1)*9+(y+1)*3+z+1",
        "supports": table.tolist(),
        "guardPixels": 1,
        "marginScale": MARGIN_SCALE,
        "inputs": {
            "meshSha256": inputs["meshSha256"],
            "modelSha256": inputs["modelSha256"],
            "originalHero": capture,
            "projectionSha256": {"hero": hero_hash, "forest": forest_hash},
        },
        "files": {HEADER: sha256(header).hexdigest()},
        "views": {name: _study(data, mesh, table) for name, data in (("hero", hero), ("forest", forest))},
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    subcommands = parser.add_subparsers(required=True)
    subcommands.add_parser("supports")
    parser.parse_args()
    header, receipt = prepare_support()
    index_order._publish(OUTPUT, {HEADER: header}, receipt)


if __name__ == "__main__":
    main()
