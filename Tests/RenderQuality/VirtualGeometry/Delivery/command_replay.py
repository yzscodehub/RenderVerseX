"""Rebuild one presented VG command stream from V2 pages and reported leaf bits."""
import hashlib
from pathlib import Path
import re
import struct
import sys

import numpy as np

# Allow the same reader to run beside the existing V3/mesh parsers or in a
# staging tree beneath this repository before the two new files are installed.
for _root in Path(__file__).resolve().parents:
    _delivery = _root / "Tests/RenderQuality/VirtualGeometry/Delivery"
    if (_delivery / "scene_page_inputs.py").is_file():
        sys.path.insert(0, str(_delivery))
        break
import scene_page_inputs as source


IDS = ("frameSequence", "requestId", "objectId", "meshAssetId", "materialAssetId",
       "meshContentRevision", "streamGeneration")
COUNTS = ("meshIndex", "materialId", "firstPage", "pageCount", "leafCount", "sourceTriangles", "vertexCount",
          "submittedCommands", "visibleLeaves", "nonEmptyCommands", "visibleTriangles")
HASHES = ("modelDigest", "meshDigest", "directoryDigest", "visibilityDigest", "commandDigest", "indexDigest")
HEADER = struct.Struct("<8s8I2Q32s32s8s")
PAGE = struct.Struct("<8IQ2I32s")
BLOCK = 256
PAGE_FACES = 4096


def require(ok, reason):
    if not ok:
        raise ValueError(reason)


def digest(data):
    return hashlib.sha256(data).hexdigest()


def validate(e, mesh_index, require_visible):
    require(type(e) is dict and set(e) == {*IDS, *COUNTS, *HASHES, "visibleLeafWords"}, "Wrong evidence fields")
    require(type(mesh_index) is int and 0 <= mesh_index < 0xffffffff and type(require_visible) is bool,
            "Invalid replay parameters")
    for key in IDS:
        require(type(e[key]) is int and 0 < e[key] < 1 << 64, "Invalid identity "+key)
    for key in COUNTS:
        require(type(e[key]) is int and 0 <= e[key] < 1 << 32, "Invalid uint32 "+key)
    for key in HASHES:
        require(type(e[key]) is str and re.fullmatch("[0-9a-f]{64}", e[key]) and e[key] != "0"*64,
                "Invalid digest "+key)
    require(e["meshIndex"] == mesh_index and e["materialId"] < 0xffffffff, "Wrong mesh or material")
    n = e["leafCount"]
    words = e["visibleLeafWords"]
    require(n > 0 and type(words) is list and len(words) == (n+31)//32 and
            all(type(w) is int and 0 <= w < 1 << 32 for w in words), "Invalid visibility word array")
    require(n % 32 == 0 or not words[-1] >> (n % 32), "Nonzero visibility padding")
    require(e["visibleLeaves"] == sum(w.bit_count() for w in words), "Incorrect visible leaf count")


def read(path, limit, expected=None):
    path = Path(path).absolute()
    require(path.resolve(strict=True) == path and path.is_file(), "Redirected or missing input")
    size = path.stat().st_size
    require(0 < size <= limit, "Invalid file size")
    with path.open("rb") as stream:
        raw = stream.read(size)
        require(len(raw) == size and not stream.read(1), "Input length changed")
    if expected is not None:
        require(digest(raw) == expected, "Wrong input bytes for "+path.name)
    return raw


def check_static_uv(attrs):
    # Match the upload builder's alias precedence and both V6 UV ranges.
    # The older inventory's conservative wind flag also counts zero weights.
    for names in (("uv0", "uv", "texcoord0", "TEXCOORD_0", "texcoord"), ("uv1", "texcoord1", "TEXCOORD_1")):
        streams = [attrs[key] for key in names if key in attrs]
        require(all(uv.shape[1] == 2 for uv in streams), "Invalid UV layout")
        if streams:
            uv = streams[0]
            require(not np.any((uv[:, 0] == -32768.) & (uv[:, 1] > 0.)), "Wind-deformed mesh")


