"""Offline positive and negative controls for the portable Gorge reference."""

from hashlib import sha256
import json
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

import gorge_pixel as pixel
import run_gorge as gorge


class ReferenceTests(unittest.TestCase):
    def test_reference_has_both_views_and_relative_inventory(self):
        reference = gorge.read_reference()
        shaders = reference["stockShaderInventory"]
        self.assertEqual(len(shaders), 140)
        self.assertEqual(sum(path.startswith("DX12/") for path in shaders), 139)
        self.assertTrue(all(not Path(path).is_absolute() and ".." not in Path(path).parts for path in shaders))
        for view in ("hero", "forest"):
            path, rows = gorge.reference_frames("stock", view, reference, {})
            self.assertEqual(path, gorge.REFERENCE)
            self.assertEqual([row["tick"] for row in rows], [22, 23, 24])

    def test_wrong_pixels_and_wrong_jitter_are_refused(self):
        rows = gorge.read_reference()["frames"]["hero"]
        wrong_hash = [dict(row, imageSha256="0" * 64) for row in rows]
        with self.assertRaisesRegex(ValueError, "stock pixels"):
            gorge.compare_frames(wrong_hash, rows, False)
        self.assertFalse(gorge.compare_frames(wrong_hash, rows, True)[0]["equal"])
        wrong_pose = [dict(row, jitterY=0.) for row in rows]
        with self.assertRaisesRegex(ValueError, "render history"):
            gorge.compare_frames(wrong_pose, rows, True)

    def test_cook_relocation_metadata_is_independent_of_actual_code_identity(self):
        with TemporaryDirectory() as temp:
            root = Path(temp)
            current = root / "runtime"
            current.mkdir()
            source = b"GBufferOutput PSGBuffer(PSInput input, bool isFrontFace : SV_IsFrontFace)\n{\n}\n"
            (current / pixel.ASSET).write_bytes(source)
            catalog = {"programs": [{"asset": pixel.ASSET, "entry": pixel.ENTRY,
                                     "stage": "Pixel", "backends": ["DX12"]}]}
            gorge.write(current / pixel.CATALOG, catalog)
            work = root / "different-cook-tag"
            staged = work / "source"
            staged.mkdir(parents=True)
            (staged / pixel.ASSET).write_bytes(pixel.simplified(source, (453, 454)))
            gorge.write(staged / pixel.CATALOG, catalog)
            gorge.write(work / pixel.CATALOG, catalog)
            stock_path = root / "standard/target.rvxshader"
            stock = pixel.ShaderArtifact((pixel.ASSET, pixel.ENTRY, "DX12", "test"),
                                          (1,), b"perm", b"DXBC stock", b"reflect")
            changed = stock._replace(code=b"DXBC variant")
            expected = {"changedPrograms": [stock_path.name], "materialSlots": {"211": 453, "212": 454},
                        "program": {"asset": pixel.ASSET, "entry": pixel.ENTRY},
                        "stockCodeSha256": pixel.code_digest(stock), "variantCodeSha256": pixel.code_digest(changed)}
            files = {stock_path.name: sha256(changed.code).hexdigest()}
            receipt = {**expected, "schema": "RVX.GorgeGeometry.PixelCook.v1", "sourceCommit": "a" * 40,
                       "artifactRoot": str(work / "shaders/DX12"), "files": files,
                       "shaderInputs": pixel.source_hashes(current), "variantSource": pixel.source_hashes(staged),
                       "shaderCatalogSha256": gorge.digest(work / pixel.CATALOG),
                       "recookedStockCodeSha256": pixel.code_digest(stock), "commands": {"moved": ["tool", "new-path"]}}
            result = work / "result.json"
            gorge.write(result, receipt)
            with patch.object(pixel, "SOURCE", current):
                with patch.object(pixel, "artifact", side_effect=[stock, changed]):
                    pins = pixel.validate_cook(work, expected, stock_path, files)
                    self.assertEqual(pins[result], gorge.digest(result))
                receipt["commands"] = {"another": ["different-tool-path"]}
                result.write_text(json.dumps(receipt), encoding="utf-8")
                with patch.object(pixel, "artifact", side_effect=[stock, changed]):
                    newer = pixel.validate_cook(work, expected, stock_path, files)
                    self.assertNotEqual(newer[result], pins[result])
                with patch.object(pixel, "artifact", side_effect=[stock, changed._replace(code=b"DXBC wrong")]):
                    with self.assertRaisesRegex(ValueError, "unexpected GBuffer DXBC"):
                        pixel.validate_cook(work, expected, stock_path, files)
                receipt["materialSlots"]["212"] = 999
                result.write_text(json.dumps(receipt), encoding="utf-8")
                with self.assertRaisesRegex(ValueError, "material slots"):
                    pixel.validate_cook(work, expected, stock_path, files)


if __name__ == "__main__":
    unittest.main()
