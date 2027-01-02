"""Admit downloaded Poly Haven static glTF packages into the existing catalog v4."""
import argparse
import json
from pathlib import Path
from urllib.parse import unquote

from generate_external_asset_catalog_v4 import (
    CatalogError, asset_content_id, dependency_identity, sha256, sorted_records,
    strict_relative_path,
)

SUPPORTED_EXTENSIONS = {
    "KHR_materials_specular", "KHR_materials_clearcoat", "KHR_materials_transmission",
    "KHR_materials_volume", "KHR_materials_ior", "KHR_materials_emissive_strength",
    "KHR_materials_unlit", "KHR_texture_transform",
}


def validate_model(document, root_relative, files):
    if document.get("asset", {}).get("version") != "2.0":
        raise CatalogError("workshop models require glTF 2.0")
    if document.get("skins") or document.get("animations"):
        raise CatalogError("workshop acquisition currently admits static models only")
    extensions = set(document.get("extensionsRequired", [])) | set(document.get("extensionsUsed", []))
    if extensions - SUPPORTED_EXTENSIONS:
        raise CatalogError("unsupported glTF extensions: " + str(sorted(extensions - SUPPORTED_EXTENSIONS)))
    if not document.get("meshes"):
        raise CatalogError("model has no meshes")
    for mesh in document["meshes"]:
        for primitive in mesh.get("primitives", []):
            if primitive.get("targets") or primitive.get("mode", 4) != 4:
                raise CatalogError("workshop model requires static triangle primitives")
    parent = strict_relative_path(root_relative).parent
    for resource in document.get("buffers", []) + document.get("images", []):
        uri = resource.get("uri")
        if uri is None or uri.startswith("data:"):
            continue
        dependency = (parent / strict_relative_path(unquote(uri))).as_posix()
        if dependency not in files:
            raise CatalogError("glTF dependency missing from verified acquisition: " + dependency)


def generate(root, resolution):
    root = root.resolve(strict=True)
    receipt = json.loads((root / f"acquisition-{resolution}.json").read_text(encoding="utf-8-sig"))
    if (receipt.get("schema"), receipt.get("schemaVersion"), receipt.get("license")) != (
            "RVX.WorkshopAcquisition", 1, "CC0-1.0"):
        raise CatalogError("missing or unsupported acquisition receipt")
    by_asset = {}
    seen = set()
    for record in receipt["files"]:
        relative = strict_relative_path(record["path"]).as_posix()
        path = root.joinpath(relative).resolve(strict=True)
        if not path.is_relative_to(root) or relative in seen:
            raise CatalogError("duplicate or escaping acquisition path")
        seen.add(relative)
        if path.stat().st_size != record["byteCount"] or sha256(path) != record["sha256"]:
            raise CatalogError("downloaded bytes drifted: " + relative)
        by_asset.setdefault(record["assetId"], []).append(record)
    notice = Path(__file__).resolve().parents[2] / "Samples/RenderVerseSamples/AssetRecipes/LICENSE.polyhaven-models-cc0.txt"
    license_path = root / "LICENSE.polyhaven-models-cc0.txt"
    license_bytes = notice.read_bytes()
    if license_path.exists() and license_path.read_bytes() != license_bytes:
        raise CatalogError("existing source license notice differs")
    assets = []
    for item in receipt["assets"]:
        records = by_asset.pop(item["id"], [])
        roots = [r for r in records if r["path"].endswith(".gltf")]
        if len(roots) != 1:
            raise CatalogError("each workshop asset requires exactly one glTF root")
        model = roots[0]
        document = json.loads((root / model["path"]).read_text(encoding="utf-8"))
        validate_model(document, model["path"], {r["path"] for r in records})
        files = sorted_records([{"path":r["path"], "purpose":"runtime-root" if r is model else "runtime-dependency",
            "byteCount":r["byteCount"], "sha256":r["sha256"]} for r in records])
        authors = "; ".join(sorted(item["authors"]))
        assets.append({"id":"workshop-" + item["id"].lower().replace("_", "-"),
            "kind":"model", "path":model["path"], "usagePolicy":"optional-nightly",
            "qualificationEligible":False, "redistributable":True,
            "license":{"spdxId":"CC0-1.0", "file":license_path.name, "coverage":"complete-declared-package"},
            "source":{"name":item["name"],"uri":item["sourceUrl"],"author":authors,"version":item["filesHash"]},
            "attribution":f"Powered by Poly Haven. {item['name']} by {authors}. {item['sourceUrl']}",
            "modificationNotice":"Unmodified official glTF and 2K dependencies; SHA256 verified locally.",
            "contentIdentity":dependency_identity(files),"assetContentId":asset_content_id(files),"files":files})
    if by_asset:
        raise CatalogError("receipt contains undeclared assets")
    output = root / "catalog.json"
    text = json.dumps({"schemaId":"RVX.SampleAssetCatalog","schemaVersion":4,"assets":assets}, indent=2) + "\n"
    if output.exists() and output.read_text(encoding="utf-8") != text:
        raise CatalogError("existing workshop catalog differs; refusing overwrite")
    if not license_path.exists():
        license_path.write_bytes(license_bytes)
    if not output.exists():
        output.write_text(text, encoding="utf-8")
    print(f"Admitted {len(assets)} licensed static glTF packages: {output}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, required=True)
    parser.add_argument("--resolution", choices=("1k", "2k"), default="2k")
    args = parser.parse_args()
    try:
        generate(args.root, args.resolution)
    except (CatalogError, KeyError, ValueError, OSError) as error:
        parser.exit(1, str(error) + "\n")
