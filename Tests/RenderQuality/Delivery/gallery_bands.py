"""Replay the Vulkan SceneDiffuseGI transition without broadening the shader inventory."""
import argparse
import json
from pathlib import Path
import struct

import matrix
from matrix import checked_bytes, checksum, digest, expect, parse, require
import pack_equivalence as material
import scene_ray_programs as programs
import scene_transport as scene
import transport_cost as cost


PREVIOUS = "gallery56b"
CURRENT = "gallery56c"
LAB = scene.ROOT / "build/RVXBatch01"
TARGET = programs.shaders.HARDWARE
ENTRY = "DiffuseGIRayGen"
HOST = scene.EXE.relative_to(scene.BUILD).as_posix()
ABI = ("asset", "entry", "target", "export", "defines", "keySha256",
       "permutationSha256", "reflectionSha256")


def command_arguments():
    return f"gallery_bands.py --before {PREVIOUS} --after {CURRENT}"


def read_archive(ledger, prefix):
    # Use the same command/evidence binder as the GalleryHostPair replay.
    import gallery_host_pair as host_pair
    label = prefix + "-input-archive"
    root = LAB / (prefix + "-inputs")
    path = root / "index.json"
    command = host_pair.PROGRAM + (
        f"transport_cost.py --prefix {prefix} --archive --output {path.relative_to(scene.ROOT).as_posix()}")
    report, archive_pin = host_pair.document(ledger, label, command, path)
    expect(report, schema="RVX.SceneTransportCostInputs.v1", prefix=prefix)
    files = report["files"]
    require(len(files) == 353 and
            {entry.relative_to(root).as_posix() for entry in root.rglob("*") if entry.is_file()} ==
            set(files) | {"index.json"}, "Incomplete or mixed archive " + prefix)
    require(cost.replay_root(prefix, label, ledger) == root, "Wrong archive location")
    return files, dict(archiveSha256=archive_pin, hostSha256=checksum(files[HOST], "host"),
                       inputCount=len(files))


def builtins(code):
    """Read SPIR-V OpDecorate BuiltIn declarations, including launch coordinates."""
    require(len(code)>=20 and len(code)%4==0, "Truncated SPIR-V")
    words = struct.unpack(f"<{len(code)//4}I",code)
    require(words[0]==0x07230203 and words[3]>1, "Invalid SPIR-V header")
    found = []
    cursor = 5
    while cursor<len(words):
        length,op = words[cursor]>>16, words[cursor]&65535
        require(0<length<=len(words)-cursor, "Invalid SPIR-V instruction")
        if op==71 and length==4 and words[cursor+2]==11:
            require(0<words[cursor+1]<words[3], "Invalid builtin target")
            found.append(words[cursor+3])
        cursor += length
    return sorted(found)


def active_inputs(code):
    """Resolve the system inputs of each entry in the four-export ray library."""
    require(len(code)>=20 and len(code)%4==0, "Invalid SPIR-V length")
    words = struct.unpack(f"<{len(code)//4}I", code)
    require(words[0]==0x07230203 and words[3]>1,"Wrong module")
    declarations,variables,signatures = {},{},{}
    count = words[3]
    cursor = 5
    while cursor<len(words):
        size,op = words[cursor]>>16,words[cursor]&65535
        require(0<size<=len(words)-cursor,"Invalid SPIR-V instruction")
        if op in (15,59,71):
            args = words[cursor+1:cursor+size]
            if op==15:  # OpEntryPoint
                require(len(args)>=3 and 0<args[1]<count,"Invalid entry")
                name = struct.pack(f"<{len(args)-2}I",*args[2:])
                require(b"\0" in name,"Unterminated export name")
                key = name.split(b"\0",1)[0].decode("utf8")
                first = len(key.encode("utf8"))//4+3
                ids = args[first:]
                require(key not in signatures and len(ids)==len(set(ids)) and
                        all(0<x<count for x in ids),"Duplicate or malformed entry interface")
                signatures[key] = args[0],ids
            elif op==59:  # OpVariable
                require(len(args)>=3 and 0<args[1]<count and args[1] not in variables,"Bad variable")
                variables[args[1]] = args[2]
            elif len(args)>=2 and args[1]==11:
                require(len(args)==3 and 0<args[0]<count and args[0] not in declarations,
                        "Ambiguous system input")
                declarations[args[0]] = args[2]
        cursor += size
    expected = {ENTRY:5313,"DiffuseGIAnyHit":5315,"DiffuseGIClosestHit":5316,"DiffuseGIMiss":5317}
    require({k:stage for k,(stage,_) in signatures.items()}==expected,"Changed ray library stages")
    result = {}
    for name,(_,ids) in signatures.items():
        inputs = [idx for idx in ids if idx in declarations]
        require(all(variables.get(idx)==1 for idx in inputs),"System value is not an input")
        result[name] = sorted(declarations[idx] for idx in inputs)
    return result


