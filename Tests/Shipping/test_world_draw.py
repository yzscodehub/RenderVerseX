"""Synthetic rejections for the independent Shipping World test. Never launches an executable."""
from copy import deepcopy
import unittest
from unittest.mock import patch
from xml.etree import ElementTree

import verify_world_draw as check


def model():
    def frame(n, capture):
        row = dict.fromkeys(check.FIELDS, 1)
        return dict(row, frameSequence=n, submitted=n, presented=n, captureId=capture)
    warmup = dict(frame(1, 0), directDraws=0, executedDraws=0, objectCount=0)
    empty = dict(frame(2, 1), directDraws=0, executedDraws=0, objectCount=0)
    draws = [frame(i, 2 if i == 12 else 0) for i in range(5, 13)]
    return dict(schema="RVX_SHIPPING_WORLD_DRAW", schemaVersion=2, mode="model", preset=check.PRESET,
                frames=8, width=320, height=180, quality="Low", renderPath="Direct",
                requestedBackend="DX12", actualBackend="DX12", fallbackUsed=False, softwareAdapter=False,
                softwareAdapterAllowed=False, cookedLoadSucceeded=True, sourceLoadRejected=True, shutdownClean=True,
                model="cooked://R7Triangle.rva", shaderProvider="CookedShaderArtifactV2",
                adapterName="hardware", shaderLoads=3, shaderPixelLoads=1, shaderVertexLoads=1,
                adoption=dict(dict.fromkeys(check.ADOPTION, 1), firstPresented=4), warmup=warmup, empty=empty, draws=draws)


