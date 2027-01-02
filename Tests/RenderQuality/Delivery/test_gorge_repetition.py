"""Synthetic controls for cross-round sampling diagnostics. No engine or external inputs."""
from copy import deepcopy
import json
import unittest
from unittest.mock import patch

import numpy as np

import gorge_repetition as repeat
from test_gorge_sampling import window, rgb


def pixels(state, row):
    image = rgb(state,row)
    if row.get("changed"):
        image[1,2] = [12,211,42]
        image[3,3] += 1
    return image


def synthetic(changes=()):
    reports = {}
    for which in repeat.ROUNDS:
        observations = {}
        for arm in repeat.audit.ARMS:
            run = window(arm)
            run.update(run=f"{which}-window-{arm}-vulkan",endpointCounts={"drawPacketBuildCount":3},
                       finalFrameIdentity={"frameSequence":run["frames"][-1]["frameSequence"]},
                       finalViewIdentity={"cameraEntityPacked":1})
            observations[arm] = run
            for row in run["frames"]:
                row.update(temporalEpoch=2,sourceSceneRevision=10,configurationRevision=3,surfaceGeneration=1,
                           sceneRuntimeId=1,transparentOrderHash=17,changed=(which,arm,row["tick"]) in changes)
                row["imageSha256"] = repeat.audit.digest(pixels(run,row).tobytes())
        with patch.object(repeat.audit,"read_rgb",pixels):
            pairs = [repeat.audit.compare(a,b,observations) for a,b in repeat.audit.EXACT+repeat.audit.DENSITY]
        passed = all(p["passed"] for p in pairs)
        reports[which] = dict(observations=observations,comparisons=pairs,qualityPassed=passed,passed=passed,
                              product={},selection={k:v["run"] for k,v in observations.items()})
    return reports


def compare(reports):
    for doc in reports.values():
        repeat.verify_optical(doc)
    with patch.object(repeat.audit,"read_rgb",pixels):
        groups = {name:repeat.density_group(arms,reports) for name,arms in repeat.GROUPS.items()}
    return groups,repeat.summarize(reports,groups)


class SpatialChecks(unittest.TestCase):
    def test_bounds_histogram_thresholds_and_rgb8_range(self):
        left = np.zeros((3,5,3),np.uint8)
        right = left.copy()
        left[0,2,1] = 255
        right[1,1,0] = 16
        right[2,3,2] = 17
        right[1,2,1] = 32
        right[2,1] = 33
        info,_ = repeat.spatial(left,right)
        self.assertEqual(info["histogram"],{"0":10,"16":1,"17":1,"32":1,"33":1,"255":1})
        self.assertEqual(info["peakXY"],[2,0])
        self.assertEqual(info["maxChannel"],255)
        self.assertEqual(info["regions"]["over0"],dict(pixels=5,box=[1,0,3,3]))
        self.assertEqual(info["regions"]["over16"]["pixels"],4)
        self.assertEqual(info["regions"]["over32"],dict(pixels=2,box=[1,0,2,3]))
        self.assertAlmostEqual(info["meanAbsoluteChannelError"],(255+16+17+32+3*33)/45)
        self.assertEqual(repeat.spatial(right,left)[0],info)
        empty,_ = repeat.spatial(left,left)
        self.assertIsNone(empty["peakXY"])
        self.assertEqual(empty["regions"]["over0"],dict(pixels=0,box=None))
        with self.assertRaises(ValueError):
            repeat.spatial(left,right.astype(np.int16))

    def test_packed_overlap_counts_positions_and_never_includes_padding(self):
        def bits(indices):
            selected = np.isin(np.arange(13),indices)
            return dict(over0=(len(indices),np.packbits(selected) if indices else None))
        delta = repeat.overlap(bits([0,4,12]),bits([4,7,12]))["over0"]
        self.assertEqual(delta,dict(previousPixels=3,currentPixels=3,samePixel=2,added=1,removed=1,iou=.5))
        self.assertEqual(repeat.overlap(bits([]),bits([3]))["over0"]["iou"],0)
        self.assertIsNone(repeat.overlap(bits([]),bits([]))["over0"]["iou"])


