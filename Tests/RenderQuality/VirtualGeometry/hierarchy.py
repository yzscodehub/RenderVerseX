"""Conservative heightfield LOD traversal. One replacement per visible patch."""
import argparse
import hashlib
import json
from pathlib import Path
import re

import numpy as np

import fixture
import grid
from cooked import arrays, require
from pack import ALIGN, HEADER, LEVELS, MAGIC, RECORD, local_geometry, split
from resident import projection
from stage import HOME, ROOT, digest, save

DTYPE = np.dtype([("offset", "<u8"), ("bytes", "<u4"), ("vertices", "<u4"), ("indices", "<u4"),
                  ("level", "<u4"), ("lo", "<f4", 3), ("hi", "<f4", 3), ("error", "<f8"), ("sha", "V32")])


def directory(root):
    manifest = json.loads((root/"manifest.json").read_bytes())
    require(manifest["schema"] == "RVX.GridHierarchy.v1", "Unknown format")
    for name in ("hierarchy.bin", "pages.bin", "route.json"):
        require(digest(root/name) == manifest["files"][name], "Package hash mismatch")
    data = (root/"hierarchy.bin").read_bytes()
    magic, version, groups, levels, stride, alignment, flags, source = HEADER.unpack_from(data)
    require(magic == MAGIC and version == 1 and levels == len(LEVELS) and 0 < groups <= 64*256 and
            stride == RECORD.size == DTYPE.itemsize and alignment == ALIGN and flags == 0 and any(source) and
            groups == manifest["patches"] and len(data) == HEADER.size+groups*stride*levels+32 and
            hashlib.sha256(data[:-32]).digest() == data[-32:], "Invalid index")
    pages = np.frombuffer(data, DTYPE, groups*levels, HEADER.size).reshape(groups, levels)
    require(np.all(pages["level"] == np.arange(levels)) and np.all(pages["bytes"] <= 32768) and
            np.all(np.isfinite(pages["error"])) and np.all(pages["error"][:, 0] == 0) and
            np.all(np.diff(pages["error"], axis=1) >= 0), "Bad LOD or error ordering")
    for key in ("lo", "hi"):
        require(np.all(pages[key] == pages[key][:, :1]) and np.isfinite(pages[key]).all(), "AABB drift")
    require(np.all(pages["lo"] <= pages["hi"]), "Backwards AABB")
    sizes = (pages["bytes"].ravel().astype(np.uint64)+ALIGN-1)//ALIGN*ALIGN
    require(np.array_equal(pages["offset"].ravel(), np.cumsum(sizes)-sizes) and
            sizes.sum() == (root/"pages.bin").stat().st_size, "Page ranges do not partition archive")
    return pages


def source_groups(root, table):
    """Rebuild each full patch and its error bound from the pinned cooked input."""
    manifest = json.loads((root/"manifest.json").read_bytes())
    require(re.fullmatch(r"[a-z][a-z0-9-]{0,45}", manifest["source"]), "Invalid source tag")
    source = HOME/manifest["source"]
    require(source.resolve() == source and digest(source/"report.json") == manifest["sourceReport"], "Source drift")
    report = json.loads((source/"report.json").read_bytes())
    summary = report["source"]
    require(fixture.validate(source/"source") == summary and summary["copies"] == 1, "Stale source fixture")
    mesh = source/"package/cooked"/report["asset"]/"scene.rvdeps/meshes.rva"
    with (root/"hierarchy.bin").open("rb") as stream:
        source_hash = HEADER.unpack(stream.read(HEADER.size))[-1].hex()
    require(mesh.resolve().is_relative_to(source) and digest(mesh) == source_hash ==
            report["files"][mesh.relative_to(ROOT).as_posix()], "Mismatched cooked source")
    nodes = json.loads((source/"source/scene.gltf").read_bytes())["nodes"]
    cells = summary["cells"]
    cursor = 0
    for i, (tri, pos) in enumerate(arrays(mesh, cells, summary["tiles"])):
        offset = np.asarray(nodes[i]["translation"], dtype=np.float32)
        local = split(tri, pos, cells)
        patches = local+offset
        require(np.array_equal(patches-offset, local), "Inexact grid translation")
        heights = patches[:, :, 1].reshape(-1, 33, 33)
        exact = np.maximum.accumulate(np.stack([grid.vertical_error(heights, step)
                                                for step in LEVELS], axis=1), axis=1)
        require(np.array_equal(exact, table["error"][cursor:cursor+len(patches)]), "Projection error mismatch")
        cursor += len(patches)
        yield from patches


