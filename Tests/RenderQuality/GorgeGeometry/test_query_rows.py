import csv
import io
import json
from pathlib import Path
import unittest
from unittest.mock import patch

from query_rows import (CPU, HEADER, LAYERS, MATRIX, MESHES, STATS, TICKS, WINDOW, WRAP,
                        content_digest, read_capture, summarize_capture)


def fixture(mode="stats", process_offset=0):
    projection = dict(schema="RVX.N0.GeometryProjection.v1", camera={"id": "hero"}, extent=[2560, 1440],
                      meshes=[], instances=[], frames=[], inputs=dict(window="stock/hero.json", windowSha256="1"*64))
    matrices = {}
    for mesh, (triangles, material, count) in MESHES.items():
        projection["meshes"].append(dict(meshIndex=mesh, triangles=triangles, materialIndex=material))
        for i in range(count):
            node = mesh * 100 + i
            matrix = [[1, 0, 0, i+0.25], [0, 1, 0, 0], [0, 0, 1, 0], [0, 0, 0, 1]]
            projection["instances"].append(dict(meshIndex=mesh, nodeIndex=node, meshOrdinal=0, submeshIndex=0,
                                                modelAssetId="rainfall-gorge-v1", materialIndex=material,
                                                sourceNodeName=f"node-{node}", sourceNodeChain=[0, node],
                                                worldMatrix=matrix, worldDeterminant=1.))
            matrices[node] = [value for row in matrix for value in row]

    result = dict(schema="RVX.GorgeGeometry.Capture.v1", passed=True, mode=mode, view="hero", frames=[],
                  changedPrograms=[], executableSha256="b"*64, sourceCommit="a"*40)
    work = {1: [211, 212, 0], 2: [0], 3: [212], 4: [211, 212], 5: [0]}
    rows = []
    for frame, tick in enumerate(TICKS):
        seq = 73 + frame + process_offset
        result["frames"].append(dict(tick=tick, frameSequence=seq, requestId=1+frame, sceneRuntimeId=7,
                                     cameraIdentity=1, sourceSceneRevision=5, surfaceGeneration=1,
                                     configurationRevision=2, opaqueDraws=4, shadowDraws=4, localShadowDraws=0,
                                     fallbackUsed=False, jitterX=frame/8, jitterY=0.125,
                                     submission=dict(selectedTier="Direct", executedTier="Direct", tierFallbackReason="None",
                                                     directOpaqueDraws=4, indirectOpaqueBatches=0, indirectSourcePackets=0)))
        projection["frames"].append(dict(tick=tick, jitterPixels=[frame/8, 0.125],
                                         observedSceneDrawTotals=dict(opaque=4, shadow=4)))
        common = dict(sequence=seq, request=frame+1, completion=140+frame+process_offset, graph=51+frame+process_offset,
                      generation=1, epoch=49+frame+process_offset, view=0, **{key: frame+3 for key in CPU})
        for layer in LAYERS:
            query = 0
            for draw, mesh in enumerate(work[layer]):
                node = mesh * 100
                row = dict(common, layer=layer, draw=draw, drawCount=len(work[layer]), source=draw, ordinal=draw,
                           mesh=mesh, node=node+process_offset+1 if mesh else 0,
                           geometryAsset=1000+mesh, materialAsset=2000+mesh, object=3000+mesh+process_offset,
                           meshSlot=20+mesh+process_offset, meshGeneration=1,
                           materialSlot=30+mesh+process_offset, materialGeneration=1,
                           indexCount=3*MESHES[mesh][0] if mesh else 6, instances=1, submesh=0,
                           firstIndex=0, vertexOffset=0, firstInstance=0,
                           frequency=1_000_000 if mode != "stats" else 0, passTicks=100 if mode != "stats" else 0)
                if mesh:
                    row.update(zip(MATRIX, matrices[node], strict=True))
                    row["reverse"] = 0
                    if mode == "stats":
                        row.update(dict.fromkeys(STATS, 2), query=query, iaVertices=row["indexCount"],
                                   iaPrimitives=row["indexCount"]//3, vs=row["indexCount"]//3)
                    if mode == "time":
                        start = (WRAP-8 + query*20 + process_offset) % WRAP
                        row.update(query=query, start=start, end=(start+10) % WRAP, drawTicks=10)
                    query += 1
                rows.append(row)
    return result, projection, rows


def encode_rows(rows):
    out = io.StringIO(newline="")
    writer = csv.DictWriter(out, fieldnames=HEADER, lineterminator="\n")
    writer.writeheader()
    writer.writerows(rows)
    return out.getvalue()


class QueryRowTests(unittest.TestCase):
    def test_modes_preserve_cross_process_draw_signature(self):
        signatures = set()
        for mode in ("stats", "time", "pass"):
            with self.subTest(mode=mode):
                receipt, projection, rows = fixture(mode, process_offset=100 if mode != "stats" else 0)
                result = summarize_capture(receipt, encode_rows(rows), projection)
                signatures.add(result["drawSignature"])
                frame = result["frames"][0]
                self.assertEqual(tuple(frame["layers"]), tuple(LAYERS.values()))
                self.assertEqual(frame["layers"]["cascade0"]["targetDrawCount"], 0)
                target = frame["layers"]["gbuffer"]["byMesh"]["211"]
                self.assertEqual(target["draws"][0]["sourceNodeIndex"], 21100)
                self.assertEqual(target["submittedTriangles"], 153472)
                self.assertEqual(result["cpuRangesNs"]["visibilityNs"], {"min": 3, "max": 5})
                self.assertEqual(len(result["targetMaterials"]), 2)
                if mode == "stats":
                    self.assertEqual(target["counters"]["iaVertices"], 460416)
                if mode == "time":
                    self.assertAlmostEqual(target["drawMs"], .01)
                if mode == "pass":
                    self.assertAlmostEqual(frame["layers"]["gbuffer"]["passMs"], .1)
                    self.assertNotIn("query", target["draws"][0])
                json.dumps(result, allow_nan=False)
        self.assertEqual(len(signatures), 1)

    def test_optional_forward_special_and_required_deferred_layers(self):
        result, projection, rows = fixture()
        for frame in result["frames"]:
            frame["opaqueDraws"] -= 1
            frame["submission"]["directOpaqueDraws"] -= 1
        for frame in projection["frames"]:
            frame["observedSceneDrawTotals"]["opaque"] -= 1
        good = [row for row in rows if row["layer"] != 5]
        summarize_capture(result, encode_rows(good), projection)
        for bad, message in (([r for r in good if r["layer"] != 2], "missing GBuffer or directional"),
                             (rows, "disagree with presented draw totals")):
            with self.assertRaisesRegex(ValueError, message):
                summarize_capture(result, encode_rows(bad), projection)
        good[0]["layer"] = 0
        with self.assertRaisesRegex(ValueError, "independent depth is disabled"):
            summarize_capture(result, encode_rows(good), projection)

    def test_corrupt_csv_row_is_rejected(self):
        for index, field, value, message in (
            (0, "request", 0, "request, completion"), (0, "completion", 0, "request, completion"),
            (0, "view", 1, "recording identity"), (1, "graph", 999, "within a captured frame"),
            (1, "draw", 0, "unordered draw"), (1, "drawCount", 999, "declared layer draw"),
            (1, "source", 0, "duplicate Direct packet"), (0, "instances", 2, "indexed draw identity"),
            (0, "firstIndex", 1, "invalid target draw identity"), (0, "indexCount", 3, "statistics do not describe"),
            (0, "query", 1, "query slot"), (0, "iaPrimitives", 2, "statistics do not describe"),
            (0, "start", 999, "without an active stats query"), (0, "reverse", 1, "target transform or winding"),
            (0, "m3", 0.5, "target transform or winding"), (0, "m0", "Inf", "missing target world matrix"),
            (2, "m3", 0., "non-target draw has a world matrix"), (2, "node", 21101, "partial rock identity"),
            (2, "materialSlot", 241, "shared by a non-target"), (0, "passTicks", 1, "layer timer changed"),
        ):
            with self.subTest(field=field, message=message):
                receipt, projection, rows = fixture()
                rows[index][field] = value
                with self.assertRaisesRegex(ValueError, message):
                    summarize_capture(receipt, encode_rows(rows), projection)

    def test_lost_frame_repeated_header_or_corrupted_timestamps(self):
        receipt, projection, rows = fixture("time")
        encoded = encode_rows(rows)
        with self.assertRaisesRegex(ValueError, "repeated query CSV header"):
            summarize_capture(receipt, encoded + encoded, projection)
        with self.assertRaisesRegex(ValueError, "all captured physical frames"):
            summarize_capture(receipt, encode_rows([row for row in rows if row["sequence"] != 75]), projection)
        rows[1].update(start=rows[0]["start"], end=rows[0]["end"])
        with self.assertRaisesRegex(ValueError, "ordered draw timestamps"):
            summarize_capture(receipt, encode_rows(rows), projection)

    def test_target_transform_tolerance_and_runtime_identity(self):
        receipt, projection, rows = fixture()
        rows[0]["m3"] += 2.e-6
        summarize_capture(receipt, encode_rows(rows), projection)
        rows[0]["node"] += 1
        with self.assertRaisesRegex(ValueError, "different runtime identity"):
            summarize_capture(receipt, encode_rows(rows), projection)

    def test_read_requires_file_hashes_and_independent_window(self):
        receipt, projection, rows = fixture()
        mode = receipt["mode"]
        settings = dict(RVX_N0_MODE=mode, RVX_N0_OUTPUT="queries.csv", RVX_VALIDATION_SOURCE_COMMIT=receipt["sourceCommit"])
        launch = dict(mode=mode, settings=settings, view="hero", executableSha256=receipt["executableSha256"],
                      changedPrograms=[], inputPins={"stock/hero.json": "1"*64})
        window = dict(schema="RVX.TemporalCaptureWindow", schemaVersion=1, width=2560, height=1440, frames=receipt["frames"])
        raw = {"queries.csv": encode_rows(rows).encode("ascii"), WINDOW: json.dumps(window).encode("ascii"),
               "launch.json": json.dumps(launch).encode("ascii")}
        receipt["files"] = {name: content_digest(value) for name, value in raw.items()}
        raw["result.json"] = json.dumps(receipt).encode("ascii")
        with patch.object(Path, "read_bytes", lambda path: raw[path.name]):
            self.assertEqual(read_capture(Path("synthetic"), projection)["queriesSha256"], receipt["files"]["queries.csv"])
            projection["inputs"]["windowSha256"] = "2"*64
            with self.assertRaisesRegex(ValueError, "pinned stock window"):
                read_capture(Path("synthetic"), projection)
            projection["inputs"]["windowSha256"] = "1"*64
            receipt["frames"][0]["requestId"] = 140
            raw["result.json"] = json.dumps(receipt).encode("ascii")
            with self.assertRaisesRegex(ValueError, "pinned capture window"):
                read_capture(Path("synthetic"), projection)
            raw["queries.csv"] += b"!"
            with self.assertRaisesRegex(ValueError, "queries.csv digest mismatch"):
                read_capture(Path("synthetic"), projection)


if __name__ == "__main__":
    unittest.main()
