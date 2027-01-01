"""Synthetic mixed-world counterexamples, without process, GPU or asset access."""
from copy import deepcopy
from hashlib import sha256
from pathlib import Path
import struct
import unittest
from unittest.mock import patch

import numpy as np

import mixture as audit


def lines():
    steps = [0, 0, 0, 1, 2, 3, 4, 5, 4, 3, 2, 1, 0, 0, 0, 0]
    return [f"RVX_MIXED_WORLD tick={tick} step={step} sign=41 chair=42 light=43 "
            f"enabled={int(tick < 110 or tick > 114)} signMesh=234 chairMesh=396"
            for tick, step in enumerate(steps, 105)]


def archive():
    # Three page records. Only the first of the two target pages can change.
    page = struct.Struct("<8IQ2I32s")
    header = struct.Struct("<8s8I2Q32s32s8s")
    size = 128+3*80+3*44
    sections, records, payload = bytearray(), bytearray(), bytearray()
    for i, mesh in enumerate((238, 239, 239)):
        triangle = struct.pack("<4I", int(i == 2), 1, 0, 2)
        records.extend(page.pack(mesh, 0, 7, i, 1, 3, 0, 2 if mesh == 239 else 1, size+len(payload),
                                 len(triangle), 1, sha256(triangle).digest()))
        payload.extend(triangle)
        sections.extend(struct.pack("<5I6f", mesh, 0, 7, i, 1, 0, 0, 0, 1, 1, 1))
    raw = bytearray(header.pack(b"RVXVGPG2", 2, 128, 65536, 128, 3, 3, 3, 240, size, size+len(payload),
                                b"\x12"*32, bytes(32), bytes(8)))+records+sections
    raw[88:120] = sha256(raw).digest()
    raw.extend(payload)
    descriptor = dict(scene="bistro-showcase", meshIndex=239, modelDigest="34"*32, meshDigest="12"*32,
                      directoryDigest=raw[88:120].hex(), pagesSha256=sha256(raw).hexdigest(),
                      maxResidentPages=12, maxInFlight=4)
    return bytes(raw), descriptor, size


def frame(tick):
    enabled = not 110 <= tick <= 114
    work = dict(zip(audit.scene.TABLES, audit.scene.SCENES[audit.NAME][2], strict=True))
    work.update(receivers=200, directionalCount=1, pointCount=14, spotCount=3 if enabled else 2, lightEvaluations=90,
                shadowRays=20, shadowVisible=10, shadowTruncated=0, tablesReused=True, litReflections=False,
                lightContentKey=7 if enabled else 8)
    gi = dict(featureId=13, requested=True, completed=True, historySampled=tick not in (110, 115), historyCommitted=True,
              frameSequence=tick+500, historyFrameSequence=tick+500, invalidSamples=0, failureMask=0,
              exposureStateContentHash=777, rays=400+tick, hits=300+tick, reflectedRays=0)
    return dict(tick=tick, frameSequence=tick+500, sceneGI=work, diffuseGI=gi, sceneGIRequest="diffuse", sceneGISamples=1)


def evidence(role):
    rows = []
    for index, event in enumerate(audit.events("\n".join(lines()), complete=True)):
        tick = event["tick"]
        surfaces = {name: sha256(f"{tick}-{name}".encode()).hexdigest() for name in audit.joint.SURFACES}
        rows.append(dict(tick=tick, request=index+1, event=event, sceneRevision=index+5,
            transport=audit.transport(frame(tick), event["enabled"]), surfaces=surfaces,
            direct=2100-int(role in audit.PAGED), jitter=[.1, -.2], camera=1, visible=2400,
            transparent=300, directionalDraws=399, localDraws=475 if event["enabled"] else 320,
            transparentOrderHash=100, executedObjectIdHash=15, image=f"{tick}.ppm", imageSha256="a"*64))
    return dict(scene=audit.NAME, role=role, backend="dx12", assets={}, host="x", commit="z", profileHash=2,
                fixedTime={}, runId=role, frames=rows)


