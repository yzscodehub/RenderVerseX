"""Bounded binary32 model of the inserted certificate versus all 27 trials.

CPU arithmetic is not an emulator of GPU fusion or compiler reassociation.
The existing packed-buffer and attachment hashes remain the native gate.
"""
import os
from pathlib import Path
import re
import unittest

for key in ("OPENBLAS_NUM_THREADS","MKL_NUM_THREADS","OMP_NUM_THREADS"):
    os.environ[key] = "1"
import numpy as np

HERE = Path(__file__).resolve().parent
HEADER = (HERE/"FastFit.h").read_text(encoding="utf8")
SOURCE = (HERE/"ResolveShader.h").read_text(encoding="utf8").split('R"(',1)[1].split(')";',1)[0]
INSERT = HEADER.split('insertion = R"(',1)[1].split(')";',1)[0]
TRITS = np.array([0,1,-1],dtype="f")
DELTAS = TRITS[np.arange(27)[:,None]//[1,3,9]%3]
FALLBACK = -1


def scale_for(grad):
    s = np.ones((len(grad),3),dtype="f")
    s[:,1:] /= np.maximum(1.,np.abs(grad).sum(axis=2))
    return s


def exhaustive(r,b,g):
    """Vectorize the old loop across trials, treating zero as its own candidate."""
    offsets = DELTAS[:,1:]-DELTAS[:,:1]
    coeff = np.concatenate((b[:,None,:],g),axis=1)
    adjustment = coeff[:,None,:,0]*offsets[None,:,0,None]+coeff[:,None,:,1]*offsets[None,:,1,None]
    adjustment[:,:,0] += DELTAS[:,0]
    diff = (r[:,None,:]+adjustment)*scale_for(g)[:,None,:]
    costs = (diff*diff).sum(axis=2)
    best,runner = np.partition(costs,1,axis=1)[:,:2].T
    accepted = (best <= np.float32(.0025)) & (4*best < runner) & (runner > best+np.float32(1.e-10))
    return np.where(costs[:,0]<np.float32(1.e-6),0,np.where(accepted,costs.argmin(axis=1),27))


def proposed(r,b,g):
    """Return the accepted code, 27 for a nonfinite input error, or -1 for old search."""
    s = scale_for(g)
    original = r*s
    error = (original*original).sum(axis=1)
    gx,gy = (g*s[:,1:,None]).transpose(1,0,2)
    det = gx[:,0]*gy[:,1]-gx[:,1]*gy[:,0]
    ok = (np.isfinite(det) & (abs(det)>=np.float32(.001)) & (error<=64) &
          (abs(b)<=2).all(axis=1) & (abs(g)<=4096).all(axis=(1,2)) &
          (abs(gx).sum(axis=1)<=1.01) & (abs(gy).sum(axis=1)<=1.01))
    limit = np.minimum(np.float32(.0024),det*det/64)
    result = np.full(len(r),FALLBACK)
    result[~np.isfinite(error)] = 27
    result[(error<np.float32(1.e-6)) | (ok & (error<limit))] = 0
    i = np.flatnonzero(ok & (result==FALLBACK))
    edge = np.column_stack((gx[i,1]*original[i,2]-gy[i,1]*original[i,1],
                            gy[i,0]*original[i,1]-gx[i,0]*original[i,2]))/det[i,None]
    base = -r[i,0]-(b[i]*edge).sum(axis=1)
    change = np.rint(np.column_stack((base,base[:,None]+edge)))
    e = change[:,1:]-change[:,:1]
    correction = np.column_stack((change[:,0]+(b[i]*e).sum(axis=1),(g[i]*e[:,None,:]).sum(axis=2)))
    diff = (r[i]+correction)*s[i]
    cost = (diff*diff).sum(axis=1)
    accept = (abs(change)<=1).all(axis=1) & np.isfinite(cost) & (cost<limit[i])
    trits = 1.5*abs(change[accept])-.5*change[accept]
    result[i[accept]] = trits @ np.array([1,3,9],dtype="f")
    return result


def perturbation(b,g,delta):
    e = delta[:,1:]-delta[:,:1]
    return np.column_stack((delta[:,0]+(b*e).sum(axis=1),(g*e[:,None,:]).sum(axis=2)))


class FastFitTests(unittest.TestCase):
    def test_insertion_only_and_guard_contract(self):
        context = HEADER.split('context = R"(',1)[1].split(')";',1)[0]
        anchor = '            float best = error;'
        self.assertEqual(SOURCE.count(context),1)
        self.assertEqual(SOURCE.count(anchor),1)
        self.assertEqual(SOURCE.count("uint FitAxis("),1)
        self.assertIn("input.substr(input.starts_with(dx) ? dx.size() : vk.size()) != RVX_SOURCE",HEADER)
        self.assertIn("input.rfind(anchor) != offset",HEADER)
        self.assertIn("input.rfind(\"uint FitAxis(\") != start",HEADER)
        self.assertEqual(HEADER.count("shader.insert("),1)
        changed = SOURCE.replace(anchor,INSERT+anchor)
        self.assertEqual(changed.replace(INSERT,""),SOURCE)
        self.assertEqual(changed.count(context),0)
        self.assertLess(changed.index("if (error < 1.e-6)"),changed.index(INSERT))
        self.assertLess(changed.index(INSERT),changed.index("[loop] for (uint trial=1u;"))
        self.assertIn("abs(det) >= .001 && error <= 64.0",INSERT)
        self.assertIn("min(.0024, (det * det) * (1.0 / 64.0))",INSERT)
        self.assertIn("isfinite(cost) && cost < limit",INSERT)
        for name in ("adjustment","difference","cost"):
            expression = re.search(rf"const float3? {name} = [^;]+;",INSERT)[0]
            self.assertEqual(SOURCE.count(expression),1)

    def test_all_codes_each_axis_on_actual_affine_equations(self):
        for xy in (np.array([[-3.,1.],[14.,85.],[-5.,-63.]]),
                   np.array([[-500.,-2.],[500.,-1.],[3.,12.]]),
                   np.array([[-51.,-498.],[572.,270.],[-417.,263.]])):
            basis = np.linalg.solve(np.column_stack((xy,np.ones(3))).T,
                                    [[0.,256.,0.],[0.,0.,256.],[1.,0.,0.]]).T.astype("f")
            b = np.tile(basis[0,1:],(27,1))
            g = np.tile(basis[None,1:,1:],(27,1,1))
            for axis in (0,1):
                q = xy[:,axis].astype("f")-DELTAS
                r = perturbation(b,g,q)
                r[:,axis+1] -= 256
                np.testing.assert_array_equal(exhaustive(r,b,g),np.arange(27))
                np.testing.assert_array_equal(proposed(r,b,g),np.arange(27))

    def test_zero_fast_path_and_uncertainty(self):
        b = np.zeros((10,2),dtype="f")
        g = np.tile(np.eye(2,dtype="f"),(10,1,1))
        r = np.zeros((10,3),dtype="f")
        r[:,0] = [.0009,.004,.048,.0495,.051,.5,.01,.01,.01,.01]
        g[0] = 0  # Original tiny-error decision precedes all new checks.
        g[6,1] = g[6,0]
        g[7,1] = [1.,.00001]
        b[8,0] = 3.
        g[9,1] = [0.,5000.]
        np.testing.assert_array_equal(proposed(r,b,g),[0,0,0,-1,-1,-1,-1,-1,-1,-1])
        np.testing.assert_array_equal(exhaustive(r,b,g)[:6],[0,0,0,0,27,27])

    def test_rounding_is_not_sufficient(self):
        b = np.zeros((3,2),dtype="f")
        g = np.tile(np.eye(2,dtype="f"),(3,1,1))
        # A rounded in-range change can still exceed .0025, or be too
        # close to its runner-up. A correction of two units is unsupported.
        r = np.array([[0,.91,0],[0,.006,0],[0,2,0]],dtype="f")
        g[1,0,0] = .01
        np.testing.assert_array_equal(proposed(r,b,g),[FALLBACK]*3)
        np.testing.assert_array_equal(exhaustive(r,b,g),[27]*3)

    def test_nonfinite_inputs(self):
        b = np.zeros((4,2),dtype="f")
        g = np.tile(np.eye(2,dtype="f"),(4,1,1))
        r = np.full((4,3),.01,dtype="f")
        r[0,1],r[1,0],b[2,1],g[3,0,0] = np.inf,np.nan,np.inf,np.nan
        np.testing.assert_array_equal(proposed(r,b,g),[27,27,FALLBACK,27])

    def test_random_binary32_certificate_against_all_trials(self):
        rng = np.random.default_rng(872613)
        accepted = rejected = 0
        for batch in range(64):
            n = 1024
            b = rng.dirichlet([1.,1.,1.],n)[:,1:].astype("f")
            g = (rng.normal(size=(n,2,2))*np.exp2(rng.uniform(-6,8,(n,2,1)))).astype("f")
            if batch % 4 == 0:
                g[:,1] = g[:,0] + rng.uniform(-1.e-5,1.e-5,(n,2))
            delta = DELTAS[rng.integers(0,27,n)]
            r = -perturbation(b,g,delta)
            noise = rng.normal(size=(n,3))*np.exp2(rng.uniform(-20,1,(n,1)))
            r += (noise/scale_for(g)).astype("f")
            fast = proposed(r,b,g)
            full = exhaustive(r,b,g)
            mask = fast != FALLBACK
            np.testing.assert_array_equal(fast[mask],full[mask])
            accepted += int(np.count_nonzero(mask & (fast!=0)))
            rejected += int(np.count_nonzero(~mask))
        self.assertGreater(accepted,10000)
        self.assertGreater(rejected,10000)


if __name__ == "__main__":
    unittest.main()
