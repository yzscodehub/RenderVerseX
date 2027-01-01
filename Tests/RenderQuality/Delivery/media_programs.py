"""Track the four existing froxel stages from the measured display host through final qualification."""
import argparse
from pathlib import Path
import struct
import sys

import display_programs as display
import matrix
from matrix import checked_bytes, digest, expect, parse, require
import probe_shader_pair as fixtures
import scene_ray_programs as programs
import scene_transport as scene

ASSET = "Volumetric/FroxelVolumetricLighting.hlsl"
INJECT = "CSInjectFroxels"
ENTRIES = (INJECT, "CSIntegrateFroxels", "CSTemporalResolveFroxels", "CSCompositeFroxels")
STAGES = ("display82b", "media84")
APIS = ("DX12", "Vulkan")
LAB = display.LAB
LABEL = "media84-programs"
COMMAND = (f"& '{Path(sys.executable).as_posix()}' -B -X utf8 Tests/RenderQuality/Delivery/media_programs.py "
           "--reference display82b --after media84 --output build/RVXBatch01/media84-programs.json")


COMPOSITE = "CSCompositeFroxels"
LAYOUT = [("RVX_FROXEL_VOLUME_LAYOUT","2")]


def serialized(text):
    data = text.encode("utf8")
    return struct.pack("<I",len(data))+data


def permutation(macros):
    return struct.pack("<I",len(macros))+b"".join(serialized(k)+serialized(v) for k,v in macros)


def request_hash(entry, api, macros):
    """The v2 program request includes its exact logical asset, stage, backend and layout."""
    backend = {"DX12":3,"Vulkan":4}[api]
    data = serialized(ASSET)+serialized(entry)+struct.pack("<2I",backend,32)+permutation(macros)
    value = 0xcbf29ce484222325
    for byte in data:
        value = ((value ^ byte) * 0x100000001b3) & 0xffffffffffffffff
    return value


def check_loader(path, data, api, stage, macros):
    backend = {"DX12":3,"Vulkan":4}[api]
    entry = stage["entry"]
    require(entry in ENTRIES and macros in ([],LAYOUT),"Unknown volume request")
    expect(stage,asset=ASSET,export=entry,target="cs_6_0",defines=macros,
           permutationSha256=digest(permutation(macros)))
    require(len(data)>=200 and data[:8]==b"RVXSHD2\0" and
            struct.unpack_from("<6I",data,8)==(2,0x01020304,200,backend,32,0) and
            struct.unpack_from("<2Q",data,32)==(len(data),17) and not any(data[136:200]),
            "Changed volume artifact header")
    cursor = 200
    for field in (72,88,104,120):
        start,length = struct.unpack_from("<QQ",data,field)
        require(cursor==start and length>0,"Bad volume section")
        cursor += length
    require(cursor==len(data),"Trailing or missing volume section")
    value = request_hash(entry,api,macros)
    target = fixtures.FIXTURES/api/api/f"{value:016x}.rvxshader"
    require(target.as_posix()==path and struct.unpack_from("<Q",data,48)==(value,),
            "Incorrect volume request path or permutation")


def checked_set(root, inventory, api, macros):
    view = programs.scene_inventory(root,inventory,api)
    payloads = {}
    for path,stage in view.items():
        if stage["asset"]!=ASSET:
            continue
        data = checked_bytes(root/path,inventory[path])
        check_loader(path,data,api,stage,macros)
        begin,length = struct.unpack_from("<2Q",data,120)
        require(begin>=200 and length>0 and begin+length==len(data), "Bad reflection location")
        raw = data[begin:]
        require(digest(raw)==stage["reflectionSha256"],"Wrong reflection")
        payloads[stage["entry"]] = raw
    require(set(payloads)==set(ENTRIES),"Missing volume entry")
    return view,payloads


