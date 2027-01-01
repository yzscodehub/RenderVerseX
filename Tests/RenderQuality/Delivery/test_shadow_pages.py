"""Synthetic local-shadow observations. No renderer, filesystem output or GPU."""
from copy import deepcopy
from pathlib import Path
import unittest
from unittest.mock import patch

import numpy as np

import shadow_pages as audit


def row(tick=118, request=1, frame=501, draws=196):
    return dict(tick=tick, frameSequence=frame, requestId=request, localShadowDraws=draws,
                sourceSceneRevision=3, surfaceGeneration=1, configurationRevision=2, sceneRuntimeId=1,
                cameraIdentity=1, sceneGI=dict(lightContentKey=7), diffuseGI=dict(historySampled=True, rays=8, hits=7),
                jitterX=0., jitterY=.25, visibleObjects=140, opaqueDraws=114, transparentDraws=26, shadowDraws=315,
                vegetationVelocityDraws=0, submission={}, executedObjectIdHash=5, transparentOrderHash=3,
                image="shot.ppm", imageSha256="a"*64)


def packet(r, mode="demand", n=2, source=0, instance=11):
    layers = 32 if mode == "full" and n else n
    size = layers*1024*1024*4
    return dict(frame=r["frameSequence"], request=r["requestId"], mode=audit.MODES[mode],
                plan=900+r["frameSequence"], generation=4, capacity=32, pages=n, planned=layers, layers=layers,
                recorded=0 if source else n, reused=n if source else 0, draws=r["localShadowDraws"], source=source,
                instance=instance if n else 0, bytes=size, charged=size if mode == "cache" else 0, receivers=int(n>0),
                submitted=1, presented=1, pool=200000000, memorySupported=1, memory=900000000, budget=12000000000)


def line(a):
    return "[12:13:14] [RENDER] [info] RVX_LOCAL_ATLAS "+" ".join(f"{k}={a[k]}" for k in audit.FIELDS)


def window(case="station", mode="cache", reuse=True):
    _, end, length = audit.CASES[case]
    rows, packets = [], []
    first = None
    first_frame = 501 + (end - 120)
    for i, tick in enumerate(range(end-length+1, end+1)):
        n = audit.expected_pages(case, tick)
        hit = mode == "cache" and n and first is not None and reuse
        r = row(tick, i+1, first_frame+i, 0 if hit or not n else 475 if n == 3 else 196)
        if case.startswith("north-"):
            r["sceneGI"]["lightContentKey"] = 7 if n else 8
            r["sourceSceneRevision"] = 3+int(i >= 4)
        instance = 100+i if not hit else first+100
        a = packet(r, mode, n, rows[first]["frameSequence"] if hit else 0, instance)
        if n and first is None:
            first = i
        rows.append(r)
        packets.append(a)
    return rows, packets


def read(rows, packets, case="station", mode="cache"):
    log = "\n".join(line(a) for a in packets).encode()
    return audit.atlas_window(log, rows, case, mode)


def state(mode, reuse=True, case="station"):
    rows, packets = window(case, mode, reuse)
    for r, a in zip(rows, read(rows, packets, case, mode), strict=True):
        r["atlas"] = a
    return dict(case=case, scene=audit.CASES[case][0], backend="dx12", mode=mode, frames=rows,
                runId="test-"+mode, assets={}, camera={}, fixedTime={}, profileHash=1, materials=53)


