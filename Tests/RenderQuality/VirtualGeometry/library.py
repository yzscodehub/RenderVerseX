"""Generate independent, losslessly packed V2 heightfield sectors."""
import argparse
from concurrent.futures import ProcessPoolExecutor
import hashlib
from pathlib import Path
import re

import numpy as np

SCRIPTS = Path(__file__).resolve().parent

import fixture
import grid
from cooked import require
from pack import HEADER, LEVELS, PATCH, RECORD, local_geometry, split
from stage import HOME, digest, route, save


MAGIC = b"RVXGRID2"
VERSION = 2
FLAGS = 1
ALIGNMENT = 64
CELLS = 512
TILES_PER_SECTOR = 20
MAX_SECTORS = 100
Y_UNITS_PER_METER = 8192
GROUPS_PER_TILE = (CELLS // PATCH) ** 2
GROUPS_PER_SECTOR = TILES_PER_SECTOR * GROUPS_PER_TILE


def templates():
    """Return decoded layouts and their ordered headerless LE encodings."""
    layouts = []
    packed = bytearray()
    for step in LEVELS:
        used, indices = local_geometry(step)
        used = used.astype("<u2", copy=False)
        require(len(used) and used[-1] < (PATCH + 1) ** 2 and np.all(used[1:] > used[:-1]),
                "Invalid template vertex order")
        local = np.frombuffer(indices, dtype="<u2")
        require(len(local) and len(local) % 3 == 0 and local.max() < len(used), "Invalid template indices")
        packed.extend(used.tobytes())
        packed.extend(indices)
        layouts.append((used, indices))
    return layouts, packed


def describe_tile(positions, attributes):
    positions_sha = hashlib.sha256(memoryview(positions).cast("B")).hexdigest()
    tile_hash = hashlib.sha256()
    size = 0
    for attribute in attributes:
        data = memoryview(attribute).cast("B")
        tile_hash.update(data)
        size += data.nbytes
    return positions_sha, tile_hash.hexdigest(), size


def encode_tile(positions, triangles, translation):
    local = split(triangles, positions, CELLS)
    offset = np.asarray(translation, dtype="<f4")
    patches = local + offset
    require(patches.shape == (GROUPS_PER_TILE, (PATCH + 1) ** 2, 3) and np.isfinite(patches).all() and
            np.array_equal(patches - offset, local), "Invalid or inexact grid translation")
    heights = patches[:, :, 1].reshape(-1, PATCH + 1, PATCH + 1)
    errors = np.maximum.accumulate(
        np.stack([grid.vertical_error(heights, step) for step in LEVELS], axis=1), axis=1
    )
    require(np.isfinite(errors).all() and np.all(errors[:, 0] == 0), "Invalid heightfield error bound")
    return patches, errors


def encode_heights(points, lower, used):
    delta = (points[:, 1] - lower[1]) * Y_UNITS_PER_METER
    require(np.all((delta >= 0) & (delta <= 65535) & (delta == np.floor(delta))),
            "Height offsets do not fit the lossless V2 lattice")
    words = delta.astype("<u2")
    decoded = np.empty_like(points)
    decoded[:, 0] = lower[0] + (used % (PATCH + 1)).astype(np.float32) / 16
    decoded[:, 1] = lower[1] + words.astype(np.float32) / Y_UNITS_PER_METER
    decoded[:, 2] = lower[2] + (used // (PATCH + 1)).astype(np.float32) / 16
    require(decoded.tobytes() == points.tobytes(), "V2 decoding changed geometry bytes")
    return words.tobytes()


def write_sector(folder, sector, layouts, packed_templates, unique_positions, tools):
    folder.mkdir(exist_ok=False)
    source = hashlib.sha256()
    records = bytearray()
    byte_counts = [0] * len(LEVELS)
    decoded_counts = [0] * len(LEVELS)
    maxima = np.zeros(len(LEVELS), dtype=np.float64)
    scene_low = np.full(3, np.inf, dtype="<f4")
    scene_high = np.full(3, -np.inf, dtype="<f4")
    tile_rows = []
    source_bytes = 0
    triangle_count = 0
    with (folder / "pages.bin").open("xb") as output:
        for tile in range(TILES_PER_SECTOR):
            tile_id = sector * TILES_PER_SECTOR + tile
            attributes = fixture._tile_attributes(CELLS, tile_id)
            positions, normals, uvs, triangles = attributes
            vertices = (CELLS + 1) ** 2
            require(positions.shape == normals.shape == (vertices, 3) and uvs.shape == (vertices, 2) and
                    triangles.shape == (6 * CELLS**2,) and triangles.dtype == "<u4" and
                    all(a.dtype == "<f4" and np.isfinite(a).all() for a in attributes[:3]),
                    "Unexpected source attribute layout")
            positions_sha, tile_sha, size = describe_tile(positions, attributes)
            require(positions_sha not in unique_positions, "Duplicate source mesh positions")
            unique_positions.add(positions_sha)
            for attribute in attributes:
                source.update(memoryview(attribute).cast("B"))
            source_bytes += size
            triangle_count += len(triangles) // 3
            translation = fixture._translation(tile, 0, TILES_PER_SECTOR, 1)
            tile_rows.append(dict(id=tile_id, positionSha256=positions_sha, sourceSha256=tile_sha,
                                  sourceBytes=size, vertices=vertices, triangles=len(triangles) // 3,
                                  translation=translation))
            patches, errors = encode_tile(positions, triangles, translation)
            maxima = np.maximum(maxima, errors.max(axis=0))
            scene_low = np.minimum(scene_low, patches.min(axis=(0, 1)))
            scene_high = np.maximum(scene_high, patches.max(axis=(0, 1)))
            for patch, bounds in zip(patches, errors, strict=True):
                low, high = patch.min(axis=0), patch.max(axis=0)
                require(high[0] - low[0] == high[2] - low[2] == 2.0, "V2 patch must span 2 m in XZ")
                for level, (used, indices) in enumerate(layouts):
                    points = patch[used]
                    heights = encode_heights(points, low, used)
                    payload = points.tobytes() + indices
                    records.extend(RECORD.pack(output.tell(), len(payload), len(used), len(indices) // 2,
                                               level, *low, *high, bounds[level], hashlib.sha256(payload).digest()))
                    padding = (-len(heights)) % ALIGNMENT
                    output.write(heights)
                    output.write(bytes(padding))
                    byte_counts[level] += len(heights) + padding
                    decoded_counts[level] += len(payload)
            # Discard the tile before producing the next source mesh.
            del attributes, positions, normals, uvs, triangles, patches, errors
        require(output.tell() == sum(byte_counts), "Stored page totals differ")
    require(triangle_count == 2 * CELLS**2 * TILES_PER_SECTOR and
            len(records) == GROUPS_PER_SECTOR * len(LEVELS) * RECORD.size, "Sector mesh or group count differs")
    header = HEADER.pack(MAGIC, VERSION, GROUPS_PER_SECTOR, len(LEVELS), RECORD.size, ALIGNMENT, FLAGS,
                         source.digest())
    index = bytearray(header)
    index.extend(records)
    index.extend(packed_templates)
    index.extend(hashlib.sha256(index).digest())
    with (folder / "hierarchy.bin").open("xb") as output:
        output.write(index)
    save(folder / "route.json", route([scene_low.tolist(), scene_high.tolist()], tile_rows[-1]["translation"]))

    levels = [dict(step=step, trianglesPerPatch=len(indices) // 6, bytes=byte_counts[level],
                   payloadBytes=decoded_counts[level], maxError=float(maxima[level]))
              for level, (step, (_, indices)) in enumerate(zip(LEVELS, layouts, strict=True))]
    sizes = {name: (folder / name).stat().st_size for name in ("hierarchy.bin", "pages.bin", "route.json")}
    save(folder / "manifest.json", dict(schema="RVX.GridHierarchy.v2", sector=sector,
                                      patches=GROUPS_PER_SECTOR, sourceTriangles=triangle_count,
                                      sourceDigest=source.hexdigest(), sourceAttributeBytes=source_bytes,
                                      sourceMeshes=tile_rows, levels=levels, tools=tools, sizes=sizes,
                                      files={name: digest(folder / name) for name in sizes}))
    return dict(name=folder.name, manifestSha256=digest(folder / "manifest.json"),
                sourceTriangles=triangle_count, sourceAttributeBytes=source_bytes,
                pageBytes=sizes["pages.bin"], indexBytes=sizes["hierarchy.bin"], routeBytes=sizes["route.json"])


def partition(args):
    target, sector, tools = args
    layouts, packed_templates = templates()
    hashes = set()
    entry = write_sector(target / f"sector-{sector:03d}", sector, layouts, packed_templates, hashes, tools)
    return entry, hashes


def generate(target, sectors):
    require(type(sectors) is int and 1 <= sectors <= MAX_SECTORS, "Expected 1 to 100 sectors")
    target.mkdir(exist_ok=False)
    sources = [Path(__file__).resolve(), *(SCRIPTS / name for name in ("fixture.py", "grid.py", "pack.py", "stage.py"))]
    tools = {path.name: digest(path) for path in sources}
    unique_positions = set()
    items = []
    # Sectors own disjoint output directories. Publish the top-level index
    # in stable order only after cross-sector source identity checks.
    with ProcessPoolExecutor(max_workers=min(4, sectors)) as pool:
        jobs = ((target, sector, tools) for sector in range(sectors))
        for item, hashes in pool.map(partition, jobs):
            require(unique_positions.isdisjoint(hashes), "Duplicate geometry across sectors")
            unique_positions.update(hashes)
            items.append(item)
            if len(items) == 1 or len(items) % 10 == 0 or len(items) == sectors:
                print(f"Packed {len(items)}/{sectors} independent sectors", flush=True)
    require(all(digest(path) == tools[path.name] for path in sources), "Generator source changed during packing")
    counts = {key: sum(item[key] for item in items)
              for key in ("sourceTriangles", "sourceAttributeBytes", "pageBytes", "indexBytes", "routeBytes")}
    require(counts["sourceTriangles"] == 2 * CELLS**2 * TILES_PER_SECTOR * sectors and
            len(unique_positions) == TILES_PER_SECTOR * sectors, "Library totals differ")
    counts["uniqueSourceTriangles"] = counts.pop("sourceTriangles")
    save(target / "manifest.json", dict(schema="RVX.GridLibrary.v2", sectorCount=sectors,
                                       sourceMeshes=len(unique_positions), tools=tools, sectors=items, **counts))
    print(f"{counts['uniqueSourceTriangles']:,} source triangles in {len(items)} independently loadable sectors")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--sectors", type=int, choices=range(1, MAX_SECTORS + 1), default=MAX_SECTORS)
    options = parser.parse_args()
    require(HOME.resolve() == HOME and re.fullmatch(r"[a-z][a-z0-9-]{0,45}", options.tag), "Bad local tag")
    generate(HOME / options.tag, options.sectors)


if __name__ == "__main__":
    main()
