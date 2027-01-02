"""Compile one moving-GI reconstruction policy in isolation; verify the stock shader ABI."""
import argparse
from pathlib import Path
import shutil
import struct
import subprocess

from study import HERE, ROOT, TREE, check, files, path_for, read, sha, write
from catalog_parity import parts
from probes import COOK, SOURCE

PROGRAM = "PostProcess/TAA.hlsl"
PHASE = "const float2 previousUV = rasterUV - previousRasterOffsetPixels * RenderSize.zw;"
VARIANTS = ("phase", "long")


def change(source, variant):
    check(variant in VARIANTS and source.count(PHASE) == 1, "Unknown policy or changed TAA source")
    # Raw depth and the camera velocity both describe the central raster
    # sample. Its motion is applied to a stable-grid output, so compensate
    # both jitter phases before comparing with that velocity prediction.
    source = source.replace(PHASE, """const float2 currentRasterOffsetPixels = float2(-JitterPixels.x, JitterPixels.y);
    const float2 previousUV = rasterUV + (currentRasterOffsetPixels - previousRasterOffsetPixels) * RenderSize.zw;""")
    if variant == "long":
        for before, after in (("float historyCount = 8.0;", "float historyCount = 32.0;"),
                              ("movingGI ? 8.0 : 256.0", "movingGI ? 32.0 : 256.0")):
            check(source.count(before) == 1, "Unexpected moving history cap")
            source = source.replace(before, after)
    return source


def build(root, catalog, target, name):
    command = [str(COOK), "--source", str(root/"source"), "--output", str(root/name),
               "--shader-catalog", str(catalog), "--shader-backend", target, "--fail-on-errors"]
    write(root/(name+"-invocation.json"), command)
    with (root/(name+".log")).open("xb") as log:
        subprocess.run(command, cwd=root, check=True, stdout=log, stderr=subprocess.STDOUT, timeout=360,
                       creationflags=subprocess.CREATE_NO_WINDOW)
    result, = (root/name/target).glob("*.rvxshader")
    return result


def main(tag, backend, variant):
    root = path_for(tag)
    root.mkdir()
    target = "DX12" if backend == "dx12" else "Vulkan"
    stock = TREE/"Tests/Fixtures/Gfx25CandidateShaders"/target
    baseline = files(stock)
    sources = files(SOURCE)
    check(len([n for n in baseline if n.endswith(".rvxshader")]) == 139, "Unexpected stock package")
    snapshot = root/"source"
    shutil.copytree(SOURCE, snapshot)
    check(files(snapshot) == sources, "Changed shader source inventory")
    source = snapshot/PROGRAM
    catalog = read(snapshot/"Programs.rvxshadercatalog.json")
    entry, = (x for x in catalog["programs"] if x["asset"] == PROGRAM and
              x["stage"] == "Pixel" and x["entry"] == "PSResolve" and target in x["backends"])
    catalog["programs"] = [entry]
    spec = root/"pixel.rvxshadercatalog.json"
    write(spec, catalog)
    pins = {p:sha(p) for p in (COOK, spec, Path(__file__).resolve(), HERE/"study.py",
                              HERE.parents[1]/"catalog_parity.py")}
    previous = build(root, spec, target, "control")
    name = previous.relative_to(root/"control").as_posix()
    check(name in baseline and parts(previous, target) == parts(stock/name, target),
          "Fresh stock shader differs from the active fixture")
    source.write_text(change(source.read_text("utf-8"), variant), encoding="utf-8", newline="\n")
    expected = dict(sources)
    expected[PROGRAM] = sha(source)
    current = build(root, spec, target, "cooked")
    a, b = parts(previous, target), parts(current, target)
    size, = struct.unpack_from("<I", b[0])
    check(current.name == previous.name and b[0][4:4+size].decode() == PROGRAM and
          a[:2] == b[:2] and a[3] == b[3] and a[2] != b[2], "Unexpected program, binding, reflection or code")
    check(files(snapshot) == expected and files(SOURCE) == sources and files(stock) == baseline and
          all(sha(p) == h for p, h in pins.items()), "Compilation input drift")
    write(root/"result.json", dict(schema="RVX.Room.MotionShader.v1", backend=backend, variant=variant, passed=True,
                                   pins={p.relative_to(ROOT).as_posix():h for p,h in pins.items()},
                                   baseline=baseline, originalPrograms=sources, sourceSha256=expected[PROGRAM],
                                   controlSha256=sha(previous), changed={name:sha(current)}))
    print("Compiled camera-only policy", variant, target, name)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--backend", choices=("dx12","vulkan"), required=True)
    parser.add_argument("--variant", choices=VARIANTS, required=True)
    main(**vars(parser.parse_args()))
