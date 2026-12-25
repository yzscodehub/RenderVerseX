"""Independent CPU controls for the Gorge projection audit."""

import copy
from pathlib import Path
import unittest

import numpy as np

from geometry_projection import (
    EXTENT, Mesh, _apply_jitter, _capture_frames, _frustum_relation,
    _node_transforms, _project_frame, _read_mesh, _screen, _triangle_projection,
    _verify_capture_receipt, _verify_launch_pins,
)


def capture_documents():
    report = {
        "pass": True, "sampleName": "rainfall-gorge", "actualRenderPath": "direct",
        "backend": "dx12", "quality": "high", "showcaseProfile": "realtime",
        "width": EXTENT[0], "height": EXTENT[1],
        "visualContractReceipt": {
            "satisfied": True, "cameraBookmarkId": "hero", "captureTick": 24,
            "observedPipeline": "deferred", "captureCarryingFrameSequence": 758,
            "captureSceneRuntimeId": 1, "captureCameraEntityPacked": 2,
            "captureSceneRevision": 5, "captureSurfaceGeneration": 6, "captureConfigurationRevision": 7,
        },
    }
    window = {
        "schema": "RVX.TemporalCaptureWindow", "schemaVersion": 1, "width": EXTENT[0], "height": EXTENT[1],
        "frames": [{
            "tick": tick, "frameSequence": tick+734, "sceneRuntimeId": 1,
            "cameraIdentity": 2, "sourceSceneRevision": 5, "surfaceGeneration": 6,
            "configurationRevision": 7, "executedObjectIdHash": 123,
            "fallbackUsed": False, "taaExecuted": True,
            "jitterX": -.125, "jitterY": .1, "submission": {"executedTier": "Direct"},
            "opaqueDraws": 2, "shadowDraws": 0,
        } for tick in (22, 23, 24)],
    }
    return window, report


