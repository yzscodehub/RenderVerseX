import copy
import unittest
import xml.etree.ElementTree as ET

import verify_native as audit


def report(api="DX12"):
    root = ET.Element("testsuites", tests="1", failures="0")
    suite = ET.SubElement(root, "testsuite")
    case = ET.SubElement(suite, "testcase", classname=api + "Validation",
                         name=audit.CASE, status="run", result="completed")
    props = ET.SubElement(case, "properties")
    items = dict(Adapter="Hardware", Driver="1.0", AnalyticCases=audit.ANALYTIC_CASES,
                 Furnaces=len(audit.FURNACES), DirectionsPerFurnace=8192,
                 OutputRecords=8192 * len(audit.FURNACES) + audit.ANALYTIC_CASES,
                 SwappedFiberL1=0.02, PeakChannelEnergy=0.99661)
    anchors = {0: 0.95090, 1: 0.914604, 11: 0.99661}
    for i, name in enumerate(audit.FURNACES):
        items[f"Furnace{i}Case"] = name
        for channel in range(3):
            items[f"Furnace{i}Energy{channel}"] = anchors.get(i, 0.75)
    for key, value in items.items():
        ET.SubElement(props, "property", name=key, value=str(value))
    return root


class SurfaceNativeReceipt(unittest.TestCase):
    def test_polar_reference_converges_independently_of_pixel_grid(self):
        coarse, fine = audit.reference(16384), audit.reference()
        for name in coarse:
            self.assertAlmostEqual(coarse[name], fine[name], delta=3e-8)
        self.assertAlmostEqual(fine["single-scatter white conductor"], 0.91581243, places=7)
        self.assertAlmostEqual(fine["white dielectric"], 0.95094449, places=7)

    def test_require_executed_case_and_known_backend(self):
        doc = report()
        with self.assertRaises(ValueError):
            audit.parse_xml(ET.tostring(doc), "Vulkan")
        for name, value in (("status", "notrun"), ("result", "skipped"), ("name", "Other")):
            wrong = copy.deepcopy(doc)
            wrong.find(".//testcase").set(name, value)
            with self.assertRaises(ValueError):
                audit.parse_xml(ET.tostring(wrong), "DX12")
        ET.SubElement(doc.find(".//testcase"), "failure")
        with self.assertRaises(ValueError):
            audit.parse_xml(ET.tostring(doc), "DX12")

    def test_require_counts_finite_energies_and_unique_labels(self):
        for key, value in (("AnalyticCases", "0"), ("Furnaces", "12"),
                           ("OutputRecords", "8192"), ("DirectionsPerFurnace", "0"),
                           ("Furnace5Energy1", "nan"), ("Furnace1Energy0", "0.0"),
                           ("Furnace2Energy1", "1.02"), ("Furnace3Case", "wrong"),
                           ("PeakChannelEnergy", "1.0"), ("SwappedFiberL1", "0")):
            with self.subTest(key=key):
                doc = report()
                doc.find(f".//property[@name='{key}']").set("value", value)
                with self.assertRaises(ValueError):
                    audit.parse_xml(ET.tostring(doc), "DX12")
        doc = report()
        props = doc.find(".//properties")
        props.append(copy.deepcopy(props[0]))
        with self.assertRaises(ValueError):
            audit.parse_xml(ET.tostring(doc), "DX12")

    def test_same_wrong_answer_fails_even_when_backends_agree(self):
        left, right = (audit.parse_xml(ET.tostring(report(api)), api) for api in ("DX12", "Vulkan"))
        self.assertTrue(audit.compare(left, right)["passed"])
        with self.assertRaises(ValueError):
            audit.compare(left, dict(right, adapter="Other"))
        right["energies"]["cloth"][1] -= 0.01
        with self.assertRaises(ValueError):
            audit.compare(left, right)
        left["energies"]["white dielectric"][0] = 0.3
        with self.assertRaises(ValueError):
            audit.compare(left, left)


if __name__ == "__main__":
    unittest.main()
