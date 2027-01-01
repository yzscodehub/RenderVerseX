"""Prove the measured fog change cannot admit a different final program."""
import copy
import struct
import unittest
from unittest.mock import patch

import media_programs as audit


def inventory():
    stages = {}
    for j in range(172):
        name = audit.ENTRIES[j] if j < 4 else "CSMain"
        stages[str(j)] = dict(asset=audit.ASSET if j < 4 else "Other.hlsl",entry=name,
                              export=name,defines=[],target="cs_6_0",keySha256=f"{j+1:064x}",
                              permutationSha256=f"{j+1001:064x}",reflectionSha256=f"{j+2001:064x}",
                              codeSha256=f"{j+3001:064x}",runtimeIdentity=f"{j+4001:064x}")
    return stages


def resource(name,slot,kind):
    label = name.encode()
    return struct.pack("<I",len(label))+label+struct.pack("<4I",0,slot,kind,1)


def reflected(desc):
    return struct.pack("<2I",1,len(desc))+b"".join(desc)+bytes(12)


def versions():
    previous = inventory()
    current = copy.deepcopy(previous)
    before,after = {},{}
    for ordinal,entry in enumerate(audit.ENTRIES):
        old = previous[str(ordinal)]
        new = current["n"+str(ordinal)] = current.pop(str(ordinal))
        rows = [resource("R"+str(k),k,4) for k in range(6)]
        if entry==audit.INJECT:
            rows.extend(resource("R"+str(k),k,4) for k in range(6,10))
            rows.insert(3,resource("FroxelLinearClampSampler",15,6))
        before[entry] = reflected(rows)
        if entry==audit.INJECT:
            del rows[3]
        if entry==audit.COMPOSITE:
            rows.insert(4,resource("FroxelExposureStateBuffer",16,8))
        after[entry] = reflected(rows)
        old.update(permutationSha256=audit.digest(audit.permutation([])),reflectionSha256=audit.digest(before[entry]))
        new.update(defines=list(audit.LAYOUT),permutationSha256=audit.digest(audit.permutation(audit.LAYOUT)),
                   runtimeIdentity=f"{ordinal+7001:064x}",reflectionSha256=audit.digest(after[entry]))
        if entry in (audit.INJECT,audit.COMPOSITE):
            new.update(codeSha256=f"{ordinal+6001:064x}")
    return previous,current,before,after