def audit_pages(root, table):
    layouts = [local_geometry(step) for step in LEVELS]
    with (root/"pages.bin").open("rb") as stream:
        for group, expected in zip(table, source_groups(root, table), strict=True):
            full = None
            for page, (used, index_bytes) in zip(group, layouts):
                stream.seek(int(page["offset"]))
                payload = stream.read(int(page["bytes"]))
                require(hashlib.sha256(payload).digest() == bytes(page["sha"]) and
                        page["vertices"] == len(used) and page["indices"]*2 == len(index_bytes) and
                        len(payload) == len(used)*12+len(index_bytes) and payload[len(used)*12:] == index_bytes,
                        "Incorrect page size, indices or digest")
                points = np.frombuffer(payload, "<f4", len(used)*3).reshape(-1, 3)
                if full is None:
                    full = points
                    require(np.array_equal(full, expected), "Full page differs from the cooked mesh")
                    require(np.array_equal(full.min(axis=0), page["lo"]) and
                            np.array_equal(full.max(axis=0), page["hi"]), "Page bound mismatch")
                require(np.array_equal(points, full[used]), "Coarse level moved a source vertex")


def project(lo, hi, matrix, width, height):
    """Bound Euclidean pixel displacement over a patch under vertical-only error."""
    mid, half = (lo+hi)*0.5, (hi-lo)*0.5
    x, y, z, w = matrix
    planes = np.array([w+x, w-x, w+y, w-y, z, w-z])
    maximum = mid @ planes[:, :3].T + planes[:, 3] + half @ np.abs(planes[:, :3].T)
    visible = np.all(maximum >= -1.e-5, axis=1)
    lower_w = mid @ w[:3] + w[3] - half @ np.abs(w[:3])
    lower_z = mid @ z[:3] + z[3] - half @ np.abs(z[:3])
    clipped = (lower_w <= 1.e-6) | (lower_z <= 1.e-6)
    safe = np.where(clipped, 1., lower_w)
    # |a'/w' - a/w| <= error * (|a_y| + max |a/w| * |w_y|) / min w.
    # Both endpoints and the segment between them are inside the same box.
    components = []
    for row, scale in ((x, width/2), (y, height/2)):
        magnitude = np.abs(mid @ row[:3]+row[3]) + half @ np.abs(row[:3])
        components.append(scale*(abs(row[1])+magnitude*abs(w[1])/safe)/safe)
    return visible, clipped, np.hypot(*components)*(1.+1.e-10)


def select(pages, route, pose, pixels, prior=None):
    matrix = projection(pose, route).astype(np.float64)
    visible, clipped, rate = project(pages["lo"][:, 0].astype(float), pages["hi"][:, 0].astype(float),
                                     matrix, route["width"], route["height"])
    bounds = pages["error"]*rate[:, None]
    require(pixels > 0 and np.isfinite(pixels) and np.isfinite(bounds).all(), "Bad projection")
    threshold = np.full(bounds.shape, pixels, dtype=float)
    if prior is not None and not pose["cut"]:
        # Require a margin before switching into a coarser level. Refine
        # immediately if the error would exceed the selected quality budget.
        threshold[(np.arange(len(LEVELS)) > prior[:, None]) & (prior[:, None] >= 0)] *= 0.8
    choice = (bounds <= threshold).sum(axis=1).astype(np.int32)-1
    choice[clipped] = 0
    choice[~visible] = -1
    active = np.flatnonzero(visible)
    require(np.all(choice[active] >= 0) and np.all(bounds[active, choice[active]] <= pixels) and
            np.all(choice[clipped & visible] == 0), "Incomplete or inaccurate cut")
    return choice, bounds, clipped


def audit(tag, output):
    require(re.fullmatch(r"[a-z][a-z0-9-]{0,45}", tag) and HOME.resolve() == HOME, "Invalid local tag")
    root = HOME/tag
    pages = directory(root)
    audit_pages(root, pages)
    route = json.loads((root/"route.json").read_bytes())
    poses = route["poses"]
    require([p["tick"] for p in poses] == list(range(1,421)), "Incomplete route")
    results = {}
    for pixels in (0.5, 1., 2.):
        rows = []
        previous = None
        for pose in poses:
            selected, errors, clipped = select(pages, route, pose, pixels, previous)
            active = np.flatnonzero(selected >= 0)
            levels = selected[active]
            tri = int(pages["indices"][active, levels].sum())//3
            changed = 0 if previous is None or pose["cut"] else int(np.count_nonzero(
                (previous >= 0) & (selected >= 0) & (selected != previous)))
            rows.append(dict(tick=pose["tick"], triangles=tri, full=len(active)*2048,
                             counts=np.bincount(levels, minlength=4).tolist(), switches=changed,
                             nearPlaneFull=int(clipped[active].sum()),
                             maxPixels=float(errors[active, levels].max(initial=0))))
            previous = selected
        total = sum(r["triangles"] for r in rows)
        full = sum(r["full"] for r in rows)
        require(0 < total < full, "No LOD contrast")
        results[str(pixels)] = dict(rows=rows, triangleRatio=total/full, switches=sum(r["switches"] for r in rows))
        print(pixels, total/full, "switches", results[str(pixels)]["switches"])
    save(output, dict(schema="RVX.GridLOD.v1", manifest=digest(root/"manifest.json"), results=results))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("output", type=Path)
    audit(**vars(parser.parse_args()))
