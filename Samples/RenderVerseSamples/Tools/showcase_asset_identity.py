"""Compare archived showcase inputs without resolving them on the current machine."""

from pathlib import PurePosixPath, PureWindowsPath


def _absolute(value):
    if not isinstance(value, str) or not value.strip() or "\0" in value:
        raise ValueError("Missing recorded asset location")
    # Preserve spelling and case. Rendering uses a hash of the asset path
    # to order raster work, independently of the catalog's content digest.
    path = PureWindowsPath(value)
    if not path.is_absolute():
        path = PurePosixPath(value)
    if not path.is_absolute() or ".." in path.parts:
        raise ValueError("Expected an absolute, normalized asset location")
    return path.as_posix()


def asset_location(report, catalog, *, declared_root=None, manifest=None):
    """Identify the loaded package, independently of its saved report or shader directory."""
    runtime = report.get("runtimeComposition")
    if not isinstance(runtime, dict):
        raise ValueError("Missing runtime asset location")
    root = _absolute(runtime.get("cookedResourceRoot"))
    path = _absolute(report.get("catalogPath"))
    if (root != _absolute(report.get("assetRoot")) or
            (declared_root is not None and root != _absolute(declared_root)) or
            path != _absolute(catalog) or path != root.rstrip("/") + "/catalog.json"):
        raise ValueError("Inconsistent recorded asset location")
    if manifest is not None and _absolute(manifest) != root.rstrip("/") + "/renderverse-samples.json":
        raise ValueError("Unexpected manifest asset location")

    # A summary can be changed independently of the paths recorded by the
    # loader. Bind each loaded object to its package, not just a common prefix.
    assets = report.get("assets")
    if not isinstance(assets, list):
        raise ValueError("Missing per-asset locations")
    loaded = []
    for asset in assets:
        if not isinstance(asset, dict):
            raise ValueError("Malformed asset location record")
        if asset.get("loaded") is not True:
            continue
        cook = asset.get("cook")
        if not isinstance(cook, dict):
            raise ValueError("Missing cooked asset location")
        package = _absolute(cook.get("cookedRoot"))
        file = _absolute(asset.get("path"))
        if (_absolute(asset.get("assetRoot")) != root or _absolute(asset.get("catalogPath")) != path or
                PurePosixPath(root) not in PurePosixPath(package).parents or
                PurePosixPath(package) not in PurePosixPath(file).parents):
            raise ValueError("Unexpected loaded asset location")
        identifier = asset.get("id")
        if not isinstance(identifier, str) or not identifier.strip():
            raise ValueError("Missing asset location identity")
        # Historical reports can omit this field. If declared, the loader
        # resolves it relative to assetRoot, independently of cookedRoot.
        cook_manifest = ""
        if "manifestPath" in cook:
            cook_manifest = _absolute(cook["manifestPath"])
            if PurePosixPath(root) not in PurePosixPath(cook_manifest).parents:
                raise ValueError("Unexpected cooked manifest asset location")
        loaded.append((identifier, package, file, cook_manifest))
    if not loaded:
        raise ValueError("Missing loaded asset locations")
    return {"catalog": path, "loaded": sorted(loaded)}
