"""CPU controls for the scope and evidence of the Forest bound omission."""

from copy import deepcopy
import unittest

import run_bounds as bounds
import query_rows


def member_rows(view, *, omit_wall=False):
    rows = []
    for sequence, completion in ((100, 130), (101, 131)):
        for layer, (draws, nodes) in enumerate(bounds.run_order.LAYERS[view]):
            if layer == 0 and omit_wall:
                draws -= 1
                nodes = tuple(node for node in nodes if node != 79)
            members, _ = bounds.run_order.masks(nodes, layer, "original")
            rows.append([str(value) for value in (sequence, completion, layer, draws, members, 0, 1)])
    return rows


def omitted_frames():
    stock = bounds.gorge.read_reference()["frames"]["forest"]
    candidate = deepcopy(stock)
    for ordinal, row in enumerate(candidate):
        row.update(frameSequence=201+ordinal, requestId=1+ordinal, sceneRuntimeId=1, cameraIdentity=8,
                   sourceSceneRevision=2, surfaceGeneration=1, configurationRevision=1)
        row["visibleObjects"] -= 1
        row["opaqueDraws"] -= 1
        row["submission"]["directOpaqueDraws"] -= 1
    return stock, candidate


class BoundsAuditTests(unittest.TestCase):
    def test_only_the_forest_main_member_is_absent(self):
        for view, omit_wall in (("hero", False), ("forest", False), ("forest", True)):
            rows = member_rows(view, omit_wall=omit_wall)
            self.assertEqual(bounds.verify_members(rows, view, [100, 101], omit_wall=omit_wall), {100: 130, 101: 131})
        rows = member_rows("forest", omit_wall=True)
        with self.assertRaisesRegex(ValueError, "layer 0"):
            bounds.verify_members(rows, "forest", [100, 101])
        rows[2][4] = str(int(rows[2][4]) & ~(1 << (79-65)))
        with self.assertRaisesRegex(ValueError, "layer 2"):
            bounds.verify_members(rows, "forest", [100, 101], omit_wall=True)

    def test_interfering_index_binding_or_stale_completion_is_refused(self):
        rows = member_rows("hero")
        rows[3][5] = "1"
        with self.assertRaisesRegex(ValueError, "changed index binding"):
            bounds.verify_members(rows, "hero", [100, 101])
        rows = member_rows("hero")
        rows[4][1] = rows[0][1]
        with self.assertRaisesRegex(ValueError, "stale"):
            bounds.verify_members(rows, "hero", [100, 101])

    def test_capture_keeps_pixels_and_every_other_replay_field(self):
        stock, candidate = omitted_frames()
        self.assertTrue(all(row["equal"] for row in bounds.gorge.compare_frames(candidate, stock, False, omit_wall=True)))
        with self.assertRaisesRegex(ValueError, "camera, draw work"):
            bounds.gorge.compare_frames(candidate, stock, False)
        candidate[0]["imageSha256"] = "0" * 64
        with self.assertRaisesRegex(ValueError, "stock pixels"):
            bounds.gorge.compare_frames(candidate, stock, False, omit_wall=True)
        candidate[0]["imageSha256"] = stock[0]["imageSha256"]
        candidate[1]["shadowDraws"] -= 1
        with self.assertRaisesRegex(ValueError, "camera, draw work"):
            bounds.gorge.compare_frames(candidate, stock, False, omit_wall=True)

    def test_query_capture_preserves_jitter_shadow_and_view(self):
        stock, candidate = omitted_frames()
        projection = {"frames": [{
            "tick": row["tick"], "jitterPixels": [row["jitterX"], row["jitterY"]],
            "observedSceneDrawTotals": {"opaque": row["opaqueDraws"], "shadow": row["shadowDraws"]},
        } for row in stock]}
        result = {"schema": "RVX.GorgeGeometry.Capture.v1", "passed": True, "mode": "stats",
                  "view": "forest", "frames": candidate}
        self.assertEqual(query_rows.capture_frames(result, projection, omit_wall=True), candidate)
        candidate[1]["jitterX"] += .01
        with self.assertRaisesRegex(ValueError, "jitter or workload"):
            query_rows.capture_frames(result, projection, omit_wall=True)
        result["view"] = "hero"
        with self.assertRaisesRegex(ValueError, "Only Forest"):
            query_rows.capture_frames(result, projection, omit_wall=True)

    def test_profile_requires_six_walls_and_one_less_visible_and_direct_draw(self):
        profile = bounds.profile_gorge
        guard = dict(opaque=424, wall=6, control=14, wallSlot=453, controlSlot=454, valid=1,
                     wallIndices=6*460416, controlIndices=14*60522)
        self.assertEqual(profile.check_guards({101: guard}, [101], [424], "forest", omit_wall=True)["wall"], 6)
        with self.assertRaisesRegex(ValueError, "guard"):
            profile.check_guards({101: dict(guard, wall=7)}, [101], [424], "forest", omit_wall=True)
        counts = {"visibleObjects": 424, "directOpaqueDraws": 424, "directionalShadowDraws": 1082, "localShadowDraws": 0}
        summary = {"work": {name: dict(min=value, max=value) for name, value in counts.items()}}
        profile.check_bound_work(summary, "passes", "forest", omit_wall=True)
        summary["work"]["visibleObjects"]["max"] += 1
        with self.assertRaisesRegex(ValueError, "visibility or shadow"):
            profile.check_bound_work(summary, "passes", "forest", omit_wall=True)


if __name__ == "__main__":
    unittest.main()
