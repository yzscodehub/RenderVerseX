"""Synthetic offline cut controls, no cooker, files or device."""
from copy import deepcopy
from dataclasses import replace
from hashlib import sha256
import json
import math
import unittest
from unittest.mock import patch

import numpy as np

import cut_budget as budget
import parent_geometry as parent
from test_parent_geometry import grid
from test_scene_page_inputs import companions, mesh as simple_mesh


def make_case(n=4097):
    mesh = simple_mesh(n)
    _, v2 = companions([mesh])
    rows, _, _ = parent.build_payload(mesh, parent.source_groups(v2, mesh, 0), None)
    info = dict(meshIndex=0, sourceTriangles=n, section=0, material=3, groups=rows,
                parentTriangles=0, state="sourceOnly", parentBytes=0, framedIndexSha256=None)
    return mesh, v2, info


def instance(mesh, groups):
    return dict(mesh=mesh, groups=groups, node=1, ordinal=0, meshIndex=0)


class CutBudgetTests(unittest.TestCase):
    def test_whole_page_shared_by_two_groups_and_instances(self):
        mesh, v2, info = make_case()
        groups, pages = budget.geometry(info, mesh, v2, b"")
        wanted = budget.select([(g, math.inf, math.inf) for g in groups]*2, 1)
        self.assertEqual(wanted, [0])
        resident, stats = budget.Cache(pages,1,1).acquire(wanted)
        self.assertEqual((stats["reads"], stats["readBytes"]), (1, 65536))
        missing = [[math.inf]*3]*2
        result = budget.frame([instance(mesh,groups)]*2, resident, missing, missing)
        self.assertEqual(result["groups"], {"fine":4, "source":2})
        self.assertEqual(result["triangles"], 8194)

    def test_rejected_ranges_missing_duplicate_and_corruption(self):
        mesh, v2, info = make_case()
        for variant in ("missing", "duplicate", "wrong-page", "hash"):
            bad = deepcopy(info)
            rows = bad["groups"]
            if variant == "missing":
                rows.pop()
            elif variant == "duplicate":
                rows[1] = rows[0]
            elif variant == "wrong-page":
                rows[1]["pageIndices"] = [1]
            else:
                rows[1]["sourceSha256"] = "a"*64
            with self.assertRaises(ValueError):
                budget.geometry(bad, mesh, v2, b"")
        v2[-1] ^= 1
        with self.assertRaises(ValueError):
            budget.geometry(info, mesh, v2, b"")

    def test_real_contraction_payload_and_missing_page_fallback(self):
        mesh = grid()
        _, v2 = companions([mesh])
        # Adapt the synthetic companion's one vertex-count field (grid has 81).
        import struct
        struct.pack_into("<I", v2, 128+5*4, len(mesh.positions))
        chunks = parent.source_groups(v2, mesh, 0)
        level, _ = parent.simplify(mesh, chunks)
        self.assertIsNotNone(level)
        rows, raw, pin = parent.build_payload(mesh, chunks, level)
        model = dict(meshIndex=0, material=0, section=0, sourceTriangles=len(mesh.triangles), state="parent",
                     parentTriangles=len(raw)//16, parentBytes=len(raw), framedIndexSha256=pin, groups=rows)
        groups, _ = budget.geometry(model, mesh, v2, raw)
        item = instance(mesh, groups)
        valid = budget.cut(item, {}, [.5], [.25])
        self.assertGreater(valid["removed"],0)
        self.assertEqual(valid["choices"], {"parent":1})
        fallback = budget.cut(item, {}, [.5], [1.01])
        self.assertEqual((fallback["removed"],fallback["previousVeto"]),(0,1))
        self.assertEqual(fallback["choices"], {"source":1})
        with self.assertRaises(ValueError):
            budget.geometry(model, mesh, v2, raw[:-1])
        with self.assertRaises(ValueError):
            budget.covers(groups, [])
        with self.assertRaises(ValueError):
            budget.covers(groups, [(0,"fine"),(0,"parent")])

    def test_directed_parent_is_independent_of_normal_priority_and_limits(self):
        m = grid()
        source = parent.Group(0, 1, 0, 0, np.column_stack((np.arange(128, dtype="<u4"),m.triangles)))
        level, _ = parent.simplify(m,[source])
        rows, payload, _ = parent.build_payload(m,[source],level)
        ids = np.arange(128,dtype="<u4")
        g = budget.Group(8,0,ids,np.frombuffer(payload,"<u4").reshape(-1,4),
                         np.asarray(rows[0]["pairs"]),np.unique(m.triangles))
        other = replace(g,page=1,parent=None,pairs=np.empty((0,2),int))
        self.assertTrue(len(g.pairs))
        data = source.records.tobytes()
        pages = {p:(data,sha256(data).digest()) for p in (1,8)}
        items = [dict(instance(m,[g]),meshIndex=211), dict(instance(m,[other]),meshIndex=212)]
        views = ("hero","forest","shore")
        camera = dict(position=[0,0,5],target=[0,0,0],verticalFieldOfViewDegrees=50,nearPlane=.1,farPlane=10)
        visits, _ = budget.schedule("rainfall-gorge",{k:camera for k in views})
        projected = {v:[[1.01],[math.inf]] for v in views}
        ordinary = budget.simulate(items,pages,visits,projected,1,lambda:None)
        self.assertEqual(ordinary["recovery"]["drop"]["page"],1)
        trial = budget.directed_faults(items,pages,visits,projected,[[.9],[math.inf]],lambda:None)
        self.assertTrue(trial["passed"])
        self.assertEqual(trial["page"],8)
        self.assertFalse(trial["authored"]["reducedDuringFault"])
        self.assertTrue(trial["syntheticEightfoldDistance"]["allFaultsReduced"])
        for name, kind in (("authored","source"),("syntheticEightfoldDistance","parent")):
            for case in trial[name]["scenarios"]:
                for info in case["recovery"].values():
                    t = info["index"]
                    self.assertEqual(case["frames"][t]["target"]["levels"], {kind:1})
                    for j in (info["firstRecovery"], info["firstRecovery"]+1):
                        self.assertEqual(case["frames"][j]["target"]["levels"], {"fine":1})
        self.assertEqual(ordinary["recovery"]["corrupt"]["page"],1)
        with self.assertRaisesRegex(ValueError,"No parent-bearing"):
            budget.directed_faults(items,pages,visits,projected,[[1.1],[math.inf]],lambda:None)

    def test_source_order_independent_of_input_page_order(self):
        mesh = simple_mesh(3)
        mesh.triangles[1] = [1,2,0]
        mesh.triangles[2] = [2,0,1]
        ids = np.array([2,0,1],"<u4")
        g = budget.Group(3,0,ids,None,np.empty((0,2),int),np.arange(3))
        records = np.column_stack((np.arange(3,dtype="<u4"),mesh.triangles))
        out = budget.cut(instance(mesh,[g]),{3:records[ids]}, [0.], [0.])
        self.assertEqual(out["sha256"],sha256(records.tobytes()).hexdigest())
        with self.assertRaises(ValueError):
            budget.cut(instance(mesh,[g]),{3:records}, [0.], [0.])

    def test_bound_and_both_clip_planes(self):
        p = np.array([[0.,0.,.5,1.],[.0005,0.,.5,1.],[.25,0.,.5,1.]])
        pair, ids = np.array([[0,1]]), np.arange(3)
        self.assertGreaterEqual(budget.projection_bound(p,pair,ids),.64)
        for z, w in ((0.,1.),(1.,1.),(.5,-1.),(.9,.8)):
            q = p.copy()
            q[2,2:] = [z,w]
            self.assertTrue(math.isinf(budget.projection_bound(q,pair,ids)))
            self.assertTrue(math.isinf(budget.projection_bound(q,[],ids)))

    def test_protected_half_edges_and_uv_seam(self):
        mesh = grid()
        ids = np.arange(len(mesh.triangles),dtype="<u4")
        source = np.column_stack((ids,mesh.triangles))
        locked = budget.protected(mesh.positions,[mesh.triangles])
        self.assertFalse(locked[40])
        self.assertTrue(locked[0])
        with self.assertRaisesRegex(ValueError,"boundary"):
            budget.parent_rows(source,np.array([[1,0]]),locked)
        positions = np.vstack((mesh.positions,mesh.positions[40]))
        seam = budget.protected(positions,[mesh.triangles])
        self.assertTrue(seam[40] and seam[-1])
        with self.assertRaisesRegex(ValueError,"seam"):
            budget.parent_rows(source,np.array([[41,40]]),seam)
        with self.assertRaisesRegex(ValueError,"half-edge"):
            budget.parent_rows(source,np.array([[10,0]]),np.zeros(len(positions),dtype=bool))

    def test_missing_corrupt_new_generation_and_revisit(self):
        mesh, v2, info = make_case()
        groups, pages = budget.geometry(info,mesh,v2,b"")
        views = ("hero","forest","shore")
        camera = dict(position=[0,0,5],target=[0,0,0],verticalFieldOfViewDegrees=50,nearPlane=.1,farPlane=10)
        visits, _ = budget.schedule("rainfall-gorge",{k:camera for k in views})
        projected = {v:[[math.inf]*len(groups)] for v in views}
        for slots in budget.SLOTS:
            with patch.object(budget,"validate_open") as opened:
                report = budget.simulate([instance(mesh,groups)],pages,visits,projected,slots,opened)
                self.assertEqual(opened.call_count, 4)
            self.assertTrue(report["passed"])
            for item in report["frames"]:
                self.assertLessEqual(len(item["available"]),slots)
                self.assertEqual(item["triangles"],4097)
            for fault in ("drop","corrupt"):
                info = report["recovery"][fault]
                rows = report["frames"]
                j = info["firstRecovery"]
                failed = rows[info["index"]]
                if slots == 1:
                    self.assertEqual(failed["available"], [])
                    self.assertEqual(failed["unrequestedResident"],[1])
                    self.assertEqual(failed["unrequestedResidentBytes"],16)
                    self.assertEqual(failed["unrequestedResidentGroupInstances"],1)
                    self.assertNotIn("fine",failed["groups"])
                    self.assertEqual(failed["consumerCopyBytes"],0)
                    self.assertEqual(failed["residentBytes"],16)
                    omitted = deepcopy(rows)
                    omitted[info["index"]]["unrequestedResidentBytes"] = 0
                    with self.assertRaisesRegex(ValueError, "Residency"):
                        budget.recovery(omitted)
                self.assertIn(info["page"],rows[j]["activity"]["readPages"])
                self.assertIn(info["page"],rows[j+1]["activity"]["hitPages"])
                if fault == "corrupt":
                    self.assertEqual(rows[j-1]["activity"]["reads"],0)
                    self.assertGreater(rows[j]["epoch"],rows[j-1]["epoch"])
                else:
                    self.assertEqual(rows[j]["epoch"],rows[j-1]["epoch"])
                # L0 can preserve the ordering hash when a real page never came back.
                for k in (j,j+1,len(rows)-1):
                    broken = deepcopy(rows)
                    broken[k]["available"] = []
                    broken[k]["fineUses"] = {}
                    broken[k]["groups"] = {"source":3}
                    with self.assertRaises(ValueError):
                        budget.recovery(broken)
                stale = deepcopy(rows)
                stale[j]["residentEpochs"][str(info["page"])] -= 1
                with self.assertRaises(ValueError):
                    budget.recovery(stale)
        with self.assertRaises(ValueError):
            budget.Cache(pages,2,1).acquire([0,0])

    def test_demand_is_group_instance_votes_with_page_id_ties(self):
        mesh,v2,info = make_case()
        groups,_ = budget.geometry(info,mesh,v2,b"")
        # Page 7 contributes two groups for each of two instances. Page 2
        # contributes only one for each of three instances. Votes are 4:3.
        a,b,c = [replace(g,page=p) for g,p in zip(groups,(7,7,2))]
        work = [(g,math.inf,math.inf) for g in (a,b,a,b,c,c,c)]
        self.assertEqual(budget.select(work,1),[7])
        self.assertEqual(budget.select(work+[(c,math.inf,math.inf)],1),[2])

    def test_failure_never_evicts_or_retries_quarantined_content(self):
        raw = {k:bytes([k])*16 for k in range(15)}
        pages = {k:(v,sha256(v).digest()) for k,v in raw.items()}
        for capacity in budget.SLOTS:
            cache = budget.Cache(pages,capacity,1,damaged=13)
            good = list(range(capacity))
            cache.acquire(good)
            # A hit cannot be turned into an IO failure by taking storage offline.
            hit, state = cache.acquire([0],unavailable=0)
            self.assertIn(0,hit)
            self.assertEqual(state["hitPages"],[0])
            order = list(cache.resident)
            for repeated in (False,True):
                returned,state = cache.acquire([13])
                self.assertFalse(returned)
                self.assertEqual(state["failures"],{"13":"Corrupt"})
                self.assertEqual(state["readPages"], [] if repeated else [13])
                self.assertEqual(state["quarantineHits"], [13] if repeated else [])
                self.assertEqual(list(cache.resident),order)
            cache.acquire([14],unavailable=14)
            self.assertEqual(list(cache.resident),order)
            ready,state = cache.acquire([14])
            self.assertIn(14,ready)
            self.assertEqual(state["evicted"],[order[0]])
            fresh = budget.Cache(pages,capacity,2)
            self.assertEqual(fresh.acquire([13])[1]["readPages"],[13])
            self.assertEqual(fresh.acquire([13])[1]["hitPages"],[13])

    def test_open_rechecks_independent_directory_identity(self):
        _,v2,_ = make_case()
        item = dict(meshSha256=v2[56:88].hex(),directorySha256=v2[88:120].hex(),
                    directoryBytes=budget.pages.HEADER.unpack_from(v2)[9])
        budget.validate_open(v2,item)
        v2[132] ^= 1
        with self.assertRaises(ValueError):
            budget.validate_open(v2,item)

    def test_versioned_directory_rejects_mixed_model_and_schema(self):
        item = dict(scene="synthetic",assetId="fixture",**dict.fromkeys(("meshSha256","modelSha256","leavesSha256",
                    "pagesSha256","directorySha256","instancesSha256"),"a"*64))
        model = dict(item,meshIndex=3,state="sourceOnly",parentSha256=None,parentPath=None)
        manifest = dict(schema="RVX.ParentIndexDirectory.v1", version=1,payloadVersion=1,
                        recordBytes=16,byteOrder="little",**model)
        model.update(parentDirectoryPath="build/RVXBatch01/vg62-parent-data/synthetic/mesh-3/directory.json",
                     parentDirectorySha256="b"*64)
        for key in ("meshSha256","version","payloadVersion","recordBytes","assetId"):
            with patch.object(budget,"checked_bytes",return_value=json.dumps({**manifest,key:"wrong"}).encode()):
                with self.assertRaises(ValueError):
                    budget.directory(model,item)


if __name__ == "__main__":
    unittest.main()
