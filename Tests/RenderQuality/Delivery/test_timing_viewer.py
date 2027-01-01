"""Isolation checks for the offline cost page. Only in-memory data is used."""
import json
import unittest
from unittest.mock import patch

import timing_viewer as viewer


class TimingPage(unittest.TestCase):
    def example(self,prefix="time56"):
        name = "authored-living-room"
        key = "motion-"+name+"-dx12"
        records = {}
        group = dict(mode="motion", backend="dx12", scene=name, causalAttribution=False,
                     coverage=dict(opticalDuringTiming=False,completeWindowPhysicalCounts=False),
                     controlsMatched=False, controlChecks=dict(endpoint=True,finalSceneGI=False),
                     optical={"hero-room":True}, runs={}, receipts={}, comparisons={}, trialMinusControl={})
        for i,role in enumerate(viewer.ROLES):
            label = prefix+"-"+role+"-"+key
            pin = str(i)*64
            records[label] = dict(command=f"measure -RunId {label} -BuildDir release",
                                  artifact=f"build/win_x64_release/ShowcasePerformance/{label}/summary.json",
                                  artifactSha256=pin,
                                  result="passed" if i==0 else "failed", exitCode=0 if i==0 else 1)
            group["receipts"][role] = dict(label=label, sha256=pin, **records[label])
            run_id = label+"-"+name+"-pair-1-dx12"
            group["runs"][role] = dict(label=label,runId=run_id,measuredTickRange=[61,360],
                                       environment={"RVX_VALIDATION_RUN_ID":run_id},
                                       summarySha256=pin, meanFps=60.0+i, meetsBudget=i==0,
                                       presentMs=dict(p50=15.,p95=16.+i,p99=22.,max=24.), overBudgetFrames=i+1)
        for pair in viewer.COMBOS:
            same = pair != "a1-b1"
            group["comparisons"][pair] = dict(matched=same, conditions={"finalSceneGI":same},
                                              causalAttribution=False, changedTickCount=0, endpointDifferences={},
                                              finalPhysicalDifferences={} if same else {"shadowRays":[2,3]})
        for tag,a,b in (("AB","a1","b1"),("BA","a2","b2")):
            group["trialMinusControl"][tag] = viewer.cost.delta(group["runs"][a],group["runs"][b],"motion")
        return key,group,records,prefix

    def read(self, args):
        def read(path,_):
            name = args[1]["scene"]
            return json.dumps(dict(runId=path.parent.name, warmupFrames=60, measuredFrames=300, motion=True,
                passed="-a1-" in path.parent.name, backends=["dx12"],
                runs=[dict(scene=name,backend="dx12",pair=1,meetsBudget="-a1-" in path.parent.name,
                    artifacts=name+"-pair-1-dx12")])).encode()
        with patch.object(viewer, "checked_bytes", side_effect=read) as reader:
            result = viewer.compact_group(*args)
            self.assertEqual(reader.call_count,4)
            return result

    def test_new_cohort_cannot_collect_original_runs(self):
        key,group,records,prefix = self.example()
        copied = {k.replace("time56-","time56p-"):v for k,v in records.items()}
        with self.assertRaises(ValueError):
            self.read((key,group,copied,prefix+"p"))
        for receipt in group["receipts"].values():
            receipt["label"] = receipt["label"].replace("time56-","time56p-")
        with self.assertRaises(ValueError):
            self.read((key,group,copied,prefix+"p"))
        result = self.read(self.example("time56p"))
        self.assertTrue(all(r["label"].startswith("time56p-") for r in result["runs"]))

    def test_occluded_group_cannot_be_blended_with_new_clock_records(self):
        items = self.example("timevis56q")
        self.assertEqual(len(self.read(items)["runs"]),4)
        archive = self.example("timevis56p")
        items[1]["runs"]["b1"] = archive[1]["runs"]["b1"]
        with self.assertRaises(ValueError):
            self.read(items)

    def test_rejects_renamed_or_redirected_summary(self):
        for field in ("artifact","command"):
            key,group,records,prefix = self.example("time56p")
            receipt = group["receipts"]["a2"]
            value = receipt[field].replace("time56p-","time56-")
            records[receipt["label"]][field] = receipt[field] = value
            with self.assertRaises(ValueError):
                self.read((key,group,records,prefix))
        for field in ("runId","label"):
            spec = self.example("time56p")
            spec[1]["runs"]["b1"][field] = "different"
            with self.assertRaises(ValueError):
                self.read(spec)

    def test_preserves_misses_and_pair_failure(self):
        group = self.read(self.example())
        self.assertFalse(group["matched"])
        self.assertEqual(group["issues"],["finalSceneGI"])
        self.assertEqual(group["pairs"][0]["physical"],["shadowRays"])
        self.assertEqual([x["budget"] for x in group["runs"]],[True,False,False,False])

    def test_rejects_wrong_direction_and_shifted_window(self):
        data = self.example()
        data[1]["trialMinusControl"]["BA"]["fps"] *= -1
        with self.assertRaises(ValueError):
            self.read(data)
        data = self.example()
        data[1]["runs"]["a2"]["measuredTickRange"] = [62,360]
        with self.assertRaises(ValueError):
            self.read(data)

    def test_rejects_lost_controls(self):
        for flag in ("completeWindowPhysicalCounts","opticalDuringTiming"):
            data = self.example()
            data[1]["coverage"][flag] = True
            with self.assertRaises(ValueError):
                self.read(data)
        data = self.example()
        data[1]["controlsMatched"] = True
        with self.assertRaises(ValueError):
            self.read(data)

    def test_rejects_mixed_launch_receipts(self):
        data = self.example()
        data[1]["receipts"]["b2"]["sha256"] = "a"*64
        with self.assertRaises(ValueError):
            self.read(data)
        data = self.example()
        data[1]["runs"].pop("a2")
        with self.assertRaises(ValueError):
            self.read(data)

    def test_rejects_bad_numbers(self):
        for x in (-1.,float("nan"),float("inf"),True,None):
            with self.assertRaises(ValueError):
                viewer.scalar(x)
        phases = {k:dict(measured=True,p50Ms=2.,p95Ms=4.) for k in ("trace","total","terminal")}
        self.assertEqual(viewer.metrics({"timing":phases},"profile")["trace95"],4.)
        phases["trace"]["p95Ms"] = 1.
        with self.assertRaises(ValueError):
            viewer.metrics({"timing":phases},"profile")

    def test_script_end_is_not_executable(self):
        result = viewer.render({"label":"</script><script>alert(0)</script>"})
        self.assertNotIn("<script>alert(0)",result)
        self.assertNotIn("@@EVIDENCE@@",result)


if __name__ == "__main__":
    unittest.main()
