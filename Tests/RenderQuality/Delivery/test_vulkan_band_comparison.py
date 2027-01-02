"""The missing pre-reset frame cannot be concealed with a different launch."""
import unittest
import vulkan_band_comparison as audit


class PairedImages(unittest.TestCase):
    def rows(self):
        data = []
        for api,name in sorted(audit.KEYS):
            current = dict(run="new-"+name+api,bands=(dict(count=8) if api=="vulkan" else None),
                           controls=dict(tick=120),image="aaa",work=dict(hits=11))
            row = dict(api=api,scene=name,current=current)
            if (api,name) in audit.BOTH:
                row["prior"] = dict(current,run="old-"+name+api,bands=None)
            else:
                row["independent"] = [dict(run="repeat"+str(j),imageSha256="aaa",work=dict(hits=11))
                                      for j in (1,2)]
            data.append(row)
        return data

    def test_exact_comparison_and_visible_disagreement(self):
        self.assertTrue(audit.seal(self.rows()))
        rows = self.rows()
        pair = next(t for t in rows if "prior" in t)
        pair["current"]["image"] = "different"
        self.assertFalse(audit.seal(rows))
        self.assertTrue(pair["countsExact"])
        self.assertFalse(pair["pixelsExact"])
        rows = self.rows()
        missing = next(t for t in rows if "independent" in t)
        missing["independent"][1]["work"]["hits"] = 3
        self.assertFalse(audit.seal(rows))
        self.assertFalse(missing["countsExact"])

    def test_reject_duplicate_moved_or_fake_original(self):
        rows = self.rows()
        a = next(t for t in rows if "prior" in t)
        b = next(t for t in rows if "independent" in t)
        for wrong in (rows[:-1],rows[:-1]+[rows[0]]):
            with self.assertRaises(ValueError):
                audit.seal(wrong)
        b["prior"] = a["prior"]
        with self.assertRaises(ValueError):
            audit.seal(rows)
        del b["prior"]
        b["independent"][0]["run"] = b["independent"][1]["run"]
        with self.assertRaises(ValueError):
            audit.seal(rows)


if __name__=="__main__":
    unittest.main()
