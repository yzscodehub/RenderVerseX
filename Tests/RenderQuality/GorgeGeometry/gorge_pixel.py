"""Cook only the selected Gorge materials' simplified GBuffer pixel path."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
from typing import NamedTuple

from run_gorge import (HOME, NAME_PATTERN, ROOT, TREE, digest, launcher_pins, pinned_shaders,
                       read, read_reference, require, revision, verify_pins, write)


SOURCE = ROOT / "Source/Runtime/Render/Shaders"
COOKER = TREE / "Source/Programs/RVXCook/Release/RVXCook.exe"
CATALOG = "Programs.rvxshadercatalog.json"
ASSET = "DefaultLit.hlsl"
ENTRY = "PSGBuffer"
HEADER_BYTES = 200


class ShaderArtifact(NamedTuple):
    identity: tuple[str, ...]
    abi: tuple[int, ...]
    permutation: bytes
    code: bytes
    reflection: bytes


def artifact(path):
    raw = path.read_bytes()
    require(len(raw) >= HEADER_BYTES and raw.startswith(b"RVXSHD2\0"), f"Invalid shader artifact: {path}")
    version, endian, header = struct.unpack_from("<III", raw, 8)
    require((version, endian, header) == (2, 0x01020304, HEADER_BYTES) and
            struct.unpack_from("<Q", raw, 32)[0] == len(raw), f"Invalid shader header: {path}")
    sections = []
    end = header
    for start in (72, 88, 104, 120):
        offset, size = struct.unpack_from("<QQ", raw, start)
        require(offset == end and offset + size <= len(raw), f"Invalid shader section: {path}")
        end = offset + size
        sections.append(raw[offset:end])
    identity, permutation, code, reflection = sections
    require(end == len(raw) and code.startswith(b"DXBC"), f"Expected a DX12 shader program: {path}")
    strings = []
    offset = 0
    for _ in range(4):
        require(offset + 4 <= len(identity), f"Invalid shader identity: {path}")
        size, = struct.unpack_from("<I", identity, offset)
        offset += 4
        require(offset + size <= len(identity), f"Invalid shader identity: {path}")
        strings.append(identity[offset:offset+size].decode("utf-8"))
        offset += size
    require(offset == len(identity), f"Unexpected shader identity: {path}")
    abi = (*struct.unpack_from("<III", raw, 20), *struct.unpack_from("<QQ", raw, 40))
    return ShaderArtifact(tuple(strings), abi, permutation, code, reflection)


def source_hashes(root):
    return {p.relative_to(root).as_posix(): digest(p) for p in sorted(root.rglob("*")) if p.is_file()}


def selected_catalog():
    catalog = read(SOURCE / CATALOG)
    programs = [p for p in catalog["programs"] if p["asset"] == ASSET and p["entry"] == ENTRY and
                p["stage"] == "Pixel" and "DX12" in p["backends"]]
    require(len(programs) == 1 and not programs[0].get("defines"), "Expected the standard GBuffer pixel program")
    return {**catalog, "programs": programs}


def simplified(original, slots):
    signature = (
        rb"GBufferOutput PSGBuffer\(PSInput input, bool isFrontFace : SV_IsFrontFace\)\r?\n"
        rb"\{(\r?\n)"
    )
    points = list(re.finditer(signature, original))
    require(len(points) == 1, "Cannot locate the stock GBuffer pixel entry")
    point = points[0]
    selector = f"(MaterialTableIndex == {slots[0]}u || MaterialTableIndex == {slots[1]}u)"
    branch = """    // Isolated Gorge experiment. Direct-only and opaque so raster coverage is preserved.
    const uint gorgeTextureMask = MATERIAL_TEXTURE_BASE_COLOR | MATERIAL_TEXTURE_NORMAL |
                                  MATERIAL_TEXTURE_METALLIC_ROUGHNESS | MATERIAL_TEXTURE_OCCLUSION;
    [branch]
    if (input.MaterialParameterSlot == 0xffffffffu && __GORGE_SLOTS__ &&
        AlphaMode == MATERIAL_ALPHA_OPAQUE && BlendMode == MATERIAL_BLEND_OPAQUE &&
        Workflow == MATERIAL_WORKFLOW_METALLIC_ROUGHNESS && ShadingModel == MATERIAL_SHADING_MODEL_STANDARD_LIT &&
        (TextureFlags & ~gorgeTextureMask) == 0u &&
        !RVXHasLandscapeSurface(input.TexCoord1, CurrentVegetationWind))
    {
        float3 normal = SafeNormalize(input.WorldNormal, float3(0.0f, 0.0f, 1.0f));
        float4 tangent = input.WorldTangent;
        RVXResolveFrontFaceBasis(isFrontFace, DoubleSided, normal, tangent);
        float roughness = RoughnessFactor;
        float clearcoatVariance = 0.0f;
        [branch] if (DirectionalShadowReceiverParams.z > 0.5f)
        {
            clearcoatVariance = EstimateNormalVariance(ddx(normal), ddy(normal));
            roughness = FilterSpecularRoughness(roughness, clearcoatVariance);
        }

        GBufferOutput gorge;
        gorge.baseColorAO = float4(BaseColorFactor.rgb, 1.0f);
        gorge.normalRoughnessMetallic = float4(
            EncodeGBufferOctNormal(SafeNormalize(normal, float3(0.0f, 0.0f, 1.0f))),
            clamp(roughness, 0.04f, 1.0f), saturate(MetallicFactor));
        gorge.emissiveReserved = float4(EmissiveColor_Strength.xyz * EmissiveColor_Strength.w,
            PackDeferredShadowReceiver(input.ReceivesShadowValue > 0.5f ? 1.0f : 0.0f, clearcoatVariance));
        gorge.materialTableIndex = MaterialTableIndex;
        return gorge;
    }

