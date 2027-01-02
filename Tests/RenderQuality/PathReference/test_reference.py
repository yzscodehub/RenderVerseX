"""CPU measurement guardrails. No GPU or device creation."""
import json
from pathlib import Path
import re
import tempfile
import unittest
from unittest.mock import patch
from urllib.parse import urlsplit

import numpy as np

import compare
import report
import run


def fixture():
    data=np.zeros((3,4),dtype=run.FILM)
    data["depth"]=5
    data["material"]=1
    data["mesh"]=32
    data["segments"]=4
    data["color"][:,:,1,:]=.18
    return data


class FilmTests(unittest.TestCase):
    def test_primary_and_fallback_viewer_links_resolve(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory).resolve()
            home = root / "build/Reference"
            home.mkdir(parents=True)
            page = root / "build/RoomReference.html"
            evidence = home / "verified/result.json"
            doc = dict(passed=True, schema="RVX.PathReference.Comparison.v1", pairedSPP=256,
                       regionSPP=1024, depth=9, regions=dict.fromkeys(report.NAMES),
                       capture="archive", pins={})
            evidence.parent.mkdir()
            evidence.write_text("{}", encoding="utf8")

            def write_images(folder, *_):
                (folder / "cpu.png").touch()
                for i in range(12):
                    (folder / f"layer{i}.pfm").touch()
                return []

            with patch.multiple(report, ROOT=root, HOME=home, PAGE=page), \
                 patch.object(report, "destination", side_effect=lambda tag: home / tag), \
                 patch.object(report, "bound", side_effect=[doc, {}, doc, {}]), \
                 patch.object(report, "SEEDS", ()), patch.object(report, "verify"), \
                 patch.object(report, "publish", side_effect=write_images):
                report.main("first", "verified")
                original = page.read_bytes()
                report.main("second", "verified")
            self.assertEqual(page.read_bytes(), original)
            for target, tag in ((page, "first"), (home / "second/preview.html", "second")):
                text = target.read_text(encoding="utf8")
                payload = re.search(r'id="reference"[^>]*>(.+?)</script>', text, re.S)
                self.assertIsNotNone(payload)
                data = json.loads(payload.group(1))
                self.assertEqual((target.parent / data["images"]["cpu"]).resolve(), home / tag / "images/cpu.png")
                self.assertEqual((target.parent / data["evidence"]).resolve(), evidence)
                for link in ("Tests/RenderQuality/PathReference/run.py", "Docs/build-truth.md"):
                    with self.subTest(target=target.name, link=link):
                        url, = (href for href in re.findall(r'href="([^"]+)"', text) if link in href)
                        self.assertEqual((target.parent / urlsplit(url).path).resolve(), root / link)

    def test_hdr_io(self):
        self.assertEqual(run.FILM.itemsize,80)
        with tempfile.TemporaryDirectory() as parent:
            p=Path(parent)/"output.bin"
            a=fixture()
            a.tofile(p)
            output=run.film(p,(10,15,4,3))
            np.testing.assert_array_equal(output,a)
            del output
            for rect in ((10,15,3,3),(2559,15,4,3),(-1,15,4,3)):
                with self.assertRaises(RuntimeError):
                    run.film(p,rect)
            for k,bad in [("variance",-1.),("variance",float("nan")),("depth",0),("material",19),
                          ("mesh",65),("color",float("inf")),("color",-.01)]:
                broken=fixture()
                broken[k][0,0]=bad
                broken.tofile(p)
                with self.subTest(field=k),self.assertRaises(RuntimeError):
                    run.film(p,(0,0,4,3))

    def test_linear_pfm_row_order_and_precision(self):
        with tempfile.TemporaryDirectory() as parent:
            p=Path(parent)/"output.pfm"
            data=np.arange(36,dtype=np.float32).reshape(3,4,3)/7
            report.pfm(p,data)
            with p.open("rb") as f:
                self.assertEqual(f.readline(),b"PF\n")
                self.assertEqual(f.readline(),b"4 3\n")
                self.assertEqual(f.readline(),b"-1.0\n")
                np.testing.assert_array_equal(np.frombuffer(f.read(),"<f4").reshape(3,4,3),data[::-1])
            with self.assertRaises(FileExistsError):
                report.pfm(p,data)

    def test_statistics_are_linear(self):
        a,b=fixture(),fixture()
        a["color"][:,:,2,:]=.32
        b["color"][:,:,3,:]=.32
        a["variance"]=b["variance"]=.16
        row=compare.pair(a,b,16)
        self.assertAlmostEqual(row["linearY"],.50,6)
        self.assertAlmostEqual(row["meanSE"],(.16/(32*12))**.5,6)
        self.assertAlmostEqual(row["layers"]["glossy"],.16,6)
        self.assertAlmostEqual(row["seedMeanAbsDelta"],0,6)
        b["mesh"][0,0]=2
        with self.assertRaises(RuntimeError):
            compare.pair(a,b,16)

    def test_manual_ev_scale(self):
        self.assertAlmostEqual(compare.exposure(1),1/2.4)
        x=np.array([0,.01,.18,1.,10.,100.])
        for ev in (-2,0,1,4):
            self.assertTrue(np.all(np.diff(compare.display(x,ev).astype(float))>=0))
            np.testing.assert_array_equal(compare.display(x,ev),compare.display(2*x,ev+1))
        for bad in (np.nan,np.inf,-1.):
            with self.assertRaises(RuntimeError):
                compare.display(np.array([bad]))

    def test_background_and_mismatched_or_mixed_surfaces_are_rejected(self):
        grid=(360,640)
        base=np.broadcast_to(fixture()[0,0],(1440,2560))
        depth=np.full(grid,5,dtype=float)
        rt=dict(distance=depth,rgb=np.ones((*grid,3)),cpu=np.array([.3]))
        def score(arr):
            return compare.region_stats(arr,rt,(0,0,4,4))
        row=score(base)
        self.assertEqual(row["matched"],1)
        self.assertAlmostEqual(row["bias"],.7)
        depth[0,0]=4
        self.assertEqual(score(base)["matched"],0)
        depth[0,0]=5
        data=np.tile(fixture(),(2,2))
        # Only the first sample's 3x3 footprint is accessed.
        data["material"][2,2]=12
        self.assertEqual(score(data)["matched"],0)
        data["material"][2,2]=1
        data["mesh"][1,1]=4
        self.assertEqual(score(data)["matched"],0)
        data["mesh"][1,1]=32
        data["mesh"][1,2]=3
        self.assertFalse(score(data)["available"])
        data["mesh"][1,2]=32
        data["material"][2,1]=16
        self.assertFalse(score(data)["available"])
        peer=dict(rt,distance=np.zeros_like(depth))
        self.assertFalse(compare.region_stats(base,rt,(0,0,4,4),peer)["available"])

    def test_both_backend_depth_and_selected_response(self):
        grid=(360,640)
        plane=np.ones((*grid,3),np.float32)
        rt=dict(distance=np.full(grid,5),rgb=plane*.75,postGI=plane*.5,baseline=plane*.25,
                cpu=np.array([1.]),cpuGloss=np.array([.8]),cpuDiffuse=np.array([.2]))
        row=compare.region_stats(np.tile(fixture(),(2,2)),rt,(0,0,4,4),rt)
        self.assertAlmostEqual(row["remainingY"],.25)
        self.assertAlmostEqual(row["resolvedSelectedY"],.50)
        self.assertAlmostEqual(row["bias"],-.25)

    def test_manifest_and_geometry_identity(self):
        camera,pins=run.assets()
        self.assertEqual(camera["id"],"hero")
        self.assertEqual(len(pins),33)
        with patch.object(run,"CATALOG","wrong"):
            with self.assertRaises(RuntimeError):
                run.assets()

    def test_paths_not_reused(self):
        with self.assertRaises(RuntimeError):
            run.destination("../bad")
        with patch("build_ref.os.path.lexists",return_value=True),self.assertRaises(RuntimeError):
            run.destination("existing")


if __name__=="__main__":
    unittest.main()
