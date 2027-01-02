"""Isolate trust in the screen sample. Change only the tagged hybrid PSResolve."""
import argparse
import json
from pathlib import Path
import re
import shutil
import sys

import cook
from cook import HOME, ROOT, SOURCE, SSR, check, inventory, parts, sha, write
sys.path.insert(0,str(Path(__file__).resolve().parent.parent))
from run import destination, verify

SCHEMA = "RVX.PathReference.HybridConfidence.v1"
POLICY = "Reflection/HybridCoatConfidence.hlsli"


def enable(source):
    switch = "#define RVX_HYBRID_COAT_ROUTE 1"
    check(source.count(switch) == 1 and source.count("confidence = RVX_CoatScreenConfidence(")==1,
          "Expected paired instrumented resolve")
    return cook.base.once(source,switch,"#define RVX_HYBRID_COAT_ROUTE 2")


def main(tag, pair):
    root = destination(tag)
    check(re.fullmatch("[a-z][a-z0-9-]{0,36}",pair), "Use a local pair tag")
    pack = HOME/pair
    proof = pack/"result.json"
    old = json.loads(proof.read_bytes())
    target = {"dx12":"DX12","vulkan":"Vulkan"}[old["backend"]]
    original = old["arms"]["hybrid"]["shaders"]
    check(old["schema"]==cook.SCHEMA and old["passed"] and original==inventory(pack/"hybrid/Shaders") and
          old["privateSources"]==inventory(pack/"source"), "Expected complete paired package")
    pins = {ROOT/k:v for k,v in old["pins"].items()}
    for p in (SOURCE/POLICY,proof,Path(__file__).resolve()):
        pins[p]=sha(p)
    verify(pins)
    root.mkdir()
    report = dict(schema=SCHEMA,passed=False,pair=pair,backend=old["backend"])
    try:
        source = root/"source"
        shutil.copytree(pack/"source",source)
        shutil.copyfile(SOURCE/POLICY,source/POLICY)
        expected = {**old["privateSources"],POLICY:sha(SOURCE/POLICY)}
        check(inventory(source)==expected,"Package source mismatch")
        _,pair_spec,_ = cook.selection(json.loads((source/"Programs.rvxshadercatalog.json").read_bytes()),target)
        pixel = pair_spec["programs"][1]
        check(pixel["asset"] == SSR and pixel["entry"] == "PSResolve", "Unexpected program selection")
        cat = root/"pixel.rvxshadercatalog.json"
        write(cat,{**pair_spec,"programs":[pixel]})
        path = cook.pilot.compile_one(root,cat,target,"control")
        control = parts(path,target)
        k = old["resolve"]
        check(path.relative_to(root/"control").as_posix()==k and control==parts(pack/"hybrid/Shaders"/k,target),
              "Control mismatch")
        shader = source/SSR
        shader.write_text(enable(shader.read_text(encoding="utf-8-sig")), encoding="utf8", newline="\n")
        expected[SSR] = sha(shader)
        altered = cook.pilot.compile_one(root,cat,target,"candidate")
        check(altered.relative_to(root/"candidate").as_posix()==k and inventory(source)==expected,
              "Candidate key or source drift")
        cook.compatible(control,parts(altered,target))
        shutil.copytree(pack/"hybrid/Shaders",root/"Shaders")
        shutil.copyfile(altered,root/"Shaders"/k)
        check(inventory(root/"Shaders")=={**original,k:sha(altered)} and original[k]!=sha(altered),
              "Only PSResolve can change")
        pins.update({p:sha(p) for p in (cat,path,shader,altered)})
        verify(pins)
        report.update(passed=True,resolve=k,shaders=inventory(root/"Shaders"),sources=expected,
                      pins={str(p):h for p,h in pins.items()})
        print(target,k,sha(altered))
    finally:
        write(root/"result.json",report)


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--pair",required=True)
    main(**vars(parser.parse_args()))