def launch_size_transition(old, new):
    """LaunchSizeKHR adds one system input. No resource binding may move."""
    old_code, old_reflect = old
    new_code, new_reflect = new
    before = builtins(old_code)
    require(before.count(5319)==1 and 5320 not in before and
            builtins(new_code)==sorted(before+[5320]), "Expected only the new LaunchSizeKHR input")
    actual = active_inputs(old_code)
    require(actual[ENTRY]==[5319], "Wrong raygen launch input")
    actual[ENTRY] = [5319,5320]
    require(active_inputs(new_code)==actual,"Launch size must be a ray generation input only")
    # ShaderArtifact.cpp serializes each uint3 system input as an empty
    # semantic, index zero, an unassigned location, format 31 and SystemValue.
    system = struct.pack("<5I",0,0,0xffffffff,31,1)
    suffix = struct.pack("<2I",0,1)+system+struct.pack("<I",0)
    require(len(old_reflect)>len(suffix) and old_reflect.endswith(suffix), "Wrong LaunchIdKHR signature")
    expected = old_reflect[:-len(suffix)]+struct.pack("<2I",0,2)+system*2+struct.pack("<I",0)
    require(new_reflect==expected, "Unexpected descriptor or system interface delta")
    return digest(old_reflect),digest(new_reflect)


def raygen_sections(prefix, files, table):
    key, = (k for k,s in table.items() if s["asset"]==TARGET and s["entry"]==ENTRY)
    data = checked_bytes(LAB/(prefix+"-inputs")/key,files[key])
    sections = []
    for field, part in ((104,"codeSha256"),(120,"reflectionSha256")):
        start,length = struct.unpack_from("<2Q",data,field)
        raw = data[start:start+length]
        require(len(raw)==length and digest(raw)==table[key][part], "Changed raygen section")
        sections.append(raw)
    return sections


def compare_platform(old, new, platform, raygen=None):
    require(platform in ("DX12", "Vulkan"), "Unexpected backend")
    require(len(old) == len(new) == 170 and old.keys() == new.keys(), "Changed 170-program loader inventory")
    if platform == "DX12":
        return programs.identical(old, new)

    exports, changed = {}, {}
    for key in sorted(old):
        prior, current = old[key], new[key]
        expected = {field: prior[field] for field in ABI}
        if prior["asset"]==TARGET and prior["entry"]==ENTRY and raygen is not None:
            original,updated = launch_size_transition(*raygen)
            expect(prior,reflectionSha256=original)
            expected["reflectionSha256"] = updated
        expect(current, **expected)
        if prior["asset"] != TARGET:
            expect(current, codeSha256=prior["codeSha256"], runtimeIdentity=prior["runtimeIdentity"])
            continue
        entry = prior["entry"]
        require(entry in programs.shaders.ENTRIES and entry not in exports, "Duplicate or unexpected SceneGI export")
        expect(prior, target="lib_6_3", export=entry, defines=[])
        before_code, after_code = (checksum(row["codeSha256"], "shader code") for row in (prior, current))
        before_runtime, after_runtime = (checksum(row["runtimeIdentity"], "runtime identity")
                                         for row in (prior, current))
        code_changed = before_code != after_code
        require(code_changed == (before_runtime != after_runtime), "Changed shader identity without matching code")
        exports[entry] = dict(path=key, asset=TARGET, entry=entry, beforeCodeSha256=before_code,
                              afterCodeSha256=after_code, beforeRuntimeIdentity=before_runtime,
                              afterRuntimeIdentity=after_runtime, codeChanged=code_changed,
                              beforeReflectionSha256=checksum(prior["reflectionSha256"],"old reflection"),
                              reflectionSha256=checksum(current["reflectionSha256"], "shader reflection"))
        if code_changed:
            changed[key] = exports[entry]
    require(exports.keys() == programs.shaders.ENTRIES and exports[ENTRY]["codeChanged"],
            "Expected all four SceneGI exports and an actual ray-generation code change")
    return dict(programs=170, unchanged=170-len(changed), changed=changed, checkedExports=exports)