def without_binding(raw, count, name, signature):
    """Remove exactly one named record, preserving every other byte and the order."""
    require(len(raw)>=8 and struct.unpack_from("<2I",raw)==(1,count),"Unexpected reflection")
    kept = bytearray(struct.pack("<2I",1,count-1))
    removed = 0
    cursor = 8
    for _ in range(count):
        require(cursor+4 <= len(raw),"Truncated binding")
        length, = struct.unpack_from("<I",raw,cursor)
        end = cursor+4+length+16
        require(0<length<=512 and end<=len(raw),"Malformed resource binding")
        if raw[cursor+4:end-16]==name:
            require(struct.unpack_from("<4I",raw,end-16)==signature, "Wrong resource binding")
            removed += 1
        else:
            kept.extend(raw[cursor:end])
        cursor = end
    require(removed==1 and cursor+12<=len(raw),"Missing unique resource")
    return bytes(kept)+raw[cursor:]


def trimmed_sampler(raw):
    return without_binding(raw,11,b"FroxelLinearClampSampler",(0,15,6,1))


def allowed_delta(before, after, old_reflections, new_reflections):
    """Four layout-specific permutations replace their former keys.

    Reflected binding records cover names, sets, slots, types and counts.
    Device tests and native assertions verify the constant buffer sizes.
    """
    require(len(before)==len(after)==172, "Wrong program count")
    fixed = {k for k,v in before.items() if v["asset"]!=ASSET}
    require(len(fixed)==168 and fixed=={k for k,v in after.items() if v["asset"]!=ASSET},
            "Unrelated shader publication moved")
    for key in fixed:
        expect(after[key],**{k:before[key][k] for k in (*display.ABI,*display.CODE)})
    old_set = {v["entry"]:k for k,v in before.items() if k not in fixed}
    new_set = {v["entry"]:k for k,v in after.items() if k not in fixed}
    require(set(old_set)==set(new_set)==set(ENTRIES) and set(before)&set(after)==fixed,
            "Mixed layout or missing froxel stage")
    changes = {}
    for entry in ENTRIES:
        left,right = old_set[entry],new_set[entry]
        old,new = before[left],after[right]
        expect(old,asset=ASSET,entry=entry,export=entry,target="cs_6_0",defines=[],
               permutationSha256=digest(permutation([])),reflectionSha256=digest(old_reflections[entry]))
        expect(new,asset=ASSET,entry=entry,export=entry,target="cs_6_0",defines=LAYOUT,
               keySha256=old["keySha256"],permutationSha256=digest(permutation(LAYOUT)),
               reflectionSha256=digest(new_reflections[entry]))
        first,last = old_reflections[entry],new_reflections[entry]
        if entry==INJECT and first!=last:
            require(trimmed_sampler(first)==last, "Injection changed more than the old sampler")
        elif entry==COMPOSITE:
            require(without_binding(last,7,b"FroxelExposureStateBuffer",(0,16,8,1))==first,
                    "Composite changed more than the current exposure SRV")
        else:
            require(first==last,"Unexpected binding change")
        require(old["runtimeIdentity"]!=new["runtimeIdentity"],"Reused layout identity")
        changed = old["codeSha256"]!=new["codeSha256"]
        require(changed or entry not in (INJECT,COMPOSITE),"Missing measured code change")
        changes[entry] = dict(beforePath=left,path=right,codeChanged=changed,oldCode=old["codeSha256"],
                              newCode=new["codeSha256"],oldReflection=old["reflectionSha256"],
                              reflection=new["reflectionSha256"],before=old["runtimeIdentity"],
                              after=new["runtimeIdentity"])
    return dict(stages=changes,changed=4,unchanged=168,unchangedFromGallery=165)


def bound_index(ledger, label):
    name = label+"-input-archive"
    index = LAB/(label+"-inputs/index.json")
    item, = (row for row in display.joint_reader().active(ledger)["verification"] if row["id"]==name)
    expect(item, required=True, expectedArtifact=index.relative_to(scene.ROOT).as_posix(),
           command=(f"& '{Path(sys.executable).as_posix()}' -B -X utf8 Tests/RenderQuality/Delivery/transport_cost.py "
                    f"--prefix {label} --archive --output build/RVXBatch01/{label}-inputs/index.json"))
    display.joint_reader().load_evidence(ledger,name,index)
    return scene.history.registered_hash(index,ledger,name)


