from pathlib import Path
import tempfile
import unittest

import preview


def sample():
    traffic = dict(pageHits=20, pageReads=10, requestedPages=30, readBytes=655360, uploadedBytes=360,
                   statuses=dict(ready=4))
    frames = [dict(tick=t, csmExact=True, velocityExact=True, colorExact=True, drawIdentityExact=True,
                   savedMainTriangles=48, pixelDifferences=dict(albedo=0, normal=0, emissive=0, material=0, depth=0))
              for t in (898, 899, 900)]
    return dict(passed=True, kind="preview", pageBudget=12, comparisons=frames,
                runs=[dict(tag="900-source"), dict(tag="900-stream", stream=traffic)])


class PreviewTests(unittest.TestCase):
    def test_fresh_name_for_each_output(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary).resolve()
            self.assertEqual(len(preview.outputs("a"*25, root)[1].name), 29)
            for bad in ("", "../outside", "upper/other", "a"*26, "ab.c", "C:other"):
                with self.assertRaises(ValueError):
                    preview.outputs(bad, root)
            for i in range(3):
                tag = "new-"+str(i)
                preview.outputs(tag, root)[i].mkdir()
                with self.assertRaises(ValueError):
                    preview.outputs(tag, root)

    def test_preview_is_not_timing_or_full_optical_proof(self):
        self.assertEqual(preview.checked_summary(sample())["coldPageRequests"], 10)
        for change in (dict(passed=False), dict(kind="capture"), dict(kind="timing"), dict(pageBudget=38),
                       dict(comparisons=sample()["comparisons"][:2])):
            with self.assertRaises(ValueError):
                preview.checked_summary(dict(sample(), **change))

    def test_requires_optical_identity_and_actual_shortening(self):
        for field in ("velocityExact", "csmExact", "drawIdentityExact", "colorExact", "savedMainTriangles"):
            doc = sample()
            for row in doc["comparisons"]:
                row[field] = 0
            with self.assertRaises(ValueError):
                preview.checked_summary(doc)
        doc = sample()
        doc["comparisons"][0]["pixelDifferences"]["depth"] = 1
        with self.assertRaises(ValueError):
            preview.checked_summary(doc)

    def test_rejects_unbalanced_or_poisoned_traffic(self):
        for change in (dict(pageReads=0), dict(statuses=dict(failed=1)), dict(uploadedBytes=0),
                       dict(requestedPages=299)):
            doc = sample()
            doc["runs"][1]["stream"].update(change)
            with self.assertRaises(ValueError):
                preview.checked_summary(doc)


if __name__ == "__main__":
    unittest.main()
