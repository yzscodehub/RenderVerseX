"""Synthetic timeline and slot mutation tests. No rendering or disk output."""
from io import StringIO
import unittest

import numpy as np

import verify as v


def fixture(policy="flight-pair",first=0):
    camera = v.zones.cameras()["poses"]
    poses = [dict(p,tick=i+1) for i,p in enumerate((camera[0],camera[1],camera[148],camera[149]))]
    rows,flights = [],[]
    for i in range(4):
        tick = i+1
        rows.append(dict(tick=tick,completion=90+tick,resident=i//2,peak=i//2,published=i//2,evicted=0,
                         uploadedBytes=(i//2)*56,uploads=int(i==2),detailBytes=56*int(i==2),
                         rootBytes=5016*int(i==0)))
        flights.append(dict(tick=tick,frameSlot=(first+i)%2,completion=90+tick,
                            lastSubmitted=tick+int(policy=="flight-pair" and tick%2==1),
                            readyBeforeWait=i%2,waitNs=10*i))
    feedback = np.array([[[0,3],[4,4]],[[0,3],[4,4]],[[0,0],[4,4]],[[0,0],[1,3]]],dtype=np.uint8)
    return policy,poses,rows,flights,feedback


class FlightTests(unittest.TestCase):
    def test_both_start_slots_and_depths(self):
        for policy in v.POLICIES:
            for start in (0,1):
                answer = v.verify_pairs(*fixture(policy,start))
                self.assertEqual(answer["distinctDemandPairs"],[[3,4]])
                self.assertEqual(answer["maxSubmittedDepth"],1 if policy=="serial-pair" else 2)
                self.assertEqual(answer["secondFrameSubmittedBeforeWait"],0 if policy=="serial-pair" else 2)
                self.assertEqual(answer["waitTotalNs"],60)
                self.assertEqual(answer["readyBeforeWait"],2)

    def test_csv(self):
        header = ",".join(v.COLUMNS)+"\n"
        line = "1,0,80,2,1,0\n"
        self.assertEqual(v.flight_rows(StringIO(header+line))[0]["completion"],80)
        for invalid in (header[1:]+line,header+line[:-3],header+line.replace("80","-1"),
                        header+line.replace("80",str(2**64)),header+line.replace("80","1.5")):
            with self.subTest(invalid=invalid),self.assertRaises(ValueError):
                v.flight_rows(StringIO(invalid))

    def test_receipt_not_slot_number_alone(self):
        for i,k,value in ((0,"lastSubmitted",1),(1,"lastSubmitted",3),(1,"frameSlot",0),
                          (2,"frameSlot",1),(2,"completion",92),(3,"tick",3),
                          (0,"readyBeforeWait",2),(1,"waitNs",-1)):
            args = fixture()
            args[3][i][k] = value
            with self.subTest(i=i,k=k),self.assertRaises(ValueError):
                v.verify_pairs(*args)
        args = fixture("serial-pair")
        args[3][0]["lastSubmitted"] = 2
        with self.assertRaises(ValueError):
            v.verify_pairs(*args)

    def test_completion_order_and_length(self):
        args = fixture()
        args[2][1]["completion"] = args[3][1]["completion"] = 91
        with self.assertRaises(ValueError):
            v.verify_pairs(*args)
        for index in (1,2,3):
            args = fixture()
            args[index].pop()
            with self.assertRaises(ValueError):
                v.verify_pairs(*args)

    def test_immutable_follower(self):
        for k in (*v.IMMUTABLE,"uploads","detailBytes","rootBytes"):
            args = fixture()
            args[2][3][k] += 1
            with self.subTest(k=k),self.assertRaises(ValueError):
                v.verify_pairs(*args)
        args = fixture()
        args[1][1]["cut"] = True
        with self.assertRaises(ValueError):
            v.verify_pairs(*args)
        args = fixture()
        args[4][1,0,1] = 2
        with self.assertRaises(ValueError):
            v.verify_pairs(*args)

    def test_motion_must_separate_readbacks(self):
        pair = {"149":dict(slot=0,completion=70,cut="a",depth="x"),
                "150":dict(slot=1,completion=71,cut="b",depth="y")}
        v.check_moving_depth(pair)
        for key in pair["149"]:
            other = dict(pair["150"])
            other[key] = pair["149"][key]
            with self.subTest(k=key),self.assertRaises(ValueError):
                v.check_moving_depth({"149":pair["149"],"150":other})

    def test_arm_match_is_demand_not_selected(self):
        def arm(value):
            return dict(device="gpu",demand="same",depth={"1":{"depth":"root"}},feedback=str(value),
                        submission=dict(meanWaitNs=value),fallback=value,totals=dict(uploadedBytes=4*value),
                        phases={"return":dict(fallback=value,cpu=dict(waitTotalNs=value))})
        arms = {k:arm(i) for i,k in enumerate((*v.POLICIES,"damaged"))}
        self.assertEqual(v.compare(arms)["fallbackDelta"],1)
        for key in ("device","demand"):
            with self.subTest(key=key),self.assertRaises(ValueError):
                v.compare(dict(arms,damaged=dict(arms["damaged"],**{key:"foreign"})))


if __name__=="__main__":
    unittest.main()
