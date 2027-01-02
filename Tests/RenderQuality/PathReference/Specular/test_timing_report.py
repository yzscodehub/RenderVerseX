"""Offline timing archive checks. Never open a live sensor or write to the checkout."""
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import timing_report as report


BASE="spec-leaf-rate-vk"
RETRY=BASE+"-r12"


def write(path,doc):
    path.parent.mkdir(parents=True,exist_ok=True)
    path.write_text(json.dumps(doc),encoding="utf8")


class Retry(unittest.TestCase):
    def setUp(self):
        temp=tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root=Path(temp.name).resolve()
        self.home=self.root/"build/Reference"
        self.enterContext(patch.object(report,"HOME",self.home))
        self.enterContext(patch.multiple(report.evidence,ROOT=self.root,HOME=self.home))
        self.enterContext(patch.object(report.station,"LIVE",self.home/"_RoomSensor"))
        self.addCleanup(report.evidence.receipts.cache_clear)
        self.measure=self.enterContext(patch.object(report.protocol,"measure",side_effect=self.measure_trace))
        self.records=[]
        self.inputs={}
        self.receipts=[]
        self.stock=self.home/"bin"/report.protocol.timing_host.EXE
        self.enterContext(patch.object(report.protocol,"STOCK",self.stock))
        self.exe=self.home/"timer"/self.stock.name
        self.shared=["Assets/Samples/renderverse-samples.json","Assets/AuthoredLivingRoomCooked/catalog.json","sample.dll"]
        for path in (self.stock,self.exe,*(self.stock.parent/p for p in self.shared)):
            write(path,str(path))
            self.inputs[str(path)]=report.digest(path)
        host=dict(schema=report.protocol.timing_host.SCHEMA,image=str(self.exe),stockPath=str(self.stock),
                  imageSHA256=report.digest(self.exe),stock=report.digest(self.stock))
        cook=dict(schema=report.protocol.cook.SCHEMA,passed=True,backend="vulkan",stock={},perfShaders={})
        for key in ("stock","perfShaders"):
            shader=self.home/"cook"/key/"coat.bin"
            write(shader,key)
            cook[key][shader.name]=report.digest(shader)
        for label in ("timer","cook"):
            path=self.home/label/"result.json"
            write(path,host if label=="timer" else cook)
            self.inputs[str(path)]=report.digest(path)
            self.receipts.append(dict(verificationId=label,artifact=path.relative_to(self.root).as_posix(),
                                      artifactSha256=report.digest(path),result="passed",exitCode=0))
        for label,passed in ((BASE,False),(RETRY,True)):
            self.series(label,passed)
        self.ledger()

    def series(self,label,passed,suite="ordinary"):
        root=self.home/label
        doc=dict(schema=report.protocol.SCHEMA,suite=suite,tour=True,backend="vulkan",passed=passed,
                 build="timer",package="cook",commit="abc",frames=300 if suite=="ordinary" else 180,
                 adaptive=True,budget=8,pins=self.inputs,runs=[])
        stages={}
        for stage in (("app","original") if suite=="ordinary" else ("app",)):
            app=root/stage
            write(app/self.stock.name,str(self.exe if stage=="app" else self.stock))
            write(app/"Shaders/coat.bin","perfShaders" if stage=="app" else "stock")
            for rel in self.shared:
                write(app/rel,str(self.stock.parent/rel))
            stages[stage]=report.finish.inventory(app)
        if passed:
            doc.update(stages=stages,sensor=str(report.station.LIVE))
        for index,(arm,passes) in enumerate(report.protocol.plan(suite)[:8 if passed else 2]):
            name=f"{index:02d}-{arm}-{suite}"
            folder=root/name
            ms=10 if passed else 40
            write(folder/"frames.json",dict(runId=label+"-"+name,rows=[
                dict(presentIntervalNs=ms*1000000,gpu=dict(terminalCriticalPathMs=ms))]))
            write(folder/"command.json",report.expected_command(folder,doc,arm,passes))
            room=str(report.station.LIVE/report.station.ROOM)
            write(folder/"sample.json",dict(assetRoot=room,runtimeComposition=dict(
                cookedResourceRoot=room,cookedShaderRoot=str(report.station.LIVE/"Shaders"))))
            run=dict(name=name,arm=arm,passes=passes,files=report.finish.inventory(folder),
                     fps=1000/ms,presentMs=dict(p95=ms),overBudget=int(ms>16.67))
            if passes:
                run.update({k:dict(mean=1) for k in ("rayMs","filterMs","combinedMs")})
            doc["runs"].append(run)
        path=root/"result.json"
        write(path,doc)
        self.records.append(dict(verificationId=label,artifact=path.relative_to(self.root).as_posix(),
                                 artifactSha256=report.digest(path),exitCode=0 if passed else 1,
                                 result="passed" if passed else "failed",
                                 command=f"python profile.py {label} --build timer --package cook --tour"))

    def ledger(self):
        report.evidence.receipts.cache_clear()
        write(self.root/"build/Verification/RenderEvidence.json",dict(schema="RVX.RenderEvidence",schemaVersion=1,verification=[],evidence=self.records+self.receipts))

    def replace_result(self,index,**changes):
        path=self.root/self.records[index]["artifact"]
        write(path,{**report.read(path),**changes})
        self.records[index]["artifactSha256"]=report.digest(path)
        self.ledger()

    def measure_trace(self,folder,api,run_id,count,passes,tour):
        trace=report.read(folder/"frames.json")
        self.assertEqual((api,run_id,count,tour),("vulkan",trace["runId"],180 if passes else 300,True))
        return dict(fps=1.e9/trace["rows"][0]["presentIntervalNs"]),[1]

    def test_retry_rechecks_both_archives_but_counts_only_the_new_pair(self):
        pins={}
        with patch.object(report.evidence,"bind",wraps=report.evidence.bind) as bind:
            row=report.reduce_series(BASE,pins,RETRY)
            self.assertEqual([c.args[0] for c in bind.call_args_list],[RETRY,"cook"])
        report.verify(pins)
        self.assertEqual(row["source"],RETRY)
        self.assertEqual(row["retry"],dict(failed=self.records[0],replacement=self.records[1],excludedRuns=2))
        self.assertEqual(row["arms"]["stock"]["repFPS"],[100,100])
        self.assertEqual(row["arms"]["stock"]["fps"],100)
        self.assertEqual(self.measure.call_count,10)
        self.assertEqual(set(pins),{p for p in self.home.rglob("*") if p.is_file() and
                                    not p.is_relative_to(self.home/"cook")} | {self.home/"cook/result.json"})

    def test_no_implicit_retry(self):
        with self.assertRaisesRegex(RuntimeError,"lacks passed evidence"):
            report.reduce_series(BASE,{})
        self.assertNotIn("retry",report.reduce_series(RETRY,{}))

    def test_input_and_result_hashes_stay_bound_until_final_verification(self):
        pins={}
        report.reduce_series(BASE,pins,RETRY)
        for label in ("cook","timer",BASE,RETRY):
            path=self.home/label/"result.json"
            original=path.read_bytes()
            path.write_bytes(original+b" ")
            with self.subTest(label=label),self.assertRaisesRegex(RuntimeError,"Input changed"):
                report.verify(pins)
            path.write_bytes(original)

    def test_reject_noncanonical_labels_and_other_lanes(self):
        for suffix in ("","-r0","-r01","-r-1","-r1/..","-r1-extra","-r１"):
            with self.subTest(suffix=suffix),self.assertRaisesRegex(RuntimeError,"retry label"):
                report.reduce_series(BASE,{},BASE+suffix)
        for name in ("other-rate-vk","spec-leaf-rate-dx","spec-leaf-steady-vk"):
            with self.subTest(name=name),self.assertRaisesRegex(RuntimeError,"retry label"):
                report.reduce_series(name,{},RETRY)

    def test_both_receipts_must_be_unambiguous_and_match_the_archives(self):
        failed,passed=self.records
        for records in ([failed],[passed],[failed,passed,{**failed,"result":"passed","exitCode":0}]):
            self.records=records
            self.ledger()
            with self.assertRaises(RuntimeError):
                report.reduce_series(BASE,{},RETRY)
        for index in (0,1):
            for key,value in (("artifact","other/result.json"),("artifactSha256","bad"),
                              ("verificationId","other"),("exitCode",index),("command","other"),
                              ("result","failed" if index else "passed")):
                self.records=[failed.copy(),passed.copy()]
                self.records[index][key]=value
                self.ledger()
                with self.subTest(index=index,key=key),self.assertRaises(RuntimeError):
                    report.reduce_series(BASE,{},RETRY)

    def test_reject_successful_original_and_different_inputs_even_with_matching_hashes(self):
        old=report.read(self.home/BASE/"result.json")
        for key,value in (("passed",True),("backend","dx12"),("suite","passes"),("tour",False),
                          ("build","other"),("package","other"),("frames",150),("commit","def"),
                          ("adaptive",False),("budget",4),("pins",{}),("runs",old["runs"]*4)):
            self.replace_result(0,**{**old,key:value})
            with self.subTest(key=key),self.assertRaises(RuntimeError):
                report.reduce_series(BASE,{},RETRY)

    def test_incomplete_replacement_or_inconsistent_reported_values(self):
        runs=report.read(self.home/RETRY/"result.json")["runs"]
        self.replace_result(1,runs=runs[:-1])
        with self.assertRaisesRegex(RuntimeError,"Timing order"):
            report.reduce_series(BASE,{},RETRY)
        runs[-1]["fps"]=1
        self.replace_result(1,runs=runs)
        with self.assertRaisesRegex(RuntimeError,"reported time"):
            report.reduce_series(BASE,{},RETRY)

    def test_reject_mutated_raw_files_in_either_archive(self):
        for tag in (BASE,RETRY):
            path=self.home/tag/"00-stock-ordinary/frames.json"
            original=path.read_bytes()
            path.write_bytes(original+b" ")
            with self.subTest(tag=tag),self.assertRaisesRegex(RuntimeError,"Changed trace"):
                report.reduce_series(BASE,{},RETRY)
            path.write_bytes(original)

    def test_reject_changed_deployments_including_unrecorded_failed_stages(self):
        for tag in (BASE,RETRY):
            for rel in ("app/Shaders/coat.bin","original/"+self.stock.name,"app/sample.dll"):
                path=self.home/tag/rel
                original=path.read_bytes()
                path.write_bytes(b"different deployment")
                with self.subTest(tag=tag,rel=rel),self.assertRaisesRegex(RuntimeError,"Changed timing stage"):
                    report.reduce_series(BASE,{},RETRY)
                path.write_bytes(original)

    def test_rehashed_stage_must_still_match_build_and_cook(self):
        root=self.home/RETRY
        for rel in (self.stock.name,"Shaders/coat.bin","Assets/AuthoredLivingRoomCooked/catalog.json"):
            path=root/"app"/rel
            original=path.read_bytes()
            path.write_bytes((root/"original"/rel).read_bytes()+b" ")
            stages={s:report.finish.inventory(root/s) for s in ("app","original")}
            self.replace_result(1,stages=stages)
            with self.subTest(rel=rel),self.assertRaisesRegex(RuntimeError,"Stage differs"):
                report.reduce_series(RETRY,{})
            path.write_bytes(original)

    def change_run(self,index,run,file,modify):
        root=self.home/self.records[index]["verificationId"]
        runs=report.read(root/"result.json")["runs"]
        folder=root/runs[run]["name"]
        data=report.read(folder/file)
        modify(data)
        write(folder/file,data)
        runs[run]["files"]=report.finish.inventory(folder)
        self.replace_result(index,runs=runs)

    def test_rehashed_commands_are_checked_against_each_arm(self):
        for run,key,value in ((0,"RVX_COAT_MODE","3"),(1,"RVX_COAT_MODE","3"),(2,"RVX_COAT_SPP","8"),
                              (3,"RVX_COAT_SPP","16"),(3,"RVX_COAT_ADAPTIVE","0"),
                              (3,"RVX_VALIDATION_RUN_ID","other"),(3,"RVX_COAT_TIMING","1")):
            path=self.home/RETRY/report.read(self.home/RETRY/"result.json")["runs"][run]["name"]/"command.json"
            saved=report.read(path)
            self.change_run(1,run,"command.json",lambda d:d["settings"].update({key:value}))
            with self.subTest(run=run,key=key),self.assertRaisesRegex(RuntimeError,"Wrong timing command"):
                report.reduce_series(RETRY,{})
            self.change_run(1,run,"command.json",lambda d:d.update(saved))
        self.change_run(0,1,"command.json",lambda d:d["args"].extend(["--frames","100"]))
        with self.assertRaisesRegex(RuntimeError,"Wrong timing command"):
            report.reduce_series(BASE,{},RETRY)

    def test_passes_need_instrumentation_and_the_same_verified_deployment(self):
        label="spec-leaf-gpu-vk"
        self.series(label,True,"passes")
        self.ledger()
        pins={}
        self.assertEqual(report.reduce_series(label,pins)["suite"],"passes")
        report.verify(pins)
        self.change_run(2,1,"command.json",lambda d:d["settings"].pop("RVX_COAT_TIMING"))
        with self.assertRaisesRegex(RuntimeError,"Wrong timing command"):
            report.reduce_series(label,{})

    def test_sensor_identity_in_command_sample_and_result(self):
        self.change_run(0,0,"command.json",lambda d:d["args"].__setitem__(0,str(self.stock)))
        with self.assertRaisesRegex(RuntimeError,"Wrong timing command"):
            report.reduce_series(BASE,{},RETRY)
        self.change_run(1,3,"sample.json",lambda d:d["runtimeComposition"].update(cookedShaderRoot="other"))
        with self.assertRaisesRegex(RuntimeError,"Wrong timing sensor"):
            report.reduce_series(RETRY,{})
        self.replace_result(1,sensor="other")
        with self.assertRaisesRegex(RuntimeError,"Wrong timing deployment"):
            report.reduce_series(RETRY,{})


if __name__=="__main__":
    unittest.main()
