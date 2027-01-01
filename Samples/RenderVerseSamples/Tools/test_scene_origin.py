"""Offline controls for source-package custody and exact paired relocation checks."""
import copy
from datetime import datetime, timedelta, timezone
from pathlib import Path
import unittest
from unittest.mock import patch

import numpy as np

import verify_scene_origin as origin


def summary(index, root, pixels):
    start = datetime(2026, 1, 1, tzinfo=timezone.utc) + timedelta(seconds=index)
    return dict(start=start.isoformat(), end=(start + timedelta(milliseconds=100)).isoformat(),
                key="run-" + str(index), processId=10+index, workingDirectory=str(root / ("work-" + str(index))),
                result=str(root / (str(index) + ".json")), executable=str(root / "app.exe"),
                executableSha256="3"*64, camera=dict(cameraBookmarkId="hero", captureTick=120),
                files={"frame.ppm": origin.digest(pixels.tobytes())},
                work=dict(gi=dict(receivers=1234, diffuseGIRays=1700), geometry=None))


def pairs():
    image = np.array([[0, 2, 30], [122, 15, 202]], dtype=np.uint8)
    result = []
    for n, (tag, profile, api) in enumerate(origin.ROLES):
        before = summary(2*n + 1, origin.LAB, image)
        after = summary(2*n, origin.BASE.parent, image)
        result.append(dict(tag=tag, profile=profile, backend=api,
                           **origin.pair_result(before, after, image, image)))
    return result


