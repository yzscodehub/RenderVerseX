"""Boundaries used by the native frame viewer."""
import base64
import math
import re
import sys
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch
import zlib

import profile_viewer as view


class Review(unittest.TestCase):
    def test_byte_packet_is_the_original_p6(self):
        raw = b"P6\n2 1\n255\n"+bytes((0,2,255,9,5,13))
        self.assertEqual(view.image_identity(raw,2,1),len(raw)-6)
        result = view.packet(raw,view.digest(raw))
        found = re.fullmatch(rb'window\.RVXFrame\("([0-9a-f]{64})","([a-zA-Z0-9+/=]+)"\);\n',result)
        self.assertIsNotNone(found)
        self.assertEqual(zlib.decompress(base64.b64decode(found[2],validate=True)),raw)
        self.assertEqual(found[1].decode(),view.digest(raw))
        with self.assertRaises(ValueError):
            view.packet(raw,"a"*64)
        for wrong in (raw[1:],raw[:-1],raw+b"\0",raw.replace(b"255",b"254")):
            with self.assertRaises(ValueError):
                view.image_identity(wrong,2,1)

    def test_driver_samples_never_imply_a_peak_without_observations(self):
        fields = dict(fps=[22.]*4,presentP95Ms=[52.]*4,gpuMeanMs=[46.]*4,
                      rounds=4,memoryQueries=40,sampledPeakDeviceLocalUsageBytes=998877)
        self.assertEqual(view.timing(fields)["usage"],998877)
        valid = dict(fields,memoryQueries=0,sampledPeakDeviceLocalUsageBytes=None)
        self.assertIsNone(view.timing(valid)["usage"])
        self.assertEqual(view.timing(dict(fields,sampledPeakDeviceLocalUsageBytes=0))["usage"],0)
        for change in (dict(fps=[20]*3),dict(fps=[True]*4),dict(gpuMeanMs=[math.inf]*4),
                       dict(memoryQueries=0),dict(memoryQueries=39),dict(rounds=3),
                       dict(sampledPeakDeviceLocalUsageBytes=-1),dict(sampledPeakDeviceLocalUsageBytes=True)):
            with self.assertRaises(ValueError):
                view.timing(dict(fields,**change))

    def test_coverage_rejects_duplicate_targets_and_process_reuse(self):
        items = [dict(scene=scene,api=api,profile=role,run=str(i))
                 for i,(scene,api,role) in enumerate(sorted(view.KEYS))]
        view.full_coverage(items)
        self.assertEqual(len(items),40)
        self.assertEqual({role for _,_,role in view.KEYS},{"rt","cine","uhd1","uhd","uhd4"})
        self.assertEqual(set(view.CLOCK_SIZE),{"cine","uhd"})
        for wrong in (items[:-1],items[:-1]+[items[0]],items[:-1]+[dict(items[-1],run=items[0]["run"])]):
            with self.assertRaises(ValueError):
                view.full_coverage(wrong)

    def test_stability_is_bound_to_both_images_and_the_product(self):
        hashes = dict(inputs="4"*64, hero="1"*64, uhd="3"*64)
        common = dict(adapter=view.matrix.GPU, errors=[], sourceCommit="0"*40, executableSha256="B"*64)
        host = dict(common, inputCount=353, archiveSha256=hashes["inputs"], prefix="gallery56")
        data = dict(hero=dict(common, schema="RVX.SceneTransport.v1", short=False, baselineSha256="2"*64),
                    uhd=dict(host, schema="RVX.CinematicUHD.v1", heroSha256=hashes["hero"]),
                    stability=dict(host, schema="RVX.CinematicStability.v1", numericEvidenceValid=True, launchCount=40,
                                   historyFrames=64, endpointPairs=8, sensitivityPairs=16, endpointExact=False,
                                   heroSha256=hashes["hero"], uhdSha256=hashes["uhd"], endpointMismatches=["one"],
                                   controlsMatched=False, controlDrift=["one"]))
        data["clock-check"] = dict(host, schema="RVX.CinematicCost.v1", memoryEvidenceComplete=False,
                                   baselineSha256="2"*64, evaluatesRealtimeBudget=False, processCount=64,
                                   measuredFrameCount=19200)
        view.validate_sources(data, hashes, "gallery56")
        for role, field in (("clock-check","archiveSha256"),("uhd","archiveSha256"),("stability","uhdSha256"),
                            ("stability","heroSha256"),("stability","endpointExact"),("stability","controlsMatched"),
                            ("stability","sourceCommit"),("stability","executableSha256")):
            altered = {k:dict(row) for k,row in data.items()}
            altered[role][field] = True if type(data[role][field]) is bool else "f"*64
            with self.assertRaises(ValueError):
                view.validate_sources(altered, hashes, "gallery56")
        current = {k:dict(row, prefix="gallery56d") for k,row in data.items()}
        current["stability"].update(bandEndpoints=4,lobeEndpoints=8)
        view.validate_sources(current, hashes, "gallery56d")
        for field,different in (("bandEndpoints",3),("lobeEndpoints",7)):
            altered = {k:dict(row) for k,row in current.items()}
            altered["stability"][field] = different
            with self.assertRaises(ValueError):
                view.validate_sources(altered, hashes, "gallery56d")

    def test_sensitivity_rejects_switched_captures(self):
        study = dict(history=dict(endpoint=dict(referenceSha256="5"*64)),
                     uhd=dict(relativeTo4spp={"2":dict(observedSha256="6"*64)}))
        for profile in ("cine", "uhd"):
            with self.assertRaises(ValueError):
                view.stability_details(study, "0"*64, profile)
        self.assertIsNone(view.stability_details(study, "0"*64, "rt"))

    def test_4k_sensitivity_preserves_independent_sample_count_roles(self):
        def pair(spp):
            return dict(reference="real-4", observed=f"real-{spp}", referenceSha256="4"*64,
                        observedSha256=str(spp)*64,rgb8Exact=False,
                        controls=dict(matched=True,executionGraphExact=False),
                        regions=dict(all=dict(differentPixels=10,meanAbsRGB=.02)))
        study=dict(uhd=dict(relativeTo4spp={str(spp):pair(spp) for spp in (1,2)}))
        for role,spp,wanted in (("uhd1",1,[1]),("uhd",2,[2]),("uhd4",4,[1,2])):
            rows=view.stability_details(study,str(spp)*64,role,f"real-{spp}")["comparisons"]
            self.assertEqual([row["spp"] for row in rows],wanted)
            self.assertTrue(all(row["topologyExact"] is False for row in rows))
            for invalid in ((str(spp)*64,"unrelated"),("0"*64,f"real-{spp}")):
                with self.assertRaises(ValueError):
                    view.stability_details(study,invalid[0],role,invalid[1])

    def test_recovered_queue_receipt_binds_only_the_d_vulkan_4_spp_study(self):
        correct = dict(groups=2,completed=16,routes=dict(plan=16))
        replay = Mock(return_value=correct)
        with patch.dict(sys.modules,{"vulkan_segments":SimpleNamespace(check_segments=replay)}):
            for role in ("gallery56c-uhd-spp4-vulkan","gallery56d-uhd-spp4-dx12",
                         "gallery56d-uhd-pair-vulkan","gallery56d-uhd-spp1-vulkan"):
                self.assertIsNone(view.segment_evidence("raw",role))
            replay.assert_not_called()
            self.assertEqual(view.segment_evidence("raw",view.SEGMENT_RUN),correct)
            replay.assert_called_once_with("raw")
            for change in (dict(groups=0),dict(completed=15),dict(routes=dict(plan=15)),
                           dict(routes=dict(unknown=16)),dict(routes=dict(plan=True,single=15))):
                replay.return_value = dict(correct,**change)
                with self.assertRaises(ValueError):
                    view.segment_evidence("raw",view.SEGMENT_RUN)

    def test_text_cannot_close_the_evidence_payload(self):
        self.assertNotIn(b"</script><script>bad",view.page(dict(source="</script><script>bad")))


if __name__=="__main__":
    unittest.main()
