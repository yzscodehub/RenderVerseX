"""Counterexamples for the real-scene geometry and transport crossover."""
from pathlib import Path
import unittest
from unittest.mock import patch
import joint_run as j


class GeometryEvidenceTests(unittest.TestCase):
    def test_revised_qualification_requires_exactly_one_changed_executable(self):
        host = "Samples/RenderVerseSamples/Release/RenderVerseSamplesCooked.exe"
        previous = {f"input/{i}": "a"*64 for i in range(356)}
        previous[host] = "b"*64
        revised = dict(previous)
        revised[host] = "c"*64
        j.check_revision_inputs(previous, revised, host)
        changed_file = dict(revised)
        changed_file["input/0"] = "d"*64
        swapped_path = dict(revised)
        swapped_path["input/356"] = swapped_path.pop("input/0")
        missing_host = dict(revised)
        missing_host.pop(host)
        for bad in (previous, changed_file, swapped_path, missing_host):
            with self.assertRaises(ValueError):
                j.check_revision_inputs(previous, bad, host)

    def test_revised_and_original_capture_registration_do_not_alias(self):
        self.assertEqual(j.QUALIFICATION_PREFIX, "joint09b")
        self.assertEqual(j.QUALIFICATION_PREDECESSORS, {"joint09b": "joint09", "joint09c": "joint09b"})
        for prefix in j.QUALIFICATION_PREFIXES:
            key, args = j.command_arguments(prefix, "capture", nick="gorge", role="joint", api="vulkan")
            self.assertEqual(key, f"{prefix}-gorge-joint-vulkan")
            self.assertEqual(args[:4], ["--prefix", prefix, "--reference", "gallery56d"])
            self.assertEqual(args[-1], f"build/RVXBatch01/{key}.json")

    def test_terminal_source_order_requires_fresh_direct_or_paged_abi(self):
        key = j.OPAQUE_SOURCE_ORDER
        source = {key: (1 << 64)-1}
        direct = {"executedObjectIdHash": source[key]}
        paged = {"executedObjectIdHash": None}
        self.assertEqual(j.terminal_source_order(source, direct, paged=False), source[key])
        self.assertEqual(j.terminal_source_order(source, paged, paged=True), source[key])
        for invalid in ({}, {key: False}, {key: 0}, {key: 1 << 64}, {key: "42"}):
            with self.assertRaises(ValueError):
                j.terminal_source_order(invalid, paged, paged=True)
        for row, mixed in ((direct, True), ({}, True), (paged, False), ({"executedObjectIdHash": 2}, False)):
            with self.assertRaises(ValueError):
                j.terminal_source_order(source, row, paged=mixed)

    @patch.object(j.scene,"image_bytes",return_value=j.np.zeros((4,3),dtype=j.np.uint8))
    def test_ordered_pair_rejects_only_changed_terminal_source_order(self, _read):
        common = dict(prefix="joint09c",scene="rainfall-gorge",backend="dx12",assets={},host="host",
                      commit="commit",profileHash=1)
        frames = [dict(tick=tick,jitter=[0,0],camera=1,request=i,
                       directionalDraws=1,localDraws=0,velocityDraws=1,transparentOrderHash=1,
                       surfaces=dict.fromkeys(j.SURFACES,"a"*64), image="frame.ppm",imageSha256="a"*64,
                       transport={"rays": 1},direct=424)
                  for i,tick in enumerate(range(118,121),1)]
        paged = [dict(row,direct=423) for row in frames]
        direct_run = dict(common,runId="direct",frames=frames)
        paged_run = dict(common,runId="paged",frames=paged)
        with self.assertRaises(ValueError):
            j.pair(direct_run,paged_run)
        key = j.OPAQUE_SOURCE_ORDER
        frames[-1][key] = paged[-1][key] = 42
        self.assertTrue(j.pair(direct_run,paged_run)["passed"])
        paged[-1][key] = 54
        diff = j.pair(direct_run,paged_run)
        self.assertFalse(diff["passed"])
        self.assertEqual([r["passed"] for r in diff["frames"]], [True,True,False])
        self.assertEqual(diff["frames"][-1]["recordedOpaqueSourceOrderHashes"], [42,54])
        self.assertTrue(all(diff["frames"][-1]["matching"].values()))
        for report in (direct_run,paged_run):
            report["prefix"] = "joint09b"
            report["frames"][-1].pop(key)
        self.assertTrue(j.pair(direct_run,paged_run)["passed"])

    def test_arms_are_independent(self):
        for which, (pages,gi) in j.ROLES.items():
            args = j.arguments("vg64a", Path("capture/shot"),"gorge","dx12",which)
            self.assertEqual("--scene-gi" in args, gi)
            self.assertEqual("--virtual-geometry" in args, pages)
            self.assertEqual(args.count("--geometry-surfaces"),1)
            self.assertEqual(args[args.index("--render-budget-mib")+1],"4096")
            self.assertNotIn("--benchmark-frame-series",args)
            self.assertEqual(args[args.index("--capture-window")+1],"3")

    @staticmethod
    def lane(paged):
        return dict(renderPolicySelectedTier="Direct",renderPolicyExecutedTier="Direct",
                    renderPolicyTierFallbackReason="None",renderPolicyExecutionStatus="Completed",
                    gpuDrivenRequestedMode="ForceDisabled",gpuDrivenEnabled=False,
                    gpuDrivenOpaqueIndirectRequested=False,gpuDrivenOpaqueIndirectEligible=False,
                    gpuDrivenOpaqueIndirectSubmitted=False,gpuDrivenOpaqueIndirectBatchCount=0,
                    gpuDrivenOpaqueSubmittedSourcePacketCount=0,gpuDrivenOpaqueIndirectDrawUpperBound=0,
                    opaqueExecutionCompleted=True,opaqueInstancingExecutedPacketCount=424,
                    gpuDrivenOpaqueDirectDrawCount=424-int(paged),opaqueExecutedDrawCountAvailable=not paged,
                    opaqueExecutedDrawCount=0 if paged else 424)

    def test_fixed_blocks_are_not_visible_draws(self):
        d=self.lane(True)
        d.update(virtualGeometryRequested=True,virtualGeometryBatchCount=1,virtualGeometryCommandCount=600,
                 virtualGeometry={"submittedCommands":600}, virtualGeometryDiagnostic="")
        j.opaque_lane(d,424,True)
        for change in (dict(virtualGeometryBatchCount=True),dict(virtualGeometryBatchCount=0),
                       dict(virtualGeometryCommandCount=601),dict(opaqueExecutedDrawCount=1023),
                       dict(opaqueExecutedDrawCountAvailable=True),dict(gpuDrivenOpaqueDirectDrawCount=424),
                       dict(virtualGeometryRequested=False),dict(virtualGeometryDiagnostic="fallback")):
            with self.assertRaises(ValueError):
                j.opaque_lane({**d,**change},424,True)

    def test_pure_direct_stays_exclusive(self):
        d=self.lane(False)
        j.opaque_lane(d,424,False)
        for k in ("virtualGeometry","virtualGeometryBinding","virtualGeometryRequested"):
            with self.assertRaises(ValueError):
                j.opaque_lane({**d,k:None},424,False)

    def test_surface_identity_and_order(self):
        surfaces={k:str(i+1)*64 for i,k in enumerate(j.SURFACES)}
        surfaces.update(width=2560,height=1440,frameSequence=712,requestId=2)
        self.assertEqual(6,len(j.surfaces(dict(geometrySurfaces=surfaces),712,2)))
        for change in (dict(width=3840),dict(requestId=3),dict(frameSequence=711),
                       dict(velocity=surfaces["depth"]),dict(gBuffer1="0"*64),dict(other=True)):
            with self.assertRaises(ValueError):
                j.surfaces(dict(geometrySurfaces={**surfaces,**change}),712,2)

    def test_foreign_or_omitted_passes(self):
        cull,compact,copy=j.VIRTUAL
        original=["GBufferPass","CameraVelocityPass","ObjectVelocityPass",j.AUDIT]
        common=[cull,compact,original[0],copy,*original[1:]]
        j.graph_order({4:original},False)
        j.graph_order({4:common},True)
        for passes in ({4:[compact,cull,*common[2:]]},{4:common,13:[copy]},
                       {4:common[:-1],13:[j.AUDIT]},{4:common[1:]},{4:common+[compact]}):
            with self.assertRaises((ValueError,KeyError)):
                j.graph_order(passes,True)

    def test_binding_matches_selection_and_presented_material(self):
        spec=dict(meshIndex=211,modelDigest="a"*64,meshDigest="b"*64,directoryDigest="c"*64)
        identity={k:i+1 for i,k in enumerate(j.FROZEN)}
        common=dict(frameSequence=712,requestId=2,**identity)
        selected=dict(**common,**spec,visibleLeaves=2,nonEmptyCommands=2,visibleTriangles=3,submittedCommands=4)
        material=dict(materialSlot=3,materialGeneration=1,contentRevision=5,descriptorRevision=7,descriptorContentKey=100)
        matrix = [0x3f800000 if i%5==0 else 0 for i in range(16)]
        b=dict(**common,**material,meshSlot=18,meshGeneration=1,meshSourceRevision=5,
               **{k:matrix for k in j.TRANSFORM_KEYS})
        reported=dict(**material,frameSequence=712,presentationSequence=712,fallbackUsed=False,
                      shadingModel=0,surfacePathEligibility="DeferredOpaque")
        call=lambda binding,m: j.binding_for(dict(virtualGeometry=selected,virtualGeometryBinding=binding),
                                             spec,712,2,[m])
        self.assertEqual(call(b,reported)[0],selected)
        for change in (dict(frameSequence=713),dict(requestId=1),dict(streamGeneration=55),dict(objectId=44),
                       dict(localToClipBits=[0]*15),dict(localToClipBits=[0]*16),dict(localToClipBits=[0x7fc00001]*16),dict(materialSlot=99),
                       dict(meshGeneration=0),dict(descriptorRevision=True),
                       dict(worldMatrixBits=[0]*16),dict(viewProjectionBits=matrix[:-1])):
            with self.assertRaises(ValueError):
                call({**b,**change},reported)
        for change in (dict(fallbackUsed=True),dict(shadingModel=1),dict(contentRevision=2),
                       dict(presentationSequence=713)):
            with self.assertRaises(ValueError):
                call(b,{**reported,**change})
        selected["visibleTriangles"]=0
        with self.assertRaises(ValueError):
            call(b,reported)

    def test_shader_inventory_requires_exact_extensions(self):
        def program(name):
            return dict(asset="Geometry/VirtualGeometry.hlsl",entry=name,export=name,defines=[],target="cs_6_0",
                        codeSha256=("2" if name=="CSCullLeaves" else "1")*64,permutationSha256="b"*64,
                        keySha256="d"*64,reflectionSha256="c"*64,runtimeIdentity="f"*64)
        before={str(i):program("CSMain") for i in range(170)}
        after={**before,"x":program("CSCullLeaves"),"y":program("CSCompactTriangles")}
        self.assertEqual(2,len(j.check_inventory(before,after)))
        for change in ({"x":program("CSMain")},{"x":program("CSCompactTriangles")},
                       {"2":{**before["2"],"runtimeIdentity":"e"*64}}):
            with self.assertRaises(ValueError):
                j.check_inventory(before,{**after,**change})

    def test_strict_command_and_scene_selection(self):
        import sys
        key,fields=j.command_arguments("vg64a","prepare")
        executable=Path(sys.executable).as_posix()
        command=f"& '{executable}' -B -X utf8 Tests/RenderQuality/VirtualGeometry/Delivery/joint_run.py "+" ".join(fields)
        spec=dict(id=key,required=True,command=command,expectedArtifact=fields[-1])
        db={"features":[dict(id="gfx-24",verification=[spec])]}
        self.assertEqual(j.registered_task(db,"vg64a","prepare",actual=fields),key)
        for k in ("214","239","gallery56d"):
            with self.assertRaises(ValueError):
                j.registered_task(db,"vg64a","prepare",actual=["other" if t==k else t for t in fields])
        spec["required"]=False
        with self.assertRaises(ValueError):
            j.registered_task(db,"vg64a","prepare",actual=fields)

    def test_source_switch_invalidates_cross_transport(self):
        same={k:1 for k in ("tick","request","jitter","camera","direct","directionalDraws","localDraws",
                            "velocityDraws","transparentOrderHash")}
        same["surfaces"]={k:k for k in j.SURFACES}
        same["binding"]={k:17 for k in (*j.MATERIAL_KEYS,"meshContentRevision","streamGeneration",*j.TRANSFORM_KEYS)}
        same["geometry"]={k:1 for k in ("meshIndex","materialId","objectId","meshAssetId","materialAssetId",
            "sourceTriangles","vertexCount","submittedCommands","modelDigest","meshDigest","directoryDigest",
            "visibilityDigest","commandDigest","indexDigest")}
        self.assertTrue(j.cross_transport(same,same,True)["passed"])
        for group,key in (("surfaces","velocity"),("binding","localToClipBits"),("binding","worldMatrixBits"),
                          ("binding","viewProjectionBits"),("geometry","objectId"),
                          ("geometry","materialAssetId")):
            changed={**same,group:{**same[group],key:99}}
            self.assertFalse(j.cross_transport(same,changed,True)["passed"])
        local={**same,"binding":{**same["binding"],"materialSlot":99}}
        report=j.cross_transport(same,local,True)
        self.assertTrue(report["passed"])
        self.assertEqual(report["localDifferences"],["materialSlot"])

    def test_material_changes_are_not_permitted_within_a_window(self):
        geometry={k:1 for k in j.FROZEN}
        binding={k:1 for k in j.MATERIAL_KEYS}
        before = j.frozen_binding(geometry,binding)
        for k in j.MATERIAL_KEYS:
            self.assertNotEqual(before,j.frozen_binding(geometry,{**binding,k:2}))

    def test_page_activity_cannot_admit_a_stale_or_retained_cpu_copy(self):
        geometry = dict(meshAssetId=1512,streamGeneration=2,meshIndex=239,firstPage=389,pageCount=29,
                        meshContentRevision=72)
        binding = dict(meshSlot=19,meshGeneration=2,meshSourceRevision=5)
        def check(value):
            return j.page_publication(geometry,binding,value,3,4)
        activity = dict(assetId=1512,sourceRevision=5,streamGeneration=2,epoch=3,meshIndex=239,
                        firstPage=389,pageCount=29,waitTicks=9,submitted=29,published=29,
                        meshSlot=19,meshGeneration=2,committedContentRevision=72,
                        evicted=29,inFlight=0,residentPages=0)
        self.assertEqual(activity, check(activity))
        for key in activity:
            with self.assertRaises(ValueError):
                check({**activity,key:True})
        for key in ("assetId","streamGeneration","meshIndex","firstPage","pageCount","submitted","published",
                    "evicted","inFlight","residentPages","meshSlot","meshGeneration","sourceRevision",
                    "committedContentRevision","epoch"):
            with self.assertRaises(ValueError):
                check({**activity,key:activity[key]+1})
        for retries in (0,1,120):
            self.assertEqual(check({**activity,"enqueueRetries":retries})["enqueueRetries"],retries)
        for invalid in (-1,True,121):
            with self.assertRaises(ValueError):
                check({**activity,"enqueueRetries":invalid})
        for ticks in (1,8,121):
            with self.assertRaises(ValueError):
                check({**activity,"waitTicks":ticks})

    def test_no_gi_means_no_transport(self):
        self.assertIsNone(j.gi_frame({},5,False))
        with self.assertRaises(ValueError):
            j.gi_frame({"sceneGI":{}},5,False)


if __name__=="__main__":
    unittest.main()
