import unittest
import paired_work as p


def fixture():
    return [[dict(tick=p.run.FIRST_TICK+i,direct=(10,),memory=(150,15),timing=(8.,5.,2.,7.))
             for i in range(11)] for _ in range(4)]


class PairedWorkTests(unittest.TestCase):
    def test_order_matches_do_not_imply_shared(self):
        runs = fixture()
        for i in (2,3):
            runs[i][5]["memory"] = (100,15)
        s = p.groups(runs)
        self.assertEqual(len(s["order1"]),11)
        self.assertEqual(len(s["order2"]),11)
        self.assertEqual(len(s["shared"]),10)
        self.assertEqual(s["neighbors"],[2,8])

    def test_isolate_transfers_and_allocations(self):
        runs = fixture()
        runs[1][0]["memory"] = (150,14)
        runs[2][1]["memory"] = (75,15)
        s = p.groups(runs)
        self.assertEqual(s["order1"],list(range(1,11)))
        self.assertNotIn(1,s["order2"])
        self.assertEqual(s["shared"],list(range(2,11)))

    def test_do_not_synthesize_zero_sample_metrics(self):
        self.assertIsNone(p.summary([],[],[]))
        self.assertEqual(p.summary(*fixture()[:2],[3])["cpu"]["after"]["meanMs"],5.)

    def test_foreign_timeline_or_work(self):
        for key,value in (("tick",1234),("direct",(11,))):
            data = fixture()
            data[0][3][key] = value
            with self.assertRaises((RuntimeError,ValueError)):
                p.groups(data)


if __name__=="__main__":
    unittest.main()
