"""Cook the two work-aware shader entries and bind them to the isolated host."""

import argparse
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys

from build_edge import HERE, HOME, ROOT, SCHEMA, UNITS
from edge_shader import LAYER, MASK, RAY, TAA, shader
sys.path.insert(0, str(HERE.parent))
from layered import catalog
from package import EXE, inventory, read, sections
from probes import COOK, SOURCE, verify as verify_stage
from room import check, sha, write


def verify_host(folder):
    report = folder/"result.json"
    image = folder/EXE
    build = read(report)
    check(build["schema"] == SCHEMA and Path(build["image"]) == image == image.resolve() and
          set(build["objects"]) == {Path(spec[0]).stem for spec in UNITS} and
          set(build["symbols"]) == {spec[3] for spec in UNITS}, "Unexpected private edge host")
    files = {**build["inputs"],**build["sources"],str(image):build["imageSHA256"],
             str(image.with_suffix(".map")):build["mapSHA256"]}
    for spec in UNITS:
        p = ROOT/spec[0]
        unit = build["objects"][p.stem]
        for key,path in (("source",p),("object",folder/(p.stem+".edge.obj")),
                         ("generated",folder/(p.stem+".edge.cpp"))):
            check(Path(unit[key])==path, "Unexpected edge compilation unit")
            files[unit[key]]=unit[key+"SHA256"]
    for path,value in files.items():
        check(sha(Path(path))==value, "Stale edge host input "+path)
    return build,sha(report)


def verify(root,built,pins):
    verify_stage(root,pins)
    check(verify_host(built)[1] == pins["build"] and sha(root/"inputs.json") == pins["manifest"] and
          sha(root/"edge.rvxshadercatalog.json") == pins["catalog"] and
          inventory(root/"edge-source") == pins["privateSources"] and inventory(SOURCE) == pins["originalSources"]
          and inventory(root/"edge-output") == pins["privateOutput"] and
          inventory(root/"baseline") == pins["binaries"]["baseline"], "Edge package drift")


def stage(root,built,backend,*,alternate_tiles=False,paired_tiles=False,split_budget=False,ray_support=False):
    build, build_hash = verify_host(built)
    transform = shader
    split_host = HERE.parent/"SplitBudget"/"build_split.py"
    check((str(split_host) in build["sources"])==split_budget and
          not (split_budget and (paired_tiles or alternate_tiles)),"Incompatible split-budget host")
    if split_budget:
        from SplitBudget import split_shader
        transform = split_shader.shader
    support = split_host.parent/"Support"
    check((str(support/"build_support.py") in build["sources"]) == ray_support and
          (not ray_support or split_budget), "Wrong finite light support host")
    if ray_support:
        from SplitBudget.Support import support_shader
        transform = support_shader.shader
    if paired_tiles:
        from Coverage import paired_shader
        transform = paired_shader.shader
    proof = HERE/"Coverage"/"build_proof.py"
    check((str(proof) in build["sources"])==paired_tiles,"Wrong counter layout for this host")
    bp = catalog(root,backend,shared=True)
    verify_stage(root,bp)
    stock = bp["binaries"]["baseline"]
    check(stock[EXE]==build["stock"]!=build["imageSHA256"], "Unbound edge control")
    before, private, output = inventory(SOURCE),root/"edge-source",root/"edge-output"
    shutil.copytree(SOURCE,private)
    for asset in (RAY,TAA):
        p = private/asset
        kwargs = {} if split_budget else {"alternate_tiles":alternate_tiles}
        p.write_text(transform(asset,p.read_text(encoding="utf-8-sig"),**kwargs),encoding="utf-8",newline="\n")
    after = inventory(private)
    check(after.keys()==before.keys() and {k for k in after if before[k]!=after[k]}=={RAY,TAA},
          "Unexpected edge source change")
    target = "DX12" if backend=="dx12" else "Vulkan"
    spec = read(private/"Programs.rvxshadercatalog.json")
    extra = read(private/"PointHistory.rvxshadercatalog.json")
    spec["programs"] = [p for p in spec["programs"]+extra["programs"]
                        if target in p["backends"] and (p["asset"],p["entry"]) in
                        {(TAA,"PSResolve"),(LAYER,"DiffuseGIRayGen")}]
    check(len(spec["programs"])==2,"Missing GI resolve or raygen")
    for p in spec["programs"]:
        p["backends"] = [target]
    manifest = root/"edge.rvxshadercatalog.json"
    write(manifest,spec)
    args = list(map(str,(COOK,"--source",private,"--output",output,"--shader-catalog",manifest,
                         "--shader-backend",target,"--fail-on-errors")))
    write(root/"edge-cook-command.json",args)
    with (root/"edge-cook.log").open("xb") as log:
        subprocess.run(args,cwd=root,stdout=log,stderr=subprocess.STDOUT,check=True,timeout=500)
    programs = {}
    host = root/"baseline"
    for p in (output/target).glob("*.rvxshader"):
        key = "Shaders/"+target+"/"+p.name
        check(key in stock, "Unexpected shader")
        a,b = sections(host/key,backend),sections(p,backend)
        length, = struct.unpack_from("<I",b[0])
        programs[key] = b[0][4:4+length].decode()
        check(a[:2]==b[:2] and a[2]!=b[2] and a[3]==b[3],"Edge bytecode or interface mismatch")
        shutil.copyfile(p,host/key)
    check(len(programs)==2 and set(programs.values())=={LAYER,TAA},"Incomplete edge shaders")
    shutil.copyfile(build["image"],host/EXE)
    active = inventory(host)
    check(active.keys()==stock.keys() and {k for k in active if active[k]!=stock[k]}=={EXE,*programs} and
          active[EXE]==build["imageSHA256"], "Unexpected deployment")
    private_tools = [Path(__file__).resolve(),HERE/"edge_shader.py",MASK,
                     *(HERE.parent/"Adaptive").glob("*.py")]
    if paired_tiles:
        private_tools += [proof,HERE/"Coverage"/"paired_shader.py"]
    if split_budget:
        private_tools += [split_host,split_host.with_name("split_shader.py"),split_host.with_name("package_split.py")]
    if ray_support:
        private_tools += [support/name for name in ("build_support.py","support_shader.py","package_support.py")]
    pins = dict(binaries={"baseline":active},sources={**bp["sources"],
                **{p.relative_to(ROOT).as_posix():sha(p) for p in private_tools}},originalSources=before,
                privateSources=after,privateOutput=inventory(output),build=build_hash,manifest=sha(root/"inputs.json"),
                overrides=programs,catalog=sha(manifest),alternateTiles=alternate_tiles,pairedTiles=paired_tiles,
                splitBudget=split_budget,raySupport=ray_support)
    verify(root,built,pins)
    return pins


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--host", required=True)
    parser.add_argument("--backend", choices=("dx12","vulkan"), required=True)
    parser.add_argument("--alternate-tiles",action="store_true")
    args = parser.parse_args()
    check(Path.cwd().resolve()==ROOT and HOME.resolve()==HOME and args.tag!=args.host and
          all(re.fullmatch("[a-z][a-z0-9-]{0,30}",s) for s in (args.tag,args.host)),
          "Expected fresh local package tags")
    root = HOME/args.tag
    root.mkdir()
    pins = stage(root,HOME/args.host,args.backend,alternate_tiles=args.alternate_tiles)
    write(root/"package.json",pins)
    print("Validated",args.backend,pins["overrides"])