class RepetitionTests(unittest.TestCase):
    def test_all_pairs_once_and_one_decode_per_distinct_image_per_density_and_tick(self):
        reports = synthetic()
        with patch.object(repeat.audit,"read_rgb",side_effect=pixels) as reader:
            groups = {k:repeat.density_group(arms,reports) for k,arms in repeat.GROUPS.items()}
        self.assertEqual(reader.call_count,6)
        summary = repeat.summarize(reports,groups)
        self.assertTrue(summary["strictPassed"])
        self.assertTrue(summary["sameArmRepeatable"])
        for group in groups.values():
            pairs = group["pairs"]
            self.assertEqual(len({(p["left"],p["right"]) for p in pairs}),15)
            self.assertEqual(sum(p["kind"] == "repeat" for p in pairs),3)
            self.assertEqual(sum(p["kind"] == "cross" for p in pairs),6)
            self.assertEqual(sum(p["kind"] == "within" for p in pairs),6)
            self.assertTrue(all(len(p["frames"]) == 3 for p in pairs))

    def test_an_exact_second_round_cannot_erase_the_first_failure(self):
        reports = synthetic({("first","alpha",899),("first","both",898),("first","both",899)})
        groups,summary = compare(reports)
        self.assertEqual(summary["originalPassed"],dict(first=False,second=True))
        self.assertFalse(summary["strictPassed"])
        self.assertFalse(summary["sameArmRepeatable"])
        self.assertEqual(summary["repeatability"]["alpha"]["firstDivergenceTick"],899)
        self.assertEqual(summary["repeatability"]["alpha"]["imageDriftTicks"],[899])
        self.assertEqual(summary["repeatability"]["both"]["imageDriftTicks"],[898,899])
        self.assertTrue(summary["repeatability"]["compare"]["strictPassed"])
        both, = (p for p in groups["shared"]["pairs"] if p["left"] == "first/both" and p["kind"] == "repeat")
        self.assertEqual(both["frames"][1]["adjacentOverlap"]["over0"]["samePixel"],2)
        self.assertEqual(both["frames"][2]["adjacentOverlap"]["over0"]["removed"],2)
        self.assertEqual(both["frames"][0]["peakRGB"][0],[12,211,42])

    def test_two_internally_consistent_rounds_can_diverge_together(self):
        reports = synthetic({("second",arm,900) for arm in repeat.audit.ARMS})
        _,summary = compare(reports)
        self.assertTrue(summary["originalStrictPassed"])
        self.assertFalse(summary["strictPassed"])
        self.assertFalse(summary["allSameDensityPairsPassed"])
        self.assertFalse(summary["sameArmRepeatable"])

    def test_repeated_images_do_not_hide_changed_paths_or_work(self):
        reports = synthetic()
        a = reports["first"]["observations"]["full"]["frames"][0]
        b = deepcopy(a)
        rgb8,_ = repeat.spatial(pixels({},a),pixels({},a))
        b.update(frameSequence=a["frameSequence"]+99,drawPlanHash=0,sourceSceneRevision=55)
        b["sceneGI"]["sampling"]["maskCandidates"] += 13
        info = repeat.compare_row(a,b,rgb8,[])
        self.assertTrue(info["passed"])
        self.assertEqual(info["candidateDelta"]["maskCandidates"],13)
        self.assertEqual(set(info["identityDifferences"]),{"frameSequence","drawPlanHash","sourceSceneRevision"})
        for source,key in ((b,"jitterX"),(b,"shadowDraws"),(b["diffuseGI"],"rays"),(b["diffuseGI"],"hits"),
                           (b["sceneGI"],"shadowRays"),(b["sceneGI"],"lightEvaluations"),
                           (b["sceneGI"]["sampling"],"tracedReceivers")):
            with self.subTest(key=key),patch.dict(source,{key:source[key]+1}):
                self.assertFalse(repeat.compare_row(a,b,rgb8,[])["passed"])
        self.assertFalse(repeat.compare_row(a,b,rgb8,["profileHash"])["passed"])

    def test_missing_reordered_or_relabelled_checks_are_rejected(self):
        reports = synthetic()
        original = reports["first"]
        for change in (dict(passed=False),dict(comparisons=original["comparisons"][:-1]),
                       dict(comparisons=[original["comparisons"][0]]*7)):
            with patch.dict(original,change), self.assertRaises(ValueError):
                repeat.verify_optical(original)
        row = original["comparisons"][-1]["frames"][0]
        with patch.dict(row["error"]["values"],p95=5), self.assertRaises(ValueError):
            repeat.verify_optical(original)
        first = original["comparisons"][0]["frames"][0]
        with patch.dict(first,differentPixels=1), self.assertRaises(ValueError):
            compare(reports)

    def test_replay_uses_report_selection_including_explicit_reruns(self):
        report = synthetic()["second"]
        tag = "sample05r-window-compare-shared-vulkan-r1"
        report["selection"]["compare-shared"] = tag
        report["observations"]["compare-shared"]["run"] = tag
        for state in report["observations"].values():
            state["passes"] = {str(k):v for k,v in state["passes"].items()}
            state.pop("endpointCounts")
            state["reportSha256"] = "a"*64
        def capture(run,api,arm,*args):
            record = deepcopy(report["observations"][arm])
            self.assertEqual(run,record["run"])
            record["passes"] = {int(k):v for k,v in record["passes"].items()}
            return record
        raw = json.dumps(dict(renderDiagnostics=dict(opaqueInstancingExecutedPacketCount=3,
                          drawPacketBuildCount=3,gpuScenePublishedObjectCount=3))).encode()
        with patch.object(repeat,"read_report",return_value=report), \
                patch.object(repeat.audit,"capture",side_effect=capture) as read, \
                patch.object(repeat,"checked_bytes",return_value=raw):
            repeat.replay("sample05r","vulkan",{},{},{},{})
        self.assertEqual([call.args[0] for call in read.call_args_list],list(report["selection"].values()))
        self.assertNotIn(tag.removesuffix("-r1"),[c.args[0] for c in read.call_args_list])


if __name__ == "__main__":
    unittest.main()
