"""Replace only PSTrace traversal, keeping the already isolated combined control."""
import argparse
import json
from pathlib import Path
import re
import shutil
import sys

import variants
from variants import check,sha,inventory,ROOT,HOME,TARGET,SSR,cook,write
sys.path.insert(0,str(Path(__file__).resolve().parent.parent))
import evidence

SCHEMA="RVX.PathReference.GridTraversal.v1"
WALK="Reflection/SSRGridWalk.hlsli"


def source(text):
    signature="SSRTraceOutput PSTrace(FullscreenInput input)"
    head="    const uint maxSteps = clamp(TraceControl.x, 1u, 256u);"
    tail="    const float confidence = RVX_ConfirmedSSRHitConfidence(hitUV, hitDistance, roughness);"
    check(all(text.count(k)==1 for k in (signature,head,tail)) and "RVX_GridTrace(" not in text,
          "Unrecognized traversal")
    a,b=text.index(head),text.index(tail)
    check(a<b and text[a:b].count("HiZPyramid.Load(")==3,"Trace body changed")
    body="""    precise float3 rayOrigin = world + normal * (TraceParameters.y * 2.0);
    float2 hitUV;
    float hitDistance;
    if (!RVX_GridTrace(rayOrigin, rayDirection, renderExtent, hitUV, hitDistance))
        return output;

"""
    return (text[:a]+body+text[b:]).replace(signature,'#include "SSRGridWalk.hlsli"\n\n'+signature)


def main(tag,package,controls,source_id):
    root=evidence.capture.destination(tag)
    pinned={}
    old=evidence.bind(controls,pinned)
    check(old["schema"]==variants.SCHEMA and old["package"]==package and old["backend"]=="vulkan",
          "Unbound pre-optimization controls")
    installed,proof,pins=variants.inputs(package)
    pins.update(pinned)
    pins[Path(__file__).resolve()]=sha(Path(__file__).resolve())
    pins[cook.SOURCE/WALK]=sha(cook.SOURCE/WALK)
    parent=HOME/controls/source_id
    pair=old["variants"][source_id]
    check(inventory(parent/"Shaders")==pair["shaders"] and sha(parent/"source"/SSR)==pair["sourceSha256"] and
          inventory(parent/"source")=={**proof["sources"],SSR:pair["sourceSha256"]},"Stale combined variant")
    root.mkdir()
    report=dict(schema=SCHEMA,passed=False,backend="vulkan",package=package,controls=controls,origin=source_id,
                programs=old["programs"],stock=proof["shaders"],variants={})
    try:
        folder=root/"grid"
        local=folder/"source"
        shutil.copytree(parent/"source",local)
        file=local/SSR
        shutil.copyfile(cook.SOURCE/WALK,local/WALK)
        catalog=folder/"trace.rvxshadercatalog.json"
        write(catalog,variants.selection(json.loads((local/"Programs.rvxshadercatalog.json").read_bytes()),("PSTrace",)))
        control=folder/"control"
        shutil.copytree(local,control/"source")
        k,p=variants.compile_entries(control,catalog,("PSTrace",))["PSTrace"]
        check(k==old["programs"]["PSTrace"] and
              cook.parts(p,TARGET)==cook.parts(parent/"Shaders"/k,TARGET),"Recompiled control drift")
        file.write_text(source(file.read_text(encoding="utf-8-sig")),encoding="utf8",newline="\n")
        name,path=variants.compile_entries(folder,catalog,("PSTrace",))["PSTrace"]
        check(name==k,"Wrong stage")
        before,after=cook.parts(p,TARGET),cook.parts(path,TARGET)
        cook.hybrid.compatible(before,after)
        pack=folder/"Shaders"
        shutil.copytree(parent/"Shaders",pack)
        shutil.copyfile(path,pack/k)
        shaders=inventory(pack)
        changed={**pair["changed"],k:sha(path)}
        variants.check_package(report["stock"],shaders,changed,report["programs"],"combined")
        check(shaders=={**pair["shaders"],k:sha(path)} and sha(path)!=pair["shaders"][k] and
              inventory(local)=={**proof["sources"],SSR:sha(file),WALK:pins[cook.SOURCE/WALK]},
              "Unauthorized collateral program change")
        for f in (file,local/WALK,catalog,p,path):
            pins[f]=sha(f)
        check(all(sha(f)==h for f,h in pins.items()),"Unknown source change")
        report["variants"]["grid"]=dict(shaders=shaders,changed=changed,sourceSha256=sha(file),
                                        noContraction=variants.no_contraction(after[2]))
        report.update(passed=True,pins={p.relative_to(ROOT).as_posix():h for p,h in pins.items()})
        print(k,source_id+" to grid: only this program changed",flush=True)
    finally:write(root/"result.json",report)


if __name__=="__main__":
    cli=argparse.ArgumentParser(description=__doc__)
    cli.add_argument("tag")
    cli.add_argument("--package",required=True)
    cli.add_argument("--controls",required=True)
    cli.add_argument("--source",dest="source_id",choices=("integer","combined"),default="combined")
    main(**vars(cli.parse_args()))
