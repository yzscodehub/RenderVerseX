"""Adapt the pinned NVIDIA RTXGI Bistro glTF for RVXCook."""
import argparse
from functools import lru_cache
import hashlib
import json
from pathlib import Path, PurePosixPath
import shutil

import numpy as np
from PIL import Image

from generate_external_asset_catalog_v4 import asset_content_id, dependency_identity, sorted_records

SPEC_GLOSS = "KHR_materials_pbrSpecularGlossiness"
DDS = "MSFT_texture_dds"
REVISION = "6c3caa658d419a00866fcf6b387b0140c1950e17"
ORCA = "https://developer.nvidia.com/orca/amazon-lumberyard-bistro"
SOURCE = "https://github.com/NVIDIA-RTX/RTXGI-Assets/tree/" + REVISION + "/Bistro"
NOTICE = "DDS textures decoded to PNG and capped at {limit}px; specular/glossiness converted to metallic/roughness. Geometry, transforms, UV sets, alpha modes and transmission preserved. Invalid authored tangents restored with adjacent UV derivatives where available and an orthogonal fallback for degenerate UVs."


def write_json(path, value):
    path.write_bytes((json.dumps(value, ensure_ascii=False, allow_nan=False, separators=(",", ":")) + "\n").encode("utf-8"))


def blob_sha256(path):
    with path.open("rb") as file:
        return hashlib.file_digest(file, "sha256").hexdigest()


def relative_path(uri):
    path = PurePosixPath(uri)
    if not uri or path.is_absolute() or "\\" in uri or ":" in uri or ".." in path.parts or path.as_posix() != uri:
        raise ValueError(f"Unexpected dependency URI {uri!r}")
    return path


def srgb_to_linear(rgb):
    return np.where(rgb <= 0.04045, rgb / 12.92, ((rgb + 0.055) / 1.055) ** 2.4)


def linear_to_srgb(rgb):
    rgb = np.clip(rgb, 0.0, 1.0)
    return np.where(rgb <= 0.0031308, rgb * 12.92, 1.055 * rgb ** (1.0 / 2.4) - 0.055)


def convert_spec_gloss(diffuse, specular, gloss):
    # Khronos' reference specular/glossiness-to-metallic/roughness approximation.
    f0 = 0.04
    epsilon = 1.0e-6
    weights = np.array([0.299, 0.587, 0.114], dtype=np.float32)
    diffuse_brightness = np.sqrt(np.sum(np.square(diffuse[..., :3]) * weights, axis=-1))
    specular_brightness = np.sqrt(np.sum(np.square(specular) * weights, axis=-1))
    one_minus_specular = 1.0 - np.max(specular, axis=-1)
    b = diffuse_brightness * one_minus_specular / (1.0 - f0) + specular_brightness - 2.0 * f0
    c = f0 - specular_brightness
    metallic = np.clip((-b + np.sqrt(np.maximum(b * b - 4.0 * f0 * c, 0))) / (2.0 * f0), 0.0, 1.0)
    metallic = np.where(specular_brightness < f0, 0.0, metallic)[..., None]
    base_diffuse = diffuse[..., :3] * ((one_minus_specular[..., None] / (1.0 - f0)) / np.maximum(1.0 - metallic, epsilon))
    base_specular = (specular - f0 * (1.0 - metallic)) / np.maximum(metallic, epsilon)
    weight = metallic * metallic
    base_rgb = np.clip(base_diffuse * (1.0 - weight) + base_specular * weight, 0.0, 1.0)
    return np.concatenate([base_rgb, diffuse[..., 3:4]], axis=-1), metallic, np.clip(1.0 - gloss, 0.0, 1.0)


