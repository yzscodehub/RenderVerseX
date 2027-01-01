"""Seam-preserving LODs and conservative vertical errors for a 32-cell grid."""

from fractions import Fraction
from functools import lru_cache
from math import lcm
from operator import index

import numpy as np


CELLS = 32
SIDE = CELLS + 1
STEPS = (1, 2, 4, 8)
_EVALUATION_BATCH = 128


def _step(value):
    if isinstance(value, (bool, np.bool_)):
        raise ValueError("Expected a grid step of 1, 2, 4 or 8")
    try:
        value = index(value)
    except TypeError as error:
        raise ValueError("Expected a grid step of 1, 2, 4 or 8") from error
    if value not in STEPS:
        raise ValueError("Expected a grid step of 1, 2, 4 or 8")
    return value


def _coordinate(vertex):
    return vertex % SIDE, vertex // SIDE


def _boundary_parts(first, last):
    x0, z0 = _coordinate(first)
    x1, z1 = _coordinate(last)
    if x0 == x1 and x0 in (0, CELLS):
        return range(first, last, SIDE if first < last else -SIDE)
    if z0 == z1 and z0 in (0, CELLS):
        return range(first, last, 1 if first < last else -1)
    return (first,)


@lru_cache(maxsize=len(STEPS))
def _indices(step):
    triangles = []
    for z in range(0, CELLS, step):
        for x in range(0, CELLS, step):
            a = z * SIDE + x
            b = a + step * SIDE
            c = a + step
            d = b + step
            for triangle in ((a, b, c), (c, b, d)):
                parts = [triangle]
                for i in range(3):
                    first, last = triangle[i], triangle[(i + 1) % 3]
                    edge = _boundary_parts(first, last)
                    if len(edge) == 1:
                        continue
                    # Split the triangle adjacent to this boundary edge into
                    # a fan. Other triangle edges and their partners stay put.
                    for part_index, part in enumerate(parts):
                        if first in part and last in part:
                            opposite, = (vertex for vertex in part if vertex not in (first, last))
                            points = [*edge, last]
                            parts[part_index:part_index + 1] = [
                                (lo, hi, opposite) for lo, hi in zip(points, points[1:])
                            ]
                            break
                triangles.extend(parts)
    result = np.array(triangles, dtype=np.uint16)
    result.setflags(write=False)
    return result


def indices(step):
    """Return +Y-wound triangles using row-major indices into the original grid."""
    return _indices(_step(step)).copy()


def _edge_points(a, b):
    """Exact intersections with the unit grid's vertical, horizontal and diagonal lines."""
    ax, az = a
    bx, bz = b
    for first, last in ((ax, bx), (az, bz), (ax + az, bx + bz)):
        for target in range(min(first, last) + 1, max(first, last)):
            t = Fraction(target - first, last - first)
            yield ax + t * (bx - ax), az + t * (bz - az)


def _cross(a, b, p):
    return (b[0] - a[0]) * (p[1] - a[1]) - (b[1] - a[1]) * (p[0] - a[0])


def _fine_weights(x, z):
    ix = min(int(x), CELLS - 1)
    iz = min(int(z), CELLS - 1)
    u, v = x - ix, z - iz
    a = ix + iz * SIDE
    if u + v <= 1:
        return ((a, 1 - u - v), (a + SIDE, v), (a + 1, u))
    return ((a + 1, 1 - v), (a + SIDE, 1 - u), (a + SIDE + 1, u + v - 1))


@lru_cache(maxsize=len(STEPS) - 1)
def _stencils(step):
    # Both triangulations are single-valued over the square. Over each overlay
    # polygon their difference is affine. Its absolute maximum is therefore
    # among both sets of vertices and the intersections of their edges.
    stencils = set()
    for triangle in _indices(step).tolist():
        a, b, c = (_coordinate(vertex) for vertex in triangle)
        area = _cross(a, b, c)
        points = set()
        lo_x, hi_x = min(a[0], b[0], c[0]), max(a[0], b[0], c[0])
        lo_z, hi_z = min(a[1], b[1], c[1]), max(a[1], b[1], c[1])
        for z in range(lo_z, hi_z + 1):
            for x in range(lo_x, hi_x + 1):
                point = (x, z)
                if all(_cross(first, last, point) <= 0 for first, last in ((a, b), (b, c), (c, a))):
                    points.add(point)
        for first, last in ((a, b), (b, c), (c, a)):
            points.update(_edge_points(first, last))
        for point in points:
            weights = dict(_fine_weights(*point))
            for vertex, edge in zip(triangle, ((b, c), (c, a), (a, b))):
                weights[vertex] = weights.get(vertex, 0) - Fraction(_cross(*edge, point), area)
            nonzero = tuple((vertex, weight) for vertex, weight in sorted(weights.items()) if weight)
            if nonzero:
                stencils.add(nonzero)

    vertices = np.zeros((len(stencils), 6), dtype=np.intp)
    numerators = np.zeros((len(stencils), 6), dtype=np.float64)
    denominators = np.empty(len(stencils), dtype=np.float64)
    for row, stencil in enumerate(sorted(stencils)):
        denominator = lcm(*(weight.denominator if isinstance(weight, Fraction) else 1 for _, weight in stencil))
        for column, (vertex, weight) in enumerate(stencil):
            numerator = int(weight * denominator)
            # Multiplication by a binary32 source height is exact in binary64
            # when its integer coefficient fits in at most 29 significant bits.
            assert abs(numerator).bit_length() <= 29
            vertices[row, column] = vertex
            numerators[row, column] = numerator
        denominators[row] = denominator
    return vertices, numerators, denominators


def vertical_error(heights, step):
    """Bound the maximum absolute height error of each finite float32 patch."""
    step = _step(step)
    if (not isinstance(heights, np.ndarray) or heights.dtype != np.float32 or
            heights.ndim != 3 or heights.shape[1:] != (SIDE, SIDE)):
        raise ValueError("Expected float32 heights with shape (N, 33, 33)")
    if not np.isfinite(heights).all():
        raise ValueError("Patch heights must be finite")
    if step == 1 or not len(heights):
        return np.zeros(len(heights), dtype=np.float64)

    vertices, numerators, denominators = _stencils(step)
    values = heights.reshape(-1, SIDE * SIDE)
    bound = np.zeros(len(values), dtype=np.float64)
    for start in range(0, len(vertices), _EVALUATION_BATCH):
        batch = slice(start, start + _EVALUATION_BATCH)
        terms = values[:, vertices[batch]] * numerators[batch]
        residual = np.abs(terms.sum(axis=2))
        # Each term is exact. Summation has at most five binary64 additions.
        # 8 eps times the rounded absolute sum bounds their combined error
        # and rounding of this allowance. Round the sum and division upwards.
        slack = np.abs(terms).sum(axis=2) * (8.0 * np.finfo(np.float64).eps)
        upper = np.nextafter(residual + slack, np.inf) / denominators[batch]
        upper = np.where(slack > 0, np.nextafter(upper, np.inf), 0.0)
        bound = np.maximum(bound, upper.max(axis=1))
    return bound
