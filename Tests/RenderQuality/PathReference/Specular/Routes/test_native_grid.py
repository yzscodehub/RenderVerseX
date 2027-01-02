"""Offline numeric checks for the opt-in SSRGridWalk path, with no Cook dependencies.

The model starts at homogeneous clip coefficients and a linear view-depth
pyramid. NumPy float32 rounds each elementary operation separately; this
doesn't model matrix generation, hardware division, FMA, denormal handling,
texture formats, compiler lowering, confidence reconstruction or GPU timing.
The independent oracle intersects a double precision ray with pixel frusta
and exact depth planes. Only compare unambiguous, front-bracketed hits:
SSR also accepts points within the thickness band and has finite budgets.
walk() preserves the original six-split counterexamples. strict=True models
single-leaf bisection with a clipped slab fallback; skip_sky independently
models the far-depth sentinel convention, including at coarse levels.
"""
from dataclasses import dataclass
from pathlib import Path
import unittest

import numpy as np


F = np.float32
LIMIT = F(100)
THICKNESS = F(.1)
EPSILON = F(1e-5)
SHADERS = Path(__file__).resolve().parents[5]/"Source/Runtime/Render/Shaders/Reflection"


def pyramid(depth):
    """Repeated PSHiZReduce partitions, including the extra texels of odd tails."""
    levels = [np.asarray(depth, dtype=F)]
    while levels[-1].shape != (1, 1):
        image = levels[-1]
        for axis in (0, 1):
            n = image.shape[axis]
            count = max(1, n//2)
            starts = np.arange(count)*n//count
            image = np.minimum.reduceat(image, starts, axis=axis)
        levels.append(np.minimum(image, LIMIT))
    return levels


@dataclass
class Ray:
    # xy and w only; the depth test uses view z, not clip z.
    origin: tuple
    direction: tuple
    z: float
    dz: float

    def __post_init__(self):
        self.origin = np.array(self.origin, dtype=F)
        self.direction = np.array(self.direction, dtype=F)
        self.z, self.dz = F(self.z), F(self.dz)

    def depth(self, t):
        return max(F(0), self.z + self.dz*t)

    def pixel(self, t, extent):
        point = self.origin + self.direction*t
        if point[2] <= EPSILON:
            return None
        uv = point[:2]/point[2]*np.array([.5, -.5], F) + F(.5)
        if (uv < 0).any() or (uv > 1).any():
            return None
        return np.minimum((uv*extent.astype(F)).astype(np.int32), extent-1)


def oracle(ray, image, start):
    """Brute force every finite surface independently, without a grid cursor.

    Intersect z=surface first, then project the exact intersection and check
    the pixel's half-open bounds. With constant z use the positive-length
    overlap of the homogeneous line with the pixel's four half-spaces.
    """
    height, width = image.shape
    x, y, w = map(float, ray.origin)
    dx, dy, dw = map(float, ray.direction)
    candidates = []
    for j, i in zip(*np.nonzero(image < LIMIT)):
        z = float(image[j, i])
        if ray.dz:
            t = (z - float(ray.z))/float(ray.dz)
            if not start <= t < LIMIT or w+t*dw <= EPSILON:
                continue
            u = width*.5*(1 + (x+t*dx)/(w+t*dw))
            v = height*.5*(1 - (y+t*dy)/(w+t*dw))
            if i <= u < i+1 and j <= v < j+1:
                candidates.append((t, (i, j)))
        elif z == ray.z:
            lo, hi = float(start), float(LIMIT)
            for a, b, k, size in ((x, dx, i, width), (-y, -dy, j, height)):
                for side, sign in ((k, 1), (k+1, -1)):
                    intercept = sign*(size*(w+a) - 2*side*w)
                    slope = sign*(size*(dw+b) - 2*side*dw)
                    if slope > 0:
                        lo = max(lo, -intercept/slope)
                    elif slope < 0:
                        hi = min(hi, -intercept/slope)
                    elif intercept < 0 or (intercept == 0 and sign < 0):
                        hi = lo
            if lo < hi and min(w+lo*dw, w+hi*dw) > EPSILON:
                candidates.append((lo, (i, j)))
    return min(candidates, default=None)


def walk(ray, levels, refinements=6, steps=64, strict=False, skip_sky=False):
    """Float32 shadow of the shader; log attempted intervals, including descents."""
    top = min(len(levels)-1, 5)
    extent = np.array(levels[0].shape[::-1], dtype=np.int32)
    t = max(THICKNESS*F(.5), LIMIT/F(steps*(1 << top)))
    cursor = ray.pixel(t, extent)
    o, d = ray.origin, ray.direction
    step = np.sign((d[:2]*o[2] - o[:2]*d[2])*np.array([1, -1], F)).astype(np.int32)
    path = []
    if cursor is None or not step.any():
        return None, path
    mip, front = 0, None
    for _ in range(steps):
        if t >= LIMIT:
            break
        size = np.maximum(extent >> mip, 1)
        cell = np.minimum(cursor >> mip, size-1)
        first = cell << mip
        end = np.where(cell+1 < size, (cell+1) << mip, extent)
        face = np.where(step > 0, end, first)
        ndc = (face.astype(F)/extent.astype(F)*F(2)-F(1))*np.array([1, -1], F)
        den = d[:2] - ndc*d[2]
        times = np.full(2, LIMIT+F(1), F)
        forward = den*step.astype(F)*np.array([1, -1], F) > 0
        np.divide(ndc*o[2]-o[:2], den, out=times, where=forward)
        times[~np.isfinite(times)] = LIMIT+F(1)
        leave = min(LIMIT, *times)
        minimum = levels[mip][cell[1], cell[0]]
        far = minimum - THICKNESS
        clear = (skip_sky and minimum >= LIMIT) or max(ray.depth(t), ray.depth(leave)) < far
        path.append((mip, tuple(cell), t, leave, clear))
        if leave > t:
            if not clear and mip:
                mip -= 1
                continue
            if clear:
                front = leave
                mip = min(mip+1, top)
            else:
                if front is None and ray.depth(t) < far:
                    front = t
                if front is not None:
                    # In the single-leaf variant the earlier clear endpoint
                    # only supplies proof of a front. Never sample that cell's
                    # depth while refining the current leaf.
                    if strict:
                        front = t
                    bracket = front
                    back = leave
                    for _ in range(min(refinements, 16)):
                        middle = (front+back)*F(.5)
                        if strict:
                            inside = ray.depth(middle) >= far
                        else:
                            site = ray.pixel(middle, extent)
                            inside = site is None or ray.depth(middle) >= levels[0][site[1], site[0]]-THICKNESS
                        if inside:
                            back = middle
                        else:
                            front = middle
                    site = ray.pixel(back, extent)
                    if site is not None and (not strict or np.array_equal(site, cell)):
                        surface = minimum if strict else levels[0][site[1], site[0]]
                        if abs(ray.depth(back)-surface) <= THICKNESS:
                            return (back, tuple(site)), path
                    if strict and ray.depth(t) < far <= ray.depth(leave) and ray.dz > 0:
                        # Candidate fallback: intersect the slab only within
                        # the current mip-zero interval in positive travel.
                        lower = max(bracket, t, (far-ray.z)/ray.dz)
                        upper = min(leave, (minimum+THICKNESS-ray.z)/ray.dz)
                        if np.isfinite(lower) and np.isfinite(upper) and lower < upper:
                            mid = (lower+upper)*F(.5)
                            site = ray.pixel(mid, extent)
                            if (lower <= mid < upper and site is not None and np.array_equal(site, cell) and
                                    abs(ray.depth(mid)-minimum) <= THICKNESS):
                                return (mid, tuple(site)), path
                front = None
        if leave >= LIMIT:
            break
        t = max(t, leave)
        uv_cell = ray.pixel(t, extent)
        if uv_cell is None:
            break
        crossed = times == leave
        cursor = np.where(crossed, face-(step < 0), np.clip(uv_cell, first, end-1))
        if (cursor < 0).any() or (cursor >= extent).any():
            break
    return None, path


def flat_ray(width, height, x, y, vx, vy):
    return Ray((2*x/width-1, 1-2*y/height, 1), (2*vx/width, -2*vy/height, 0), 3, 0)


class NativeGrid(unittest.TestCase):
    def test_model_contract_is_still_selected_by_the_shader(self):
        # Guard against silently applying this model after changing grid conventions.
        walk_source = "".join((SHADERS/"SSRGridWalk.hlsli").read_text("utf-8-sig").split())
        main = "".join((SHADERS/"HiZScreenSpaceReflection.hlsl").read_text("utf-8-sig").split())
        self.assertIn("min(max(TraceControl.z,1u)-1u,5u)", walk_source)
        self.assertIn("min(cursor>>mip,size-1u)", walk_source)
        self.assertIn("min(TraceControl.y,16u)", walk_source)
        self.assertIn("RVX_GridTrace(rayOrigin,rayDirection,renderExtent,", main)
        self.assertIn("(destinationPixel*sourceExtent)/destinationExtent", main)
        self.assertIn("((destinationPixel+1u)*sourceExtent)/destinationExtent", main)

    def test_npot_mip_minima_match_direct_base_rectangles(self):
        rng = np.random.default_rng(2617)
        for height, width in ((1, 65), (17, 1), (3, 5), (7, 11), (33, 127), (47, 103), (81, 257)):
            image = rng.uniform(1, 99, (height, width)).astype(F)
            image[-1, -1] = .125
            for mip, level in enumerate(pyramid(image)[1:], 1):
                self.assertEqual(level.dtype, F)
                h, w = level.shape
                for y, x in np.ndindex(level.shape):
                    x1 = width if x+1 == w else (x+1) << mip
                    y1 = height if y+1 == h else (y+1) << mip
                    self.assertEqual(level[y, x], image[y << mip:y1, x << mip:x1].min())
                self.assertEqual(level[-1, -1], .125)

    def test_odd_tail_obstacles_in_both_directions(self):
        for h, w in ((11, 17), (33, 127), (35, 65), (7, 2559), (9, 2560)):
            for reverse in (False, True):
                # A near occluder just off the path forces a descent even
                # though its projected footprint never touches the ray.
                a, b = (w-1, max(0, w-61)) if reverse else (max(0, w-61), w-1)
                image = np.full((h, w), LIMIT, dtype=F)
                image[-2, (a+b)//2] = 1
                image[-1, b] = 3
                ray = flat_ray(w, h, a+.5, h-.5, -1 if reverse else 1, 0)
                result, path = walk(ray, pyramid(image))
                expected = oracle(ray, image, path[0][2])
                self.assertIsNotNone(expected)
                self.assertIsNotNone(result, (h, w, reverse))
                self.assertEqual(result[1], expected[1])
                self.assertLess(abs(result[0]-expected[0]), .017)
                self.assertEqual(walk(ray, pyramid(image), strict=True)[0], result)
                self.assertTrue(any(m > 0 and not clear for m, _, _, _, clear in path))
                self.assertTrue(all(isinstance(t, F) and isinstance(u, F) for _, _, t, u, _ in path))
                self.assertTrue(all(a[2] <= b[2] for a, b in zip(path, path[1:])))

    def test_corner_reverse_parallel_and_offscreen(self):
        for x, y, vx, vy in ((2.5, 2.5, 1, 1), (29.5, 29.5, -1, -1),
                             (2.5, 29.5, 1, -1), (29.5, 2.5, -1, 1),
                             (16, 2.5, 0, 1), (2.5, 16, 1, 0)):
            image = np.full((32, 32), LIMIT, F)
            ray = flat_ray(32, 32, x, y, vx, vy)
            u, v = int(x+vx*12), int(y+vy*12)
            image[v, u] = 3
            image[v-1, u] = 1 if vx else LIMIT
            hit, path = walk(ray, pyramid(image))
            self.assertIsNotNone(hit)
            self.assertEqual(hit[1], oracle(ray, image, path[0][2])[1])
            self.assertEqual(walk(ray, pyramid(image), strict=True)[0], hit)
        empty = pyramid(np.full((5, 9), LIMIT, F))
        for vx in (-1, 0, 1):
            hit, path = walk(flat_ray(9, 5, 4, 2, vx, 0), empty)
            self.assertIsNone(hit)
            self.assertLess(len(path), 64)

    def test_skip_false_depth_jump_then_reacquire_front(self):
        image = np.full((9, 57), LIMIT, F)
        image[4, 7:12] = 1  # too far behind the silhouette for the .1 m slab
        image[4, 39] = 3
        ray = flat_ray(57, 9, 1.25, 4.5, 1, 0)
        hit, path = walk(ray, pyramid(image))
        self.assertEqual(hit[1], oracle(ray, image, path[0][2])[1])
        self.assertEqual(hit[1], (39, 4))
        self.assertIn((0, (7, 4)), [(m, cell) for m, cell, *_ in path])
        self.assertEqual(walk(ray, pyramid(image), strict=True)[0], hit)
        image[4, 39] = LIMIT
        self.assertIsNone(walk(ray, pyramid(image))[0])
        self.assertIsNone(walk(ray, pyramid(image), strict=True)[0])

    def test_perspective_plane_refinement_and_finite_budget_boundary(self):
        # x(t)=16-15.5/(1+t), y=2, z(t)=1+t. Pixel 14 occupies
        # [6.75,14.5). Its last subinterval can be narrower than a single
        # six-step bisection. No claim of an exact hit for a finite budget.
        ray = Ray((-.96875, 0, 1), (0, 0, 1), 1, 1)
        image = np.full((4, 32), LIMIT, F)
        for surface, steps in ((12., 6), (15.49, 7)):
            image[2, 14] = surface
            result, path = walk(ray, pyramid(image), steps)
            expected = oracle(ray, image, path[0][2])
            self.assertIsNotNone(result)
            self.assertEqual(result[1], expected[1])
            self.assertLessEqual(abs(result[0] - expected[0]), THICKNESS)
            self.assertGreaterEqual(max(m for m, *_ in path), 3)
        # Verify the boundary case independently of traversal: the last
        # midpoint in six splits still precedes the front of the slab.
        self.assertLess(14.5 - (14.5-6.75)/64, float(image[2, 14])-1-.1)
        self.assertEqual(ray.pixel(F(14.5), np.array([32, 4]))[0], 15)
        old, _ = walk(ray, pyramid(image))
        self.assertIsNone(old, "The historical six-step path misses this interval")
        fixed, _ = walk(ray, pyramid(image), strict=True)
        self.assertEqual(fixed[1], (14, 2))
        self.assertLess(abs(fixed[0]-expected[0]), THICKNESS)
        # If the next pixel happens to have a plausible depth, the previous
        # algorithm silently accepts that pixel instead of the first surface.
        image[2, 15] = 15.5
        old, _ = walk(ray, pyramid(image))
        self.assertEqual(old[1], (15, 2))
        self.assertEqual(walk(ray, pyramid(image), strict=True)[0], fixed)

    def test_perspective_slab_sweep_with_bidirectional_occlusion(self):
        # x(t)=width/2 +/- radius/(1+t). Select the last cell before
        # the centre, and put one real plane just inside its outgoing face.
        # Cast the same rays along y so both clip-space signs are exercised.
        rng = np.random.default_rng(2603)
        misses = wrong = unchanged = 0
        for size in (32, 33, 47, 63, 64, 79, 95):
            for reverse in (False, True):
                for vertical in (False, True):
                    for gap in (.005, .08, .75, 2.):
                        radius = rng.uniform(.36, .48)*size
                        offset = F(2*radius/size) * F(1 if reverse else -1)
                        index = size//2 - (1 if size % 2 else 2)
                        if reverse:
                            index = size-1-index
                        ray = Ray((0, -offset, 1) if vertical else (offset, 0, 1),
                                  (0, 0, 1), 1, 1)
                        image = np.full((size, 7) if vertical else (7, size), LIMIT, F)
                        y, x = (index, 3) if vertical else (3, index)
                        z_exit = radius/(.5 if size % 2 else 1.)
                        image[y, x] = F(z_exit-gap)
                        levels = pyramid(image)
                        old, path = walk(ray, levels)
                        expected = oracle(ray, image, path[0][2])
                        self.assertIsNotNone(expected, (size, reverse, vertical, gap, radius, x, y))
                        self.assertEqual(expected[1], (x, y))
                        fixed, _ = walk(ray, levels, strict=True, skip_sky=True)
                        self.assertIsNotNone(fixed, (size, reverse, vertical, gap))
                        self.assertEqual(fixed[1], expected[1])
                        self.assertLessEqual(abs(float(fixed[0])-expected[0]), float(THICKNESS))
                        if old is None:
                            misses += 1
                        elif old[1] != expected[1]:
                            wrong += 1
                        else:
                            self.assertEqual(fixed, old)
                            unchanged += 1
        self.assertGreater(misses, 0)
        self.assertGreater(unchanged, 0)
        self.assertEqual(misses + wrong + unchanged, 112)
        print(f"FP32 perspective sweep: {misses} misses, {wrong} wrong cells, "
              f"{unchanged} preserved, 112 matched after slab and sky checks")

    def test_background_sentinel_is_not_an_independent_surface(self):
        # Preserve a second numerical counterexample. With no geometry at
        # all, the clamped far value can satisfy the thickness comparison.
        # A same-leaf midpoint alone cannot disambiguate background depth.
        image = np.full((4, 64), LIMIT, F)
        ray = Ray((-.96875, 0, 1), (0, 0, 1), 1, 1)
        old, path = walk(ray, pyramid(image))
        self.assertIsNone(oracle(ray, image, path[0][2]))
        self.assertEqual(old, (F(98.90625), (31, 2)))
        self.assertEqual(walk(ray, pyramid(image), strict=True)[0], old)
        for size in (32, 47, 64, 2559):
            grid = np.full((5, size), LIMIT, F)
            hit, path = walk(ray, pyramid(grid), strict=True, skip_sky=True)
            self.assertIsNone(hit)
            self.assertTrue(all(clear for _, _, _, _, clear in path))
            self.assertGreater(max(m for m, *_ in path), 0)
        # A single finite leaf adjacent to background invalidates the
        # all-sky proof, even one ULP below the sentinel. Keep it visible.
        for depth in (F(99.95), np.nextafter(LIMIT, F(0))):
            image[2, 31] = depth
            hit, path = walk(ray, pyramid(image), strict=True, skip_sky=True)
            expected = oracle(ray, image, path[0][2])
            self.assertEqual(hit[1], expected[1])
            self.assertLess(abs(hit[0]-expected[0]), THICKNESS)
            self.assertTrue(any(m > 0 and not clear for m, _, _, _, clear in path))

    def test_no_invented_hit_on_receding_or_inside_slab_rays(self):
        # No previously verified front: entering from behind or starting
        # within the band is not a new positive-direction crossing.
        for z, dz in ((5., -.125), (3., 0.), (3., .125)):
            ray = Ray((-.75, 0, 1), (.125, 0, 0), z, dz)
            image = np.full((3, 9), 3., F)
            self.assertIsNone(walk(ray, pyramid(image), strict=True)[0])


if __name__ == "__main__":
    unittest.main()
