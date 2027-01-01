"""Synthetic checks for the fixed Gorge cohort and independent two-view cut replay."""
from copy import deepcopy
import json
import math
from pathlib import Path
import unittest
from unittest.mock import patch

import numpy as np

import gorge_parents as study
from test_bistro_budget import scene
from test_scene_page_inputs import mesh as simple_mesh


def bookmarks():
    return [dict(id=v, position=[0, 0, 5+i], target=[0, 0, 0], verticalFieldOfViewDegrees=50,
                 nearPlane=.1, farPlane=100) for i, v in enumerate(study.VIEWS)]


def synthetic():
    instances, pages, info = scene()
    instances[-1]["meshIndex"] = study.CONTROL
    info["upperRemovedIgnoringViewsAndPages"] = sum(2*len(g.pairs) for i in instances for g in i["groups"])
    for i in instances:
        p = i["mesh"].positions
        i["worldVertices"] = np.column_stack((p*.01, np.ones(len(p))))
    return instances, pages, info


class GorgeTests(unittest.TestCase):
    def test_directory_and_payload_pins_without_filesystem_io(self):
        root = study.HOME/"vg62g-parent-data"
        base = root/study.parent.GORGE/"mesh-202"
        directory = base/"directory.json"
        binary = base/"parent.bin"
        data = bytes(range(32))
        model = dict(scene=study.parent.GORGE, meshIndex=202, state="parent",
                     parentPath=study.pages.relative(binary), parentSha256=study.digest(data),
                     parentBytes=len(data), parentTriangles=2)

        def seal(meta):
            record = dict(schema="RVX.ParentIndexDirectory.v1", version=1, payloadVersion=1,
                          recordBytes=16, byteOrder="little", **meta)
            raw = json.dumps(record, sort_keys=True, allow_nan=False, separators=(",", ":")).encode()
            files[directory] = raw
            return dict(meta, parentDirectoryPath=study.pages.relative(directory),
                        parentDirectorySha256=study.digest(raw))

        def read(path):
            if path not in files:
                raise FileNotFoundError(path)
            return files[path]

        # Exercise rt_parts.pinned and the actual digest comparison. Only
        # the OS path resolution and byte source are replaced in memory.
        files = {binary:data}
        valid = seal(model)
        with patch.object(Path, "resolve", autospec=True, side_effect=lambda p, **kwargs:p), \
                patch.object(Path, "read_bytes", autospec=True, side_effect=read):
            self.assertEqual(study.verify_directory(root, valid), (data, len(files[directory])))
            for path in (binary, directory):
                with patch.dict(files):
                    files.pop(path)
                    with self.assertRaises(FileNotFoundError):
                        study.verify_directory(root, valid)
                with patch.dict(files, {path:files[path]+b"x"}), self.assertRaisesRegex(ValueError, "SHA-256"):
                    study.verify_directory(root, valid)
            with self.assertRaisesRegex(ValueError, "SHA-256"):
                study.verify_directory(root, dict(valid, parentDirectorySha256="a"*64))
            with self.assertRaisesRegex(ValueError, "Changed parent directory"):
                study.verify_directory(root, dict(valid, parentTriangles=1))
            with self.assertRaisesRegex(ValueError, "SHA-256"):
                study.verify_directory(root, seal(dict(model, parentSha256="b"*64)))
            with self.assertRaisesRegex(ValueError, "Changed parent bytes"):
                study.verify_directory(root, seal(dict(model, parentTriangles=1)))
            files.pop(binary)
            unchanged = seal(dict(model, state="sourceOnly", parentPath=None, parentSha256=None,
                                  parentTriangles=0, parentBytes=0))
            self.assertEqual(study.verify_directory(root, unchanged), (b"", len(files[directory])))

    def test_fixed_scope_and_stationary_and_cross_view_bookmarks(self):
        self.assertEqual(study.TARGETS, (200, 202, 203, 205, 206, 207, 208, 210, 212))
        self.assertNotIn(211, study.TARGETS)
        visits, matrices = study.schedule(bookmarks())
        self.assertEqual(len(visits), 22)
        self.assertEqual(visits[0], visits[-1])
        self.assertEqual(len(matrices), 6)
        self.assertEqual(len({m.tobytes() for m in matrices.values()}), 6)
        for bad in (bookmarks()[:-1], bookmarks()+bookmarks()[:1], bookmarks()[:-1]+bookmarks()[:1]):
            with self.assertRaises(ValueError):
                study.schedule(bad)

    def test_untested_and_refused_geometry_remain_in_denominator(self):
        meshes = [simple_mesh(8), simple_mesh(11), simple_mesh(9)]
        rows = [dict(mesh=m, node=i, ordinal=0) for i, m in enumerate((0, 0, 1, 2, 2, 2))]
        models = [dict(meshIndex=0, instanceCount=2, sourceTriangles=8, state="parent", parentTriangles=6, parentBytes=96),
                  dict(meshIndex=1, instanceCount=1, sourceTriangles=11, state="sourceOnly", parentTriangles=0,
                       parentBytes=0)]
        item = dict(uniqueMeshes=3, instances=6, uniqueTriangles=28, instanceTriangles=54, directoryBytes=128)
        result = study.population(item, meshes, rows, {0:0, 1:0}, models, {8:(b"test", None)}, 123)
        self.assertEqual(result["replayedTriangles"], 27)
        self.assertEqual(result["untestedRetainedTriangles"], 27)
        self.assertEqual(result["upperRemovedIgnoringViewsAndPages"], 4)
        self.assertEqual(result["parentPayloadBytes"], 96)
        with self.assertRaises(ValueError):
            study.population(dict(item, instanceTriangles=27), meshes, rows, {0:0, 1:0}, models, {}, 0)
        with self.assertRaises(ValueError):
            study.population(item, meshes, rows[:-1]+rows[:1], {0:0, 1:0}, models, {}, 0)
        with self.assertRaises(ValueError):
            study.population(item, meshes, rows, {0:0, 1:0}, models[::-1], {}, 0)

    def test_control_cannot_gain_a_parent_or_change_ordinal_identity(self):
        prior = dict.fromkeys(study.accounting.SOURCE_KEYS, "same")
        prior.update(meshIndex=212, section=0, material=12, materialSha256="a"*64, instanceCount=15,
                     sourceTriangles=20174, parentTriangles=0, parentBytes=0, framedIndexSha256=None,
                     reason="fixed-source-topology: Nonmanifold vertex fan", state="sourceOnly",
                     groups=[dict(state="sourceOnly", pairs=[], parentTriangles=0, byteCount=0, sourceSha256="b"*64)])
        study.check_control(deepcopy(prior), prior)
        for key, value in (("meshIndex", 211), ("state", "parent"), ("parentBytes", 16), ("material", 11),
                           ("materialSha256", "c"*64), ("groups", [])):
            with self.subTest(key=key), self.assertRaises(ValueError):
                study.check_control(dict(prior, **{key:value}), prior)
        for key, value in (("pairs", [[1, 2]]), ("sourceSha256", "c"*64)):
            changed = deepcopy(prior)
            changed["groups"][0][key] = value
            with self.assertRaises(ValueError):
                study.check_control(changed, prior)

    def test_real_cut_algorithm_on_synthetic_geometry_and_faults(self):
        instances, pages, info = synthetic()
        result = dict(population=info, scenarios=[])
        study.run_cuts(result, instances, pages, bookmarks(), lambda:None)
        self.assertEqual(len(result["noFinePages"]), 12)
        self.assertEqual([r["slots"] for r in result["scenarios"]], [1, 2, 4, 12])
        self.assertTrue(all(s["passed"] for s in result["scenarios"]))
        self.assertGreater(result["peaks"]["ordinary"]["removed"], 0)
        self.assertEqual(result["peaks"]["ordinary"]["event"], "normal")
        self.assertNotEqual(result["peaks"]["crossView"]["previous"], result["peaks"]["crossView"]["view"])
        self.assertIn(result["peaks"]["fault"]["event"], study.replay.FAULTS)
        for scenario in result["scenarios"]:
            self.assertEqual(set(scenario["stationaryRemoved"]), set(study.VIEWS))
            self.assertEqual(len(scenario["crossViewRemoved"]), 6)
            self.assertTrue(scenario["checks"]["corruptRecovery"] and scenario["checks"]["dropRecovery"])
            for frame in scenario["frames"]:
                self.assertEqual(frame["fullSceneEffectiveTriangles"] + frame["removed"],
                                 info["fullSceneSourceTriangles"])
        self.assertEqual(result["isolatedParentPageChecks"]["pageCount"], 1)
        json.dumps(result, allow_nan=False)

    def test_cross_view_veto_and_tampered_replay(self):
        instances, pages, info = synthetic()
        visits, _ = study.schedule(bookmarks())
        projected = {name:[[1.1 if name == "hero" else .5] if i["meshIndex"] == 0 else [math.inf]
                           for i in instances] for name in study.VIEWS}
        cold = study.cold_cuts(instances, visits, projected, info, {})
        self.assertEqual(cold["hero", "forest"]["removed"], 0)
        self.assertEqual(cold["hero", "forest"]["previousVeto"], 2)
        self.assertGreater(cold["forest", "forest"]["removed"], 0)
        trial = study.replay.replay(instances, pages, visits, projected, 2, lambda:None, info, {})
        study.audit_scenario(trial, cold, info)
        for key, value in (("maxParentPixels", 1.01), ("removed", 999), ("fullSceneEffectiveTriangles", 1)):
            invalid = deepcopy(trial)
            invalid["frames"][1][key] = value
            with self.assertRaises(ValueError):
                study.audit_scenario(invalid, cold, info)
        invalid = deepcopy(trial)
        invalid["frames"][0]["byMesh"][study.CONTROL]["parent"] = 1
        with self.assertRaises(ValueError):
            study.audit_scenario(invalid, cold, info)

    def test_prime_and_fault_events_cannot_be_reported_as_ordinary_peaks(self):
        frames = [dict(event=event, previous="hero", view=view, removed=drop,
                       fullSceneEffectiveTriangles=100-drop, fullSceneFractionRemoved=drop/100,
                       maxParentPixels=.5, orderedCutSha256="a"*64) for event, view, drop in
                  (("open-good", "hero", 80), ("drop", "hero", 60), ("normal", "hero", 40), ("normal", "shore", 25))]
        scenario = dict(slots=4, frames=frames)
        self.assertEqual(study.peak([scenario], "ordinary")["removed"], 40)
        self.assertEqual(study.peak([scenario], "crossView")["removed"], 25)
        self.assertEqual(study.peak([scenario], "fault")["removed"], 60)
        with self.assertRaises(ValueError):
            study.peak([dict(slots=1, frames=frames[:2])], "ordinary")


if __name__ == "__main__":
    unittest.main()