class MixedTests(unittest.TestCase):
    def test_revised_opaque_order_preserves_direct_hash_abi(self):
        prefix, key = audit.joint.QUALIFICATION_PREFIX, audit.OPAQUE_SOURCE_ORDER
        largest = (1 << 64)-1
        direct = {"executedObjectIdHash": largest, key: largest}
        paged = dict(direct, executedObjectIdHash=None)
        self.assertEqual(audit.opaque_order(direct, False, prefix=prefix), largest)
        self.assertEqual(audit.opaque_order(paged, True, prefix=prefix), largest)
        for row, is_paged in ((dict(direct, executedObjectIdHash=7), False), (direct, True),
                              (paged, False), ({key: largest}, True), ({"executedObjectIdHash": None}, True)):
            with self.subTest(row=row, paged=is_paged), self.assertRaises(ValueError):
                audit.opaque_order(row, is_paged, prefix=prefix)
        for value in (None, 0, -1, True, "15", 15.0, 1 << 64):
            with self.subTest(value=value), self.assertRaises(ValueError):
                audit.opaque_order(dict(paged, **{key: value}), True, prefix=prefix)
        self.assertEqual(audit.opaque_order({"executedObjectIdHash": 15}, False), 15)
        with self.assertRaises(ValueError):
            audit.opaque_order(paged, True)

    @patch.object(audit.scene, "image_bytes", return_value=np.zeros((4, 3), np.uint8))
    def test_revised_comparison_checks_source_order_on_every_paired_frame(self, read):
        key = audit.OPAQUE_SOURCE_ORDER
        left, right = evidence("ordinary"), evidence("joint")
        for index, (direct, paged) in enumerate(zip(left["frames"], right["frames"], strict=True)):
            order = 15+index
            direct.update(executedObjectIdHash=order, **{key: order})
            paged.update(executedObjectIdHash=None, **{key: order})
        for prefix in ("joint09b","joint09c"):
            self.assertTrue(audit.compare_pair(left, right, prefix=prefix)["passed"])
        self.assertFalse(audit.compare_pair(left, right)["passed"])
        right["frames"][5][key] += 1
        for prefix in ("joint09b","joint09c"):
            comparison = audit.compare_pair(left, right, prefix=prefix)
            self.assertFalse(comparison["passed"])
            self.assertEqual(comparison["matchedWorkFrames"], 15)
            self.assertEqual((comparison["exactSurfaceFrames"], comparison["exactRGB8Frames"]), (16, 16))
            self.assertEqual(comparison["frames"][5]["changedControls"], [key])

    def test_revised_mixed_tasks_reject_an_original_registration(self):
        prefix = audit.joint.QUALIFICATION_PREFIX
        key, args, relative, cmd = audit.task("joint", "vulkan", prefix=prefix)
        self.assertEqual(key, "mixed09b-joint-vulkan")
        self.assertEqual(args[:2], ["--prefix", "joint09b"])
        self.assertEqual(audit.location("joint", "vulkan", prefix=prefix)[1], audit.scene.CAPTURES/key)
        self.assertEqual(audit.task(None, None, prefix=prefix)[0], "mixed09b-compare")
        task = dict(id=key, command=cmd, required=True, expectedArtifact=relative)
        ledger = dict(features=[dict(id="gfx-24", verification=[task])])
        self.assertEqual(audit.registered(ledger, "joint", "vulkan", prefix=prefix),
                         (key, audit.scene.ROOT/relative))
        task["command"] = audit.task("joint", "vulkan")[3]
        with self.assertRaises(ValueError):
            audit.registered(ledger, "joint", "vulkan", prefix=prefix)
        with self.assertRaises(ValueError):
            audit.task("joint", "vulkan", prefix="mixed09b")

    def test_ordered_mixed_cannot_reuse_the_b_command_or_omit_the_source_order(self):
        prefix = audit.joint.ORDERED_QUALIFICATION_PREFIX
        key, args, relative, cmd = audit.task("joint","vulkan",prefix=prefix)
        self.assertEqual(key,"mixed09c-joint-vulkan")
        self.assertEqual(args[:2],["--prefix","joint09c"])
        self.assertEqual(audit.location("joint","vulkan",prefix=prefix)[1],audit.scene.CAPTURES/key)
        task = dict(id=key,command=cmd,required=True,expectedArtifact=relative)
        ledger = dict(features=[dict(id="gfx-24",verification=[task])])
        self.assertEqual(audit.registered(ledger,"joint","vulkan",prefix=prefix),(key,audit.scene.ROOT/relative))
        task["command"] = audit.task("joint","vulkan",prefix="joint09b")[3]
        with self.assertRaises(ValueError):
            audit.registered(ledger,"joint","vulkan",prefix=prefix)
        with self.assertRaises(ValueError):
            audit.opaque_order({"executedObjectIdHash":None},True,prefix=prefix)

    def test_roles_and_diagnostic_scope(self):
        names = set()
        for role in audit.ROLES:
            for api in audit.joint.APIS:
                label, args, relative, command = audit.task(role, api)
                names.add(label)
                self.assertEqual(args[:2], ["--prefix", "joint09"])
                self.assertEqual(args[-1], relative)
                self.assertTrue(command.endswith(" ".join(args)))
                selected = None if role == "ordinary" else {"path": "private/descriptor.json"}
                launch = audit.arguments(Path("capture/shot"), api, selected)
                self.assertEqual("--virtual-geometry" in launch, selected is not None)
                for flag in ("--internal-mixed-world", "--showcase-tour", "--geometry-surfaces", "--validation"):
                    self.assertEqual(launch.count(flag), 1)
                for flag, value in (("--view", "hero"), ("--scene-gi", "diffuse"), ("--scene-gi-samples", "1"),
                                    ("--render-budget-mib", "4096"), ("--capture-window", "16"), ("--capture-tick", "120")):
                    self.assertEqual(launch[launch.index(flag)+1], value)
        self.assertEqual(len(names), 8)
        self.assertEqual(audit.task(None, None)[0], "mixed09-compare")
        with self.assertRaises(ValueError):
            audit.task(None, "dx12")

    def test_pressure_controls_isolate_one_target_payload_byte_without_resealing(self):
        raw, desc, start = archive()
        original = deepcopy(desc)
        tight, a, none = audit.variant(raw, desc, "tight")
        damaged, b, location = audit.variant(raw, desc, "damaged")
        self.assertEqual(tight, damaged)
        self.assertEqual((tight["maxResidentPages"], tight["maxInFlight"]), (2, 1))
        self.assertIsNone(none)
        self.assertEqual(a, raw)
        self.assertEqual(desc, original)
        self.assertEqual(location["page"], 1)
        self.assertEqual([i for i, (x, y) in enumerate(zip(a, b, strict=True)) if x != y], [start+20])
        self.assertEqual(a[start+20]^b[start+20], 255)
        self.assertEqual(tight["pagesSha256"], sha256(a).hexdigest())
        self.assertNotEqual(damaged["pagesSha256"], sha256(b).hexdigest())
        with self.assertRaises(ValueError):
            audit.variant(b, desc, "damaged")
        with self.assertRaises(ValueError):
            audit.variant(raw, dict(desc, meshIndex=238), "tight")
        with self.assertRaises(ValueError):
            audit.variant(raw, desc, "joint")

    def test_resealed_corrupt_target_does_not_become_a_control(self):
        raw, desc, start = archive()
        wrong = bytearray(raw)
        wrong[start+20] ^= 1
        with self.assertRaises(ValueError):
            audit.variant(wrong, dict(desc, pagesSha256=sha256(wrong).hexdigest()), "tight")
        with self.assertRaises(ValueError):
            audit.variant(raw, dict(desc, directoryDigest="0"*64), "damaged")

    def test_rejection_requires_exact_cause_and_no_positive_evidence(self):
        line = "RVX_MIXED_PAGE_REJECT diagnostic="+audit.CORRUPT
        result = audit.rejection(line, 1, None, "trial", "vulkan")
        self.assertEqual(result["outcome"], "rejected")
        self.assertFalse(result["virtualGeometryVerified"])
        for text, exit_code in (("", 1), ("failed", 1), (line, 0), (line, -5), (line, True),
                                (line+"\n"+line, 1), (line.replace("6)", "5)"), 1), (line+" extra", 1)):
            with self.subTest(text=text), self.assertRaises(ValueError):
                audit.rejection(text, exit_code, None, "trial", "vulkan")
        sample = dict(validationRunId="trial", sampleName=audit.NAME, requestedBackend="dx12", backend="dx12",
                      requestedRenderPath="direct", actualRenderPath="direct", width=2560, height=1440, showcaseTour=True,
                      renderDiagnostics=dict(virtualGeometryRequested=True, virtualGeometryDiagnostic=audit.CORRUPT,
                      virtualGeometryBatchCount=0, virtualGeometryCommandCount=0, virtualGeometry=None,
                      opaqueExecutionCompleted=True, opaqueExecutedDrawCountAvailable=True, opaqueExecutedDrawCount=3,
                      gpuDrivenOpaqueDirectDrawCount=3, renderPolicyExecutedTier="Direct", renderPolicyExecutionStatus="Completed"),
                      **{"pass": True})
        text = "\n".join([*lines(), line])
        self.assertEqual(audit.rejection(text, 0, sample, "trial", "dx12")["outcome"], "reportedL0Fallback")
        for k, value in (("virtualGeometry", {}), ("virtualGeometryBatchCount", 1), ("virtualGeometryCommandCount", 463),
                         ("virtualGeometryDiagnostic", ""), ("geometryPageActivity", {}), ("virtualGeometryBinding", {})):
            with patch.dict(sample["renderDiagnostics"], {k:value}), self.assertRaises(ValueError):
                audit.rejection(text, 0, sample, "trial", "dx12")

    def test_events_have_an_exact_path_and_stable_entity_bindings(self):
        log = lines()
        self.assertEqual(len(audit.events("\n".join(log), complete=True)), 16)
        for bad in (log[:-1], log+log[:1], log[::-1], log[1:]+log[:1]):
            with self.assertRaises(ValueError):
                audit.events("\n".join(bad), complete=True)
        for old, new in (("step=3", "step=2"), ("enabled=0", "enabled=1"), ("chair=42", "chair=41"),
                         ("light=43", "light=55"), ("signMesh=234", "signMesh=239"), ("sign=41", "sign=0")):
            bad = log.copy()
            bad[5] = bad[5].replace(old, new)
            with self.subTest(old=old), self.assertRaises(ValueError):
                audit.events("\n".join(bad), complete=True)

    def test_physical_work_may_change_but_must_follow_the_light(self):
        rows = evidence("ordinary")["frames"]
        audit.event_checks(rows)
        self.assertNotEqual(rows[0]["transport"]["rays"], rows[1]["transport"]["rays"])
        with patch.dict(rows[5]["transport"], lightContentKey=7), self.assertRaises(ValueError):
            audit.event_checks(rows)
        with patch.dict(rows[5], sceneRevision=rows[4]["sceneRevision"]), self.assertRaises(ValueError):
            audit.event_checks(rows)
        for tick in (110, 115):
            row = frame(tick)
            with patch.dict(row["diffuseGI"], historySampled=True), self.assertRaises(ValueError):
                audit.transport(row, tick == 115)
            with self.assertRaises(ValueError):
                audit.transport(row, tick == 110)
            with patch.dict(row["sceneGI"], shadowVisible=0), self.assertRaises(ValueError):
                audit.transport(row, tick == 115)

    @patch.object(audit.scene, "image_bytes", return_value=np.zeros((4, 3), np.uint8))
    def test_same_work_and_same_pixels_are_separate(self, image):
        left, right = evidence("ordinary"), evidence("joint")
        self.assertTrue(audit.compare_pair(left, right)["passed"])
        self.assertEqual(image.call_count,32)
        for j,item in enumerate((left,right)):
            first = item["frames"][0]
            self.assertEqual(image.call_args_list[j].args,
                             (audit.scene.CAPTURES/item["runId"]/first["image"],first["imageSha256"]))
        right["frames"][8]["surfaces"]["depth"] = "0"*64
        compared = audit.compare_pair(left, right)
        self.assertFalse(compared["passed"])
        self.assertEqual((compared["exactSurfaceFrames"], compared["exactRGB8Frames"]), (15, 16))
        right["frames"][9]["transport"]["hits"] += 1
        compared = audit.compare_pair(left, right)
        self.assertEqual(compared["matchedWorkFrames"], 15)
        with self.assertRaises(ValueError):
            audit.compare_pair(left, dict(right, frames=right["frames"][:-1]))


if __name__ == "__main__":
    unittest.main()
