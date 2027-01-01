"""Synthetic cut, startup, guide, receipt and optical controls. No native launch or file IO."""
from copy import deepcopy
import json
import unittest
from unittest.mock import patch

import numpy as np

import cut_transition as audit


def track(arm=audit.REUSE, base=1000):
    packets, frames = [], []
    for t in range(1, 121):
        frame = base+t
        cut = t in (109, 115)
        reset = t == 1 or cut
        epoch = 5 + (t >= 109) + (t >= 115)
        revision = epoch-3
        source = 0 if reset or arm == audit.BASE else frame-1
        p = dict(frame=frame, tick=t, request=max(0, t-104), flags=audit.FLAGS[arm], mode=audit.MODE[arm], plan=1,
                 reset=816 if reset else 0, previous=frame-1 if t > 1 else 0, previousScene=4 if t > 1 else 0,
                 scene=4, previousEpoch=epoch-cut if t > 1 else 0, epoch=epoch,
                 previousCut=revision-cut if t > 1 else 0, cut=revision, sampled=int(t not in (1, 2, 110, 116)),
                 committed=int(t > 1), abandoned=0, qualified=int(t > 1), matched=int(t > 1),
                 noProjection=int(reset), source=source, mark=int(cut))
        packets.append(p)
        if t >= 105:
            frames.append(dict(frameSequence=frame, tick=t, requestId=t-104, sceneGISamplingFlags=audit.FLAGS[arm],
                temporalEpoch=epoch, cameraCutRevision=revision, sourceSceneRevision=4, historyResetReasons=p["reset"],
                diffuseGI=dict(historyFrameSequence=frame, historySampled=not cut, historyCommitted=True),
                sceneGI=dict(sampling=dict(adaptive=dict(sourceFrame=source)))))
    return packets, frames


def serialize(packets):
    return "\n".join("[12:34:56] [RENDER] [info] RVX_PLAN_HISTORY "+" ".join(f"{k}={v}" for k,v in p.items())
                     for p in packets).encode()


def reports():
    prefix = "& 'cached python' -B -X utf8 Tests/RenderQuality/Delivery/"
    feature = dict(id="gfx-24", verification=[], evidence=[])
    files = {}
    for version in ("cut56d", "cut56e"):
        for kind in ("window", "depth", "paired", "trigger"):
            if version == "cut56d" and kind in ("paired", "trigger"):
                continue
            label = f"{version}-{kind}-dx12"
            path = f"build/RVXBatch01/{label}.json"
            if kind in ("paired", "trigger"):
                script = "cut_transition" if kind == "trigger" else "gi_cold_control"
                command = f"{script}.py --before cut56d --after cut56e"
                schema = "RVX.ColdCutComparison.v1"
                extra = dict(before="cut56d", after="cut56e", limits=audit.cold.audit.LIMITS)
            else:
                command = f"gi_cut_{kind}.py --prefix {version}"
                schema = "RVX.SceneGICutWindow.v1" if kind == "window" else "RVX.GICutDepth.v1"
                extra = dict(prefix=version)
            command = prefix+command+" --backend dx12 --output "+path
            feature["verification"].append(dict(id=label, required=True, command=command, expectedArtifact=path))
            if kind == "trigger":
                continue
            doc = dict(schema=schema, backend="dx12", evidenceComplete=True, diagnosticOnly=True,
                       errors=[], visualApproval=False, performanceQualification=False, passed=False,
                       shots=dict.fromkeys(audit.depth.SHOTS), **extra)
            raw = json.dumps(doc).encode()
            files[audit.scene.ROOT/path] = raw
            feature["evidence"].append(dict(verificationId=label, artifact=path, artifactSha256=audit.digest(raw),
                                            command=command, exitCode=1, result="failed"))
    return dict(features=[feature]), files


