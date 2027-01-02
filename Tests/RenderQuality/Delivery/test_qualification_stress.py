import json
import unittest
from unittest.mock import patch

import profile_stability as optical
import qualification_stress as stress


class QualificationStressTests(unittest.TestCase):
    def test_roles_are_independent_and_legacy_roles_remain_distinct(self):
        self.assertEqual(tuple(stress.RUNS), ("high09-gorge-repeat1", "high09-bistro-repeat1",
                                              "high09-bistro-repeat2", "high09-gorge-repeat2"))
        self.assertEqual(optical.RECOVERY_SCENES["vk56d-gorge-short"], "rainfall-gorge")
        self.assertNotIn("high09-gorge-short", optical.RECOVERY_RUNS)
        self.assertNotIn("high09-bistro-repeat3", optical.RECOVERY_RUNS)
        label, ordered = stress.CAMPAIGNS["joint09c"]
        self.assertEqual(label, "high09c-qualification")
        self.assertEqual(tuple(ordered), tuple(key.replace("high09-", "high09c-", 1) for key in stress.RUNS))
        self.assertEqual(list(ordered.values()), list(stress.RUNS.values()))
        self.assertNotIn("high09c-gorge-short", optical.RECOVERY_RUNS)

    def test_old_host_cannot_supply_the_stress_identity(self):
        old = dict(host="a19bfd9c3644665c111c7a132f27c5a7eb50a09f69c5d20f94283f35b7a358f0",
                   indexSha256=stress.ARCHIVE_SHA256, finalExactPerBackend=172)
        with patch.object(stress.display_programs, "joint_reader") as reader:
            reader.return_value.product.return_value = old
            with self.assertRaisesRegex(ValueError, "Unexpected host"):
                stress.bind_inputs({})
            reader.return_value.product.assert_called_once_with({}, "joint09b", "gallery56d", live=True)

    def test_ordered_host_uses_its_registered_archive_and_prepare(self):
        candidate = dict(host="1"*64, indexSha256="2"*64, finalExactPerBackend=172,
                         reference="gallery56d", mediaProgramSha256="3"*64,
                         priorExecutableSha256=stress.HOST_SHA256, priorArchiveSha256=stress.ARCHIVE_SHA256)
        files = dict(zip((stress.recovery.HOST, "Tests/Fixtures/Gfx25CandidateShaders/DX12.sha256",
                          "Tests/Fixtures/Gfx25CandidateShaders/Vulkan.sha256"), ("1"*64, "4"*64, "5"*64)))
        files.update({f"fixture-{n}": "a"*64 for n in range(354)})
        prepare = dict(**candidate, prefix="joint09c", schema="RVX.JointSceneInputs.v1",
                       evidenceComplete=True, passed=True, errors=[], commit="9"*40,
                       verifiedFixtures={"dx12": "4"*64, "vulkan": "5"*64})
        raw = json.dumps({"files": files}).encode()
        with patch.object(stress.display_programs, "joint_reader") as reader, \
                patch.object(stress.scene.history, "registered_hash", return_value="6"*64) as registered, \
                patch.object(stress, "checked_bytes", side_effect=[raw, b"prepared"]) as checked:
            joint = reader.return_value
            joint.product.return_value = candidate
            joint.preparation_label.return_value = "joint09c-prepare-r2"
            joint.load_evidence.return_value = prepare
            identity, observed = stress.bind_inputs({}, "joint09c")
            joint.product.assert_called_once_with({}, "joint09c", "gallery56d", live=True)
            joint.registered_task.assert_called_once_with({}, "joint09c", "prepare")
            prepare_path = stress.LAB / "joint09c-prepare-r2.json"
            joint.load_evidence.assert_called_once_with({}, "joint09c-prepare-r2", prepare_path)
            registered.assert_called_once_with(prepare_path, {}, "joint09c-prepare-r2")
            self.assertEqual(checked.call_args_list[0].args,
                             (stress.LAB / "joint09c-inputs/index.json", "2"*64))
        self.assertEqual(identity["executableSha256"], "1"*64)
        self.assertEqual(identity["prepareSha256"], "6"*64)
        self.assertEqual(observed, files)

    def test_ordered_host_rejects_stale_predecessor_or_reused_host(self):
        ident = dict(host="1"*64, indexSha256="2"*64, finalExactPerBackend=172,
                     priorExecutableSha256=stress.HOST_SHA256, priorArchiveSha256=stress.ARCHIVE_SHA256)
        with patch.object(stress.display_programs, "joint_reader") as reader:
            joint = reader.return_value
            for change in (dict(host=stress.HOST_SHA256), dict(indexSha256=stress.ARCHIVE_SHA256),
                           dict(priorArchiveSha256="7"*64), dict(priorExecutableSha256="8"*64),
                           dict(finalExactPerBackend=170)):
                joint.product.return_value = {**ident, **change}
                with self.subTest(change=change), self.assertRaises(ValueError):
                    stress.bind_inputs({}, "joint09c")
            joint.load_evidence.assert_not_called()

    def test_invocation_is_nested_inside_its_own_outer_record(self):
        capture = dict(start="2026-12-31T22:00:00+00:00", end="2026-12-31T22:00:10+00:00")
        launch = dict(invocationStartedAtUtc="2026-12-31T22:00:02+00:00",
                      invocationExitedAtUtc="2026-12-31T22:00:07+00:00", processElapsedMs=5000)
        self.assertEqual(stress.invocation(launch, capture),
                         (launch["invocationStartedAtUtc"], launch["invocationExitedAtUtc"]))
        for change in (dict(invocationStartedAtUtc="2026-12-31T21:59:59+00:00"),
                       dict(invocationExitedAtUtc="2026-12-31T22:00:11+00:00"),
                       dict(invocationExitedAtUtc="2026-12-31T22:00:07"), dict(processElapsedMs=3000)):
            with self.subTest(change=change), self.assertRaises(ValueError):
                stress.invocation({**launch, **change}, capture)

    def test_terminal_queue_requires_eight_completed_waits_before_exact_band_frame(self):
        row = "[12:00:03] [RHI] [info] RVX_VK_SEGMENT_DONE route=plan slot=2 buffers=1"
        prefix = (row + "\n") * (120 * 8)
        bands = dict(frame=135, width=3840, height=2160, spp=4, count=8, mask=255, rows=2160, pixels=8294400)
        line = optical.scene.BAND_TAG + "".join(f" {k}={v}" for k, v in bands.items()) + "\n"
        capture = dict(frame=135, bands=bands, work=dict(receivers=100, diffuseGIRays=700,
                                                       litReflectionRays=200, segmentLimit=64))
        report = stress.terminal_queue(prefix+line, capture)
        self.assertEqual(report["groups"], 120)
        self.assertEqual(report["terminal"], dict(frameSequence=135, completed=8, route="plan", slot=2,
                                                  bufferCounts=[1]*8))
        for text in (prefix[:-len(row)-1]+line, prefix+line+(row+"\n")*8,
                     prefix+line.replace("frame=135", "frame=134"), prefix+line+line):
            with self.assertRaises(ValueError):
                stress.terminal_queue(text, capture)

    def test_events_cannot_come_from_between_launches_or_from_unrelated_providers(self):
        first, last = "2026-12-31T22:01:00+00:00", "2026-12-31T22:01:05+00:00"
        event = dict(time="2026-12-31T22:01:03+00:00", provider="Display", id=4101, record=21)
        with patch.object(stress.recovery, "windows", return_value=dict(start=first, end=last, events=[event])) as query:
            self.assertEqual(stress.display_events(first, last)["events"], [event])
            query.assert_called_once_with(first, last)
        for rows in ([event, event], [dict(event, time="2026-12-31T22:01:06+00:00")],
                     [dict(event, provider="nvlddmkm")]):
            with patch.object(stress.recovery, "windows", return_value=dict(start=first, end=last, events=rows)):
                with self.assertRaises(ValueError):
                    stress.display_events(first, last)

    @staticmethod
    def runs():
        return [dict(run=run, scene=name, launchSha256=str(n), imageSha256=name, work=dict(rays=12),
                     driverEvents=dict(start=f"2026-12-31T22:0{n}:00+00:00", end=f"2026-12-31T22:0{n}:20+00:00",
                                       events=[])) for n, (run, name) in enumerate(stress.RUNS.items())]

    def test_evidence_complete_does_not_mean_work_pixels_or_driver_events_passed(self):
        def compare(left, right):
            return dict(differentPixels=int(left["imageSha256"] != right["imageSha256"]))

        with patch.object(stress, "image_difference", side_effect=compare):
            self.assertTrue(stress.summarize(self.runs())["passed"])
            for kind in ("image", "work", "events"):
                rows = self.runs()
                if kind == "image":
                    rows[1]["imageSha256"] = "different"
                elif kind == "work":
                    rows[1]["work"]["rays"] += 1
                else:
                    rows[1]["driverEvents"]["events"] = [dict(id=153)]
                result = stress.summarize(rows)
                self.assertTrue(result["evidenceComplete"], kind)
                self.assertFalse(result["passed"], kind)
            rows = self.runs()
            rows[1]["driverEvents"]["start"] = rows[0]["driverEvents"]["start"]
            with self.assertRaises(ValueError):
                stress.summarize(rows)

    def test_incomplete_launch_does_not_erase_other_verified_launches(self):
        rows = self.runs()
        with (patch.object(stress, "bind_inputs", return_value=({}, {})),
              patch.object(stress, "capture_run", side_effect=[rows[0], ValueError("missing launch"), *rows[2:]])):
            result = stress.collect({})
        self.assertFalse(result["evidenceComplete"])
        self.assertFalse(result["passed"])
        self.assertEqual(result["runs"], [rows[0], *rows[2:]])
        self.assertIn("high09-bistro-repeat1", result["errors"][0])


if __name__ == "__main__":
    unittest.main()
