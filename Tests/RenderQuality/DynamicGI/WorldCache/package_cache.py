"""Pin the private grid host and all four optional RT entries at a single path."""
import argparse
import json
import re
from pathlib import Path
import shutil
import struct
import subprocess
import sys

from build_cache import HERE, HOME, ROOT, SCHEMA, UNITS
from grid_shader import GRID, shader

sys.path.insert(0, str(HERE.parent))
from layered import catalog
from probes import COOK, SOURCE, verify as verify_files
from room import check, sha, write

EXE = "RenderVerseSamplesCooked.exe"
RAY = "RayTracing/RayTracedDiffuseGI.hlsl"
LAYER = "RayTracing/LayeredDiffuseGI.hlsl"
ENTRIES = {"DiffuseGIRayGen", "DiffuseGIMiss", "DiffuseGIAnyHit", "DiffuseGIClosestHit"}


def read(path):
    return json.loads(path.read_bytes())


def inventory(root):
    return {p.relative_to(root).as_posix():sha(p) for p in root.rglob("*") if p.is_file()}


def verify_host(folder):
    path, image = folder/"result.json", folder/EXE
    host = read(path)
    check(host["schema"] == SCHEMA and Path(host["image"]) == image == image.resolve() and
          set(host["objects"]) == {Path(x[0]).stem for x in UNITS} and
          set(host["symbols"]) == {x[3] for x in UNITS}, "Unknown grid host")
    files = {**host["inputs"], **host["sources"], str(image):host["imageSHA256"],
             str(image.with_suffix(".map")):host["mapSHA256"]}
    for spec in UNITS:
        p = ROOT/spec[0]
        item = host["objects"][p.stem]
        for key, expected in (("source",p), ("object",folder/(p.stem+".worldgrid.obj")),
                              ("generated",folder/(p.stem+".worldgrid.cpp"))):
            check(Path(item[key]) == expected, "Wrong grid object provenance")
            files[item[key]] = item[key+"SHA256"]
    for name, value in files.items():
        check(sha(Path(name)) == value, "Stale grid host input "+name)
    return host, sha(path)


def sections(path, backend):
    raw = path.read_bytes()
    check(len(raw) >= 200 and raw[:8] == b"RVXSHD2\0" and struct.unpack_from("<Q",raw,32)[0] == len(raw),
          "Invalid shader package")
    parts = []
    for offset in (72, 88, 104, 120):
        i,n = struct.unpack_from("<QQ",raw,offset)
        check(i >= 200 and 0 < n <= len(raw)-i, "Invalid shader section")
        parts.append(raw[i:i+n])
    check(parts[2][:4] == (b"DXBC" if backend=="dx12" else b"\x03\x02\x23\x07"), "Wrong shader backend")
    return parts


def verify(root, built, pins):
    verify_files(root, pins)
    check(verify_host(built)[1] == pins["build"] and sha(root/"inputs.json") == pins["manifest"] and
          sha(root/"cache.rvxshadercatalog.json") == pins["catalog"] and
          inventory(root/"grid-source") == pins["privateSources"] and inventory(SOURCE) == pins["originalSources"]
          and inventory(root/"grid-output") == pins["privateOutput"] and
          inventory(root/"baseline") == pins["binaries"]["baseline"], "World cache package drift")


def stage(root, built, backend):
    host, build_hash = verify_host(built)
    base = catalog(root, backend, shared=True)
    verify_files(root, base)
    stock = base["binaries"]["baseline"]
    check(stock[EXE] == host["stock"] != host["imageSHA256"], "Mismatched private host")
    private, output = root/"grid-source", root/"grid-output"
    before = inventory(SOURCE)
    shutil.copytree(SOURCE, private)
    source = private/RAY
    source.write_text(shader(source.read_text(encoding="utf-8-sig")), encoding="utf-8", newline="\n")
    after = inventory(private)
    check(before.keys() == after.keys() and {k for k in before if before[k] != after[k]} == {RAY},
          "Unexpected shader edit")

    target = "DX12" if backend=="dx12" else "Vulkan"
    spec = read(private/"PointHistory.rvxshadercatalog.json")
    spec["programs"] = [p for p in spec["programs"] if p["asset"] == LAYER and target in p["backends"]]
    check(len(spec["programs"]) == 4 and {p["entry"] for p in spec["programs"]} == ENTRIES,
          "Changed layered program inventory")
    for p in spec["programs"]:
        p["backends"] = [target]
    manifest = root/"cache.rvxshadercatalog.json"
    write(manifest, spec)
    args = list(map(str, (COOK, "--source", private, "--output", output, "--shader-catalog", manifest,
                          "--shader-backend", target, "--fail-on-errors")))
    write(root/"grid-command.json",args)
    with (root/"grid-cook.log").open("xb") as log:
        subprocess.run(args,cwd=root,stdout=log,stderr=subprocess.STDOUT,check=True,timeout=500)

    folder = root/"baseline"
    overrides = {}
    for p in (output/target).glob("*.rvxshader"):
        key = "Shaders/"+target+"/"+p.name
        check(key in stock, "Unexpected cache program")
        a,b = sections(folder/key,backend),sections(p,backend)
        n, = struct.unpack_from("<I",b[0])
        check(b[0][4:4+n].decode()==LAYER and a[:2]==b[:2] and a[3]==b[3],
              "Cache altered a binding or program identity")
        overrides[key] = a[2] != b[2]
        shutil.copyfile(p,folder/key)
    check(len(overrides)==4 and any(overrides.values()), "Missing grid shader or unchanged program body")
    shutil.copyfile(host["image"],folder/EXE)
    deployed = inventory(folder)
    check(deployed.keys() == stock.keys() and {k for k in deployed if deployed[k]!=stock[k]} <= {EXE,*overrides}
          and deployed[EXE]==host["imageSHA256"], "Unexpected cache deployment")
    tools = {p.relative_to(ROOT).as_posix():sha(p) for p in (GRID, HERE/"grid_shader.py", HERE/"package_cache.py")}
    pins = dict(binaries={"baseline":deployed}, sources={**base["sources"], **tools}, build=build_hash,
                manifest=sha(root/"inputs.json"), catalog=sha(manifest), originalSources=before,
                privateSources=after,privateOutput=inventory(output),changedBytecode=overrides)
    verify(root, built, pins)
    return pins


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--host", required=True)
    parser.add_argument("--backend", choices=("dx12", "vulkan"), required=True)
    options = parser.parse_args()
    check(Path.cwd().resolve()==ROOT and HOME.resolve()==HOME and options.tag!=options.host and
          all(re.fullmatch("[a-z][a-z0-9-]{0,30}",s) for s in (options.tag,options.host)),
          "Expected local, distinct package tags")
    root = HOME/options.tag
    root.mkdir()
    pins = stage(root,HOME/options.host,options.backend)
    write(root/"package.json",pins)
    print("Validated",options.backend,pins["changedBytecode"])
