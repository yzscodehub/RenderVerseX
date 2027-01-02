#!/usr/bin/env python3
"""Audit Bistro source and Cook products offline. Prints the JSON report to stdout."""

import argparse
from functools import lru_cache
import hashlib
import io
import json
import math
from pathlib import Path, PurePosixPath
import struct
import sys

import numpy as np
from PIL import Image


SPEC_GLOSS = "KHR_materials_pbrSpecularGlossiness"
DDS = "MSFT_texture_dds"
MATERIAL_MAGIC = b"RVX_MATERIAL_ARTIFACT_V2"
MATERIAL_ABI = "RVX_MATERIAL_ARTIFACT_WRITER_ABI_V2"
TEXTURE_SLOTS = {
    0: ("pbrMetallicRoughness", "baseColorTexture", "Color"),
    1: (None, "normalTexture", "Normal"),
    2: ("pbrMetallicRoughness", "metallicRoughnessTexture", "Data"),
    3: (None, "occlusionTexture", "Data"),
    4: (None, "emissiveTexture", "Color"),
}


def require(condition, message):
    if not condition:
        raise ValueError(message)


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def inventory(records):
    result = {record["path"]: record for record in records}
    require(len(result) == len(records), "Duplicate inventory paths")
    return result


def verify_file(root, relative, records):
    name = PurePosixPath(relative)
    require(not name.is_absolute() and name.parts and ".." not in name.parts
            and name.as_posix() == relative and "\\" not in relative and ":" not in relative,
            f"Noncanonical inventory path {relative}")
    path = (root / relative).resolve(strict=True)
    require(path.is_relative_to(root.resolve()) and path.is_file(), f"Invalid package member {path}")
    require(relative in records, f"File absent from inventory {relative}")
    record = records[relative]
    require(path.stat().st_size == record.get("byteCount", record.get("bytes"))
            and digest(path) == record["sha256"], f"SHA-256 or size mismatch for {path}")
    return path


def catalog_asset(catalog_path, asset_id):
    doc = json.loads(catalog_path.read_bytes())
    require(doc["schemaId"] == "RVX.SampleAssetCatalog" and doc["schemaVersion"] == 4,
            f"Expected v4 sample catalog {catalog_path}")
    assets = [asset for asset in doc["assets"] if asset["id"] == asset_id]
    require(len(assets) == 1, f"Expected one {asset_id} catalog entry")
    return assets[0]


def read_srgb(rgb):
    return np.where(rgb <= .04045, rgb / 12.92, ((rgb + .055) / 1.055) ** 2.4)


def write_srgb(rgb):
    rgb = np.clip(rgb, 0, 1)
    return np.where(rgb <= .0031308, rgb * 12.92, 1.055 * rgb ** (1 / 2.4) - .055)


def expected_pbr(diffuse, specular, gloss):
    """Inputs are linear. Uses dielectric F0 0.04 and the Khronos quadratic fit."""
    f0 = .04
    weights = np.array([.299, .587, .114])
    diffuse_energy = np.sqrt(np.sum(diffuse[..., :3] ** 2 * weights, axis=-1, keepdims=True))
    specular_energy = np.sqrt(np.sum(specular ** 2 * weights, axis=-1, keepdims=True))
    non_specular = 1 - np.max(specular, axis=-1, keepdims=True)
    b = diffuse_energy * non_specular / (1 - f0) + specular_energy - 2 * f0
    c = f0 - specular_energy
    metallic = np.clip((np.sqrt(np.maximum(b * b - 4 * f0 * c, 0)) - b) / (2 * f0), 0, 1)
    metallic = np.where(specular_energy < f0, 0, metallic)
    from_diffuse = diffuse[..., :3] * non_specular / ((1 - f0) * np.maximum(1 - metallic, 1e-6))
    from_specular = (specular - f0 * (1 - metallic)) / np.maximum(metallic, 1e-6)
    base = np.clip(from_diffuse * (1 - metallic ** 2) + from_specular * metallic ** 2, 0, 1)
    return np.concatenate((base, diffuse[..., 3:4]), axis=-1), metallic, np.clip(1 - gloss, 0, 1)