"""
    branch = branch.replace("__GORGE_SLOTS__", selector).encode("utf-8").replace(b"\n", point.group(1))
    return original[:point.end()] + branch + original[point.end():]


def cook_program(work, source, catalog, name, expected_file):
    out = work / name
    log = work / (name + ".log")
    args = list(map(str, (COOKER, "--source", source, "--output", out, "--shader-catalog", catalog,
                          "--shader-backend", "DX12", "--fail-on-errors")))
    with log.open("xb") as stream:
        subprocess.run(args, cwd=ROOT, stdout=stream, stderr=subprocess.STDOUT, check=True, timeout=120)
    programs = list((out / "DX12").glob("*.rvxshader"))
    require(len(programs) == 1 and programs[0].name == expected_file, "Cook returned a different shader program")
    return programs[0], dict(argv=args, cwd=str(ROOT), stdoutSHA256=digest(log))


def abi_equal(candidate, stock):
    return (candidate.identity, candidate.abi, candidate.permutation, candidate.reflection) == (
        stock.identity, stock.abi, stock.permutation, stock.reflection)


def code_digest(artifact):
    return hashlib.sha256(artifact.code).hexdigest()


def validate_cook(work, expected, stock_path, files):
    """Validate the current cook against the approved program, independent of its launch paths."""
    result_path = work / "result.json"
    result_sha = digest(result_path)
    receipt = read(result_path)
    output = work / "shaders/DX12"
    name = stock_path.name
    stock_hash = expected["stockCodeSha256"]
    changed_hash = expected["variantCodeSha256"]
    require(receipt["schema"] == "RVX.GorgeGeometry.PixelCook.v1" and
            re.fullmatch(r"[0-9a-f]{40}|[0-9a-f]{64}", receipt["sourceCommit"]) and
            Path(receipt["artifactRoot"]) == output and receipt["files"] == files and
            receipt["changedPrograms"] == expected["changedPrograms"] == [name] and
            receipt["materialSlots"] == expected["materialSlots"] == {"211": 453, "212": 454} and
            receipt["program"] == expected["program"] == {"asset": ASSET, "entry": ENTRY} and
            receipt["stockCodeSha256"] == receipt["recookedStockCodeSha256"] == stock_hash and
            receipt["variantCodeSha256"] == changed_hash and stock_hash != changed_hash,
            "The Gorge diagnostic cook receipt does not identify the approved program and material slots")
    stock = artifact(stock_path)
    path = output / name
    changed = artifact(path)
    require(stock.identity[:2] == (ASSET, ENTRY) and abi_equal(changed, stock) and
            code_digest(stock) == stock_hash and code_digest(changed) == changed_hash,
            "The Gorge diagnostic package contains an unexpected GBuffer DXBC or binding ABI")

    source = source_hashes(SOURCE)
    require(source == receipt["shaderInputs"], "Current Gorge shader sources changed since the diagnostic cook")
    variant = hashlib.sha256(simplified((SOURCE / ASSET).read_bytes(), (453, 454))).hexdigest()
    staged = {**source, ASSET: variant}
    staged_dir = work / "source"
    catalog = work / CATALOG
    require(staged == receipt["variantSource"] == source_hashes(staged_dir) and
            digest(catalog) == receipt["shaderCatalogSha256"] and read(catalog) == selected_catalog(),
            "The staged Gorge shader source or one-program catalog disagrees with the current cook")
    return {result_path: result_sha, catalog: receipt["shaderCatalogSha256"], Path(__file__).resolve(): digest(__file__),
            **{SOURCE / name: sha for name, sha in source.items()},
            **{staged_dir / name: sha for name, sha in staged.items()}}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--slots", nargs=2, type=int, required=True, metavar=("MESH211", "MESH212"))
    parser.add_argument("--dry-run", action="store_true", help="Inspect source and stock pins without cooking or writing")
    args = parser.parse_args()
    require(os.name == "nt" and Path.cwd().resolve() == ROOT and HOME.resolve(strict=True) == HOME,
            "Use the checkout root and a local build/N0 directory on Windows")
    require(re.fullmatch(NAME_PATTERN, args.tag), "Invalid N0 output tag")
    require(args.slots == [453, 454], "The accepted Gorge diagnostic targets material slots 453 and 454")
    work = HOME / args.tag
    require(not work.exists() and not work.is_symlink(), f"Preserving existing output: {work}")
    reference = read_reference()
    shader_root, stock_pins, _ = pinned_shaders(reference, None)
    input_pins = {**launcher_pins(Path(__file__).resolve()), **stock_pins}
    for path in (COOKER, *sorted(COOKER.parent.glob("*.dll"))):
        input_pins[path] = digest(path)
    verify_pins(input_pins)
    accepted = {p: artifact(p) for p in sorted((shader_root / "DX12").glob("*.rvxshader"))}
    matching = [p for p, program in accepted.items() if program.identity[:2] == (ASSET, ENTRY)]
    require(len(matching) == 1 and len(accepted) == 139, "Stock GBuffer pixel program is ambiguous")
    stock_path = matching[0]
    stock = accepted[stock_path]
    expected = reference["diagnosticPixelCook"]
    require(expected["changedPrograms"] == [stock_path.name] and code_digest(stock) == expected["stockCodeSha256"],
            "Unexpected stock PSGBuffer DXBC")
    del accepted
    inputs = source_hashes(SOURCE)
    variant = simplified((SOURCE / ASSET).read_bytes(), args.slots)
    variant_digest = hashlib.sha256(variant).hexdigest()
    catalog = selected_catalog()
    print(f"{ASSET}:{ENTRY} -> {stock_path.name}; slots {args.slots}; source {variant_digest}", flush=True)
    if args.dry_run:
        return

    commit = revision()
    work.mkdir(exist_ok=False)
    source = work / "source"
    shutil.copytree(SOURCE, source)
    require(source_hashes(source) == inputs, "Shader inputs changed while staging")
    single_catalog = work / CATALOG
    write(single_catalog, catalog)
    baseline_file, baseline_command = cook_program(work, source, single_catalog, "stock-recook", stock_path.name)
    baseline = artifact(baseline_file)
    require(abi_equal(baseline, stock) and baseline.code == stock.code,
            "Unmodified source did not reproduce the stock GBuffer DXBC and binding ABI")
    require(source_hashes(source) == inputs, "Unmodified cook changed staged source")
    (source / ASSET).write_bytes(variant)
    staged = {**inputs, ASSET: variant_digest}
    require(source_hashes(source) == staged, "Variant changed additional shader sources")
    changed_file, changed_command = cook_program(work, source, single_catalog, "variant", stock_path.name)
    changed = artifact(changed_file)
    require(abi_equal(changed, stock) and code_digest(changed) == expected["variantCodeSha256"],
            "Pixel diagnostic did not produce the approved PSGBuffer DXBC and binding ABI")

    output = work / "shaders/DX12"
    output.mkdir(parents=True)
    for path in stock_pins:
        destination = output / path.name if path.suffix == ".rvxshader" else output.parent / path.name
        shutil.copyfile(changed_file if path == stock_path else path, destination)
    files = source_hashes(output)
    stock_files = {p.name: sha for p, sha in stock_pins.items() if p.suffix == ".rvxshader"}
    require(files == {**stock_files, stock_path.name: digest(changed_file)}, "Unexpected shaders in final package")
    verify_pins(input_pins)
    require(source_hashes(SOURCE) == inputs and source_hashes(source) == staged and revision() == commit,
            "Shader source or source commit changed during cook")
    write(work / "result.json", dict(schema="RVX.GorgeGeometry.PixelCook.v1", sourceCommit=commit,
          artifactRoot=str(output), files=files, changedPrograms=[stock_path.name],
          materialSlots={"211": args.slots[0], "212": args.slots[1]}, program=dict(asset=ASSET, entry=ENTRY),
          inputs={str(p): sha for p, sha in input_pins.items()}, shaderInputs=inputs, variantSource=staged,
          shaderCatalogSha256=digest(single_catalog), stockCodeSha256=code_digest(stock),
          recookedStockCodeSha256=code_digest(baseline), variantCodeSha256=code_digest(changed),
          commands=dict(stockRecook=baseline_command, variant=changed_command)))
    print(f"Cooked {len(files)} DX12 programs; changed only {stock_path.name}", flush=True)


if __name__ == "__main__":
    main()
