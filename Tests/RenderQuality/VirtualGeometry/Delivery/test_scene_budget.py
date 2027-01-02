"""CPU-only synthetic evidence for the mixed and conventional Realtime routes."""
from copy import deepcopy
from pathlib import Path
import struct
from types import SimpleNamespace
import unittest
from unittest.mock import patch

import scene_budget as audit
import test_budget_parity as accounting
import test_cinematic_cost as base
import test_cinematic_uhd as captures
import test_scene_transport as transport


VG = dict(selection=dict(descriptor="gorge/descriptor.json", descriptorSha256="a"*64, pages="gorge/geometry.rvpages",
                         pagesSha256="b"*64, meshIndex=214, renderBudgetMiB=4096), commands=25,
          firstPage=290, pageCount=2, sourceTriangles=6400, meshAssetId=8982250022610626499,
          description=dict(scene="rainfall-gorge", meshIndex=214, modelDigest="d"*64, meshDigest="e"*64,
                           directoryDigest="f"*64, maxResidentPages=12, maxInFlight=4))
NAME = "rainfall-gorge"


def setup(api="dx12", tag="gorge", motion=False):
    s = base.summary()
    vg = VG if tag == "gorge" else None
    name = audit.NAMES[tag]
    label = "joint09-"+("motion" if motion else "static")+"-"+tag+"-"+api
    camera = audit.matrix.camera_for(name, motion)
    hard = api == "dx12"
    s.update(runId=label, backends=[api], cameras={name: camera}, motion=motion, catalogs={name: {}},
             shaderHashes={api: []}, shaderInventoryHashes={api: "d"*64}, shaderFixtureSha256={api: "f"*64},
             sceneGI="diffuse", sceneGISamples=1, showcaseProfile="realtime", evaluatesRealtimeBudget=True,
             minimumFps=60, frameBudgetMs=16.67, sceneGIBudgetPolicy="dx12-hard-vulkan-reference-v1",
             referenceMisses=[], passed=not hard)
    if vg:
        s["virtualGeometryInput"] = vg["selection"].copy()
    for run in s["runs"]:
        run.update(scene=name, backend=api, camera=camera, artifacts=f"{name}-pair-{run['pair']}-{api}",
                   device=base.DEVICE if hard else audit.matrix.GPU+"|driverName=NVIDIA; rawDriverVersion=0x9b4bc000",
                   budgetRole="hard" if hard else "reference", budgetMissReasons=["meanFps", "presentP95"],
                   meetsBudget=False, timings=base.timing()[1]["timings"])
        if vg:
            run.update(actualRenderPath=audit.MIXED, finalVirtualGeometryBatches=1,
                       finalVirtualGeometryCommands=25, finalOpaqueDraws=None)
        if hard:
            s["errors"].append(run["artifacts"]+" missed the real-time FPS or P95 presentation budget.")
        else:
            s["referenceMisses"].append(run["artifacts"])
    return s, label, motion, name, api, vg


def timing(mixed=True, motion=False):
    s, _, _, _, _, vg = setup(tag="gorge" if mixed else "room", motion=motion)
    run = s["runs"][0]
    _, _, _, rows = base.timing()
    if mixed:
        for row in rows:
            row["submission"].update(virtualGeometryCommands=25, virtualGeometryBatches=1, directOpaqueDraws=423)
            row["work"].update(opaqueDraws=None, visibleObjects=424)
        run["timings"]["work"].update(opaqueDraws=None, visibleObjects=base.constant(424))
    return s, run, "test", rows, vg


def render_budget():
    d = accounting.diagnostics(True, True)
    d.update(gpuSceneBudget=dict(residentBytes=210, stagingBytes=0, estimatedResidentBytes=110,
                                estimatedStagingBytes=0, rejections=0), gpuSceneAllocationBytes=200)
    # These resources overlap the transient pool. No double charge.
    d["workBudget"]["poolRequirementBytes"] = 710
    return d


def page_receipt(**overrides):
    row = dict(assetId=VG["meshAssetId"], sourceRevision=220, meshSlot=261, meshGeneration=1,
               committedContentRevision=361, streamGeneration=1, epoch=1, meshIndex=214, firstPage=290,
               pageCount=2, waitTicks=2, enqueueRetries=0, submitted=2, published=2, evicted=2,
               inFlight=0, residentPages=0)
    row.update(overrides)
    return row


