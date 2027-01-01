"""Bind the original gallery, the two geometry additions and the measured display PS.

Neither an updated fixture nonce nor a recompiled executable is evidence of a
shader change. This checks actual loader and runtime identities in both APIs.
"""
import argparse
import json
from pathlib import Path
import struct
import sys

import matrix
from matrix import checked_bytes, digest, expect, parse, require
import pack_equivalence
import probe_shader_pair as fixture
import scene_ray_programs as programs
import scene_transport as scene


LAB = scene.ROOT / "build/RVXBatch01"
TONE = "PostProcess/ToneMapping.hlsl"
ABI = ("asset","entry","target","export","defines","keySha256","permutationSha256","reflectionSha256")
CODE = ("codeSha256","runtimeIdentity")
CASES = ("gallery56d","display82a","display82b")


def joint_reader():
    root = str(scene.ROOT / "Tests/RenderQuality/VirtualGeometry/Delivery")
    if root not in sys.path:
        sys.path.insert(0,root)
    import joint_run
    return joint_run


def single_delta(before,after,platform):
    require(len(before)==172 and before.keys()==after.keys(), "Changed 172-entry binding set")
    changes = []
    selector = {"DX12":"0","Vulkan":"1"}[platform]
    for name,old in before.items():
        new = after[name]
        expect(new,**{k:old[k] for k in ABI})
        if old["asset"]==TONE and old["entry"]=="PSMain":
            expect(old,target="ps_6_0",export="PSMain",
                   defines=[("RVX_FULLSCREEN_UV_Y_MATCHES_CLIP_Y",selector)])
            require(all(old[field]!=new[field] for field in CODE), "No actual response pixel change")
            changes.append(dict(path=name,entry=old["entry"],asset=old["asset"],
                before=old["runtimeIdentity"],after=new["runtimeIdentity"],
                oldCode=old["codeSha256"],newCode=new["codeSha256"],reflection=new["reflectionSha256"]))
        else:
            expect(new,**{k:old[k] for k in CODE})
    require(len(changes)==1,"Expected the sole display pixel shader")
    return dict(changed=changes[0],unchanged=171)


def unchanged(expected,installed):
    require(len(expected)==172 and expected.keys()==installed.keys(),"Inconsistent final program inventory")
    for path,prior in expected.items():
        expect(installed[path],**{k:prior[k] for k in (*ABI,*CODE)})


def check_loader(name, data, program, platform):
    require(len(data) >= 200, "Truncated shader loader header")
    pack_equivalence.loader(name, data, program, platform)
    if program["asset"] == TONE and program["entry"] == "PSMain":
        require(struct.unpack_from("<I", data, 24)[0] == 16, "Expected the pixel stage")


def check(ledger):
    joint=joint_reader()
    archives=[fixture.load(prefix,ledger) for prefix in CASES]
    (gallery,original),(control,old),(proposal,new)=archives
    require((len(original),len(old),len(new))==(353,357,357) and old.keys()==new.keys(),
            "Expected the full camera and geometry input sets")
    exe=scene.EXE.relative_to(scene.BUILD).as_posix()
    require(old[exe]==new[exe],"Different native executables in the original/control pair")
    catalogs={k:h for k,h in original.items() if k.startswith("Samples/") and k!=exe}
    require(len(catalogs)==8 and all(old[k]==new[k]==h for k,h in catalogs.items()),"Changed scene inputs")
    controls={}
    for backend in ("DX12","Vulkan"):
        a,b,c=(programs.scene_inventory(path,files,backend) for path,files in archives)
        for (path, files), inventory in zip(archives, (a, b, c), strict=True):
            for name, item in inventory.items():
                check_loader(name, checked_bytes(path/name, files[name]), item, backend)
        added=joint.check_inventory(a,b)
        delta=single_delta(b,c,backend)
        controls[backend]=dict(geometry=added,display=delta)
    return dict(schema="RVX.DisplayProgramIsolation.v1",reference=CASES[0],before=CASES[1],after=CASES[2],
        indexes={label:digest(checked_bytes(folder/"index.json")) for label,(folder,_) in zip(CASES,archives,strict=True)},
        executableSha256=old[exe],assets=catalogs,controls=controls,
        evidenceComplete=True,passed=True,errors=[],performanceQualification=False,visualApproval=False)


def final_reference(ledger,platform,installed):
    """Require the measured response, not an open-ended exception to the original shader check."""
    joint=joint_reader()
    approved=joint.load_evidence(ledger,"display82-programs",LAB/"display82-programs.json")
    expected=(f"& '{Path(sys.executable).as_posix()}' -B -X utf8 Tests/RenderQuality/Delivery/display_programs.py "
              "--reference gallery56d --before display82a --after display82b --output build/RVXBatch01/display82-programs.json")
    item, = (d for d in joint.active(ledger)["verification"] if d["id"]=="display82-programs")
    expect(item,required=True,command=expected)
    expect(approved,schema="RVX.DisplayProgramIsolation.v1",reference=CASES[0],before=CASES[1],after=CASES[2],
           passed=True,evidenceComplete=True,errors=[])
    for prefix in CASES:
        path=LAB/(prefix+"-inputs")/"index.json"
        pin=scene.history.registered_hash(path,ledger,prefix+"-input-archive")
        require(approved["indexes"][prefix]==pin and digest(checked_bytes(path,pin))==pin,"Unbound archive")
    root,files=fixture.load(CASES[2],ledger)
    require(files[scene.EXE.relative_to(scene.BUILD).as_posix()]==approved["executableSha256"],"Changed reference host")
    view=programs.scene_inventory(root,files,platform)
    unchanged(view,installed)
    scope=approved["controls"][platform]
    change=scope["display"]["changed"]
    expect(scope["display"],unchanged=171)
    expect(change,asset=TONE,entry="PSMain")
    expect(view[change["path"]],asset=TONE,entry="PSMain",codeSha256=change["newCode"],
           runtimeIdentity=change["after"],reflectionSha256=change["reflection"])
    require(set(scope["geometry"])=={"CSCullLeaves","CSCompactTriangles"},"Missing authenticated geometry")
    for name,program in scope["geometry"].items():
        expect(view[program["path"]],asset="Geometry/VirtualGeometry.hlsl",entry=name,target="cs_6_0",
               runtimeIdentity=program["identity"],codeSha256=program["codeSha256"])
    return scope["geometry"]


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--reference",required=True)
    parser.add_argument("--before",required=True)
    parser.add_argument("--after",required=True)
    parser.add_argument("--output",required=True,type=Path)
    args=parser.parse_args()
    require((args.reference,args.before,args.after)==CASES,"Wrong reference selection")
    try:
        result=check(parse(checked_bytes(scene.ROOT/"feature_list.json")))
    except (OSError,ValueError,KeyError,IndexError,TypeError,RuntimeError,OverflowError) as exc:
        result=dict(evidenceComplete=False,passed=False,errors=[f"{type(exc).__name__}: {exc}"])
    matrix.write_output(args.output,result)
    print(json.dumps(result.get("controls",result["errors"]),ensure_ascii=False))
    return 0 if result["passed"] else 1


if __name__=="__main__":
    raise SystemExit(main())
