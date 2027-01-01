"""Build explicit V1 leaves and two V2 archives from twelve pinned Release model products."""
import argparse
from collections import Counter
from dataclasses import dataclass
import hashlib
from io import BytesIO
import json
import math
from pathlib import Path, PurePosixPath
import re
import struct
import subprocess
import sys

import numpy as np

ROOT = Path(__file__).resolve().parents[4]
QUALITY = ROOT / "Tests/RenderQuality"
sys.path[:0] = [str(QUALITY / "Delivery"), str(QUALITY / "GorgeGeometry")]
from geometry_projection import _node_transforms
import matrix
from matrix import checked_bytes, checksum, digest, expect, parse, require
import scene_transport as scene
import transport_cost


HOME = ROOT / "build/RVXBatch01"
COOKER = scene.BUILD / "Source/Programs/RVXCook/Release/RVXCook.exe"
HEADER = struct.Struct("<8s8I2Q32s32s8s")
PAGE = struct.Struct("<8IQ2I32s")
LIMIT = 128
CAPACITY = 4096
EXPECTED = {"authored-living-room": 1, "rainfall-gorge": 1, "roadside-station": 9, "bistro-showcase": 1}
ERRORS = (OSError, ValueError, KeyError, TypeError, IndexError, OverflowError, struct.error, RuntimeError)


@dataclass(frozen=True)
class Mesh:
    name: str
    triangles: np.ndarray
    attributes: dict
    material: int
    indexStride: int
    wind: bool

    @property
    def positions(self):
        return self.attributes["position"]


def fields(rows):
    result = {}
    for line in rows:
        key, sep, value = line.partition("=")
        require(key and sep and key not in result, f"Invalid or duplicate field {key[:90]}")
        result[key] = value
    return result


def morton_order(mesh):
    # Interleave independent 10-bit bins explicitly. Stable sort breaks ties by source ordinal.
    corners = mesh.positions[mesh.triangles].astype(np.float64)
    lo, hi = corners.min(axis=(0, 1)), corners.max(axis=(0, 1))
    scale = np.divide(1023., hi-lo, out=np.zeros(3), where=hi > lo)
    centroid = (corners[:, 0] + corners[:, 1] + corners[:, 2])/3.
    bins = np.clip((centroid-lo)*scale, 0., 1023.).astype(np.uint32)
    code = np.zeros(len(corners), dtype=np.uint32)
    for bit in range(10):
        for axis in range(3):
            code |= ((bins[:, axis] >> bit) & 1) << (bit*3 + axis)
    return np.argsort(code, kind="stable")