class AtlasTests(unittest.TestCase):
    def test_registered_layout_and_no_geometry_or_timing_arguments(self):
        self.assertEqual(len(audit.TRIALS), 32)
        self.assertEqual(sum(mode != "demand" for _, mode, _ in audit.TRIALS), 18)
        for case, mode, api in audit.TRIALS:
            label, args, relative, command = audit.task("shadow72a", (case, mode, api))
            self.assertIn(label, command)
            self.assertEqual(args[-1], relative)
            stem = Path("shots")/(audit.CASES[case][0]+"-deferred")
            launch = audit.arguments(stem, case, mode, api)
            for key, value in (("--width", "2560"), ("--height", "1440"), ("--local-shadow-study", mode),
                    ("--capture-window", str(audit.CASES[case][2])), ("--capture-tick", str(audit.CASES[case][1])),
                    ("--scene-gi", "diffuse"), ("--scene-gi-samples", "1"), ("--render-budget-mib", "4096"),
                    ("--view", "hero" if audit.CASES[case][1] == 120 else "walkthrough")):
                self.assertEqual(launch.count(key), 1)
                self.assertEqual(launch[launch.index(key)+1], value)
            self.assertFalse({"--geometry-surfaces", "--virtual-geometry", "--benchmark-frame-series"} & set(launch))
        for case in ("room", "gorge", "north-on", "north-off", "gorge-lod"):
            with self.assertRaises(ValueError):
                audit.task("shadow72a", (case, "full", "dx12"))

    def test_active_redraw_extent_capacity_and_per_request_identity(self):
        r = row()
        for case, count in (("station", 2), ("bistro", 3)):
            for mode in ("full", "demand"):
                p = packet(r, mode, count)
                a = audit.atlas_line(line(p), r, case, mode)
                self.assertEqual(a["layers"], 32 if mode == "full" else count)
                self.assertEqual(a["bytes"], a["layers"]*4194304)
                for key in ("frame", "request", "mode", "capacity", "pages", "planned", "layers", "draws",
                            "recorded", "source", "bytes", "charged", "receivers", "submitted", "presented"):
                    with self.subTest(field=key), self.assertRaises(ValueError):
                        audit.atlas_line(line(dict(p, **{key:p[key]+1})), r, case, mode)
                for key in ("instance", "plan", "generation", "budget"):
                    with self.assertRaises(ValueError):
                        audit.atlas_line(line(dict(p, **{key:0})), r, case, mode)

    def test_zero_page_is_not_an_allocation_or_missing_memory_sample(self):
        r = row(draws=0)
        p = packet(r, "cache", 0)
        for plan, generation, capacity in ((0, 0, 0), (19, 2, 32)):
            a = dict(p, plan=plan, generation=generation, capacity=capacity)
            audit.atlas_line(line(a), r, "room", "cache")
        for key in audit.OBSERVED:
            with self.subTest(field=key), self.assertRaises(ValueError):
                audit.atlas_line(line(dict(p, **{key:1})), r, "room", "cache")
        p.update(memorySupported=0, memory=0, budget=0)
        audit.atlas_line(line(p), r, "gorge", "cache")
        with self.assertRaises(ValueError):
            audit.atlas_line(line(dict(p, memory=1)), r, "gorge", "cache")

    def test_exact_order_no_missing_extra_or_malformed_lines(self):
        rows, packets = window()
        for bad in (packets[:-1], packets+packets[:1], packets[::-1], [packets[0], packets[0], packets[2]]):
            with self.assertRaises(ValueError):
                read(rows, bad)
        clean = line(packets[0])
        for bad in (clean+" mode=3", clean.replace("plan=", "plan=-"), clean.replace("generation=4", "generation=true"),
                    clean.replace("budget=12000000000", "budget="+str(1 << 64)), clean.replace("mode=3 ", "")):
            with self.assertRaises(ValueError):
                audit.atlas_line(bad, rows[0], "station", "cache")

    def test_observed_and_external_sources_remain_distinct(self):
        rows, packets = window()
        self.assertEqual([a["sourceObserved"] for a in read(rows, packets)], [None, True, True])
        for r, p in zip(rows, packets, strict=True):
            r["localShadowDraws"] = 0
            p.update(recorded=0, reused=2, draws=0, source=481)
        self.assertEqual([a["sourceObserved"] for a in read(rows, packets)], [False]*3)
        packets[1]["source"] = 482
        with self.assertRaises(ValueError):
            read(rows, packets)

    def test_reuse_requires_an_actual_matching_retained_atlas(self):
        rows, packets = window()
        for key, value in (("source", 502), ("source", 0), ("recorded", 1), ("reused", 1), ("generation", 6),
                           ("instance", 101), ("charged", 0), ("charged", 8388607), ("plan", packets[0]["plan"])):
            with patch.dict(packets[1], {key:value}), self.subTest(field=key), self.assertRaises(ValueError):
                read(rows, packets)
        for key in ("cameraIdentity", "configurationRevision", "surfaceGeneration", "sourceSceneRevision"):
            with patch.dict(rows[1], {key:99}), self.assertRaises(ValueError):
                read(rows, packets)
        for mode in ("full", "demand"):
            r = row(draws=0)
            p = packet(r, mode, source=451)
            with self.assertRaises(ValueError):
                audit.atlas_line(line(p), r, "station", mode)

    def test_event_window_does_not_admit_a_frame_before_its_tick(self):
        rows, packets = window("north-off")
        for i, (r, a) in enumerate(zip(rows, packets, strict=True)):
            r["frameSequence"] = a["frame"] = 501 + i
        with self.assertRaisesRegex(ValueError, "frameSequence"):
            read(rows, packets, "north-off")

    @patch.object(audit.scene, "image_bytes", return_value=np.zeros((4, 3), np.uint8))
    def test_compare_reads_the_original_arm_and_frame(self, image):
        left, right = state("demand"), state("cache")
        for arm in (left, right):
            for item in arm["frames"]:
                item["image"] = f"shot-{item['tick']}.ppm"
        self.assertTrue(audit.pair(left, right)["passed"])
        self.assertEqual([c.args for c in image.call_args_list],
            [(audit.scene.CAPTURES/arm["runId"]/item["image"], item["imageSha256"])
             for i in range(3) for arm in (left, right) for item in [arm["frames"][i]]])

    def test_switches_change_exactly_on_the_registered_tick(self):
        for case, active in (("north-on", 12), ("north-off", 4), ("gorge-lod", 0)):
            rows, packets = window(case)
            observations = read(rows, packets, case)
            self.assertEqual(sum(bool(a["pages"]) for a in observations), active)
        rows, packets = window("north-on")
        packets[4].update(source=500, recorded=0, reused=2, draws=0)
        rows[4]["localShadowDraws"] = 0
        with self.assertRaises(ValueError):
            read(rows, packets, "north-on")

    def test_cache_graph_must_not_claim_redraws(self):
        page = audit.PAGE_PASS
        audit.local_graph({4:[page, page, "GBufferPass"]}, dict(recorded=2))
        audit.local_graph({4:["GBufferPass"]}, dict(recorded=0))
        for bad in ({4:[page, "GBufferPass"]}, {4:["GBufferPass", page, page]},
                    {4:["GBufferPass"], 5:[page, page]}, {4:[page, page, "GBufferPass", "VirtualGeometryCullLeaves"]}):
            with self.assertRaises(ValueError):
                audit.local_graph(bad, dict(recorded=2))

    @patch.object(audit.scene, "image_bytes", return_value=np.zeros((4, 3), np.uint8))
    def test_misses_are_complete_but_cannot_demonstrate_reuse(self, _):
        baseline = state("demand")
        self.assertTrue(audit.pair(baseline, state("full"))["passed"])
        self.assertTrue(audit.pair(baseline, state("cache"))["passed"])
        miss = audit.pair(baseline, state("cache", False))
        self.assertTrue(miss["noReuseFailure"])
        self.assertFalse(miss["passed"])
        self.assertTrue(audit.pair(state("demand", case="room"), state("cache", case="room"))["passed"])
        changed = deepcopy(state("cache"))
        changed["frames"][1]["diffuseGI"]["rays"] += 1
        self.assertFalse(audit.pair(baseline, changed)["passed"])

    def test_image_mismatch_preserved_as_a_failed_comparison(self):
        left, right = state("demand"), state("cache")
        right["frames"][0]["imageSha256"] = "f"*64
        a, b = np.zeros((4, 3), np.uint8), np.zeros((4, 3), np.uint8)
        b[1, 2] = 10
        with patch.object(audit.scene, "image_bytes", side_effect=[a, b, a, a, a, a]):
            pair = audit.pair(left, right)
        self.assertFalse(pair["passed"])
        self.assertEqual(pair["frames"][0]["rgb8"]["differentPixels"], 1)
        self.assertTrue(pair["frames"][0]["sameWork"])


if __name__ == "__main__":
    unittest.main()
