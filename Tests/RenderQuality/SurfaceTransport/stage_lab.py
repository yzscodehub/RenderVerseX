"""Stage an isolated optical fixture for the unchanged cooked model viewer."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess

import check_products as products
from check_products import require


ROOT = Path(__file__).resolve().parents[3]
TREE = ROOT / "build/win_x64_release"
HOME = ROOT / "build/RVXBatch01"
BIN = TREE / "Samples/RenderVerseSamples/Release"
EXE = "RenderVerseSamplesCooked.exe"
WRITER = TREE / "Samples/Common/Release/RVXSampleCookedCatalogWriter.exe"
LAB = Path("Assets/RenderQualityLabCooked")
ALIAS = "water-bottle-cooked-v1"
ENVIRONMENT = "pbr-reference-environment-cooked-v1"
LICENSE = "LICENSE.generated-fixtures.txt"
MANIFEST = "renderverse-samples.json"
PACKAGE = "cooked/surface-transport"
SHADERS = {"dx12": "DX12", "vulkan": "Vulkan"}
CAMERA = dict(id="hero", position=[0, 0, 1.05], target=[0, 0, 0], verticalFieldOfViewDegrees=45.0,
              nearPlane=0.01, farPlane=10.0, exposure=1.0)
NOTICE = "water-bottle-cooked-v1 is only the model-viewer lookup alias. The model is the generated SurfaceTransport fixture."


def read(path):
    def unique(pairs):
        result = {}
        for key, value in pairs:
            require(key not in result, f"Repeated key in {path}: {key}")
            result[key] = value
        return result
    return json.loads(path.read_text(encoding="utf-8-sig"), object_pairs_hook=unique)


def save(path, value):
    with path.open("x", encoding="utf-8") as out:
        json.dump(value, out, indent=2, ensure_ascii=False, allow_nan=False)
        out.write("\n")


def sha(path):
    require(path.resolve(strict=True) == path.absolute(), f"Redirected input: {path}")
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def inventory(folder):
    return {p.relative_to(folder).as_posix(): sha(p) for p in sorted(folder.rglob("*")) if p.is_file()}


def one(values, identifier):
    found = [v for v in values if v["id"] == identifier]
    require(len(found) == 1, f"Expected a single {identifier}")
    return found[0]


def describe(arm, fixture, package):
    """Keep the twelve optical materials mandatory, including in extended variants."""
    require(arm in ("v2", "v3"), "Unknown fixture arm")
    doc = read(fixture / "fixture.json")
    require(doc["model"] == "source/SurfaceTransport.gltf" and doc["units"] == "metres" and
            doc["front"] == "+Z" and doc["up"] == "+Y", "Wrong optical fixture")
    for name in ("source/SurfaceTransport.gltf", "source/SurfaceTransport.bin", "transport.profile"):
        require(doc["files"][name] == sha(fixture / name), "Changed source: " + name)
    gltf = read(fixture / doc["model"])
    model = package / products.MODEL
    data = model.read_bytes()
    payload = data.split(b"RVX_MODEL_PAYLOAD_BEGIN\n", 1)[1].split(b"RVX_MODEL_PAYLOAD_END\n", 1)[0]
    fields = products.fields(payload.decode("ascii").splitlines())
    count = int(fields["materialArtifactCount"])
    require(count == len(gltf["materials"]) >= 12 and int(fields["nodeCount"]) == len(gltf["nodes"])+1,
            "Wrong cooked model population")
    interface = doc.get("schema") == "RVX.SceneGI.ThinInterface.v1"
    if interface:
        import scene_interface
        require(arm == "v3" and count == len(gltf["nodes"]) == len(gltf["meshes"]) == 16,
                "Unexpected interface package")
        scene_interface.validate_package(doc, fixture, package, fields)
    if count == len(gltf["nodes"]) == len(gltf["meshes"]) == 12:
        rows, _, inputs, _ = products.fixture_inputs(fixture)
        files = products.product_files(package)
        products.check_manifest(files, inputs, rows, arm == "v3")
        products.check_model(data, files)
        products.check_mesh(files[products.MESH], rows, gltf, inputs["source/"+products.BIN])
    materials = []
    for i, mat in enumerate(gltf["materials"]):
        key = f"materialArtifact.{i}."
        relative = f"SurfaceTransport.rvdeps/material_{i}.rvmat"
        blob = (package / relative).read_bytes()
        require(fields[key+"path"] == relative.encode().hex() and fields[key+"contentHash"] == products.sha(blob),
                f"Wrong material reference {i}")
        thin = i == 2 or 8 <= i < 12
        if i < 12:
            row = doc["materials"][i]
            require(row["index"] == i and row["name"] == mat["name"] == products.NAMES[i] and
                    row["mode"] == products.MODES[i], f"Wrong optical material {i}")
            version = 3 if arm == "v3" and row["mode"] else 2
            products.check_material(blob, row, mat, version)
            flags = products.FLAGS[row["mode"]] if version == 3 else 0
        elif interface:
            thin = scene_interface.check_panel(blob, i, mat)
            version, flags = 2, 0
        else:
            # Optional plain opaque backdrop materials use the V2 factor path.
            require(not mat.get("extensions") and mat.get("alphaMode", "OPAQUE") == "OPAQUE" and
                    blob.startswith(b"RVX_MATERIAL_ARTIFACT_V2"), "Unexpected background material")
            version, flags = 2, 0
        mask = (flags << 37) | ((i == 1) << 33) | (thin << 34) | ((8 <= i < 12) << 35)
        materials.append(dict(index=i, name=mat["name"], version=version, sha256=products.sha(blob),
                              parameterLayoutHash=products.LAYOUT[version], featureMask=mask,
                              shadingModel=3 if thin else 0, surfacePathEligibility="ForwardTranslucency" if thin
                              else "ForwardSpecialOpaque" if flags else "DeferredOpaque"))
    slots = []
    for node in gltf["nodes"]:
        if "mesh" in node:
            slots.extend(p["material"] for p in gltf["meshes"][node["mesh"]]["primitives"])
    require(set(slots) == set(range(count)), "Every material must be attached")
    return dict(arm=arm, model=products.MODEL, modelSha256=sha(model), meshSha256=sha(package / products.MESH),
                manifestSha256=sha(package / products.MANIFEST), fixtureSha256=sha(fixture / "fixture.json"),
                materials=materials, meshes=len(gltf["meshes"]), nodes=int(fields["nodeCount"]),
                transparent=sum(materials[i]["shadingModel"] == 3 for i in slots), draws=len(slots))


def launch(output, api, commit):
    folder = output / api
    name = f"{output.name}-{api}"
    env = dict(RVX_VALIDATION_RUN_ID=name, RVX_VALIDATION_SOURCE_COMMIT=commit,
               RVX_VALIDATION_PRESET="win_x64_release")
    native = "RVX_DX12_DEBUG_QUEUE_REPORT_PATH" if api == "dx12" else "RVX_VULKAN_VALIDATION_REPORT_PATH"
    env[native] = str(folder / "native.json")
    shaders = TREE / "Tests/Fixtures/Gfx25CandidateShaders" / SHADERS[api]
    args = ["--sample", "model-viewer", "--backend", api, "--cooked-shader-root", str(shaders),
            "--pipeline", "forward-plus", "--render-path", "direct", "--quality", "high", "--view", "hero",
            "--smoke", "--frames", "120", "--capture-tick", "120", "--fixed-delta", "0.0166666666666667",
            "--wait-ready", "--ready-timeout-ms", "240000", "--ready-max-frames", "2400", "--width", "2560",
            "--height", "1440", "--screenshot", str(folder / "frame.ppm"), "--report", str(folder / "sample.json"),
            "--diagnostics", "--validation", "--borderless-window"]
    return dict(executable=str(output / "app" / EXE), cwd=str(folder), arguments=args, environment=env,
                log=str(folder / "host.log"))


def catalog_args(lab, source):
    path, model = lab / "catalog.json", lab / PACKAGE
    return [str(WRITER), "--input-catalog", str(path), "--output-catalog", str(path),
            "--asset-root", str(lab), "--source-root", str(source), "--manifest", str(model / products.MANIFEST),
            "--cooked-root", str(model), "--cooked-root-relative", PACKAGE, "--asset-id", ALIAS,
            "--asset-kind", "model", "--asset-path-relative", PACKAGE + "/" + products.MODEL,
            "--source-path", products.GLTF, "--source-name", "SurfaceTransport generated optical fixture",
            "--source-uri", "urn:rvx:generated-surface-transport", "--source-version", "1",
            "--attribution", "Generated by RenderVerseX contributors using material_fixture.py.",
            "--modification-notice", NOTICE, "--derived-from", "surface-transport-source-v1",
            "--generation-recipe", "surface-transport-lab-v1", "--usage-policy", "optional-nightly",
            "--qualification-eligible", "false"]


def run(arm, output, model_root, fixture):
    output = output.resolve()
    require(output.is_relative_to(ROOT / "build") and not output.is_relative_to(TREE) and not output.exists(),
            "Expected a fresh private directory under build, outside the configured tree")
    fixture, model_root = fixture.resolve(strict=True), model_root.resolve(strict=True)
    require(not any(output.is_relative_to(p) for p in (fixture, model_root)), "Output overlaps input")
    details = describe(arm, fixture, model_root)
    commit = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=ROOT, text=True).strip()
    app = output / "app"
    lab, original = app / LAB, BIN / LAB
    catalog, manifest = read(original / "catalog.json"), read(original / MANIFEST)
    environment = one(catalog["assets"], ENVIRONMENT)
    viewer = one(manifest["samples"], "model-viewer")
    one(viewer["cameraBookmarks"], "hero").update(CAMERA)
    output.mkdir(parents=True, exist_ok=False)
    lab.mkdir(parents=True)
    for source in [BIN / EXE, *BIN.glob("*.dll")]:
        shutil.copyfile(source, app / source.name)
        require(sha(app / source.name) == sha(source), "Changed host binary")
    for source in original.glob("LICENSE*.txt"):
        shutil.copyfile(source, lab / source.name)
    for name in environment["files"]:
        path = Path(name["path"])
        require(not path.is_absolute() and ".." not in path.parts and path.parts[0] == "cooked",
                "Unsafe environment package path")
        require(sha(original / path) == name["sha256"], "Changed reference environment")
        (lab / path).parent.mkdir(exist_ok=True, parents=True)
        shutil.copyfile(original / path, lab / path)
    shutil.copytree(model_root, lab / PACKAGE)
    require(inventory(model_root) == inventory(lab / PACKAGE), "Changed model package")
    save(lab / MANIFEST, manifest)
    save(lab / "catalog.json", dict(schemaId="RVX.SampleAssetCatalog", schemaVersion=4, assets=[environment]))
    args = catalog_args(lab, fixture / "source")
    with (output / "writer.log").open("xb") as stream:
        subprocess.run(args, cwd=output, stdout=stream, stderr=subprocess.STDOUT, check=True,
                       creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    generated = one(read(lab / "catalog.json")["assets"], ALIAS)
    require(generated["contentIdentity"]["digest"] == details["modelSha256"] and
            generated["license"]["file"] == LICENSE, "Catalog admission or license mismatch")
    plans, programs = {}, {}
    for api, backend in SHADERS.items():
        (output / api).mkdir()
        plans[api] = launch(output, api, commit)
        folder = TREE / "Tests/Fixtures/Gfx25CandidateShaders" / backend
        programs[api] = dict(root=str(folder), files=inventory(folder), receiptSha256=sha(folder.with_suffix(".sha256")))
        require(any(k.endswith(".rvxshader") for k in programs[api]["files"]), "Missing shader programs")
    result = dict(schema="RVX.SurfaceLab.Stage.v1", passed=True, commit=commit, lookupAlias=ALIAS, note=NOTICE,
                  fixture=str(fixture), sourceModelRoot=str(model_root), product=details, camera=CAMERA,
                  manifestSha256=sha(lab / MANIFEST), catalogSha256=sha(lab / "catalog.json"),
                  licenseSha256=sha(lab / LICENSE), writerSha256=sha(WRITER), writerArguments=args,
                  executableSha256=sha(app / EXE), files=inventory(app), shaders=programs, runs=plans)
    save(output / "stage.json", result)
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--arm", choices=("v2", "v3"), required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--model-root", type=Path)
    parser.add_argument("--fixture", type=Path, default=HOME / "surface-fixture")
    args = parser.parse_args()
    report = run(args.arm, args.output, args.model_root or HOME / ("surface-" + args.arm), args.fixture)
    print(args.output / "stage.json", report["product"]["modelSha256"])
