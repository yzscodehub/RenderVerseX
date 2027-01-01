"""Offline RT index-only windows, retaining the exact VG61b source vertex and primitive domains."""
import argparse
from collections import Counter
import hashlib
import json
from pathlib import Path
import re
import struct
import sys

import numpy as np

import scene_page_inputs as pages
import parent_geometry as parents
import rt_parts
from matrix import checked_bytes, digest, expect, parse, require
from scene_outliers import registered


HOME = pages.HOME
ROOT = pages.ROOT
MAX_U32 = rt_parts.MAX_U32
CAPACITY = rt_parts.TABLE_LIMIT
INPUT = HOME/"vg61b-proxy.json"
SOURCE = HOME/"vg61b-pages.json"
OUTPUT = HOME/"vg63-wire.json"
STORAGE = HOME/"vg63-wire-data"
HOST = (
    "Source/Runtime/Render/Shaders/RayTracing/RayTracedDiffuseGI.hlsl",
    "Source/Runtime/Render/Private/RayTracing/RayTracingScene.cpp",
    "Source/Runtime/Render/Private/RayTracing/SceneGIMaterial.h",
    "Source/Runtime/Render/Private/Resources/RenderResourceRegistry.cpp",
    "Source/Runtime/RHI/Include/RHI/RHIRayTracing.h",
)
SOURCE_PINS = ("catalogSha256", "manifestSha256", "modelSha256", "meshSha256", "instancesSha256",
               "leavesSha256", "directorySha256", "pagesSha256", "materialBindingsSha256",
               "priorInstanceBindingsSha256")


def dependencies():
    # Bind loaded implementations, not filenames guessed from the inputs.
    owners = (sys.modules[__name__], parents, pages, rt_parts, pages.matrix, pages.transport_cost,
              rt_parts.scene, rt_parts.scene.history, parents.rock_cut, parents.lod,
              sys.modules[pages._node_transforms.__module__], sys.modules[registered.__module__],
              sys.modules[parse.__module__], sys.modules[require.__module__])
    paths = {Path(owner.__file__).resolve(strict=True) for owner in owners}
    return {pages.relative(p):pages.file_digest(p) for p in sorted(paths)}


def canonical(obj):
    return json.dumps(obj, sort_keys=True, separators=(",", ":"), allow_nan=False).encode()


