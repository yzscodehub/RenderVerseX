"""Verify that changing probe conditioning only replaces the intended spatial program."""
import argparse
import json
from pathlib import Path
import re
import struct

from matrix import checked_bytes, expect, parse, require
from projection_parity import ROOT, program, shader_delta
from transport_cost import replay_root


FIXTURES = Path("Tests/Fixtures/Gfx25CandidateShaders")
ASSET = "RayTracing/DiffuseGISpatial.hlsl"


def probe_code(programs, replacement, expected_count=147):
    delta = shader_delta(programs,replacement)
    require(len(programs)==expected_count and not delta["added"] and not delta["removed"],
            "Unexpected program inventory")
    names = [k for k,p in programs.items() if p["asset"]==ASSET]
    require(len(names)==1 and delta["bytecodeChanged"]==names and list(delta["changed"])==names,
            "Expected only the classifier program to change")
    name = names[0]
    expect(programs[name],entry="CSMain",export="CSMain",target="cs_6_0",defines=[])
    require(delta["changed"][name]["changedSections"]==["code"],
            "Changed classifier interface, key or permutation")
    return name,delta["changed"][name]


def no_contraction(blob):
    require(len(blob)>=20 and len(blob)%4==0, "Short SPIR-V")
    words = [v for (v,) in struct.iter_unpack("<I",blob)]
    require(words[0]==0x07230203 and words[3]>1,"Expected SPIR-V program")
    cursor = 5
    ids = set()
    while cursor<len(words):
        size,opcode = words[cursor] >> 16, words[cursor] & 65535
        require(0<size<=len(words)-cursor,"Invalid SPIR-V instruction")
        if opcode==71 and size==3 and words[cursor+2]==42:
            target = words[cursor+1]
            require(0<target<words[3] and target not in ids,"Invalid NoContraction target")
            ids.add(target)
        cursor += size
    return len(ids)


def load(label,ledger):
    require(re.fullmatch("[A-Za-z0-9-]+",label), "Invalid shader archive prefix")
    folder = replay_root(label,label+"-input-archive",ledger)
    return folder,parse(checked_bytes(folder/"index.json"))["files"]


def inspect(root,items,platform):
    folder = FIXTURES/platform
    regions = {}
    binaries = {}
    for path,pin in items.items():
        if Path(path).parent!=folder/platform:
            continue
        require(path.endswith(".rvxshader"),"Unexpected shader artifact")
        raw = checked_bytes(root/path,pin)
        regions[path] = program(raw,platform.lower())
        if regions[path]["asset"]==ASSET:
            start,size = struct.unpack_from("<QQ",raw,104)
            binaries[path] = raw[start:start+size]
    return regions,binaries


def compare(left,right):
    a,files = left
    b,other = right
    require(files.keys()==other.keys(),"Different archive paths")
    allowed = {str((FIXTURES/(name+".sha256")).as_posix()) for name in ("DX12","Vulkan")}
    apis = {}
    for platform in ("DX12","Vulkan"):
        before,original = inspect(a,files,platform)
        after,replacement = inspect(b,other,platform)
        name,details = probe_code(before,after)
        allowed.add(name)
        evidence = apis[platform] = dict(changedFile=name,changed=details,unchanged=len(before)-1)
        if platform=="Vulkan":
            counts = [no_contraction(source[name]) for source in (original,replacement)]
            evidence["noContraction"] = counts
            require(counts[1]>counts[0],"Vulkan program lacks additional NoContraction decorations")
    changed = [k for k,v in files.items() if other[k]!=v]
    require(set(changed)<=allowed,"Program host, scene manifest or another artifact changed")
    return dict(changed=sorted(changed),otherEntries=len(files)-len(changed),platforms=apis)


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--before",required=True)
    parser.add_argument("--after",required=True)
    parser.add_argument("--output",type=Path,required=True)
    args=parser.parse_args()
    result=dict(schema="RVX.ProbeConditioning.v1",before=args.before,after=args.after,
                passed=False,errors=[],scope="Program isolation and emitted SPIR-V decorations only.")
    with args.output.open("x",encoding="utf8") as out:
        try:
            ledger=parse(checked_bytes(ROOT/"feature_list.json"))
            result.update(compare(load(args.before,ledger),load(args.after,ledger)))
            result["passed"]=True
        except Exception as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
        json.dump(result,out,allow_nan=False,indent=2)
        out.write("\n")
    if not result["passed"]:
        print(result["errors"])
        return 1
    print("Changed files",result["changed"],"Vulkan NoContraction",result["platforms"]["Vulkan"]["noContraction"])
    return 0


if __name__=="__main__":
    raise SystemExit(main())
