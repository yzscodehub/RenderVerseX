"""Analytic controls for the offline V6 projection audit. Never opens a GPU."""
import copy
import unittest

import numpy as np

import page_projection as p
import wind_projection as wind


def areas(vertices, order=((0, 1, 2),)):
    return p.face_areas(np.asarray(vertices, dtype=float), np.asarray(order, dtype="<u4"))


def window():
    rows = []
    for i, tick in enumerate(p.TICKS):
        moment = dict(frameSequence=190+i, requestId=1+i)
        rows.append(dict(tick=tick, frame=190+i, request=1+i, camera=13, binding=moment.copy(),
                         geometry=moment.copy(), jitter=[.125, -.4], transport=None))
    return rows


class QualificationPrefixTests(unittest.TestCase):
    def test_projection_and_wind_share_qualification_prefixes(self):
        self.assertEqual(p.MATRIX_PREFIXES, wind.MATRIX_PREFIXES)
        self.assertIn("joint09", p.MATRIX_PREFIXES)
        self.assertIn("joint09b", p.MATRIX_PREFIXES)
        self.assertIn("joint09c", p.MATRIX_PREFIXES)
        self.assertNotIn("joint09d", p.MATRIX_PREFIXES)


def bitmap():
    triangles = np.asarray([[0, 2, 1], [1, 2, 3], [1, 4, 5], [2, 6, 0]], dtype="<u4")
    mapping = np.asarray([32, 1, 31, 0], dtype="<u4")
    bits = np.zeros(33, "<u4")
    bits[[0, 32]] = 1
    e = dict(leafCount=33, visibleLeaves=2, visibleLeafWords=[1, 1], sourceTriangles=4, visibleTriangles=2,
             visibilityDigest=p.sha(bits.tobytes()), indexDigest=p.sha(triangles[[0, 3]].tobytes()))
    return e, mapping, triangles


