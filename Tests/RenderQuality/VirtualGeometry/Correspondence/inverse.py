"""Offline inverse UV lookup and partial correspondence for the static rock study.

UVs are continuous, not texture addresses. A shared edge, mirrored island or
overlap may have several preimages. A face ID only identifies a row, never a
tie-breaker for assigning a world-space match.
"""
import math

import numpy as np


MAX_VERTICES = 1 << 20
MAX_FACES = 1 << 19
BLOCK = 8192
# Leave headroom for products, squared distances, and ratios in float64.
MAX_COORD = 1.e50
EPS = np.finfo(np.float64).eps
EDGE_TOL = 1.e-10


def _points(data, dimensions, limit):
    a = np.asarray(data)
    if a.ndim != 2 or a.shape[1] != dimensions or len(a) > limit or a.dtype.kind not in "fiu":
        raise ValueError("Invalid or oversized coordinate array")
    a = np.asarray(a, dtype=np.float64)
    if not np.all(np.abs(a) <= MAX_COORD):
        raise ValueError("Nonfinite or excessive coordinates")
    return a


def _area_floor(edge, scale):
    # Absolute area, shape conditioning, and cancellation after translation.
    return np.maximum(1.e-14, np.maximum(1.e-12*edge*edge, 64*EPS*scale*edge))


def _empty():
    return np.empty(0, dtype=np.int64), np.empty((0, 3), dtype=np.float64)


