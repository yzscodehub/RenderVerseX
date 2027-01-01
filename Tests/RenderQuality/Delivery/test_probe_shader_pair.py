"""Negative controls for the geometry-invariant selection shader comparison."""
import struct
import unittest

import probe_shader_pair as probe


class ConditioningProof(unittest.TestCase):
    def test_only_executable_bytecode_may_change(self):
        scene = dict(asset="other",entry="Other",target="cs_6_0",export="Other",defines=[],
                     keySha256="a",permutationSha256="b",reflectionSha256="c",codeSha256="other")
        old = dict(scene,asset=probe.ASSET,entry="CSMain",export="CSMain",codeSha256="1")
        new = dict(old,codeSha256="2")
        before = {"a":old,"b":scene}
        after = dict(before,a=new)
        self.assertEqual(probe.probe_code(before,after,2)[0],"a")
        for changed in [before, {"a":new}, dict(after,c=scene), dict(after,b=dict(scene,codeSha256="z")),
                        dict(after,a=dict(new,reflectionSha256="q")),dict(after,a=dict(new,keySha256="r")),
                        dict(after,a=dict(new,permutationSha256="p"))]:
            with self.subTest(changed=changed),self.assertRaises(ValueError):
                probe.probe_code(before,changed,2)
        with self.assertRaises(ValueError):
            probe.probe_code(before,after)

    def test_known_instruction_boundaries_and_ids(self):
        def code(words):
            return struct.pack("<5I",0x07230203,0x00010500,0,12,0)+b"".join(struct.pack("<I",w) for w in words)
        decoration = [3*65536+71,10,42]
        self.assertEqual(probe.no_contraction(code([4*65536+1,*decoration])),0)
        self.assertEqual(probe.no_contraction(code(decoration)),1)
        for words in ([0],[4*65536+1,0],decoration*2,[3*65536+71,12,42],[3*65536+71,0,42]):
            with self.assertRaises(ValueError):
                probe.no_contraction(code(words))
        with self.assertRaises(ValueError):
            probe.no_contraction(code(decoration)+b"\0")


if __name__=="__main__":
    unittest.main()
