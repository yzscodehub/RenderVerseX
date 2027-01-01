"""Synthetic controls for the eight-frame Gorge event audit. No native process is launched."""
import copy
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import gorge_lod_event as event


def window(offset=0):
    rows = []
    for i, tick in enumerate(event.TICKS):
        frame = 400 + i + offset
        scene = dict(materials=887, textures=42, indexBuffers=267, uvBuffers=267, normalBuffers=267,
                     tangentBuffers=264, tablesReused=tick != 360, directionalCount=1, pointCount=0, spotCount=0,
                     lightContentKey=2**63+3, receivers=150, lightEvaluations=120, shadowRays=40,
                     shadowVisible=30, shadowTruncated=0, litReflections=False)
        gi = dict(featureId=13, requested=True, completed=True, frameSequence=frame,
                  historyFrameSequence=frame, historySampled=tick != 360, historyCommitted=True,
                  rays=1500, hits=1400, reflectedRays=0, invalidSamples=0, failureMask=0,
                  exposureStateContentHash=2**63+i)
        rows.append(dict(tick=tick, frameSequence=frame, requestId=i+1, sourceSceneRevision=20+i+offset,
                         cameraIdentity=99, temporalEpoch=2, jitterX=0.125, jitterY=0.25, historySampled=True,
                         historyCommitted=True, historyResetReasons=0, aoExecuted=True, aoConsumed=True,
                         fallbackUsed=False, sceneGIRequest="diffuse", sceneGISamples=1, sceneGI=scene, diffuseGI=gi,
                         visibleObjects=426, opaqueDraws=426, shadowDraws=500, vegetationVelocityDraws=17,
                         meanY8=float(80+i)))
    return dict(frames=rows, route=dict(chunks=64, cumulativeMeshLODSwitches=75, elapsedSeconds=6.0),
                sourceCommit="a"*40, executableSha256="b"*64, assets={"terrain":"c"*64}, profileHash=3)


