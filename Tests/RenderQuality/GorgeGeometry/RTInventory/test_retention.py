import unittest

from retention import MARKER,checked_journal,totals


class TestPublication(unittest.TestCase):
    output = MARKER+"11 0 100 11 100 48 0\n"+MARKER+"12 1 101 11 100 48 1\n"+MARKER+"13 2 102 13 102 60 0\n"
    frames = {t+11:dict(tick=t,completion=100+t,qualified=1) for t in range(3)}

    def test_hit_and_refresh(self):
        record=totals(self.output,self.frames,13,"retain",3)
        self.assertEqual(record["totalCopyBytes"],108)
        self.assertEqual(record["rebuildTicks"],[1,3])
        self.assertEqual(record["fullCopyBytes"],156)

    def test_reject_truncated_or_mixed_journals(self):
        self.assertEqual(checked_journal(self.output+"RVX_PACK_END 3\n"),self.output.rstrip())
        for s in (self.output,self.output+"RVX_PACK_END 2\n","[debug]\n"+self.output+"RVX_PACK_END 4\n"):
            with self.assertRaises(ValueError):
                checked_journal(s)

    def test_reject_unsubmitted_or_aliased_origins(self):
        for data in ("12 1 101 10 99 48 1","12 1 101 11 101 48 1","12 1 101 11 100 49 1",
                     "12 1 101 12 101 48 1","12 1 102 11 100 48 1","12 2 101 11 100 48 1"):
            with self.subTest(data=data),self.assertRaises(ValueError):
                totals(self.output.replace("12 1 101 11 100 48 1",data),self.frames,13,"retain",3)

    def test_unverified_source_before_route(self):
        output=MARKER+"10 7 98 10 98 48 0\n"+self.output.replace("12 1 101 11 100","12 1 101 10 98")
        with self.assertRaises(ValueError):
            totals(output,self.frames,13,"retain",3)
        frames={**self.frames,10:dict(tick=7,completion=98,qualified=1)}
        self.assertEqual(totals(output,frames,13,"retain",3)["hits"],1)

    def test_only_materialized_sets_can_be_published(self):
        with self.assertRaises(ValueError):
            totals(self.output.replace("13 102 60 0","12 101 48 1"),self.frames,13,"retain",3)
        with self.assertRaises(ValueError):
            totals(self.output,self.frames,13,"cold",3)

    def test_no_mixed_or_missing_frames(self):
        for s in (self.output*2, self.output.split("\n",1)[1],self.output+"RVX_PACK_REJECT 4\n"):
            with self.assertRaises(ValueError):
                totals(s,self.frames,13,"retain",3)


if __name__=="__main__":
    unittest.main()