def repair_tangents(doc, output):
    if len(doc["buffers"]) != 1:
        raise ValueError("Expected Bistro's single geometry buffer")
    data = np.memmap(output / relative_path(doc["buffers"][0]["uri"]), mode="r+")
    dims = {"SCALAR": 1, "VEC2": 2, "VEC3": 3, "VEC4": 4}
    encodings = {5126: "<f4", 5125: "<u4", 5123: "<u2", 5121: "u1"}

    def values(index):
        a = doc["accessors"][index]
        view = doc["bufferViews"][a["bufferView"]]
        size = dims[a["type"]]
        dtype = np.dtype(encodings[a["componentType"]])
        if view["buffer"] != 0 or "sparse" in a:
            raise ValueError("Unexpected tangent repair accessor format")
        return np.ndarray((a["count"], size), dtype=dtype, buffer=data,
                          offset=a.get("byteOffset", 0) + view.get("byteOffset", 0),
                          strides=(view.get("byteStride", size * dtype.itemsize), dtype.itemsize))

    counts = {"invalid": 0, "neighborUV": 0, "orthogonalFallback": 0}
    for mesh in doc["meshes"]:
        for primitive in mesh["primitives"]:
            attrib = primitive["attributes"]
            if "TANGENT" not in attrib:
                continue
            tangent = values(attrib["TANGENT"])
            norm_squared = np.sum(tangent[:, :3] ** 2, axis=1)
            invalid = (~np.isfinite(tangent).all(axis=1) | ~np.isfinite(norm_squared) |
                       (norm_squared <= 1.0e-8) | (np.abs(np.abs(tangent[:, 3]) - 1) > 1.0e-4))
            if not invalid.any():
                continue

            # Accumulate valid neighboring derivatives only for the tangent
            # vertices that failed RVX's original finite/direction/W contract.
            vertices = np.flatnonzero(invalid)
            pos = values(attrib["POSITION"]).astype(np.float64)
            uv = values(attrib["TEXCOORD_0"]).astype(np.float64)
            indices = values(primitive["indices"]).reshape(-1, 3)
            indices = indices[invalid[indices].any(axis=1)]
            uvab = uv[indices[:, 1]] - uv[indices[:, 0]]
            uvac = uv[indices[:, 2]] - uv[indices[:, 0]]
            determinant = uvab[:, 0] * uvac[:, 1] - uvab[:, 1] * uvac[:, 0]
            usable = np.abs(determinant) > 1.0e-16
            indices, uvab, uvac, determinant = (value[usable] for value in (indices, uvab, uvac, determinant))
            ab = pos[indices[:, 1]] - pos[indices[:, 0]]
            ac = pos[indices[:, 2]] - pos[indices[:, 0]]
            du = (ab * uvac[:, 1:2] - ac * uvab[:, 1:2]) / determinant[:, None]
            dv = (ac * uvab[:, :1] - ab * uvac[:, :1]) / determinant[:, None]
            sum_u = np.zeros_like(pos)
            sum_v = np.zeros_like(pos)
            for column in indices.T:
                selected = invalid[column]
                np.add.at(sum_u, column[selected], du[selected])
                np.add.at(sum_v, column[selected], dv[selected])

            normals = values(attrib["NORMAL"])[vertices].astype(np.float64)
            lengths = np.linalg.norm(normals, axis=1)
            if not np.isfinite(lengths).all() or (lengths <= 1.0e-4).any():
                raise ValueError(f"Invalid normal adjacent to a tangent in {mesh.get('name')}")
            normals /= lengths[:, None]
            directions = sum_u[vertices]
            directions -= normals * np.sum(normals * directions, axis=1, keepdims=True)
            lengths = np.linalg.norm(directions, axis=1)
            fallback = ~np.isfinite(lengths) | (lengths <= 1.0e-8)
            reference = np.eye(3)[np.argmin(np.abs(normals[fallback]), axis=1)]
            directions[fallback] = np.cross(reference, normals[fallback])
            directions /= np.linalg.norm(directions, axis=1, keepdims=True)
            w = np.where(np.sum(np.cross(normals, directions) * sum_v[vertices], axis=1) < 0, -1.0, 1.0)
            w[fallback] = 1.0
            tangent[vertices, :3] = directions
            tangent[vertices, 3] = w
            counts["invalid"] += int(len(vertices))
            counts["orthogonalFallback"] += int(fallback.sum())
            counts["neighborUV"] += int((~fallback).sum())
    data.flush()
    return counts