def texture_uri(doc, info, original=False):
    texture = doc["textures"][info["index"]]
    if original:
        texture = texture.get("extensions", {}).get(DDS, texture)
    return doc["images"][texture["source"]]["uri"]


def stats(values):
    return {"min": float(np.min(values)), "max": float(np.max(values)),
            "mean": float(np.mean(values)), "zeroFraction": float(np.mean(values == 0))}


def material_metadata(data):
    """Read the subset used by this audit from CookedMaterialArtifact V2."""
    require(data.startswith(MATERIAL_MAGIC), "Unsupported cooked material magic")
    version, size, checksum = struct.unpack_from("<IQ32s", data, len(MATERIAL_MAGIC))
    payload = data[len(MATERIAL_MAGIC) + struct.calcsize("<IQ32s"):]
    require(version == 2 and len(payload) == size and hashlib.sha256(payload).digest() == checksum,
            "Invalid cooked material envelope")
    stream = io.BytesIO(payload)

    def read(fmt):
        return struct.unpack("<" + fmt, stream.read(struct.calcsize("<" + fmt)))

    def string():
        length, = read("I")
        require(length <= len(payload) - stream.tell(), "Invalid cooked material string size")
        return stream.read(length).decode("utf-8")

    require(string() == MATERIAL_ABI, "Unsupported cooked material writer ABI")
    logical_id = string()
    read("6BIQ")  # Static descriptor through feature mask.
    string()  # Program family.
    read("2Q")  # Parameter layout and permutation.
    base_color = read("4f")
    metallic, roughness, normal_scale = read("3f")
    read("12fIBfBB14f")  # Remaining V2 material parameters.
    count, = read("I")
    require(count <= 128, "Invalid cooked texture binding count")
    bindings = {}
    for _ in range(count):
        slot, = read("B")
        path = string()
        checksum, usage, srgb = read("32sBB")
        read("BB5f4B")  # Fallback, UV set and transform, sampler state.
        require(slot not in bindings and usage in (0, 1, 2) and srgb in (0, 1),
                "Invalid cooked texture binding")
        bindings[slot] = {"relativePath": path, "sha256": checksum.hex(),
                          "usage": ("Color", "Normal", "Data")[usage], "srgb": bool(srgb)}
    read("32s")  # Dependency digest. The audit also verifies each texture SHA.
    require(not stream.read(), "Unexpected bytes after cooked material")
    return logical_id, {"baseColorFactor": base_color, "metallicFactor": metallic,
                        "roughnessFactor": roughness, "normalScale": normal_scale}, bindings


def texture_metadata(path):
    with path.open("rb") as stream:
        require(stream.readline(128) == b"RVX_TEXTURE_PREBAKE_V1\n", f"Unexpected texture magic {path}")
        header = {}
        for _ in range(32):
            line = stream.readline(1024)
            if line == b"RVX_TEXTURE_DATA_BEGIN\n":
                end = stream.tell() + int(header["dataSize"])
                require(end <= path.stat().st_size, f"Truncated payload {path}")
                stream.seek(end)
                require(stream.read(32) == b"\nRVX_TEXTURE_PREBAKE_END\n", f"Invalid payload end {path}")
                return {"format": header["format"], "usage": header["usage"],
                        "srgb": bool(int(header["srgb"])), "width": int(header["width"]),
                        "height": int(header["height"]), "mipLevels": int(header["mipLevels"])}
            key, value = line.decode("utf-8").strip().split("=", 1)
            require(key not in header, f"Duplicate metadata {key} in {path}")
            header[key] = value
    raise ValueError(f"Missing texture payload {path}")