def assets(e, model, mesh):
    model, mesh = Path(model).absolute(), Path(mesh).absolute()
    data = source.model_fields(read(model, 512 << 20, e["modelDigest"]))
    encoded = data["meshArtifact"]
    require(re.fullmatch("(?:[0-9a-fA-F]{2})+", encoded), "Invalid model mesh path encoding")
    name = bytes.fromhex(encoded).decode("utf8")
    require(source.child(model.parent, name) == mesh and mesh.suffix == ".rva", "Wrong model mesh dependency")
    meshes = source.mesh_inventory(read(mesh, 512 << 20, e["meshDigest"]))
    index = e["meshIndex"]
    require(index < len(meshes), "Missing source mesh")
    selected = meshes[index]
    check_static_uv(selected.attributes)
    require(selected.indexStride == 4 and selected.material == e["materialId"] and
            len(selected.positions) == e["vertexCount"] and len(selected.triangles) == e["sourceTriangles"],
            "Expected the selected static UInt32 LOD0 mesh and its exact section")
    # The V3 mapping is separate from the section material stored in meshes.rva.
    # Check a real active instance without guessing process-local asset IDs.
    active = []
    found = False
    materials = int(data["materialArtifactCount"])
    for i, parent in enumerate(source.node_hierarchy(data)):
        prefix = f"node.{i}."
        enabled = data[prefix+"active"]
        count = int(data[prefix+"meshIndexCount"])
        require(enabled in ("0", "1") and int(data[prefix+"meshIndex"]) ==
                (int(data[prefix+"meshIndex.0"]) if count else -1), "Malformed model node")
        active.append(enabled == "1" and (parent < 0 or active[parent]))
        seen = set()
        for j in range(count):
            number = int(data[prefix+f"meshIndex.{j}"])
            material = int(data[prefix+f"material.{j}"])
            require(number not in seen and 0 <= number < len(meshes) and 0 <= material < materials,
                    "Invalid model primitive binding")
            seen.add(number)
            found |= active[i] and number == index and material == selected.material
    require(found, "Selected primitive has no active matching model binding")
    return meshes


