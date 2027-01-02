"""Offline tests with synthetic inputs only. Never launch the engine or change real evidence."""
from copy import deepcopy
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

from PIL import Image

import publish as p


def fixture(root):
    (root / p.BATCH).mkdir(parents=True)
    path = root / "synthetic.ppm"
    path.write_bytes(p.audit.HEADER + b"\x0a\x20\x00\x00\xff\x80" * (2560 * 720))
    sha = p.digest(path.read_bytes())
    captures, rounds = [], []
    for scene in p.SCENES:
        for api in p.APIS:
            for profile in p.PROFILES:
                captures.append(dict(scene=scene, backend=api, profile=profile, image=str(path), imageSha256=sha,
                                     execution=dict(presentedFrame=121)))
            for motion in (True, False):
                for pair in range(4, 0, -1):
                    ok = pair < 4
                    t = dict(meanFps=1000 / (pair + 13), overBudgetFrames=0 if ok else 300,
                             meetsMeanFps=ok, meetsP95=ok, presentReturnIntervalMs={
                                 k: pair + 13 for k in ("mean", "p95", "p99", "max")})
                    rounds.append(dict(scene=scene, backend=api, pair=pair, motion=motion,
                                       timings=t, runId=f"fixture-{len(rounds)}", meetsBudget=ok))
    data = dict(schema="RVX.DeliveryBaseline", schemaVersion=1, prefix=p.PREFIX, build=str(root / p.BUILD),
                minimumFps=60, frameBudgetMs=16.67, passed=True, visualApproval=False,
                sourceCommit="0" * 40, captures=captures, rounds=rounds, **p.audit.budgets(rounds))
    raw = p.encode(data).encode()
    (root / p.MATRIX).write_bytes(raw)
    plan = dict(id="delivery-matrix", command="fixture Tests/RenderQuality/Delivery/matrix.py "
                "--build build/win_x64_release --prefix delivery01 --output build/RVXBatch01/matrix.json",
                expectedArtifact=p.MATRIX.as_posix(), required=True)
    entry = dict(verificationId=plan["id"], command=plan["command"], artifact=plan["expectedArtifact"],
                 result="passed", exitCode=0, artifactSha256=p.digest(raw))
    feature = dict(schema="RVX.RenderEvidence", schemaVersion=1, verification=[plan], evidence=[entry])
    (root / "build/Verification").mkdir(parents=True)
    (root / "build/Verification/RenderEvidence.json").write_text(json.dumps(feature), encoding="utf-8")
    return data


class ViewerTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name).resolve()
        self.data = fixture(self.root)
        swap = patch.object(p, "ROOT", self.root)
        swap.start()
        self.addCleanup(swap.stop)
        self.view = self.root / p.BATCH / "delivery-fixture"

    def test_revalidate_all_sources(self):
        with patch.object(p.audit, "collect", return_value=self.data) as collect:
            result, _ = p.verified(p.MATRIX)
            self.assertEqual(result, self.data)
            collect.assert_called_once_with(self.root / p.BUILD, p.PREFIX)
            self.data["rounds"][0]["timings"]["meetsP95"] = 0
            with self.assertRaisesRegex(ValueError, "differs"):
                p.verified(p.MATRIX)

    def test_evidence_is_mandatory(self):
        ledger = self.root / "build/Verification/RenderEvidence.json"
        original = p.parse(ledger.read_bytes())
        for mismatch in (dict(exitCode=1), dict(command="other"), dict(result="failed"),
                         dict(artifact="elsewhere"), dict(artifactSha256="f"*64), dict(verificationId="other")):
            changed = deepcopy(original)
            changed["evidence"][0].update(mismatch)
            ledger.write_text(json.dumps(changed), encoding="utf-8")
            with self.subTest(mismatch=mismatch), self.assertRaises(ValueError):
                p.verified(p.MATRIX)

    def test_unregistered_path_or_data(self):
        with self.assertRaisesRegex(ValueError, "matrix path"):
            p.verified(Path("elsewhere"))
        with (self.root / p.MATRIX).open("ab") as stream:
            stream.write(b" ")
        with self.assertRaisesRegex(ValueError, "digest"):
            p.verified(p.MATRIX)

    def test_keep_prior_outputs(self):
        for tag in ["../delivery-out", "delivery-../path", "delivery-other/"]:
            with self.assertRaisesRegex(ValueError, "tag"):
                p.publish(p.MATRIX, tag)
        self.view.mkdir()
        with self.assertRaisesRegex(ValueError, "Preserve"):
            p.publish(p.MATRIX, self.view.name)
        (self.root / p.PAGE).write_bytes(b"prior")
        with self.assertRaisesRegex(ValueError, "Preserve"):
            p.publish(p.MATRIX, "delivery-other")
        self.assertEqual((self.root / p.PAGE).read_bytes(), b"prior")

    def test_coverage_and_round_order(self):
        model, sources = p.model(self.data, self.view / "images")
        self.assertEqual(len(sources), 16)
        self.assertEqual(model["misses"], 8)
        for scene in model["scenes"]:
            self.assertEqual(len(scene["views"]), 4)
            for rows in scene["series"].values():
                self.assertEqual([(r["motion"], r["pair"]) for r in rows],
                                 [(motion, pair) for motion in (False, True) for pair in range(1, 5)])
        for key in ("captures", "rounds"):
            changed = deepcopy(self.data)
            changed[key][-1] = changed[key][0]
            with self.assertRaisesRegex(ValueError, "Duplicate"):
                p.model(changed, self.view)
            changed[key].pop()
            with self.assertRaisesRegex(ValueError, "Incomplete"):
                p.model(changed, self.view)

    def test_pin_and_pixels(self):
        src = self.root / "synthetic.ppm"
        dest = self.root / "image.png"
        raw = src.read_bytes()
        with self.assertRaisesRegex(ValueError, "mismatch"):
            p.convert(src, "f"*64, dest)
        digest = p.convert(src, p.digest(raw), dest)
        self.assertEqual(p.digest(dest.read_bytes()), digest)
        with Image.open(dest) as result:
            self.assertEqual(result.tobytes(), raw[len(p.audit.HEADER):])
        with self.assertRaises(FileExistsError):
            p.convert(src, p.digest(raw), dest)
        for malformed in (raw[:-1], b"P3" + raw[2:]):
            src.write_bytes(malformed)
            with self.assertRaisesRegex(ValueError, "P6"):
                p.convert(src, p.digest(malformed), dest)

    def test_corrupt_png_refused(self):
        src = self.root / "synthetic.ppm"
        sha = p.digest(src.read_bytes())
        corrupt = Image.new("RGB", (2560, 1440))
        corrupt.format = "PNG"
        with patch.object(Image, "open", return_value=corrupt):
            with self.assertRaisesRegex(ValueError, "RGB bytes"):
                p.convert(src, sha, self.root / "bad.png")

    def test_failed_export_never_issues_a_page(self):
        with patch.object(p.audit, "collect", return_value=self.data):
            (self.root / "synthetic.ppm").write_bytes(b"corrupt")
            with self.assertRaisesRegex(ValueError, "mismatch"):
                p.publish(p.MATRIX, self.view.name)
        self.assertFalse((self.root / p.PAGE).exists())
        self.assertFalse(p.parse((self.view / "result.json").read_bytes())["passed"])


if __name__ == "__main__":
    unittest.main()