class SceneBudgetTests(unittest.TestCase):
    def test_revised_commands_use_only_the_matching_study_and_descriptor(self):
        for prefix in ("joint09b","joint09c"):
            for mode, api, tag in audit.CASES:
                command = audit.command(prefix, mode, tag, api)
                self.assertIn(f"-RunId {prefix}-{mode}-{tag}-{api} ", command)
                self.assertNotIn("joint09-geometry", command)
                if tag in audit.SELECTED:
                    self.assertTrue(command.endswith(f"{prefix}-geometry/{tag}/descriptor.json"))
                else:
                    self.assertNotIn("-VirtualGeometryDescriptor", command)
        with self.assertRaises(ValueError):
            audit.command("joint09d", "static", "gorge", "vulkan")

    def test_all_16_registered_commands(self):
        for mode, api, tag in audit.CASES:
            line = audit.command("joint09", mode, tag, api)
            self.assertIn(f"-RunId joint09-{mode}-{tag}-{api} ", line)
            self.assertEqual(" -Motion " in line, mode == "motion")
            self.assertEqual(" -VirtualGeometryDescriptor " in line, tag in ("gorge", "bistro"))
        self.assertEqual(len(audit.CASES), 16)
        with self.assertRaises(ValueError):
            audit.command("joint09", "hero", "gorge", "dx12")

    def test_original_and_mixed_routes_cannot_be_interchanged(self):
        for tag in ("gorge", "room"):
            audit.check_summary(*setup(tag=tag))
        for key, value in (("finalOpaqueDraws", 424), ("finalVirtualGeometryCommands", 24),
                           ("actualRenderPath", "direct"), ("budgetRole", "reference"), ("pair", True)):
            args = setup()
            args[0]["runs"][0][key] = value
            with self.subTest(field=key), self.assertRaises(ValueError):
                audit.check_summary(*args)
        for key, value in (("extent", [3840, 2160]), ("sceneGISamples", 2), ("sceneGISamplingFlags", 0),
                           ("backends", ["vulkan"]), ("virtualGeometryInput", {})):
            args = setup()
            args[0][key] = value
            with self.subTest(field=key), self.assertRaises(ValueError):
                audit.check_summary(*args)
        args = setup(tag="room")
        args[0]["virtualGeometryInput"] = VG["selection"]
        with self.assertRaises(ValueError):
            audit.check_summary(*args)

    def test_300_fixed_command_counts_and_null_actual_draw_count(self):
        for mixed in (False, True):
            args = timing(mixed)
            result = audit.measure(*args)
            self.assertEqual(result["memoryQueryCount"], 10)
            self.assertEqual(result["virtualGeometryCommandsPerFrame"], 25 if mixed else 0)
            self.assertEqual(result["executedOpaqueDraws"] is None, mixed)
            self.assertFalse(result["recomputedMeetsRealtimeBudget"])
        args = timing()
        middle = args[3][174]
        for target, key, bad in (("submission", "virtualGeometryBatches", True),
                ("submission", "virtualGeometryCommands", 0), ("submission", "directOpaqueDraws", 422),
                ("submission", "indirectSourcePackets", 1), ("work", "opaqueDraws", 424),
                ("work", "visibleObjects", 423), ("gpu", "elapsedTimestampTicks", 1)):
            with patch.dict(middle[target], {key: bad}), self.subTest(field=key), self.assertRaises(ValueError):
                audit.measure(*args)
        direct = timing(False)
        with patch.dict(direct[3][80]["submission"], virtualGeometryBatches=0), self.assertRaises(ValueError):
            audit.measure(*direct)
        with patch.dict(args[1]["timings"]["work"], opaqueDraws=base.constant(424)), self.assertRaises(ValueError):
            audit.measure(*args)

    def test_dynamic_work_and_ordered_commands(self):
        row = timing()[3][42]
        row["work"]["visibleObjects"] = 311
        row["submission"]["directOpaqueDraws"] = 310
        audit.submission(row, NAME, VG)
        with patch.dict(row["submission"], virtualGeometryCommands=True), self.assertRaises(ValueError):
            audit.submission(row, NAME, VG)
        with patch.dict(row, virtualGeometry={"visibleTriangles": 1}), self.assertRaises(ValueError):
            audit.submission(row, NAME, VG)
        passes = {4: [*audit.STEP, "GBufferPass"], 5: []}
        audit.graph(passes, VG)
        for bad in ({4: ["GBufferPass", *audit.STEP]}, {4: [*audit.STEP, "GBufferPass", "VirtualGeometryCaptureReadback"]},
                    {4: ["GBufferPass"], 5: list(audit.STEP)}):
            with self.assertRaises(ValueError):
                audit.graph(bad, VG)
        with self.assertRaises(ValueError):
            audit.graph(passes, None)

    def test_exit_code_and_deadlines_are_independent_of_completeness(self):
        for api in audit.scene.APIS:
            s = setup(api)[0]
            hard = api == "dx12"
            outcomes = [dict(recomputedMeetsRealtimeBudget=False)]*4
            evidence = dict(result="failed" if hard else "passed", exitCode=int(hard))
            self.assertEqual(len(audit.verdict(s, evidence, outcomes)), 4 if hard else 0)
            with self.assertRaises(ValueError):
                audit.verdict(s, dict(evidence, exitCode=int(not hard)), outcomes)
            with patch.dict(s["runs"][2], budgetMissReasons=["meanFps"]), self.assertRaises(ValueError):
                audit.verdict(s, evidence, outcomes)
            with patch.dict(s, passed=hard), self.assertRaises(ValueError):
                audit.verdict(s, evidence, outcomes)
            with patch.dict(s["runs"][1], meetsBudget=True), self.assertRaises(ValueError):
                audit.verdict(s, evidence, outcomes)

    def test_gpu_budget_overlaps_geometry_and_releases_all_charges(self):
        d = render_budget()
        self.assertEqual(audit.accounting(d, VG)["poolBytes"], 750)
        self.assertIsNone(audit.accounting({}, None))
        for row, key, value in ((d["workBudget"], "deniedUploads", 1),
                (d["shutdownWorkBudget"], "epoch", 2), (d["shutdownWorkBudget"], "activeLeases", 1),
                (d["gpuSceneBudget"], "residentBytes", 400), (d["gpuSceneBudget"], "estimatedResidentBytes", 211),
                (d["gpuSceneBudget"], "rejections", 1), (d["shutdownWorkBudget"]["peak"], "staging", 1)):
            with patch.dict(row, {key: value}), self.subTest(key=key), self.assertRaises(ValueError):
                audit.accounting(d, VG)
        with self.assertRaises(ValueError):
            audit.accounting(d, None)

    def test_geometry_selection_and_absolute_launch_arguments(self):
        s, _, _, name, api, vg = setup(motion=True)
        args = audit.expected_arguments(name, api, s["cameras"][name], Path("capture"), Path("shaders"), vg)
        self.assertEqual(args[-5:], ["--borderless-window", "--virtual-geometry", vg["selection"]["descriptor"],
                                     "--render-budget-mib", "4096"])
        self.assertIn("walkthrough", args)
        self.assertNotIn("--showcase-tour", args)
        for key in vg["selection"]:
            bad = dict(s, virtualGeometryInput=dict(vg["selection"], **{key: False}))
            with self.assertRaises(ValueError):
                audit.selection(bad, vg)
        direct = audit.expected_arguments(base.NAME, api, audit.matrix.camera_for(base.NAME, True),
                                          Path("capture"), Path("shaders"), None)
        self.assertIn("--showcase-tour", direct)
        self.assertNotIn("--virtual-geometry", direct)

    def test_mixed_endpoint_counts_only_the_observed_last_frame(self):
        for motion in (False, True):
            d, item, name, mode, samples, seq, lights = transport.counters_for(NAME)
            d["sceneGI"]["tablesReused"] = item["sceneGI"]["tablesReused"] = not motion
            d["diffuseGIHistorySampled"] = not motion
            proof = dict(mode=mode, samples=samples, sceneGI=item["sceneGI"], frameSequence=seq,
                         diffuseGIFeatureId=13, rays=d["diffuseGIRays"], hits=d["diffuseGIHits"],
                         reflectedRays=0, historySampled=not motion, historyCommitted=True,
                         exposureStateContentHash=44, lighting=lights, presentedSSRTrace=None)
            data = d, dict(scene=name, sceneGI=proof), dict(lighting=lights), seq, motion, 1, 44
            self.assertEqual(audit.mixed_gi(*data)["historySampled"], not motion)
            for key, value in (("samples", 2), ("rays", 200), ("exposureStateContentHash", 43),
                               ("historySampled", motion), ("frameSequence", seq+1)):
                with patch.dict(proof, {key: value}), self.assertRaises(ValueError):
                    audit.mixed_gi(*data)

    def test_recomputed_totals_are_strict_only_on_dx12(self):
        rows, intervals = base.all_records()
        for r in rows:
            r["motion"] = r.pop("size") == "uhd"
            r["budgetRole"] = "hard" if r["backend"] == "dx12" else "reference"
            r["meetsBudget"] = r["backend"] == "dx12"
            r["timings"].update(p95Ms=40., p99Ms=50.)
        result = audit.summarize(rows, intervals)
        self.assertTrue(result["passed"] and result["dx12HardBudgetMet"])
        self.assertEqual(result["memoryQueryCount"], 640)
        self.assertEqual(len(result["budgetByBackend"]["vulkan"]["budgetMisses"]), 32)
        rows[0]["meetsBudget"] = False
        self.assertFalse(audit.summarize(rows, intervals)["passed"])
        with self.assertRaises(ValueError):
            audit.summarize(rows[:4], intervals[:4])
        only = audit.summarize(rows[:4], intervals[:4], (("static", "dx12", "room"),))
        self.assertFalse(only["passed"])
        self.assertEqual(only["processCount"], 4)
        with patch.dict(rows[2], timings=rows[1]["timings"]), self.assertRaises(ValueError):
            audit.summarize(rows, intervals)

    def test_full_mixed_endpoint_does_not_claim_executed_draws(self):
        report, _, _, _, commit, _ = captures.report()
        d = report["renderDiagnostics"]
        receipt = report["visualContractReceipt"]["renderExecutionReceipt"]
        receipt["diagnostic"] = ""
        raw, item, _, _, _, _, lights = transport.counters_for(NAME)
        d.update(raw)
        d.update(sceneGIExecutionReceipt=receipt, renderSceneRequiredRevision=5, nativeValidationEnabled=False,
                 completedPresentedFrameSequence=400, engineRequiredSceneFrameSequence=400, renderSceneFrameSequence=400,
                 renderPolicyRequestAvailable=True, renderPolicyPlanAvailable=True, renderPolicyReportAvailable=True,
                 renderPolicyRequestFrameSequence=400, renderPolicyPlanFrameSequence=400, renderPolicyReportFrameSequence=400,
                 renderPolicyRequestedMode="ForceDisabled", gpuDrivenRequestedMode="ForceDisabled",
                 gpuDrivenOpaqueIndirectRequested=False, gpuDrivenOpaqueIndirectEligible=False,
                 gpuDrivenOpaqueIndirectSubmitted=False, gpuDrivenOpaqueIndirectDrawUpperBound=0,
                 lastSubmittedFrameSequence=dict(available=True, value=400), lastPresentedFrameSequence=dict(available=True, value=400),
                 opaqueExecutedDrawCountAvailable=False, opaqueExecutedDrawCount=0, gpuDrivenOpaqueDirectDrawCount=423,
                 opaqueInstancingExecutedPacketCount=424, visibleObjectCount=424, directionalShadowDrawCount=0,
                 localShadowCasterDrawCount=0, gpuSceneFrameUploadBytes=0, virtualGeometryRequested=True,
                 virtualGeometryBatchCount=1, virtualGeometryCommandCount=25, virtualGeometryDiagnostic="", virtualGeometry=None,
                 diffuseGIFrameSequence=400, diffuseGIHistoryFrameSequence=400, **render_budget(),
                 **dict.fromkeys((*audit.history.STAGED, *audit.history.EXECUTED), 0))
        d["geometryPageActivity"] = page_receipt(epoch=d["workBudget"]["epoch"])
        receipt["deferredOpaque"].update(executedPacketCount=424, plannedPacketCount=424)
        receipt["frameIdentity"].update(frameSequence=400)
        receipt["lighting"] = lights
        lane = receipt["features"][0]
        lane["graphPassNames"] = [*audit.STEP, "GBufferPass", "CameraVelocityPass"]
        lane.update(graphPassCount=4, executedGraphPassCount=4)
        d["presentedMaterialBindings"][0].update(frameSequence=400, presentationSequence=400)
        for kind in ("postProcessActualExecution", "ambientOcclusionActualExecution"):
            d[kind].update(receiptFrameSequence=400)
        report.update(width=2560, height=1440, sampleName=NAME, frameCount=400, presentedFrameSequence=400,
                      submittedFrameSequence=400, visualContractReceipt=None, actualRenderPath=audit.MIXED,
                      screenshotPath="", diagnostics=False, assetId=audit.scene.SCENES[NAME][0], showcaseProfile="realtime")
        report["assets"] = [dict(id=report["assetId"], observedContentIdentity=dict(digest="d"*64))]
        report["readiness"].update(minimumFrames=300, timeoutMs=600000)
        _, run, _, rows, _ = timing()
        last = rows[-1]
        last["sourceFrameSequence"] = 400
        last["work"]["gpuSceneAllocationBytes"] = 200
        run.update(finalVisibleObjects=424, finalGpuSceneAllocationBytes=200,
                   sceneGI=dict(mode="diffuse", samples=1, frameSequence=400, diffuseGIFeatureId=13,
                   sceneGI=item["sceneGI"], rays=d["diffuseGIRays"], hits=d["diffuseGIHits"],
                   reflectedRays=0, historySampled=True, historyCommitted=True, exposureStateContentHash=17,
                   lighting=lights, presentedSSRTrace=None))
        args = report, run, last, commit, 1, False, VG
        result = audit.endpoint(*args)
        self.assertIsNone(result["executedOpaqueDraws"])
        self.assertEqual(result["directOpaqueDraws"], 423)
        self.assertEqual(result["workBudget"]["pageActivity"], d["geometryPageActivity"])
        for key, value in (("opaqueExecutedDrawCount", 424), ("virtualGeometryCommandCount", 24),
                           ("virtualGeometryBinding", {}), ("virtualGeometry", {}), ("geometrySurfaces", {}),
                           ("opaqueInstancingExecutedPacketCount", 423), ("geometryPageActivity", None)):
            with patch.dict(d, {key: value}), self.assertRaises(ValueError):
                audit.endpoint(*args)

    def test_page_activity_rejects_stale_identity_and_incomplete_cpu_pool_work(self):
        row = page_receipt()
        self.assertEqual(audit.page_activity({"geometryPageActivity": row}, VG, 1), row)
        with self.assertRaises(ValueError):
            audit.page_activity({}, VG, 1)
        for field, value in (
            ("assetId", VG["meshAssetId"]+1), ("epoch", 2), ("meshIndex", 215), ("firstPage", 291),
            ("sourceRevision", 0), ("meshSlot", 0), ("meshGeneration", True), ("streamGeneration", 0),
            ("committedContentRevision", 0), ("submitted", 1), ("published", 3), ("evicted", 1),
            ("inFlight", 1), ("residentPages", 1), ("waitTicks", 1), ("waitTicks", 121),
            ("enqueueRetries", 121),
        ):
            with self.subTest(field=field, value=value), self.assertRaises(ValueError):
                audit.page_activity({"geometryPageActivity": page_receipt(**{field: value})}, VG, 1)
        # Agreement among the counters cannot qualify work on the wrong range.
        wrong = page_receipt(pageCount=3, submitted=3, published=3, evicted=3)
        with self.assertRaises(ValueError):
            audit.page_activity({"geometryPageActivity": wrong}, VG, 1)
        invalid_pool = dict(VG, description=dict(VG["description"], maxResidentPages=3))
        with self.assertRaises(ValueError):
            audit.page_activity({"geometryPageActivity": row}, invalid_pool, 1)

    def test_page_activity_accepts_more_total_pages_than_the_resident_pool(self):
        selection = dict(VG, pageCount=29)
        row = page_receipt(pageCount=29, submitted=29, published=29, evicted=29, waitTicks=9, enqueueRetries=1)
        self.assertEqual(audit.page_activity({"geometryPageActivity": row}, selection, 1), row)
        with self.assertRaises(ValueError):
            audit.page_activity({"geometryPageActivity": dict(row, waitTicks=8)}, selection, 1)

    def test_mesh_asset_identity_is_bound_to_both_native_windows(self):
        frozen = dict(host="a"*64, commit="b"*40)
        desc = VG["description"]
        data = {}
        for api in audit.scene.APIS:
            key = "joint09-gorge-joint-"+api
            rows = []
            for index in range(3):
                frame, request = 700+index, 1+index
                binding = dict(frameSequence=frame, requestId=request, meshAssetId=VG["meshAssetId"])
                geometry = dict(**binding, firstPage=290, pageCount=2, sourceTriangles=6400, submittedCommands=25,
                                **{k: desc[k] for k in ("meshIndex", "modelDigest", "meshDigest", "directoryDigest")})
                rows.append(dict(tick=118+index, frame=frame, request=request, geometry=geometry, binding=binding))
            data[key] = dict(evidenceComplete=True, passed=True, errors=[], data=dict(
                **frozen, schema="RVX.JointSceneLaunch.v1", prefix="joint09", runId=key, backend=api, scene=NAME,
                role="joint", frames=rows))
        reader = SimpleNamespace(
            FRAME=120, WINDOW=3,
            registered_task=lambda ledger, prefix, mode, nick, role, api: "-".join((prefix, nick, role, api)),
            load_evidence=lambda ledger, key, path: data[key])
        with patch.object(audit.history, "registered_hash", return_value="c"*64):
            args = reader, {}, "joint09", "gorge", frozen, desc, VG
            self.assertEqual(audit.mesh_identity(*args),
                             (VG["meshAssetId"], {api: "c"*64 for api in audit.scene.APIS}))
            row = data["joint09-gorge-joint-vulkan"]["data"]["frames"][0]
            row["geometry"]["meshAssetId"] += 1
            row["binding"]["meshAssetId"] += 1
            with self.assertRaises(ValueError):
                audit.mesh_identity(*args)

    def test_reconstructed_v2_count_handles_last_short_group(self):
        header, page = struct.Struct("<8s8I2Q32s32s8s"), struct.Struct("<8IQ2I32s")
        h = header.pack(b"RVXVGPG2", 2, 128, 65536, 128, 1, 3, 257, 1, 340, 4452, bytes(32), bytes(32), bytes(8))
        raw = h+page.pack(0, 0, 1, 0, 3, 9, 0, 257, 340, 4112, 257, bytes(32))+bytes(132)
        pin = audit.digest(raw)
        raw = raw[:88]+bytes.fromhex(pin)+raw[120:]+bytes(4112)
        desc = dict(meshIndex=0, meshDigest="0"*64, directoryDigest=pin)
        self.assertEqual(audit.blocks(raw, desc, header, page),
                         dict(sourceTriangles=257, commands=2, firstPage=0, pageCount=1))
        with self.assertRaises(ValueError):
            audit.blocks(raw, dict(desc, meshIndex=1), header, page)
        with self.assertRaises(ValueError):
            audit.blocks(raw[:-1], desc, header, page)

    def test_motion_coverage_rejects_self_consistent_loss_in_one_or_all_rounds(self):
        # Change an interior frame and recompute both reported timing aggregates.
        # Each individual series remains well formed, including the null mixed total.
        phases = (("gorge", True, 424, 423), ("room", False, 65, 62))
        for tag, mixed, visible, direct in phases:
            name = audit.NAMES[tag]
            args = timing(mixed, True)
            original = audit.measure(*args)
            middle = args[3][153]
            middle["work"]["visibleObjects"] = 2
            middle["submission"]["directOpaqueDraws"] = 1
            if not mixed:
                middle["work"]["opaqueDraws"] = 1
            for key in ("visibleObjects", "opaqueDraws"):
                if not mixed or key != "opaqueDraws":
                    args[1]["timings"]["work"][key] = audit.stats(float(r["work"][key]) for r in args[3])
            changed = audit.measure(*args)
            records = [dict(runId=str(pair), scene=name, motion=True, backend="dx12", pair=pair, timings=original)
                       for pair in range(1, 5)]
            ref = dict(visibleObjects=[visible]*300, directOpaqueDraws=[direct+int(mixed)]*300)
            refs = {"dx12": dict(runId="old", scenes={name: dict(coverage=ref)})}
            group = (("motion", "dx12", tag),)
            def check():
                return audit.compare_coverage(records, group, refs, {"gorge": VG})
            self.assertTrue(check()["passed"])
            records[1]["timings"] = changed
            result = check()
            self.assertFalse(result["passed"])
            self.assertEqual(result["groups"][0]["differingRoundsTicks"], [214])
            for row in records:
                row["timings"] = changed
            result = check()
            self.assertFalse(result["passed"])
            self.assertEqual(result["groups"][0]["differingRoundsTicks"], [])
            self.assertEqual(result["groups"][0]["changedTicks"], [214])
            self.assertEqual(result["groups"][0]["differences"][1]["observed"], [1]*4)

    def test_cross_backend_differences_use_independent_references(self):
        records, refs = [], {}
        cases = (("motion", "dx12", "gorge"), ("motion", "vulkan", "gorge"))
        for _, api, _ in cases:
            track = audit.coverage(timing(True, True)[3])
            if api == "vulkan":
                track["visibleObjects"][100] -= 1
                track["directOpaqueDraws"][100] -= 1
            refs[api] = dict(runId=api, scenes={NAME: dict(coverage=dict(
                visibleObjects=track["visibleObjects"].copy(), directOpaqueDraws=[n+1 for n in track["directOpaqueDraws"]]))})
            for pair in range(1, 5):
                records.append(dict(runId=api+str(pair), scene=NAME, motion=True, backend=api, pair=pair,
                                    timings=dict(coverage=deepcopy(track))))
        result = audit.compare_coverage(records, cases, refs, {"gorge": VG})
        self.assertTrue(result["passed"])
        self.assertEqual(result["crossBackend"][0]["changedTicks"], [161])
        self.assertTrue(all(x["matchesBothReferences"] for x in result["crossBackend"][0]["differences"]))
        for key in ("virtualGeometryCommands", "virtualGeometryBatches"):
            records[0]["timings"]["coverage"][key][51] -= 1
        result = audit.compare_coverage(records, cases, refs, {"gorge": VG})
        self.assertFalse(result["passed"])
        self.assertEqual(result["crossBackend"][0]["changedTicks"], [112, 161])

    def test_well_formed_command_drift_is_reported_even_for_identical_rounds(self):
        args = timing()
        args[3][99]["submission"]["virtualGeometryCommands"] = 24
        actual = audit.measure(*args)
        self.assertIsNone(actual["virtualGeometryCommandsPerFrame"])
        records = [dict(runId=str(pair), scene=NAME, motion=False, backend="dx12", pair=pair, timings=actual)
                   for pair in range(1, 5)]
        check = audit.compare_coverage(records, (("static", "dx12", "gorge"),), {}, {"gorge": VG})
        self.assertFalse(check["passed"])
        self.assertEqual(check["groups"][0]["changedTicks"], [160])
        self.assertEqual(check["groups"][0]["differences"][0]["observed"], [24]*4)

    def test_legacy_reference_rejects_ambiguous_rounds_and_wrong_pins(self):
        s = base.summary()
        frames = timing(False, True)[3]
        s.update(motion=True, cameras={base.NAME: audit.matrix.camera_for(base.NAME, True)})
        for i, row in enumerate(s["runs"]):
            row.update(camera=s["cameras"][base.NAME], frameSeriesSha256=str(i+1)*64)
            row["evidenceSha256"]["frames.json"] = row["frameSeriesSha256"]
        series = [deepcopy(frames) for _ in range(4)]
        def read(root, summary, row):
            return str(row["pair"]), (), series[row["pair"]-1]
        args = {}, s, (("motion", "dx12", "room"),)
        with patch.object(audit.cost, "pin_summary", return_value=(s, "pin")), \
             patch.object(audit.matrix, "validate_perf"), patch.object(audit.TAILS, "read_run", side_effect=read):
            refs = audit.motion_reference(*args)
            self.assertEqual(len(refs["dx12"]["scenes"][base.NAME]["framesSha256"]), 4)
            with patch.dict(s["runs"][0], frameSeriesSha256="f"*64), self.assertRaises(ValueError):
                audit.motion_reference(*args)
            series[1][50]["work"]["visibleObjects"] -= 1
            with self.assertRaisesRegex(ValueError, "Ambiguous"):
                audit.motion_reference(*args)

    def test_single_group_full_evidence_includes_failed_dx12_deadline(self):
        import gallery_identity
        # The active catalog has its own signature, while the original
        # motion baseline retains the earlier, independent archive identity.
        current = {"sourceCommit": "a"*40, "catalogs": {"authored-living-room": {}}}
        records, intervals = base.all_records()
        for api in audit.scene.APIS:
            s, label, _, _, _, _ = setup(api, tag="room")
            code = int(api == "dx12")
            host = dict(sourceCommit="a"*40, fixtures={api: "fixture"}, geometry={})
            evidence = dict(exitCode=code, result="failed" if code else "passed")
            cases = []
            for i, row in enumerate(deepcopy(records[:4])):
                row.update(motion=False, backend=api, budgetRole=s["runs"][i]["budgetRole"], meetsBudget=False)
                row["timings"].update(p95Ms=38.4, p99Ms=39.6, recomputedMeetsRealtimeBudget=False)
                row["timings"]["coverage"] = audit.coverage(timing(False)[3])
                cases.append((row, intervals[i]))
            inventory = [Path("summary.json"), *(Path(r["artifacts"]) for r in s["runs"])]
            with patch.object(audit, "product", return_value=host), patch.object(audit.matrix, "load_index", return_value={}), \
                 patch.object(audit.history, "registered_matrix", return_value=({"sourceCommit": "a"*40}, "pin")), \
                 patch.object(gallery_identity, "selected", return_value=(current, "pin")) as select, \
                 patch.object(audit.history, "registered_hash", return_value="d"*64) as receipt, \
                 patch.object(audit, "registered", return_value=(s, "pin", evidence)), \
                 patch.object(audit.clock, "inputs", return_value=dict(fixture="fixture", inventory="inventory")), \
                 patch.object(Path, "iterdir", return_value=inventory), patch.object(audit, "record", side_effect=cases*3):
                good = audit.review_group("joint09", "static", "room", api)
                self.assertTrue(good["evidenceComplete"], good["errors"])
                select.assert_called_once_with({}, "gallery56d")
                receipt.assert_called_once_with(audit.uhd.BATCH/"gallery56d-identity.json", {}, "gallery56d-identity")
                self.assertEqual(good["catalogProofSha256"],"d"*64)
                with patch.object(gallery_identity, "selected", return_value=(current, "wrong-pin")):
                    unbound = audit.review_group("joint09", "static", "room", api)
                    self.assertFalse(unbound["evidenceComplete"])
                    self.assertIn("Changed motion baseline",unbound["errors"][0])
                self.assertFalse(good["fullMatrix"])
                self.assertEqual(good["passed"], api == "vulkan")
                self.assertEqual(good["studies"][0]["runId"], label)
                self.assertEqual(len(good["budgetByBackend"][api]["budgetMisses"]), 4)
                cases[0][0]["timings"]["coverage"]["visibleObjects"][155] -= 1
                drift = audit.review_group("joint09", "static", "room", api)
                self.assertTrue(drift["evidenceComplete"])
                self.assertFalse(drift["passed"] or drift["coverage"]["passed"])
                self.assertEqual(len(drift["runs"]), 4)
                self.assertEqual(drift["coverage"]["groups"][0]["changedTicks"], [216])
                evidence["exitCode"] = 1-code
                bad = audit.review_group("joint09", "static", "room", api)
                self.assertFalse(bad["passed"] or bad["evidenceComplete"])
                self.assertTrue(bad["errors"])


if __name__ == "__main__":
    unittest.main()