def verify_geometry(v1, v2, meshes, mesh_sha):
    """Derive every offset from source lengths before reading any untrusted page descriptor."""
    sizes = [len(m.triangles) for m in meshes]
    require(sizes and min(sizes) > 0, "Empty source")
    pages = sum((n+CAPACITY-1)//CAPACITY for n in sizes)
    leaves = sum((n+LIMIT-1)//LIMIT for n in sizes)
    total = sum(sizes)
    start = HEADER.size + PAGE.size*pages
    directory = start+44*leaves
    archive = directory+16*total
    require(directory <= 64*1024**2 and archive <= 1024**3 and len(v2) == archive and
            len(v1) == 96+44*leaves+4*total, "Wrong companion lengths")
    source = bytes.fromhex(mesh_sha)
    require(struct.unpack_from("<8s6I32s", v1) == (b"RVXVGEO\0", 1, 0, LIMIT, leaves, total, 0, source) and
            hashlib.sha256(memoryview(v1)[:-32]).digest() == v1[-32:], "Invalid V1 or source digest")
    header = HEADER.unpack_from(v2)
    require(header[:11] == (b"RVXVGPG2", 2, 128, 65536, LIMIT, pages, leaves, total, len(sizes), directory, archive)
            and header[11] == source and header[13] == bytes(8), "Invalid V2 header or source digest")
    directory_sha = digest(v2[:88]+bytes(32)+v2[120:directory])
    require(directory_sha == header[12].hex(), "Incorrect V2 directory digest")
    require(memoryview(v2)[start:directory] == memoryview(v1)[64:64+44*leaves], "V1 and V2 leaf tables differ")
    table = np.frombuffer(v1, "<u4", leaves*11, 64).reshape(-1, 11)
    order = np.frombuffer(v1, "<u4", total, 64+44*leaves)
    page = leaf = offset = 0
    for i, mesh in enumerate(meshes):
        count = sizes[i]
        ids = order[offset:offset+count]
        require(np.array_equal(np.sort(ids), np.arange(count)), f"Missing or duplicate triangle in mesh {i}")
        require(np.array_equal(ids, morton_order(mesh)), f"Changed Morton order in mesh {i}")
        for local in range(0, count, CAPACITY):
            n = min(CAPACITY, count-local)
            length = (n+LIMIT-1)//LIMIT
            address = directory+offset*16
            record = PAGE.unpack_from(v2, HEADER.size+page*PAGE.size)
            require(record[:-1] == (i, 0, mesh.material, leaf, length, len(mesh.positions), 0, count, address, n*16, n),
                    f"Invalid descriptor for page {page}")
            payload = memoryview(v2)[address:address+n*16]
            require(hashlib.sha256(payload).digest() == record[-1], f"Digest mismatch for page {page}")
            data = np.frombuffer(payload, "<u4").reshape(n, 4)
            indices = order[offset:offset+n]
            require(np.array_equal(data[:, 0], indices), f"Unbound source ordinals on page {page}")
            require(np.array_equal(data[:, 1:], mesh.triangles[indices]), f"Wrong source corners on page {page}")
            group = table[leaf:leaf+length]
            starts = np.arange(0, n, LIMIT)
            require(np.all(group[:, :3] == [i, 0, mesh.material]) and np.array_equal(group[:, 3], offset+starts)
                    and np.array_equal(group[:, 4], np.minimum(n-starts, LIMIT)), f"Wrong leaf ranges on page {page}")
            points = mesh.positions[data[:, 1:].ravel()]
            box = group[:, 5:].view("<f4")
            require(np.array_equal(np.minimum.reduceat(points, starts*3, axis=0), box[:, :3]) and
                    np.array_equal(np.maximum.reduceat(points, starts*3, axis=0), box[:, 3:]),
                    f"Incorrect AABB on page {page}")
            page += 1
            leaf += length
            offset += n
    require((page, leaf, offset) == (pages, leaves, total), "Incomplete cross-page coverage")
    return dict(directorySha256=directory_sha, uniqueMeshes=len(meshes), uniqueTriangles=total,
                pageCount=pages, leafCount=leaves, clusterSize=LIMIT, directoryBytes=directory,
                pagesBytes=archive, leavesBytes=len(v1), payloadBytes=16*total)


def relative(path):
    return path.relative_to(ROOT).as_posix()


def child(parent, name):
    require(isinstance(name, str) and re.fullmatch(r"[A-Za-z0-9_./ -]+", name) and
            all(part not in ("", ".", "..") for part in name.split("/")), "Invalid package path")
    path = parent / name
    require(path.resolve(strict=True) == path and path.is_file(), f"Redirected package file {path}")
    return path


def file_digest(path):
    require(path.resolve(strict=True) == path and path.is_file(), f"Missing or redirected input {path}")
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def check_manifest(raw, asset, records):
    lines = raw.decode("utf8").splitlines()
    require(lines[0] == "RVX_COOK_MANIFEST_V2" and lines[-1] == "RVX_COOK_MANIFEST_END", "Invalid cook envelope")
    data = fields(lines[1:-1])
    cook = asset["cook"]
    expect(data, schema="RVX_COOK_MANIFEST", version="2", toolName="RVXCook", toolVersion=cook["tool"]["version"],
           entryCount="1", successCount="1", failureCount="0")
    entry = {k[8:]: v for k, v in data.items() if k.startswith("entry.0.")}
    expect(entry, type="Model", success="1", output=cook["selector"]["outputPath"],
           source=cook["selector"]["sourcePath"], cookSettingsHash=cook["cookSettingsHash"],
           recipeHash=cook["recipeHash"], error="")
    # Recompute ResourceRuntime's cooked closure from the complete file list.
    text = ["RVX_COOKED_CONTENT_CLOSURE_V1"]
    text += [f"{key}={data[key]}" for key in ("toolName", "toolVersion", "entryCount")]
    text += [f"entry.0.{key}={entry[key]}" for key in
             ("source", "output", "type", "importer", "cookSettingsHash", "recipeHash", "artifactCount")]
    for table, purpose in (("artifact", {"runtime-root", "cooked-artifact"}), ("dependency", {"cooked-artifact"})):
        remaining = {name for name, v in records.items() if v["purpose"] in purpose}
        require(entry[table+"Count"] == str(len(remaining)), "Incomplete cook file list")
        for i in range(len(remaining)):
            token = f"{table}.{i}."
            name = cook["cookedRoot"] + "/" + entry[token+"path"]
            require(name in remaining, f"Repeated or missing {table} record")
            remaining.remove(name)
            expect(records[name], byteCount=int(entry[token+"byteCount"]), sha256=entry[token+"sha256"])
            if table == "artifact":
                text += [f"entry.0.artifact.{k}={entry[token+k]}" for k in ("path", "byteCount", "sha256")]
    size = sum(r["byteCount"] for r in records.values() if r["purpose"] in ("runtime-root", "cooked-artifact"))
    expect(cook["cookedContentIdentity"], algorithm="sha256", domain="cooked-artifact", scope="dependency-closure",
           digest=digest(("\n".join(text)+"\n").encode()), fileCount=int(entry["artifactCount"]), byteCount=size)


def package_files(package, asset):
    files = asset["files"]
    records = {r["path"]: r for r in files}
    require(len(records) == len(files) and list(records) == sorted(records), "Duplicate or unsorted package files")
    content = "".join(f"{f['sha256']} {f['byteCount']} {f['path']}\n" for f in files)
    expect(asset["assetContentId"], schemaVersion=1, algorithm="sha256", fileCount=len(files),
           byteCount=sum(f["byteCount"] for f in files), digest=digest(content.encode()))
    cook = asset["cook"]
    expect(cook, packageOnly=True, cookedRoot="cooked/"+asset["id"])
    expect(cook["selector"], type="Model")
    require(asset["path"] == cook["cookedRoot"]+"/"+cook["selector"]["outputPath"], "Wrong model selector")
    for key, identity, purpose in ((asset["path"], asset["contentIdentity"], "runtime-root"),
                                   (cook["manifestPath"], cook["manifestContentIdentity"], "cook-manifest")):
        expect(records[key], purpose=purpose, byteCount=identity["byteCount"], sha256=identity["digest"])
    for filename, item in records.items():
        actual = child(package, filename)
        require(actual.stat().st_size == item["byteCount"] and file_digest(actual) == item["sha256"],
                f"Changed catalog file {filename}")
    path = child(package, cook["manifestPath"])
    check_manifest(checked_bytes(path, records[cook["manifestPath"]]["sha256"]), asset, records)
    return records


def check_material_references(model):
    count = int(model["materialArtifactCount"])
    require(0 <= count <= 16384, "Invalid V3 material count")
    seen = set()
    for i in range(count):
        key = f"materialArtifact.{i}."
        encoded = model[key+"path"]
        require(re.fullmatch(r"(?:[a-fA-F0-9]{2})+", encoded), "Invalid material path encoding")
        name = bytes.fromhex(encoded).decode("utf8")
        require(not re.match(r"^[a-zA-Z]:", name) and "\\" not in name and "\0" not in name and
                all(part not in ("", ".", "..") for part in name.split("/")) and
                PurePosixPath(name).suffix == ".rvmat" and name not in seen,
                "V3 material paths must be canonical and unique")
        seen.add(name)
        require(checksum(model[key+"contentHash"], "material digest") != "0"*64, "Empty material identity")


def model_fields(raw):
    head, marker, payload = raw.partition(b"RVX_MODEL_PAYLOAD_BEGIN\n")
    end = b"RVX_MODEL_PAYLOAD_END\n"
    lines = head.decode("ascii").splitlines()
    require(marker and lines and lines[0] == "RVX_MODEL_ARTIFACT_V3" and payload.endswith(end),
            "Unexpected model envelope")
    payload = payload[:-len(end)]
    fnv = 0xcbf29ce484222325
    for byte in payload:
        fnv = ((fnv ^ byte) * 0x100000001b3) & 0xffffffffffffffff
    expect(fields(lines[1:]), schemaVersion="3", writerAbi="RVX_MODEL_ARTIFACT_WRITER_ABI_V3",
           flags="0", payloadSize=str(len(payload)), contentHash=f"{fnv:016x}")
    model = fields(payload.decode("ascii").splitlines())
    expect(model, animationPresent="0")
    check_material_references(model)
    parents = node_hierarchy(model)
    require(all(int(model[f"node.{i}.skinIndex"]) == -1 for i in range(len(parents))),
            "Skin node without an animation dependency")
    return model


def mesh_inventory(raw):
    """The twelve current sources have one zero-base section per primitive."""
    require(0 < len(raw) <= 512*1024**2, "Unexpected mesh input size")
    stream = BytesIO(raw)

    def line():
        data = stream.readline(8192)
        require(data.endswith(b"\n"), "Missing mesh marker")
        return data[:-1].decode("utf8")

    def read_fields(end):
        return fields(iter(lambda: line(), end))

    def array(dtype, count, byte_count):
        require(count > 0 and count*np.dtype(dtype).itemsize == int(byte_count), "Mesh byte count mismatch")
        result = np.frombuffer(raw, dtype, count, stream.tell())
        stream.seek(int(byte_count), 1)
        require(line() == "", "Missing mesh data terminator")
        return result

    require(line() == "RVX_MESH_PREBAKE_V1", "Wrong cooked mesh version")
    header = read_fields("RVX_MESH_0_BEGIN")
    count = int(header["meshCount"])
    require(count > 0 and header["writtenLODCount"] == "1", "Expected one LOD")
    meshes = []
    for i in range(count):
        mark = f"RVX_MESH_{i}"
        if i:
            require(line() == mark+"_BEGIN", "Missing mesh record")
        meta = read_fields(mark+"_INDEX_DATA_BEGIN")
        prefix = f"mesh.{i}."
        require(all(key.startswith(prefix) for key in meta), "Mixed mesh metadata")
        m = {key[len(prefix):]: value for key, value in meta.items()}
        expect(m, primitive="Triangles", writtenLODCount="1", subMeshCount="1",
               **{"subMesh.0.indexOffset": "0", "subMesh.0.baseVertex": "0", "subMesh.0.indexCount": m["indexCount"]})
        size = int(m["vertexCount"])
        stride = {"UInt16": 2, "UInt32": 4}[m["indexType"]]
        indices = array(f"<u{stride}", int(m["indexCount"]), m["indexDataSize"])
        require(line() == mark+"_INDEX_DATA_END" and len(indices) % 3 == 0 and indices.max() < size,
                f"Invalid triangle stream for mesh {i}")
        attrs, wind = {}, False
        for j in range(int(m["attributeCount"])):
            key = f"attribute.{j}."
            tag = f"{mark}_ATTRIBUTE_{j}_DATA"
            name = m[key+"name"]
            components = int(m[key+"components"])
            require(m[key+"type"] == "Float" and m[key+"normalized"] == "0" and 1 <= components <= 4 and
                    name not in attrs and line() == tag+"_BEGIN name="+name, f"Invalid attribute {i}/{name}")
            values = array("<f4", size*components, m[key+"byteSize"]).reshape(size, components)
            require(line() == tag+"_END" and np.isfinite(values).all(), f"Malformed {i}/{name}")
            if name in ("uv", "uv0", "uv1"):
                require(components == 2, "Unknown UV layout")
                wind |= bool(np.any(values[:, 0] == -32768.))
            attrs[name] = values
        require(line() == mark+"_END" and attrs["position"].shape == (size, 3) and
                not {"bone_indices", "bone_weights"}.intersection(attrs), "Unsupported geometry")
        meshes.append(Mesh(m["name"], indices.astype("<u4", copy=False).reshape(-1, 3),
                           attrs, int(m["subMesh.0.materialId"]), stride, wind))
    require(line() == "RVX_MESH_PREBAKE_END" and not stream.read(1), "Trailing mesh data")
    return meshes


# RenderMaterial.h, RVX_MATERIAL_PARAMETER_LAYOUT_SCHEMA_V2. This is the
# logical field-layout hash, not the packed parameter byte count.
LAYOUT_V2 = 0xc2bcc477c4ed67b3
FAMILIES = ("standard-lit-v2", "toon-lit-v2", "unlit-v2", "thin-transmission-v2")
PARAMETERS = struct.Struct("<19fIBfBB14f")


def binding_semantics(slot):
    if slot in (0, 5, 9):       # color, sRGB, white
        return 0, 1, 0
    if slot == 4:               # emissive, sRGB, black
        return 0, 1, 2
    if slot in (1, 12):         # linear tangent normals
        return 1, 0, 1
    return 2, 0, 0              # linear data, white


def validate_parameters(values, shading, blend, cull, phase, flags):
    base = values[:19]
    texture_flags, alpha, cutoff, workflow, sided = values[19:24]
    toon = values[24:31]
    transmission, ior, thickness, r, g, b, distance = values[31:]
    # Same bounds as ValidateMaterialSourceData. HDR base and emissive RGB,
    # and specular colors above one, remain legal.
    require(all(math.isfinite(v) for v in values) and all(0 <= base[i] <= 1 for i in (4, 5, 7, 12, 16, 17))
            and 0 <= base[6] <= 8 and 0 <= base[18] <= 8 and 0 <= base[11] <= 65504
            and min(base[13:16]) >= 0 and 0 <= cutoff <= 1 and 1 <= toon[0] <= 64 and 0 <= toon[1] <= 1
            and 0 <= toon[2] <= 64 and 0 <= toon[3] <= 64 and 0 <= transmission <= 1 and ior >= 1
            and thickness >= 0 and distance >= 0 and all(0 <= x <= 1 for x in (r, g, b)),
            "Invalid material parameters")
    require(alpha == min(blend, 2) and workflow <= 2 and (shading == 2) == (workflow == 2) and
            sided == cull and (blend < 2) == (phase == 0) and (shading != 3 or blend >= 2),
            "Incompatible material descriptor and parameters")
    require(texture_flags == flags, "Binding slots disagree with material texture flags")
    specular = base[12:16] != (1., 1., 1., 1.) or bool(flags & 0x300)
    coat = base[16:19] != (0., 0., 1.) or bool(flags & 0x1c00)
    through = transmission != 0 or bool(flags & 0x40)
    volume = (thickness, r, g, b, distance) != (0., 1., 1., 1., 0.) or bool(flags & 0x80)
    extensions = (specular, coat, through, volume, ior != 1.5)
    require((not any(extensions) or shading in (0, 3)) and (not flags & 0x20 or shading == 1)
            and through == (shading == 3) and (not volume or through) and (not coat or base[16] > 0),
            "Invalid or inactive material extension")
    return flags | sum(1 << (32+i) for i, enabled in enumerate(extensions) if enabled)


def material_fields(raw):
    """Read the complete CookedMaterialArtifact V2 payload, independent of GI eligibility."""
    magic = b"RVX_MATERIAL_ARTIFACT_V2"
    require(68 <= len(raw) <= 2*1024**3 and raw.startswith(magic), "Invalid material magic or size")
    payload = raw[68:]
    require(struct.unpack_from("<IQ", raw, len(magic)) == (2, len(payload)) and
            hashlib.sha256(payload).digest() == raw[36:68], "Damaged material envelope")
    stream = BytesIO(payload)

    def read(size):
        value = stream.read(size)
        require(len(value) == size, "Truncated material payload")
        return value

    def string():
        n, = struct.unpack("<I", read(4))
        require(0 < n <= 1024*1024, "Bad material string size")
        value = read(n)
        require(b"\0" not in value, "Embedded NUL in material string")
        return value.decode("utf8")

    require(string() == "RVX_MATERIAL_ARTIFACT_WRITER_ABI_V2", "Unknown material writer")
    logical = string()
    domain, shading, blend, cull, shadow, phase, priority, feature = struct.unpack("<6BiQ", read(18))
    family = string()
    layout, permutation = struct.unpack("<QQ", read(16))
    require(domain == 0 and shading <= 3 and blend <= 4 and cull <= 1 and shadow <= 3 and phase <= 2 and
            family == FAMILIES[shading] and layout == LAYOUT_V2, "Invalid V2 material descriptor")
    values = PARAMETERS.unpack(read(PARAMETERS.size))
    count_bytes = read(4)
    count, = struct.unpack("<I", count_bytes)
    require(count <= 128, "Too many material bindings")
    dependencies = hashlib.sha256(count_bytes)
    previous = -1
    flags = 0
    bindings = {}
    for _ in range(count):
        # The dependency preimage contains the slot, length-prefixed path,
        # texture hash, usage, sRGB and fallback. Mapping is payload-only.
        start = stream.tell()
        slot = read(1)[0]
        require(previous < slot <= 12, "Invalid or unordered material binding")
        previous = slot
        path = string()
        require("\\" not in path and not re.match(r"^[A-Za-z]:", path) and
                all(s not in ("", ".", "..") for s in path.split("/")) and PurePosixPath(path).suffix == ".rva",
                "Noncanonical texture artifact path")
        pin = read(32)
        usage, srgb, fallback = read(3)
        require(any(pin) and (usage, srgb, fallback) == binding_semantics(slot),
                "Invalid texture identity or slot semantic")
        dependencies.update(payload[start:stream.tell()])
        uv, *mapping = struct.unpack("<B5f4B", read(25))
        transform, sampler = mapping[:5], mapping[5:]
        require(uv <= 1 and all(math.isfinite(x) for x in transform) and
                max(sampler[:2]) <= 3 and max(sampler[2:]) <= 5, "Invalid texture mapping or sampler")
        bindings[str(slot)] = dict(path=path, sha256=pin.hex(), uv=uv, transform=transform, sampler=sampler,
                                   usage=usage, srgb=srgb, fallback=fallback)
        flags |= 1 << slot
    require(read(32) == dependencies.digest() and not stream.read(1), "Invalid material dependency hash or tail")
    require(feature == validate_parameters(values, shading, blend, cull, phase, flags) and
            permutation == ((shading << 56) | (blend << 48) | feature), "Material feature or permutation mismatch")
    return dict(logicalId=logical, family=family, domain=domain, shading=shading, blend=blend, cull=cull,
                shadowPolicy=shadow, translucencyPhase=phase, alpha=values[20], transmission=values[31],
                doubleSided=bool(values[23]), baseColorAlpha=values[3], alphaCutoff=values[21], textureFlags=flags,
                workflow=values[22], dependencySha256=dependencies.hexdigest(), bindings=bindings,
                parameterLayoutHash=layout, featureMask=feature, permutation=permutation, sortPriority=priority)


def node_hierarchy(model):
    count = int(model["nodeCount"])
    require(1 <= count <= 1048576, "Invalid V3 model node count")
    depths = []
    parents = []
    for node in range(count):
        key = f"node.{node}."
        parent = int(model[key+"parent"])
        mappings = int(model[key+"meshIndexCount"])
        require(-1 <= parent < node and (parent == -1) == (node == 0) and
                int(model[key+"skinIndex"]) in (-1, 0) and
                0 <= mappings <= 65536 and mappings == int(model[key+"materialCount"]),
                f"Invalid node parent, skin or mapping count for node {node}")
        depth = 1 if parent < 0 else depths[parent]+1
        require(depth <= 512, "V3 hierarchy depth exceeds 512")
        parents.append(parent)
        depths.append(depth)
    return parents


def instance_rows(model, meshes, materials):
    """Match the primitive ordinal to its node material, preserving all excluded instances."""
    expect(model, animationPresent="0")
    parents = node_hierarchy(model)
    # Resolve the same local TRS as the Gorge reader. Compose iteratively so
    # a valid depth of 512 is independent of the Python recursion limit.
    local_model = dict(model)
    for i in range(len(parents)):
        local_model[f"node.{i}.parent"] = "-1"
    resolve = _node_transforms(local_model)
    transforms = []
    result = []
    require(all(0 <= m.material < len(materials) for m in meshes), "Invalid mesh material")
    for node, parent in enumerate(parents):
        key = f"node.{node}."
        count = int(model[key+"meshIndexCount"])
        world, _, active = resolve(node)
        if parent >= 0:
            ancestor, enabled = transforms[parent]
            world, active = ancestor @ world, enabled and active
        transforms.append((world, active))
        determinant = np.linalg.det(world[:3, :3])
        require(count >= 0 and model[key+"active"] in ("0", "1") and np.isfinite(world).all() and
                np.isfinite(determinant) and count == int(model[key+"materialCount"]) and
                int(model[key+"meshIndex"]) == (int(model[key+"meshIndex.0"]) if count else -1),
                f"Broken node {node}")
        seen = set()
        for ordinal in range(count):
            index = int(model[key+f"meshIndex.{ordinal}"])
            material = int(model[key+f"material.{ordinal}"])
            require(0 <= index < len(meshes) and index not in seen and 0 <= material < len(materials),
                    "Unbound mesh or instance material")
            seen.add(index)
            mesh = meshes[index]
            mode = materials[material]
            reason = "eligible"
            if not active:
                reason = "inactive"
            elif model[key+"skinIndex"] != "-1":
                reason = "skin"
            elif mesh.name.startswith("Landscape LOD"):
                reason = "runtime-landscape-lod"
            elif mesh.wind:
                reason = "wind-uv-marker"
            elif material != mesh.material:
                reason = "material-remap"
            elif mode["blend"] or mode["alpha"] or mode["shading"] == 3 or mode["transmission"] != 0:
                reason = "non-opaque-material"
            elif determinant <= 1e-12:
                reason = "mirrored-or-singular"
            result.append(dict(node=node, ordinal=ordinal, mesh=index, material=material, reason=reason,
                               world=world.astype("<f4").tolist()))
    require(result, "No mapped primitive instances")
    return result


def verify_archive(prefix):
    require(re.fullmatch("[A-Za-z0-9][A-Za-z0-9-]*", prefix), "Invalid reference archive")
    ledger = parse(checked_bytes(ROOT/"feature_list.json"))
    label = prefix+"-input-archive"
    feature, = (f for f in ledger["features"] if f["id"] == "gfx-24")
    task, = (t for t in feature["verification"] if t["id"] == label)
    record, = (e for e in feature["evidence"] if e["verificationId"] == label)
    expect(record, command=task["command"], artifact=task["expectedArtifact"])
    # Independently re-hash the preserved program and asset inventory. The
    # installed host executable is irrelevant to this standalone Cook study.
    archive = transport_cost.replay_root(prefix, label, ledger)
    path = archive/"index.json"
    sha = checksum(record["artifactSha256"], label)
    files = parse(checked_bytes(path, sha))["files"]
    require(len(files) == 353, "Expected the full 353-entry reference inventory")
    return files, dict(archivePath=relative(path), archiveSha256=sha)


def sources(files):
    for name, count in EXPECTED.items():
        package = scene.BIN/"Assets"/matrix.PACKAGES[name]
        details = {}
        for kind, file in (("catalog", "catalog.json"), ("manifest", "renderverse-samples.json")):
            path = package/file
            sha = checksum(files[path.relative_to(scene.BUILD).as_posix()], file)
            raw = checked_bytes(path, sha)
            details.update({kind+"Path": relative(path), kind+"Sha256": sha})
            if kind == "catalog":
                catalog = parse(raw)
            else:
                manifest = parse(raw)
        expect(catalog, schemaId="RVX.SampleAssetCatalog", schemaVersion=4)
        expect(manifest, schema="RVX.SampleManifest", schemaVersion=1)
        sample, = (s for s in manifest["samples"] if s["id"] == name)
        ids = [a["id"] for a in catalog["assets"]]
        require(len(set(ids)) == len(ids) and sorted(ids) == sorted(sample["cookedAssetIds"]),
                f"Catalog disagrees with sample manifest: {name}")
        models = [a for a in catalog["assets"] if a["kind"] == "model"]
        require(len(models) == count, f"Unexpected model count: {name}")
        for asset in models:
            require(re.fullmatch("[a-z0-9-]+", asset["id"]), "Invalid model ID")
            yield name, package, asset, details


def invoke(folder, mesh, mesh_sha, label, report):
    require(label in ("leaves", "pages", "repeat"), "Unknown companion mode")
    paged = label != "leaves"
    dest = folder/label
    output = dest/("geometry.rvpages" if paged else "geometry.rvvg")
    require(not dest.exists() and not dest.is_symlink() and dest.parent.resolve(strict=True) == folder,
            "Output directory is occupied or redirected")
    require(file_digest(COOKER) == report["cookerSha256"] and file_digest(mesh) == mesh_sha,
            "Cooker or source changed before launch")
    command = [relative(COOKER), "--virtual-geometry-pages" if paged else "--virtual-geometry",
               relative(mesh), relative(dest), str(LIMIT)]
    receipt = dict(argv=command, cwd=".", inputSha256=mesh_sha, cookerSha256=report["cookerSha256"],
                   outputPath=relative(output), exitCode=None)
    report["commands"].append(receipt)
    # Never invoke a shell, install assets or change the normal cooked package.
    proc = subprocess.run(command, cwd=ROOT, stdin=subprocess.DEVNULL, capture_output=True, check=False,
                          creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    receipt["exitCode"] = proc.returncode
    for tag, data in (("stdout", proc.stdout), ("stderr", proc.stderr)):
        log = folder/(label+"."+tag)
        with log.open("xb") as handle:
            handle.write(data)
        receipt[tag] = data.decode("utf8", errors="replace")
        receipt[tag+"Path"] = relative(log)
        receipt[tag+"Sha256"] = digest(data)
    require(proc.returncode == 0, f"RVXCook {label} failed with code {proc.returncode}")
    binary = checked_bytes(output)
    receipt.update(outputSha256=digest(binary), outputBytes=len(binary))
    require(file_digest(mesh) == mesh_sha and file_digest(COOKER) == report["cookerSha256"],
            "Cooker or source changed during launch")
    message = [f"Virtual geometry companion written ({len(binary)} bytes)"]
    if paged:
        message[:0] = ["Mesh SHA-256 "+mesh_sha, "Directory SHA-256 "+binary[88:120].hex()]
    require(receipt["stdout"].splitlines() == message and not proc.stderr, "Unexpected RVXCook output")
    return output, binary


def process_model(name, package, asset, details, parent, report):
    records = package_files(package, asset)
    model_path = child(package, asset["path"])
    model_sha = records[asset["path"]]["sha256"]
    model = model_fields(checked_bytes(model_path, model_sha))

    def dependency(encoded):
        path = child(model_path.parent, bytes.fromhex(encoded).decode("utf8"))
        item = records[path.relative_to(package).as_posix()]
        expect(item, purpose="cooked-artifact")
        return path, item["sha256"]

    mesh_path, mesh_sha = dependency(model["meshArtifact"])
    require(mesh_path.name == "meshes.rva", "Unexpected mesh artifact")
    meshes = mesh_inventory(checked_bytes(mesh_path, mesh_sha))
    materials = []
    for i in range(int(model["materialArtifactCount"])):
        token = f"materialArtifact.{i}."
        material_path, sha = dependency(model[token+"path"])
        require(sha == model[token+"contentHash"], "Model material digest mismatch")
        material = material_fields(checked_bytes(material_path, sha))
        for binding in material["bindings"].values():
            # package_files already checked these exact bytes against the
            # catalog and the selected CookManifest dependency closure.
            key = (material_path.parent/binding["path"]).relative_to(package).as_posix()
            require(key in records, "Texture binding is outside the admitted package")
            expect(records[key], purpose="cooked-artifact", sha256=binding["sha256"])
        materials.append(dict(index=i, path=relative(material_path), sha256=sha, **material))
    rows = instance_rows(model, meshes, materials)
    eligible = [r["mesh"] for r in rows if r["reason"] == "eligible"]
    reasons = Counter(r["reason"] for r in rows if r["reason"] != "eligible")
    require(len(eligible)+sum(reasons.values()) == len(rows), "Unaccounted instance")
    folder = parent/name/asset["id"]
    folder.mkdir(parents=True, exist_ok=False)
    require(folder.resolve(strict=True) == folder, "Redirected output")
    # Store all node/primitive bindings and transforms separately for independent replay.
    bindings = folder/"instances.json"
    blob = json.dumps(rows, sort_keys=True, separators=(",", ":"), allow_nan=False).encode()
    with bindings.open("xb") as out:
        out.write(blob)
    leaves, v1 = invoke(folder, mesh_path, mesh_sha, "leaves", report)
    pages, v2 = invoke(folder, mesh_path, mesh_sha, "pages", report)
    repeat, second = invoke(folder, mesh_path, mesh_sha, "repeat", report)
    require(v2 == second, "V2 outputs differ between independent invocations")
    geometry = verify_geometry(v1, v2, meshes, mesh_sha)
    manifest = asset["cook"]["manifestPath"]
    return dict(scene=name, assetId=asset["id"], **details, modelPath=relative(model_path), modelSha256=model_sha,
                meshPath=relative(mesh_path), meshSha256=mesh_sha, cookManifestPath=relative(child(package, manifest)),
                cookManifestSha256=records[manifest]["sha256"], assetContentId=asset["assetContentId"]["digest"],
                cookedContentSha256=asset["cook"]["cookedContentIdentity"]["digest"], materials=materials,
                instancesPath=relative(bindings), instancesSha256=digest(blob), instances=len(rows),
                instanceTriangles=sum(len(meshes[r["mesh"]].triangles) for r in rows),
                eligibleMeshes=len(set(eligible)), eligibleInstances=len(eligible),
                eligibleUniqueTriangles=sum(len(meshes[m].triangles) for m in set(eligible)),
                eligibleInstanceTriangles=sum(len(meshes[m].triangles) for m in eligible),
                excludedInstances=dict(reasons), leavesPath=relative(leaves), leavesSha256=digest(v1),
                pagesPath=relative(pages), pagesSha256=digest(v2), repeatPath=relative(repeat),
                repeatSha256=digest(second), **geometry)


def collect(report, root):
    files, evidence = verify_archive(report["archive"])
    report.update(**evidence, cookerPath=relative(COOKER), cookerSha256=file_digest(COOKER))
    inputs = list(sources(files))
    for name, package, asset, details in inputs:
        try:
            record = process_model(name, package, asset, details, root, report)
            report["models"].append(record)
            print(name, asset["id"], record["uniqueTriangles"], record["pageCount"], flush=True)
        except ERRORS as exc:
            report["errors"].append(f"{name}/{asset['id']}: {type(exc).__name__}: {exc}")
    require(verify_archive(report["archive"]) == (files, evidence) and list(sources(files)) == inputs and
            file_digest(COOKER) == report["cookerSha256"], "Input generation changed")
    for run in report["commands"]:
        for kind in ("output", "stdout", "stderr"):
            if kind+"Sha256" in run:
                require(file_digest(ROOT/run[kind+"Path"]) == run[kind+"Sha256"], f"Changed {kind} evidence")
    for row in report["models"]:
        require(file_digest(ROOT/row["instancesPath"]) == row["instancesSha256"], "Instance table changed")
    report["evidenceComplete"] = (not report["errors"] and len(report["models"]) == 12 and
                                  len(report["commands"]) == 36)
    report["passed"] = report["evidenceComplete"]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--archive", required=True)
    parser.add_argument("--root", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    root, output = args.root.absolute(), args.output.absolute()
    require(root.parent == output.parent == HOME and HOME.resolve(strict=True) == HOME and
            re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9-]*", root.name) and output.suffix == ".json" and
            not output.exists() and not output.is_symlink() and not root.is_symlink() and not root.exists(),
            "Use a new source directory and report directly under build/RVXBatch01")
    report = dict(schema="RVX.RealScenePages.v1", passed=False, evidenceComplete=False, errors=[],
                  archive=args.archive, archiveSha256=None, cookerSha256=None, models=[], commands=[],
                  root=relative(root), offlineOnly=True, performanceQualification=False, visualApproval=False,
                  scope="Explicit LOD0 leaves and index pages. Instances are authored V3 primitive slots, before "
                        "sample placement or visibility. Eligibility screens static opaque candidates only. "
                        "No runtime substitution, hierarchy, ray tracing or rendering is certified.")
    root.mkdir(exist_ok=False)
    with output.open("x", encoding="utf8") as out:
        try:
            collect(report, root)
        except ERRORS as exc:
            report["errors"].append(f"{type(exc).__name__}: {exc}")
        json.dump(report, out, indent=2, allow_nan=False)
        out.write("\n")
    if not report["passed"]:
        print(report["errors"])
        raise SystemExit(1)


if __name__ == "__main__":
    main()