def inspect(ledger):
    material_sets = {prefix: read_archive(ledger, prefix) for prefix in (PREVIOUS, CURRENT)}
    (before, old_archive), (after, new_archive) = (material_sets[p] for p in (PREVIOUS, CURRENT))
    require(before.keys() == after.keys(), "Changed physical inventory paths")
    require(before[HOST] != after[HOST], "Expected a distinct banded executable")
    assets = {key: pin for key, pin in before.items() if key.startswith("Samples/") and key != HOST}
    require(len(assets) == 8 and all(after[key] == pin for key, pin in assets.items()), "Changed scene inputs")
    platforms = {}
    for api, platform in scene.history.BACKENDS.items():
        tables = []
        for prefix in (PREVIOUS, CURRENT):
            files, archive = material_sets[prefix]
            actual, table = material.archive(dict(archive=str(LAB / (prefix+"-inputs")),
                archiveSha256=archive["archiveSha256"], executableSha256=archive["hostSha256"]), api)
            require(actual == files, "Changed archive while reading program identities")
            tables.append(table)
        sections = None
        if platform=="Vulkan":
            sections = [raygen_sections(p,material_sets[p][0],table)
                        for p,table in zip((PREVIOUS,CURRENT),tables,strict=True)]
        platforms[platform] = compare_platform(*tables,platform,sections)
    return dict(schema="RVX.GalleryBands.v1", before=PREVIOUS, after=CURRENT,
                archives={PREVIOUS:old_archive, CURRENT:new_archive}, catalogFiles=assets,
                platforms=platforms, evidenceComplete=True, passed=True, errors=[],
                performanceQualification=False, visualApproval=False)



RECOVERY = "gallery56d"


def recovery_command():
    return (f"gallery_bands.py --before {CURRENT} --after {RECOVERY} "
            f"--spirv-reference {CURRENT}")


def inspect_recovery(ledger):
    """The queue fix cannot qualify if any program or asset byte changed."""
    before, old = read_archive(ledger,CURRENT)
    after, new = read_archive(ledger,RECOVERY)
    require(cost.assert_host_only_transition(before,after)==HOST,"Unexpected executable identity")
    for path,(old_pin,new_pin) in cost.RECOVERY_RECEIPTS.items():
        cost.check_publication_rows(checked_bytes(LAB/(CURRENT+"-inputs")/path,old_pin),
                                    checked_bytes(LAB/(RECOVERY+"-inputs")/path,new_pin))
    controls = {}
    for platform in ("DX12","Vulkan"):
        lhs = programs.scene_inventory(LAB/(CURRENT+"-inputs"),before,platform)
        rhs = programs.scene_inventory(LAB/(RECOVERY+"-inputs"),after,platform)
        controls[platform] = programs.identical(lhs,rhs)
    return dict(schema="RVX.GalleryQueuePrograms.v1",before=CURRENT,after=RECOVERY,
                spirvReference=CURRENT,archives={CURRENT:old,RECOVERY:new},
                catalogFiles={k:h for k,h in before.items() if k.startswith("Samples/") and k!=HOST},
                platforms=controls,evidenceComplete=True,passed=True,errors=[],
                performanceQualification=False,visualApproval=False)


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--before", required=True, choices=[PREVIOUS,CURRENT])
    cli.add_argument("--after", required=True, choices=[CURRENT,RECOVERY])
    cli.add_argument("--spirv-reference", choices=[CURRENT])
    cli.add_argument("--output", type=Path, required=True)
    args = cli.parse_args()
    require((args.before,args.after,args.spirv_reference) in
            ((PREVIOUS,CURRENT,None),(CURRENT,RECOVERY,CURRENT)), "Unexpected program control")
    require(args.output.absolute() == LAB / (args.after+"-programs.json"), "Unexpected program proof path")
    try:
        ledger = parse(checked_bytes(scene.ROOT / "feature_list.json"))
        report = inspect_recovery(ledger) if args.after==RECOVERY else inspect(ledger)
    except (ValueError, TypeError, KeyError, IndexError, OverflowError, OSError, RuntimeError, struct.error) as err:
        report = dict(passed=False, evidenceComplete=False, errors=[f"{type(err).__name__}: {err}"])
    matrix.write_output(args.output, report)
    print(json.dumps(report, indent=2))
    return 0 if report["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
