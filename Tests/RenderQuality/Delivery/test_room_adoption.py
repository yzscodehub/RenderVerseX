"""Separate local frame serials from actual frozen entity and draw values."""
import unittest

import room_adoption as audit


class TestRoomAdoption(unittest.TestCase):
    def rows(self,sky_first):
        values = [(68,60,1083841660),(70,62,1083817255),(71,63,1083817255)]
        if sky_first:
            values = [(68,61,1083841660),(71,64,1083817255),(70,63,1083817255)]
        result = []
        for j,(mesh,i,depth) in enumerate(values):
            row = {k:"0" for k in audit.PARAMETERS}
            row.update(object=str(audit.object_id(i)),objectIndex=str(j),primitive=str(j),mesh=str(mesh),
                       key=str(i),ordinal=str(j),source=str(j),depth=str(depth))
            row['key'] = str(audit.draw_key(row))
            result.append(row)
        return result

    def test_known_entities(self):
        self.assertEqual(audit.object_id(60),7585231174476313998)
        self.assertEqual(audit.object_id(61),17957402072601823825)
        self.assertEqual(audit.object_id(63),16599329611010181707)
        self.assertEqual(audit.object_id(64),2660224262504341362)
        before = audit.order(self.rows(False))
        after = audit.order(self.rows(True))
        self.assertEqual(before["byMesh"],after["byMesh"])
        self.assertEqual(after["drawOrder"],[68,71,70])
        self.assertNotEqual(before["indices"],after["indices"])

    def test_reject_other_mapping_and_wrong_order(self):
        for field,value in (("object","0"),("object",str(audit.object_id(40))),("mesh","70"),
                            ("ordinal","2"),("depth","1")):
            rows = self.rows(True)
            rows[1][field] = value
            with self.assertRaises(ValueError):
                audit.order(rows)
        rows = self.rows(True)
        for k in ("mesh","object"):
            rows[1][k],rows[2][k] = rows[2][k],rows[1][k]
        with self.assertRaises(ValueError):
            audit.order(rows)

    def test_reject_mixed_windows(self):
        def serialize(frame,rows):
            return "\n".join(audit.DRAW+" frame="+str(frame)+" request="+str(frame-24)+" "+" ".join(
                k+"="+v for k,v in r.items()) for r in rows)
        one = serialize(25,self.rows(True))
        two = serialize(26,self.rows(True))
        self.assertEqual(audit.transparent(one+"\n"+two,26,2)["indices"],[61,63,64])
        for text in (one,two,one+"\n"+two.replace("request=2","request=1"),one+"\n"+one,one+"\n"+serialize(26,self.rows(False))):
            with self.assertRaises(ValueError):
                audit.transparent(text,26,2)

    def test_require_terminal_opaque_record(self):
        first = "[02:30:44] [CORE] [debug] RVX_CAPTURE_OPAQUE_ORDER frame=81 request=1 hash=31"
        last = first.replace("81","82").replace("request=1","request=2")
        self.assertEqual(audit.opaque(first,81,1),[31])
        self.assertEqual(audit.opaque(first+"\n"+last,82,2),[31,31])
        for message in ("",first,last,last+"\n"+first,first+"\n"+first):
            with self.assertRaises(ValueError):
                audit.opaque(message,82,2)


if __name__=="__main__":
    unittest.main()
