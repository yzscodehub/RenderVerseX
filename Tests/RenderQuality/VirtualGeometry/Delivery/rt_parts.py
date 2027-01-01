"""Offline SceneGI address and identity controls on the original triangles of registered V2 pages."""
import argparse
from collections import Counter
from hashlib import sha256
import json
from pathlib import Path, PurePosixPath
import re
import struct
import sys

import numpy as np

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[1]/"Delivery"))
from matrix import checked_bytes, digest, expect, parse, require
import scene_transport as scene
from scene_outliers import registered
import scene_page_inputs as pages


LAYOUTS = ("source32", "parts32", "parts16")
MAX_U32 = (1 << 32)-1
WIDTH = dict(position=3, normal=3, uv=2, uv0=2, uv1=2, tangent=4)
TABLE_LIMIT = 640
TEXTURE_BYTES = {"RGBA8":4, "BC1":8, "BC3":16, "BC5":16, "BC7":16}
LEGACY_FIELDS = ("logicalId", "family", "domain", "shading", "blend", "cull", "shadowPolicy", "translucencyPhase",
                 "alpha", "transmission", "doubleSided", "baseColorAlpha", "alphaCutoff", "textureFlags")


def pinned(name, pin):
    relative = PurePosixPath(name)
    require(relative.as_posix() == name and not relative.is_absolute() and ".." not in relative.parts and
            "\\" not in name and ":" not in name and re.fullmatch("[0-9a-f]{64}", pin), "Invalid evidence path or hash")
    return checked_bytes(scene.ROOT/name, pin)


def pages_for(v2, meshes, fmt):
    """Read every source corner again, including pages beyond the first visible cut."""
    n = fmt.HEADER.unpack_from(v2)[5]
    groups = [[] for _ in meshes]
    for p in range(n):
        m, section, material, _, _, vertices, start, total, pos, size, count, pin = fmt.PAGE.unpack_from(
            v2, fmt.HEADER.size + p*fmt.PAGE.size)
        mesh = meshes[m]
        require((section, material, vertices, start, total) ==
                (0, mesh.material, len(mesh.positions), 0, len(mesh.triangles)), "Wrong page owner or range")
        data = memoryview(v2)[pos:pos+size]
        require(0 < count <= 4096 and size == count*16 and sha256(data).digest() == pin, "Bad page payload")
        records = np.frombuffer(data, "<u4").reshape(count, 4)
        ids = records[:, 0]
        require(np.all(ids < total) and np.array_equal(mesh.triangles[ids], records[:, 1:]), "Wrong source corner")
        groups[m].append(ids)
    return groups


def partition(faces, vertex_count, pages, capacity=65536):
    """Greedy whole-page blocks. Restore source order within each block, not across blocks."""
    require(0 < capacity <= 65536 and pages and np.array_equal(np.sort(np.concatenate(pages)),
            np.arange(len(faces))), "Missing or repeated primitive")
    seen = np.zeros(vertex_count, dtype=bool)
    groups, pending, used = [], [], 0
    for ids in pages:
        vertices = np.unique(faces[ids])
        require(0 < len(vertices) <= capacity and vertices[-1] < vertex_count, "Page cannot fit")
        if used + int((~seen[vertices]).sum()) > capacity:
            groups.append(np.sort(np.concatenate(pending)))
            seen.fill(False)
            pending, used = [], 0
        pending.append(ids)
        used += int((~seen[vertices]).sum())
        seen[vertices] = True
    groups.append(np.sort(np.concatenate(pending)))
    return groups


