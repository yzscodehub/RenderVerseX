"""In-memory controls for program isolation and paired GTAO evidence."""
from copy import deepcopy
import json
import struct
import unittest
from unittest.mock import patch

import occlusion_programs as audit
from test_camera_programs import inventory, pair


def programs(api="vulkan", changed=False):
    pins, rows, _ = inventory()
    for i, entry in enumerate(audit.ENTRIES, 2):
        p = rows[str(i)]
        p.update(asset=audit.ASSET, entry=entry, target="ps_6_0", export=entry,
                 defines=[("RVX_FULLSCREEN_UV_Y_MATCHES_CLIP_Y", "1" if api == "vulkan" else "0")])
        if changed and entry != "PSSurface":
            pins[str(i)] = "new"+entry
            p.update(codeSha256="new"+entry, runtimeIdentity=170+i)
    return pins, rows


def fragment(entry, model=4):
    text = entry.encode()+b"\0"
    text += bytes(-len(text) % 4)
    code = struct.pack("<8I", 0x07230203, 0, 0, 2, 0, ((3+len(text)//4) << 16) | 15, model, 1)+text
    header = bytearray(200)
    struct.pack_into("<I", header, 24, 16)
    struct.pack_into("<QQ", header, 104, 200, len(code))
    return bytes(header)+code


def comparison(cross=True):
    p = pair(cross)
    for f in p["frames"]:
        f.update(firstChangedAO=None, firstChangedGI=None, meanAbs=0., changedFrame=[], changedOrder=[])
        f["checks"].update(physicalWork=True, constants=True, ao=True, priorAO=True)
        if f["tick"] != 898:
            f["checks"]["historyLinks"] = True
    return p


def matrix(cross=True):
    return [dict(audit.compact(comparison(cross), cross), reference=f"a{i}", trial=f"b{j}")
            for i in range(6) for j in range(6) if cross or i < j]


class Programs(unittest.TestCase):
    def test_only_four_vulkan_fragments_may_change(self):
        old, new = programs(), programs(changed=True)
        result = audit.isolate(old, new, "vulkan")
        self.assertEqual(set(result["changed"].values()), set(audit.CHANGED))
        self.assertEqual(result["unchangedRuntime"], 166)
        dx = programs("dx12")
        self.assertEqual(audit.isolate(dx, dx, "dx12")["unchangedRuntime"], 170)
        for left, right, api in ((old, old, "vulkan"), (dx, programs("dx12", True), "dx12"),
                                 (old, new, "dx12")):
            with self.assertRaises(ValueError):
                audit.isolate(left, right, api)
        for i, key in ((0, "codeSha256"), (2, "runtimeIdentity"), (3, "reflectionSha256"),
                       (4, "keySha256"), (5, "permutationSha256"), (6, "export"), (6, "defines")):
            bad = deepcopy(new)
            bad[1][str(i)][key] = "changed"
            with self.subTest(i=i, key=key), self.assertRaises(ValueError):
                audit.isolate(old, bad, "vulkan")
        for k in (audit.inventory.HOST, "Samples/6"):
            bad = deepcopy(new)
            bad[0][k] = "unrelated"
            with self.assertRaises(ValueError):
                audit.isolate(old, bad, "vulkan")

    def test_duplicate_and_incomplete_exports_or_unchanged_runtime_fail(self):
        old, new = programs(), programs(changed=True)
        for k, value in (("asset","Other"), ("entry","PSHorizon"), ("target","ps_6_1"),
                         ("runtimeIdentity",old[1]["4"]["runtimeIdentity"]), ("codeSha256","old")):
            bad = deepcopy(new)
            bad[1]["4"][k] = value
            with self.assertRaises(ValueError):
                audit.isolate(old, bad, "vulkan")
        bad = deepcopy(new)
        bad[1]["9"] = bad[1]["3"].copy()
        with self.assertRaises(ValueError):
            audit.targets(bad[1], "vulkan")

    def test_binary_fragment_identity_and_real_stage(self):
        for entry in audit.ENTRIES:
            audit.pixel_entry(fragment(entry), entry)
        blob = fragment("PSHorizon")
        bad = bytearray(blob)
        struct.pack_into("<I", bad, 220, 15)
        for raw in (blob[:-1], fragment("PSSurface"), fragment("PSHorizon", 0), bad):
            with self.assertRaises(ValueError):
                audit.pixel_entry(raw, "PSHorizon")
        pins, rows = programs()
        with patch.object(audit.camera, "inspect", return_value=(pins, rows, "0")), \
             patch.object(audit.inventory, "loader") as loader, \
             patch.object(audit, "checked_bytes", side_effect=[fragment(k) for k in audit.ENTRIES]):
            audit.inspect({"archive":"."}, "vulkan")
            self.assertEqual(loader.call_count, 5)
        bad = bytearray(fragment("PSSurface"))
        struct.pack_into("<I", bad, 24, 1)
        with patch.object(audit.camera, "inspect", return_value=(pins, rows, "0")), \
             patch.object(audit.inventory, "loader"), patch.object(audit, "checked_bytes", return_value=bad), \
             self.assertRaises(ValueError):
            audit.inspect({"archive":"."}, "vulkan")

    def test_registered_negative_cannot_be_relabelled_or_replaced(self):
        python = "& 'python.exe' -B -X utf8 Tests/RenderQuality/Delivery/"
        path, dest = "build/RVXBatch01/a-velocity.json", "build/RVXBatch01/b-programs.json"
        owner = dict(id="b-programs", required=True, expectedArtifact=dest, command=python+
                     f"occlusion_programs.py --before a --after b --output {dest}")
        task = dict(id="a-velocity", required=True, expectedArtifact=path,
                    command=python+f"gi_velocity_repeat.py --prefix a --count 6 --output {path}")
        record = dict(verificationId=task["id"], command=task["command"], artifact=path,
                      artifactSha256="a"*64, result="failed", exitCode=1)
        ledger = dict(features=[dict(id="gfx-24", verification=[owner, task], evidence=[record])])
        doc = dict(schema="RVX.GorgeVelocityRepeat.v1", prefix="a", backend="vulkan", count=6, pairFrames=45,
                   errors=[], passed=False, diagnosticOnly=True, evidenceComplete=True, visualApproval=False,
                   performanceQualification=False, observations=[{}]*6, comparisons=[dict(passed=False)]*15)
        with patch.object(audit, "checked_bytes", side_effect=lambda *args:json.dumps(doc).encode()) as read:
            self.assertEqual(audit.registered(ledger,"a","b","a")[1]["exitCode"], 1)
            read.assert_called_once_with(audit.scene.ROOT/path, "a"*64)
            for obj, edit in ((owner,dict(command=owner["command"]+" x")), (task,dict(command="wrong")),
                              (record,dict(exitCode=0)), (record,dict(result="passed")),
                              (doc,dict(count=5)), (doc,dict(passed=True)), (doc,dict(evidenceComplete=False))):
                with patch.dict(obj, edit), self.assertRaises(ValueError):
                    audit.registered(ledger,"a","b","a")
            with patch.object(audit.velocity,"collect",side_effect=lambda out:out.update(doc,passed=True)), \
                 self.assertRaisesRegex(ValueError, "Velocity replay differs: passed"):
                audit.replay(ledger,"a","b","a")


class Search(unittest.TestCase):
    def test_only_horizon_changes_and_only_on_vulkan(self):
        old, other = programs(), programs(changed=True)
        trial = deepcopy(old)
        key, = (k for k,v in old[1].items() if v["entry"] == "PSHorizon")
        trial[0][key] = other[0][key]
        trial[1][key] = other[1][key].copy()
        result = audit.isolate(old, trial, "vulkan", "search")
        self.assertEqual(result["changed"], {key:"PSHorizon"})
        self.assertEqual(result["unchangedRuntime"], 169)
        for step, candidate in (("search",old),("search",other),("bilateral",trial),(None,trial)):
            with self.subTest(step=step), self.assertRaises(ValueError):
                audit.isolate(old, candidate, "vulkan", step)
        dx = programs("dx12")
        self.assertEqual(audit.isolate(dx, dx, "dx12", "search")["unchangedRuntime"], 170)
        with self.assertRaises(ValueError):
            audit.isolate(dx, programs("dx12", True), "dx12", "search")


class Bilateral(unittest.TestCase):
    def test_exactly_the_two_filters_on_vulkan_only(self):
        old, all_four = programs(), programs(changed=True)
        trial = deepcopy(old)
        for i in ("4", "5"):
            trial[0][i] = all_four[0][i]
            trial[1][i] = all_four[1][i].copy()
        result = audit.isolate(old, trial, "vulkan", "bilateral")
        self.assertEqual(result["unchangedRuntime"], 168)
        self.assertEqual(set(result["changed"].values()), set(audit.BILATERAL))
        for step, candidate in ((None, trial), ("bilateral", all_four), ("bilateral", old), ("other", trial)):
            with self.subTest(step=step), self.assertRaises(ValueError):
                audit.isolate(old, candidate, "vulkan", step)
        for i in ("2", "3", "4", "5", "6", "169"):
            wrong = deepcopy(trial)
            if i in ("4", "5"):
                wrong[1][i] = old[1][i]
            else:
                wrong[1][i].update(codeSha256="unexpected", runtimeIdentity=-1)
            with self.subTest(i=i), self.assertRaises(ValueError):
                audit.isolate(old, wrong, "vulkan", "bilateral")
        for key in ("keySha256", "permutationSha256", "reflectionSha256", "target", "defines"):
            wrong = deepcopy(trial)
            wrong[1]["4"][key] = "wrong"
            with self.subTest(key=key), self.assertRaises(ValueError):
                audit.isolate(old, wrong, "vulkan", "bilateral")
        dx = programs("dx12")
        self.assertEqual(audit.isolate(dx, dx, "dx12", "bilateral")["unchangedRuntime"], 170)
        wrong = deepcopy(dx)
        wrong[1]["5"].update(codeSha256="new", runtimeIdentity=-1)
        with self.assertRaises(ValueError):
            audit.isolate(dx, wrong, "dx12", "bilateral")

    def test_step_and_both_registered_velocity_commands_are_bound(self):
        old, new = "horizon56b", "horizon56c"
        py = "& 'python.exe' -B -X utf8 Tests/RenderQuality/Delivery/"
        dest = "build/RVXBatch01/horizon56c-programs.json"
        command = py+f"occlusion_programs.py --before {old} --after {new} --step bilateral --output {dest}"
        owner = dict(id=new+"-programs", required=True, expectedArtifact=dest, command=command)
        feature = dict(id="gfx-24", verification=[owner], evidence=[])
        ledger = dict(features=[feature])
        for prefix in (old, new):
            path = f"build/RVXBatch01/{prefix}-velocity.json"
            task = dict(id=prefix+"-velocity", required=True, expectedArtifact=path,
                        command=py+f"gi_velocity_repeat.py --prefix {prefix} --count 6 --output {path}")
            record = dict(verificationId=task["id"], command=task["command"], artifact=path)
            feature["verification"].append(task)
            feature["evidence"].append(record)
            self.assertEqual(audit.commands(ledger,old,new,prefix,"bilateral"), (task,record,path))
            with self.assertRaises(ValueError):
                audit.commands(ledger,old,new,prefix)
            for replacement in ("", " --step horizon", " --step bilateral --step bilateral"):
                owner["command"] = command.replace(" --step bilateral", replacement)
                with self.assertRaises(ValueError):
                    audit.commands(ledger,old,new,prefix,"bilateral")
            owner["command"] = command.replace("--step bilateral", "--step search")
            self.assertEqual(audit.commands(ledger,old,new,prefix,"search"), (task,record,path))
            for unknown in ("bilateral", "temporal", "all"):
                owner["command"] = command.replace("--step bilateral", "--step "+unknown)
                with self.subTest(step=unknown), self.assertRaises(ValueError):
                    audit.commands(ledger,old,new,prefix,"search")
            owner["command"] = command
            for row in (task, record):
                correct = row["command"]
                row["command"] = correct.replace("--count 6", "--count 5")
                with self.assertRaises(ValueError):
                    audit.commands(ledger,old,new,prefix,"bilateral")
                row["command"] = correct
        with self.assertRaises(ValueError):
            audit.commands(ledger,new,old,new,"bilateral")

    def test_bilateral_input_classes_never_replace_strict_checks(self):
        cases = matrix()
        ordinary = audit.summarize(cases, True)
        self.assertNotIn("sameHorizontalInputs", ordinary)
        self.assertEqual(ordinary, audit.summarize(cases, True, None))
        for f, plane in zip(cases[0]["frames"], ("horizontal", "vertical", "horizon"), strict=True):
            f["planeExact"][plane] = False
            f["changedTiles"][plane] = 0  # equal tile sums cannot prove plane equality
            f["passed"] = False
        # If Horizon differs but the horizontal result agrees, vertical still
        # has equal direct inputs. Keep that case separate from the full chain.
        cases[0]["frames"][2]["planeExact"]["vertical"] = False
        cases[1]["frames"][0]["priorAOExact"] = False
        cases[2]["frames"][0]["sameHorizonInputs"] = False
        cases[3]["frames"][0]["sameCameraInputs"] = False
        summary = audit.summarize(cases, True, "bilateral")
        self.assertEqual(summary["sameHorizontalInputs"], 106)
        self.assertEqual(summary["horizontalChangedWithSameInputs"], 1)
        self.assertEqual(summary["sameVerticalInputs"], 106)
        self.assertEqual(summary["verticalChangedWithSameInputs"], 2)
        self.assertEqual(summary["verticalChangedWithSameHorizonAndHorizontal"], 1)
        self.assertEqual(summary["sameAllObservedInputsAndHorizon"], 104)
        self.assertEqual(summary["sameAllObservedInputsHorizonAndHorizontal"], 103)
        self.assertEqual(summary["verticalChangedWithAllObservedInputs"], 1)
        self.assertEqual(summary["byTick"]["898"]["horizontalChangedWithSameInputs"], 1)
        self.assertEqual(summary["exactPairFrames"], 105)
        internal = audit.summarize(matrix(False), False, "bilateral")
        self.assertEqual(internal["sameVerticalInputs"], 45)
        self.assertEqual(internal["verticalChangedWithSameInputs"], 0)

    def test_different_geometry_or_constants_cannot_qualify_either_filter(self):
        for field in (*audit.HORIZON_INPUTS, "constants", "sceneOrder"):
            p = comparison()
            f = p["frames"][0]
            if field in audit.HORIZON_INPUTS:
                f["planes"][field].update(planeExact=False, changedTiles=1)
                f["checks"]["geometry"] = False
            else:
                f["checks"][field] = False
            f["passed"] = False
            item = audit.compact(p, True)
            self.assertFalse(item["passed"])
            counts = audit.filter_counts(item["frames"])
            self.assertEqual(counts["sameHorizontalInputs"], 2)
            self.assertEqual(counts["sameVerticalInputs"], 2)


class Pairs(unittest.TestCase):
    def test_all_36_cross_pairs_cannot_erase_a_failed_internal_repeat(self):
        def archive(prefix, api, ledger):
            return dict(label=prefix)

        def replay(ledger, before, after, prefix):
            launches = [dict(run=prefix+str(i), studySha256=prefix+str(i), launchSha256=prefix+str(i),
                             frames=[]) for i in range(6)]
            pairs = [dict(comparison(False), reference=x["run"], trial=y["run"])
                     for i,x in enumerate(launches) for y in launches[i+1:]]
            if prefix == before:
                pairs[0]["passed"] = False
                frame = pairs[0]["frames"][0]
                frame.update(passed=False, differentPixels=1, maxChannel=1)
                frame["checks"]["rgb8"] = False
            doc = dict(archiveSha256="archive", executableSha256="host", comparisons=pairs,
                       observations=launches, history={}, passed=prefix == after)
            return (archive(prefix,"vulkan",ledger), [((run, [], []), []) for run in launches],
                    doc, dict(artifact="p",sha256="a"*64))

        def compare(left, right):
            return dict(comparison(), reference=left[0][0]["run"], trial=right[0][0]["run"])

        def inspect(host, api):
            return programs(api, api == "vulkan" and host["label"] == "new")

        result = dict(before="old", after="new", studies={}, programs={}, crossPairs=[])
        with patch.object(audit,"checked_bytes",return_value=b"{}"), patch.object(audit,"replay",side_effect=replay), \
             patch.object(audit,"observations",side_effect=lambda runs:runs), \
             patch.object(audit,"inspect",side_effect=inspect), \
             patch.object(audit.velocity.ao.capture.first,"product",side_effect=archive), \
             patch.object(audit.velocity,"compare",side_effect=compare) as measured:
            audit.collect(result)
        self.assertEqual(measured.call_count,36)
        self.assertTrue(result["evidenceComplete"] and result["programsIsolated"])
        self.assertTrue(result["afterPassed"] and result["crossExact"])
        self.assertFalse(result["beforePassed"] or result["passed"])
        self.assertEqual(result["studies"]["old"]["summary"]["rgb8Failures"],1)
        self.assertEqual(result["cross"]["exactPairFrames"],108)
        json.dumps(result,allow_nan=False)

    def test_cross_and_repeat_populations_are_separate(self):
        for cross, n in ((True,108),(False,45)):
            cases = matrix(cross)
            result = audit.summarize(cases,cross)
            self.assertEqual(result["pairFrames"], n)
            self.assertEqual(result["priorOutsideWindow"], n//3)
            self.assertEqual(result["sameHorizonInputs"], n)
            self.assertEqual(len(result["changedPairFrames"]),21)
            self.assertEqual("horizonRepeatableOnAllPairs" in result, not cross)
            self.assertIsNone(cases[0]["frames"][0]["historyLinks"])
            with self.assertRaises(ValueError):
                audit.summarize(cases[:-1]+[cases[0]],cross)

    def test_history_does_not_label_horizon_or_hide_optical_failure(self):
        p = comparison()
        f = p["frames"][0]
        f["checks"].update(priorAO=False, rgb8=False)
        f.update(passed=False, differentPixels=3, maxChannel=1)
        f["planes"]["previousVisibility"].update(planeExact=False, changedTiles=14)
        first = audit.compact(p,True)["frames"][0]
        self.assertTrue(first["sameHorizonInputs"])
        self.assertFalse(first["priorAOExact"] or first["passed"])
        self.assertEqual(first["differentPixels"],3)
        f["planes"]["horizon"].update(planeExact=False,changedTiles=0)
        f["checks"]["ao"] = False
        f["firstChangedAO"] = "horizon"
        cases = matrix()
        cases[0] = audit.compact(p,True)
        summary = audit.summarize(cases,True)
        self.assertEqual(summary["horizonChangedWithSameInputs"],1)
        self.assertEqual(summary["rgb8Failures"],1)
        self.assertEqual(summary["changedPairFrames"]["horizon"],1)

    def test_geometry_camera_constants_and_work_remain_independent(self):
        for plane in audit.HORIZON_INPUTS:
            p = comparison()
            f = p["frames"][1]
            f["planes"][plane].update(planeExact=False,changedTiles=10)
            f["checks"].update(physicalWork=False)
            f.update(passed=False,changedWork={"physicalRays":[99,100]})
            q = audit.compact(p,True)
            self.assertFalse(q["frames"][1]["sameHorizonInputs"] or q["passed"])
            self.assertEqual(q["frames"][1]["changedWork"]["physicalRays"],[99,100])
        p = comparison()
        p["frames"][0]["checks"]["constants"] = False
        p["frames"][0]["passed"] = False
        self.assertFalse(audit.compact(p,True)["frames"][0]["sameHorizonInputs"])
        p = comparison()
        p["inputDifferences"].append("assets")
        q = audit.compact(p,True)
        self.assertFalse(q["passed"] or q["frames"][0]["sameHorizonInputs"])
        self.assertEqual(q["inputDifferences"],["assets"])
        with self.assertRaises(ValueError):
            audit.compact(comparison(False),True)

    def test_incomplete_and_contradictory_planes_are_rejected(self):
        for field in ("horizon","gbuffer0","replacement","cameraVelocity"):
            p = comparison()
            del p["frames"][0]["planes"][field]
            with self.assertRaises(ValueError):
                audit.compact(p,True)
        p = comparison()
        p["frames"][2]["planes"]["horizon"]["changedTiles"] = 1
        with self.assertRaises(ValueError):
            audit.compact(p,True)


if __name__ == "__main__":
    unittest.main()
