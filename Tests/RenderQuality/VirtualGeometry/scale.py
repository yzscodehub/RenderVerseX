"""CPU-scale validation of distinct, seam-locked heightfield LOD groups."""

import argparse
import hashlib
from pathlib import Path

import numpy as np

import fixture
import grid
from cooked import require
from hierarchy import DTYPE, select
from pack import ALIGN, LEVELS, PATCH, local_geometry, split
from stage import HOME, digest, route, save


TILE_COLUMNS = 20
TILE_ROWS = 10
CELLS = 512
ERROR_PIXELS = 1.0
ATTRIBUTE_NAMES = ("positions", "normals", "uvs", "indices")
POSES = ((1, "overview"), (150, "approach"), (300, "near"),
         (315, "turn"), (331, "cut"), (420, "retreat"))


def fill_tile(tile, cells, translation, section, layouts, mesh_hashes, position_hashes):
    attributes = fixture._tile_attributes(cells, tile)
    positions, normals, uvs, indices = attributes
    vertex_count = (cells + 1)**2
    require(positions.shape == (vertex_count, 3) and normals.shape == positions.shape and
            uvs.shape == (vertex_count, 2) and indices.shape == (6*cells*cells,),
            "Unexpected source vertex or index counts")
    require(all(array.dtype == "<f4" and np.isfinite(array).all()
                for array in (positions, normals, uvs)) and indices.dtype == "<u4",
            "Invalid source attributes")
    geometry_hash = hashlib.sha256(memoryview(positions).cast("B")).hexdigest()
    mesh_hash = hashlib.sha256()
    for array in attributes:
        mesh_hash.update(memoryview(array).cast("B"))
    mesh_digest = mesh_hash.hexdigest()
    require(geometry_hash not in position_hashes and mesh_digest not in mesh_hashes,
            "Duplicate source geometry")
    position_hashes.add(geometry_hash)
    mesh_hashes.add(mesh_digest)

    patches = split(indices.reshape(-1, 3), positions, cells)
    patches += translation
    require(np.isfinite(patches).all(), "Invalid world-space patch bounds")
    section["lo"] = patches.min(axis=1)[:, None, :]
    section["hi"] = patches.max(axis=1)[:, None, :]
    heights = patches[:, :, 1].reshape(-1, PATCH+1, PATCH+1)
    errors = np.stack([grid.vertical_error(heights, step) for step in LEVELS], axis=1)
    section["error"] = np.maximum.accumulate(errors, axis=1)
    require(np.isfinite(errors).all() and (errors >= 0).all() and (errors[:, 0] == 0).all(),
            "Invalid height error bound")
    for level, (vertices, index_count, size) in enumerate(layouts):
        section["vertices"][:, level] = vertices
        section["indices"][:, level] = index_count
        section["bytes"][:, level] = size
        section["level"][:, level] = level
    return dict(tile=tile, translation=translation.tolist(), vertices=vertex_count,
                triangles=indices.size//3, meshSha256=mesh_digest, positionSha256=geometry_hash,
                sourceBytes=dict(zip(ATTRIBUTE_NAMES, (array.nbytes for array in attributes))))