def audit(acquisition, adapted, cooked, adaptation_report):
    acq_path = acquisition / "acquisition.json"
    acq = json.loads(acq_path.read_bytes())
    acq_records = inventory(acq["files"])
    source_model = verify_file(acquisition, "Bistro/bistro.gltf", acq_records)
    source_catalog = adapted / "catalog.json"
    source_asset = catalog_asset(source_catalog, "bistro-source")
    adapted_records = inventory(source_asset["files"])
    adapted_model = verify_file(adapted, source_asset["path"], adapted_records)
    cooked_catalog = cooked / "catalog.json"
    cooked_asset = catalog_asset(cooked_catalog, "bistro-v1")
    cooked_records = inventory(cooked_asset["files"])
    manifest = verify_file(cooked, cooked_asset["cook"]["manifestPath"], cooked_records)
    cook_lines = manifest.read_text(encoding="utf-8").splitlines()
    require(cook_lines[0] == "RVX_COOK_MANIFEST_V2", "Unsupported Cook manifest")
    cook_entry = dict(line.split("=", 1) for line in cook_lines[1:] if "=" in line)
    require(str(cook_entry["entry.0.source.sha256"]) == digest(adapted_model),
            "Cook manifest does not bind the adapted model")
    cook_deps = {
        cook_entry[f"entry.0.sourceDependency.{i}.path"]:
            cook_entry[f"entry.0.sourceDependency.{i}.sha256"]
        for i in range(int(cook_entry["entry.0.sourceDependencyCount"]))
    }
    adaptation = json.loads(adaptation_report.read_bytes())
    require(adaptation["originalCommit"] == acq["commit"]
            and adaptation["originalGltfSha256"] == digest(source_model)
            and adaptation["contentIdentity"] == source_asset["contentIdentity"]
            and cooked_asset["cook"]["sourceContentIdentity"] == source_asset["contentIdentity"],
            "Acquisition, adaptation and Cook source identities differ")
    original = json.loads(source_model.read_bytes())
    converted = json.loads(adapted_model.read_bytes())
    require(len(original["materials"]) == len(converted["materials"]), "Material inventory changed")
    limit = int(adaptation["maxTextureSize"])
    require(limit > 0, "Invalid adaptation texture limit")

    @lru_cache(maxsize=6)
    def original_pixels(uri):
        path = verify_file(acquisition, "Bistro/" + uri, acq_records)
        with path.open("rb") as header:
            data = header.read(148)
        require(data[:4] == b"DDS " and len(data) >= 128, f"Invalid DDS header {uri}")
        fourcc = data[84:88]
        format_id = struct.unpack_from("<I", data, 128)[0] if fourcc == b"DX10" else None
        with Image.open(path) as image:
            rgba = image.convert("RGBA")
        alpha = stats(np.asarray(rgba)[..., 3])
        rgba.thumbnail((limit, limit), Image.Resampling.LANCZOS)
        return rgba, {"path": uri, "sha256": acq_records["Bistro/" + uri]["sha256"],
                      "fourCC": fourcc.decode("ascii", errors="replace"), "dxgiFormat": format_id,
                      "decodedAlphaByte": alpha}

    @lru_cache(maxsize=6)
    def adapted_pixels(uri):
        path = verify_file(adapted, uri, adapted_records)
        require(cook_deps.get(uri) == adapted_records[uri]["sha256"],
                f"Cook manifest dependency mismatch for {uri}")
        with Image.open(path) as image:
            return np.asarray(image.convert("RGBA"))

    @lru_cache(maxsize=None)
    def baked_texture(name):
        path = verify_file(cooked, name, cooked_records)
        return {"path": name, "sha256": cooked_records[name]["sha256"], **texture_metadata(path)}

    material_root = str(PurePosixPath(cooked_asset["path"]).with_suffix(".rvdeps"))
    rows = []
    for index, (source, dest) in enumerate(zip(original["materials"], converted["materials"])):
        require(source.get("name") == dest.get("name"), f"Material identity changed at {index}")
        pbr = dest.get("pbrMetallicRoughness", {})
        row = {"index": index, "name": dest.get("name"), "issues": []}
        issues = row["issues"]
        if any(source.get(key, default) != dest.get(key, default) for key, default in
               (("alphaMode", "OPAQUE"), ("alphaCutoff", .5), ("doubleSided", False))):
            issues.append("alpha_or_sidedness_changed")
        specgloss = source.get("extensions", {}).get(SPEC_GLOSS)
        if specgloss is not None:
            require(SPEC_GLOSS not in dest.get("extensions", {}), f"Unconverted material {index}")
            diffuse_ref = specgloss.get("diffuseTexture")
            spec_ref = specgloss.get("specularGlossinessTexture")
            factor = float(specgloss.get("glossinessFactor", 1))
            diffuse_factor = np.asarray(specgloss.get("diffuseFactor", [1] * 4))
            specular_factor = np.asarray(specgloss.get("specularFactor", [1] * 3))
            row["sourceGlossinessFactor"] = factor
            if diffuse_ref or spec_ref:
                inputs = [original_pixels(texture_uri(original, ref, True))[0]
                          for ref in (diffuse_ref, spec_ref) if ref]
                size = (max(image.width for image in inputs), max(image.height for image in inputs))

                def pixels(ref):
                    if ref is None:
                        return np.ones((size[1], size[0], 4))
                    image = original_pixels(texture_uri(original, ref, True))[0]
                    if image.size != size:
                        image = image.resize(size, Image.Resampling.LANCZOS)
                    return np.asarray(image, dtype=float) / 255

                diffuse, spec = pixels(diffuse_ref), pixels(spec_ref)
                row["sourceGlossinessTexture"] = (
                    original_pixels(texture_uri(original, spec_ref, True))[1] if spec_ref else None)
                row["sampledGlossinessAlpha"] = stats(spec[..., 3])
                diffuse[..., :3] = read_srgb(diffuse[..., :3])
                base, metal, rough = expected_pbr(
                    diffuse * diffuse_factor, read_srgb(spec[..., :3]) * specular_factor,
                    spec[..., 3:4] * factor)
                base[..., :3] = write_srgb(base[..., :3])
                expected = {"baseColorTexture": base, "metallicRoughnessTexture":
                            np.concatenate((np.ones_like(rough), rough, metal), axis=-1)}
                for slot, image in expected.items():
                    actual = adapted_pixels(texture_uri(converted, pbr[slot]))
                    require(actual.shape == (*image.shape[:2], 4), f"Texture extent mismatch at {index}")
                    expected_bytes = np.rint(image * 255).astype(np.int16)
                    delta = int(np.max(np.abs(actual[..., :image.shape[2]] - expected_bytes)))
                    row[slot + "MaxByteError"] = delta
                    if delta > 1:  # allow floor/round and float32 tie differences
                        issues.append(slot + "_conversion_mismatch")
                row["expectedLinearRoughness"] = stats(rough)
            else:
                base, metal, rough = expected_pbr(diffuse_factor, specular_factor, factor)
                if not (np.allclose(base, pbr["baseColorFactor"], atol=1e-6, rtol=0)
                        and math.isclose(metal.item(), pbr["metallicFactor"], abs_tol=1e-6)
                        and math.isclose(rough.item(), pbr["roughnessFactor"], abs_tol=1e-6)):
                    issues.append("pbr_factor_conversion_mismatch")
                row["expectedLinearRoughness"] = stats(rough)
        roughness = pbr.get("roughnessFactor", 1.0)
        if "metallicRoughnessTexture" in pbr:
            uri = texture_uri(converted, pbr["metallicRoughnessTexture"])
            roughness = adapted_pixels(uri)[..., 1] * (roughness / 255)
            row["adaptedRoughnessTexture"] = {"path": uri, "sha256": adapted_records[uri]["sha256"]}
        row["effectiveAdaptedRoughness"] = stats(roughness)
        normal = dest.get("normalTexture")
        if normal:
            uri = texture_uri(converted, normal)
            pixels = adapted_pixels(uri)
            original_normal = source.get("normalTexture")
            if original_normal:
                source_uri = texture_uri(original, original_normal, True)
                expected, identity = original_pixels(source_uri)
                if not np.array_equal(pixels, np.asarray(expected)):
                    issues.append("normal_texture_resample_mismatch")
                row["originalNormalTexture"] = identity
            row["adaptedNormalTexture"] = {"path": uri, "sha256": adapted_records[uri]["sha256"],
                                           "blueByte": stats(pixels[..., 2])}
        name = f"{material_root}/material_{index}.rvmat"
        cooked_material = verify_file(cooked, name, cooked_records)
        logical_id, factors, bindings = material_metadata(cooked_material.read_bytes())
        require(logical_id == f"{source_asset['path']}#material_{index}", f"Cooked material index mismatch {name}")
        row["cookedMaterial"] = {"path": name, "sha256": cooked_records[name]["sha256"],
                                 "factors": factors, "textures": {}}
        for key, default in (("baseColorFactor", [1] * 4), ("metallicFactor", 1), ("roughnessFactor", 1)):
            if not np.allclose(factors[key], pbr.get(key, default), atol=1e-6, rtol=0):
                issues.append("cooked_" + key + "_mismatch")
        if not math.isclose(factors["normalScale"], (normal or {}).get("scale", 1), abs_tol=1e-6):
            issues.append("cooked_normalScale_mismatch")
        for slot, (parent, key, usage) in TEXTURE_SLOTS.items():
            info = (dest.get(parent, {}) if parent else dest).get(key)
            binding = bindings.get(slot)
            if bool(info) != bool(binding):
                issues.append("cooked_" + key + "_presence_mismatch")
            if not binding:
                continue
            baked = baked_texture(material_root + "/" + binding["relativePath"])
            require(baked["sha256"] == binding["sha256"], f"Material dependency hash mismatch {name}")
            if (binding["usage"], baked["usage"], binding["srgb"], baked["srgb"]) != (
                    usage, usage, usage == "Color", usage == "Color"):
                issues.append("cooked_" + key + "_color_space_mismatch")
            row["cookedMaterial"]["textures"][key] = baked
        rows.append(row)
    zero = [row["index"] for row in rows if row["effectiveAdaptedRoughness"]["max"] == 0]
    exact_source = [row["index"] for row in rows if row["index"] in zero
                    and row.get("expectedLinearRoughness", {}).get("max") == 0]
    return {"schema": "RVX.BistroMaterialAudit", "schemaVersion": 1,
            "inputs": {str(path): digest(path) for path in
                       (acq_path, source_model, source_catalog, adapted_model,
                        adaptation_report, cooked_catalog, manifest)},
            "summary": {"materials": len(rows), "zeroRoughnessIndices": zero,
                        "zeroRoughnessFromSaturatedSourceGlossIndices": exact_source,
                        "materialsWithIssues": sum(bool(row["issues"]) for row in rows),
                        "bc5NormalBindings": sum(
                            row["cookedMaterial"]["textures"].get("normalTexture", {}).get("format") == "BC5"
                            for row in rows)},
            "materials": rows}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("acquisition", "adapted", "cooked"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--adaptation-report", type=Path)
    args = parser.parse_args()
    try:
        report = audit(args.acquisition, args.adapted, args.cooked,
                       args.adaptation_report or args.adapted.with_suffix(".adaptation.json"))
    except (OSError, ValueError, KeyError, IndexError, struct.error) as error:
        parser.exit(2, f"{error}\n")
    json.dump(report, sys.stdout, indent=2, allow_nan=False)
    print()
    return int(report["summary"]["materialsWithIssues"] != 0)


if __name__ == "__main__":
    sys.exit(main())