class OriginTests(unittest.TestCase):
    def test_each_origin_launch_and_review_have_independent_campaigns(self):
        labels = set()
        for tag, profile, api in origin.ROLES:
            site = origin.LAB / "rvx-09-version-r2" / origin.migration.TAGS[tag]
            key, argv, command = origin.task("origin09r2", tag, profile, api, site, "a"*64, "ship09-make-"+tag+"-r2")
            self.assertIn(" --package '" + site.as_posix() + "' ", command)
            self.assertEqual(argv[-1], "build/RVXBatch01/" + key + ".json")
            self.assertNotEqual(key, origin.migration.case_id("ship09r2", tag, profile, api))
            labels.add(key)
        self.assertEqual(len(labels), 24)
        a = origin.compare_task("origin09r2", "ship09r2")
        self.assertNotEqual(a[0], origin.compare_task("origin09r2", "ship09retry")[0])
        self.assertNotEqual(a[0], origin.compare_task("origin09retry", "ship09r2")[0])
        self.assertEqual(a[1], ["--batch", "origin09r2", "--compare", "ship09r2", "--output",
                                "build/RVXBatch01/" + a[0] + ".json"])

    def test_bad_origin_and_reused_role_rejected(self):
        site = origin.LAB / "rvx-version" / "authored-living-room"
        args = ["origin09r1", "room", "realtime", "dx12", site, "f"*64, "ship09-make-room"]
        for n, value in ((0, "ship09r1"), (0, "../"), (1, "station"), (2, "wide"), (3, "auto"),
                         (4, origin.BASE / "other" / site.name), (4, site.parent / "roadside-station"),
                         (4, origin.LAB / "a'b" / site.name), (5, "f"*63), (6, "ship09-make-gorge")):
            changed = args.copy()
            changed[n] = value
            with self.subTest(field=n, value=value), self.assertRaises(ValueError):
                origin.task(*changed)
        with self.assertRaises(ValueError):
            origin.compare_task("origin09r1", "origin09r2")

    def test_command_binding_is_checked_on_replay(self):
        key, args, cmd = spec = origin.compare_task("origin09a", "ship09b")
        row = dict(id=key, command=cmd, required=True, expectedArtifact=args[-1])
        ledger = dict(features=[dict(id="gfx-24", verification=[row], evidence=[])])
        with patch.object(Path, "resolve", return_value=origin.LAB):
            self.assertEqual(origin.registered(ledger, spec, fresh=False), origin.BASE / args[-1])
            row["command"] += " --other"
            with self.assertRaises(ValueError):
                origin.registered(ledger, spec, fresh=False)

    def test_only_exact_original_application_modules_are_allowed_from_build(self):
        site = origin.LAB / "version" / "rainfall-gorge"
        exe, dll = site / origin.migration.bundle.HOST, site / "fmt.dll"
        product = dict(package=str(site), localDlls=["fmt.dll"])
        os_root = origin.BASE.parent / "Windows"
        external = os_root / "System32/kernel32.dll"

        def audit(paths, alias=None):
            with patch.object(origin.migration, "module_path",
                              side_effect=lambda p: ((alias or {}).get(p, p), True)):
                return origin.origin_modules(paths, product, windows_root=os_root, registered_vulkan={})

        self.assertEqual(audit([exe, dll, external])["externalNames"], ["kernel32.dll"])
        other = origin.BASE / "build/unrelated/fmt.dll"
        for paths in ([exe], [exe, other], [exe, dll, site / "dxcompiler.dll"],
                      [exe, dll, origin.BASE / "build/foreign/tool.dll"], [exe, dll, os_root / "fmt.dll"]):
            with self.assertRaises(ValueError):
                audit(paths)
        with self.assertRaises(ValueError):
            audit([exe, dll], {dll: other})
        with self.assertRaises(ValueError):
            audit([exe, dll, external], {external: origin.BASE / "tool.dll"})
        with patch.object(origin.migration, "module_path", side_effect=lambda p: (p, True)):
            with self.assertRaises(ValueError):
                origin.migration.audit_modules([exe, dll], product, windows_root=os_root, registered={})

    def test_original_cannot_rebind_a_valid_make_to_another_directory(self):
        tag = "room"
        name = origin.migration.TAGS[tag]
        folder = origin.LAB / "rvx-v" / name
        pin = "f"*64
        make = "ship09-make-room"
        built = dict(scene=name, version="rvx-v", manifestSha256=pin)
        spec = dict(id=make, command="make --output build/RVXBatch01/wrong/" + name)
        ledger = dict(features=[dict(id="gfx-24", verification=[spec])])
        with patch.object(Path, "resolve", return_value=folder), \
             patch.object(origin.migration.joint, "load_evidence", return_value=built), \
             patch.object(origin.migration.bundle, "verify", return_value={}) as verify:
            with self.assertRaisesRegex(ValueError, "Unregistered original"):
                origin.original(ledger, folder, tag, pin, make, "a"*40)
            verify.assert_not_called()
            spec["command"] = "make --output " + folder.relative_to(origin.BASE).as_posix()
            with self.assertRaisesRegex(ValueError, "changed since make"):
                origin.original(ledger, folder, tag, pin, make, "a"*40)
            verify.assert_called_once_with(folder, pin, name)

    def test_package_identity_includes_both_manifests_and_descriptors(self):
        scene = "rainfall-gorge"
        original = dict(scene=scene, version="rvx-v", host="a"*64, manifestSha256="b"*64,
                        archiveSha256="c"*64, prepareSha256="d"*64, descriptor=dict(meshIndex=3),
                        package=str(origin.LAB / "rvx-v" / scene))
        relocated = dict(original, package=str(origin.BASE.parent / "rvx-v" / scene))
        origin.verify_pair_products(original, relocated)
        for changes in (dict(manifestSha256="0"*64), dict(archiveSha256="1"*64), dict(host="9"*64),
                        dict(descriptor=dict(meshIndex=4)), dict(package=original["package"]),
                        dict(package=str(origin.BASE.parent / "copy-v" / scene))):
            with self.assertRaises(ValueError):
                origin.verify_pair_products(original, dict(relocated, **changes))

    def test_registered_migration_review_is_replayed_in_full(self):
        body = dict(processCount=24, packages={"room": "first"}, launches=[{"key": "first"}])
        saved = dict(**body, schema="RVX.ScenePackageReview.v1", passed=True, errors=[], batch="ship09r1",
                     evidenceComplete=True, visualApproval=False, performanceQualification=False,
                     shippingQualification=False)
        with patch.object(origin.migration, "registered") as registered, \
             patch.object(origin.migration.joint, "load_evidence", return_value=saved), \
             patch.object(origin.migration, "review_all", return_value=body) as replay, \
             patch.object(origin, "pinned", return_value="a"*64):
            self.assertEqual(origin.review_migrated({}, "ship09r1")["key"], "ship09r1-review")
            registered.assert_called_once()
            replay.assert_called_once_with({}, "ship09r1")
            replay.return_value = dict(body, launches=[{"key": "wrong"}])
            with self.assertRaises(ValueError):
                origin.review_migrated({}, "ship09r1")

    def test_preserve_independent_pixel_and_work_failures_after_all_observations(self):
        records = pairs()
        complete = dict(schema=origin.REVIEW, errors=[], **origin.summarize(records))
        origin.finish(complete)
        self.assertTrue(complete["passed"])
        self.assertEqual((complete["processCount"], complete["relocatedFirst"]), (48, 24))
        left = np.array([[0, 2, 30], [122, 15, 202]], dtype=np.uint8)
        right = left.copy()
        right[1, 2] -= 1
        first = records[0]
        moved = first["relocated"]
        moved["files"]["frame.ppm"] = origin.digest(right.tobytes())
        first.update(origin.pair_result(first["origin"], moved, left, right))
        self.assertEqual(first["pixels"]["differentPixels"], 1)
        self.assertTrue(first["identicalWork"])
        self.assertFalse(first["exactPixels"])
        last = records[-1]
        last["relocated"]["work"]["gi"]["diffuseGIRays"] += 1
        last.update(origin.pair_result(last["origin"], last["relocated"], left, left))
        self.assertEqual(last["workDifferences"], ["gi.diffuseGIRays"])
        self.assertTrue(last["exactPixels"])
        failed = dict(schema=origin.REVIEW, errors=[], **origin.summarize(records))
        origin.finish(failed)
        self.assertTrue(failed["evidenceComplete"])
        self.assertFalse(failed["passed"])
        self.assertEqual((len(failed["errors"]), len(failed["pairs"])), (2, 24))
        self.assertEqual(failed["pixelMismatchCases"], [first["origin"]["key"]])
        self.assertEqual(failed["workMismatchCases"], [last["origin"]["key"]])

    def test_pid_is_required_and_reuse_only_allowed_with_a_distinct_start(self):
        data = pairs()
        first, second = data[0]["origin"], data[1]["origin"]
        second["processId"] = first["processId"]
        self.assertEqual(origin.summarize(data)["processCount"], 48)
        for invalid in (False, 0, -1, "17"):
            second["processId"] = invalid
            with self.assertRaises(ValueError):
                origin.summarize(data)

    def test_incomplete_repeated_or_concurrent_processes_rejected(self):
        records = pairs()
        for values in (records[1:], records[:-1] + [records[0]]):
            with self.assertRaises(ValueError):
                origin.summarize(values)
        for field in ("workingDirectory", "result", "key", "start"):
            changed = copy.deepcopy(records)
            changed[1]["origin"][field] = changed[0]["origin"][field]
            with self.assertRaises(ValueError):
                origin.summarize(changed)

    def test_both_orders_are_allowed_but_the_camera_and_pixels_must_be_bound(self):
        data = np.array([[0, 2, 30], [122, 15, 202]], dtype=np.uint8)
        first = summary(1, origin.LAB, data)
        second = summary(2, origin.BASE.parent, data)
        self.assertEqual(origin.pair_result(first, second, data, data)["order"], "origin-first")
        for replacement in (dict(camera={}), dict(executable=first["executable"]), dict(files={"frame.ppm":"f"*64}),
                            dict(executableSha256="wrong"), dict(start=first["start"])):
            with self.assertRaises(ValueError):
                origin.pair_result(first, dict(second, **replacement), data, data)
        for mode in ("realtime", "cinematic", "uhd"):
            with self.assertRaises(ValueError):
                origin.pixels(b"P6\n1 1\n255\nabc", mode)

    def test_geometry_work_preserves_leaf_visibility_pages_and_gbuffer(self):
        fields = dict(mesh=4, validIndexBytes=168, visibility=dict(passed=True), active=3, commands=7,
                      triangles=14, leaves=3, source="mesh", surfaces=dict(depth="d"), material=4,
                      visibilityDigest="a"*64, commandDigest="b"*64, indexDigest="c"*64,
                      publication=dict(meshIndex=4, firstPage=1, pageCount=2, submitted=2, published=2, evicted=2,
                                       inFlight=0, residentPages=0, waitTicks=5, meshSlot=41))
        frame = dict(assetId="gorge", actualPath="direct+virtual-geometry", directDraws=423, deferredPackets=424,
                     transparentDraws=0, materialCount=211, exposure=12, passes={"4":["GBufferPass"]},
                     assets=dict(gorge=dict(path="original", artifact="artifact", manifest="manifest", closure="closure")),
                     work=dict(diffuseGIRays=523, litReflectionRays=0), geometry=fields)
        baseline = origin.execution_fields(frame)
        other = copy.deepcopy(frame)
        other["assets"]["gorge"]["path"] = "moved"
        other["exposure"] = 37
        other["geometry"]["material"] = 33
        other["geometry"]["publication"].update(waitTicks=9, meshSlot=37)
        self.assertEqual(baseline, origin.execution_fields(other))
        for name in ("visibilityDigest", "commandDigest", "indexDigest"):
            changed = copy.deepcopy(other)
            changed["geometry"][name] = "d"*64
            self.assertEqual(origin.differences(baseline, origin.execution_fields(changed)), ["geometry."+name])
        other["geometry"]["publication"]["published"] = 1
        other["geometry"]["surfaces"]["depth"] = "different"
        other["geometry"]["triangles"] -= 1
        self.assertEqual(origin.differences(baseline, origin.execution_fields(other)),
                         ["geometry.pages.published", "geometry.surfaces.depth", "geometry.triangles"])

    def test_equal_pixels_do_not_hide_different_recorded_opaque_order(self):
        image = np.array([[0, 2, 30], [122, 15, 202]], dtype=np.uint8)
        left = summary(1, origin.LAB, image)
        right = summary(2, origin.BASE.parent, image)
        order = origin.migration.OPAQUE_SOURCE_ORDER
        packets = origin.migration.COOKED_ORDER_PACKETS
        old_frame = dict(assetId="room", actualPath="direct", directDraws=62, deferredPackets=62,
                         transparentDraws=0, materialCount=40, passes={}, assets={}, work={}, geometry=None)
        frame = dict(old_frame, **{order:16000000000000000001, packets:28})
        left["work"] = right["work"] = origin.execution_fields(frame)
        self.assertNotIn(order,origin.execution_fields(old_frame))
        self.assertTrue(origin.pair_result(left,right,image,image)["identicalWork"])
        for key in (order,packets):
            right["work"] = origin.execution_fields(dict(frame, **{key:frame[key]+1}))
            observed = origin.pair_result(left,right,image,image)
            self.assertTrue(observed["exactPixels"])
            self.assertFalse(observed["identicalWork"])
            self.assertEqual(observed["workDifferences"],[key])


if __name__ == "__main__":
    unittest.main()