def simulate(columns=TILE_COLUMNS, rows=TILE_ROWS, cells=CELLS):
    require(1 <= columns <= TILE_COLUMNS and 1 <= rows <= TILE_ROWS and
            cells in (32, 64, 128, 256, 512), "Unsupported stress dimensions")
    tile_count = columns * rows
    patches_per_tile = (cells//PATCH)**2
    group_count = tile_count * patches_per_tile
    layouts = []
    for step in LEVELS:
        used, index_bytes = local_geometry(step)
        layouts.append((len(used), len(index_bytes)//2, len(used)*12+len(index_bytes)))

    table = np.zeros((group_count, len(LEVELS)), dtype=DTYPE)
    mesh_hashes, position_hashes = set(), set()
    sources = []
    for tile in range(tile_count):
        origin = np.array([(tile % columns)*fixture.TILE_SPACING, 0,
                           (tile // columns)*fixture.TILE_SPACING], dtype="<f4")
        first = tile * patches_per_tile
        sources.append(fill_tile(tile, cells, origin, table[first:first+patches_per_tile],
                                 layouts, mesh_hashes, position_hashes))
    source_triangles = sum(item["triangles"] for item in sources)
    require(source_triangles == tile_count*2*cells*cells == int(table["indices"][:, 0].sum())//3 and
            len(mesh_hashes) == len(position_hashes) == tile_count,
            "Wrong number of distinct source triangles")

    course = route([table["lo"][:, 0].min(axis=0).tolist(), table["hi"][:, 0].max(axis=0).tolist()],
                   sources[-1]["translation"])
    views = []
    for tick, phase in POSES:
        pose = course["poses"][tick-1]
        require(pose["tick"] == tick, "Pose index mismatch")
        choice, error, clipped = select(table, course, pose, ERROR_PIXELS)
        active = np.flatnonzero(choice >= 0)
        levels = choice[active]
        require(active.size > 0 and np.all(levels < len(LEVELS)), "Missing eligible geometry")
        records = table[active, levels]
        bounds = error[active, levels]
        full = int(table["indices"][active, 0].sum())//3
        triangles = int(records["indices"].sum())//3
        require(0 < triangles <= full <= source_triangles and bounds.max() <= ERROR_PIXELS,
                "Invalid selected counts or projected error")
        views.append(dict(tick=tick, phase=phase, pose=pose, visiblePatches=int(active.size),
                          levelCounts=np.bincount(levels, minlength=len(LEVELS)).tolist(),
                          triangles=triangles, fullDetailVisibleTriangles=full,
                          maximumProjectedErrorPixels=float(bounds.max()),
                          fullDetailNearPlanePatches=int(clipped[active].sum()),
                          selectedPayloadBytes=int(records["bytes"].sum())))
    require(views[0]["fullDetailVisibleTriangles"] == source_triangles,
            "Overview did not exercise the full source extent")

    bytes_by_attribute = {name:sum(tile["sourceBytes"][name] for tile in sources) for name in ATTRIBUTE_NAMES}
    level_model = [dict(step=step, verticesPerPatch=vertices, trianglesPerPatch=index_count//3,
                        maximumVerticalErrorMeters=float(table["error"][:, level].max()),
                        allPatchPayloadBytes=group_count*size,
                        allPatchPageAlignedBytes=group_count*((size+ALIGN-1)//ALIGN*ALIGN))
                   for level, (step, (vertices, index_count, size)) in enumerate(zip(LEVELS, layouts))]
    return dict(schema="RVX.GridScale.v1", execution="generated-heightfield-cpu-selection",
                sourceLayout=dict(columns=columns, rows=rows, cellsPerTile=cells,
                                  fixtureSeed=fixture.SEED, tileSpacingMeters=fixture.TILE_SPACING),
                uniqueSourceMeshes=tile_count, uniqueSourceTriangles=source_triangles,
                sourceVertices=sum(tile["vertices"] for tile in sources),
                sourceAttributeBytes=bytes_by_attribute, sourceMeshBytes=sum(bytes_by_attribute.values()),
                patchGroups=group_count, selectionDirectoryBytes=table.nbytes, levels=level_model, meshes=sources,
                view=dict(width=course["width"], height=course["height"], verticalFovDegrees=course["verticalFovDegrees"],
                          maximumErrorPixels=ERROR_PIXELS, selection="independent-poses"),
                poses=views)


def run(output):
    output = output.absolute()
    require(HOME.resolve(strict=True) == HOME and output.parent.resolve(strict=True) == HOME and
            output.suffix == ".json" and not output.exists() and not output.is_symlink(),
            "Expected a fresh JSON path directly under build/VG")
    scripts = ("scale.py", "fixture.py", "grid.py", "pack.py", "hierarchy.py", "resident.py", "stage.py")
    runner = Path(__file__).resolve().parent
    pins = {name:digest(runner/name) for name in scripts}
    result = simulate()
    require(result["uniqueSourceTriangles"] == 104_857_600 and
            result["poses"][0]["triangles"] < result["uniqueSourceTriangles"],
            "Scale target or overview LOD contrast missed")
    require(all(digest(runner/name) == checksum for name, checksum in pins.items()), "Source scripts changed")
    result["tools"] = pins
    save(output, result)
    print(result["uniqueSourceTriangles"], "unique CPU source triangles and", result["patchGroups"], "patch groups")
    for pose in result["poses"]:
        print(pose["tick"], pose["phase"], pose["triangles"], "of", pose["fullDetailVisibleTriangles"],
              "triangles at", pose["maximumProjectedErrorPixels"], "pixels")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    run(parser.parse_args().output)