class Isolation(unittest.TestCase):
    def setUp(self):
        self.before,self.after,self.old,self.new = versions()

    def check(self):
        return audit.allowed_delta(self.before,self.after,self.old,self.new)

    def test_only_four_new_layout_requests_and_measured_changes(self):
        result = self.check()
        self.assertEqual(result["unchangedFromGallery"],165)
        self.assertEqual(result["unchanged"],168)
        self.assertEqual(result["changed"],4)
        self.assertTrue(result["stages"][audit.INJECT]["codeChanged"])
        self.assertTrue(result["stages"][audit.COMPOSITE]["codeChanged"])
        for i in range(4):
            altered = copy.deepcopy(self.after)
            altered[str(i)] = altered.pop("n"+str(i))
            with self.assertRaises(ValueError):
                audit.allowed_delta(self.before,altered,self.old,self.new)
        self.after["171"]["runtimeIdentity"] = "1"*64
        with self.assertRaises(ValueError):
            self.check()

    def test_every_binding_and_runtime_field_is_bound(self):
        for key in audit.display.ABI:
            for role in ("n0","n3","171"):
                altered = copy.deepcopy(self.after)
                altered[role][key] = "unknown"
                with self.subTest(role=role,key=key),self.assertRaises(ValueError):
                    audit.allowed_delta(self.before,altered,self.old,self.new)
        for role in ("0","3"):
            altered = copy.deepcopy(self.after)
            altered["n"+role]["codeSha256"] = self.before[role]["codeSha256"]
            with self.assertRaises(ValueError):
                audit.allowed_delta(self.before,altered,self.old,self.new)

    def test_exact_composite_srv_and_signature(self):
        saved = self.new[audit.COMPOSITE]
        for changed in (saved+b"changed",saved[:-1],self.old[audit.COMPOSITE],
                        saved.replace(b"FroxelExposureStateBuffer",b"FroxelExposureStateBuffEr"),
                        saved.replace(struct.pack("<4I",0,16,8,1),struct.pack("<4I",0,17,8,1))):
            self.new[audit.COMPOSITE] = changed
            self.after["n3"]["reflectionSha256"] = audit.digest(changed)
            with self.assertRaises(ValueError):
                self.check()

    def test_only_s15_may_disappear_on_the_new_integer_shadow_loads(self):
        sampler = resource("FroxelLinearClampSampler",15,6)
        retained = self.old[audit.INJECT]
        self.assertEqual(audit.trimmed_sampler(retained),self.new[audit.INJECT])
        self.new[audit.INJECT] = retained
        self.after["n0"]["reflectionSha256"] = audit.digest(retained)
        self.check()
        for bad in (retained[:20],retained.replace(sampler,resource("FroxelLinearClampSampler",12,6)),
                    retained.replace(resource("R2",2,4),sampler),retained.replace(sampler,resource("R9",9,4))):
            with self.assertRaises(ValueError):
                audit.trimmed_sampler(bad)
        shifted = audit.trimmed_sampler(retained).replace(b"R0",b"R2")
        self.new[audit.INJECT] = shifted
        self.after["n0"]["reflectionSha256"] = audit.digest(shifted)
        with self.assertRaises(ValueError):
            self.check()

    def test_final_proof_keeps_all_identities(self):
        audit.display.unchanged(self.after,copy.deepcopy(self.after))
        for key in (*audit.display.ABI,*audit.display.CODE):
            wrong = copy.deepcopy(self.after)
            wrong["n0"][key] = "post-measurement drift"
            with self.assertRaises(ValueError):
                audit.display.unchanged(self.after,wrong)

    def test_injection_permutations_and_loader_headers(self):
        cases = [("DX12",3,"5b2da7a816839e67","fc8c34d1233d77ec"),
                 ("Vulkan",4,"a6550e459ae01190","a814b9d14f67e139")]
        for api,backend,old,new in cases:
            for stem,stage,macros in ((old,self.before["0"],[]),(new,self.after["n0"],audit.LAYOUT)):
                path = (audit.fixtures.FIXTURES/api/api/(stem+".rvxshader")).as_posix()
                raw = bytearray(204)
                struct.pack_into("<8s6I3Q",raw,0,b"RVXSHD2\0",2,0x01020304,200,backend,32,0,204,17,int(stem,16))
                for i in range(4):
                    struct.pack_into("<2Q",raw,72+16*i,200+i,1)
                audit.check_loader(path,raw,api,stage,macros)
                for i in (0,8,12,16,20,24,28,32,40,48,72,88,104,120,128,136,199):
                    bad = raw.copy()
                    bad[i] ^= 1
                    with self.subTest(offset=i),self.assertRaises(ValueError):
                        audit.check_loader(path,bad,api,stage,macros)
                with self.assertRaises(ValueError):
                    audit.check_loader(path+"-altered",raw,api,stage,macros)

    def test_bound_index_rejects_the_right_path_with_the_wrong_evidence_command(self):
        label = "media84"
        key = label+"-input-archive"
        expected = "build/RVXBatch01/media84-inputs/index.json"
        command = (f"& '{audit.Path(audit.sys.executable).as_posix()}' -B -X utf8 "
                   "Tests/RenderQuality/Delivery/transport_cost.py --prefix media84 --archive --output "+expected)
        task = dict(id=key,required=True,command=command,expectedArtifact=expected)
        record = dict(verificationId=key,command=command+" --other",exitCode=0,result="passed",artifact=expected)
        ledger = dict(activeFeature="gfx-24",features=[dict(id="gfx-24",status="active",
                      verification=[task],evidence=[record])])
        with self.assertRaises(ValueError):
            audit.bound_index(ledger,label)

    def test_wrong_phase_scope_is_rejected(self):
        def pin(path,ledger,key):
            return "a"*64 if key=="display82-programs" else "b"*64
        proof = dict(schema="RVX.FroxelProgramIsolation.v1",evidenceComplete=True,passed=True,errors=[],
                     controls={api:dict(froxel=dict(unchangedFromGallery=165)) for api in audit.APIS})
        identity = dict(finalExactPerBackend=172,unchangedFromGallery={api:165 for api in audit.APIS},
                        displayProgramSha256="a"*64,mediaProgramSha256="b"*64)
        with patch.object(audit.scene.history,"registered_hash",pin), patch.object(audit,"checked_bytes"), \
             patch.object(audit,"parse",return_value=proof):
            audit.validate_final({},identity)
            for case in (dict(finalExactPerBackend=171),dict(unchangedFromGallery={"DX12":165}),
                         dict(displayProgramSha256="c"*64),dict(mediaProgramSha256="a"*64)):
                with self.assertRaises(ValueError):
                    audit.validate_final({},dict(identity,**case))


if __name__=="__main__":
    unittest.main()
