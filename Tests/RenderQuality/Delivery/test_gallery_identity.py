"""Negative controls for the two exact station manifest versions."""
import copy
import unittest
from unittest.mock import patch

import gallery_identity as identity


class GalleryIdentity(unittest.TestCase):
    def setUp(self):
        self.old = dict(schemaVersion=2,samples=[dict(id="bistro-showcase",captureTicks=[24,120]),
             dict(id="authored-living-room",captureTicks=[120,360]),
             dict(id=identity.NORTH,captureTicks=[120,360,480,900],fixedTime=dict(deterministicSeed=17),
                  cameraBookmarks=[dict(id="hero",exposure=1)],cookedAssetIds=["asset"]),
             dict(id="another",captureTicks=[120])])
        self.gorge = dict(samples=[dict(id=identity.GORGE,captureTicks=[120],cameraBookmarks=[dict(id="hero")])])
        self.new = copy.deepcopy(self.old)
        self.new["samples"][0]["captureTicks"] = [24,120,420,620]
        self.new["samples"][2]["captureTicks"] = [120,360,401,480,551,900]
        self.new["samples"].insert(3,copy.deepcopy(self.gorge["samples"][0]))

    def test_transition_keeps_legacy_data_and_exact_new_schedule(self):
        saved = copy.deepcopy(self.old)
        result = identity.verify_changes(self.old,self.new,self.gorge)
        self.assertEqual(self.old,saved)
        self.assertEqual(result["extendedTicks"][identity.NORTH],[401,551])
        self.assertEqual(identity.hero_name("gallery56"),"gallery56-hero-r2")
        self.assertEqual(identity.hero_name("transport04"),"transport04-hero")

    def test_no_arbitrary_compatibility(self):
        for change in (lambda s:s[0]["captureTicks"].append(720),
                       lambda s:s[2]["fixedTime"].update(deterministicSeed=18),
                       lambda s:s[2]["cameraBookmarks"][0].update(exposure=True),
                       lambda s:s[2]["cookedAssetIds"].append("changed"),
                       lambda s:s[3].update(captureTicks=[120,121]),
                       lambda s:s[2]["captureTicks"].remove(120),lambda s:s.reverse(),
                       lambda s:s.append(s[0]),lambda s:s[-1].update(unknown=True)):
            data = copy.deepcopy(self.new)
            change(data["samples"])
            with self.assertRaises(ValueError):
                identity.verify_changes(self.old,data,self.gorge)

    def test_restored_host_and_all_scene_files_are_exact(self):
        assets = {str(i) for i in range(8)}
        older = {str(i):str(i) for i in range(307)}
        older["3"] = identity.OLD
        new = {str(i):str(i) for i in range(353)}
        new["3"] = identity.NEW
        self.assertEqual(len(identity.seal(older,new,new,"3",assets)),8)
        for old,restored,candidate in ((older,new,dict(new,shader="x")),(older,new,{**new,"20":"other"}),
                 (older,{**new,"3":"unknown"},new),({**older,"0":"x"},new,new),
                 ({**older,"3":identity.NEW},new,new)):
            with self.assertRaises(ValueError):
                identity.seal(old,restored,candidate,"3",assets)

    def test_pair_keys_do_not_relax_earlier_or_native_clock_launches(self):
        import cinematic_uhd as uhd
        import profile_stability as stable
        for api in ("dx12","vulkan"):
            scene = "rainfall-gorge"
            run = uhd.pair_study("gallery56",api)
            self.assertEqual(run,"gallery56-uhd-pair-"+api)
            self.assertIn(" -ReadyTimeoutMs 1200000 -SceneGISamples 2",uhd.command(run,api,True))
            with self.assertRaises(ValueError):
                uhd.command(run,api,False)
            for role in ("spp1","spp4"):
                label = "gallery56-uhd-"+role+"-"+api
                self.assertEqual(uhd.launch_deadline(scene,label,api),1200000)
                self.assertIn(" -ReadyTimeoutMs 1200000 -SceneGISamples "+role[-1],
                              stable.command(label,api,int(role[-1]),False))
                self.assertEqual(uhd.launch_deadline(scene,label+"-old",api),120000)
            for label in ("gallery56-history-"+api,"gallery56-uhd-"+api,"gallery56-cost-uhd-gorge-"+api):
                self.assertEqual(uhd.launch_deadline(scene,label,api),120000)
                self.assertNotIn(" -ReadyTimeoutMs",uhd.command(label,api,True))
        self.assertEqual(uhd.pair_study("another","dx12"),"another-uhd-dx12")

    def test_legacy_has_no_redirect(self):
        with patch.object(identity.history,"registered_matrix",return_value=("original","pin")) as read:
            self.assertEqual(identity.selected({},"old"),("original","pin"))
            read.assert_called_once_with(identity.LAB/"matrix.json",{})

    def test_mismatched_proof_command_cannot_open_a_file(self):
        item = dict(id="label",required=True,command="command",expectedArtifact="build/id.json")
        proof = dict(verificationId="label",command="another",artifact=item["expectedArtifact"],result="passed",exitCode=0)
        ledger = dict(features=[dict(id="gfx-24",verification=[item],evidence=[proof])])
        with patch.object(identity,"checked_bytes") as read:
            with self.assertRaises(ValueError):
                identity.locked(ledger,"label",identity.scene.ROOT/item["expectedArtifact"],"command")
            read.assert_not_called()

    def test_repaired_catalog_is_bound_to_both_generation_receipts(self):
        exe = identity.scene.EXE.relative_to(identity.scene.BUILD).as_posix()
        assets = {f"Samples/a{i}":"a"*64 for i in range(8)}
        old = {exe:"b"*64, **assets, **{f"Tests/x{i}":"c"*64 for i in range(344)}}
        new = {**old, exe:"d"*64}
        pins = {"gallery56":"1"*64, "gallery56b":"2"*64}
        pair = dict(schema="RVX.GalleryHostPair.v1", prefix="gallery56b", baseline="gallery56",
                    programsEqual=True, manifestsEqual=True, passed=True, evidenceComplete=True, errors=[],
                    visualApproval=False, performanceQualification=False, archives={
                        "gallery56":dict(hostSha256=old[exe], archiveSha256=pins["gallery56"]),
                        "gallery56b":dict(hostSha256=new[exe], archiveSha256=pins["gallery56b"])})
        self.assertEqual(identity.bind_repaired(old,new,assets,pair,pins),
                         dict(gallery56=old[exe], gallery56b=new[exe]))
        for replacement in (old, {**new,"Samples/a2":"e"*64}, {**new,"extra":"a"*64},
                            {k:v for k,v in new.items() if k!="Tests/x2"}):
            with self.assertRaises(ValueError):
                identity.bind_repaired(old,replacement,assets,pair,pins)
        for field,value in (("prefix","gallery56"),("baseline","transport04"),("programsEqual",False),
                            ("manifestsEqual",False),("evidenceComplete",False),("passed",1),("errors",["bad"])):
            with self.assertRaises(ValueError):
                identity.bind_repaired(old,new,assets,{**pair,field:value},pins)
        for generation in pins:
            for field in ("archiveSha256","hostSha256"):
                wrong = copy.deepcopy(pair)
                wrong["archives"][generation][field] = "f"*64
                with self.assertRaises(ValueError):
                    identity.bind_repaired(old,new,assets,wrong,pins)

    def test_repaired_release_cannot_reuse_legacy_catalog_proof(self):
        self.assertEqual(identity.hero_name("gallery56b"),"gallery56b-hero-r2")
        self.assertEqual(identity.proof_label("gallery56b"),"gallery56b-identity")
        self.assertEqual(identity.proof_label("gallery56"),identity.LABEL)
        self.assertEqual(identity.proof_command("gallery56b"), identity.PROGRAM+
            "gallery_identity.py --prefix gallery56b --output build/RVXBatch01/gallery56b-identity.json")
        report = dict(prefix="gallery56b",baselineSha256="a"*64)
        with patch.object(identity,"repaired",return_value=({"x":2},report)), \
             patch.object(identity,"locked",return_value=(report,"pin")) as locked:
            self.assertEqual(identity.selected({},"gallery56b"),({"x":2},"a"*64))
            locked.assert_called_once_with({}, "gallery56b-identity", identity.LAB/"gallery56b-identity.json",
                                           identity.proof_command("gallery56b"))
            locked.return_value = ({**report,"prefix":"gallery56"},"other")
            with self.assertRaises(ValueError):
                identity.selected({},"gallery56b")
        for unknown in ("gallery56b-old","gallery56bb","gallery56a"):
            with self.assertRaises(ValueError):
                identity.proof_label(unknown)

    def test_banded_catalog_requires_all_three_real_generations(self):
        exe = identity.scene.EXE.relative_to(identity.scene.BUILD).as_posix()
        assets = {f"Samples/a{i}":"a"*64 for i in range(8)}
        old, prepared, current = identity.PREFIX,identity.REPAIRED,identity.BANDED
        hosts = {old:"b"*64, prepared:"c"*64, current:"d"*64}
        pins = {old:"1"*64, prepared:"2"*64, current:"3"*64}
        files = {exe:hosts[current], **assets, **{f"Tests/b{i}":"e"*64 for i in range(344)}}
        prior = dict(catalogFiles=assets, hosts={old:hosts[old],prepared:hosts[prepared]},
                     archives={old:pins[old],prepared:pins[prepared]}, hostPairSha256="4"*64)
        archives = {name:dict(hostSha256=sha, archiveSha256=pins[name], inputCount=353)
                    for name,sha in hosts.items()}
        archives[current]["programsSha256"] = "5"*64
        pair = dict(schema="RVX.GalleryHostPair.v2", prefix=current, baseline=old, archives=archives,
                    catalogFiles=assets, priorHostPairSha256=prior["hostPairSha256"], bandProgramsSha256="5"*64,
                    manifestsEqual=True, programsEqual=False, evidenceComplete=True, passed=True, errors=[],
                    visualApproval=False, performanceQualification=False)
        self.assertEqual(identity.bind_banded(files,prior,pair,pins[current]),hosts)
        for changed in ({**pair,"priorHostPairSha256":"f"*64}, {**pair,"bandProgramsSha256":"f"*64},
                        {**pair,"programsEqual":True}, {**pair,"prefix":prepared}):
            with self.assertRaises(ValueError):
                identity.bind_banded(files,prior,changed,pins[current])
        for name in hosts:
            changed = copy.deepcopy(pair)
            changed["archives"][name]["archiveSha256"] = "f"*64
            with self.assertRaises(ValueError):
                identity.bind_banded(files,prior,changed,pins[current])
        for changed in ({**files,exe:hosts[prepared]}, {**files,"Samples/a0":"f"*64}):
            with self.assertRaises(ValueError):
                identity.bind_banded(changed,prior,pair,pins[current])

    def test_banded_catalog_reader_rejects_earlier_proof(self):
        self.assertEqual(identity.hero_name("gallery56c"),"gallery56c-hero-r2")
        self.assertEqual(identity.proof_label("gallery56c"),"gallery56c-identity")
        report = dict(prefix="gallery56c",baselineSha256="c"*64)
        with patch.object(identity,"banded",return_value=({"c":3},report)), \
             patch.object(identity,"locked",return_value=(report,"pin")) as locked:
            self.assertEqual(identity.selected({},"gallery56c"),({"c":3},"c"*64))
            locked.assert_called_once_with({}, "gallery56c-identity", identity.LAB/"gallery56c-identity.json",
                                           identity.proof_command("gallery56c"))
            locked.return_value = ({**report,"prefix":"gallery56b"},"other")
            with self.assertRaises(ValueError):
                identity.selected({},"gallery56c")
        with self.assertRaises(ValueError):
            identity.proof_label("gallery56c-retry")

    def test_recovered_inventory_accepts_only_its_new_executable(self):
        exe = identity.scene.EXE.relative_to(identity.scene.BUILD).as_posix()
        old_hosts = {identity.PREFIX:"a"*64,identity.REPAIRED:"b"*64,identity.BANDED:"c"*64}
        pins = {name:str(i)*64 for i,name in enumerate(identity.RELEASES,1)}
        assets = {f"Samples/a{i}":"f"*64 for i in range(8)}
        shader_files = {f"Tests/b{i}":"e"*64 for i in range(344)}
        before = {exe:old_hosts[identity.BANDED],**assets,**shader_files}
        after = dict(before,**{exe:"d"*64})
        prior = dict(catalogFiles=assets,hosts=old_hosts,archives={key:pins[key] for key in old_hosts})
        all_hosts = dict(old_hosts,**{identity.RECOVERED:"d"*64})
        pair = dict(schema="RVX.GalleryHostPair.v3",prefix=identity.RECOVERED,baseline=identity.BANDED,
                    archives={key:dict(hostSha256=host,archiveSha256=pins[key],inputCount=353)
                              for key,host in all_hosts.items()},
                    platforms={"DX12":{},"Vulkan":{}},catalogFiles=assets,manifestsEqual=True,
                    programsEqual=True,evidenceComplete=True,passed=True,errors=[],
                    visualApproval=False,performanceQualification=False)
        pin = pins[identity.RECOVERED]
        self.assertEqual(identity.bind_recovered(before,after,prior,pair,pin),all_hosts)
        for invalid in (before,dict(after,**{exe:old_hosts[identity.REPAIRED]}),
                        dict(after,**{"Samples/a0":"0"*64}),dict(after,**{"Tests/b0":"0"*64})):
            with self.assertRaises(ValueError):
                identity.bind_recovered(before,invalid,prior,pair,pin)
        for change in (dict(prefix=identity.BANDED),dict(baseline=identity.REPAIRED),dict(programsEqual=False),
                       dict(platforms={"Vulkan":{}})):
            with self.assertRaises(ValueError):
                identity.bind_recovered(before,after,prior,dict(pair,**change),pin)
        stale = copy.deepcopy(pair)
        stale["archives"][identity.RECOVERED]["archiveSha256"] = pins[identity.BANDED]
        with self.assertRaises(ValueError):
            identity.bind_recovered(before,after,prior,stale,pin)

    def test_recovered_sources_reject_c_generation(self):
        self.assertEqual(identity.hero_name("gallery56d"),"gallery56d-hero-r2")
        self.assertEqual(identity.proof_label("gallery56d"),"gallery56d-identity")
        report = dict(prefix="gallery56d",baselineSha256="c"*64)
        with patch.object(identity,"recovered",return_value=({"d":4},report)), \
             patch.object(identity,"locked",return_value=(report,"pin")) as locked:
            self.assertEqual(identity.selected({},"gallery56d"),({"d":4},"c"*64))
            locked.assert_called_once_with({},"gallery56d-identity",identity.LAB/"gallery56d-identity.json",
                                         identity.proof_command("gallery56d"))
            locked.return_value = (dict(report,prefix="gallery56c"),"earlier")
            with self.assertRaises(ValueError):
                identity.selected({},"gallery56d")

    def test_repaired_clock_rejects_second_round_identity_drift(self):
        from datetime import datetime, timedelta
        from pathlib import Path
        import cinematic_cost as audit

        name, api, size = "authored-living-room", "dx12", "qhd"
        summary = dict(runId="gallery56b-cost-qhd-room-dx12", sourceCommit="a"*40)
        product = dict(inventory="b"*64, fixture="c"*64)
        root = Path("bench")
        bindings = {}
        rows = [dict(gpu=dict(timestampFrequency=1000, timestampValidBits=32))]
        fp = dict(sampleRevision="rev", engineBuild="build", device="gpu",
                  renderConfiguration="deferred|direct", assetSet="assets", platform="Windows")
        times = dict(totalPresentIntervalNs=100, firstSourceFrame=61, lastSourceFrame=360,
                     memoryQuerySupported=True)
        final = dict(lightContentKey=1, profileHash=2, meshBindings=3)
        log = (f"Selected GPU: {audit.matrix.GPU}\n"
               "WindowSubsystem initialized: 2560x1440\nDX12 SwapChain created: 2560x1440\n"
               "RenderContext: Created swap chain 2560x1440\nSceneRenderer: Created depth buffer 2560x1440\n"
               "=== RenderVerseX Engine Shutdown Complete ===\nRenderVerseX Logger Shutdown\n").encode()
        start = datetime(2026, 1, 1)

        def record(pair, shader_root):
            run = dict(scene=name, backend=api, pair=pair, artifacts=f"pair-{pair}",
                       evidenceSha256=dict.fromkeys(audit.cost.FILES, "d"*64))
            # Keep the fingerprint, asset and device checks equal. Only the
            # complete identity from read_run can distinguish the shader roots.
            group = (tuple(fp.values()), "Direct", shader_root, ["--scene-gi", "lit"], "asset")
            report = dict(assessment=dict(enabled=True, reportPath=str(root/run["artifacts"]/"assessment.json")))
            files = [dict(processStartedAtUtc="start", processExitedAtUtc="end"), report, {},
                     dict(rows=rows, surfaceGeneration=1)]
            with patch.object(audit.TAILS, "read_run", return_value=(str(pair), group, rows)), \
                 patch.object(Path, "iterdir", return_value=[Path(k) for k in audit.cost.FILES]), \
                 patch.object(audit.cost, "proof_files"), \
                 patch.object(audit.TAILS, "read_artifact", side_effect=files), \
                 patch.object(audit, "check_launch", return_value=(start, start+timedelta(seconds=1))), \
                 patch.object(audit, "fingerprint", return_value=(fp, "asset")), \
                 patch.object(audit, "checked_bytes", side_effect=[log, b""]), \
                 patch.object(audit, "measure", return_value=times), \
                 patch.object(audit, "endpoint", return_value=final), \
                 patch.object(audit.cost, "path_messages", return_value=dict(reportedTruncations=0)):
                audit.record(root, summary, run, product, size, bindings)
            return group

        expected = record(1, "shaders-A")
        with self.assertRaisesRegex(ValueError, "Unstable benchmark identity"):
            record(2, "shaders-B")
        self.assertEqual(bindings[size, api, name], expected)
        self.assertEqual(record(2, "shaders-A"), expected)

    def test_repaired_hero_roles_commands_and_deadlines(self):
        import cinematic_uhd as uhd
        import profile_stability as stable
        self.assertEqual(identity.hero_runs("gallery56b"), [
            "gallery56b-capture-realtime-dx12", "gallery56b-capture-realtime-vulkan",
            "gallery56b-capture-cinematic-dx12", "gallery56b-capture-cinematic-vulkan"])
        for api in ("dx12","vulkan"):
            hero = "gallery56b-capture-cinematic-"+api
            self.assertEqual(uhd.hero_command(hero,api,"lit"),uhd.command(hero,api,False))
            realtime = "gallery56b-capture-realtime-"+api
            self.assertTrue(uhd.hero_command(realtime,api,"diffuse").endswith(" -SceneGI diffuse -SceneGISamples 1"))
            with self.assertRaises(ValueError):
                uhd.hero_command(realtime,api,"lit")
            self.assertEqual(uhd.pair_study("gallery56b",api),"gallery56b-uhd-pair-"+api)
            for role,spp in (("pair",2),("spp1",1),("spp4",4)):
                run = "gallery56b-uhd-"+role+"-"+api
                command = stable.command(run,api,spp,False)
                self.assertTrue(command.endswith(f" -ReadyTimeoutMs 1200000 -SceneGISamples {spp}"))
                with self.assertRaises(ValueError):
                    uhd.command(run,api,False)
                for name in uhd.SCENES:
                    self.assertEqual(uhd.launch_deadline(name,run,api),1200000)
                self.assertFalse(uhd.long_capture(run,"dx12" if api=="vulkan" else "vulkan"))
                self.assertFalse(uhd.long_capture(run+"-retry",api))
            for name in uhd.SCENES:
                for label in (hero,realtime,"gallery56b-history-"+api,"gallery56b-uhd-"+api,
                              "gallery56b-cost-uhd-gorge-"+api,"gallery56b-uhd-spp2-"+api):
                    self.assertEqual(uhd.launch_deadline(name,label,api),
                                     1200000 if name=="bistro-showcase" else 120000)
        identity.check_ordinary_log("normal log")
        with self.assertRaises(ValueError):
            identity.check_ordinary_log("RVX_GI_LOBE_BOUNDS frame=17")


if __name__=="__main__":
    unittest.main()