class TransitionTests(unittest.TestCase):
    def test_each_planning_arm_reports_exactly_two_real_transitions(self):
        for arm in audit.MODE:
            packets, rows = track(arm)
            result = audit.check_chain(audit.parse_plans(serialize(packets), arm), rows, arm)
            self.assertTrue(result["passed"], result["failures"])
            self.assertEqual(result["eligibleTicks"], [109, 115])
            self.assertEqual(result["markedTicks"], [109, 115])
            self.assertEqual(result["unsampledPriorTicks"], [1, 2, 110, 116])
            self.assertEqual(result["noProjectionTicks"], [1, 109, 115])
            self.assertEqual(result["firstActivation"]["mark"], 0)
            self.assertTrue(result["startupInterventionAbsent"])
            self.assertTrue(result["startupColdObserved"])
            self.assertEqual(result["uploads"], 120)
            self.assertEqual(len(result["window"]), 16)

    def test_full_density_has_no_uploaded_marker(self):
        plans, rows = track()
        result = audit.check_chain(audit.parse_plans(b"no plan", audit.FULL), rows, audit.FULL)
        self.assertIsNone(result["passed"])
        self.assertIsNone(result["markedTicks"])
        self.assertIsNone(result["startupColdObserved"])
        with self.assertRaises(ValueError):
            audit.parse_plans(serialize(plans), audit.FULL)

    def test_first_activation_needs_missing_projection_and_a_real_reset(self):
        for arm in audit.MODE:
            plans, rows = track(arm)
            plans[0]["reset"] = 512
            result = audit.check_chain(plans, rows, arm)
            self.assertTrue(result["startupColdObserved"] and result["passed"])
            for change in (dict(noProjection=0), dict(reset=0), dict(noProjection=0, reset=0)):
                with self.subTest(arm=arm, change=change), patch.dict(plans[0], change):
                    result = audit.check_chain(plans, rows, arm)
                    self.assertTrue(result["startupInterventionAbsent"])
                    self.assertEqual(result["markedTicks"], [109, 115])
                    self.assertFalse(result["startupColdObserved"] or result["passed"])
                    self.assertEqual(result["failures"][0]["tick"], 1)
                    self.assertIn("startupColdObserved", result["failures"][0]["failed"])
                    self.assertEqual(result["firstActivation"], plans[0])

    def test_gate_needs_every_predicate_and_cannot_use_the_tick(self):
        plans, _ = track()
        cut = dict(plans[108], tick=17, request=0)
        self.assertTrue(audit.eligible(cut))
        for field, value in (("plan", 0), ("reset", 0), ("reset", 304), ("reset", 817),
                             ("previous", 0), ("previous", cut["frame"]-2), ("previousScene", 3), ("scene", 0),
                             ("previousEpoch", 0), ("epoch", cut["epoch"]+1), ("cut", cut["cut"]-1),
                             ("previousCut", 0), ("sampled", 0), ("committed", 0), ("abandoned", 1),
                             ("qualified", 0), ("matched", 0), ("noProjection", 0), ("source", cut["previous"])):
            with self.subTest(field=field):
                self.assertFalse(audit.eligible(dict(cut, **{field:value})))

    def test_malformed_wrong_arm_and_missing_or_duplicate_records(self):
        packets, rows = track()
        data = serialize(packets)
        for wrong in (data.replace(b"mark=0", b"mark=2", 1), data.replace(b"commit", b"other", 1),
                      data.replace(b"frame=1001", b"frame=18446744073709551616", 1),
                      data.replace(b"plan=1", b"plan=0", 1), data.replace(b"tick=1 ", b"tick=-1 ", 1),
                      data.replace(b"flags=577", b"flags=65", 1), data.replace(b"mode=2", b"mode=1", 1)):
            with self.assertRaises(ValueError):
                audit.parse_plans(wrong, audit.REUSE)
        for wrong in (packets[1:], packets+[packets[-1]], packets[:18]+packets[19:20]+packets[18:19]+packets[20:]):
            with self.assertRaises(ValueError):
                audit.check_chain(wrong, rows, audit.REUSE)
        for k in ("frame", "tick", "request"):
            wrong = deepcopy(packets)
            wrong[34][k] += 1
            with self.assertRaises(ValueError):
                audit.check_chain(wrong, rows, audit.REUSE)

    def test_no_false_mark_when_projection_is_missing_or_predecessor_was_not_sampled(self):
        plans, rows = track(audit.BASE)
        for tick in (1, 2, 44, 110, 111, 112, 116):
            fake = deepcopy(plans)
            fake[tick-1].update(mark=1, noProjection=1)
            result = audit.check_chain(fake, rows, audit.BASE)
            self.assertFalse(result["passed"])
            self.assertIn(tick, result["markedTicks"])
            self.assertNotIn(tick, result["eligibleTicks"])
            self.assertEqual(result["startupInterventionAbsent"], tick >= 109)
        for tick in (109, 115):
            for k, v in (("mark", 0), ("sampled", 0), ("committed", 0), ("abandoned", 1), ("reset", 817)):
                fake = deepcopy(plans)
                fake[tick-1][k] = v
                self.assertFalse(audit.check_chain(fake, rows, audit.BASE)["passed"])

    def test_window_and_previous_identity_cannot_be_inferred_from_the_trigger_bit(self):
        plans, frames = track()
        for i,k in ((108, "previousEpoch"), (114, "previousCut"), (40, "previousScene"),
                    (110, "source"), (109, "sampled"), (1, "sampled"), (0, "matched")):
            wrong = deepcopy(plans)
            wrong[i][k] += 1
            self.assertFalse(audit.check_chain(wrong, frames, audit.REUSE)["passed"])
        for k in ("cameraCutRevision", "temporalEpoch", "sourceSceneRevision", "historyResetReasons", "frameSequence"):
            wrong = deepcopy(frames)
            wrong[4][k] += 1
            self.assertFalse(audit.check_chain(plans, wrong, audit.REUSE)["passed"])
        frames[3]["diffuseGI"]["historySampled"] = False
        self.assertFalse(audit.check_chain(plans, frames, audit.REUSE)["passed"])

    def test_false_presentation_before_readback_must_not_hide_behind_zero_marks(self):
        plans, frames = track()
        for index, key, value in ((0, "abandoned", 1), (3, "committed", 0), (23, "qualified", 0),
                                  (70, "abandoned", 1), (85, "scene", 2)):
            with self.subTest(key=key), patch.dict(plans[index], {key:value}):
                check = audit.check_chain(plans, frames, audit.REUSE)
                self.assertTrue(check["startupInterventionAbsent"])
                self.assertFalse(check["passed"])

    def test_pre_cut_holds_every_plane_and_actual_rgb_independently(self):
        a = dict(frames=[dict(tick=t, cutViewHex="v", imageSha256="a",
                  linear={k:dict(plane="a") for k in audit.cold.stages.STAGES}) for t in range(105,109)])
        b = deepcopy(a)
        c = dict(frames=[dict(tick=t, versionDelta=dict(rgb8=dict(differentPixels=0),
            planes={k:dict(planeExact=True) for k in audit.cold.stages.STAGES})) for t in range(105,109)])
        def read(_, row):
            return np.full((3, 3, 3), int(row["imageSha256"] != "a"), dtype=np.uint8)
        with patch.object(audit.cold.audit, "read_rgb", read), patch.object(audit.cold.capture, "work", return_value={}):
            self.assertTrue(audit.pre_cut(a, b, c)["passed"])
            b["frames"][1]["linear"]["temporal"]["plane"] = "b"
            with self.assertRaises(ValueError):
                audit.pre_cut(a, b, c)
            c["frames"][1]["versionDelta"]["planes"]["temporal"]["planeExact"] = False
            b["frames"][2]["imageSha256"] = "c"
            c["frames"][2]["versionDelta"]["rgb8"]["differentPixels"] = 9
            result = audit.pre_cut(a, b, c)
            self.assertFalse(result["passed"])
            self.assertFalse(result["frames"][1]["checks"]["linear"])
            self.assertFalse(result["frames"][2]["checks"]["rgb8"])

    def test_registration_must_preserve_negative_evidence_and_exact_commands(self):
        ledger, files = reports()
        def read(path, expected):
            raw = files[path]
            self.assertEqual(audit.digest(raw), expected)
            return raw
        with patch.object(audit, "checked_bytes", side_effect=read):
            pins, windows, original = audit.registered(ledger, "cut56d", "cut56e", "dx12")
            self.assertEqual((len(pins), len(windows)), (5, 2))
            self.assertFalse(original["passed"])
            feature = ledger["features"][0]
            for record, change in ((feature["evidence"][-1], dict(exitCode=0)),
                                   (feature["evidence"][0], dict(result="passed")),
                                   (feature["verification"][1], dict(command="another reader"))):
                with patch.dict(record, change), self.assertRaises(ValueError):
                    audit.registered(ledger, "cut56d", "cut56e", "dx12")


if __name__ == "__main__":
    unittest.main()
