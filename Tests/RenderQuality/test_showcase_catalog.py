"""In-memory checks for the manifest-backed Windows gallery."""
import importlib.util
import json
from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parents[2]
SAMPLES = ROOT / "Samples/RenderVerseSamples"
SPEC = importlib.util.spec_from_file_location("catalog_tool", ROOT / "Scripts/stage_showcase_catalog.py")
tool = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(tool)


class ShowcaseCatalogTests(unittest.TestCase):
    def setUp(self):
        self.catalog = json.loads((SAMPLES / "Showcases/ShowcaseCatalog.json").read_bytes())
        self.manifest = json.loads((SAMPLES / "Manifests/renderverse-samples.json").read_bytes())
        self.entries = {item["id"]: item for item in self.catalog["scenes"]}
        self.samples = {item["id"]: item for item in self.manifest["samples"]}

    def resolve(self):
        return tool.resolve_catalog(self.catalog, self.manifest)["scenes"]

    def test_bistro_captures_cover_the_last_two_tour_keys(self):
        ticks = self.samples["bistro-showcase"]["captureTicks"]
        self.assertEqual(ticks[:2], [24, 120])
        tour = json.loads((SAMPLES / "Showcases/Bistro/Scene.json").read_bytes())["tour"]
        self.assertGreaterEqual(len(tour), 2)
        for key in tour[-2:]:
            self.assertIn(key["tick"], ticks)

    def test_gallery_and_developer_routes(self):
        entries = self.resolve()
        primary = {e["id"]: e for e in entries if e["group"] == "showcase"}
        self.assertEqual(set(primary), {"bistro-showcase", "authored-living-room",
                                        "roadside-station", "rainfall-gorge"})
        expected_labs = {
            "northline-clearcoat": ("roadside-station", "detail"),
            "bistro-glass": ("bistro-showcase", "street"),
            "bistro-lighting": ("bistro-showcase", "interior"),
            "room-gi": ("authored-living-room", "hero"),
            "gorge-shore": ("rainfall-gorge", "shore"),
            "gorge-cascade": ("rainfall-gorge", "cascade"),
        }
        self.assertEqual({e["id"]: (e["sample"], e["views"][0])
                          for e in entries if e["group"] == "lab"}, expected_labs)
        benchmarks = [e for e in entries if e["group"] == "benchmark"]
        self.assertEqual(len(benchmarks), 4)
        self.assertEqual({e["sample"] for e in benchmarks}, set(primary))
        self.assertTrue(all(e["id"] == "benchmark-" + e["sample"] and e["views"] == ["hero"]
                            for e in benchmarks))
        self.assertEqual({e["id"] for e in entries if e["group"] == "validation"},
                         {"render-quality-lab", "scene-lifecycle", "physics-sandbox", "animation-character"})
        for entry in entries:
            registered = self.samples[entry["sample"]]
            self.assertEqual(entry["pipeline"], registered["defaultRecipe"])
            self.assertEqual(entry["defaultQualityProfile"], registered["defaultQualityProfile"])
            self.assertLessEqual(set(entry["views"]), {v["id"] for v in registered["cameraBookmarks"]})
            if entry["group"] == "validation":
                continue
            base = primary[entry["sample"]]
            self.assertEqual(("deferred", "high"), (entry["pipeline"], entry["defaultQualityProfile"]))
            self.assertEqual(entry["package"], base["package"])
            self.assertEqual(entry["preview"], "RealScene/Previews/" + base["id"] + ".png")
            if entry["group"] != "showcase":
                self.assertNotIn(entry["id"], self.samples)
                self.assertEqual(len(entry["views"]), 1)

    def test_output_is_deterministic_and_quality_follows_the_manifest(self):
        before = tool.encode_catalog(self.catalog, self.manifest)
        self.manifest["samples"].reverse()
        self.assertEqual(before, tool.encode_catalog(self.catalog, self.manifest))
        self.assertEqual([v["id"] for v in json.loads(before)["scenes"]], list(self.entries))
        self.samples["physics-sandbox"]["defaultQualityProfile"] = "medium"
        changed = {v["id"]: v for v in self.resolve()}
        self.assertEqual("medium", changed["physics-sandbox"]["defaultQualityProfile"])
        self.assertNotIn("defaultQualityProfile", self.entries["physics-sandbox"])

    def test_default_camera_order_and_selected_subset(self):
        self.entries["bistro-showcase"].pop("views")
        self.entries["roadside-station"]["views"] = ["hero", "detail"]
        staged = {v["id"]: v for v in self.resolve()}
        self.assertEqual(["hero", "street", "overview", "interior"], staged["bistro-showcase"]["views"])
        self.assertEqual(["hero", "detail"], staged["roadside-station"]["views"])

    def test_alias_cannot_substitute_package_preview_or_developer_fixture(self):
        for name, key, value in (
                ("bistro-glass", "package", "RainfallGorgeCooked"),
                ("bistro-showcase", "package", "OtherCooked"),
                ("benchmark-rainfall-gorge", "preview", "RealScene/Previews/bistro-showcase.png"),
                ("rainfall-gorge", "preview", "../unverified.png"),
                ("bistro-lighting", "sample", "model-viewer"),
                ("bistro-glass", "views", ["overview"]),
                ("room-gi", "sample", "bistro-showcase"),
                ("benchmark-bistro-showcase", "sample", "rendering-stress"),
                ("benchmark-roadside-station", "views", ["detail"]),
                ("gorge-shore", "views", ["walkthrough"]),
                ("bistro-glass", "views", ["street", "interior"]),
                ("bistro-showcase", "views", ["hero", "interior"])):
            entry = self.entries[name]
            original = entry.copy()
            with self.subTest(name=name, key=key), self.assertRaises(ValueError):
                entry[key] = value
                self.resolve()
            entry.clear()
            entry.update(original)

    def test_missing_and_duplicate_showcase_benchmarks(self):
        entries = self.catalog["scenes"]
        entries.remove(self.entries["benchmark-rainfall-gorge"])
        with self.assertRaisesRegex(ValueError, "Missing showcase benchmark"):
            self.resolve()
        entries.append({**self.entries["benchmark-roadside-station"], "id": "duplicate"})
        with self.assertRaisesRegex(ValueError, "one hero benchmark"):
            self.resolve()

    def test_missing_duplicate_or_shadowed_ids(self):
        self.catalog["scenes"].append(self.entries["physics-sandbox"])
        with self.assertRaisesRegex(ValueError, "Duplicate scenes"):
            self.resolve()
        self.catalog["scenes"].pop()
        self.manifest["samples"].append(self.samples["physics-sandbox"])
        with self.assertRaisesRegex(ValueError, "Duplicate samples"):
            self.resolve()
        self.manifest["samples"].pop()
        self.entries["room-gi"]["sample"] = "unregistered"
        with self.assertRaisesRegex(ValueError, "unregistered sample"):
            self.resolve()
        self.entries["room-gi"]["sample"] = "render-quality-lab"
        with self.assertRaisesRegex(ValueError, "registered showcase"):
            self.resolve()
        self.entries["room-gi"]["sample"] = "authored-living-room"
        self.entries["bistro-showcase"]["sample"] = "asset-streaming"
        with self.assertRaisesRegex(ValueError, "shadows"):
            self.resolve()

    def test_camera_mismatch_or_duplicate(self):
        for views in ([], ["street"], ["hero", "hero"], ["--backend"], "hero"):
            with self.subTest(views=views), self.assertRaises(ValueError):
                self.entries["room-gi"]["views"] = views
                self.resolve()
        self.entries["room-gi"]["views"] = ["hero"]
        self.samples["authored-living-room"]["cameraBookmarks"].append({"id": "hero"})
        with self.assertRaisesRegex(ValueError, "Duplicate"):
            self.resolve()

    def test_cannot_override_registered_defaults_or_expose_developer_entries(self):
        for key, value in (("pipeline", "deferred"), ("defaultQualityProfile", "high"),
                           ("quality", "low"), ("group", "showcase")):
            entry = self.entries["physics-sandbox"]
            original = entry.copy()
            with self.subTest(key=key), self.assertRaises(ValueError):
                entry[key] = value
                self.resolve()
            entry.clear()
            entry.update(original)
        for key, value in (("defaultRecipe", "unknown"), ("defaultQualityProfile", "default")):
            sample = self.samples["animation-character"]
            original = sample[key]
            with self.subTest(key=key), self.assertRaises(ValueError):
                sample[key] = value
                self.resolve()
            sample[key] = original

    def test_reject_foreign_and_malformed_headers(self):
        for document in (self.catalog, self.manifest):
            for key, value in (("schema", "other"), ("schemaVersion", True), ("schemaVersion", 2)):
                original = document[key]
                with self.subTest(key=key), self.assertRaises(ValueError):
                    document[key] = value
                    self.resolve()
                document[key] = original


if __name__ == "__main__":
    unittest.main()
