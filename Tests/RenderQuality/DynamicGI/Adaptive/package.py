"""Stage exactly one immutable host and program set for both policy arms."""
import json
from pathlib import Path
import shutil
import struct
import subprocess

from budget import RAY, TAA, LAYER, shader, check
from build_adaptive import ROOT, SCHEMA, UNITS
from layered import catalog
from probes import SOURCE, COOK, verify
from room import sha, write

EXE = "RenderVerseSamplesCooked.exe"


def read(path):
    return json.loads(path.read_bytes())


def inventory(root):
    return {p.relative_to(root).as_posix():sha(p) for p in root.rglob("*") if p.is_file()}


def verify_host(folder):
    path = folder/"result.json"
    build = read(path)
    image = folder/EXE
    check(build["schema"] == SCHEMA and Path(build["image"]) == image and image.resolve() == image and
          set(build["objects"]) == {Path(spec[0]).stem for spec in UNITS} and
          set(build["symbols"]) == {spec[3] for spec in UNITS}, "Wrong adaptive host")
    pins = {**build["inputs"], **build["sources"], str(image):build["imageSHA256"],
            str(image.with_suffix(".map")):build["mapSHA256"]}
    for spec in UNITS:
        p = ROOT/spec[0]
        record = build["objects"][p.stem]
        for key, expected in [("source", p), ("generated", folder/(p.stem+".adaptive.cpp")),
                              ("object", folder/(p.stem+".adaptive.obj"))]:
            check(Path(record[key]) == expected, "Private source or object path changed")
            pins[record[key]] = record[key+"SHA256"]
    for name, digest in pins.items():
        check(sha(Path(name)) == digest, "Changed build input "+name)
    return build, sha(path)


def sections(path, backend):
    blob = path.read_bytes()
    check(len(blob) >= 200 and blob[:8] == b"RVXSHD2\0" and
          struct.unpack_from("<Q", blob, 32)[0] == len(blob), "Invalid cooked record")
    parts = []
    for offset in (72, 88, 104, 120):
        begin, size = struct.unpack_from("<QQ", blob, offset)
        check(begin >= 200 and 0 < size <= len(blob)-begin, "Corrupt shader section")
        parts.append(blob[begin:begin+size])
    check(parts[2][:4] == (b"DXBC" if backend == "dx12" else b"\x03\x02\x23\x07"), "Wrong bytecode")
    return parts


def stage(root, built, backend):
    build, build_hash = verify_host(built)
    base = catalog(root, backend, shared=True)
    verify(root, base)
    baseline = base["binaries"]["baseline"]
    check(baseline[EXE] == build["stock"] != build["imageSHA256"], "Wrong stock build")
    before, sources = inventory(SOURCE), root/"private-source"
    shutil.copytree(SOURCE, sources)
    for asset in (RAY, TAA):
        p = sources/asset
        p.write_text(shader(asset, p.read_text(encoding="utf-8-sig")), encoding="utf-8", newline="\n")
    after = inventory(sources)
    check(before.keys() == after.keys() and {k for k in before if before[k] != after[k]} == {RAY,TAA},
          "Unexpected shader source edit")
    target = "DX12" if backend == "dx12" else "Vulkan"
    spec = read(sources/"Programs.rvxshadercatalog.json")
    extra = read(sources/"PointHistory.rvxshadercatalog.json")
    spec["programs"] = [p for p in spec["programs"]+extra["programs"]
                        if target in p["backends"] and (p["asset"],p["entry"]) in
                        {(TAA,"PSResolve"), (LAYER,"DiffuseGIRayGen")}]
    check(len(spec["programs"]) == 2, "Expected the two private entries")
    for p in spec["programs"]:
        p["backends"] = [target]
    manifest, output = root/"adaptive.rvxshadercatalog.json", root/"adaptive-shaders"
    write(manifest, spec)
    args = list(map(str, (COOK, "--source", sources, "--output", output, "--shader-catalog", manifest,
                          "--shader-backend", target, "--fail-on-errors")))
    write(root/"adaptive-cook-command.json", args)
    with (root/"adaptive-cook.log").open("xb") as log:
        subprocess.run(args, cwd=root, stdout=log, stderr=subprocess.STDOUT, check=True, timeout=500)
    check(before == inventory(SOURCE) and after == inventory(sources), "Shader inputs drifted")
    programs = {}
    host = root/"baseline"
    for p in (output/target).glob("*.rvxshader"):
        key = f"Shaders/{target}/{p.name}"
        check(key in baseline, "Unexpected private shader name")
        a, b = sections(host/key, backend), sections(p, backend)
        length, = struct.unpack_from("<I", b[0])
        asset = b[0][4:4+length].decode()
        check(a[:2] == b[:2] and a[2] != b[2] and a[3] == b[3], "Shader identity, body or binding mismatch")
        programs[key] = asset
        shutil.copyfile(p, host/key)
    check(len(programs) == 2 and set(programs.values()) == {TAA,LAYER}, "Missing private programs")
    shutil.copyfile(build["image"], host/EXE)
    active = inventory(host)
    check(active.keys() == baseline.keys() and {k for k in active if active[k] != baseline[k]} == {EXE,*programs}
          and active[EXE] == build["imageSHA256"], "Unexpected adaptive package drift")
    return dict(binaries={"baseline":active}, sources=base["sources"], privateSources=after,
                build=build_hash, stockManifest=sha(root/"inputs.json"), overrides=programs, catalog=sha(manifest))
