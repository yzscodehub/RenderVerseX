"""CPU-only controls for paired upload/pool accounting and displayed output."""

import copy
from pathlib import Path
import sys
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent))
import budget_parity as audit


def diagnostics(ray=False, shadow=False):
    zero = dict.fromkeys(audit.METRICS, 0)
    used = dict(zero, resident=1000)
    groups = {k: zero.copy() for k in audit.CLASSES}
    groups["geometry"]["resident"] = 300
    groups["lighting"]["resident"] = 100 if ray else 0
    groups["shadow"]["resident"] = 200 if shadow else 0
    groups["texture"]["resident"] = 700 - 100*ray - 200*shadow
    frame = dict(schemaVersion=1, enabled=True, limits=dict.fromkeys(audit.LIMITS, 4096 << 20),
                 epoch=1, used=used, peak=dict(used, staging=350, queued=75, retiring=40), peakDevice=1040,
                 activeLeases=6, byClass=groups, estimatedDeviceUploads=1, queriedDeviceUploads=4,
                 deniedUploads=0, deferredUploads=2, poolRequirementBytes=400, poolEstimatedBytes=40,
                 poolRejections=0, poolReserveSkips=8)
    stop = copy.deepcopy(frame)
    stop.update(activeLeases=0, used=zero.copy(), byClass={k: zero.copy() for k in audit.CLASSES},
                poolRequirementBytes=0, poolEstimatedBytes=0)
    return dict(workBudget=frame, shutdownWorkBudget=stop)


def launch(mib=None):
    args = ["--sample", "roadside-station", "--backend", "dx12", "--cooked-shader-root", "shaders",
            "--pipeline", "deferred", "--render-path", "direct", "--quality", "high", "--view", "hero",
            "--smoke", "--frames", "120", "--capture-tick", "120", "--fixed-delta", "0.0166666666666667",
            "--wait-ready", "--ready-timeout-ms", 120000, "--ready-max-frames", "2400", "--width", "2560",
            "--height", "1440", "--screenshot", "frame.ppm", "--report", "sample.json", "--diagnostics",
            "--validation", "--showcase-profile", "realtime", "--borderless-window"]
    if mib is not None:
        args += ["--render-budget-mib", str(mib)]
    return dict(arguments=args, readyTimeoutMs=120000)


def check_launch(value, budget):
    audit.matrix.check_args(value, "roadside-station", "dx12", "realtime", Path("shaders"), Path("sample.json"),
                            dict(view="hero", showcaseTour=False), Path("frame.ppm"), budget_mib=budget)
    return audit.normalize_launch(value, budget)


FIRST = b"[11:00:00] [CORE] [debug] GPUScene: allocated set=0 version=1 tooSmall=0 unusable=0 awaitingCompletion=0 recycled=false\n"
WAITING = b"[11:00:02] [CORE] [debug] GPUScene: allocated set=1 version=5 tooSmall=0 unusable=0 awaitingCompletion=1 recycled=false\n"


def table_sample():
    sample = dict(workBudget=dict(byClass=dict(geometry=dict(resident=1024, staging=256))),
                gpuSceneAvailable=True, gpuScenePublicationAttempted=True, gpuScenePublicationPublished=True,
                gpuScenePublicationComplete=True, gpuScenePublicationFailed=False,
                gpuSceneFrameUploadBytes=16, gpuSceneFrameUploadRangeCount=1, gpuSceneCumulativeUploadBytes=256,
                gpuSceneCurrentBufferSetCount=1, gpuSceneAllocationBytes=128, gpuSceneResidentVersion=5,
                gpuSceneCommittedVersion=5, gpuSceneBudget=dict(residentBytes=200, stagingBytes=32,
                estimatedResidentBytes=40, estimatedStagingBytes=12, rejections=0))
    for group in ("", "Primitives", "Bounds", "Transforms", "Materials", "Geometries", "Draws"):
        copied = group in ("", "Primitives")
        sample[f"gpuScene{group}UploadWork"] = dict(gpuCopyBytes=16 if copied else 0, gpuCopyRangeCount=int(copied))
    return sample


