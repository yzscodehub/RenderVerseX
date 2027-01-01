"""In-memory controls for static instance demand and the page target format."""
import struct
import unittest

import working_set as ws
import numpy as np


A = "1"*64
B = "2"*64


class WorkingSetTests(unittest.TestCase):
    def make_table(self):
        table = np.zeros((17, 11), dtype="<u4")
        table[:16, 0] = 211
        table[16, 0] = 212
        table[:16, 2] = 11
        table[16, 2] = 12
        table[:, 3] = np.arange(17)*128
        table[:, 4] = 128
        table[:, 5:].view("<f4")[:] = [0., 0., .49, .02, .02, .51]
        return table

    def test_pages_preserve_section_material_and_cover_every_leaf(self):
        table = self.make_table()
        for size, expected in ((128, 17), (2048, 2)):
            pages, ranges = ws.pages_for(table, {211, 212}, size)
            self.assertEqual(len(pages), expected)
            self.assertEqual(sum(p.triangles for p in pages), 2176)
            self.assertEqual(sum(p.leaf_count for p in pages), len(table))
            self.assertEqual(pages[ranges[212].start].material, 12)
        broken = table.copy()
        broken[1, 2] = 12
        with self.assertRaisesRegex(ValueError, "crosses material or section"):
            ws.pages_for(broken, {211}, 2048)

    def test_instances_share_page_but_second_visible_instance_is_not_lost(self):
        pages, ranges = ws.pages_for(self.make_table(), {211, 212}, 2048)
        world = np.eye(4)
        off = world.copy()
        off[0, 3] = 8.
        actors = [ws.Instance(1, 0, 211, off), ws.Instance(2, 0, 211, world),
                  ws.Instance(3, 0, 211, world), ws.Instance(3, 1, 212, off)]
        wanted, trials, visible = ws.demand(pages, ranges, actors, np.eye(4))
        self.assertEqual(wanted.tolist(), [0])
        self.assertEqual(trials, 4)
        self.assertEqual(visible, [2, 0, 0])
        with self.assertRaisesRegex(ValueError, "Duplicate instance identity"):
            ws.demand(pages, ranges, actors+[actors[1]], np.eye(4))

    def test_catalog_binds_asset_and_detects_omitted_or_aliased_page(self):
        pages, _ = ws.pages_for(self.make_table(), {211, 212}, 2048)
        blob = ws.encode_catalog(pages, 2048, A, B, A)
        ws.verify_catalog(blob, 2048, A, B, A, pages)
        with self.assertRaisesRegex(ValueError, "catalog identity"):
            ws.verify_catalog(blob, 2048, A, B, B, pages)
        with self.assertRaisesRegex(ValueError, "catalog length"):
            ws.verify_catalog(blob[:-ws.PAGE_ROW.size], 2048, A, B, A, pages)
        blob[-ws.PAGE_ROW.size:] = blob[ws.PAGE_HEADER.size:ws.PAGE_HEADER.size+ws.PAGE_ROW.size]
        with self.assertRaisesRegex(ValueError, "changed catalog page"):
            ws.verify_catalog(blob, 2048, A, B, A, pages)

    def test_clip_planes_keep_straddling_and_reject_far(self):
        camera = np.eye(4)
        pages = np.array([[.99, 0, .1, 1.2, .1, .2], [0, 0, 1.3, .1, .1, 1.5],
                          [1.001, 0, .2, 1.002, .1, .3], [-4, 0, .2, -3., .1, .4]])
        self.assertEqual(ws.select(ws.view_planes(camera), np.eye(4), pages).tolist(), [True, False, True, False])

    def test_targets_fail_closed_on_duplicate_identity_and_missing_page(self):
        values = [(True, np.array([0, 1], dtype="<u4")), (False, np.array([1], dtype="<u4"))]
        encoded = ws.encode_targets(A, B, 2, values)
        self.assertEqual(len(ws.decode_targets(encoded, A, B, 2, values)), 2)
        with self.assertRaisesRegex(ValueError, "Wrong target source identity"):
            ws.decode_targets(encoded, B, A, 2)
        with self.assertRaisesRegex(ValueError, "Truncated target"):
            ws.decode_targets(encoded[:-1], A, B, 2)
        missing = ws.encode_targets(A, B, 2, [(True, values[0][1][:1]), values[1]])
        with self.assertRaisesRegex(ValueError, "Omitted or extra target page"):
            ws.decode_targets(missing, A, B, 2, values)
        bad = bytearray(encoded)
        struct.pack_into("<I", bad, ws.TARGET_HEADER.size+ws.TARGET_FRAME.size+4, 0)
        with self.assertRaisesRegex(ValueError, "Duplicate"):
            ws.decode_targets(bad, A, B, 2)

    def test_source_hash_and_cold_vs_increment_are_separate(self):
        with self.assertRaisesRegex(ValueError, "companion identity"):
            ws.cluster_rows(b"incorrect archive", A, B, [])
        catalog, ranges = ws.pages_for(self.make_table(), {211, 212}, 2048)
        meshes = [ws.Mesh("fixture", 1, 1, 120, 12, False)]*213
        actors = [ws.Instance(i, 0, i, np.eye(4)) for i in (211, 212)]
        frames = [dict(step=i, label="fixture", cut=(i != 1)) for i in range(3)]
        targets = np.array([0]), np.array([0, 1]), np.array([0, 1])
        report, rows = ws.summarize(catalog, targets, frames, actors, meshes)
        self.assertEqual(report["all"]["retainedSourceL0"]["indexBytes"], 24)
        self.assertEqual(report["all"]["catalog"]["rawIndexBytes"], 26112)
        self.assertEqual(rows[2]["cohorts"]["all"]["enteredSincePrevious"]["pages"], 0)
        self.assertEqual(rows[2]["cohorts"]["all"]["coldAfterCut"]["pages"], 2)
        io = report["all"]["additionalIndexOnlySidecar"]
        self.assertEqual(io["coldStartReadBytes"], 2048*12)
        self.assertEqual(io["noEvictionReadBytes"], 26112)
        self.assertEqual(io["previousFrameOnlyReadBytes"], 26112)
        self.assertEqual(io["flushOnCutPreviousFrameOnlyReadBytes"], 52224)

    def test_other_mesh_and_revisits_are_counted_independently(self):
        table = self.make_table()
        table[16, 0] = 213
        pages, _ = ws.pages_for(table, {211, 213}, 2048)
        actors = [ws.Instance(i, 0, i, np.eye(4)) for i in (211, 213)]
        frames = [dict(step=i, label="fixture", cut=i == 0) for i in range(3)]
        targets = [np.array([i]) for i in (1, 0, 1)]
        meshes = [ws.Mesh("fixture", 1, 1, 120, 12, False)]*214
        report, rows = ws.summarize(pages, targets, frames, actors, meshes)
        self.assertEqual(report["212"]["catalog"]["pages"], 0)
        self.assertEqual(report["other"]["catalog"]["pages"], 1)
        self.assertEqual(rows[-1]["cohorts"]["other"]["firstUseNoEviction"]["pages"], 0)
        io = report["other"]["additionalIndexOnlySidecar"]
        self.assertEqual(io["noEvictionReadBytes"], 128*12)
        self.assertEqual(io["previousFrameOnlyReadBytes"], 2*128*12)

    def test_authored_walkway_endpoints_and_explicit_cuts(self):
        layout = dict(walkthrough=dict(waypoints=[[0, 2, 2], [1, 3, 0], [2, 1, -2]], speedZ=3),
                      river=[[-20, 1, 0, 4], [10, 1, 0, 4]])
        lens = dict(verticalFieldOfViewDegrees=50, nearPlane=.07, farPlane=400, position=[0, 0, 1], target=[0, 0, -1])
        frames = ws.route(layout, dict(hero=lens, forest=lens, walkthrough=lens))
        self.assertEqual([f["label"] for f in frames if f["cut"]], ["hero", "forest", "walkthrough", "hero-return"])
        self.assertEqual(frames[2]["pose"]["position"], layout["walkthrough"]["waypoints"][0])
        self.assertEqual(frames[-2]["pose"]["position"], layout["walkthrough"]["waypoints"][-1])
        self.assertEqual(frames[3]["sourceTick"], ws.SOURCE_TICK_STRIDE)


if __name__ == "__main__":
    unittest.main()