class GorgeEventTests(unittest.TestCase):
    def test_registered_study_requires_one_matching_successful_command_and_digest(self):
        run = "scene-gorge-event-360-dx12"
        command = (f"& ./Samples/RenderVerseSamples/Tools/CaptureRealScenes.ps1 -RunId {run} "
                   "-BuildDir build/win_x64_release -Preset win_x64_release -Configuration Release -Backend dx12 "
                   "-Scenes rainfall-gorge -ShowcaseProfile realtime -Pipelines deferred -RenderPath direct "
                   "-View walkthrough -CaptureTick 360 -Width 2560 -Height 1440 -BorderlessWindow "
                   "-SceneGI diffuse -SceneGISamples 1 -CaptureWindow 8")
        study = dict(backend="dx12", runId=run, view="walkthrough", renderPath="direct", sceneGI="diffuse",
                     sceneGISamples=1, captureTick=360, captureWindow=8, showcaseProfile="realtime",
                     preset="win_x64_release", configuration="Release", visualApproval=False, width=2560, height=1440)
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp).resolve()
            folder = root / run
            folder.mkdir()
            path = folder / "study.json"
            path.write_text(json.dumps(study), encoding="utf8")
            artifact = path.relative_to(root).as_posix()
            task = dict(id=run, command=command, required=True, expectedArtifact=artifact)
            record = dict(verificationId=run, command=command, artifact=artifact, result="passed",
                          exitCode=0, artifactSha256=event.digest(path.read_bytes()))
            ledger = dict(features=[dict(id="gfx-24", verification=[task], evidence=[record])])
            with patch.object(event.scene, "CAPTURES", root), patch.object(event.scene, "ROOT", root), \
                    patch.object(event.history, "ROOT", root):
                self.assertEqual(event.study_for("dx12", ledger), (folder, study, record["artifactSha256"]))
                for change in (dict(exitCode=1), dict(command="other"), dict(artifactSha256="0"*64)):
                    with patch.dict(record, change), self.assertRaises(ValueError):
                        event.study_for("dx12", ledger)
                with patch.dict(task, command="other"), patch.dict(record, command="other"), self.assertRaises(ValueError):
                    event.study_for("dx12", ledger)
                with patch.dict(ledger["features"][0], evidence=[record, record]), self.assertRaises(ValueError):
                    event.study_for("dx12", ledger)
                path.write_text("{}", encoding="utf8")
                with self.assertRaises(ValueError):
                    event.study_for("dx12", ledger)

    def test_independent_history_and_table_observations(self):
        state = window()
        event.validate_event(state)
        # Earlier table misses may occur independently. A revision increment alone proves no switch.
        state["frames"][1]["sceneGI"]["tablesReused"] = False
        state["frames"][3]["diffuseGI"]["historySampled"] = False
        event.validate_event(state)
        for key, field in (("sceneGI", "tablesReused"), ("diffuseGI", "historySampled")):
            with self.subTest(field=field):
                other = copy.deepcopy(state)
                other["frames"][-1][key][field] = True
                with self.assertRaises(ValueError):
                    event.validate_event(other)
                for row in other["frames"]:
                    row[key][field] = False
                with self.assertRaises(ValueError):
                    event.validate_event(other)

    def test_each_frame_must_be_current_and_have_real_work(self):
        for group, field, value in (
            (None, "tick", 356), (None, "requestId", 4), (None, "frameSequence", 403),
            (None, "historySampled", False), (None, "aoConsumed", False), (None, "vegetationVelocityDraws", 0),
            ("diffuseGI", "frameSequence", 403), ("diffuseGI", "historyFrameSequence", 401),
            ("diffuseGI", "historyCommitted", False), ("diffuseGI", "historySampled", 1),
            ("diffuseGI", "rays", 149), ("diffuseGI", "failureMask", 2),
            ("sceneGI", "lightContentKey", 123), ("sceneGI", "directionalCount", True),
            ("sceneGI", "shadowVisible", 0), ("sceneGI", "shadowTruncated", 1),
            ("sceneGI", "materials", 888), ("sceneGI", "tablesReused", 1)):
            state = window()
            row = state["frames"][2]
            (row[group] if group else row)[field] = value
            with self.subTest(group=group, field=field), self.assertRaises(ValueError):
                event.validate_event(state)
        state = window()
        del state["frames"][4]
        with self.assertRaises(ValueError):
            event.validate_event(state)

    def test_camera_and_program_are_paired_by_tick_without_matching_process_sequences(self):
        states = dict(dx12=window(), vulkan=window(offset=22))
        states["vulkan"]["frames"][0]["meanY8"] += 2
        pairs = event.compare(states)
        self.assertEqual(pairs[0]["deltaMeanY8"], 2)
        self.assertEqual([row["tick"] for row in pairs], list(event.TICKS))
        for field in ("route", "assets", "profileHash", "executableSha256", "sourceCommit"):
            bad = copy.deepcopy(states)
            bad["vulkan"][field] = None
            with self.subTest(field=field), self.assertRaises(ValueError):
                event.compare(bad)
        for field in ("cameraIdentity", "jitterX", "jitterY", "tick"):
            bad = copy.deepcopy(states)
            bad["vulkan"]["frames"][1][field] += 1
            with self.subTest(field=field), self.assertRaises(ValueError):
                event.compare(bad)

    def test_route_diagnostics_are_unique_and_cumulative(self):
        lines = ["Gorge terrain chunks=64, mesh LOD switches=75", "Gorge tour elapsed seconds=6.000000"]
        self.assertEqual(event.route(dict(resourceDiagnostics=lines)), window()["route"])
        for bad in (lines[:1], lines+lines, [lines[0], "Gorge tour elapsed seconds=0"]):
            with self.assertRaises(ValueError):
                event.route(dict(resourceDiagnostics=bad))
        state = window()
        state["route"]["cumulativeMeshLODSwitches"] = 74
        with self.assertRaises(ValueError):
            event.validate_event(state)

    def test_changed_middle_readback_cannot_supply_luma(self):
        rows = window()["frames"]
        with tempfile.TemporaryDirectory() as temp, patch.object(event.temporal, "SIZE", (2, 1)):
            root = Path(temp).resolve()
            for i, row in enumerate(rows):
                raw = event.temporal.ppm_header() + bytes([i]*3 + [i+2]*3)
                row.update(image=f"frame-{row['tick']}.ppm", imageSha256=event.digest(raw))
                (root / row["image"]).write_bytes(raw)
            result = event.observe(root, rows)
            self.assertEqual(result["tableNonReuseTicks"], [360])
            self.assertEqual(result["giHistoryNotSampledTicks"], [360])
            self.assertIsNone(result["frames"][0]["adjacentDeltaY8"])
            self.assertEqual(result["frames"][-1]["adjacentDeltaY8"], 1.0)
            (root / rows[3]["image"]).write_bytes(raw)
            with self.assertRaises(ValueError):
                event.observe(root, rows)

    def test_event_is_not_admitted_by_the_static_reader(self):
        run = "scene-gorge-event-360-dx12"
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp) / run
            root.mkdir()
            study = dict(schema="RVX.RealSceneStudy", schemaVersion=1, runId=run, probe="none",
                         backend="dx12", view="walkthrough", showcaseProfile="realtime", sceneGI="diffuse",
                         sceneGISamples=1, renderPath="direct", captureWindow=8, captureTick=360,
                         results=[dict(scene=event.NAME, pipeline="deferred")])
            path = root / "study.json"
            path.write_text(json.dumps(study), encoding="utf8")
            with self.assertRaisesRegex(ValueError, "stationary camera"):
                event.temporal.read_window(root)
            for key, value in (("view", "hero"), ("backend", "vulkan"), ("captureTick", 359),
                               ("captureWindow", 7), ("sceneGISamples", 2), ("shaderRootOverride", True)):
                path.write_text(json.dumps({**study, key:value}), encoding="utf8")
                with self.subTest(key=key), self.assertRaises(ValueError) as error:
                    event.temporal.read_gorge_event(root)
                self.assertNotIn("Incomplete Gorge event capture", str(error.exception))

    def test_missed_prediction_keeps_observations_and_fails(self):
        def mismatch(report):
            report["observations"]["dx12"] = state = window()
            state["frames"][-1]["sceneGI"]["tablesReused"] = True
            event.validate_event(state)

        with tempfile.TemporaryDirectory() as temp, patch.object(event, "collect", mismatch):
            output = Path(temp) / "result.json"
            with patch("sys.argv", ["gorge_lod_event.py", "--output", str(output)]):
                with self.assertRaisesRegex(ValueError, "Tick 360"):
                    event.main()
                with self.assertRaises(FileExistsError):
                    event.main()
            result = json.loads(output.read_bytes())
            self.assertFalse(result["passed"])
            self.assertTrue(result["errors"])
            self.assertEqual(len(result["observations"]["dx12"]["frames"]), 8)


if __name__ == "__main__":
    unittest.main()