class BudgetEvidence(unittest.TestCase):
    def test_table_publication_and_all_six_copy_counts_must_match(self):
        for field in ("gpuSceneAvailable", "gpuScenePublicationAttempted", "gpuScenePublicationPublished",
                      "gpuScenePublicationFailed", "gpuScenePublicationComplete"):
            state = table_sample()
            state[field] = not state[field]
            with self.assertRaises(ValueError):
                audit.gpu_scene(state, FIRST, True, True)
        for group in ("", "Primitives", "Bounds", "Transforms", "Materials", "Geometries", "Draws"):
            state = table_sample()
            state[f"gpuScene{group}UploadWork"]["gpuCopyRangeCount"] += 1
            with self.assertRaises(ValueError):
                audit.gpu_scene(state, FIRST, True, True)

    def test_gpu_scene_charge_is_a_subset_of_geometry(self):
        sample = table_sample()
        result = audit.gpu_scene(sample, FIRST, True, True)
        self.assertEqual(result["gpuSceneBudget"]["estimatedResidentBytes"], 40)
        self.assertEqual(result["logSha256"], audit.digest(FIRST))
        for field, value in (("estimatedResidentBytes", 201), ("estimatedStagingBytes", 33),
                             ("stagingBytes", 257), ("residentBytes", 1025), ("residentBytes", 127),
                             ("rejections", 1), ("estimatedResidentBytes", False)):
            changed = table_sample()
            changed["gpuSceneBudget"][field] = value
            with self.subTest(field=field, value=value), self.assertRaises(ValueError):
                audit.gpu_scene(changed, FIRST, True, True)

    def test_gpu_scene_budget_is_exclusive_to_explicit_table_mode(self):
        for budgeted, tables in ((False, False), (False, True), (True, False)):
            sample = table_sample()
            with self.assertRaises(ValueError):
                audit.gpu_scene(sample, FIRST, budgeted, tables)
            del sample["gpuSceneBudget"]
            audit.gpu_scene(sample, FIRST, budgeted, tables)
        with self.assertRaises(KeyError):
            audit.gpu_scene(sample, FIRST, True, True)

    def test_log_distinguishes_capacity_recycling_from_completion_waits(self):
        recycled = WAITING.replace(b"set=1", b"set=0").replace(b"tooSmall=0", b"tooSmall=1")
        recycled = recycled.replace(b"awaitingCompletion=1 recycled=false", b"awaitingCompletion=0 recycled=true")
        events = audit.allocation_events((FIRST + WAITING).decode(), 2, 5)
        self.assertEqual(events[1]["awaitingCompletion"], 1)
        events = audit.allocation_events((FIRST + recycled).decode(), 1, 5)
        self.assertTrue(events[1]["recycled"])
        self.assertEqual(events[1]["tooSmall"], 1)
        for log, count in ((FIRST, 2), (WAITING, 2), (FIRST + FIRST, 1), (FIRST + WAITING, 1),
                           (FIRST + WAITING.replace(b"version=5", b"version=6"), 2),
                           (FIRST + WAITING.replace(b"tooSmall=0", b"tooSmall=1"), 2),
                           (FIRST + WAITING.replace(b"false", b"true"), 2),
                           (FIRST + WAITING.replace(b"unusable=0", b"unusable=bad"), 2)):
            with self.subTest(log=log, count=count), self.assertRaises(ValueError):
                audit.allocation_events(log.decode(), count, 5)

    def test_gpu_scene_rejects_bad_totals_or_version(self):
        for key, value in (("gpuSceneFrameUploadBytes", 257), ("gpuSceneCumulativeUploadBytes", False),
                           ("gpuSceneCurrentBufferSetCount", 0), ("gpuSceneResidentVersion", 4),
                           ("gpuSceneCommittedVersion", 0), ("gpuSceneAllocationBytes", 0)):
            with self.subTest(key=key), self.assertRaises(ValueError):
                audit.gpu_scene(dict(table_sample(), **{key: value}), FIRST, True, True)

    def test_exact_stock_and_charged_launch(self):
        self.assertEqual(check_launch(launch(), None), check_launch(launch(4096), 4096))
        repeated = launch(4096)
        repeated["arguments"].extend(["--render-budget-mib", "4096"])
        for value, mib in ((launch(4096), None), (launch(), 4096), (launch(4095), 4096), (repeated, 4096)):
            with self.subTest(mib=mib), self.assertRaises(ValueError):
                check_launch(value, mib)

    def test_registered_command_cannot_change_budget_or_backend(self):
        run = "charged03-capture-realtime-dx12"
        command = audit.capture_command(run, "dx12", "realtime", 4096)
        artifact = f"build/win_x64_release/RealScene/Captures/{run}/study.json"
        task = dict(id=run, required=True, expectedArtifact=artifact, command=command)
        record = dict(verificationId=run, result="passed", exitCode=0, command=command, artifact=artifact,
                      artifactSha256="a"*64)
        ledger = dict(features=[dict(id="gfx-24", verification=[task], evidence=[record])])
        path = audit.ROOT / artifact
        self.assertEqual(audit.registered(path, ledger, run, command), "a"*64)
        for forged in (command.replace("4096", "2048"), command.replace("-Backend dx12", "-Backend vulkan")):
            task["command"] = record["command"] = forged
            with self.assertRaises(ValueError):
                audit.registered(path, ledger, run, command)

    def test_unmetered_has_no_report_or_study_fields(self):
        study = dict(roomGI=False, roomGISeed=None, roomExposureEV100=None)
        audit.validate_study(study, None)
        self.assertIsNone(audit.verify_accounting({}, None, False, False))
        for name in ("workBudget", "shutdownWorkBudget"):
            with self.assertRaises(ValueError):
                audit.verify_accounting({name: None}, None, False, False)
        with self.assertRaises(ValueError):
            audit.validate_study(dict(study, renderBudgetMiB=None), None)
        with self.assertRaises(ValueError):
            audit.validate_study(dict(study, renderBudgetMiB=4095), 4096)

    def test_queried_and_estimated_charges_remain_separate(self):
        for ray, shadow in [(True, False), (False, True), (False, False)]:
            result = audit.verify_accounting(diagnostics(ray, shadow), 4096, ray, shadow)
            self.assertTrue(result["usesEstimates"])
            self.assertTrue(result["deviceReleased"])
            self.assertEqual(result["poolBytes"], 440)
            self.assertEqual(result["frame"]["poolRequirementBytes"], 400)
            self.assertEqual(result["frame"]["deferredUploads"], 2)
            self.assertEqual(result["frame"]["peakDevice"], 1040)
            self.assertEqual(result["deviceBytes"], 1000)

    def test_table_estimate_does_not_disappear_without_upload_or_pool_estimates(self):
        sample = diagnostics()
        for phase in ("workBudget", "shutdownWorkBudget"):
            sample[phase].update(estimatedDeviceUploads=0)
        sample["workBudget"].update(poolEstimatedBytes=0)
        self.assertFalse(audit.verify_accounting(sample, 4096, False, False)["usesEstimates"])
        for kind in ("estimatedResidentBytes", "estimatedStagingBytes"):
            budget = dict.fromkeys(audit.TABLE_CHARGES, 0)
            budget.update(residentBytes=200, stagingBytes=32)
            budget[kind] = 12
            sample["gpuSceneBudget"] = budget
            self.assertTrue(audit.verify_accounting(sample, 4096, False, False)["usesEstimates"])

    def test_missing_uploads_pool_work_or_actual_gi_shadow(self):
        for field, value in (("activeLeases", 0), ("poolRequirementBytes", 800),
                             ("poolEstimatedBytes", True), ("deniedUploads", 1), ("poolRejections", 1)):
            data = diagnostics()
            data["workBudget"][field] = value
            with self.subTest(field=field), self.assertRaises(ValueError):
                audit.verify_accounting(data, 4096, False, False)
        for keys in (("queriedDeviceUploads", "estimatedDeviceUploads"), ("poolRequirementBytes", "poolEstimatedBytes")):
            data = diagnostics()
            data["workBudget"].update(dict.fromkeys(keys, 0))
            with self.assertRaises(ValueError):
                audit.verify_accounting(data, 4096, False, False)
        for actual, expected in [((False, False), (False, True)), ((False, False), (True, False)),
                                 ((True, False), (False, True)), ((False, True), (False, False))]:
            with self.assertRaises(ValueError):
                audit.verify_accounting(diagnostics(*actual), 4096, *expected)

    def test_bad_limits_peaks_classes_and_lease_counts(self):
        for key, value in (("peakDevice", 999), ("peakDevice", 1391), ("peakDevice", 4097 << 20),
                           ("epoch", 0), ("activeLeases", False), ("schemaVersion", True)):
            data = diagnostics()
            data["workBudget"][key] = value
            with self.subTest(key=key), self.assertRaises(ValueError):
                audit.verify_accounting(data, 4096, False, False)
        for area, key, value in (("limits", "queued", 4096), ("peak", "resident", 800),
                                 ("peak", "io", (4096 << 20)+1), ("used", "queued", -1), ("peak", "staging", 0)):
            data = diagnostics()
            data["workBudget"][area][key] = value
            with self.assertRaises(ValueError):
                audit.verify_accounting(data, 4096, False, False)
        data = diagnostics()
        data["workBudget"]["byClass"]["texture"]["resident"] -= 1
        with self.assertRaisesRegex(ValueError, "class sum"):
            audit.verify_accounting(data, 4096, False, False)

    def test_shutdown_cannot_reset_epoch_lose_evidence_or_retain_gpu_bytes(self):
        for key in audit.GPU:
            data = diagnostics()
            stop = data["shutdownWorkBudget"]
            stop["used"][key] = stop["byClass"]["texture"][key] = 1
            stop["activeLeases"] = 1
            with self.assertRaisesRegex(ValueError, "retained"):
                audit.verify_accounting(data, 4096, False, False)
        for key, value in (("epoch", 2), ("queriedDeviceUploads", 0), ("peakDevice", 1000), ("poolRejections", 1)):
            data = diagnostics()
            data["shutdownWorkBudget"][key] = value
            with self.assertRaises(ValueError):
                audit.verify_accounting(data, 4096, False, False)

    def test_shadow_pass_requires_correct_owner_and_real_draws(self):
        receipt = dict(lighting=dict(csmRequested=True, csmExecutionReady=True))
        d = dict(directionalShadowSamplingEnabled=True, localShadowAtlasReady=False,
                 directionalShadowDrawCount=12, localShadowCasterDrawCount=0)
        with patch.object(audit.history, "owners", return_value={4: ["ShadowPass"], 5: []}) as owners:
            audit.check_passes(receipt, d, "rainfall-gorge", False)
            with self.assertRaises(ValueError):
                audit.check_passes(receipt, dict(d, directionalShadowDrawCount=0), "rainfall-gorge", False)
            owners.return_value = {4: ["ShadowPass"], 5: ["ShadowPass"]}
            with self.assertRaises(ValueError):
                audit.check_passes(receipt, d, "rainfall-gorge", False)

    @patch.object(audit, "checked_bytes", return_value=audit.HEADER + bytes(6))
    def test_hash_or_work_changes_distinct_from_pixel_parity(self, _):
        old = dict(frame=dict(scene="roadside-station", profile="realtime", backend="dx12", image="a.ppm",
                              imageSha256="a"*64, executedPasses=["Pass"]), history={"taa": True}, passes={11: []},
                   sceneRevision=1, arguments=[], camera=dict(seed=42), assets={}, profileHash=1, accounting=None,
                   draws=dict(opaqueExecutedDrawCount=56, transparentOrderHash=5))
        old["frame"]["execution"] = dict(enabledFeatures=[], unsupportedFeatures=[], fallbackReasons=[],
                                         fallbackDiagnostics={}, executedTier="Direct", aoConsumed=True,
                                         taaExecuted=True, roomDiffuseGICompleted=False, textureIBL=True)
        old["gpuScene"] = audit.gpu_scene(table_sample(), FIRST, True, True)
        del old["gpuScene"]["gpuSceneBudget"]
        new = copy.deepcopy(old)
        new["accounting"] = diagnostics()
        new["gpuScene"] = audit.gpu_scene(table_sample(), FIRST, True, True)
        self.assertTrue(audit.compare(old, new)["strictIncludingCumulative"])
        swapped = table_sample()
        p, b = "gpuScenePrimitivesUploadWork", "gpuSceneBoundsUploadWork"
        swapped[p], swapped[b] = swapped[b], swapped[p]
        other = dict(new, gpuScene=audit.gpu_scene(swapped, FIRST, True, True))
        changed = audit.compare(old, other)
        self.assertEqual(set(changed["gpuSceneChanges"]), {"tableCopies"})
        self.assertFalse(changed["sameFinalFrameWork"])
        self.assertFalse(changed["strictEquivalent"] or changed["strictIncludingCumulative"])
        new["gpuScene"]["gpuSceneCumulativeUploadBytes"] += 1
        totals = audit.compare(old, new)
        self.assertTrue(totals["strictEquivalent"] and totals["sameFinalFrameWork"])
        more = copy.deepcopy(new)
        more["gpuScene"]["gpuSceneFrameUploadRangeCount"] += 1
        self.assertFalse(audit.compare(old, more)["strictEquivalent"])
        self.assertFalse(totals["strictIncludingCumulative"] or totals["sameCumulativeWork"])
        new["gpuScene"]["gpuSceneCurrentBufferSetCount"] = 2
        new["gpuScene"]["allocations"] = audit.allocation_events((FIRST + WAITING).decode(), 2, 5)
        result = audit.compare(old, new)
        self.assertFalse(result["sameAllocationEvents"] or result["sameBufferState"])
        self.assertTrue(result["sameFinalFrameWork"])
        new["draws"]["transparentOrderHash"] = 6
        result = audit.compare(old, new)
        self.assertTrue(result["sameImage"] and result["sameExecutionWork"])
        self.assertFalse(result["strictEquivalent"] or result["sameTransparentOrder"])
        new["draws"]["opaqueExecutedDrawCount"] += 1
        self.assertFalse(audit.compare(old, new)["sameExecutionWork"])
        new["frame"]["execution"]["textureIBL"] = False
        self.assertFalse(audit.compare(old, new)["sameFeatures"])
        new["camera"]["seed"] = 43
        with self.assertRaises(ValueError):
            audit.compare(old, new)


if __name__ == "__main__":
    unittest.main()