class Projection(unittest.TestCase):
    def test_only_full_matrix_prefixes_are_admitted(self):
        self.assertEqual(p.MATRIX_PREFIXES, ("vg64a", "vg64r", "vg64s", "vg64t", "joint09", "joint09b", "joint09c"))
        for prefix in ("vg64u", "vg64v", "vg64t-extra", "joint09b-extra", "joint09d", "VG64T"):
            with self.assertRaisesRegex(ValueError, "Wrong capture contract"):
                p.collect(None, {}, prefix)

    def test_large_translation_keeps_a_partially_visible_triangle(self):
        # The combined matrix is the identity. Real shader vertices are
        # rounded to binary32 positions between world and clip space.
        world = np.eye(4)
        camera = np.eye(4)
        world[0,3] = 2.**25
        camera[0,3] = -world[0,3]
        vertices = np.array([[1.5,-.5,.5],[1.5,.5,.5],[3.,0.,.5]])
        faces = np.array([[0,1,2]],dtype="<u4")
        combined = p.transform(vertices,camera@world)
        staged = p.staged_clip(world,camera,vertices)
        np.testing.assert_array_equal(staged[:,0],[0.,0.,4.])
        self.assertEqual(p.face_areas(combined,faces)[0][0],0.)
        self.assertGreater(abs(p.face_areas(staged,faces)[0][0]),0.)
        with self.assertRaisesRegex(ValueError,"rejected leaf"):
            p.partition(staged,faces,np.array([False]))

    def test_two_stage_only_visible_face_with_full_matrix_evidence(self):
        for distance in (2.**25,2.**26):
            world = np.eye(4,dtype="<f4")
            camera = world.copy()
            world[0,3] = distance
            camera[0,3] = -distance
            binding = {"worldMatrixBits":world.view("<u4").flatten().tolist(),
                       "viewProjectionBits":camera.view("<u4").flatten().tolist()}
            positions = [[1.5,-.5,.5],[1.5,.5,.5],[distance/2.**23,0.,.5]]
            triangles = np.array([[0,1,2]],dtype="<u4")
            staged = p.check_raster_factors(binding,world,camera,positions)
            clip,_ = p.check_space(np.eye(4),np.eye(4),positions,staged=staged)
            a,b,c,d = p.partition(clip,triangles,np.array([True]),staged=staged)
            self.assertEqual((a["projected"]["faces"],c["projected"]["faces"]),(0,1))
            with self.assertRaisesRegex(ValueError,"rejected leaf"):
                p.partition(clip,triangles,np.array([False]),staged=staged)
            bad = world.copy()
            bad[3,3] = .25
            binding["worldMatrixBits"] = bad.view("<u4").flatten().tolist()
            with self.assertRaisesRegex(ValueError,"Non-affine"):
                p.check_raster_factors(binding,bad,camera,positions)

    def test_equal_product_cannot_replace_recorded_factors(self):
        base = np.eye(4,dtype="<f4")
        a,b = base.copy(),base.copy()
        a[0,3],b[0,3] = 2.,-2.
        words = lambda m:m.view("<u4").flatten().tolist()
        data = {"worldMatrixBits":words(a),"viewProjectionBits":words(b)}
        with self.assertRaisesRegex(ValueError,"object transform"):
            p.check_raster_factors(data,base,base,[[0.,0.,1.]])
        with self.assertRaisesRegex(ValueError,"camera transform"):
            p.check_raster_factors(data,a,base,[[0.,0.,1.]])

    def test_clipped_area_and_winding_in_top_left_space(self):
        # X <= W cuts a quarter of the original area away, creating a quad.
        vertices = [[0, 0, .5, 1], [2, 0, .5, 1], [0, 1, .5, 1]]
        values, masks = areas(vertices, [[0, 1, 2], [2, 1, 0]])
        np.testing.assert_allclose(values, [-691200., 691200.], rtol=0, atol=1.e-7)
        report = p.summarize(values, masks, np.ones(2, bool))
        self.assertEqual(report["canonicalFront"]["faces"], 1)
        self.assertEqual(report["canonicalBack"]["faces"], 1)
        self.assertEqual(report["clipping"]["straddling"], 2)
        self.assertEqual(report["projected"]["faces"], 2)

    def test_positive_homogeneous_scale_and_both_depth_endpoints(self):
        for z in (-.5, 1.5):
            vertices = np.array([[0., 0., z, 1.], [.5, 0., .5, 1.], [0., .5, .5, 1.]])
            for scales in ([1, 1, 1], [.2, 3., .01]):
                values, masks = areas(vertices * np.asarray(scales)[:, None])
                self.assertAlmostEqual(float(values[0]), -86400., places=7)
                self.assertTrue(masks["straddling"][0])

    def test_six_planes_and_corner_with_no_common_reject_plane(self):
        for i, plane in enumerate(p.PLANES):
            v = np.array([[0., 0., .3, 1.], [.1, .05, .4, 1.], [.2, -.4, .6, 1.]])
            v[:, :3] -= 3*plane[:3]
            values, masks = areas(v)
            self.assertTrue(masks["trivialReject"][0], i)
            self.assertFalse(masks["straddling"][0])
            self.assertEqual(values[0], 0.)
        values, masks = areas([[2., .6, .5, 1.], [.6, 2., .5, 1.], [2., 2., .5, 1.]])
        self.assertTrue(masks["emptyAfterClip"][0] and masks["straddling"][0])
        self.assertFalse(masks["degenerate"][0])
        self.assertEqual(values[0], 0.)

    def test_degeneracy_and_bad_divides(self):
        points = [[0., 0., .5, 1.], [.25, .25, .5, 1.], [.5, .5, .5, 1.]]
        report = p.summarize(*areas(points), np.array([True]))
        self.assertEqual(report["clipping"]["degenerate"], 1)
        self.assertIsNone(report["projected"]["underOneFraction"])
        with self.assertRaises(ValueError):
            areas([[0., 0., 0., 0.], *points[1:]])
        with self.assertRaises(ValueError):
            areas([[float("nan"), 0., 0., 1.], *points[1:]])
        with self.assertRaises(ValueError):
            areas(points, [[0, 1, 3]])

    def test_small_pixel_histogram_has_strict_thresholds(self):
        data = np.asarray([-.1, .25, -.5, 1., 3., -4., 5.])
        report = p.histogram(data)
        self.assertEqual([report[k] for k in ("underQuarterPx2", "underOnePx2", "underFourPx2")], [1, 3, 5])
        self.assertEqual(report["nearCutoffs"], [1, 1, 1])
        self.assertAlmostEqual(report["underOneFraction"], 3/7)
        self.assertEqual(report["p10p50p90Px2"][1], 1.)
        with self.assertRaises(ValueError):
            p.histogram(np.asarray([0.]))
        # Analytic 1 px by 1 px right triangle, away from viewport origin.
        values, _ = areas([[0, 0, .5, 1], [1/1280., 0, .5, 1], [0, 1/720., .5, 1]])
        self.assertAlmostEqual(float(values[0]), -.5)

    def test_overlap_is_not_unique_pixel_coverage(self):
        values, masks = areas([[0, 0, .5, 1], [.5, 0, .5, 1], [0, .5, .5, 1]], [[0, 1, 2]]*3)
        report = p.summarize(values, masks, np.array([True, False, True]))
        self.assertEqual(report["projected"]["faces"], 2)
        self.assertEqual(report["projected"]["summedPx2"], 230400.)

    def test_conservative_omissions_and_zero_work(self):
        v = np.array([[0, 0, .5, 1], [.5, 0, .5, 1], [0, .5, .5, 1],
                      [2, 0, .5, 1], [2.5, 0, .5, 1], [2, .5, .5, 1]])
        faces = np.array([[0, 1, 2], [3, 4, 5]], dtype="<u4")
        selected, omitted = p.partition(v, faces, np.array([True, False]))
        self.assertEqual(selected["canonicalFront"]["faces"], 1)
        self.assertEqual(omitted["clipping"]["trivialReject"], 1)
        with self.assertRaisesRegex(ValueError, "rejected leaf"):
            p.partition(v, faces, np.array([False, True]))
        with self.assertRaisesRegex(ValueError, "no projected area"):
            p.partition(v, faces[1:], np.array([True]))
        with self.assertRaises(ValueError):
            p.partition(v, faces, np.array([1, 0]))

    def test_bitmap_unsigned_endian_padding_and_height(self):
        e, mapping, triangles = bitmap()
        np.testing.assert_array_equal(p.visible_faces(e, mapping, triangles), [True, False, False, True])
        for change in (dict(visibleLeafWords=[1, 3]), dict(visibleLeafWords=[2, 1]),
                       dict(visibleLeafWords=[1]), dict(visibleLeafWords=[1, True]),
                       dict(visibleLeaves=1), dict(visibleTriangles=4), dict(indexDigest="f"*64)):
            with self.subTest(change=change), self.assertRaises(ValueError):
                p.visible_faces({**e, **change}, mapping, triangles)
        with self.assertRaises(ValueError):
            p.visible_faces(e, np.array([32, -1, 31, 0]), triangles)

    def test_source_corner_order_and_reverse_permutation(self):
        e, mapping, triangles = bitmap()
        for other in (triangles[:, ::-1], triangles[::-1], triangles[[3, 1, 2, 0]]):
            with self.assertRaises(ValueError):
                p.visible_faces(e, mapping, other)
        with self.assertRaises(ValueError):
            p.visible_faces(e, mapping[[0, 3, 2, 1]], triangles)

    def test_row_major_and_double_jitter(self):
        rows = np.eye(4, dtype="<f4")
        rows[0, 3] = .125
        rows[1, 2] = -.07
        words = rows.view("<u4").ravel().tolist()
        m = p.row_matrix(words)
        vertices = np.array([[0., 0., .5], [.5, 0., .2], [.5, .5, .25]])
        clip, error = p.check_space(m, m, vertices)
        self.assertEqual(error["vertices"], 3)
        np.testing.assert_allclose(clip[0], [.125, -.035, .5, 1.])
        with self.assertRaises(ValueError):
            p.check_space(m.T, m, vertices)
        shifted = m.copy()
        shifted[0, 3] += .0004
        with self.assertRaisesRegex(ValueError, "reprojection"):
            p.check_space(shifted, m, vertices)
        for bad in (words[:-1], [False]+words[1:], [0]*16, [0x7fc00000]+words[1:]):
            with self.assertRaises(ValueError):
                p.row_matrix(bad)

    def test_repeated_dropped_reordered_and_wrong_arm_frames(self):
        original = window()
        p.check_window(original, False)
        for invalid in (original[:-1], original[::-1], [original[0], original[0], original[2]], original*2):
            with self.assertRaises(ValueError):
                p.check_window(invalid, False)
        for change in (dict(binding=original[0]["binding"]), dict(geometry=original[2]["geometry"]),
                       dict(request=3), dict(frame=190), dict(tick=118), dict(camera=22),
                       dict(jitter=[0., 1.]), dict(transport={})):
            rows = copy.deepcopy(original)
            rows[1].update(change)
            with self.subTest(change=change), self.assertRaises(ValueError):
                p.check_window(rows, False)
        with self.assertRaises(ValueError):
            p.check_window(original, True)

    def test_paired_projection_cannot_mix_bitmap_or_matrix(self):
        rows = [dict(tick=tick, requestId=i, camera=2, jitterPixels=[.1, -.2], clipMatrixWords=[7]*16,
                     visibilityDigest="a", commandDigest="b", indexDigest="c",
                     visibleSourceOrdinalsSha256="d", selected={"faces": 4}, omitted={"faces": 1})
                for i, tick in enumerate(p.TICKS, 1)]
        p.paired(rows, copy.deepcopy(rows))
        for field in ("indexDigest", "visibilityDigest", "clipMatrixWords", "selected"):
            altered = copy.deepcopy(rows)
            altered[1][field] = None
            with self.assertRaises(ValueError):
                p.paired(rows, altered)
        with self.assertRaises(ValueError):
            p.paired(rows, rows[:-1])


if __name__ == "__main__":
    unittest.main()
