"""Independent scalar checks for the offline lane model. All fixtures stay in memory."""
from copy import deepcopy
import json
import unittest
from unittest.mock import patch

import numpy as np

import probe_lane_cost as lane
from test_adaptive_capture import synthetic
from test_gorge_sampling import rgb


def scalar(masks, cells):
    """Walk bits exactly once without using the vector prefix or flattened pixel IDs."""
    rows, columns = masks.shape
    result = np.zeros((rows, columns*4), dtype=np.int32)
    for y in range(rows):
        for x in range(0, columns, cells):
            owner = 0
            for mask in masks[y, x:x+cells]:
                for bit in range(64):
                    if int(mask) & (1 << bit):
                        result[y, x*4+owner] += 1
                        owner = (owner+1) % (4*cells)
    return result


class LaneModelTests(unittest.TestCase):
    def test_extreme_masks_and_partial_coverage_counterexample(self):
        cases = lane.counterexamples()
        for layout in ("32x1", "8x4"):
            for group in ("1", "2", "4", "8"):
                def get(key):
                    return cases[key]["layouts"][layout][group]
                self.assertEqual(get("background")["includingProbes"]["rounds"], 0)
                self.assertIsNone(get("background")["fallback"]["fillFraction"])
                self.assertEqual(get("allProbes")["includingProbes"]["rounds"], 4)
                self.assertEqual(get("allProbes")["fallback"]["rounds"], 0)
                self.assertEqual(get("allFallback")["fallback"]["rounds"], 64)
                self.assertEqual(get("allFallback")["fallback"]["idleSlots"], 0)
                self.assertEqual(get("singleBit")["fallback"]["idleSlots"], 31)
                self.assertEqual(get("singleBit")["fallback"]["roundsSaved"], 0)
        case = cases["twoColumnsOfSixteen"]["layouts"]
        self.assertEqual(case["32x1"]["8"]["fallback"]["roundReduction"], .75)
        self.assertEqual(case["8x4"]["8"]["fallback"]["roundReduction"], 0)
        json.dumps(cases, allow_nan=False)

    def test_bit_order_prefixes_and_unbalanced_rows(self):
        rng = np.random.default_rng(2456)
        masks = rng.bit_generator.random_raw((8, 16))
        masks[0] = 0
        masks[0, 0] = (1 << 63) | (1 << 32) | (1 << 31) | 1
        masks[0, 8] = (1 << 64)-1
        masks[1, 0] = 0
        active = (rng.random(masks.shape) < .5)
        active[0] = False
        active[1, 0] = True
        model = lane.model(masks, active)
        counts, pixels = lane.counts_and_pixels(masks)
        self.assertEqual(pixels[:5].tolist(), [0, 31, 32, 63, 8*64])
        for cells in lane.GROUPS:
            expected = scalar(masks, cells)
            np.testing.assert_array_equal(lane.assign(counts, pixels, cells), expected)
            self.assertLessEqual(int(expected.max()), 16)
            for w, h in lane.LAYOUTS:
                summary = model["layouts"][f"{w}x{h}"][str(cells)]
                durations = []
                for y in range(0, len(masks), h):
                    for x in range(0, expected.shape[1], w):
                        work = expected[y:y+h, x:x+w].max()
                        probe = active[y:y+h, x//4:(x+w)//4].any()
                        durations.append((int(work), int(work)+int(probe)))
                for i, key in enumerate(("fallback", "includingProbes")):
                    item = summary[key]
                    rounds = sum(d[i] for d in durations)
                    self.assertEqual(item["rounds"], rounds)
                    self.assertEqual(item["idleSlots"], 32*rounds - len(pixels) - i*4*int(active.sum()))
                    self.assertEqual(item["roundsHistogram"], np.bincount(
                        [d[i] for d in durations], minlength=18).tolist())

    def test_missing_duplicate_reordered_and_cross_tile_targets_fail(self):
        masks = np.zeros((4, 8), dtype="<u8")
        masks[0, 0] = 0x303
        counts, pixels = lane.counts_and_pixels(masks)
        for bad in (pixels[:-1], pixels[::-1], np.array([0, 0, 8, 9]), np.array([0, 1, 8, 64])):
            with self.assertRaises(ValueError):
                lane.assign(counts, bad, 8)
        for bad in (masks[:, :-1], masks[:-1], masks.astype("<u4")):
            with self.assertRaises(ValueError):
                lane.model(bad, np.zeros_like(bad, dtype=bool))
        masks[0, 0] = (1 << 61)-1
        with self.assertRaises(ValueError):
            lane.model(masks, np.ones_like(masks, dtype=bool))

    def test_unpacked_mask_must_match_work(self):
        row = synthetic(lane.OBSERVE, cold=True)["frames"][0]
        words = np.zeros((lane.adaptive_map.TILES, 8), dtype="<u4")
        words[0, 0] = (1 << 29)-1
        words[0, 1] = 1 << 31
        words[1:3, 2] = 60 << 6
        masks, active = lane.plan(words, row)
        self.assertEqual(int(masks[0, 0]), (1 << 63) | ((1 << 29)-1))
        self.assertEqual(active.sum(), 2)
        words[0, 1] = 0
        with self.assertRaises(ValueError):
            lane.plan(words, row)

    def test_old_failures_remain_distinct_from_the_offline_model(self):
        runs = {}
        for arm in (lane.BASE, lane.OBSERVE):
            state = synthetic(arm, cold=True)
            state.update(studySha256=arm, **{key: arm for key in lane.control.audit.event.PINS})
            for row in state["frames"]:
                row["imageSha256"] = arm
            runs[arm] = state
        old = runs[lane.BASE]["frames"][0]
        old["diffuseGI"]["rays"] += 1
        old["sceneGI"]["sampling"]["gather"]["fallbackRays"] += 1
        data = np.zeros((lane.adaptive_map.TILES, 8), dtype="<u4")
        data[0, 0] = (1 << 30)-1
        data[1:3, 2] = 60 << 6
        for row in runs[lane.OBSERVE]["frames"]:
            row["adaptiveResult"].update(seed=2713, actualOmissions=0, plan=lane.digest(data[:, :4].tobytes()),
                                         map=lane.digest(data.tobytes()))

        def different(state, row):
            return rgb(state, row) + int(state["run"] == lane.OBSERVE)

        def capture(key, api, shot, arm, ledger, product):
            return runs[arm], b"fixture"

        with patch.object(lane.control, "capture", capture), patch.object(lane.control.audit, "read_rgb", different), \
                patch.object(lane.adaptive_map, "bind", return_value=[data]*3):
            pair = lane.control.compare("window", lane.BASE, lane.OBSERVE, runs, {})
            historical = dict(observations=deepcopy(runs), comparisons=[pair], passed=False, summary={})
            result = lane.inspect_shot("test", "dx12", "window", {}, {}, historical)
            self.assertFalse(result["historicalShotPassed"])
            self.assertFalse(result["comparison"]["checks"]["workExact"])
            self.assertFalse(result["comparison"]["checks"]["rgb8Exact"])
            self.assertEqual(result["masks"][0]["observeMinusGather"]["physicalRays"], -1)
            self.assertEqual(result["cost"]["totalDirections"], 3*38)
            json.dumps(result, allow_nan=False)
            pair["frames"][0]["before"]["physicalRays"] -= 1
            with self.assertRaises(ValueError):
                lane.inspect_shot("test", "dx12", "window", {}, {}, historical)


if __name__ == "__main__":
    unittest.main()