def adapt(acquisition: Path, output: Path, limit: int) -> None:
    if limit < 1:
        raise ValueError("--max-texture-size must be positive")
    if output.exists():
        raise ValueError(f"Destination already exists: {output}")
    content = json.loads((acquisition / "acquisition.json").read_bytes())
    if content["commit"] != REVISION:
        raise ValueError("The download uses an unexpected commit")
    verified = {entry["path"]: entry["sha256"] for entry in content["files"]}
    source = acquisition / "Bistro"
    original = source / "bistro.gltf"
    if verified["Bistro/bistro.gltf"] != blob_sha256(original):
        raise ValueError("The original manifest changed after acquisition")
    doc = json.loads(original.read_bytes())
    uris = []
    for texture in doc["textures"]:
        idx = texture.get("extensions", {}).get(DDS, {}).get("source", texture["source"])
        uri = relative_path(doc["images"][idx]["uri"])
        if uri.suffix.lower() != ".dds":
            raise ValueError(f"Unexpected image encoding {uri}")
        uris.append(uri)

    output.mkdir(parents=True)
    (output / "textures").mkdir()
    doc["images"] = []
    written = {}
    decisions = []

    @lru_cache(maxsize=8)
    def load_image(index):
        uri = uris[index]
        path = source / uri
        if verified[f"Bistro/{uri}"] != blob_sha256(path):
            raise ValueError(f"Acquisition hash mismatch: {path}")
        with Image.open(path) as src:
            image = src.convert("RGBA")
        image.thumbnail((limit, limit), Image.Resampling.LANCZOS)
        return image

    def save_image(label, image):
        uri = f"textures/{label}.png"
        image.save(output / uri, format="PNG", compress_level=3)
        idx = len(doc["images"])
        doc["images"].append({"uri": uri})
        return idx

    def add_map(label, image, info):
        index = len(doc["textures"])
        texture = {"source": save_image(label, image)}
        old_texture = doc["textures"][info["index"]]
        if "sampler" in old_texture:
            texture["sampler"] = old_texture["sampler"]
        doc["textures"].append(texture)
        return {**info, "index": index}

    for index, material in enumerate(doc["materials"]):
        ext = material.get("extensions", {})
        sg = ext.pop(SPEC_GLOSS, None)
        if not ext:
            material.pop("extensions", None)
        if sg is None:
            continue
        if "pbrMetallicRoughness" in material:
            raise ValueError(f"Unexpected coexisting PBR definitions: {material.get('name')}")
        df = sg.get("diffuseTexture")
        sp = sg.get("specularGlossinessTexture")
        if df and sp:
            a = doc["textures"][df["index"]]
            b = doc["textures"][sp["index"]]
            if ({k: v for k, v in df.items() if k != "index"} !=
                {k: v for k, v in sp.items() if k != "index"} or a.get("sampler") != b.get("sampler")):
                raise ValueError(f"Cannot combine textures with different sample coordinates: {material.get('name')}")
        diffuse_factor = np.array(sg.get("diffuseFactor", [1.0] * 4), dtype=np.float32)
        specular_factor = np.array(sg.get("specularFactor", [1.0] * 3), dtype=np.float32)
        gloss_factor = np.float32(sg.get("glossinessFactor", 1.0))
        if not (df or sp):
            base, metal, rough = convert_spec_gloss(diffuse_factor, specular_factor, gloss_factor)
            pbr = {"baseColorFactor": base.tolist(), "metallicFactor": float(metal.item()), "roughnessFactor": float(rough.item())}
        else:
            maps = [load_image(ref["index"]) for ref in (df, sp) if ref]
            width, height = (max(image.size[i] for image in maps) for i in (0, 1))
            def pixels(info):
                if not info:
                    return np.ones((height, width, 4), dtype=np.float32)
                im = load_image(info["index"])
                if im.size != (width, height):
                    im = im.resize((width, height), Image.Resampling.LANCZOS)
                return np.asarray(im, dtype=np.float32) / 255.0
            diffuse = pixels(df)
            diffuse[..., :3] = srgb_to_linear(diffuse[..., :3])
            diffuse *= diffuse_factor
            original_spec = pixels(sp)
            specular = srgb_to_linear(original_spec[..., :3]) * specular_factor
            gloss = original_spec[..., 3:4] * gloss_factor
            base, metal, rough = convert_spec_gloss(diffuse, specular, gloss)
            base[..., :3] = linear_to_srgb(base[..., :3])
            base_pixels = np.rint(base * 255).astype(np.uint8)
            mr = np.concatenate([np.ones_like(metal), rough, metal], axis=-1)
            mr_pixels = np.rint(mr * 255).astype(np.uint8)
            prefix = f"mat-{index:03d}"
            pbr = {
                "baseColorTexture": add_map(prefix + "-base", Image.fromarray(base_pixels), df or sp),
                "metallicRoughnessTexture": add_map(prefix + "-mr", Image.fromarray(mr_pixels), sp or df),
                "metallicFactor": 1.0,
                "roughnessFactor": 1.0,
            }
        material["pbrMetallicRoughness"] = pbr
        decisions.append({"index": index, "name": material.get("name"), "sourceSpecGloss": sg})
        if len(decisions) % 25 == 0:
            print("Converted", len(decisions), "materials", flush=True)

    def collect_texture_infos(obj):
        if isinstance(obj, dict):
            for name, value in obj.items():
                if name.endswith("Texture") and isinstance(value, dict) and "index" in value:
                    yield value
                yield from collect_texture_infos(value)
        elif isinstance(obj, list):
            for value in obj:
                yield from collect_texture_infos(value)

    infos = list(collect_texture_infos(doc["materials"]))
    static = sorted({info["index"] for info in infos if info["index"] < len(uris)})
    for index in static:
        texture = doc["textures"][index]
        texture.pop("extensions", None)
        uri = uris[index]
        if uri not in written:
            written[uri] = save_image(f"tex-{index:03d}", load_image(index))
        texture["source"] = written[uri]

    keep = sorted({entry["index"] for entry in infos})
    remap = {idx: new for new, idx in enumerate(keep)}
    doc["textures"] = [doc["textures"][idx] for idx in keep]
    for entry in infos:
        entry["index"] = remap[entry["index"]]

    for key in ("extensionsUsed", "extensionsRequired"):
        if key in doc:
            doc[key] = [e for e in doc[key] if e not in (SPEC_GLOSS, DDS)]
            if not doc[key]:
                doc.pop(key)
    for buffer in doc["buffers"]:
        uri = relative_path(buffer["uri"])
        source_buffer = source / uri
        if verified[f"Bistro/{uri}"] != blob_sha256(source_buffer):
            raise ValueError(f"Acquisition hash mismatch: {source_buffer}")
        destination = output / uri
        destination.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source_buffer, destination)

    tangent_repair = repair_tangents(doc, output)
    runtime = ["bistro.gltf", *(buffer["uri"] for buffer in doc["buffers"]),
               *(image["uri"] for image in doc["images"])]
    write_json(output / "bistro.gltf", doc)
    license_text = (
        "Amazon Lumberyard Bistro by Amazon Lumberyard, donated to NVIDIA ORCA.\n"
        f"Authoritative asset and license listing: {ORCA}\n"
        "Creative Commons Attribution 4.0 International (CC-BY-4.0):\n"
        "https://creativecommons.org/licenses/by/4.0/legalcode\n"
        f"NVIDIA RTXGI glTF source: {SOURCE}\n"
        f"Modifications: {NOTICE.format(limit=limit)}\n"
    )
    (output / "LICENSE.txt").write_bytes(license_text.encode())
    records = sorted_records([
        {"path": name, "purpose": "runtime-root" if name == "bistro.gltf" else
            "license" if name == "LICENSE.txt" else "runtime-dependency",
         "byteCount": (output / name).stat().st_size, "sha256": blob_sha256(output / name)}
        for name in [*runtime, "LICENSE.txt"]
    ])
    asset = {
        "id": "bistro-source", "kind": "model", "path": "bistro.gltf", "usagePolicy": "optional-nightly",
        "qualificationEligible": False, "redistributable": True,
        "license": {"spdxId": "CC-BY-4.0", "file": "LICENSE.txt", "coverage": "complete-declared-package"},
        "source": {"name": "Amazon Lumberyard Bistro", "uri": SOURCE, "author": "Amazon Lumberyard", "version": REVISION},
        "attribution": "Amazon Lumberyard Bistro, Open Research Content Archive (ORCA), NVIDIA. CC BY 4.0.",
        "modificationNotice": NOTICE.format(limit=limit),
        "files": records, "assetContentId": asset_content_id(records), "contentIdentity": dependency_identity(records),
    }
    write_json(output / "catalog.json", {"schemaId": "RVX.SampleAssetCatalog", "schemaVersion": 4, "assets": [asset]})
    write_json(output.with_suffix(".adaptation.json"), {
        "originalCommit": REVISION, "originalGltfSha256": verified["Bistro/bistro.gltf"], "maxTextureSize": limit,
        "specGlossMaterials": decisions, "outputTextures": len(doc["textures"]), "outputImages": len(doc["images"]),
        "contentIdentity": asset["contentIdentity"], "tangentRepair": tangent_repair,
    })
    print(output, asset["contentIdentity"], flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--acquisition", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--max-texture-size", type=int, default=1024)
    args = parser.parse_args()
    adapt(args.acquisition, args.output, args.max_texture_size)