def pack(faces, vertex_count, groups, layout):
    """One index arena per mesh. Offsets are in elements and exclude no inter-part padding."""
    require(layout in LAYOUTS, "Unexpected index layout")
    stride = 2 if layout == "parts16" else 4
    data, parts, base = bytearray(), [], 0
    for ordinals in groups:
        ordinals = np.asarray(ordinals, "<u4")
        selected = faces[ordinals].ravel()
        if layout == "source32":
            vertices, indices = np.arange(vertex_count, dtype="<u4"), selected
        else:
            vertices, indices = np.unique(selected, return_inverse=True)
        require(0 < len(vertices) <= (1 << (stride*8)) and int(vertices[-1]) < vertex_count, "Index overflow")
        part = dict(base=base, first=len(data)//stride, ordinals=ordinals, vertices=vertices.astype("<u4"))
        data.extend(indices.astype(f"<u{stride}").tobytes())
        data.extend(bytes(-len(data) % 4))
        parts.append(part)
        base += len(vertices)
    return data, parts, stride


def load_indices(data, first, count, stride):
    """Mirror GILoadIndices, including the last aligned 32-bit load of a narrow buffer."""
    require(stride in (2, 4) and 0 <= first and count > 0 and count % 3 == 0 and
            (first+count)*stride <= len(data) <= MAX_U32 and len(data) % 4 == 0, "Invalid index extent or tail")
    if stride == 4:
        return np.frombuffer(data, "<u4", count=count, offset=first*4)
    words = np.frombuffer(data, "<u4")
    address = np.arange(first, first+count, dtype=np.uint32)*2
    require(int(address[-1] & np.uint32(0xfffffffc))+4 <= len(data), "Incomplete final index word")
    return (words[address >> 2] >> ((address & 2)*8)) & 65535


def interpolate(values):
    # Interior hit with unequal, exactly representable barycentrics.
    a, b, c = values.reshape(-1, 3, values.shape[-1]).transpose(1, 0, 2)
    return (a*np.float32(.125) + b*np.float32(.25)) + c*np.float32(.625)


def replay(faces, attrs, packed):
    data, parts, stride = packed
    require(np.array_equal(np.sort(np.concatenate([p["ordinals"] for p in parts])),
                           np.arange(len(faces))), "Incomplete primitive map")
    # Build a physical stream for each semantic using the same compact vertex domain.
    domain = np.concatenate([p["vertices"] for p in parts])
    require(domain.max() < len(attrs["position"]), "Vertex map out of range")
    streams = {k: np.ascontiguousarray(v[domain]) for k, v in attrs.items()}
    require(all(len(v) == len(attrs["position"]) and v.ndim == 2 and v.dtype == np.dtype("<f4") and
                1 <= v.shape[1] <= 4 and v.shape[1] == WIDTH.get(k, v.shape[1]) and
                streams[k].nbytes <= MAX_U32 and np.isfinite(v).all()
                for k, v in attrs.items()), "Unsupported or non-finite attribute")
    base = cursor = renumbered = padding = 0
    mapping, domain_map = sha256(), sha256()
    for part in parts:
        vertices, ids = part["vertices"], part["ordinals"]
        require(part["base"] == base and part["first"]*stride == cursor and
                np.all(vertices[1:] > vertices[:-1]) and np.all(ids[1:] > ids[:-1]), "Incorrect map or base")
        mapping.update(struct.pack("<4I", base, part["first"], len(vertices), len(ids)))
        mapping.update(vertices.tobytes())
        mapping.update(ids.tobytes())
        domain_map.update(struct.pack("<II", len(vertices), len(ids)))
        domain_map.update(vertices.tobytes())
        domain_map.update(ids.tobytes())
        renumbered += int(np.count_nonzero(ids != np.arange(len(ids))))
        for begin in range(0, len(ids), 32768):
            source = faces[ids[begin:begin+32768]].ravel()
            local = load_indices(data, part["first"]+begin*3, len(source), stride)
            require(local.max() < len(vertices) and np.array_equal(vertices[local], source), "Wrong source remap")
            address = local + np.uint32(base)
            for k, stream in streams.items():
                # Flat byte-buffer loads at vertex*stride, viewed as IEEE float32 words.
                expected = attrs[k][source]
                actual = stream[address]
                require(np.array_equal(actual.view("<u4"), expected.view("<u4")), "Changed corner " + k)
                hit = interpolate(actual)
                require(np.isfinite(hit).all() and np.array_equal(hit.view("<u4"), interpolate(expected).view("<u4")),
                        "Changed interpolated " + k)
        base += len(vertices)
        end = cursor + len(ids)*3*stride
        cursor = (end+3) & ~3
        require(not any(data[end:cursor]), "Nonzero tail padding")
        padding += cursor-end
    require(cursor == len(data), "Trailing index bytes")
    return dict(parts=len(parts), vertices=base, indexBytes=len(data), paddingBytes=padding,
                attributeBytes=sum(v.nbytes for v in streams.values()), renumberedPrimitives=renumbered,
                maxPartVertices=max(len(p["vertices"]) for p in parts),
                remapBytes=4*(len(faces)+base) + 16*len(parts), mappingSha256=mapping.hexdigest(),
                domainSha256=domain_map.hexdigest(), indexSha256=digest(data),
                streamSha256={k:digest(v.tobytes()) for k,v in streams.items()})


def opacity(alpha, texel, cutoff, casts, visibility):
    if visibility and not casts:
        return False
    return bool(np.float32(alpha)*np.float32(texel) >= np.float32(cutoff))


def coverage(seed, instance, primitive):
    def mix(v):
        v = ((v ^ (v >> 16))*0x7feb352d) & MAX_U32
        v = ((v ^ (v >> 15))*0x846ca68b) & MAX_U32
        return v ^ (v >> 16)
    return (mix(seed ^ mix(instance) ^ mix((primitive+0xd1b54a35) & MAX_U32)) >> 8) / 16777216.


def solid_exit(entry, leaving, backface):
    return entry == leaving and backface


def counterexamples():
    changes = {label: sum((coverage(s, 7, 2) < .5) != (coverage(s, i, p) < .5) for s in range(256))
               for label, i, p in (("instanceOnly", 8, 2), ("primitiveOnly", 7, 0))}
    require(all(changes.values()) and not solid_exit(7, 8, True) and solid_exit(7, 7, True) and
            opacity(1., .5, .5, True, True) and not opacity(1., .5, .5, False, True) and
            not opacity(1., .49, .5, True, False), "Missing diagnostic counterexample")
    return dict(seeds=256, alpha=.5, coverageFlips=changes, crossPartExitAccepted=False,
                equalCutoffAccepted=True, nonCasterVisibilityAccepted=False)


def bindings(data, flags):
    """CookedMaterialArtifact::WritePayload V2, after material_fields checks the envelope."""
    offset = 68
    def string():
        nonlocal offset
        length, = struct.unpack_from("<I", data, offset)
        offset += 4
        require(0 < length <= 1024*1024 and offset+length <= len(data), "Bad material string")
        offset += length
        return data[offset-length:offset].decode("utf8")
    for extra in (0, 18, 16+143):
        string()
        offset += extra
    count, = struct.unpack_from("<I", data, offset)
    offset += 4
    entries = {}
    require(count <= 13, "Unknown texture layout")
    for _ in range(count):
        slot = data[offset]
        offset += 1
        name = string()
        pin, usage, srgb, fallback, uv, *mapping = struct.unpack_from("<32s4B5f4B", data, offset)
        offset += 60
        require(slot < 13 and slot not in entries and np.isfinite(mapping).all(), "Invalid texture mapping")
        entries[slot] = dict(path=name, sha256=pin.hex(), uv=uv, transform=mapping[:5], sampler=mapping[5:],
                             usage=usage, srgb=srgb, fallback=fallback)
    require(offset+32 == len(data) and flags == sum(1 << k for k in entries), "Invalid material binding set")
    return entries


class UnsupportedTextureFormat(ValueError):
    pass


def texture_layout(stream):
    """CookedTextureArtifact.cpp: GetExpectedDataSize and the exact V1 payload boundary."""
    require(stream.readline() == b"RVX_TEXTURE_PREBAKE_V1\n", "Unknown texture header")
    lines = []
    while True:
        line = stream.readline()
        if line == b"RVX_TEXTURE_DATA_BEGIN\n":
            break
        require(line.endswith(b"\n"), "Missing texture data marker")
        lines.append(line[:-1].decode("utf8"))
    values = pages.fields(lines)
    name = values["format"]
    if name not in TEXTURE_BYTES:
        raise UnsupportedTextureFormat(name)
    expected = "UncompressedRGBA" if name == "RGBA8" else name
    require(values["compression"] == expected and values["usage"] in ("Color", "Normal", "Data"),
            "Texture compression or usage mismatch")
    image = {k:values[k] for k in ("usage", "format", "compression")}
    for k in ("width", "height", "depth", "mipLevels", "arrayLayers", "srgb", "dataSize"):
        require(re.fullmatch(r"[0-9]+", values[k]) and int(values[k]) <= MAX_U32, "Invalid texture " + k)
        image[k] = int(values[k])
    w, h, levels = image["width"], image["height"], image["mipLevels"]
    # Width and height are uint32. Do not evaluate an undefined shift by 32.
    require(w and h and 0 < levels <= 32 and image["srgb"] <= 1 and image["depth"] == image["arrayLayers"] == 1,
            "Invalid texture dimensions or flags")
    block = 1 if name == "RGBA8" else 4
    sizes = [((max(1,w >> i)+block-1)//block)*((max(1,h >> i)+block-1)//block)*TEXTURE_BYTES[name]
             for i in range(levels)]
    require(sum(sizes) == image["dataSize"], "Mip chain size mismatch")
    # package_files already hashed the entire artifact. Seek to the derived end
    # without decoding the texels and require the exact terminator followed by EOF.
    stream.seek(sum(sizes), 1)
    tail = b"\nRVX_TEXTURE_PREBAKE_END\n"
    require(stream.read(len(tail)+1) == tail, "Texture payload truncated, invalid tail or trailing bytes")
    return dict(image, mipBytes=sizes)


def texture_header(path):
    with path.open("rb") as stream:
        return texture_layout(stream)


def sampler_flags(sampler):
    # SceneGIMaterialDetail::Sample uses the magnification mode and level zero only.
    s, t, minimum, mag = sampler
    require(s in range(4) and t in range(4) and minimum in range(6) and mag in range(6), "Unknown sampler")
    modes = (0, 8, 1, 1)
    return modes[s] | (modes[t] << 1) | (4 if mag == 0 else 0)


def material_issues(m):
    """Test the Cook-visible subset of MatchSource and GISceneMetadataValid."""
    flags, shading = m["textureFlags"], m["shading"]
    unlit, thin, transparent = shading == 2, shading == 3, m["alpha"] == 2
    issues = []
    if shading not in (0, 2, 3):
        issues.append("unsupported-shading")
    if m["workflow"] != (2 if unlit else 0):
        issues.append("unsupported-workflow")
    if flags & ~0x1fdf:
        issues.append("unsupported-texture-slots")
    if not thin and (flags & 0xc0 or m["transmission"] != 0):
        issues.append("nonthin-transmission")
    if (transparent and (unlit or m["blend"] != 2 or m["translucencyPhase"] != 1)) or (thin and not transparent):
        issues.append("unsupported-transparency")
    if not transparent and m["blend"] != m["alpha"]:
        issues.append("alpha-blend-mismatch")
    uv = {v["uv"] for v in m["bindings"].values()}
    if len(uv) > 1 or not uv.issubset({0, 1}):
        issues.append("mixed-or-unsupported-uv")
    for slot, binding in m["bindings"].items():
        image = binding["image"]
        if (image["depth"] != 1 or image["arrayLayers"] != 1 or image["mipLevels"] < 1 or
                not all(0 < image[k] <= 1048576 for k in ("width", "height"))):
            issues.append("texture-extent")
        color = int(int(slot) in (0, 4, 9))
        if image["format"] not in TEXTURE_BYTES:
            issues.append("unsupported-texture-format")
        if (image["srgb"] != color or binding["srgb"] != color or
                (color and image["format"] not in ("RGBA8", "BC1", "BC3", "BC7")) or
                image["usage"] != ("Color", "Normal", "Data")[binding["usage"]]):
            issues.append("texture-colorspace-or-usage")
    return list(dict.fromkeys(issues))


def basis_issues(mesh, world, tangent):
    """CPU float32 risk screen, using each referenced vertex and one interior hit per face."""
    attrs = mesh.attributes
    if "normal" not in attrs or (tangent and "tangent" not in attrs):
        return ["missing-basis-stream"]
    transform = np.asarray(world, dtype="<f4")[:3, :3]
    if tangent:
        # A finite invertible matrix can still overflow (or underflow) its
        # single-precision orientation. Only the tangent branch uses that sign.
        with np.errstate(over="ignore", invalid="ignore", under="ignore"):
            orientation = np.dot(transform[0], np.cross(transform[1], transform[2]))
        if not np.isfinite(orientation) or orientation == 0:
            return ["invalid-tangent-orientation"]
    try:
        inv = np.linalg.inv(transform)
    except np.linalg.LinAlgError:
        return ["singular-basis-transform"]

    def normalize(a):
        scale = np.max(np.abs(a), axis=1, keepdims=True)
        if not np.isfinite(scale).all() or not np.all(scale > 0):
            return None
        unit = a / scale
        return unit / np.sqrt(np.sum(unit*unit, axis=1, keepdims=True))

    issues = set()
    used = np.unique(mesh.triangles)
    if tangent and not np.all(np.abs(attrs["tangent"][used, 3]) == 1):
        issues.add("invalid-tangent-sign")
    with np.errstate(over="ignore", invalid="ignore"):
        for interior in (False, True):
            for start in range(0, len(mesh.triangles) if interior else len(used), 32768):
                def vectors(name):
                    data = attrs[name][:, :3]
                    if interior:
                        return interpolate(data[mesh.triangles[start:start+32768].ravel()])
                    return data[used[start:start+32768]]
                kind = "interior" if interior else "vertex"
                # The facing sign cancels in the double cross product. Do not
                # threshold tiny but nonzero transverse components or interpolated w.
                n = normalize(vectors("normal") @ inv)
                if n is None:
                    issues.add(kind+"-normal")
                elif tangent and normalize(np.cross(np.cross(n, vectors("tangent") @ transform.T), n)) is None:
                    issues.add(kind+"-tangent")
    return sorted(issues)


def classify(row, mesh, material):
    """Coverage classes concern replayable inputs, not a claim about a traced surface."""
    if row["reason"] not in ("eligible", "non-opaque-material"):
        return row["reason"]
    if row["material"] != mesh.material:
        return "material-remap"
    if material["giIssues"]:
        return material["giIssues"][0]
    if material["shading"] == 3 or material["transmission"] > 0:
        return "transmission"
    if material["blend"] > 1 or material["alpha"] > 1:
        return "transparent"
    if np.linalg.det(np.asarray(row["world"])[:3,:3]) <= 1.e-12:
        return "mirrored-or-singular"
    uv = {v["uv"] for v in material["bindings"].values()}
    if len(uv) > 1 or not uv.issubset({0, 1}):
        return "mixed-or-unsupported-uv"
    attrs = mesh.attributes
    if "normal" not in attrs or (0 in uv and not {"uv", "uv0"}.intersection(attrs)) or (1 in uv and "uv1" not in attrs):
        return "missing-stream"
    return "masked-inputs-only" if material["alpha"] else "opaque-inputs-only"


def read_materials(item, model, files, fmt):
    result, verified = [], {}
    root = (scene.ROOT/item["modelPath"]).parent
    require(len(item["materials"]) == int(model["materialArtifactCount"]), "Changed material inventory")
    for i, record in enumerate(item["materials"]):
        field = f"materialArtifact.{i}."
        source = root/bytes.fromhex(model[field+"path"]).decode("utf8")
        expect(record, index=i, path=source.relative_to(scene.ROOT).as_posix(), sha256=model[field+"contentHash"])
        require(files[source] == record["sha256"], "Unbound material artifact")
        data = pinned(record["path"], record["sha256"])
        material = fmt.material_fields(data)
        expect(record, **(material if item["instancesPath"].startswith("build/RVXBatch01/vg61b-pages-source/")
                          else {k:material[k] for k in LEGACY_FIELDS}))
        material["sha256"] = record["sha256"]
        decoded = bindings(data, material["textureFlags"])
        require(material["bindings"] == {str(k):v for k,v in decoded.items()}, "Different Cook and GI bindings")
        for entry in material["bindings"].values():
            path = source.parent/entry["path"]
            require(path in files and files[path] == entry["sha256"], "Material texture outside the catalog")
            if path not in verified:
                verified[path] = texture_header(path)
            entry["image"] = verified[path]
            entry["samplerFlags"] = sampler_flags(entry["sampler"])
        material["giIssues"] = material_issues(material)
        result.append(material)
    return result, len(verified)


def mesh_layouts(mesh, pages):
    faces, size = mesh.triangles, len(mesh.positions)
    partitioned = partition(faces, size, pages)
    referenced = len(np.unique(faces))
    result = {}
    for name in LAYOUTS:
        groups = [np.arange(len(faces), dtype="<u4")] if name == "source32" else partitioned
        trial = replay(faces, mesh.attributes, pack(faces, size, groups, name))
        trial["duplicateVertices"] = trial["vertices"]-referenced if name != "source32" else 0
        trial["streamAndIndexBytes"] = trial["attributeBytes"] + trial["indexBytes"]
        result[name] = trial
    # Inter-part padding can change element offsets. The two domains must still agree.
    for key in ("streamSha256", "domainSha256"):
        require(result["parts32"][key] == result["parts16"][key], "Partition changed with index width")
    return result


def inventory(rows, meshes, materials, layouts):
    categories, triangles, physical, identities = Counter(), Counter(), Counter(), sha256()
    issue_counts, basis_counts, basis_cache = Counter(), Counter(), {}
    risky, unsupported = [], []
    shifted, remapped, split, cast, mask, transparent, transmission, shifted_alpha = (0,)*8
    for logical, row in enumerate(rows):
        index = row["mesh"]
        mesh, material = meshes[index], materials[row["material"]]
        reason = classify(row, mesh, material)
        if material["giIssues"]:
            issue_counts.update(material["giIssues"])
            unsupported.append(logical)
        # Translation does not enter the linear part of either basis transform.
        tangent = bool(material["textureFlags"] & 0x1002)
        token = index, tangent, np.asarray(row["world"], "<f4")[:3,:3].tobytes()
        if token not in basis_cache:
            basis_cache[token] = basis_issues(mesh, row["world"], tangent)
        if basis_cache[token]:
            basis_counts.update(basis_cache[token])
            risky.append(logical)
            if reason in ("opaque-inputs-only", "masked-inputs-only"):
                reason = "sampled-basis-risk"
        categories[reason] += 1
        triangles[reason] += len(mesh.triangles)
        remapped += int(row["material"] != mesh.material)
        cast += int(material["shadowPolicy"] in (1, 3))
        parts = layouts[index]["parts16"]["parts"]
        split += int(parts > 1)
        changed = physical["parts16"] != logical
        shifted += int(changed)
        mask += int(material["alpha"] == 1)
        transparent += int(material["alpha"] == 2)
        transmission += int(material["shading"] == 3 or material["transmission"] > 0)
        shifted_alpha += int(material["alpha"] == 2 and material["shading"] == 0 and changed)
        for name in LAYOUTS:
            physical[name] += layouts[index][name]["parts"]
        metadata = dict(row, sourceSlot=mesh.material, materialSha256=material["sha256"],
                        proxyParts=parts, firstProxySlot=physical["parts16"]-parts)
        identities.update(json.dumps(metadata, sort_keys=True, allow_nan=False, separators=(",", ":")).encode()+b"\n")
    return dict(instanceBindingsSha256=identities.hexdigest(), classes=dict(categories), classTriangles=dict(triangles),
                expandedTriangles=sum(triangles.values()), logicalInstances=len(rows), splitInstances=split,
                proxyInstances=dict(physical), shiftedFirstSlots=shifted, materialOverrides=remapped,
                materialCastPolicy=cast, maskedBindings=mask, alphaBlendBindings=transparent,
                transmissionBindings=transmission, shiftedStandardBlendSlots=shifted_alpha,
                unsupportedMaterialRows=unsupported, giIssues=dict(issue_counts), basisRiskRows=risky,
                basisIssues=dict(basis_counts), testedBasisDomains=len(basis_cache))


def totals(meshes, layouts, rows):
    multiplicity = Counter(r["mesh"] for r in rows)
    source = sum(m.triangles.size*m.indexStride + sum(v.nbytes for v in m.attributes.values()) for m in meshes)
    budgets = {}
    for name in LAYOUTS:
        parts = [v[name] for v in layouts]
        total = {k:sum(p[k] for p in parts) for k in ("indexBytes", "paddingBytes", "attributeBytes",
                 "streamAndIndexBytes", "duplicateVertices", "parts", "vertices", "renumberedPrimitives", "remapBytes")}
        total["maxPartVertices"] = max(p["maxPartVertices"] for p in parts)
        total["unsharedExpandedBytes"] = sum(multiplicity[i]*p["streamAndIndexBytes"] for i,p in enumerate(parts))
        total["retainedL0PlusPrivateCopyAndMaps"] = source + total["streamAndIndexBytes"] + total["remapBytes"]
        budgets[name] = total
    return dict(originalStreamBytes=source, **budgets)


def aggregate(models):
    """Model-local arenas. No cross-model deduplication, culling or LOD selection."""
    stats = {}
    for name in LAYOUTS:
        layouts = [m["budgets"][name] for m in models]
        values = {k:sum(p[k] for p in layouts) for k in layouts[0] if k != "maxPartVertices"}
        values["maxPartVertices"] = max(p["maxPartVertices"] for p in layouts)
        values["expandedInstanceParts"] = sum(m["instances"]["proxyInstances"][name] for m in models)
        stats[name] = values
    classes, class_triangles = Counter(), Counter()
    for item in models:
        classes.update(item["instances"]["classes"])
        class_triangles.update(item["instances"]["classTriangles"])
    unique = sum(m["uniqueTriangles"] for m in models)
    expanded = sum(m["instances"]["expandedTriangles"] for m in models)
    require(sum(class_triangles.values()) == expanded and stats["source32"]["indexBytes"] == 12*unique and
            stats["parts32"]["indexBytes"] == 12*unique and
            stats["parts16"]["indexBytes"] == 6*unique+stats["parts16"]["paddingBytes"], "Wrong geometry totals")
    return dict(models=len(models), uniqueTriangles=unique, instanceTriangles=expanded,
                uniqueMeshes=sum(m["uniqueMeshes"] for m in models), instances=sum(classes.values()),
                originalStreamBytes=sum(m["budgets"]["originalStreamBytes"] for m in models),
                classes=dict(classes), classTriangles=dict(class_triangles), layouts=stats,
                rawStreamSavingsVsSource32=stats["source32"]["streamAndIndexBytes"]-stats["parts16"]["streamAndIndexBytes"],
                privateBytesWithRemaps=stats["parts16"]["streamAndIndexBytes"]+stats["parts16"]["remapBytes"])


def tables(models):
    """Upper demand for this model-local packing, independent of active runtime LODs."""
    counts, stored_uv = Counter(), 0
    for model in models:
        attrs = model["attributes"]
        stored_uv += sum(attrs.get(k, 0) for k in ("uv", "uv0", "uv1"))
        counts.update(index=model["uniqueMeshes"], normal=attrs.get("normal", 0), tangent=attrs.get("tangent", 0),
                      uv=model["requestedUVStreams"], textures=model["verifiedTextures"])
    def check(demand):
        return dict(slots=dict(demand), excess={k:v-TABLE_LIMIT for k,v in demand.items() if v > TABLE_LIMIT},
                    withinCapacity=all(v <= TABLE_LIMIT for v in demand.values()))
    return dict(limitPerTable=TABLE_LIMIT, storedUVStreams=stored_uv, oneLayout=check(counts),
                bothBound=check({k:v if k == "textures" else v*2 for k,v in counts.items()}))


def requested_uv(meshes, materials, rows):
    # SelectHitUV uses UV0 for untextured opaque surfaces and no stream for factor-only masks.
    # Mixed sets are unsupported. Count both requested sets conservatively.
    owners = {(i,m.material) for i,m in enumerate(meshes)} | {(r["mesh"],r["material"]) for r in rows}
    streams = set()
    for i, slot in owners:
        m = materials[slot]
        uv = {b["uv"] for b in m["bindings"].values()}
        if not uv and m["alpha"] != 1:
            uv.add(0)
        streams.update((i, n) for n in uv)
    return len(streams)


def read_model(item, asset, package):
    records = pages.package_files(package, asset)
    expect(item, assetContentId=asset["assetContentId"]["digest"],
           cookedContentSha256=asset["cook"]["cookedContentIdentity"]["digest"])
    files = {package/name:r["sha256"] for name,r in records.items()}
    for key, path in (("model", asset["path"]), ("cookManifest", asset["cook"]["manifestPath"])):
        expect(item, **{key+"Path":pages.relative(package/path), key+"Sha256":files[package/path]})
    model = pages.model_fields(pinned(item["modelPath"], item["modelSha256"]))
    mesh_path = (scene.ROOT/item["modelPath"]).parent/bytes.fromhex(model["meshArtifact"]).decode("utf8")
    expect(item, meshPath=pages.relative(mesh_path), meshSha256=files[mesh_path])
    meshes = pages.mesh_inventory(pinned(item["meshPath"], item["meshSha256"]))
    materials, textures = read_materials(item, model, files, pages)
    rows = pages.instance_rows(model, meshes, materials)
    require(pinned(item["instancesPath"], item["instancesSha256"]) ==
            json.dumps(rows, sort_keys=True, separators=(",", ":"), allow_nan=False).encode(),
            "Changed node, instance material, transform or eligibility")
    v1 = pinned(item["leavesPath"], item["leavesSha256"])
    v2 = pinned(item["pagesPath"], item["pagesSha256"])
    require(item["pagesPath"] != item["repeatPath"] and item["repeatSha256"] == item["pagesSha256"] and
            pages.file_digest(scene.ROOT/item["repeatPath"]) == item["pagesSha256"], "Different repeated archive")
    evidence = pages.verify_geometry(v1, v2, meshes, item["meshSha256"])
    expect(item, **evidence)
    per_mesh = pages_for(v2, meshes, pages)
    layouts = [mesh_layouts(m, group) for m, group in zip(meshes, per_mesh, strict=True)]
    bindings_summary = inventory(rows, meshes, materials, layouts)
    expect(item, instances=len(rows), instanceTriangles=bindings_summary["expandedTriangles"],
           eligibleInstances=sum(r["reason"] == "eligible" for r in rows))
    # Hash the immutable per-mesh products including streams, index bytes, ranges and maps.
    layout_digest = digest(json.dumps(layouts, sort_keys=True, separators=(",", ":")).encode())
    return dict(scene=item["scene"], assetId=item["assetId"], meshSha256=item["meshSha256"],
                modelSha256=item["modelSha256"], directorySha256=item["directorySha256"],
                pageCount=evidence["pageCount"], uniqueMeshes=len(meshes), uniqueTriangles=evidence["uniqueTriangles"],
                cornersPerLayout=evidence["uniqueTriangles"]*3, materialCount=len(materials), verifiedTextures=textures,
                requestedUVStreams=requested_uv(meshes, materials, rows),
                attributes=dict(Counter(k for m in meshes for k in m.attributes)),
                unsupportedMaterials=[dict(index=i, logicalId=m["logicalId"], issues=m["giIssues"])
                                      for i,m in enumerate(materials) if m["giIssues"]],
                samplerFlags=dict(Counter(str(b["samplerFlags"]) for m in materials for b in m["bindings"].values())),
                textureFormats=dict(Counter(b["image"]["format"] for m in materials for b in m["bindings"].values())),
                materialBindingsSha256=digest(json.dumps(materials, sort_keys=True, allow_nan=False).encode()),
                layoutSha256=layout_digest, instances=bindings_summary, budgets=totals(meshes, layouts, rows))


def version(path, output=None):
    labels = [p for p in ("vg61", "vg61b") if path.absolute() == pages.HOME/f"{p}-pages.json"]
    require(len(labels) == 1, "Incorrect page report location")
    name = labels[0]
    if output is not None:
        require(output.absolute() == pages.HOME/f"{name}-proxy.json", "Cross-version proxy output")
    return name


def source(path, ledger):
    label = version(path)
    doc, pin = registered(path.absolute(), ledger, label+"-pages")
    expect(doc, schema="RVX.RealScenePages.v1", passed=True, evidenceComplete=True, errors=[], offlineOnly=True,
           visualApproval=False, performanceQualification=False, root=f"build/RVXBatch01/{label}-pages-source")
    require(Counter(m["scene"] for m in doc["models"]) == pages.EXPECTED and len(doc["models"]) == 12,
            "Incomplete four-scene input")
    name = doc["archive"]
    require(re.fullmatch("[A-Za-z0-9-]+", name), "Wrong archived product")
    files, identity = pages.verify_archive(name)
    expect(doc, **identity, cookerPath=pages.relative(pages.COOKER))
    pinned(doc["cookerPath"], doc["cookerSha256"])
    require(len(doc["commands"]) == 36, "Missing cooker evidence")
    for row in doc["commands"]:
        expect(row, exitCode=0, cookerSha256=doc["cookerSha256"], cwd=".")
        for key in ("stdout", "stderr"):
            require(pinned(row[key+"Path"], row[key+"Sha256"]).decode("utf8") == row[key], "Changed cook log")
    return doc, pin, files


def collect(result, path):
    ledger = parse(checked_bytes(scene.ROOT/"feature_list.json"))
    doc, pin, archive = source(path, ledger)
    result.update(inputSha256=pin, archiveSha256=doc["archiveSha256"], cookerSha256=doc["cookerSha256"])
    for i, (name, package, asset, details) in enumerate(pages.sources(archive)):
        item = doc["models"][i]
        expect(item, scene=name, assetId=asset["id"], **details)
        root = f'{doc["root"]}/{name}/{asset["id"]}'
        expect(item, instancesPath=root+"/instances.json")
        for j, key in enumerate(("leaves", "pages", "repeat")):
            ext = "rvvg" if j == 0 else "rvpages"
            output = f"{root}/{key}/geometry.{ext}"
            expect(item, **{key+"Path":output})
            expect(doc["commands"][3*i+j], outputPath=output, outputSha256=item[key+"Sha256"],
                   inputSha256=item["meshSha256"])
        report = read_model(item, asset, package)
        result["models"].append(report)
        print(name, item["assetId"], report["uniqueTriangles"], report["budgets"]["parts16"]["parts"], flush=True)
    require(len(result["models"]) == 12, "Missing model audit")
    checked_bytes(path.absolute(), pin)
    result["scenes"] = {}
    for name in pages.EXPECTED:
        models = [m for m in result["models"] if m["scene"] == name]
        result["scenes"][name] = dict(aggregate(models), tableDemand=tables(models))
    result["totals"] = aggregate(result["models"])
    result["coverage"] = dict(
        unsupportedMaterials=sum(len(m["unsupportedMaterials"]) for m in result["models"]),
        unsupportedMaterialBindings=sum(len(m["instances"]["unsupportedMaterialRows"]) for m in result["models"]),
        sampledBasisRiskBindings=sum(len(m["instances"]["basisRiskRows"]) for m in result["models"]),
        conditionalBindings=sum(result["totals"]["classes"].get(k, 0) for k in ("opaque-inputs-only", "masked-inputs-only")),
        runtimeTableOccupancyVerified=False, hardwareBasisVerified=False)
    result["controls"] = counterexamples()
    result.update(passed=True, evidenceComplete=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--input", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    label = version(args.input, args.output)
    result = dict(schema="RVX.RTParts.v2", generation=label, passed=False, evidenceComplete=False, models=[], errors=[],
                  textureFormatsChecked=list(TEXTURE_BYTES), unsupportedTextureFormats=[], texelsSampled=False,
                  hardwareRT=False, runtimeQualification=False, performanceQualification=False,
                  scope="Offline L0 triangle and float-stream equivalence. All source corners and one local "
                        "barycentric (1/8,1/4,5/8) per face per layout. Expanded counts use authored node bindings "
                        "including exclusions and inactive levels, not actual TLAS order. Slot shifts assume "
                        "node order. Classification is conditional. No texture samples, visibility, deformation, "
                        "hardware intersection, world shading, source release or timing verified. Passing means "
                        "an intact offline replay, including explicit exclusions. V2 materials only. Basis risk "
                        "checks use float32 object transforms at referenced vertices and one interior sample per "
                        "triangle. They do not prove all barycentrics, normal maps or device arithmetic. Material "
                        "and basis risks may overlap. Runtime flags, residency and shadow policy remain unobserved.",
                  tables="One arena per mesh per semantic. Estimate includes requested UV sets, authored "
                         "overrides and all LODs. Both-bound assumes separate geometry slots and shared textures. "
                         "SceneGI uses level zero, the magnification filter and treats border wrap as clamp.",
                  budget="Physical index words include zero padding. Private remaps model uint32 per local vertex "
                         "and face plus 16 bytes per part, even for identity controls. L0 plus private copy is "
                         "additive. Unshared instances count stream bytes only. Excludes AS, descriptors, CPU "
                         "scratch, instance metadata, staging, alignment outside IB and retirement queues.")
    with args.output.open("x", encoding="utf8") as out:
        try:
            collect(result, args.input)
        except UnsupportedTextureFormat as exc:
            result["unsupportedTextureFormats"].append(str(exc))
            result["errors"].append(f"Unsupported V1 texture format: {exc}")
        except pages.ERRORS as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
        json.dump(result, out, indent=2, allow_nan=False)
        out.write("\n")
    if not result["passed"]:
        print(result["errors"])
        raise SystemExit(1)


if __name__ == "__main__":
    main()
