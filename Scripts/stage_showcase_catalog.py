"""Join desktop gallery metadata with the Sample host's registered defaults."""
import argparse
import json
from pathlib import Path
import re


SHOWCASE_PACKAGES = {
    "bistro-showcase": "BistroCooked",
    "authored-living-room": "AuthoredLivingRoomCooked",
    "roadside-station": "RoadsideStationCooked",
    "rainfall-gorge": "RainfallGorgeCooked",
}
VALIDATION_SAMPLES = {"render-quality-lab", "scene-lifecycle", "physics-sandbox", "animation-character"}
LAB_ROUTES = {
    "northline-clearcoat": ("roadside-station", "detail"),
    "bistro-glass": ("bistro-showcase", "street"),
    "bistro-lighting": ("bistro-showcase", "interior"),
    "room-gi": ("authored-living-room", "hero"),
    "gorge-shore": ("rainfall-gorge", "shore"),
    "gorge-cascade": ("rainfall-gorge", "cascade"),
}


def require(condition, message):
    if not condition:
        raise ValueError(message)


def token(value, label):
    require(isinstance(value, str) and re.fullmatch(r"[a-z0-9][a-z0-9-]{0,79}", value),
            f"Invalid {label}: {value!r}")
    return value


def index_entries(document, schema, key):
    require(isinstance(document, dict) and document.get("schema") == schema and
            type(document.get("schemaVersion")) is int and document["schemaVersion"] == 1,
            f"Expected {schema} version 1")
    entries = document.get(key)
    require(isinstance(entries, list) and entries, f"Missing {key}")
    return by_id(entries, key)


def by_id(entries, label):
    indexed = {}
    for entry in entries:
        require(isinstance(entry, dict), f"Invalid {label} entry")
        identifier = token(entry.get("id"), f"{label} ID")
        require(identifier not in indexed, f"Duplicate {label} ID: {identifier}")
        indexed[identifier] = entry
    return indexed


def resolve_catalog(catalog, manifest):
    samples = index_entries(manifest, "RVX.SampleManifest", "samples")
    scenes = index_entries(catalog, "RVX.ShowcaseCatalog", "scenes")
    require(len(scenes) <= 80, "Too many gallery entries")
    for group, expected in (("showcase", set(SHOWCASE_PACKAGES)), ("validation", VALIDATION_SAMPLES)):
        actual = {key for key, entry in scenes.items() if entry.get("group") == group}
        require(actual == expected, f"Missing or unexpected {group} IDs: {sorted(actual ^ expected)}")
    benchmarks = set()
    labs = set()
    resolved = []
    for identifier, entry in scenes.items():
        sample = token(entry.get("sample", identifier), f"{identifier} sample")
        require(sample in samples, f"{identifier}: unregistered sample {sample}")
        require(identifier not in samples or identifier == sample,
                f"{identifier}: alias shadows a registered sample")
        group = entry.get("group")
        require(group in ("showcase", "lab", "benchmark", "validation"),
                f"{identifier}: unknown group")
        if group == "validation":
            require(identifier == sample, f"{identifier}: validation requires a registered fixture")
        else:
            require(sample in SHOWCASE_PACKAGES, f"{identifier}: expected a registered showcase")
            base = scenes[sample]
            package = SHOWCASE_PACKAGES[sample]
            preview = f"RealScene/Previews/{sample}.png"
            require(base.get("package") == package and entry.get("package", package) == package,
                    f"{identifier}: incorrect cooked package for {sample}")
            require(base.get("preview") == preview and entry.get("preview", preview) == preview,
                    f"{identifier}: expected the staged preview for {sample}")
            entry = {**entry, "package": package, "preview": preview}
        registered = samples[sample]
        recipe = registered.get("defaultRecipe")
        quality = registered.get("defaultQualityProfile")
        require(recipe in ("deferred", "forward-plus"), f"{sample}: unsupported default pipeline")
        require(quality in ("low", "medium", "high", "ultra"), f"{sample}: invalid default quality")
        # Existing presentation metadata can assert a route, but cannot override it.
        require(entry.get("pipeline", recipe) == recipe, f"{identifier}: pipeline disagrees with {sample}")
        require("quality" not in entry and "defaultQualityProfile" not in entry,
                f"{identifier}: quality belongs to the Sample manifest")
        bookmarks = registered.get("cameraBookmarks")
        require(isinstance(bookmarks, list) and bookmarks, f"{sample}: missing camera bookmarks")
        cameras = by_id(bookmarks, f"{sample} camera")
        views = entry.get("views", list(cameras))
        require(isinstance(views, list) and 1 <= len(views) <= 30,
                f"{identifier}: invalid camera selection")
        for view in views:
            require(token(view, "camera") in cameras, f"{identifier}: unregistered camera {view}")
        require(len(set(views)) == len(views), f"{identifier}: duplicate camera")
        if group != "validation":
            require(recipe == "deferred" and quality == "high", f"{sample}: expected Deferred High")
        if group == "showcase":
            require(views[0] == "hero", f"{sample}: missing primary hero camera")
        if group in ("lab", "benchmark"):
            require(identifier != sample and len(views) == 1 and views[0] not in ("play", "walkthrough"),
                    f"{identifier}: expected an alias with a single fixed camera")
            require(views[0] in scenes[sample].get("views", cameras),
                    f"{identifier}: camera is not available on its showcase")
            if group == "benchmark":
                require(views == ["hero"] and identifier == "benchmark-" + sample and sample not in benchmarks,
                        f"{identifier}: expected one hero benchmark per showcase")
                benchmarks.add(sample)
            else:
                require(LAB_ROUTES.get(identifier) == (sample, views[0]),
                        f"{identifier}: incorrect lab scene or camera")
                labs.add(identifier)
        resolved.append({**entry, "sample": sample, "views": views, "pipeline": recipe,
                         "defaultQualityProfile": quality})
    require(benchmarks == set(SHOWCASE_PACKAGES), "Missing showcase benchmark")
    require(labs == set(LAB_ROUTES), "Missing showcase lab route")
    return {"schema": "RVX.ShowcaseCatalog", "schemaVersion": 1, "scenes": resolved}


def encode_catalog(catalog, manifest):
    document = resolve_catalog(catalog, manifest)
    return (json.dumps(document, ensure_ascii=False, sort_keys=True, indent=2, allow_nan=False)
            + "\n").encode("utf-8")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--catalog", required=True, type=Path)
    parser.add_argument("--manifest", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    try:
        content = encode_catalog(json.loads(args.catalog.read_bytes()), json.loads(args.manifest.read_bytes()))
        require(args.output.resolve() not in (args.catalog.resolve(), args.manifest.resolve()),
                "The staged catalog cannot replace either source")
        args.output.parent.mkdir(parents=True, exist_ok=True)
        pending = args.output.with_suffix(".json.tmp")
        pending.write_bytes(content)
        pending.replace(args.output)
    except (OSError, ValueError) as exc:
        parser.error(str(exc))


if __name__ == "__main__":
    main()
