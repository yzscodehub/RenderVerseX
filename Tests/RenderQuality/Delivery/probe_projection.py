"""Receiver predicate conditioning on reproduced camera and UNORM scales, without a GPU."""
import argparse
import json
from pathlib import Path

import numpy as np


def dot(a, b):
    return (a[:, 0]*b[:, 0] + a[:, 1]*b[:, 1]) + a[:, 2]*b[:, 2]


def decode(encoded):
    xy = encoded*2 - 1
    z = (1 - abs(xy[:, 0])) - abs(xy[:, 1])
    fold = (1 - abs(xy[:, ::-1])) * np.where(xy >= 0, 1, -1).astype(xy.dtype)
    return np.column_stack((np.where((z < 0)[:, None], fold, xy), z))


def reference(a, b):
    def norm(x):
        return np.sqrt(dot(x, x))
    def surface(arg):
        world, eye, encoded = arg
        position = world[:, :3]/world[:, 3:]
        v = eye - position
        n = decode(encoded)
        return v, norm(v), n/norm(n)[:, None], position
    x, d, n, pos_a = surface(a)
    y, e, m, pos_b = surface(b)
    delta = pos_b-pos_a
    scale = np.minimum(d, e)
    limit = np.minimum(.035, .0006*scale)
    return ((dot(n, x) > .2*d) & (dot(m, y) > .2*e) & (dot(n, m) >= .98) &
            (abs(d-e) < .005*scale) & (norm(delta) < np.minimum(.40, .005*scale)) &
            (np.maximum(abs(dot(n, delta)), abs(dot(m, delta))) < limit))


def squared(a, b, relative):
    def surface(arg):
        world, eye, encoded = arg
        v = world[:, :3] if relative else eye * world[:, 3:] - world[:, :3]
        n = decode(encoded)
        q, r, f = dot(v, v), dot(n, n), dot(v, n)
        return v, world[:, 3], n, q, r, (f > 0) & (f*f > (.2*.2*r)*q)
    x, w, n, d, p, valid = surface(a)
    y, z, m, e, q, valid2 = surface(b)
    a2, b2 = w*w, z*z
    low, high = np.minimum(d*b2, e*a2), np.maximum(d*b2, e*a2)
    denom = a2*b2
    span = np.minimum(.40*.40*denom, .005*.005*low)
    limit = np.minimum(.035*.035*denom, .0006*.0006*low)
    delta = x*z[:, None] - y*w[:, None]
    agreement = dot(n, m)
    u, v = dot(delta, n), dot(delta, m)
    return (valid & valid2 & (agreement > 0) & (agreement*agreement >= (.98*.98*p)*q) &
            (high < (1.005*1.005)*low) & (dot(delta, delta) < span) &
            (u*u < limit*p) & (v*v < limit*q))


def evaluate(extent, offset, perspective, rng, count=8192):
    width, height = extent
    origin = np.array([.75, -.25, 1])*offset
    # The homogeneous ray has view-space z == 1, w = z_device/near for
    # reverse Z. The affine case supplies a separate orthographic control.
    matrix = np.array([[.91, 0, 0, 0], [0, .58, 0, 0], [0, 0, 0, 1], [0, 0, 4, 0.]])
    if not perspective:
        matrix[2:] = [[0, 0, 1, 0], [0, 0, 0, .125]]
    matrix[:3] += origin[:, None]*matrix[3]
    matrix = matrix.astype('f4')
    pixel = rng.integers((3,3), (width-3,height-3), (count,2))
    other = pixel + rng.integers(-2,3,(count,2))
    depth = np.exp(rng.uniform(np.log(.004),np.log(.95),count)).astype('f4')
    neighbor = (depth * (1+rng.uniform(-.0017,.0017,count))).astype('f4')
    octets = rng.integers(220,256,(count,2))
    normal = (octets/255).astype('f4')
    adjacent = (np.clip(octets+rng.integers(-5,6,(count,2)),0,255)/255).astype('f4')
    # Include real discontinuities as well as locally continuous samples.
    adjacent[::23] = 128/255
    neighbor[::31] *= .5
    def classify(dtype, stable, relative=False):
        def grid(p, depth, n):
            z = depth.astype(dtype)
            m = matrix.astype(dtype)
            if relative:
                # Subtract the eye along each matrix column before projecting
                # adjacent screen points. The projection's w is unchanged.
                m[:3] = origin[:,None].astype(dtype)*m[3] - m[:3]
            dims = np.asarray(extent,dtype=dtype)
            if stable:
                centers = (p.astype(dtype)*2+1)-dims
                h = dims[0]*dims[1]
                ndc = np.column_stack((centers[:,0]*dims[1],-centers[:,1]*dims[0],
                                       z*h, np.full(count,h,dtype=dtype))) / 65536.
            else:
                uv = (p.astype(dtype)+.5)/dims
                ndc = np.column_stack((uv[:,0]*2-1,1-uv[:,1]*2,z,np.ones_like(z)))
            terms = ndc[:,None,:]*m
            world = ((terms[:,:,0]+terms[:,:,1])+terms[:,:,2])+terms[:,:,3]
            if world.dtype != dtype or np.any(world[:,3] <= 0) or not np.isfinite(world).all():
                raise ValueError("Invalid projection fixture")
            return world, origin.astype(dtype), n.astype(dtype)
        a,b = grid(pixel,depth,normal),grid(other,neighbor,adjacent)
        return squared(a,b,relative) if stable else reference(a,b)
    baseline = classify(np.float64,False)
    double = classify(np.float64,True)
    double_relative = classify(np.float64,True,True)
    old, new = classify(np.float32,False), classify(np.float32,True)
    relative = classify(np.float32,True,True)
    differences = lambda a,b: int(np.count_nonzero(a!=b))
    return dict(extent=extent,origin=offset,perspective=perspective,comparisons=count,
                accepted=int(baseline.sum()),doubleDifferences=differences(baseline,double),
                relativeDoubleDifferences=differences(baseline,double_relative),
                originalFloatDifferences=differences(old,baseline),
                relativeFloatDifferences=differences(relative,baseline),
                relativeChanged=differences(old,relative),
                squaredFloatDifferences=differences(new,baseline),changed=differences(old,new))


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output',type=Path,required=True)
    args=parser.parse_args()
    rng=np.random.default_rng(4197)
    groups=[evaluate(extent,offset,perspective,rng) for extent in ((2560,1440),(3840,2160),(1919,1079))
            for offset in (0,12,4096) for perspective in (False,True)]
    keys=('comparisons','accepted','doubleDifferences','originalFloatDifferences',
          'squaredFloatDifferences','changed','relativeDoubleDifferences','relativeFloatDifferences','relativeChanged')
    totals={k:sum(row[k] for row in groups) for k in keys}
    passed=all(r['doubleDifferences']==r['relativeDoubleDifferences']==0 and 0<r['accepted']<r['comparisons'] for r in groups)
    with args.output.open('x',encoding='utf8') as out:
        json.dump(dict(schema="RVX.ProbeProjection.v1",passed=passed,seed=4197,totals=totals,groups=groups,
                  scope="CPU pairs at pixel centers. No GPU timing, material, group aggregation or image claim."),
                  out,indent=2,allow_nan=False)
        out.write('\n')
    print(totals)
    return 0 if passed else 1


if __name__ == "__main__":
    raise SystemExit(main())
