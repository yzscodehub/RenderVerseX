from pathlib import Path
import struct
import unittest
from unittest.mock import patch

import screen_programs as audit


class ScreenProgramTests(unittest.TestCase):
    def setUp(self):
        def stage(asset,entry):
            return dict(asset=asset,entry=entry,export=entry,target="lib_6_3",defines=[],keySha256=asset+entry,
                        permutationSha256="p",codeSha256=asset,reflectionSha256=entry,containerSha256="box")
        self.stage=stage
        self.before={k:stage(audit.HARDWARE,k) for k in audit.ENTRIES}
        self.after={k:dict(v,containerSha256="other") for k,v in self.before.items()}
        self.after.update({"s"+k:stage(audit.SCREEN,k) for k in audit.ENTRIES})

    def test_allow_only_outer_metadata_drift_in_existing_programs(self):
        proof=audit.compare_programs(self.before,self.after)
        self.assertEqual(proof["containerDifferences"],4)
        self.assertTrue(proof["existingPayloadsIdentical"])
        self.assertNotIn("changed",proof)
        for field in audit.FIELDS:
            change=dict(self.after)
            change["DiffuseGIRayGen"]=dict(change["DiffuseGIRayGen"],**{field:"changed"})
            with self.assertRaises(ValueError):
                audit.compare_programs(self.before,change)

    def test_gather_requires_both_compute_stages_and_the_distinct_ray_variant(self):
        after = {k:dict(v) for k,v in self.after.items()}
        for key in after.keys()-self.before.keys():
            after[key]["asset"]=audit.GATHER
        for name in audit.COMPUTE:
            after[name]=dict(after["DiffuseGIMiss"],asset=name,entry="CSMain",export="CSMain",target="cs_6_0")
        self.assertEqual(len(audit.compare_programs(self.before,after,"gather")["added"]),6)
        for name in audit.COMPUTE:
            case=dict(after)
            del case[name]
            with self.assertRaises(ValueError):
                audit.compare_programs(self.before,case,"gather")
        after[audit.COMPUTE[0]]["target"]="ps_6_0"
        with self.assertRaises(ValueError):
            audit.compare_programs(self.before,after,"gather")

    def test_missing_duplicate_and_aliased_programs(self):
        for name in self.after:
            case=dict(self.after)
            del case[name]
            with self.assertRaises(ValueError):
                audit.compare_programs(self.before,case)
        for changes in ({"entry":"DiffuseGIMiss"},{"asset":"alias"},{"target":"cs_6_0"},
                        {"defines":[["OTHER","1"]]},{"codeSha256":audit.HARDWARE}):
            case=dict(self.after)
            case["sDiffuseGIRayGen"]=dict(case["sDiffuseGIRayGen"],**changes)
            with self.assertRaises(ValueError):
                audit.compare_programs(self.before,case)

    def surface_pair(self):
        before=dict(self.after)
        before.update({"g"+entry:self.stage(audit.GATHER,entry) for entry in audit.ENTRIES})
        for name in audit.COMPUTE:
            before[name]=dict(self.stage(name,"CSMain"),target="cs_6_0")
        for i in range(157-len(before)):
            before[str(i)]=self.stage("Other"+str(i),"Main")
        after={k:dict(v,containerSha256="repacked") for k,v in before.items()}
        after[audit.COMPUTE[1]]["codeSha256"]="new gather diagnostic"
        after.update({"u"+entry:self.stage(audit.SURFACE,entry) for entry in audit.ENTRIES})
        return before,after

    def test_surface_reports_both_gather_code_digests_and_nothing_else_changed(self):
        before,after=self.surface_pair()
        proof=audit.compare_programs(before,after,"surface")
        self.assertEqual(proof["existingPrograms"],157)
        self.assertFalse(proof["existingPayloadsIdentical"])
        self.assertEqual(proof["unchangedPrograms"],156)
        self.assertEqual(set(proof["added"]),{"u"+entry for entry in audit.ENTRIES})
        name=audit.COMPUTE[1]
        self.assertEqual(list(proof["changed"]),[name])
        change=proof["changed"][name]
        self.assertEqual(change["changedSections"],["code"])
        self.assertEqual(change["before"]["codeSha256"],before[name]["codeSha256"])
        self.assertEqual(change["after"]["codeSha256"],after[name]["codeSha256"])

    def test_surface_requires_exactly_the_gather_code_change(self):
        before,after=self.surface_pair()
        name=audit.COMPUTE[1]
        for key in (name,audit.COMPUTE[0],"gDiffuseGIRayGen","DiffuseGIAnyHit","0"):
            for field in audit.FIELDS:
                value=before[key][field] if key==name and field=="codeSha256" else "drift"
                case=dict(after)
                case[key]=dict(case[key],**{field:value})
                with self.subTest(key=key,field=field), self.assertRaises(ValueError):
                    audit.compare_programs(before,case,"surface")
        for edit in (dict(asset=audit.COMPUTE[0]),dict(entry="Other"),dict(export="Other"),
                     dict(target="ps_6_0"),dict(defines=[("OTHER","1")])):
            for side in ("before","after"):
                left,right=dict(before),dict(after)
                target=left if side=="before" else right
                target[name]=dict(target[name],**edit)
                with self.subTest(side=side,edit=edit), self.assertRaises(ValueError):
                    audit.compare_programs(left,right,"surface")
        for key in (name,"0"):
            left,right=dict(before),dict(after)
            del left[key],right[key]
            with self.assertRaises(ValueError):
                audit.compare_programs(left,right,"surface")
        with self.assertRaises(ValueError):
            audit.compare_programs(before,after,"gather")
        with self.assertRaises(ValueError):
            audit.compare_programs(before,after,"screen")

    def test_radiance_rejects_other_stage_aliases_and_all_legacy_payload_changes(self):
        _, before = self.surface_pair()
        after = dict(before)
        after.update({"r"+e:self.stage(audit.RADIANCE,e) for e in audit.ENTRIES})
        result = audit.compare_programs(before,after,"radiance")
        self.assertTrue(result["existingPayloadsIdentical"])
        self.assertEqual(result["existingPrograms"],161)
        self.assertEqual(len(result["added"]),4)
        for name in [audit.COMPUTE[1],"uDiffuseGIClosestHit","sDiffuseGIRayGen","gDiffuseGIAnyHit"]:
            for key in audit.FIELDS:
                changed = dict(after)
                changed[name] = dict(after[name],**{key:"drift"})
                with self.subTest(name=name,key=key), self.assertRaises(ValueError):
                    audit.compare_programs(before,changed,"radiance")
        for asset in [audit.HARDWARE,audit.SCREEN,audit.GATHER,audit.SURFACE]:
            trial = dict(after)
            trial["rDiffuseGIMiss"] = dict(after["rDiffuseGIMiss"],codeSha256=asset)
            with self.subTest(asset=asset), self.assertRaises(ValueError):
                audit.compare_programs(before,trial,"radiance")

    def adaptive_pair(self):
        _, before = self.surface_pair()
        before.update({"r"+e:self.stage(audit.RADIANCE,e) for e in audit.ENTRIES})
        for name, item in before.items():
            item["runtimeIdentity"] = audit.digest(name.encode())
        after = {k:dict(v,containerSha256="new content and payload hashes") for k,v in before.items()}
        # Four exports may share one DXIL or SPIR-V library.
        after.update({"a"+e:dict(self.stage(audit.ADAPTIVE,e),runtimeIdentity=audit.digest(("a"+e).encode()))
                      for e in audit.ENTRIES})
        after["plan"] = dict(self.stage(audit.ADAPTIVE_PLAN,"CSMain"),target="cs_6_0",
                             runtimeIdentity=audit.digest(b"plan"))
        return before, after

    def test_adaptive_retains_165_runtime_identities_and_adds_only_five_programs(self):
        before, after = self.adaptive_pair()
        proof = audit.compare_programs(before,after,"adaptive")
        self.assertEqual(proof["existingPrograms"],165)
        self.assertTrue(proof["existingPayloadsIdentical"])
        self.assertTrue(proof["existingRuntimeIdentitiesIdentical"])
        self.assertEqual(proof["runtimeIdentities"],{k:v["runtimeIdentity"] for k,v in before.items()})
        self.assertEqual(proof["containerDifferences"],165)
        self.assertEqual(set(proof["added"]),{"a"+entry for entry in audit.ENTRIES} | {"plan"})
        with self.assertRaises(ValueError):
            audit.collect("other-seal","trial",{},"adaptive")
        for name in ("0",audit.COMPUTE[0],audit.COMPUTE[1],"rDiffuseGIAnyHit"):
            for field in (*audit.FIELDS,"asset","entry","target","export","defines","runtimeIdentity"):
                case = dict(after)
                case[name] = dict(case[name],**{field:audit.digest(b"another")})
                with self.subTest(name=name,field=field), self.assertRaises(ValueError):
                    audit.compare_programs(before,case,"adaptive")
        for name in after:
            case = dict(after)
            del case[name]
            with self.subTest(missing=name), self.assertRaises(ValueError):
                audit.compare_programs(before,case,"adaptive")
        with self.assertRaises(ValueError):
            audit.compare_programs(before,dict(after,extra=after["plan"]),"adaptive")
        del before["0"],after["0"]
        with self.assertRaises(ValueError):
            audit.compare_programs(before,after,"adaptive")

    def test_adaptive_rejects_wrong_exports_and_aliases_of_any_shipped_program(self):
        before, after = self.adaptive_pair()
        for name in after.keys()-before.keys():
            edits = [dict(asset=audit.GATHER),dict(entry="Other"),dict(export="Other"),
                     dict(target="ps_6_0"),dict(defines=[("OTHER","1")]),dict(runtimeIdentity=None)]
            for old in ("0","rDiffuseGIMiss","uDiffuseGIRayGen",*audit.COMPUTE):
                edits.append(dict(codeSha256=before[old]["codeSha256"]))
            for edit in edits:
                case = dict(after)
                case[name] = dict(case[name],**edit)
                with self.subTest(name=name,edit=edit), self.assertRaises(ValueError):
                    audit.compare_programs(before,case,"adaptive")
        for asset in (audit.ADAPTIVE,audit.ADAPTIVE_PLAN):
            left,right = dict(before),dict(after)
            left["0"] = right["0"] = dict(before["0"],asset=asset)
            with self.assertRaises(ValueError):
                audit.compare_programs(left,right,"adaptive")

    def test_adaptive_archive_checks_loader_paths_headers_and_fixture_members(self):
        from gather_schedule import payload_hash

        def serialized(value):
            return struct.pack("<I",len(value)) + value.encode("ascii")

        def sealed(data):
            result = bytearray(data)
            struct.pack_into("<Q",result,64,payload_hash(result))
            return bytes(result)

        for platform,backend,permutation,code in (("DX12",3,0xd23337f1cb266e5a,b"DXBC"),
                                                  ("Vulkan",4,0xb1fdc2d2db91186d,b"\x03\x02\x23\x07")):
            folder = audit.FIXTURES / platform
            relative = f"{platform}/{permutation:016x}.rvxshader"
            marker = f".rvx-gfx25-candidate-{platform.lower()}-shaders"
            key = b"".join(map(serialized,(audit.ADAPTIVE_PLAN,"CSMain","cs_6_0","CSMain")))
            data = bytearray(200)
            for index,body in enumerate((key,bytes(4),code,b"reflection")):
                struct.pack_into("<QQ",data,72+16*index,len(data),len(body))
                data.extend(body)
            struct.pack_into("<8s6I4Q",data,0,b"RVXSHD2\0",2,0x01020304,200,backend,32,0,
                             len(data),17,permutation,1)

            def read(blob, path=relative, extra=False, stale=False):
                files = {folder/path:blob,folder/marker:b""}
                lines = [f"RVX.ShowcaseShaderFixture.v2 {platform} " + "a"*20, "b"*64,
                         f"{audit.digest(b'')}  {marker}", f"{audit.digest(blob)}  {path}"]
                if stale:
                    lines.pop()
                files[folder.with_suffix(".sha256")] = "\n".join(lines).encode()
                if extra:
                    files[folder/"unexpected"] = b"other"
                pins = {k.as_posix():audit.digest(v) for k,v in files.items()}
                with patch.object(audit,"checked_bytes",side_effect=lambda p,_:files[p]), \
                     patch("probe_shader_pair.checked_bytes",side_effect=lambda p,_:files[p]):
                    inventory = audit.adaptive_inventory(Path("."),pins,platform)
                return inventory[(folder/path).as_posix()]

            original = read(sealed(data))
            modified = bytearray(data)
            modified[56] = 2
            changed = read(sealed(modified))
            self.assertEqual(original["runtimeIdentity"],changed["runtimeIdentity"])
            self.assertNotEqual(original["containerSha256"],changed["containerSha256"])
            for offset in (8,12,20,24,28,40,48,136,199):
                bad = bytearray(data)
                bad[offset] ^= 1
                with self.subTest(platform=platform,offset=offset), self.assertRaises(ValueError):
                    read(sealed(bad))
            with self.assertRaises(ValueError):
                read(bytes(data))  # No payload hash.
            for edit in (dict(extra=True),dict(stale=True),dict(path=f"{platform}/wrong.rvxshader")):
                with self.subTest(platform=platform,edit=edit), self.assertRaises(ValueError):
                    read(sealed(data),**edit)

    def test_surface_requires_four_distinct_new_exports_from_the_surface_library(self):
        before,after=self.surface_pair()
        for entry in audit.ENTRIES:
            key="u"+entry
            for edit in (dict(asset=audit.SCREEN),dict(entry="wrong"),dict(export="wrong"),
                         dict(target="cs_6_0"),dict(defines=[("OTHER","1")]),
                         dict(codeSha256=audit.HARDWARE),dict(codeSha256=audit.GATHER)):
                case=dict(after)
                case[key]=dict(case[key],**edit)
                with self.subTest(entry=entry,edit=edit), self.assertRaises(ValueError):
                    audit.compare_programs(before,case,"surface")
            case=dict(after)
            del case[key]
            with self.assertRaises(ValueError):
                audit.compare_programs(before,case,"surface")
        with self.assertRaises(ValueError):
            audit.compare_programs(before,dict(after,extra=after["uDiffuseGIMiss"]),"surface")


if __name__=="__main__":
    unittest.main()
