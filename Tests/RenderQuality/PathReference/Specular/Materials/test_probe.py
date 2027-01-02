"""Offline checks for private room probe placement and log identity."""
import importlib.util
import json
from pathlib import Path
import unittest
from unittest.mock import patch

HERE = Path(__file__).resolve().parent


def load(path):
    spec = importlib.util.spec_from_file_location(path.stem, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


events, probe = load(HERE.parent/"events.py"), load(HERE/"probe.py")


def verify(log, enabled):
    with patch.object(Path, "read_text", return_value=log) as read:
        result = probe.verify(HERE, enabled)
        read.assert_called_once()
        return result


def event(row):
    return probe.MARKER+json.dumps(row)+"\n"


class RoomBox(unittest.TestCase):
    def test_overlay(self):
        path = events.ROOT/events.SAMPLE
        source = path.read_text(encoding="utf-8-sig")
        for previous in (events.sample(source), events.transform(path, source)):
            result = probe.transform(previous)
            self.assertEqual(result.count('#include "RoomBox.h"'), 1)
            self.assertEqual(result.count("RoomBox::Install("), 1)
            self.assertLess(result.index("if (m_roomGI && !m_giEnabled"), result.index("RoomBox::Install("))
            self.assertLess(result.index("RoomBox::Install("), result.index("m_giEnabled = true;"))
            self.assertEqual(result.count("CoatEvent::MoveTable("), 1)
            with self.assertRaises(ValueError):
                probe.transform(result)
        with self.assertRaises(ValueError):
            probe.transform(source)
        self.assertEqual(probe.SOURCES, [HERE/"probe.py", HERE/"RoomBox.h"])

    def test_identity(self):
        off = dict(enabled=False, skybox=1, prefilteredEnvironmentAssetId=2**64-7, entity=0)
        on = dict(off, enabled=True, entity=5, customCubemapAssetId=off["prefilteredEnvironmentAssetId"], **probe.BOX)
        for row in (off, on):
            self.assertEqual(verify("Renderer\n"+event(row)+"Presented\n", row["enabled"]), row)
        for bad in (dict(on, entity=1), dict(on, skybox=0), dict(on, entity=True),
                    dict(on, priority=-1), dict(on, useBoxProjection=1), dict(on, extent=[1, 2, 3]),
                    dict(on, center=[3.8, 0, -1]), dict(on, customCubemapAssetId=17),
                    dict(on, hasValidData=False), dict(on, extra=123), dict(on, useHDR=False)):
            with self.assertRaises(ValueError):
                verify(event(bad), True)
        for bad in ("", event(off), event(on)*2, "prefix "+event(on), event(on).replace("{", '{"skybox":3,')):
            with self.assertRaises(ValueError):
                verify(bad, True)
        with self.assertRaises(ValueError):
            verify(event(dict(off, entity=5)), False)

    def test_receiver_coverage(self):
        # Representative Hero floor points, including the feathered edge.
        def influence(point):
            d = max(abs(p-c)/e for p, c, e in zip(point, probe.CENTER, probe.EXTENT, strict=True))
            return max(0, min(1, (1-d)*min(probe.EXTENT)/probe.BLEND))

        for z in (-1.44, -2.38):
            self.assertEqual(influence([2.25, 0, z]), 0)
            self.assertAlmostEqual(influence([2.5625, 0, z]), .5)
            self.assertEqual(influence([2.86, 0, z]), 1)
        self.assertGreater(influence([5.10518, .73107, -2.31789]), 0)


if __name__ == "__main__":
    unittest.main()
