"""Synthetic timing and pairing controls. No native launches or file output."""
from copy import deepcopy
import unittest
from unittest.mock import patch

import pack_cost as audit


def arm(n, variant="a"):
    return dict(measuredTickRange=[61,360],endpoint=dict(shaderFixtureSha256=variant,shaderInventorySha256=variant,
                              orderedMaterials="slots",renderConfiguration="alpha",sceneRevision=3),
                finalSceneGI=dict(directions=15, physicalRays=25, physicalHits=17, transmissionSegments=4),
                observedState=dict(frameSequence=n), meanFps=n, overBudgetFrames=1,
                presentMs={k:100-n for k in ("p50","p95","p99","max")},
                timing={k:dict(measured=True,p50Ms=n,p95Ms=n+1)
                        for k in ("selection","trace","spatial","gather","total","terminal")})


def study():
    group = dict(runs={k:arm(n,k[0]) for k,n in zip(audit.ROUNDS,(10,9,12,11),strict=True)})
    work = {k:{i:dict(visibleObjects=4, gpuSceneAllocationBytes=128) for i in range(61,361)} for k in audit.ROUNDS}
    return group,work


class PackCostTests(unittest.TestCase):
    def test_registered_variants_cannot_leak_between_invocations(self):
        keys = set()
        for spec in (audit.PACK,audit.UV,audit.VIS):
            labels = {v[-1] for v in audit.schedule(spec.prefix)}
            self.assertEqual(len(labels),48)
            self.assertFalse(keys & labels)
            keys.update(labels)
            self.assertEqual(tuple(spec.rounds.values()),tuple(spec.prefix+s for s in "abbr"))
        self.assertEqual(audit.UV.images,dict(reference="pack56a",repeat="pack56r",trial="uv56b"))
        self.assertEqual(audit.VIS.images,audit.visibility.labels("vis56"))
        self.assertEqual(audit.PACK.images,dict(audit.OPTICAL))
        for invalid in ("timevis56a","time56-other","timeuv57","vis56"):
            with self.assertRaises(ValueError):
                audit.schedule(invalid)
        with self.assertRaisesRegex(ValueError,"different experiment"):
            audit.registered_timing({},"time56-b2-profile-rainfall-gorge-vulkan","rainfall-gorge","vulkan",
                                    "profile",audit.VIS)

    def test_wrong_optical_arm_and_receipt_are_rejected(self):
        doc = dict(schema="RVX.GatherScheduleEquivalence.v1",backend="dx12",evidenceComplete=True,errors=[],
                   diagnosticOnly=True,visualApproval=False,performanceQualification=False,passed=True,
                   shots={k:dict(passed=True) for k in audit.optical.SHOTS},**audit.UV.images)
        receipt = dict(exitCode=0,result="passed")
        audit.validate_optical(doc,receipt,"dx12",audit.UV)
        for study in (audit.PACK,audit.VIS):
            with self.assertRaises(ValueError):
                audit.validate_optical(doc,receipt,"dx12",study)

    def test_visibility_host_three_way_isolation_and_four_export_delta(self):
        from test_pack_equivalence import pins, programs
        formal = (pins(),programs())
        timed = (dict(pins(),**{audit.optical.HOST:"timed"}),programs(True))
        image = (dict(pins(),**{audit.optical.HOST:"image"}),programs(True))
        proof = audit.visibility_seal(formal,timed,image)
        self.assertEqual(proof["programs"]["unchanged"],166)
        for host in ("image","exe"):
            duplicate = deepcopy(timed)
            duplicate[0][audit.optical.HOST] = host
            with self.assertRaises(ValueError):
                audit.visibility_seal(formal,duplicate,image)
        for key in ("0","169"):
            drift = deepcopy(timed)
            drift[1][key]["reflectionSha256"] = "changed"
            with self.assertRaises(ValueError):
                audit.visibility_seal(formal,drift,image)
        drift = deepcopy(timed)
        drift[0]["Samples/1"] = "other"
        with self.assertRaises(ValueError):
            audit.visibility_seal(formal,drift,image)
        with self.assertRaises(ValueError):
            audit.optical.programs.identical(timed[1],formal[1])

    def test_visibility_replay_preserves_failed_original_and_binds_echoes(self):
        from test_visibility_certificate import evidence
        rows, certificates = evidence(arm=1)
        echo = audit.visibility.proof(rows[0],certificates[0],False,"trial")
        fallback = audit.visibility.proof(rows[0],dict(certificates[0],tag=audit.visibility.GAT2),False,"trial")
        self.assertTrue(echo["shadowCovered"])
        self.assertFalse(fallback["shadowCovered"] or fallback["passed"])
        self.assertNotEqual(echo["policy"],fallback["policy"])
        original = dict(passed=False,shots={k:dict(passed=k!="window") for k in audit.optical.SHOTS})
        replay = dict(passed=False,evidenceComplete=True,errors=[],optical=dict(passed=False,sha256="pin"),
                      summary=dict(coveragePassed=True,stableCertificates=True),
                      shots={k:dict(opticalPassed=k!="window",passed=k!="window",echo=echo)
                             for k in audit.optical.SHOTS})
        receipt = dict(result="failed",exitCode=1)
        audit.verify_certificate(replay,replay,receipt,original,"pin")
        corrupt = deepcopy(replay)
        corrupt["shots"]["hero-gorge"]["echo"] = fallback
        with self.assertRaises(ValueError):
            audit.verify_certificate(replay,corrupt,receipt,original,"pin")
        for change in (dict(evidenceComplete=False),dict(passed=True),dict(optical=dict(passed=False,sha256="other"))):
            altered = dict(replay,**change)
            with self.assertRaises(ValueError):
                audit.verify_certificate(altered,altered,receipt,original,"pin")

    def test_failed_visibility_gate_does_not_replace_strict_image_status(self):
        group,work = study()
        local = audit.compare_group(group,work,"profile",{"hero-room":True},True)
        optical = {k:dict(passed=True,visibility=dict(passed=k!="dx12")) for k in audit.scene.APIS}
        result = dict(groups={"x":local}, orderedBlocks=True, sameBuildAndDevice=True, budgetMisses=[],
                      optical=optical, causalAttribution=False)
        audit.seal_controls(result,True,audit.VIS)
        self.assertTrue(result["opticalPassed"])
        self.assertFalse(result["visibilityPassed"] or result["passed"] or result["controlsMatched"])
        self.assertIs(result["causalAttribution"],False)

    def test_schedule_and_mixed_window_policy(self):
        plan = audit.schedule("time56")
        self.assertEqual(len(set(r[-1] for r in plan)),48)
        self.assertEqual(sum(r[1] == "motion" and r[2] == "dx12" for r in plan),16)
        self.assertEqual([p[0] for p in plan[::12]],["a1","b1","b2","a2"])
        self.assertEqual(list(audit.ROUNDS.values()),["time56a","time56b","time56b","time56r"])
        self.assertTrue(audit.confirm_order(dict(a1=(1,2),b1=(3,4),b2=(4,6),a2=(7,8))))
        self.assertFalse(audit.confirm_order(dict(a1=(1,2),b1=(4,6),b2=(3,4),a2=(7,8))))
        with self.assertRaises(ValueError):
            audit.confirm_order(dict(a1=(1,2),b1=(3,5),b2=(4,6),a2=(7,8)))

    def test_nearest_rank_and_strict_frame_budget(self):
        values = [16670000]*284+[16670001]*12+[18000000]*3+[21000000]
        rows = [dict(presentIntervalNs=v) for v in reversed(values)]
        result = audit.present(rows)
        self.assertEqual(result["p95"],16.670001)
        self.assertEqual(result["p99"],18.)
        self.assertEqual(result["over"],16)
        self.assertEqual(result["meanFps"],300e9/sum(values))
        with self.assertRaises(ValueError):
            audit.present(rows[:-1])

    def test_interleaving_individually_ordered_launch_groups(self):
        groups = {i:{k:(100*j+2*i,100*j+2*i+1) for j,k in enumerate(audit.ROUNDS)} for i in range(12)}
        self.assertTrue(audit.block_order(groups))
        groups[11]["a1"] = (101,102)
        self.assertTrue(all(audit.confirm_order(g) for g in groups.values()))
        self.assertFalse(audit.block_order(groups))
        del groups[0]["b2"]
        self.assertFalse(audit.block_order(groups))

    def test_command_cannot_select_other_cvar_or_interpreter(self):
        label = "time56-a1-profile-bistro-showcase-dx12"
        command = (f"& ./Samples/RenderVerseSamples/Tools/MeasureShowcasePerformance.ps1 -RunId {label} "
                   "-BuildDir build/win_x64_release -Preset win_x64_release -Backend dx12 -Scenes bistro-showcase "
                   "-ShowcaseProfile realtime -Pipeline deferred -RenderPath direct -View hero -BorderlessWindow "
                   "-PythonExe p -SceneGI diffuse -SceneGISamples 1 -TraceGpuPasses -SceneGIMask alpha -SceneGIGather")
        task = dict(id=label,command=command,expectedArtifact="test")
        record = dict(verificationId=label,command=command,artifact="test",result="passed",exitCode=0,
                      artifactSha256="a"*64)
        feature = dict(verification=[task,dict(id="time56-cost",command="& 'p' -B -X utf8 test")],evidence=[record])
        def receipt():
            return audit.registered_timing(feature,label,"bistro-showcase","dx12","profile")
        self.assertEqual(receipt()["exitCode"],0)
        for trial in (command+" -TraceSetup",command.replace("-PythonExe p","-PythonExe q"),
                      command.replace("alpha","compare")):
            task["command"] = record["command"] = trial
            with self.assertRaises(ValueError):
                receipt()

    def test_occlusion_restarts_only_the_complete_visibility_campaign(self):
        items = []
        for study in audit.STUDIES:
            for row in audit.schedule(study.prefix,new_cohort=True,repeat_visibility=study.certificate):
                items.append(dict(id=row[-1],required=True))
        self.assertTrue(audit.extended_cohort({"verification":items}))
        self.assertTrue(audit.visibility_restarted({"verification":items}))
        self.assertEqual(48,sum(x["id"].startswith("timevis56q-") for x in items))
        for subset in (items[1:],items[:-1],items+[items[-1]]):
            with self.assertRaises(ValueError):
                audit.extended_cohort({"verification":subset})
        for name in ("time56","timeuv56"):
            with self.assertRaises(ValueError):
                audit.schedule(name,new_cohort=True,repeat_visibility=True)
        with self.assertRaises(ValueError):
            audit.registered_timing({},"timevis56p-a1-profile-bistro-showcase-dx12",
                    "bistro-showcase","dx12","profile",audit.VIS,new_cohort=True,repeat_visibility=True)
        self.assertEqual(audit.clocks.ready_frame_limit("timevis56q-a2-profile-bistro-showcase-vulkan",
                         "bistro-showcase","vulkan",audit.capture.BASE,True),10000)

    def test_loading_allowance_is_limited_to_the_new_bistro_clock(self):
        labels = []
        long = []
        for study in audit.STUDIES:
            for role,mode,api,name,label in audit.schedule(study.prefix,new_cohort=True):
                labels.append(dict(id=label,required=True))
                value = audit.clocks.ready_frame_limit(label,name,api,audit.capture.BASE,mode=="profile")
                allowed = name == "bistro-showcase" and mode == "profile"
                self.assertEqual(value,10000 if allowed else 2400)
                if allowed:
                    long.append(label)
                old = label.replace("56p-","56-")
                self.assertEqual(audit.clocks.ready_frame_limit(old,name,api,audit.capture.BASE,mode=="profile"),2400)
        self.assertEqual(len(long),24)
        self.assertTrue(audit.extended_cohort(dict(verification=labels)))
        self.assertFalse(audit.extended_cohort(dict(verification=[])))
        for entries in (labels[1:],labels+[labels[0]],labels[:-1]+[dict(labels[-1],required=False)]):
            with self.assertRaises(ValueError):
                audit.extended_cohort(dict(verification=entries))

    def test_extended_profile_binds_exactly_one_readiness_limit(self):
        label = "time56p-a1-profile-bistro-showcase-dx12"
        command = (f"& ./Samples/RenderVerseSamples/Tools/MeasureShowcasePerformance.ps1 -RunId {label} "
                   "-BuildDir build/win_x64_release -Preset win_x64_release -Backend dx12 -Scenes bistro-showcase "
                   "-ShowcaseProfile realtime -Pipeline deferred -RenderPath direct -View hero -BorderlessWindow "
                   "-PythonExe p -SceneGI diffuse -SceneGISamples 1 -TraceGpuPasses -SceneGIMask alpha -SceneGIGather")
        task = dict(id=label)
        feature = dict(verification=[task])
        def parse():
            audit.clocks.command(feature,label,"bistro-showcase","dx12",audit.capture.BASE,True)
        task["command"] = command + " -GpuReadyMaxFrames 10000"
        parse()
        for suffix in (""," -GpuReadyMaxFrames 2400"," -GpuReadyMaxFrames 9999",
                       " -GpuReadyMaxFrames 10000 -GpuReadyMaxFrames 10000"):
            task["command"] = command + suffix
            with self.assertRaises(ValueError):
                parse()
        with self.assertRaises(ValueError):
            audit.clocks.ready_frame_limit(label,"bistro-showcase","vulkan",audit.capture.BASE,True)
        with self.assertRaises(ValueError):
            audit.clocks.ready_frame_limit(label,"bistro-showcase","dx12",audit.capture.BASE,False)
        with self.assertRaises(ValueError):
            audit.accept_run(arm(2),{},dict(environment=dict.fromkeys(audit.ENVIRONMENT,""),
                arguments=["--borderless-window","--ready-timeout-ms","600000","--ready-max-frames","2400"]),{},
                ready_limit=10000)

    def test_material_and_ambient_launch_controls(self):
        launch = dict(environment=dict.fromkeys(audit.ENVIRONMENT,""),arguments=["--borderless-window",
                      "--ready-timeout-ms","600000","--ready-max-frames","2400"])
        bindings = dict(count=1,fullMetadataSha256="full",contentRevisions=[3],orderedContentSha256="ordered")
        entry = arm(2)
        with patch.object(audit.optical,"materials",return_value=bindings):
            audit.accept_run(entry,{"assets":[]},launch,{1:0})
            self.assertEqual(entry["endpoint"]["orderedMaterials"],"ordered")
            self.assertNotIn("frameSequence",entry["endpoint"])
            launch["environment"]["extra"] = "1"
            with self.assertRaises(ValueError):
                audit.accept_run(entry,{"assets":[]},launch,{1:0})

    def test_all_six_pairs_and_reverse_order_sign(self):
        group,work = study()
        result = audit.compare_group(group,work,"profile",{"hero":True},True)
        self.assertTrue(result["controlsMatched"])
        self.assertFalse(result["causalAttribution"])
        self.assertEqual(len(result["comparisons"]),6)
        self.assertEqual(result["trialMinusControl"]["AB"]["trace"]["p50Ms"],-1)
        self.assertEqual(result["trialMinusControl"]["BA"]["trace"]["p50Ms"],1)
        self.assertIn("spatial.p95Ms",result["regressions"]["BA"])
        self.assertIn("frameSequence",result["comparisons"]["a1-b2"]["observedStateDifferences"])
        self.assertNotIn("shaderFixtureSha256",result["comparisons"]["a1-b2"]["endpointDifferences"])

    def test_steady_endpoint_cannot_excuse_midwindow_work_drift(self):
        group,work = study()
        work["b2"][221]["gpuSceneAllocationBytes"] += 4
        result = audit.compare_group(group,work,"motion",{"hero":True},True)
        self.assertFalse(result["controlsMatched"])
        self.assertFalse(result["controlChecks"]["recordedFrameWork"])
        self.assertTrue(result["controlChecks"]["finalSceneGI"])
        self.assertEqual(set(result["unmatched"]),{"a1-b2","b1-b2","b2-a2"})
        pair = result["comparisons"]["b1-b2"]
        self.assertEqual(pair["changedTicks"][0]["tick"],221)
        self.assertEqual(pair["finalPhysicalDifferences"],{})
        self.assertEqual(result["trialMinusControl"]["BA"]["fps"],1)

    def test_direction_hits_and_materials_are_separate_checks(self):
        for key in ("directions","physicalRays","physicalHits","transmissionSegments"):
            group,work = study()
            group["runs"]["b1"]["finalSceneGI"][key] += 1
            value = audit.compare_group(group,work,"profile",{"hero":True},True)
            self.assertFalse(value["timingMatched"])
            self.assertFalse(value["controlChecks"]["finalSceneGI"])
            self.assertIn(key,value["comparisons"]["a1-b1"]["finalPhysicalDifferences"])
        for key in ("shaderFixtureSha256","orderedMaterials","renderConfiguration","sceneRevision"):
            group,work = study()
            group["runs"]["a2"]["endpoint"][key] = "other"
            value = audit.compare_group(group,work,"motion",{"hero":True},True)
            self.assertIn("a1-a2", value["unmatched"])

    def test_failed_optics_retains_descriptive_cost(self):
        group,work = study()
        value = audit.compare_group(group,work,"motion",{"hero":True,"window":False},True)
        self.assertTrue(value["timingMatched"])
        self.assertFalse(value["controlsMatched"])
        self.assertIn("fps",value["regressions"]["AB"])
        self.assertFalse(audit.compare_group(group,work,"motion",{"hero":True},False)["controlsMatched"])
        del group["runs"]["b2"]
        self.assertFalse(audit.compare_group(group,work,"motion",{"hero":True},True)["timingMatched"])

    def test_exact_observations_never_prove_causality_or_full_coverage(self):
        group, work = study()
        for mode in ("profile","motion"):
            images = {"hero-gorge":True,"window":True} if mode == "motion" else {"hero-room":True}
            for run in group["runs"].values():
                run["measuredTickRange"] = [61,360] if mode == "motion" else [181,480]
            result = audit.compare_group(group,work,mode,images,True)
            self.assertTrue(result["controlsMatched"])
            self.assertTrue(all(result["controlChecks"].values()))
            self.assertIs(result["causalAttribution"],False)
            self.assertNotIn("attributable",result)
            self.assertTrue(all(p["causalAttribution"] is False for p in result["comparisons"].values()))
            scope = result["coverage"]
            self.assertFalse(scope["completeWindowPhysicalCounts"] or scope["opticalDuringTiming"])
            if mode == "motion":
                self.assertEqual(scope["timedMotionOpticalCoverage"],"none")
                self.assertGreater(min(scope["independentOpticalTicks"]["window"]),scope["physicalCounterTick"]["a1"])
            for issue in ("ordered_blocks","same_build_device"):
                partial = audit.compare_group(group,work,mode,images,True,**{issue:False})
                self.assertFalse(partial["controlsMatched"] or partial["causalAttribution"])
                self.assertIn("BA",partial["trialMinusControl"])

    def test_only_complete_failed_optics_are_replayable(self):
        doc = dict(schema="RVX.GatherScheduleEquivalence.v1",backend="vulkan",evidenceComplete=True,errors=[],
                   diagnosticOnly=True,visualApproval=False,performanceQualification=False,passed=False,
                   shots={k:dict(passed=k!="window") for k in audit.optical.SHOTS},**audit.OPTICAL)
        evidence = dict(result="failed",exitCode=1)
        audit.validate_optical(doc,evidence,"vulkan")
        for update in (dict(evidenceComplete=False),dict(passed=True),dict(errors=["bad"]),dict(trial="time56b")):
            with self.assertRaises(ValueError):
                audit.validate_optical(dict(doc,**update),evidence,"vulkan")
        with self.assertRaises(ValueError):
            audit.validate_optical(doc,dict(result="passed",exitCode=0),"vulkan")

    def test_no_instrumented_timing(self):
        for marker in ("RVX_LINEAR_GRID","RVX_GI_GATHER_REJECTIONS","RVX_AO_TILES","RVX_CUT_VIEW",
                       "RVX_CAM_VIEW","RVX_AOPATH","RVX_POST_PASS","RVX_MID_VIEW","RVX_PATH_TRACE",
                       "RVX_GI_QUAD_INPUTS","RVX_GI_ADAPTIVE_TILES","RVX_VIS_CERT"):
            for stream in ("stdout.log","stderr.log"):
                logs = {"stdout.log":b"", "stderr.log":b""}
                logs[stream] = b"[info] "+marker.encode()+b" frame=9"
                with self.subTest(marker=marker,stream=stream), self.assertRaises(ValueError):
                    audit.check_stdio(logs)

    def test_local_match_stays_unsealed_until_global_validation(self):
        group,work = study()
        local = audit.compare_group(group,work,"profile",{"hero":True},True,complete=False)
        self.assertTrue(local["timingMatched"])
        self.assertFalse(local["controlsMatched"])
        result = dict(groups={"x":local}, orderedBlocks=True, sameBuildAndDevice=True, budgetMisses=[],
                      optical={"dx12":{"passed":True}}, causalAttribution=False)
        for failure in ("complete","orderedBlocks","sameBuildAndDevice",None):
            result.update(orderedBlocks=failure != "orderedBlocks",sameBuildAndDevice=failure != "sameBuildAndDevice")
            audit.seal_controls(result,failure != "complete")
            self.assertEqual(local["controlsMatched"],failure is None)
            self.assertEqual(result["controlsMatched"],failure is None)
            self.assertFalse(local["causalAttribution"] or result["causalAttribution"])


if __name__ == "__main__":
    unittest.main()