class UVIndex:
    """Dyadic grids: each valid triangle occupies at most four cells in one level."""

    def __init__(self, uv, faces):
        uv = _points(uv, 2, MAX_VERTICES)
        faces = np.asarray(faces)
        if (faces.ndim != 2 or faces.shape[1] != 3 or len(faces) > MAX_FACES or
                faces.dtype.kind not in "iu" or (len(faces) and
                (int(faces.min()) < 0 or int(faces.max()) >= len(uv)))):
            raise ValueError("Invalid, oversized or out-of-range triangle array")
        self._levels = []
        if not len(faces):
            return
        tri = uv[faces]
        a = tri[:,0]
        b = tri[:,1]-a
        c = tri[:,2]-a
        det = b[:,0]*c[:,1]-b[:,1]*c[:,0]
        lo, hi = tri.min(axis=1), tri.max(axis=1)
        extent = (hi-lo).max(axis=1)
        valid = np.abs(det) > _area_floor(extent, np.abs(tri).max(axis=(1,2)))
        ids = np.flatnonzero(valid).astype(np.int32)
        if not len(ids):
            return
        # Compact immutable coefficients, indexed by original face number.
        self._coeff = np.column_stack((a, b, c, det))
        lo, hi = lo[ids], hi[ids]
        # Expand boxes to include shared edge points rounded at a cell boundary.
        pad = (2*EDGE_TOL)*(hi-lo) + 8*EPS*np.maximum(np.abs(lo),np.abs(hi))
        lo -= pad
        hi += pad
        lower, upper = lo.min(axis=0), hi.max(axis=0)
        self._bounds = (*lower.tolist(), *upper.tolist())
        side = 1 << min(9, (len(ids).bit_length()+1)//2)
        inv = side/(upper-lower)
        self._grid = (side, *inv.tolist())
        low = np.clip((lo-lower)*inv, 0, side-1).astype(np.int32)
        high = np.clip((hi-lower)*inv, 0, side-1).astype(np.int32)
        while len(ids):
            fits = (high-low <= 1).all(axis=1)
            if fits.any():
                selected = ids[fits]
                x0,y0 = low[fits].T
                x1,y1 = high[fits].T
                # No repetition over an arbitrary bounding rectangle. A wide
                # face moves to a coarser grid instead of flooding fine bins.
                xs, ys = x1 != x0, y1 != y0
                both = xs & ys
                cells = np.concatenate((x0+y0*side, x1[xs]+y0[xs]*side,
                                        x0[ys]+y1[ys]*side, x1[both]+y1[both]*side))
                rows = np.concatenate((selected,selected[xs],selected[ys],selected[both]))
                order = np.argsort(cells, kind="stable")
                offsets = np.empty(side*side+1, dtype=np.int32)
                offsets[0] = 0
                np.cumsum(np.bincount(cells,minlength=side*side),out=offsets[1:])
                self._levels.append((side,offsets,rows[order]))
            ids = ids[~fits]
            low, high = low[~fits] >> 1, high[~fits] >> 1
            side >>= 1

    def query(self, q):
        """Return all local face IDs and corresponding barycentrics in input corner order."""
        if not self._levels:
            return _empty()
        point = np.asarray(q)
        if point.shape != (2,) or point.dtype.kind not in "fiu":
            raise ValueError("Expected one UV pair")
        u,v = float(point[0]),float(point[1])
        left,bottom,right,top = self._bounds
        if not (left <= u <= right and bottom <= v <= top):
            return _empty()
        side, sx, sy = self._grid
        x,y = min(side-1,int((u-left)*sx)),min(side-1,int((v-bottom)*sy))
        groups = []
        for width,offsets,rows in self._levels:
            cell = (x*width)//side + ((y*width)//side)*width
            start,end = int(offsets[cell]),int(offsets[cell+1])
            if end > start:
                groups.append(rows[start:end])
        if not groups:
            return _empty()
        candidates = groups[0] if len(groups) == 1 else np.concatenate(groups)
        hits, values = [], []
        for start in range(0,len(candidates),BLOCK):
            ids = candidates[start:start+BLOCK]
            ax,ay,bx,by,cx,cy,d = self._coeff[ids].T
            x,y = u-ax,v-ay
            t = (x*cy-y*cx)/d
            s = (bx*y-by*x)/d
            r = 1.-t-s
            inside = (r >= -EDGE_TOL) & (t >= -EDGE_TOL) & (s >= -EDGE_TOL)
            if inside.any():
                hits.append(ids[inside])
                values.append(np.column_stack((r[inside],t[inside],s[inside])))
        if not hits:
            return _empty()
        ids = np.concatenate(hits).astype(np.int64)
        weights = np.maximum(np.concatenate(values),0.)
        weights /= weights.sum(axis=1,keepdims=True)
        order = np.argsort(ids)
        return ids[order],weights[order]


def _nearest(point, candidates):
    delta = candidates-point
    distance = np.hypot.reduce(delta,axis=1)
    best = int(np.argmin(distance))
    if len(distance) > 1:
        # Compare against the runner-up; never use face order to settle ties.
        first,second = np.partition(distance,1)[:2]
        tolerance = 1.e-10*max(1.,float(first)) + 64*EPS*max(abs(point))
        if second-first <= tolerance:
            return None
    return best


def mutual(source, target, index):
    """Two unique nearest-neighbor tests, O(K+L) instead of a K by L matrix."""
    if isinstance(index,(bool,np.bool_)) or not isinstance(index,(int,np.integer)):
        return None
    try:
        source = _points(source,3,MAX_FACES)
        target = _points(target,3,MAX_FACES)
    except (ValueError,TypeError,OverflowError):
        return None
    index = int(index)
    if not 0 <= index < len(source) or not len(target):
        return None
    j = _nearest(source[index],target)
    return j if j is not None and _nearest(target[j],source) == index else None


def _area(data, dimensions):
    tri = _points(data,dimensions,3)
    if len(tri) != 3:
        return None
    a,b,c = tri.tolist()
    u = [x-y for x,y in zip(b,a)]
    v = [x-y for x,y in zip(c,a)]
    edge = max(max(abs(x),abs(y),abs(x-y)) for x,y in zip(u,v))
    scale = max(abs(x) for row in (a,b,c) for x in row)
    z = u[0]*v[1]-u[1]*v[0]
    area = abs(z) if dimensions == 2 else math.hypot(u[1]*v[2]-u[2]*v[1],u[2]*v[0]-u[0]*v[2],z)
    return area if area > _area_floor(edge,scale) else None


def area_ratio(source_xyz, source_uv, target_xyz, target_uv):
    """Target/source differential area density. Mirroring does not negate area."""
    try:
        sw,su = _area(source_xyz,3),_area(source_uv,2)
        tw,tu = _area(target_xyz,3),_area(target_uv,2)
    except (ValueError,TypeError,OverflowError):
        return None
    if None in (sw,su,tw,tu):
        return None
    ratio = (tw/tu)/(sw/su)
    return ratio if math.isfinite(ratio) and ratio > 0 else None
