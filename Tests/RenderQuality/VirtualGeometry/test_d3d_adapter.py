"""Classification tests independent of the currently installed display driver."""
from pathlib import Path
from unittest.mock import patch
import contextlib
import io
import json
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[3]/"Scripts/Diagnostics"))
import CheckD3DAdapter as probe


class DriverTests(unittest.TestCase):
    def setUp(self):
        self.record = dict(software=False, deviceCreated=False, live={"path":"old.dll", "exists":False},
                           configured=[{"path":"other.dll", "exists":True}])

    def test_warp_is_never_hardware(self):
        self.assertEqual(probe.classify(dict(self.record, software=True, deviceCreated=True)), "software")

    def test_created_device_outweighs_optional_metadata(self):
        self.assertEqual(probe.classify(dict(self.record, deviceCreated=True)), "hardware-ready")

    def test_stale_driver_is_distinct_from_missing_registration(self):
        self.assertEqual(probe.classify(self.record), "live-umd-missing-with-other-configured-path")
        self.record["configured"] = []
        self.assertEqual(probe.classify(self.record), "live-umd-missing")

    def test_inaccessible_file_is_not_missing(self):
        with patch.object(Path, "stat", side_effect=PermissionError("blocked")):
            self.record["live"] = probe.path_status(str(Path.cwd()/"file.dll"))
        self.assertEqual(probe.classify(self.record), "device-unavailable")
        self.assertIn("pathError", self.record["live"])
        self.assertEqual(probe.path_status("name.dll"), {})

    def test_unavailable_metadata_still_runs_device_probe(self):
        with patch.object(probe, "configured_drivers", side_effect=PermissionError("denied")), \
             patch.object(probe, "adapters", return_value=[dict(result="software")]) as run, \
             patch.object(sys, "argv", ["probe", "--require-hardware"]), \
             contextlib.redirect_stdout(io.StringIO()) as output:
            self.assertEqual(probe.main(), 2)
        run.assert_called_once_with([])
        doc = json.loads(output.getvalue())
        self.assertFalse(doc["hardwareReady"])
        self.assertEqual(doc["registryError"], "denied")

    def test_hresult(self):
        self.assertEqual(probe.hresult(0x887A0004 - 2**32), "0x887A0004")

    def test_optional_registry_metadata_rejects_incorrect_types(self):
        from unittest.mock import MagicMock
        registry = MagicMock()
        registry.QueryInfoKey.return_value = (1, 0, 0)
        registry.EnumKey.return_value = "0000"
        for match, version, names in ((7, "v", []), ("PCI", None, [""]*4),
                                      ("PCI", "v", 3), ("PCI", "v", [""]*3+[123])):
            registry.QueryValueEx.side_effect = [(match, 0), (version, 0), (names, 0)]
            with patch.dict(sys.modules, {"winreg": registry}):
                self.assertEqual(probe.configured_drivers(), [])


if __name__ == "__main__":
    unittest.main()
