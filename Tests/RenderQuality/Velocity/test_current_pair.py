"""Failure controls for the rebooted matched-source C7 study."""
from pathlib import Path
import unittest
from unittest.mock import patch

import current_pair as pair


class CurrentPair(unittest.TestCase):
    def test_instrumented_controls_differ_only_in_recording_owner(self):
        source = pair.VELOCITY.read_text(encoding="utf-8-sig")
        changed = pair.control_unit(pair.VELOCITY, source)
        self.assertNotEqual(source, changed)
        self.assertEqual(pair.separate(pair.builder.transform(pair.VELOCITY, source)),
                         pair.capture_unit(pair.VELOCITY, source))
        self.assertEqual(changed.replace("false, nullptr);", "false, &cache);"), source)

    def test_rejects_wrong_or_ambiguous_translation_unit(self):
        source = pair.VELOCITY.read_text(encoding="utf-8-sig")
        with self.assertRaises(ValueError):
            pair.control_unit(Path("wrong.cpp"), source)
        for data in ("", source+source):
            with self.assertRaises((ValueError, RuntimeError)):
                pair.separate(data)

    def test_preserves_original_shader_pins(self):
        _, original = pair.measurement.shader_inputs(False)
        _, adjusted = pair.measurement.shader_inputs(True)
        self.assertEqual(original.keys(), adjusted.keys())
        self.assertIn(sum(adjusted[k] != v for k, v in original.items()), (4, 5))
        mixed = dict(adjusted)
        name = pair.measurement.gorge.STOCK_SHADERS/"DX12/768f05c95d1c1ace.rvxshader"
        old, new = ("112567868967e4cefa1a0d847c8ae1e3e2e2f26254958eb1fb681a336111a0c2",
                    "ebb97079a98f4fec2b6c1c75756e0814f79e07eb61892b06cbf079949a8ec85d")
        mixed[name] = new if adjusted[name] == old else old
        with patch.object(pair.measurement.gorge, "digest", side_effect=mixed.__getitem__):
            with self.assertRaises(ValueError):
                pair.measurement.current_shaders(original)
        with patch.object(pair.measurement.gorge, "digest", return_value="0"*64):
            with self.assertRaises(ValueError):
                pair.measurement.current_shaders(original)

    def test_unsafe_arms_rejected(self):
        for arm in ("pair-../-off", "../before", "pair-unnamed", "pair-boot-active"):
            with self.assertRaises(ValueError):
                pair.measurement.identity_for(arm)

    def test_dirty_checkout_or_wrong_receipt_rejected_even_at_same_commit(self):
        expected = dict(digest="d"*64, algorithm="sha256:path-state-content-v1", fileCount=7)
        proof = dict(source=dict(productFingerprint=expected))
        with patch.object(pair, "current_fingerprint", return_value=expected):
            pair.require_snapshot(proof)
        for row in (dict(expected, fileCount=8), dict(expected, digest="a"*64), dict(expected, algorithm="other")):
            with patch.object(pair, "current_fingerprint", return_value=row):
                with self.assertRaises(ValueError):
                    pair.require_snapshot(proof)


if __name__ == "__main__":
    unittest.main()
