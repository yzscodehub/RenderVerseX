"""Check cooked scene selection with current and older staged manifests."""

import json
import subprocess
import sys
import tempfile
from pathlib import Path


def main(host: Path, manifest: Path) -> None:
    host = host.resolve()
    catalog = json.loads(manifest.read_bytes())
    station = next(sample for sample in catalog["samples"] if sample["id"] == "roadside-station")
    bistro = next(sample for sample in catalog["samples"] if sample["id"] == "bistro-showcase")
    core = {"render-quality-lab", "model-viewer", "pbr-materials", "transparent-materials"}
    showcases = {"roadside-station", "authored-living-room", "bistro-showcase", "rainfall-gorge"}
    retired = {"service-bay", "workshop-showcase", "courtyard-showcase"}
    if any(sample["id"] in retired for sample in catalog["samples"]):
        raise RuntimeError("Retired automotive demos must not appear in the current manifest")
    for scene, views in ((station, {"hero", "bay", "detail", "play", "walkthrough"}),
                         (bistro, {"hero", "street", "overview", "interior"})):
        cameras = scene["cameraBookmarks"]
        if (scene["visualContractVersion"] != 2 or cameras[0]["id"] != "hero"
                or {view["id"] for view in cameras} != views or 120 not in scene["captureTicks"]):
            raise RuntimeError(f"Unexpected showcase contract for {scene['id']}")

    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)

        def list_samples(selected: str, expected_error: str = "", expected_exit: int = 0) -> set[str]:
            # The cooked host locates its product beside argv[0]. Run the real
            # binary and its libraries against this isolated staging directory.
            result = subprocess.run(
                [str(root / host.name), "--sample", selected, "--list"],
                executable=str(host), cwd=host.parent, capture_output=True, text=True,
                timeout=10, check=False,
            )
            if result.returncode != expected_exit or expected_error not in result.stderr:
                raise RuntimeError(f"{selected}: expected exit {expected_exit} and {expected_error!r}, got {result!r}")
            return {line.split("\t", 1)[0] for line in result.stdout.splitlines()}

        for sample in retired:
            list_samples(sample, "does not publish cooked scenario", 2)
        list_samples("roadside-station", "RoadsideStationCooked", 1)
        package = root / "Assets" / "RoadsideStationCooked"
        package.mkdir(parents=True)
        (package / "catalog.json").write_text("{}", encoding="utf-8")
        staged = package / "renderverse-samples.json"
        staged.write_bytes(manifest.read_bytes())
        current = list_samples("roadside-station")
        if current != core | showcases:
            raise RuntimeError(f"Unexpected roadside station registration: {current}")
        list_samples("rainfall-gorge", "RainfallGorgeCooked", 1)
        gorge_dir = root / "Assets" / "RainfallGorgeCooked"
        gorge_dir.mkdir()
        (gorge_dir / "catalog.json").write_text("{}", encoding="utf-8")
        (gorge_dir / "renderverse-samples.json").write_bytes(manifest.read_bytes())
        if list_samples("rainfall-gorge") != current:
            raise RuntimeError("Missing gorge sample or mismatched cooked selection")

        list_samples("bistro-showcase", "BistroCooked", 1)
        bistro_package = root / "Assets" / "BistroCooked"
        bistro_package.mkdir()
        (bistro_package / "catalog.json").write_text("{}", encoding="utf-8")
        bistro_manifest = bistro_package / "renderverse-samples.json"
        bistro_manifest.write_bytes(manifest.read_bytes())
        if list_samples("bistro-showcase") != current or "bistro-showcase" not in current:
            raise RuntimeError("The Bistro scene was not registered from its cooked package")

        bistro["cookedAssetIds"].remove("bistro-v1")
        bistro_manifest.write_text(json.dumps(catalog), encoding="utf-8")
        list_samples("bistro-showcase", "required by bistro-showcase", 1)
        bistro["cookedAssetIds"].insert(0, "bistro-v1")

        catalog["samples"].remove(station)
        staged.write_text(json.dumps(catalog), encoding="utf-8")
        list_samples("roadside-station", "unavailable in the staged manifest", 1)

        # Old room packages contain the retired ids but no Bistro or Northline.
        # They still load the room without re-publishing those ids.
        room = root / "Assets" / "AuthoredLivingRoomCooked"
        room.mkdir()
        (room / "catalog.json").write_text("{}", encoding="utf-8")
        legacy = [sample for sample in catalog["samples"]
                  if sample["id"] not in {"bistro-showcase", "rainfall-gorge"}]
        legacy.extend({**station, "id": sample} for sample in sorted(retired))
        (room / "renderverse-samples.json").write_text(
            json.dumps({**catalog, "samples": legacy}), encoding="utf-8")
        if list_samples("authored-living-room") != core | {"authored-living-room"}:
            raise RuntimeError("Unexpected registration from a legacy room package")

        malformed_station = {**station, "cookedAssetIds": [
            asset for asset in station["cookedAssetIds"] if asset != "roadside-station-v1"]}
        catalog["samples"].append(malformed_station)
        staged.write_text(json.dumps(catalog), encoding="utf-8")
        list_samples("roadside-station", "required by roadside-station", 1)

        catalog["samples"] = [sample for sample in catalog["samples"] if sample["id"] in core]
        core_manifest = json.dumps(catalog)
        default = root / "Assets" / "RenderQualityLabCooked"
        default.mkdir()
        (default / "catalog.json").write_text("{}", encoding="utf-8")
        (default / "renderverse-samples.json").write_text(core_manifest, encoding="utf-8")
        if list_samples("render-quality-lab") != core:
            raise RuntimeError("The original four-scenario cooked manifest no longer works")
        (room / "renderverse-samples.json").write_text(core_manifest, encoding="utf-8")
        list_samples("authored-living-room", "unavailable in the staged manifest", 1)


if __name__ == "__main__":
    main(Path(sys.argv[1]), Path(sys.argv[2]))
