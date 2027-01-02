"""One absolute resource identity, mutually exclusive execution and independent archives."""
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import station


class SensorPath(unittest.TestCase):
    def setUp(self):
        # Operate only on our own fresh empty test tree. No current sensor
        # or previous capture is ever reserved or moved by this test.
        temp = tempfile.TemporaryDirectory(dir=station.ROOT/"build")
        self.addCleanup(temp.cleanup)
        root = Path(temp.name).resolve()
        home = root/"build/Reference"
        home.mkdir(parents=True)
        self.home = home
        scope = patch.multiple(station,ROOT=root,HOME=home,LIVE=home/"_RoomSensor")
        scope.start()
        self.addCleanup(scope.stop)

    def stage(self, name):
        app = self.home/name/"app"
        room = app/station.ROOM
        room.mkdir(parents=True)
        for path in (app/"RenderVerseSamplesCooked.exe",room/"catalog.json",room/"renderverse-samples.json"):
            path.write_bytes(b"fixture")
        return app,station.inventory(app)

    def test_identity_and_return(self):
        common = []
        for name in ("spec-a","spec-b"):
            app,files = self.stage(name)
            observation = app.parent/"fixed"
            observation.mkdir()
            with station.activate(app,files) as running:
                self.assertFalse(app.exists())
                common.append(running/station.ROOM)
                self.assertEqual(station.archived_room(observation,common[-1]),common[-1])
            self.assertEqual(station.archived_room(observation,common[-1]),app/station.ROOM)
            self.assertEqual(station.inventory(app),files)
        self.assertEqual(*common)

    def test_collision_and_exception_restore(self):
        a = self.stage("spec-a")
        b = self.stage("spec-b")
        with self.assertRaisesRegex(ValueError,"Example launch failure"):
            with station.activate(*a):
                with self.assertRaisesRegex(RuntimeError,"never overwrite"):
                    with station.activate(*b):
                        self.fail("Cannot mount over a running measurement")
                raise ValueError("Example launch failure")
        self.assertFalse(station.LIVE.exists())
        for p,files in (a,b):
            self.assertEqual(station.inventory(p),files)

    def test_unexpected_files_and_archive(self):
        app,files = self.stage("spec-a")
        with self.assertRaises(RuntimeError):
            with station.activate(app,{}):
                self.fail("Missing inventory")
        (app.parent/"result.json").write_bytes(b"{}")
        with self.assertRaisesRegex(RuntimeError,"recorded experiment"):
            with station.activate(app,files):
                self.fail("Completed capture remounted")
        self.assertEqual(station.inventory(app),files)

    def test_transient_busy_file_is_bounded_but_unrelated_errors_propagate(self):
        app, files = self.stage("spec-busy")
        real = Path.rename
        calls = []
        def busy(path, target):
            calls.append((path,target))
            if len(calls) in (1,3):
                error = PermissionError("busy")
                error.winerror = 5
                raise error
            return real(path,target)
        with patch.object(Path,"rename",busy), patch.object(station.time,"sleep") as pause:
            with station.activate(app,files):
                self.assertTrue(station.LIVE.is_dir())
            self.assertEqual(len(calls),4)
            self.assertEqual(pause.call_count,2)
        with patch.object(Path,"rename",side_effect=PermissionError("permanent")) as move:
            with self.assertRaises(PermissionError):
                with station.activate(app,files):
                    self.fail("Permanent error admitted")
            self.assertEqual(move.call_count,1)
        self.assertEqual(station.inventory(app),files)

    def test_foreign_root(self):
        app,files = self.stage("unrelated")
        with self.assertRaisesRegex(RuntimeError,"local specular study"):
            with station.activate(app,files):
                self.fail("Foreign input")
        self.assertEqual(station.inventory(app),files)

    def test_redirected_or_linked_file(self):
        app,files = self.stage("spec-test")
        extra = app/"extra.txt"
        extra.hardlink_to(app/"RenderVerseSamplesCooked.exe")
        with self.assertRaisesRegex(RuntimeError,"Unexpected sensor input"):
            with station.activate(app,files):
                self.fail("Hardlink admitted")
        self.assertFalse(station.LIVE.exists())


if __name__=="__main__":
    unittest.main()
