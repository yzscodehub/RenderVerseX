"""Offline, fail-closed controls for the standalone package verifier."""
from pathlib import Path
import json
import os
import tempfile
import unittest
from unittest.mock import patch

import numpy as np

import verify_scene_migration as check


class Migration(unittest.TestCase):
    def test_manifest_host_selects_its_own_archive_and_prepare(self):
        old_prefix, new_prefix = check.joint.QUALIFICATION_PREFIX, check.QUALIFICATION_PREFIX
        old_host, new_host, commit = "1"*64, "2"*64, "3"*40
        old_archive, new_archive, old_prepare, new_prepare = ("4"*64, "5"*64, "6"*64, "7"*64)
        import cooker_receipts
        old_files = {"asset/"+str(i):"a"*64 for i in range(354)}
        proof_keys = [cooker_receipts.FIXTURES+api+".sha256" for api in ("DX12","Vulkan")]
        old_files.update(dict.fromkeys(proof_keys, "b"*64))
        old_files[check.HOST_INPUT] = old_host
        new_files = dict(old_files)
        new_files[check.HOST_INPUT] = new_host
        new_files.update(dict.fromkeys(proof_keys, "c"*64))
        archives = {old_prefix:(old_files,old_archive), new_prefix:(new_files,new_archive)}
        records = {
            check.joint.preparation_label(prefix):dict(schema="RVX.JointSceneInputs.v1",prefix=prefix,reference="gallery56d",
                                   indexSha256=index,host=host,commit=commit,finalExactPerBackend=172,
                                   passed=True,errors=[],evidenceComplete=True,
                                   cases=dict.fromkeys(check.joint.SELECTION,{}))
            for prefix,index,host in ((old_prefix,old_archive,old_host),(new_prefix,new_archive,new_host))
        }
        records[new_prefix+"-prepare-r2"].update(priorArchiveSha256=old_archive,priorExecutableSha256=old_host)
        pins = {old_prefix+"-prepare":old_prepare,new_prefix+"-prepare-r2":new_prepare}
        def verify_files(before, after, exe):
            cooker_receipts.check_files(before,after,exe)
            return {"verified":"two publications"}
        records[new_prefix+"-prepare-r2"]["cookerPublications"] = verify_files(old_files,new_files,check.HOST_INPUT)
        with patch.object(cooker_receipts,"verify",side_effect=verify_files), \
             patch.object(check,"qualification_archive",side_effect=lambda _,prefix: archives[prefix]) as archive, \
             patch.object(check.joint,"registered_task") as command, \
             patch.object(check.joint,"load_evidence",side_effect=lambda _,key,_path: records[key]), \
             patch.object(check.history,"registered_hash",side_effect=lambda _,_ledger,key: pins[key]), \
             patch("media_programs.validate_final"):
            self.assertEqual(check.qualified_inputs({},old_host,commit),
                             (old_files,records[old_prefix+"-prepare"],
                              dict(archiveSha256=old_archive,prepareSha256=old_prepare)))
            archive.assert_called_once_with({},old_prefix)
            command.assert_called_once_with({},old_prefix,"prepare")
            self.assertEqual(check.qualified_inputs({},new_host,commit),
                             (new_files,records[new_prefix+"-prepare-r2"],
                              dict(archiveSha256=new_archive,prepareSha256=new_prepare,qualificationPrefix=new_prefix)))
            with self.assertRaisesRegex(ValueError,"outside the qualified releases"):
                check.qualified_inputs({},"f"*64,commit)
            records[new_prefix+"-prepare-r2"]["indexSha256"] = old_archive
            with self.assertRaisesRegex(ValueError,"Unexpected indexSha256"):
                check.qualified_inputs({},new_host,commit)
            records[new_prefix+"-prepare-r2"]["indexSha256"] = new_archive
            records[new_prefix+"-prepare-r2"]["priorExecutableSha256"] = new_host
            with self.assertRaisesRegex(ValueError,"Unexpected priorExecutableSha256"):
                check.qualified_inputs({},new_host,commit)
            new_files["asset/0"] = "b"*64
            with self.assertRaisesRegex(ValueError,"changed a shader"):
                check.qualified_inputs({},new_host,commit)

    def test_release_generation_tracks_make_and_campaign(self):
        ordered = dict(qualificationPrefix=check.QUALIFICATION_PREFIX)
        check.check_make_release({},"ship09-make-room-r2")
        check.check_make_release(ordered,"ship09-make-room-r3")
        for mode in ("ship","origin","launch"):
            check.check_campaign_release({},mode+"09r2")
            check.check_campaign_release(ordered,mode+"09r3")
            with self.assertRaises(ValueError):
                check.check_campaign_release({},mode+"09r3")
            with self.assertRaises(ValueError):
                check.check_campaign_release(ordered,mode+"09r2")
        with self.assertRaises(ValueError):
            check.check_make_release({},"ship09-make-room-r3")
        with self.assertRaises(ValueError):
            check.check_make_release(ordered,"ship09-make-room-r2")

    def test_qualified_order_uses_native_widths_and_counts_a_page_source_once(self):
        ordered = dict(qualificationPrefix=check.QUALIFICATION_PREFIX)
        fields = {check.OPAQUE_SOURCE_ORDER:(1<<64)-1,check.COOKED_ORDER_PACKETS:3}
        diagnostics = dict(fields,gpuDrivenOpaqueDirectDrawCount=2)
        self.assertEqual(check.opaque_source_order(diagnostics,ordered,"gorge"),fields)
        self.assertEqual(check.opaque_source_order({},{},"gorge"),{})
        for tag,product in (("room",ordered),("gorge",{})):
            with self.assertRaises(ValueError):
                check.opaque_source_order(diagnostics,product,tag)
        for key,invalid in ((check.OPAQUE_SOURCE_ORDER,(0,-1,1<<64,True,"1")),
                            (check.COOKED_ORDER_PACKETS,(0,-1,4,1<<32,True,"2"))):
            missing = {k:v for k,v in diagnostics.items() if k != key}
            with self.assertRaises(ValueError):
                check.opaque_source_order(missing,ordered,"gorge")
            for value in invalid:
                with self.subTest(key=key,value=value), self.assertRaises(ValueError):
                    check.opaque_source_order(dict(diagnostics,**{key:value}),ordered,"gorge")

    def test_all_24_invocations_are_independent_and_limited(self):
        base = check.BASE.parent/"Standalone packs"
        keys = set()
        for tag,name in check.TAGS.items():
            for profile,(style,mode,spp,width,height) in check.TARGETS.items():
                for api,folder in check.BACKENDS.items():
                    key = check.case_id("ship09r1",tag,profile,api)
                    keys.add(key)
                    site = base/name
                    active = tag in {"bistro","gorge"}
                    limits = {"qhd":4096, "uhd":6144} if active else None
                    args = check.arguments(site,tag,profile,api,base/key/"frame",policy=limits)
                    def value(option):
                        self.assertEqual(args.count(option),1)
                        return args[args.index(option)+1]
                    for option,expected in {"--sample":name,"--backend":api,"--view":"hero",
                            "--cooked-shader-root":str(site/"Shaders"/folder),
                            "--scene-gi":mode,"--scene-gi-samples":str(spp),"--showcase-profile":style,
                            "--width":str(width),"--height":str(height),"--capture-tick":"120",
                            "--frames":"120","--ready-max-frames":"2400","--ready-timeout-ms":"1200000"}.items():
                        self.assertEqual(value(option),expected)
                    self.assertEqual("--virtual-geometry" in args,tag in {"bistro","gorge"})
                    if active:
                        self.assertEqual(value("--render-budget-mib"), "4096" if width==2560 else "6144")
                        old = check.arguments(site,tag,profile,api,base/key/"frame",policy={"qhd":4096,"uhd":4096})
                        self.assertEqual(old[old.index("--render-budget-mib")+1],"4096")
                    else:
                        self.assertNotIn("--render-budget-mib",args)
                    self.assertEqual("--geometry-surfaces" in args,tag in {"bistro","gorge"} and width==2560)
                    for flag in ("--validation","--diagnostics","--wait-ready","--smoke"):
                        self.assertEqual(args.count(flag),1)
                    for flag in ("--asset-root","--catalog","--framework-assessment","--display-study"):
                        self.assertNotIn(flag,args)
                    text = check.command(check.make_arguments("ship09r1",tag,profile,api,site,"2"*64,
                                                             "ship09-make-"+tag))
                    self.assertIn(" --package '"+site.as_posix()+"' ",text)
        self.assertEqual(len(keys),24)

    def test_paged_packages_require_matching_limits_and_release_every_lease(self):
        from copy import deepcopy
        mib = {"qhd":4096,"uhd":6144}
        frame = dict(schemaVersion=1,enabled=True,epoch=1,activeLeases=2,peakDevice=512,
                     poolRequirementBytes=256,poolEstimatedBytes=0,
                     byClass={k:dict.fromkeys(check.budget.METRICS,0) for k in check.budget.CLASSES},
                     limits=dict.fromkeys(check.budget.LIMITS,6144<<20),
                     used=dict.fromkeys(check.budget.METRICS,0),**dict.fromkeys(check.budget.COUNTERS,0))
        for tag in ("geometry","lighting"):
            frame["byClass"][tag]["resident"] = 256
        frame["used"]["resident"] = 512
        frame["peak"] = frame["used"].copy()
        end = deepcopy(frame)
        end["poolRequirementBytes"] = end["used"]["resident"] = end["activeLeases"] = 0
        for values in end["byClass"].values():
            values["resident"] = 0
        tables = dict.fromkeys(check.budget.TABLE_CHARGES,0)
        tables["residentBytes"] = 128
        ok = dict(workBudget=frame, shutdownWorkBudget=end, gpuSceneBudget=tables, gpuSceneAllocationBytes=128)
        self.assertEqual(check.verify_limits(ok,"bistro",3840,mib)["finalPeak"],512)
        self.assertIsNone(check.verify_limits({},"room",3840,None))
        for label,width,policy in (("room",3840,None),("bistro",2560,mib),("bistro",3840,None),
                                   ("bistro",3840,{"qhd":4096,"uhd":6144.0}),
                                   ("bistro",3840,{"qhd":4096,"uhd":8192})):
            with self.assertRaises(ValueError):
                check.verify_limits(ok,label,width,policy)
        for group,field,n in (("workBudget","poolRejections",1),("shutdownWorkBudget","deniedUploads",1),
                              ("shutdownWorkBudget","activeLeases",1),("shutdownWorkBudget","epoch",2),
                              ("shutdownWorkBudget","peakDevice",511),("workBudget","peakDevice",6144*2**20+1)):
            bad = deepcopy(ok)
            bad[group][field] = n
            with self.subTest(field=field), self.assertRaises(ValueError):
                check.verify_limits(bad,"gorge",3840,mib)
        for name,value in (("rejections",1),("residentBytes",64),("residentBytes",257),
                           ("stagingBytes",1),("estimatedResidentBytes",129),("estimatedStagingBytes",1)):
            bad = dict(ok, gpuSceneBudget=dict(tables, **{name:value}))
            with self.subTest(name=name,value=value), self.assertRaises(ValueError):
                check.verify_limits(bad,"gorge",3840,mib)
        with self.assertRaises(ValueError):
            check.verify_limits(dict(ok,shutdownWorkBudget=frame),"bistro",3840,mib)

    def test_deny_redirected_or_unpinned_execution(self):
        settings = ["ship09r1","room","cinematic","dx12",check.BASE.parent/"package","4"*64,"ship09-make-room"]
        for index,invalid in ((0,".."),(1,"other"),(2,"low"),(3,"auto"),(4,Path("relative")),
                              (4,check.BASE.parent/"x'y"),(5,"a"*63),(6,"ship09-make-bistro")):
            argv = settings.copy()
            argv[index] = invalid
            with self.assertRaises(ValueError):
                check.make_arguments(*argv)

    def test_fresh_user_paths_and_no_stale_engine_configuration(self):
        root = check.BASE.parent/"new process"
        parent = {"SystemRoot":str(root/"Windows"), "PROGRAMDATA":str(root/"System data"),
                  "RVX_PREVIOUS_SETTING":"bad","PATH":"developer bin","USERPROFILE":"developer",
                  "RVX_VALIDATION_RUN_ID":"stale","CUSTOM_SECRET":"not forwarded"}
        env = check.child_environment(parent,root/"private","case","vulkan","1"*40,root/"frame")
        self.assertEqual(env["RVX_VALIDATION_RUN_ID"],"case")
        self.assertEqual(env["PATH"],os.pathsep.join([str(root/"Windows/System32"),str(root/"Windows")]))
        self.assertNotIn("RVX_PREVIOUS_SETTING",env)
        self.assertNotIn("CUSTOM_SECRET",env)
        self.assertNotIn("RVX_DX12_DEBUG_QUEUE_REPORT_PATH",env)
        self.assertNotIn("developer",env.values())
        self.assertTrue(Path(env["TEMP"]).is_relative_to(root/"private"))
        self.assertTrue(Path(env["LOCALAPPDATA"]).is_relative_to(root/"private"))
        self.assertEqual(parent["RVX_VALIDATION_RUN_ID"],"stale")

    def test_modules_cannot_drift_to_the_source_tree(self):
        pack = check.BASE.parent/"portable"
        exe = pack/check.bundle.HOST
        dll = pack/"fmt.dll"
        system = check.BASE.parent/"system/kernel32.dll"
        product = dict(package=str(pack),localDlls=["fmt.dll"])
        with patch.object(check, "module_path", side_effect=check_path):
            result = check.audit_modules([exe,dll,system],product,windows_root=system.parent,registered={})
            self.assertEqual(result["externalNames"],["kernel32.dll"])
            for values in ([exe],[exe,dll,check.BASE/"build/dxcompiler.dll"],[exe,system.parent/"fmt.dll"],
                           [exe,dll,pack/"unused.dll"],[exe,dll,Path("invalid.dll")]):
                with self.assertRaises(ValueError):
                    check.audit_modules(values,product,windows_root=system.parent,registered={})

    def test_report_retains_each_path_and_unknown_modules_without_provenance(self):
        root = check.BASE.parent/"different machine"
        windows = root/"Windows"
        package = root/"relocated sample"
        exe = package/check.bundle.HOST
        local = package/"fmt.dll"
        system = windows/"System32/kernel32.dll"
        driver = root/"SDK/Validation.dll"
        unknown = root/"driver unknown/Validator.dll"
        vanished = windows/"System32/unavailable.dll"
        alternate = root/"foo/Validator.dll"
        registration = dict(manifest=str(root/"SDK/validation.json"),manifestSha256="b"*64,
                            registration=r"HKLM\SOFTWARE\Khronos\Vulkan\ExplicitLayers")
        product = dict(package=str(package),localDlls=["fmt.dll"])

        def resolved(path):
            return check_path(path, available=(path != vanished))

        with patch.object(check, "module_path", side_effect=resolved):
            report = check.audit_modules([exe,local,system,driver,unknown,vanished,alternate],product,
                                         windows_root=windows,registered={driver:[registration]})
        self.assertEqual(report["externalNames"],["kernel32.dll","unavailable.dll","validation.dll","validator.dll"])
        rows = {Path(row["path"]):row for row in report["modules"]}
        self.assertEqual(len(rows),7)
        for item, source in ((exe,"package"),(local,"package"),(system,"windows"),(driver,"registered-vulkan"),
                             (unknown,"unclassified"),(vanished,"unclassified"),(alternate,"unclassified")):
            self.assertEqual(rows[item]["source"],source)
        self.assertEqual(rows[driver]["registrations"],[registration])
        self.assertFalse(rows[vanished]["resolved"])
        self.assertEqual({Path(path) for path in report["unclassifiedPaths"]},{unknown,vanished,alternate})

    def test_external_name_preserves_the_reported_module_when_an_alias_resolves(self):
        root = check.BASE.parent/"module host"
        package = root/"portable"
        exe = package/check.bundle.HOST
        alias = root/"different.dll"
        system = root/"Windows/System32/kernel32.dll"
        product = dict(package=str(package),localDlls=[])
        with patch.object(check,"module_path",side_effect=lambda p:(system if p==alias else p,True)):
            report = check.audit_modules([exe,alias],product,windows_root=root/"Windows",registered={})
        self.assertEqual(report["externalNames"],["different.dll"])
        external, = (row for row in report["modules"] if row["source"]=="windows")
        self.assertEqual(external["path"],str(system))
        self.assertEqual(external["name"],"kernel32.dll")

    def test_canonical_aliases_cannot_hide_source_or_package_dll_redirects(self):
        root = check.BASE.parent/"other workspace"
        package = root/"portable"
        exe = package/check.bundle.HOST
        expected = package/"fmt.dll"
        alias = root/"library.dll"
        product = dict(package=str(package),localDlls=["fmt.dll"])
        for spoofed, real, sources in (
                (alias,check.BASE/"build/out.dll",[exe,expected,alias]),
                (expected,root/"tool bin/fmt.dll",[exe,expected]),
                (alias,package/"unregistered.dll",[exe,expected,alias]),
                (root/"fmt.dll",expected,[exe,root/"fmt.dll"])):
            with patch.object(check,"module_path",side_effect=lambda p:(real if p==spoofed else p,True)):
                with self.subTest(path=spoofed,canonical=real), self.assertRaises(ValueError):
                    check.audit_modules(sources,product,windows_root=root/"Windows",registered={})

    def test_registry_manifest_binding_uses_exact_loaded_library_paths(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp).resolve()
            layer, driver = root/"layer.dll", root/"driver.dll"
            layer.touch()
            driver.touch()
            manifest = root/"layer.json"
            raw = json.dumps(dict(layers=[dict(library_path="layer.dll"),
                                          dict(library_path="missing.dll")])).encode()
            manifest.write_bytes(raw)
            icd = root/"icd.json"
            icd.write_text(json.dumps(dict(ICD=dict(library_path=str(driver)))), encoding="utf8")
            malformed = root/"broken.json"
            malformed.write_text("{", encoding="utf8")
            result = check.registered_vulkan_modules([(manifest,"layers"),(icd,"adapter"),
                                                      (manifest,"layers"),(malformed,"broken")])
            self.assertEqual(set(result),{layer,driver})
            self.assertEqual(result[layer],[dict(manifest=str(manifest),manifestSha256=check.digest(raw),
                                                 registration="layers")])
            self.assertEqual(result[driver][0]["registration"],"adapter")

    def test_blank_and_repeated_surfaces_are_not_visible_evidence(self):
        old = np.array([[0,0,0],[255,127,12]],dtype=np.uint8)
        self.assertEqual(check.compare_pixels(old,old)["differentPixels"],0)
        changed = old.copy()
        changed[1,0] = 0
        self.assertEqual(check.compare_pixels(changed,old)["maximum"],255)
        for data in (np.zeros_like(old),np.array([[1,0,200],[1,0,200]],dtype=np.uint8),old[:1],
                     old.astype(np.float32)):
            with self.assertRaises(ValueError):
                check.compare_pixels(data,old)

    def test_station_draw_count_is_not_the_deferred_packet_count(self):
        summary = dict(available=True,status="completed",plannedPacketCount=132,executedPacketCount=112)
        self.assertEqual(check.packet_totals(summary,"station"),112)
        self.assertEqual(check.transport.SCENES[check.TAGS["station"]][3][1],114)
        for change in (dict(executedPacketCount=0),dict(executedPacketCount=114),dict(plannedPacketCount=112),
                       dict(status="inactive"),dict(available=False)):
            with self.assertRaises(ValueError):
                check.packet_totals(dict(summary,**change),"station")

    def test_unregistered_or_missing_geometry(self):
        stage = check.joint.VIRTUAL[0]
        with self.assertRaises(ValueError):
            check.replay_geometry({}, {4:[stage]}, 7, dict(descriptor=None),2560)
        with self.assertRaises(ValueError):
            check.replay_geometry({}, {4:[]}, 7, dict(descriptor={}),3840)
        with self.assertRaises(ValueError):
            check.replay_geometry(dict(geometryPageActivity={}), {4:[]}, 7, dict(descriptor=None),2560)
        self.assertIsNone(check.replay_geometry({}, {4:[]}, 7, dict(descriptor=None),2560))


def check_path(path, available=True):
    check.require(path.is_absolute(), "Synthetic module path must be absolute")
    return path, available


class NativeQualification(unittest.TestCase):
    def test_full_migration_keeps_hardware_validation(self):
        import verify_scene_migration as migration
        for tag,name in migration.TAGS.items():
            for profile in migration.TARGETS:
                for api in migration.BACKENDS:
                    package = Path.cwd()/name
                    policy = {"qhd":4096,"uhd":6144} if tag in {"gorge","bistro"} else None
                    args = migration.arguments(package,tag,profile,api,Path.cwd()/"actual",policy=policy)
                    self.assertIn("--validation",args)
                    self.assertNotIn("--no-validation",args)
                    self.assertEqual(args[args.index("--capture-tick")+1],"120")


if __name__=="__main__":
    unittest.main()
