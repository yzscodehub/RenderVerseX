"""Validate streamed heightfield cuts against full geometry at identical 2K viewpoints."""
import argparse
import json
import os
from pathlib import Path
import re
import struct
import subprocess

import numpy as np

from cooked import require
from hierarchy import audit_pages, directory, select
from pack import HEADER
from resident import EXE, projection
from stage import HOME, digest, save

TICKS = (1, 100, 180, 240, 315, 331)
QUALITY = (0.5, 1., 2.)


def write_cut(path, root, rows, matrix):
    with (root/"hierarchy.bin").open("rb") as stream:
        source = HEADER.unpack(stream.read(HEADER.size))[-1]
    with path.open("xb") as stream:
        stream.write(b"RVXCUT01"+source+bytes.fromhex(digest(root/"hierarchy.bin")))
        stream.write(matrix.astype("<f4").tobytes())
        stream.write(struct.pack("<I", len(rows)))
        stream.write(rows.astype(np.uint8).tobytes())


def raster(root, path, table, levels, matrix, backend="vulkan"):
    require(backend in ("dx12", "vulkan"), "Unknown reference backend")
    path.mkdir()
    write_cut(path/"cut.bin", root, levels, matrix)
    args = [EXE, backend, "--grid", root, path/"cut.bin", path/"output"]
    env = {k:v for k,v in os.environ.items() if not k.upper().startswith(("RVX_", "GTEST_"))}
    with (path/"gpu.log").open("xb") as log:
        subprocess.run(args, stdout=log, stderr=subprocess.STDOUT, cwd=path, env=env, check=True, timeout=240)
    log = (path/"gpu.log").read_text(encoding="utf-8", errors="replace")
    device, = re.findall(r"Selected GPU: ([^\r\n]+)", log)
    require(not re.search(r"\[(?:error|critical)\]", log, re.I), "Native validation error")
    native, = re.findall(r"^RVX_VG_RESULT (.+)$", log, re.MULTILINE)
    work, = re.findall(r"^RVX_GRID_READ (.+)$", log, re.MULTILINE)
    read, decoded, vertices, triangles = map(int, work.split())
    groups = np.flatnonzero(levels >= 0)
    chosen = table[groups, levels[groups]]
    with (root/"hierarchy.bin").open("rb") as stream:
        version = HEADER.unpack(stream.read(HEADER.size))[1]
    expected_read = chosen["bytes"].sum() if version == 1 else 2*chosen["vertices"].sum()
    require(version in (1, 2) and read == expected_read and decoded == chosen["bytes"].sum() and
            vertices == chosen["vertices"].sum() and
            triangles*3 == chosen["indices"].sum(), "Native geometry totals differ")
    count, visible, indices, coverage, commands, depth, color = native.split()
    require(int(count) == ((chosen["indices"]+383)//384).sum() and
            0 < int(visible) <= int(count) and 0 < int(indices) <= triangles, "Invalid GPU culling totals")
    image = path/"output/depth.bin"
    require(digest(image) == depth, "Archive depth mismatch")
    z = np.fromfile(image, dtype="<f4").reshape(1440, 2560)
    require(int(coverage) == (z < 1).sum(), "Coverage count mismatch")
    return z, dict(device=device, read=read, decodedPayloadBytes=decoded, vertices=vertices,
                   triangles=triangles, retainedTriangles=int(indices),
                   coverage=int(coverage), depth=depth, color=color, commands=commands, leaves=int(count),
                   visibleLeaves=int(visible), log=digest(path/"gpu.log"), selection=digest(path/"cut.bin"))


def differences(a, b):
    foreground = a < 1
    candidate = b < 1
    both = foreground & candidate
    def linear(raw):
        return 500./(5000.-raw[both].astype(np.float64)*4999.9)
    dz = np.abs(linear(a)-linear(b))
    require(dz.size > 100, "Missing common coverage")
    return dict(lost=int((foreground & ~candidate).sum()), gained=int((~foreground & candidate).sum()),
                common=int(dz.size), depthP99=float(np.percentile(dz, 99)), depthMax=float(dz.max()))


def main(tag, output):
    require(HOME.resolve() == HOME and all(re.fullmatch(r"[a-z][a-z0-9-]{0,45}", s)
                                           for s in (tag, output)), "Expected isolated build tags")
    root, result = HOME/tag, HOME/output
    result.mkdir()
    pages = directory(root)
    audit_pages(root, pages)
    route = json.loads((root/"route.json").read_bytes())
    pins = {str(p):digest(p) for p in (EXE, root/"manifest.json", root/"hierarchy.bin", root/"pages.bin",
            root/"route.json", *EXE.parent.glob("*.dll"), Path(__file__).resolve(),
            Path(__file__).resolve().with_name("hierarchy.py"))}
    states = dict.fromkeys(QUALITY)
    captures = []
    for pose in route["poses"]:
        for limit in QUALITY:
            states[limit], _, _ = select(pages, route, pose, limit, states[limit])
        tick = pose["tick"]
        if tick not in TICKS:
            continue
        matrix = projection(pose, route)
        full = np.where(states[1.] < 0, -1, 0)
        reference, baseline = raster(root, result/f"{tick}-full", pages, full, matrix)
        row = dict(tick=tick, full=baseline, cuts=[])
        for limit in QUALITY:
            depth, evidence = raster(root, result/f"{tick}-{limit}", pages, states[limit], matrix)
            require(evidence["device"] == baseline["device"], "Mismatched adapter")
            row["cuts"].append(dict(limit=limit, **evidence, **differences(reference, depth)))
        captures.append(row)
        print(tick, "full", baseline["triangles"], "cuts",
              [(r["triangles"], r["lost"], r["gained"]) for r in row["cuts"]], flush=True)
    require(all(digest(Path(p)) == h for p, h in pins.items()), "Archive or program drift")
    require([r["tick"] for r in captures] == list(TICKS), "Missing views")
    save(result/"result.json", dict(schema="RVX.GridRaster.v1", pins=pins, captures=captures))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("output")
    main(**vars(parser.parse_args()))