class DrawProof(unittest.TestCase):
    def test_shipping_smoke_junit_must_bind_the_current_executable(self):
        def junit(*cases):
            suite = ElementTree.Element("testsuite")
            for name, output in cases:
                case = ElementTree.SubElement(suite, "testcase", name=name, status="run")
                ElementTree.SubElement(case, "system-out").text = output
            return ElementTree.tostring(suite)

        binary = "a" * 64
        marker = check.SMOKE_BINARY_MARKER + binary
        smoke = check.SMOKE_TEST
        valid = junit((smoke, "startup\n" + marker + "\n"))
        self.assertEqual(check.verify_smoke_consumer(valid, binary), binary)
        with self.assertRaisesRegex(ValueError, "differs from the original smoke executable"):
            check.verify_smoke_consumer(valid, "b" * 64)
        for substitute in (
            junit((smoke, "startup only\n")),
            junit((smoke, marker + "\n" + marker + "\n")),
            junit(("Shipping.ProxySmoke", marker)),
            junit((smoke, "startup only\n"), ("Shipping.ProxySmoke", marker)),
            junit((smoke, marker), ("Shipping.ProxySmoke", marker)),
        ):
            with self.subTest(junit=substitute), self.assertRaises(ValueError):
                check.verify_smoke_consumer(substitute, binary)

    def test_shipping_source_must_match_the_frozen_fingerprint(self):
        frozen = dict(algorithm="sha256:path-state-content-v1", digest="a" * 64, fileCount=100)
        with patch.object(check, "working_source_fingerprint", return_value=frozen.copy()):
            check.verify_source_fingerprint(frozen)
        for changed in (dict(frozen, digest="b" * 64), dict(frozen, fileCount=101)):
            with self.subTest(fingerprint=changed), patch.object(
                check, "working_source_fingerprint", return_value=changed
            ), self.assertRaisesRegex(ValueError, "Current product source differs"):
                check.verify_source_fingerprint(frozen)

    def test_world_and_frame_identity(self):
        sample = model()
        check.presentation(sample)
        for k, v in (("sourceLoadRejected", False), ("shutdownClean", False), ("renderPath", "Auto"),
                     ("adapterName", ""), ("actualBackend", "Vulkan"), ("shaderLoads", 1),
                     ("fallbackUsed", 0), ("shaderVertexLoads", True), ("softwareAdapter", True),
                     ("cookedLoadSucceeded", False), ("quality", "High"), ("draws", sample["draws"][:-1])):
            with self.subTest(k=k), self.assertRaises(ValueError):
                check.presentation(dict(sample, **{k:v}))

    def test_wrong_world_camera_and_skipped_orders(self):
        sample = model()
        for k, bad in (("sceneRuntimeId", 2), ("cameraEntity", 2), ("configurationRevision", 2),
                       ("surfaceGeneration", 3), ("captureId", 2), ("executedDraws", 0),
                       ("objectCount", 0), ("directDraws", 2), ("submitted", 91), ("presented", 92)):
            trial = deepcopy(sample)
            trial["draws"][4][k] = bad
            with self.subTest(key=k), self.assertRaises(ValueError):
                check.presentation(trial)
        sample["draws"][3] = sample["draws"][2].copy()
        with self.assertRaises(ValueError):
            check.presentation(sample)

    def test_identical_empty_view_has_one_prior_presentation(self):
        doc = model()
        for key, value in (("captureId", 1), ("objectCount", 1), ("directDraws", 1), ("executedDraws", 1),
                           ("sceneRuntimeId", 9), ("cameraEntity", 8), ("configurationRevision", 7),
                           ("surfaceGeneration", 6), ("submitted", 2), ("presented", 2)):
            with self.subTest(key=key), self.assertRaises(ValueError):
                check.presentation(dict(doc, warmup=dict(doc["warmup"], **{key:value})))
        with self.assertRaises(ValueError):
            check.presentation(dict(doc, warmup=None))
        with self.assertRaises(ValueError):
            check.presentation(dict(doc, empty=dict(doc["empty"], frameSequence=3, submitted=3, presented=3)))

    def test_adoption_and_empty_control(self):
        doc = model()
        for key in check.ADOPTION:
            with self.subTest(key=key), self.assertRaises(ValueError):
                changed = dict(doc["adoption"], **{key:0})
                check.presentation(dict(doc, adoption=changed))
        with self.assertRaises(ValueError):
            check.presentation(dict(doc, empty=dict(doc["empty"], directDraws=1)))
        with self.assertRaises(ValueError):
            check.presentation(dict(doc, adoption=dict(doc["adoption"], firstPresented=8)))

    def test_nonzero_draw_alone_does_not_establish_visible_geometry(self):
        blank = check.HEADER + bytes(320*180*3)
        corner = bytearray(blank)
        corner[len(check.HEADER):len(check.HEADER)+1200] = bytes([255])*1200
        for image in (blank, blank[:-1], blank+b"\n", corner):
            with self.assertRaises(ValueError):
                check.image_delta(blank, image)
        visible = bytearray(blank)
        with self.assertRaises(ValueError):
            check.image_delta(blank, check.HEADER + bytes([110])*(320*180*3))
        for y in range(60,111):
            for x in range(160-(y-59),161+(y-59)):
                visible[len(check.HEADER)+(y*320+x)*3] = 110
        self.assertEqual(check.image_delta(blank, visible),
                         dict(changedPixels=2703, centerChangedPixels=576, maxChannelDelta=110,
                              interiorPixels=1496, interiorChangedPixels=1496, backgroundPixels=47616,
                              backgroundChangedPixels=0))

    def test_negative_must_reach_the_intended_failure_and_publish_nothing(self):
        check.reject_empty(1, "", check.BAD, False)
        for args in ((0, "", check.BAD, False), (1, "", "missing device", False), (1, "", check.BAD, True),
                     (1, check.BAD, "", False), (1, "", check.BAD+"\n"+check.BAD, False)):
            with self.assertRaises(ValueError):
                check.reject_empty(*args)
        with self.assertRaises(ValueError):
            check.parse('{"frames":8,"frames":8}')


if __name__ == "__main__":
    unittest.main()
