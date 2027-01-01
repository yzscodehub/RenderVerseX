"""Verify selected sectors from the compressed archive with real Vulkan submissions."""
import argparse
import hashlib
import json
from pathlib import Path
import re

import numpy as np

from cooked import require
import fixture
from grid import vertical_error
from hierarchy import DTYPE, directory
from pack import HEADER, LEVELS, local_geometry, split
from stage import HOME, digest, save
from stream import run_verified


def validate(root, sector):
    doc = json.loads((root/"manifest.json").read_bytes())
    require(doc["schema"] == "RVX.GridHierarchy.v2" and doc["patches"] == 5120 and
            doc["sourceTriangles"] == 10485760, "Wrong sector layout")
    for name in ("pages.bin", "hierarchy.bin", "route.json"):
        require(digest(root/name) == doc["files"][name], "Sector bytes changed")
    data = (root/"hierarchy.bin").read_bytes()
    header = HEADER.unpack_from(data)
    require(header[:-1] == (b"RVXGRID2", 2, 5120, 4, 88, 64, 1) and
            header[-1].hex() == doc["sourceDigest"] and hashlib.sha256(data[:-32]).digest() == data[-32:],
            "Bad index identity")
    records = np.frombuffer(data, DTYPE, 5120*4, HEADER.size).reshape(-1, 4)
    layouts = [local_geometry(step) for step in LEVELS]
    templates = b"".join(used.astype("<u2").tobytes()+ib for used, ib in layouts)
    require(data[HEADER.size+records.nbytes:-32] == templates, "Grid template mismatch")
    source = hashlib.sha256()
    cursor = 0
    with (root/"pages.bin").open("rb") as stream:
        for tile in range(20):
            attributes = fixture._tile_attributes(512, sector*20+tile)
            for array in attributes:
                source.update(memoryview(array).cast("B"))
            points = split(attributes[3].reshape(-1, 3), attributes[0], 512)
            points += np.array([tile%5*36, 0, tile//5*36], dtype="<f4")
            region = records[tile*256:(tile+1)*256]
            heights = points[:, :, 1].reshape(-1, 33, 33)
            errors = np.maximum.accumulate(np.stack([vertical_error(heights, step)
                                                     for step in LEVELS], axis=1), axis=1)
            require(np.array_equal(errors, region["error"]) and
                    np.all(points.min(axis=1)[:, None] == region["lo"]) and
                    np.all(points.max(axis=1)[:, None] == region["hi"]), "Wrong geometry error or bounds")
            for group, patch in zip(region, points, strict=True):
                for level, (used, ib) in enumerate(layouts):
                    r = group[level]
                    require(r["offset"] == cursor and r["level"] == level and r["vertices"] == len(used)
                            and 2*r["indices"] == len(ib), "Invalid compressed record")
                    stream.seek(cursor)
                    heights16 = np.frombuffer(stream.read(len(used)*2), "<u2")
                    require(np.array_equal(heights16.astype(float)/8192.+r["lo"][1], patch[used, 1]),
                            "Non-lossless height")
                    payload = patch[used].tobytes()+ib
                    require(r["bytes"] == len(payload) and hashlib.sha256(payload).digest() == bytes(r["sha"]),
                            "Decoded geometry differs from the source")
                    cursor += (len(used)*2+63)//64*64
        require(cursor == (root/"pages.bin").stat().st_size, "Trailing page bytes")
    require(source.hexdigest() == doc["sourceDigest"], "Source attribute digest mismatch")
    return records


def run(library, output, v1_reference):
    require(HOME.resolve() == HOME and all(re.fullmatch(r"[a-z][a-z0-9-]{0,45}", n)
                                           for n in (library, output, v1_reference)), "Invalid local tags")
    root, target = HOME/library, HOME/output
    manifest = json.loads((root/"manifest.json").read_bytes())
    sectors = manifest["sectors"]
    require(manifest["schema"] == "RVX.GridLibrary.v2" and len(sectors) == 100 and
            manifest["uniqueSourceTriangles"] == 1048576000, "Not the full library")
    ids = set()
    for i, entry in enumerate(sectors):
        require(entry["name"] == f"sector-{i:03d}", "Sector order")
        path = root/entry["name"]/"manifest.json"
        require(digest(path) == entry["manifestSha256"], "Sector inventory drift")
        ids.add(json.loads(path.read_bytes())["sourceDigest"])
    require(len(ids) == 100, "Repeated sector source")
    target.mkdir()
    runs = {}
    for sector in (0, 49, 99):
        name = sectors[sector]["name"]
        archive = root/name
        table = validate(archive, sector)
        replay = None
        if sector == 0:
            replay = HOME/v1_reference
            raw = directory(replay)
            for key in DTYPE.names:
                if key != "offset":
                    require(np.array_equal(table[key], raw[key]), "V1/V2 decoded data drift "+key)
        route = json.loads((archive/"route.json").read_bytes())
        run_verified(archive, target/name, table, route, False, "announced", replay)
        runs[name] = digest(target/name/"result.json")
    save(target/"result.json", dict(schema="RVX.GridLibrary.Subset.v2", runs=runs,
         library=digest(root/"manifest.json"), runner=digest(Path(__file__)), cpuSourceTriangles=1048576000,
         perRunSourceTriangles=10485760, concurrentSectors=1))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("library")
    parser.add_argument("output")
    parser.add_argument("--v1-reference", default="hierarchy", help="Raw V1 archive of the first dense sector")
    run(**vars(parser.parse_args()))