def check(ledger):
    sources = [fixtures.load(label,ledger) for label in STAGES]
    (original, before), (candidate, after) = sources
    exe = scene.EXE.relative_to(scene.BUILD).as_posix()
    require(len(before)==len(after)==357 and
            {k for k in before if not k.endswith(".rvxshader")}=={k for k in after if not k.endswith(".rvxshader")}, "Wrong media archive")
    require(before[exe]!=after[exe], "Missing native volume binding update")
    catalogs = {k:v for k,v in before.items() if k.startswith("Samples/") and k!=exe}
    require(len(catalogs)==8 and all(after[k]==v for k,v in catalogs.items()),"Changed scene inputs")
    controls = {}
    for api in APIS:
        previous,old_bindings = checked_set(original,before,api,[])
        geometry = display.final_reference(ledger, api, previous)
        installed,new_bindings = checked_set(candidate,after,api,LAYOUT)
        controls[api] = dict(geometry=geometry, froxel=allowed_delta(previous,installed,old_bindings,new_bindings))
    return dict(schema="RVX.FroxelProgramIsolation.v1", reference=STAGES[0], after=STAGES[1],
                sourceArchives={label:bound_index(ledger,label) for label in STAGES},
                oldExecutableSha256=before[exe], executableSha256=after[exe], catalogs=catalogs, controls=controls,
                displayProgramSha256=scene.history.registered_hash(LAB/"display82-programs.json",ledger,"display82-programs"),
                evidenceComplete=True, passed=True, errors=[], performanceQualification=False, visualApproval=False)


def final_reference(ledger, inventories):
    joint = display.joint_reader()
    path = LAB/(LABEL+".json")
    item, = (row for row in joint.active(ledger)["verification"] if row["id"]==LABEL)
    expect(item, command=COMMAND, expectedArtifact=path.relative_to(scene.ROOT).as_posix(), required=True)
    require(set(inventories)==set(APIS), "Both installed programs are required")
    proof = joint.load_evidence(ledger,LABEL,path)
    # Recompute the complete transition including the original gallery, the two
    # geometry programs and the isolated display change. No wildcard allowance
    # carries forward beyond this archived generation.
    require(proof==check(ledger), "Changed media proof")
    folder, pins = fixtures.load(STAGES[1],ledger)
    for api in APIS:
        display.unchanged(checked_set(folder,pins,api,LAYOUT)[0], inventories[api])
    return dict(added={k:v["geometry"] for k,v in proof["controls"].items()},
                unchangedFromGallery={k:v["froxel"]["unchangedFromGallery"] for k,v in proof["controls"].items()},
                displayProgramSha256=proof["displayProgramSha256"],mediaProgramSha256=digest(checked_bytes(path)),
                finalExactPerBackend=172)


def validate_final(ledger, identity):
    expect(identity, finalExactPerBackend=172,
           displayProgramSha256=scene.history.registered_hash(LAB/"display82-programs.json",ledger,"display82-programs"),
           mediaProgramSha256=scene.history.registered_hash(LAB/(LABEL+".json"),ledger,LABEL))
    proof = parse(checked_bytes(LAB/(LABEL+".json"),identity["mediaProgramSha256"]))
    expect(proof, schema="RVX.FroxelProgramIsolation.v1", evidenceComplete=True, passed=True, errors=[])
    counts = {api:proof["controls"][api]["froxel"]["unchangedFromGallery"] for api in APIS}
    require(all(type(v) is int and v==165 for v in counts.values()), "Unexpected unchanged program count")
    expect(identity, unchangedFromGallery=counts)


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--reference",required=True,choices=[STAGES[0]])
    cli.add_argument("--after",required=True,choices=[STAGES[1]])
    cli.add_argument("--output",type=Path,required=True)
    args = cli.parse_args()
    require(args.output.absolute()==LAB/(LABEL+".json"), "Unregistered output")
    try:
        report = check(parse(checked_bytes(scene.ROOT/"feature_list.json")))
    except (OSError, ValueError, KeyError, IndexError, TypeError, RuntimeError, OverflowError, struct.error) as exc:
        report = dict(passed=False,evidenceComplete=False,errors=[f"{type(exc).__name__}: {exc}"])
    matrix.write_output(args.output,report)
    print(report["errors"] or {k:v["froxel"]["changed"] for k,v in report["controls"].items()})
    return 0 if report["passed"] else 1


if __name__=="__main__":
    raise SystemExit(main())
