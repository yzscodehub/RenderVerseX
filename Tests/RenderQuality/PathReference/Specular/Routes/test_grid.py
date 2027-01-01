"""Analytic raster-crossing oracle and control isolation for the homogeneous Hi-Z cursor."""
import math
import random
import unittest

import numpy as np

import grid
import legacy_fixture


def exact(count, point, direction, dw, t=1.0):
    # Work in original pixel coordinates. The projected line is straight;
    # split the segment at every integer crossing and test interval midpoints.
    end=[(p+t*d)/(1+t*dw) for p,d in zip(point,direction)]
    params={0.,1.}
    for n,x,y in zip(count,point,end):
        if x!=y:
            for boundary in range(max(0,math.floor(min(x,y))),min(n,math.ceil(max(x,y)))+1):
                v=(boundary-x)/(y-x)
                if 0<v<1:params.add(v)
    result=[]
    cuts=sorted(params)
    for a,b in zip(cuts,cuts[1:]):
        mid=(a+b)*.5
        cell=tuple(math.floor(x+(y-x)*mid) for x,y in zip(point,end))
        if all(0<=i<n for i,n in zip(cell,count)) and (not result or result[-1]!=cell):
            result.append(cell)
    return result


def traverse(extent, point, direction, dw):
    # Same face and monotonicity rules as the shader, at mip zero.
    size=np.array(extent,np.int64)
    p=np.asarray(point,np.float64)
    d=np.asarray(direction,np.float64)
    step=np.sign(d-p*dw).astype(np.int64)
    cell=np.floor(p).astype(np.int64)
    t=0
    result=[]
    for _ in range(sum(extent)+3):
        if np.any(cell<0) or np.any(cell>=size) or t>=1:break
        face=cell+(step>0)
        denominator=d-face*dw
        times=np.divide(face-p,denominator,out=np.full(2,2.),where=denominator*step>0)
        exit_t=min(1.,min(times))
        if exit_t>t: result.append(tuple(cell))
        if exit_t>=1:break
        t=max(t,exit_t)
        crossed=times==min(times)
        cell=cell+crossed*step
    return result


class Grid(unittest.TestCase):
    def test_cardinal_corner_and_reverse(self):
        for p,d in (((.5,.5),(4,4)),((4.,4.),(-4,-4)),((2.,1.25),(-5,0)),
                    ((1.25,4.5),(0,-7)),((2.5,1.5),(8,-.5))):
            self.assertEqual(traverse((7,5),p,d,0),exact((7,5),p,d,0))

    def test_realistic_extents_and_homogeneous_division(self):
        rng=random.Random(2603)
        for extent in ((17,11),(64,64),(127,33),(2560,1440)):
            for _ in range(128):
                p=[rng.uniform(.01,n-.01) for n in extent]
                dw=rng.uniform(-.65,2.)
                d=[dw*x+rng.uniform(-30,30) for x in p]
                sequence=traverse(extent,p,d,dw)
                self.assertEqual(sequence,exact(extent,p,d,dw))
                self.assertEqual(len(sequence),len(set(sequence)))

    def test_coarse_partition(self):
        # The last source texel belongs to the last destination on every
        # odd-sized mip. Compare against repeated full reductions.
        for n in (1,3,7,11,31,65,720,1440,2559,2560):
            regions=[{i} for i in range(n)]
            for mip in range(1,6):
                size=max(len(regions)//2,1)
                prior=regions
                regions=[set().union(*prior[x*len(prior)//size:(x+1)*len(prior)//size]) for x in range(size)]
                for x,r in enumerate(regions):
                    begin=x<<mip
                    end=n if x+1==size else (x+1)<<mip
                    self.assertEqual(r,set(range(begin,end)))

    def test_fail_closed_and_no_offset_guess(self):
        raw=legacy_fixture.shader(grid.variants)
        fixed=grid.source(grid.variants.integer(raw))
        self.assertIn("RVX_GridTrace(rayOrigin",fixed)
        self.assertNotIn("cellSelectionUV",fixed)
        self.assertNotIn("xBoundaryTravel",fixed)
        self.assertEqual(fixed.count("RVX_ConfirmedSSRHitConfidence("),2)
        with self.assertRaises(ValueError): grid.source(fixed)

    def test_legacy_fixture_normalization_and_guard(self):
        text=(grid.cook.SOURCE/grid.SSR).read_text(encoding="utf-8-sig")
        anchor="#define RVX_SSR_GRID_WALK 0\n#endif\n"
        plain=text.replace(anchor+"\n"+legacy_fixture.GRID_GUARD,anchor).replace(legacy_fixture.GRID_GUARD,"")
        guarded=plain.replace(anchor,anchor+legacy_fixture.GRID_GUARD)
        self.assertEqual(legacy_fixture.select(plain),legacy_fixture.select("\ufeff"+guarded.replace("\n","\r\n")))
        self.assertEqual(legacy_fixture.select(plain),legacy_fixture.select(plain.replace(anchor,anchor+"\n"+legacy_fixture.GRID_GUARD)))
        with self.assertRaises(ValueError):
            legacy_fixture.select(text.replace("const uint maxSteps =", "const uint alteredSteps ="))


    def test_compiled_walk_is_native(self):
        text=(grid.cook.SOURCE/grid.SSR).read_text(encoding="utf-8-sig")
        self.assertEqual(text.count("#define RVX_SSR_GRID_WALK 0"),1)
        self.assertEqual(text.count('#include "SSRGridWalk.hlsli"'),1)
        self.assertEqual(text.count("RVX_RouteReceiver("),2)
        self.assertEqual(text.count("RVX_GridTrace("),1)


if __name__=="__main__":
    unittest.main()