class ProjectionTests(unittest.TestCase):
    def test_binary_mesh_respects_submesh_offset_and_base_vertex(self):
        header = b"""RVX_MESH_211_BEGIN
mesh.211.name=Known triangle
mesh.211.vertexCount=4
mesh.211.indexCount=6
mesh.211.indexType=UInt16
mesh.211.primitive=Triangles
mesh.211.subMeshCount=1
mesh.211.subMesh.0.indexOffset=3
mesh.211.subMesh.0.indexCount=3
mesh.211.subMesh.0.baseVertex=1
mesh.211.subMesh.0.materialId=11
mesh.211.writtenLODCount=1
mesh.211.attributeCount=1
mesh.211.attribute.0.name=position
mesh.211.attribute.0.components=3
mesh.211.attribute.0.type=Float
mesh.211.attribute.0.byteSize=48
RVX_MESH_211_INDEX_DATA_BEGIN
"""
        positions = np.array([[0, 0, 0], [3, 1, 1], [3, 2, 1], [3, 1, 2]], dtype="<f4")
        indices = np.array([10, 10, 10, 1, 0, 2], dtype="<u2")
        marker = b"\nRVX_MESH_211_ATTRIBUTE_0_DATA_BEGIN name=position\n"
        mesh = _read_mesh(header + indices.tobytes() + marker + positions.tobytes(), 211)
        np.testing.assert_array_equal(mesh.positions, positions)
        np.testing.assert_array_equal(mesh.triangles, [[2, 1, 3]])

        indices[5] = 7
        with self.assertRaisesRegex(ValueError, "Vertex index outside"):
            _read_mesh(header + indices.tobytes() + marker + positions.tobytes(), 211)

    def test_world_transform_uses_parent_trs_order(self):
        half_sqrt = str(np.sqrt(.5))
        fields = {"nodeCount": "2"}
        nodes = (
            {"parent": "-1", "active": "1", "position": [10, 20, 30],
             "rotation": [half_sqrt, 0, 0, half_sqrt], "scale": [2, 3, 4]},
            {"parent": "0", "active": "1", "position": [1, 2, 3],
             "rotation": [1, 0, 0, 0], "scale": [1, 1, 1]},
        )
        for index, node in enumerate(nodes):
            for name, value in node.items():
                key = f"node.{index}.{name}"
                if isinstance(value, list):
                    axes = "wxyz" if name == "rotation" else "xyz"
                    fields.update({f"{key}.{axis}": str(component) for axis, component in zip(axes, value)})
                else:
                    fields[key] = value
        matrix, chain, active = _node_transforms(fields)(1)
        np.testing.assert_allclose(matrix, [[0, -3, 0, 4], [2, 0, 0, 22], [0, 0, 4, 42], [0, 0, 0, 1]],
                                   rtol=0, atol=1.e-12)
        self.assertEqual(chain, (0, 1))
        self.assertTrue(active)
        fields["node.0.active"] = "0"
        self.assertFalse(_node_transforms(fields)(1)[2])
        fields["node.0.parent"] = "1"
        with self.assertRaisesRegex(ValueError, "Invalid baked node hierarchy"):
            _node_transforms(fields)(1)

    def test_zero_to_one_near_clip_and_side_clip_measure_polygon_area(self):
        variants = (
            ([[-2., 0., .5, 1.], [0., -1., .5, 1.], [0., 1., .5, 1.]], [[0., 0.], [50., 100.]]),
            ([[0., 1., -.5, 1.], [-1., -1., .5, 1.], [1., -1., .5, 1.]], [[0., 50.], [100., 100.]]),
        )
        for triangle, expected_extent in variants:
            with self.subTest(triangle=triangle):
                area, extent, clipping = _triangle_projection(np.array(triangle), np.array([[0, 1, 2]]), (100, 100))
                self.assertEqual(area.tolist(), [-3750.])
                self.assertEqual(extent, expected_extent)
                self.assertEqual(clipping["projectedAfterClip"], 1)
                self.assertEqual(clipping["unclipped"], 0)

    def test_conservative_bounds_can_submit_a_triangle_with_no_projected_area(self):
        triangle = np.array([[1.6, .9, .5, 1.], [.9, 1.6, .5, 1.], [1.6, 1.6, .5, 1.]])
        bounds = {"min": triangle[:, :3].min(0), "max": triangle[:, :3].max(0)}
        self.assertEqual(_frustum_relation(bounds, np.eye(4)), "intersecting")
        area, extent, clipping = _triangle_projection(triangle, np.array([[0, 1, 2]]), (100, 100))
        self.assertEqual(len(area), 0)
        self.assertIsNone(extent)
        self.assertEqual(clipping["straddling"], 1)
        self.assertEqual(clipping["emptyAfterClip"], 1)

    def test_measured_jitter_preserves_screen_area_and_translates_pixels(self):
        matrix = np.eye(4)
        point = np.array([[0., 0., .5, 1.]])
        base = _screen(point @ matrix, (100, 100))
        shifted = _screen(point @ _apply_jitter(matrix, [.25, -.125], [100, 100]), (100, 100))
        np.testing.assert_array_equal(shifted-base, [[-.25, -.125]])

    def test_engine_winding_flip_preserves_front_face_count(self):
        triangle = np.array([[-.5, -.5, .5], [.5, -.5, .5], [-.5, .5, .5]])
        mesh = Mesh(211, "Test", 11, triangle, np.array([[0, 1, 2]]), "UInt32")
        frame = capture_documents()[0]["frames"][0]
        for sign in (1., -1.):
            with self.subTest(determinant=sign):
                record = {
                    "nodeIndex": 0, "meshIndex": 211, "submeshIndex": 0,
                    "worldMatrix": np.diag([sign, 1., 1., 1.]).tolist(),
                    "worldDeterminant": sign,
                    "worldBounds": {"min": [-.5, -.5, .5], "max": [.5, .5, .5]},
                }
                result = _project_frame(frame, np.eye(4), {211: mesh}, [record])
                self.assertEqual(result["byMesh"]["211"]["frontArea"]["triangles"], 1)
                self.assertEqual(result["byMesh"]["211"]["backArea"]["triangles"], 0)

    def test_capture_identity_rejects_relabeling_or_mismatched_frame(self):
        window, report = capture_documents()
        self.assertEqual(len(_capture_frames("hero", window, report)), 3)
        with self.assertRaisesRegex(ValueError, "camera and render contract"):
            _capture_frames("forest", window, report)

        for key, value in (("cameraIdentity", 99), ("frameSequence", 999), ("jitterX", np.nan)):
            with self.subTest(key=key):
                wrong = copy.deepcopy(window)
                wrong["frames"][1][key] = value
                with self.assertRaisesRegex(ValueError, "Invalid presented frame"):
                    _capture_frames("hero", wrong, report)

    def test_requires_each_capture_time_asset_hash_at_its_real_path(self):
        base = Path.cwd()/"real-package"
        manifest = base/"renderverse-samples.json"
        model = base/"cooked/rainfall-gorge-v1/scene.rva"
        mesh = model.parent/"scene.rvdeps/meshes.rva"
        expected = {manifest: "a"*64, model: "b"*64, mesh: "c"*64}
        launch = {"inputPins": {str(path): digest for path, digest in expected.items()}}
        _verify_launch_pins(launch, expected)

        for path in expected:
            with self.subTest(path=path.name):
                changed = copy.deepcopy(launch)
                changed["inputPins"][str(path)] = "d"*64
                with self.assertRaisesRegex(ValueError, "Capture input pin differs"):
                    _verify_launch_pins(changed, expected)
        relocated = copy.deepcopy(launch)
        relocated["inputPins"][str(base.parent/"copy/meshes.rva")] = relocated["inputPins"].pop(str(mesh))
        with self.assertRaisesRegex(ValueError, "Expected one capture pin for real path"):
            _verify_launch_pins(relocated, expected)

    def test_receipt_must_bind_the_launch_and_window(self):
        launch = {"view": "hero", "settings": {"RVX_VALIDATION_RUN_ID": "run-hero"}}
        hashes = {"launch.json": "a"*64, "sample-window.json": "b"*64, "sample.json": "c"*64}
        receipt = {"view": "hero", "schema": "RVX.GorgeGeometry.Capture.v1", "passed": True,
                   "files": hashes.copy()}
        _verify_capture_receipt(receipt, launch, "hero", "run-hero", hashes)
        receipt["files"]["launch.json"] = "d"*64
        with self.assertRaisesRegex(ValueError, "Capture receipt hash differs for launch.json"):
            _verify_capture_receipt(receipt, launch, "hero", "run-hero", hashes)


if __name__ == "__main__":
    unittest.main()
