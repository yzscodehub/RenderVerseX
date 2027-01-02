"""Read every V2 page and compare with regenerated geometry, independently of the native sector selection."""
import argparse
from concurrent.futures import ProcessPoolExecutor
import json
from pathlib import Path
import re

from cooked import require
from library_gpu import validate
from stage import HOME, digest, save


def audit_sector(job):
    library, sector, entry = job
    name = f"sector-{sector:03d}"
    require(name == entry["name"], "Sector order changed")
    root = library/name
    require(root.resolve() == root and digest(root/"manifest.json") == entry["manifestSha256"],
            "Wrong sector identity")
    doc = json.loads((root/"manifest.json").read_bytes())
    require(doc["sector"] == sector and len(doc["sourceMeshes"]) == 20, "Wrong sector attributes")
    require(all(doc["sizes"][path] == entry[key] == (root/path).stat().st_size
                for path, key in (("pages.bin", "pageBytes"), ("hierarchy.bin", "indexBytes"),
                                  ("route.json", "routeBytes"))), "Inconsistent sector sizes")
    groups = validate(root, sector)
    require(int(groups["indices"][:, 0].sum()) == 3*entry["sourceTriangles"], "Source total changed")
    tiles = doc["sourceMeshes"]
    require([tile["id"] for tile in tiles] == list(range(20*sector, 20*sector+20)), "Noncanonical tile IDs")
    return dict(sector=sector, payload=int(groups["bytes"].sum()), pages=groups.size,
                positions=[tile["positionSha256"] for tile in tiles], source=doc["sourceDigest"])


def audit(tag, output):
    require(HOME.resolve() == HOME and re.fullmatch(r"[a-z][a-z0-9-]{0,45}", tag), "Bad tag")
    root = HOME/tag
    manifest = root/"manifest.json"
    binding = digest(manifest)
    doc = json.loads(manifest.read_bytes())
    require(doc["schema"] == "RVX.GridLibrary.v2" and doc["sectorCount"] == len(doc["sectors"]) == 100,
            "Full V2 library required")
    require(doc["uniqueSourceTriangles"] == sum(e["sourceTriangles"] for e in doc["sectors"]) == 1048576000,
            "Wrong unique triangle count")
    for key in ("pageBytes", "indexBytes", "routeBytes", "sourceAttributeBytes"):
        require(doc[key] == sum(e[key] for e in doc["sectors"]), "Inconsistent byte totals")
    tools = {name:digest(Path(__file__).with_name(name)) for name in
             ("grid.py", "pack.py", "stage.py", "fixture.py", "library.py", "library_gpu.py", "audit_library.py")}
    require(all(tools[k] == v for k, v in doc["tools"].items()), "Source generator drift")
    rows = []
    with ProcessPoolExecutor(max_workers=4) as pool:
        jobs = ((root, i, entry) for i, entry in enumerate(doc["sectors"]))
        for result in pool.map(audit_sector, jobs):
            rows.append(result)
            if len(rows) % 10 == 0:
                print("Validated", len(rows), "of 100", flush=True)
    positions = {key for r in rows for key in r["positions"]}
    require(len(positions) == doc["sourceMeshes"] == 2000 and len({r["source"] for r in rows}) == 100,
            "Repeated source geometry")
    pages = sum(r["pages"] for r in rows)
    require(pages == 2048000 and digest(manifest) == binding and
            all(digest(Path(__file__).with_name(k)) == v for k,v in tools.items()), "Input drift")
    save(output, dict(schema="RVX.GridLibrary.Audit.v2", library=binding, tools=tools,
         distinctMeshes=len(positions), decodedPayloadBytes=sum(r["payload"] for r in rows),
         pages=pages, sectors=len(rows), uniqueSourceTriangles=doc["uniqueSourceTriangles"]))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("output", type=Path)
    audit(**vars(parser.parse_args()))