def scatter(raw, meshes, e):
    """Validate a complete canonical cook and scatter local leaf IDs back to LOD0 face order."""
    require(len(raw) >= HEADER.size, "Short page header")
    header = HEADER.unpack_from(raw)
    limit = header[4]
    require(limit in (64, 128), "Unsupported cluster size")
    sizes = [len(m.triangles) for m in meshes]
    pages = sum((n+PAGE_FACES-1)//PAGE_FACES for n in sizes)
    leaves = sum((n+limit-1)//limit for n in sizes)
    total = sum(sizes)
    start = HEADER.size+PAGE.size*pages
    directory = start+44*leaves
    length = directory+16*total
    require(directory <= 64 << 20 and length == len(raw) <= 1 << 30 and
            header == (b"RVXVGPG2", 2, 128, 65536, limit, pages, leaves, total, len(meshes), directory, length,
                       bytes.fromhex(e["meshDigest"]), bytes.fromhex(e["directoryDigest"]), bytes(8)),
            "Invalid V2 source, counts or lengths")
    require(digest(raw[:88]+bytes(32)+raw[120:directory]) == e["directoryDigest"], "Wrong V2 directory digest")
    clusters = np.frombuffer(raw, "<u4", leaves*11, start).reshape(-1, 11)
    view = memoryview(raw)
    mapping = np.full(e["sourceTriangles"], 0xffffffff, "<u4")
    page = leaf = offset = 0
    for i, mesh in enumerate(meshes):
        count = sizes[i]
        selected = i == e["meshIndex"]
        if selected:
            require(e["firstPage"] == page and e["pageCount"] == (count+PAGE_FACES-1)//PAGE_FACES and
                    e["leafCount"] == (count+limit-1)//limit, "Wrong selected page or leaf range")
        order = source.morton_order(mesh)
        first_leaf = leaf
        for begin in range(0, count, PAGE_FACES):
            n = min(PAGE_FACES, count-begin)
            groups = (n+limit-1)//limit
            address = directory + offset*16
            entry = PAGE.unpack_from(raw, HEADER.size+page*PAGE.size)
            require(entry[:-1] == (i, 0, mesh.material, leaf, groups, len(mesh.positions), 0, count, address, n*16, n),
                    f"Invalid V2 page descriptor {page}")
            payload = view[address:address+n*16]
            require(hashlib.sha256(payload).digest() == entry[-1], f"Invalid page {page} digest")
            records = np.frombuffer(payload, "<u4").reshape(n, 4)
            ordinals = records[:, 0]
            # The independently sorted source permutation rejects duplicates,
            # omissions, cross-page substitutions and reordered equal centroids.
            require(np.array_equal(ordinals, order[begin:begin+n]) and
                    np.array_equal(records[:, 1:], mesh.triangles[ordinals]), "Wrong source ordinal or corners")
            group = clusters[leaf:leaf+groups]
            starts = np.arange(0, n, limit)
            require(np.all(group[:, :3] == [i, 0, mesh.material]) and np.array_equal(group[:, 3], offset+starts)
                    and np.array_equal(group[:, 4], np.minimum(limit, n-starts)), "Invalid leaf coverage")
            points = mesh.positions[records[:, 1:].ravel()]
            bounds = group[:, 5:].view("<f4")
            require(np.array_equal(np.minimum.reduceat(points, starts*3, axis=0), bounds[:, :3]) and
                    np.array_equal(np.maximum.reduceat(points, starts*3, axis=0), bounds[:, 3:]), "Wrong leaf bounds")
            if selected:
                mapping[ordinals] = (leaf-first_leaf) + np.arange(n, dtype=np.uint32)//limit
            page += 1
            leaf += groups
            offset += n
    require((page, leaf, offset) == (pages, leaves, total) and np.all(mapping < e["leafCount"]),
            "Incomplete page or source-face coverage")
    return mapping, limit


def commands(e, triangles, mapping, require_visible):
    # Expand mesh-local little-endian visibility to the shader's raw uint32 stream.
    words = np.asarray(e["visibleLeafWords"], dtype="<u4")
    flags = np.unpackbits(words.view(np.uint8), bitorder="little", count=e["leafCount"]).astype("<u4")
    require(digest(flags.tobytes()) == e["visibilityDigest"], "Visibility digest mismatch")
    visible = flags[mapping].astype(bool)
    triangles_kept = int(np.count_nonzero(visible))
    blocks = (len(visible)+BLOCK-1)//BLOCK
    require(blocks == e["submittedCommands"] and triangles_kept == e["visibleTriangles"], "Wrong draw totals")
    require(not require_visible or triangles_kept > 0, "No visible triangles")
    command_hash, index_hash = hashlib.sha256(), hashlib.sha256()
    nonempty = 0
    for first in range(0, len(visible), BLOCK):
        mask = visible[first:first+BLOCK]
        count = int(np.count_nonzero(mask))
        # Valid empty commands keep instanceCount=1 and the original firstIndex.
        command_hash.update(struct.pack("<IIIiI", count*3, 1, first*3, 0, 0))
        if count:
            nonempty += 1
            index_hash.update(triangles[first:first+BLOCK][mask].astype("<u4", copy=False).tobytes())
    require(nonempty == e["nonEmptyCommands"] and command_hash.hexdigest() == e["commandDigest"],
            "Indexed command count or bytes differ")
    require(index_hash.hexdigest() == e["indexDigest"], "Wrong compacted index order or prefix length")
    return triangles_kept


def replay(evidence: dict, pages: Path, model: Path, mesh: Path, *, mesh_index: int,
           require_visible: bool = True) -> dict:
    """Validate submitted geometry conditional on the reported visibility, not culling or presentation.

    Bind runtime IDs and trusted asset digests to a separate frame/cook receipt
    before using this result for qualification. No frame or GPU access occurs here.
    """
    try:
        validate(evidence, mesh_index, require_visible)
        meshes = assets(evidence, model, mesh)
        raw = read(pages, 1 << 30)
        mapping, limit = scatter(raw, meshes, evidence)
        kept = commands(evidence, meshes[mesh_index].triangles, mapping, require_visible)
        return dict(evidence, visibleLeafWords=evidence["visibleLeafWords"].copy(), passed=True,
                    hasVisibleWork=kept > 0, validIndexBytes=kept*12,
                    pagesSha256=digest(raw), clusterSize=limit)
    except (OSError, TypeError, OverflowError, KeyError, IndexError, struct.error, RuntimeError) as exc:
        raise ValueError(f"Invalid virtual geometry replay input: {exc}") from exc