def layout(faces, vertices, byte_offset):
    require(isinstance(faces, np.ndarray) and faces.ndim == 2 and faces.shape[1] == 3 and
            faces.dtype == np.dtype("<u4") and len(faces) > 0, "Expected source UInt32 triangle triples")
    require(type(vertices) is int and 0 < vertices <= MAX_U32 and
            type(byte_offset) is int and 0 <= byte_offset <= MAX_U32 and not byte_offset % 4,
            "Invalid index window address")
    lo, hi = int(faces.min()), int(faces.max())
    require(hi < vertices, "Index outside the original vertex domain")
    stride = 2 if hi-lo <= 65535 else 4
    base = lo if stride == 2 else 0
    size = faces.size*stride
    padding = -size % 4
    require(base <= 0x7fffffff and byte_offset+size+padding <= MAX_U32 and
            byte_offset//stride <= MAX_U32//stride-3, "Window exceeds host index range")
    return dict(minVertex=lo, maxVertex=hi, vertexCount=vertices, span=hi-lo, baseVertex=base,
                format="UInt16" if stride == 2 else "UInt32", indexStride=stride,
                byteOffset=byte_offset, indexElementOffset=byte_offset//stride, indexCount=faces.size,
                logicalBytes=size, paddingBytes=padding, byteCount=size+padding,
                asPositionOffset=12*base, asVertexCount=vertices-base)


def append_window(blob, index, mesh):
    row = layout(mesh.triangles, len(mesh.positions), len(blob))
    base, stride = row["baseVertex"], row["indexStride"]
    indices = mesh.triangles-base if base else mesh.triangles
    payload = indices.astype(f"<u{stride}", copy=False).tobytes()+bytes(row["paddingBytes"])
    require(len(payload) == row["byteCount"], "Partial index write")
    blob.extend(payload)
    return dict(meshIndex=index, section=0, material=mesh.material, sourceIndexStride=mesh.indexStride,
                windowSha256=digest(payload), **row)


def decode(blob, row, expected_offset):
    """Read absolute element offsets with the same aligned word load as GILoadIndices."""
    for key in ("indexStride", "indexCount", "indexElementOffset", "byteOffset", "paddingBytes", "logicalBytes",
                "byteCount", "baseVertex", "vertexCount", "asPositionOffset", "asVertexCount"):
        require(type(row[key]) is int and 0 <= row[key] <= MAX_U32, f"Invalid window field {key}")
    stride, count, base = row["indexStride"], row["indexCount"], row["baseVertex"]
    offset, first = row["byteOffset"], row["indexElementOffset"]
    require(stride in (2, 4) and row["format"] == ("UInt16" if stride == 2 else "UInt32") and
            count > 0 and count % 3 == 0 and offset == expected_offset == first*stride and not offset % 4 and
            base < row["vertexCount"] and base <= 0x7fffffff and row["asPositionOffset"] == 12*base and
            row["asVertexCount"] == row["vertexCount"]-base, "Invalid index or vertex range")
    length, pad = count*stride, -(count*stride) % 4
    end = offset+length+pad
    require(row["paddingBytes"] == pad and row["logicalBytes"] == length and row["byteCount"] == length+pad and
            end <= len(blob) <= MAX_U32 and not len(blob)%4 and
            not any(blob[offset+length:end]), "Invalid logical range or nonzero physical tail")
    require(digest(memoryview(blob)[offset:end]) == row["windowSha256"], "Changed physical window bytes")
    values = rt_parts.load_indices(blob, first, count, stride)
    require(int(values.max()) <= MAX_U32-base and int(values.max()) < row["asVertexCount"],
            "BaseVertex overflow or out-of-range geometry")
    restored = values.astype("<u4", copy=False) + np.uint32(base)
    return restored.reshape(-1, 3)


def streams(mesh, restored):
    """The original attribute arrays stay in place. Recompute byte addresses in bounded chunks."""
    require(np.array_equal(restored, mesh.triangles), "Changed PrimitiveIndex or triangle corner order")
    attrs = mesh.attributes
    require("position" in attrs and "normal" in attrs, "Missing source geometric attributes")
    attributes, address = {}, hashlib.sha256()
    for name in sorted(attrs):
        values = attrs[name]
        require(values.ndim == 2 and len(values) == len(mesh.positions) and
                values.shape[1] == rt_parts.WIDTH.get(name, values.shape[1]) and 1 <= values.shape[1] <= 4 and
                values.dtype == np.dtype("<f4") and values.flags.c_contiguous and values.nbytes <= MAX_U32,
                f"Invalid source stream {name}")
        stride = values.shape[1]*4
        attributes[name] = dict(stride=stride, byteCount=values.nbytes, sha256=digest(memoryview(values)))
        address.update(canonical([name, stride, len(values)]))
        for start in range(0, len(restored), 16384):
            expected = mesh.triangles[start:start+16384].astype(np.uint64)*stride
            actual = restored[start:start+16384].astype(np.uint64)*stride
            require(np.array_equal(expected, actual) and int(actual.max())+stride <= values.nbytes,
                    f"Changed or invalid {name} corner address")
            address.update(actual.astype("<u4").tobytes())
    return dict(attributes=attributes, addressSha256=address.hexdigest())


def page_mapping(restored, page_ids):
    """The page order is a permutation. It never becomes the hardware primitive order."""
    require(page_ids, "Missing page map")
    seen = np.zeros(len(restored), bool)
    h = hashlib.sha256()
    for ids in page_ids:
        require(ids.ndim == 1 and ids.dtype == np.dtype("<u4") and 0 < len(ids) <= 4096 and
                ids.max() < len(restored) and len(np.unique(ids)) == len(ids) and not seen[ids].any(),
                "Repeated, out-of-range or empty page ordinals")
        seen[ids] = True
        h.update(struct.pack("<I", len(ids)))
        h.update(np.column_stack((ids, restored[ids])).astype("<u4").tobytes())
    require(seen.all(), "Missing source primitive in V2 pages")
    return h.hexdigest()


def instance_bindings(meshes, rows, materials):
    seen, records, counts = set(), [], Counter()
    for logical, row in enumerate(rows):
        i, j = row["mesh"], row["material"]
        key = (row["node"], row["ordinal"])
        require(type(i) is int and 0 <= i < len(meshes) and type(j) is int and 0 <= j < len(materials)
                and key not in seen and len(seen) < (1 << 24), "Invalid or repeated source instance")
        seen.add(key)
        counts[i] += 1
        records.append(dict(logicalInstance=logical, node=key[0], ordinal=key[1], meshIndex=i,
                            sourceMaterial=meshes[i].material, material=j, materialSha256=materials[j]["sha256"],
                            transformSha256=digest(np.asarray(row["world"], dtype="<f4").tobytes())))
    require(records, "No authored instances")
    return records, counts


def verify_wire(blob, directory, meshes, page_ids, rows, materials, *, expected_source):
    """All metadata, addresses and ordinals are checked against the immutable inputs again."""
    source = directory.get("source")
    require(type(expected_source) is dict and type(source) is dict and source is not expected_source and
            set(expected_source) == {"scene", "assetId", *SOURCE_PINS} and
            all(type(v) is str and v for v in expected_source.values()) and
            all(re.fullmatch("[0-9a-f]{64}", expected_source[k]) for k in SOURCE_PINS) and
            canonical(source) == canonical(expected_source), "Changed or incomplete independent source identity")
    expect(directory, schema="RVX.RTIndexWindows.v1", version=1, byteOrder="little", payloadBytes=len(blob),
           payloadSha256=digest(blob))
    instances, counts = instance_bindings(meshes, rows, materials)
    require(canonical(directory["instances"]) == canonical(instances), "Changed instance order or material binding")
    require(len(directory["windows"]) == len(meshes) == len(page_ids) > 0, "Incomplete model")
    offset = 0
    proof = []
    for i, (mesh, ids, row) in enumerate(zip(meshes, page_ids, directory["windows"], strict=True)):
        require(mesh.indexStride in (2, 4), "Unsupported source width")
        expect(row, meshIndex=i, section=0, material=mesh.material, sourceIndexStride=mesh.indexStride,
               **layout(mesh.triangles, len(mesh.positions), offset))
        restored = decode(blob, row, offset)
        values = streams(mesh, restored)
        values.update(meshIndex=i, primitiveCount=len(restored), instances=counts[i],
                      restoredIndexSha256=digest(memoryview(restored)), pageCount=len(ids),
                      pageMappingSha256=page_mapping(restored, ids))
        proof.append(values)
        offset += row["byteCount"]
    require(offset == len(blob), "Trailing or unowned index data")
    return proof


def wind_evidence(mesh):
    """Apply the classifier's UV1 and width checks to a validated cooked section."""
    uv = mesh.attributes.get("uv1")
    weighted = False
    if uv is not None:
        require(uv.shape == (len(mesh.positions), 2) and uv.dtype == np.dtype("<f4") and
                np.isfinite(uv).all(), "Invalid UV1 wind source")
        marked = (uv[:, 0] == -32768.) & (uv[:, 1] > 0.)
        weighted = bool(marked[mesh.triangles].any())
    # VG61b's conservative exclusion also covers other UV sets and zero weights.
    return dict(anySourceMarker=bool(mesh.wind), referencedPositiveUV1=weighted,
                classifierInputsPresent=weighted and mesh.indexStride == 4)


def totals(meshes, directory):
    stats = Counter()
    multiplicity = Counter(row["meshIndex"] for row in directory["instances"])
    for m, row in zip(meshes, directory["windows"], strict=True):
        i = row["meshIndex"]
        original = m.triangles.size*m.indexStride
        plain32 = m.triangles.size*4
        narrow = row["indexStride"] == 2
        zero = m.triangles.size*(2 if row["maxVertex"] <= 65535 else 4)
        zero += -zero % 4
        vertices = sum(attr.nbytes for attr in m.attributes.values())
        wind = wind_evidence(m)
        retain = wind["anySourceMarker"] or wind["referencedPositiveUV1"]
        stats.update(uniqueMeshes=1, uniqueTriangles=len(m.triangles), instances=multiplicity[i],
                     expandedTriangles=multiplicity[i]*len(m.triangles), sourceAttributeBytes=vertices,
                     sourceIndexBytes=original, allUInt32IndexBytes=plain32, indexBytes=row["byteCount"],
                     paddingBytes=row["paddingBytes"], zeroBaseIndexBytes=zero, uint16Meshes=int(narrow),
                     uint32Meshes=int(not narrow), uint16Triangles=len(m.triangles) if narrow else 0,
                     nonzeroOffsets=int(row["indexElementOffset"] != 0),
                     nonzeroBases=int(row["baseVertex"] != 0),
                     baseRequiredFor16=int(narrow and row["maxVertex"] > 65535),
                     windRetainedMeshes=int(retain), windRetainedInstances=multiplicity[i] if retain else 0,
                     windUInt32ClassifierMeshes=int(wind["classifierInputsPresent"]),
                     windUInt32ClassifierInstances=multiplicity[i] if wind["classifierInputsPresent"] else 0,
                     windRetainedSourceIndexBytes=original if retain else 0,
                     windWireIndexBytes=row["byteCount"] if retain else 0,
                     windNarrowWindows=int(retain and narrow),
                     authoredUnsharedIndexBytes=multiplicity[i]*row["byteCount"])
    require(stats["indexBytes"] == directory["payloadBytes"], "Uncharged wire bytes")
    return dict(stats)


def aggregate(models):
    stats = Counter()
    for model in models:
        stats.update(model["counts"])
    source = stats["sourceIndexBytes"]
    old = source+stats["sourceAttributeBytes"]
    wire = stats["indexBytes"]
    require(source and wire and old and stats["uniqueMeshes"] == stats["uint16Meshes"]+stats["uint32Meshes"],
            "Invalid aggregate")
    return dict(stats, modelCount=len(models), sourceStreamBytes=old, savedIndexBytes=source-wire,
                savedVsAllUInt32Bytes=stats["allUInt32IndexBytes"]-wire, savedIndexFraction=(source-wire)/source,
                replacementStreamBytes=stats["sourceAttributeBytes"]+wire, replacementSavingsFraction=(source-wire)/old,
                wirePlusWindSourceStreamBytes=stats["sourceAttributeBytes"]+wire+stats["windRetainedSourceIndexBytes"],
                windSourceOnlyStreamBytes=stats["sourceAttributeBytes"]+wire+stats["windRetainedSourceIndexBytes"]
                                          -stats["windWireIndexBytes"],
                zeroBaseExtraBytes=stats["zeroBaseIndexBytes"]-wire,
                retainedSourcePlusProxyBytes=old+wire, retainedExtraIndexBytes=wire,
                extraVertexBytes=0, primitiveRemapBytes=0, splitInstances=0, changedPrimitiveIds=0,
                directoryBytes=sum(m["manifestBytes"] for m in models))


def tables(models):
    # The size of the offline file does not prove that the host can bind
    # independent subranges of it. Keep conservative per-mesh demand separate.
    baseline = rt_parts.tables(models)["oneLayout"]["slots"]

    def demand(index):
        slots = dict(baseline, index=index)
        excess = {k:n-CAPACITY for k,n in slots.items() if n > CAPACITY}
        return dict(slots=slots, excess=excess, withinCapacity=not excess)
    size = baseline["index"]
    return dict(limitPerTable=CAPACITY, sourceOrMeshReplacement=demand(size), bothMeshIndicesBound=demand(2*size),
                hypotheticalModelArena=demand(len(models)), hypotheticalModelArenaAndSource=demand(size+len(models)),
                runtimeOccupancyVerified=False)


def source(path, ledger):
    require(path.absolute() == INPUT, "Expected the registered VG61b proxy")
    doc, pin = registered(INPUT, ledger, "vg61b-proxy")
    original, original_pin, archive = parents.load_input(SOURCE, ledger)
    expect(doc, schema="RVX.RTParts.v2", generation="vg61b", passed=True, evidenceComplete=True, errors=[],
           inputSha256=original_pin, archiveSha256=original["archiveSha256"], cookerSha256=original["cookerSha256"],
           hardwareRT=False, runtimeQualification=False, performanceQualification=False)
    require(len(doc["models"]) == len(original["models"]) == 12 and set(doc["scenes"]) == set(pages.EXPECTED),
            "Incomplete four-scene reference")
    return doc, pin, original, archive


def open_model(old, item, asset, package):
    # Verify all published sources, bindings, page hashes and the repeated cook.
    # No prior vertex partition or renumbering is used to generate the new IB.
    meshes, rows, v2 = parents.read_asset(item, asset, package)
    expect(old, **{k:item[k] for k in ("scene", "assetId", "meshSha256", "modelSha256", "directorySha256",
                                       "uniqueMeshes", "uniqueTriangles", "pageCount")},
           materialCount=len(item["materials"]), cornersPerLayout=item["uniqueTriangles"]*3,
           attributes=dict(Counter(k for m in meshes for k in m.attributes)))
    page_ids = rt_parts.pages_for(v2, meshes, pages)
    model = pages.model_fields(rt_parts.pinned(item["modelPath"], item["modelSha256"]))
    files = {package/entry["path"]:entry["sha256"] for entry in asset["files"]}
    materials, textures = rt_parts.read_materials(item, model, files, pages)
    expect(old, materialBindingsSha256=digest(json.dumps(materials, sort_keys=True, allow_nan=False).encode()),
           verifiedTextures=textures, requestedUVStreams=rt_parts.requested_uv(meshes, materials, rows))
    expect(old["instances"], logicalInstances=len(rows), expandedTriangles=item["instanceTriangles"])
    return meshes, page_ids, rows, materials


def manifest(source_info, meshes, rows, materials):
    payload = bytearray()
    windows = [append_window(payload, i, mesh) for i,mesh in enumerate(meshes)]
    bindings, _ = instance_bindings(meshes, rows, materials)
    directory = dict(schema="RVX.RTIndexWindows.v1", version=1, byteOrder="little", payloadSha256=digest(payload),
                     payloadBytes=len(payload), source=dict(source_info), windows=windows, instances=bindings)
    return directory, payload


def write_new(path, data):
    with path.open("xb") as stream:
        require(stream.write(data) == len(data), f"Short write: {path.name}")
    return digest(data)


def build_model(root, item, old, package, asset):
    meshes, page_ids, rows, materials = open_model(old, item, asset, package)
    evidence = {k:item[k] for k in ("scene", "assetId", "catalogSha256", "manifestSha256", "modelSha256",
                                   "meshSha256", "instancesSha256", "leavesSha256", "directorySha256", "pagesSha256")}
    evidence.update(materialBindingsSha256=old["materialBindingsSha256"],
                    priorInstanceBindingsSha256=old["instances"]["instanceBindingsSha256"])
    folder = root/item["scene"]/item["assetId"]
    require(folder.resolve() == folder and folder.is_relative_to(root), "Invalid output location")
    folder.mkdir(parents=True, exist_ok=False)
    index_path, table_path = folder/"indices.bin", folder/"manifest.json"
    directory, payload = manifest(evidence, meshes, rows, materials)
    payload_hash = write_new(index_path, payload)
    del payload
    table_hash = write_new(table_path, canonical(directory))
    raw = checked_bytes(table_path, table_hash)
    table = parse(raw)
    require(canonical(directory) == canonical(table), "Published manifest differs from its input")
    physical = checked_bytes(index_path, payload_hash)
    proof = verify_wire(physical, table, meshes, page_ids, rows, materials, expected_source=evidence)
    for record, mesh in zip(proof, meshes, strict=True):
        record["wind"] = wind_evidence(mesh)
    counts = totals(meshes, table)
    expect(counts, uniqueMeshes=item["uniqueMeshes"], uniqueTriangles=item["uniqueTriangles"],
           expandedTriangles=item["instanceTriangles"], instances=item["instances"])
    expect(old["budgets"], originalStreamBytes=counts["sourceIndexBytes"]+counts["sourceAttributeBytes"])
    expect(old["budgets"]["source32"], attributeBytes=counts["sourceAttributeBytes"],
           indexBytes=counts["allUInt32IndexBytes"], parts=counts["uniqueMeshes"])
    require(sum(p["pageCount"] for p in proof) == item["pageCount"], "Uncovered page")
    return dict(**evidence, counts=counts, verifiedWindows=proof,
                indexPath=pages.relative(index_path), indexSha256=payload_hash,
                manifestBytes=len(raw), wireManifestPath=pages.relative(table_path), wireManifestSha256=table_hash,
                bindingSha256=digest(canonical(table["instances"])), replaySha256=digest(canonical(proof)),
                priorSplitInstances=old["instances"]["splitInstances"],
                inheritedClasses=old["instances"]["classes"], priorBakedIndexParts=old["budgets"]["parts16"]["parts"])


def collect(result, path, root):
    result["pythonSourceSha256"] = dependencies()
    ledger = parse(checked_bytes(ROOT/"feature_list.json"))
    doc, pin, original, archive = source(path, ledger)
    result.update(inputPath=pages.relative(INPUT), inputSha256=pin, pagesPath=pages.relative(SOURCE),
                  pagesSha256=doc["inputSha256"], archiveSha256=doc["archiveSha256"],
                  cookerSha256=doc["cookerSha256"], hostSourceSha256={s:pages.file_digest(ROOT/s) for s in HOST})
    for old, item, (name, package, asset, details) in zip(doc["models"], original["models"],
                                                         pages.sources(archive), strict=True):
        expect(item, scene=name, assetId=asset["id"], **details)
        record = build_model(root, item, old, package, asset)
        result["models"].append(record)
        print(name, item["assetId"], record["counts"]["indexBytes"], flush=True)
    for name, n in pages.EXPECTED.items():
        new = [m for m in result["models"] if m["scene"] == name]
        prior = [m for m in doc["models"] if m["scene"] == name]
        require(len(new) == len(prior) == n, "Incomplete model selection")
        expect(doc["scenes"][name], tableDemand=rt_parts.tables(prior))
        result["scenes"][name] = dict(aggregate(new), tableDemand=tables(prior))
    result["totals"] = aggregate(result["models"])
    expect(doc["totals"], uniqueMeshes=result["totals"]["uniqueMeshes"],
           uniqueTriangles=result["totals"]["uniqueTriangles"], instances=result["totals"]["instances"],
           originalStreamBytes=result["totals"]["sourceStreamBytes"])
    # Bind all physical bytes and independently replayed address transcripts in
    # a single immutable manifest. No parent, leaf or attribute copy is needed.
    manifest_path = root/"index.json"
    rows = [{k:m[k] for k in ("scene", "assetId", "indexPath", "indexSha256", "wireManifestPath",
                               "wireManifestSha256", "replaySha256", "bindingSha256")} for m in result["models"]]
    packaged = dict(schema="RVX.RTIndexPackage.v1", version=1, inputSha256=pin, pagesSha256=doc["inputSha256"],
                    archiveSha256=doc["archiveSha256"], models=rows, pythonSourceSha256=result["pythonSourceSha256"],
                    hostSourceSha256=result["hostSourceSha256"])
    package_hash = write_new(manifest_path, canonical(packaged))
    require(parse(checked_bytes(manifest_path, package_hash)) == packaged, "Package manifest changed")
    result.update(packagePath=pages.relative(manifest_path), packageSha256=package_hash,
                  packageManifestBytes=manifest_path.stat().st_size)
    expected_paths = {manifest_path}
    for item in rows:
        for k in ("index", "wireManifest"):
            file = ROOT/item[k+"Path"]
            require(file not in expected_paths and pages.file_digest(file) == item[k+"Sha256"], "Invalid package file")
            expected_paths.add(file)
    require({p for p in root.rglob("*") if p.is_file()} == expected_paths, "Unexpected package contents")
    checked_bytes(INPUT, pin)
    checked_bytes(SOURCE, doc["inputSha256"])
    require(result["hostSourceSha256"] == {s:pages.file_digest(ROOT/s) for s in HOST}, "Changed addressing code")
    require(result["pythonSourceSha256"] == dependencies(), "Changed Python replay implementation")
    result["evidenceComplete"] = result["passed"] = True


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--input", type=Path, required=True)
    parser.add_argument("--root", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    root, output = args.root.absolute(), args.output.absolute()
    require(args.input.absolute() == INPUT and root == STORAGE and output == OUTPUT and HOME.resolve(strict=True)==HOME
            and not any(p.exists() or p.is_symlink() for p in (root, output)), "Expected fresh VG63 wire outputs")
    result = dict(schema="RVX.RTIndexWindowsStudy.v1", passed=False, evidenceComplete=False, errors=[], models=[],
                  scenes={}, root=pages.relative(root), offlineOnly=True, hardwareRT=False, runtimeQualification=False,
                  performanceQualification=False, visualApproval=False, sourceReleaseVerified=False,
                  scope="One aligned model-local index arena. Each source mesh remains a single primitive domain. "
                        "Instance IDs are authored node slots only. Attribute byte offsets reference existing streams. "
                        "The shader address model uses BaseVertex and UInt16 or UInt32. The AS builder computes "
                        "base times position stride and first element times index stride. Registration still needs "
                        "matching physical buffers. ClassifyVegetationWind and direct velocity require the original "
                        "UInt32 index stream and float2 UV1. Counts are offline input checks only. No host wind "
                        "classification, velocity draw, BLAS, TLAS, shader invocation, memory sharing, material "
                        "coverage, runtime table occupancy or timing verified.",
                  budget="Unique index storage includes zero tails. Source bytes use the original cooked widths. "
                         "Replacement is an arithmetic comparison only. It assumes shared attributes and drops "
                         "source indices even where wind requires them. wirePlusWindSourceStreamBytes keeps the "
                         "entire wire plus all conservatively wind-marked source indices. windSourceOnlyStreamBytes "
                         "uses the original layout alone for those meshes and wire indices elsewhere. Retaining L0 "
                         "adds the entire physical index payload. Directory JSON and package manifest are separate. "
                         "Arena slot counts are hypothetical. Each scene has separate tables. No GPU allocation, "
                         "AS memory, staging, retirement or descriptor costs are measured.")
    root.mkdir(exist_ok=False)
    with output.open("x", encoding="utf8") as out:
        try:
            collect(result, args.input, root)
        except pages.ERRORS as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
        json.dump(result, out, indent=2, allow_nan=False)
        out.write("\n")
    if not result["passed"]:
        print(result["errors"])
        raise SystemExit(1)


if __name__ == "__main__":
    main()
