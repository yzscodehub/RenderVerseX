"""Cook an isolated, attributed grey-room material variant using the local Release tools."""
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import stat
import struct
import subprocess

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[4]
TREE = ROOT / "build/win_x64_release"
HOME = ROOT / "build/Reference"
WORK = TREE / "Studies/RoomMaterials"
SOURCE = ROOT / "assets/models/grey-white-room"
STOCK = TREE / "Samples/RenderVerseSamples/Release/Assets/AuthoredLivingRoomCooked"
COOK = TREE / "Source/Programs/RVXCook/Release/RVXCook.exe"
WRITER = TREE / "Samples/Common/Release/RVXSampleCookedCatalogWriter.exe"
HELPER = ROOT / "Scripts/Assets/generate_external_asset_catalog_v4.py"
spec = importlib.util.spec_from_file_location("room_material_catalog", HELPER)
catalog = importlib.util.module_from_spec(spec)
spec.loader.exec_module(catalog)
SCHEMA = "RVX.Specular.MaterialPackage.v1"
MODEL = "grey-white-room-v1"
ENV = "grey-white-room-environment-v1"
GLTF = "living_room_extended.gltf"
RVA = "living_room_extended.rva"
MANIFEST = "CookManifest.rvxmanifest"
MARKER = ".rvx-authored-scene-ready"
SAMPLES = "renderverse-samples.json"
RECIPE = "grey-white-room-cook-v3-fractional-coat"
NOTICE = ("Derived material study. Floor clearcoat factor changed to 0.5 and TableWood to 0.25. "
          "Original geometry, textures, camera, glass and environment retained.")
FACTORS = {1: ("Floor", .5), 2: ("TableWood", .25), 6: ("Paneling", 1.)}
LOCKS = {
    SOURCE/"catalog.json": "709ad24ddb1cc8958b58bf0d20790c3c0143ef49f74cae6e702f4eadb7b31996",
    STOCK/"catalog.json": "53146fe39a9d444e2193d7c3c37cc9925e088ce4888378087d71c5c920816bc3",
    STOCK/SAMPLES: "922493ceff34e95b84d311831f89ba58a2615b71a3513543ec9f99398994343a",
}


def check(ok, message):
    if not ok:
        raise ValueError(message)


def sha(data):
    return hashlib.sha256(data).hexdigest()


def plain(path):
    check(path.is_relative_to(ROOT) and path.resolve() == path, f"Redirected path: {path}")
    for part in (path, *path.parents):
        if part == ROOT:
            break
        if os.path.lexists(part):
            meta = part.lstat()
            check(not stat.S_ISLNK(meta.st_mode) and
                  not getattr(meta, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT,
                  f"Redirected input or destination: {part}")
    return path


def locations(tag, fresh=False):
    check(re.fullmatch("[a-z][a-z0-9-]{0,36}", tag) and
          not re.fullmatch("con|prn|aux|nul|(?:com|lpt)[1-9]", tag), "Invalid study tag")
    result, work = plain(HOME/tag), plain(WORK/tag)
    if fresh:
        check(not any(os.path.lexists(p) for p in (result, work)), "Choose an unused tag")
    return result, work, result/STOCK.name


def digest(p):
    check(plain(p).is_file(), f"Missing file: {p}")
    return catalog.sha256(p)


def inventory(root):
    out = {}
    def walk(folder):
        for path in plain(folder).iterdir():
            if plain(path).is_dir():
                walk(path)
            else:
                check(path.stat().st_nlink == 1, f"Shared file in private package: {path}")
                out[path.relative_to(root).as_posix()] = digest(path)
    walk(root)
    return out


def write(path, data):
    with plain(path).open("xb") as stream:
        stream.write(data)


def encode(obj):
    return (json.dumps(obj, indent=2, sort_keys=True, allow_nan=False) + "\n").encode()


def read(path):
    return json.loads(plain(path).read_bytes())


def baseline():
    pins = dict(LOCKS)
    for p, h in LOCKS.items():
        check(digest(p) == h, f"Unrecognized room identity: {p}")
    for folder in (SOURCE, STOCK):
        doc = read(folder/"catalog.json")
        for asset in doc["assets"]:
            if folder == SOURCE and asset["kind"] != "model":
                continue
            for record in asset["files"]:
                path = folder/record["path"]
                check(digest(path) == record["sha256"] and path.stat().st_size == record["byteCount"],
                      f"Changed room dependency: {path}")
                pins[path] = record["sha256"]
    check(plain(STOCK/MARKER).read_text().strip() == pins[STOCK/"catalog.json"], "Stale ready marker")
    for p in (STOCK/MARKER, Path(__file__).resolve(), HELPER, COOK, WRITER,
              *COOK.parent.glob("*.dll"), *WRITER.parent.glob("*.dll")):
        pins[p] = digest(p)
    return pins


def derive(blob):
    """Keep the original JSON bytes except the two scalar values, including all glTF extras."""
    expected = json.loads(blob)
    for i, (name, value) in FACTORS.items():
        mat = expected["materials"][i]
        coat = mat["extensions"]["KHR_materials_clearcoat"]
        check(mat["name"] == name and coat["clearcoatFactor"] == 1, "Unexpected source coat")
        coat["clearcoatFactor"] = value
    glass = expected["materials"][12]
    check(glass["name"] == "Glass" and glass["extensions"]["KHR_materials_transmission"]["transmissionFactor"] == 1,
          "Unexpected source glass")
    key = b'"clearcoatFactor": 1.0'
    check(blob.count(key) == 3, "Unexpected clearcoat set")
    for value in (b"0.5", b"0.25"):
        blob = blob.replace(key, key[:-3]+value, 1)
    check(json.loads(blob) == expected, "Unrelated source changes")
    return blob


def source_files():
    doc = read(SOURCE/"catalog.json")
    model, = [a for a in doc["assets"] if a["kind"] == "model"]
    doc["assets"] = [model]
    files = {r["path"]: (SOURCE/r["path"]).read_bytes() for r in model["files"]}
    files[GLTF] = derive(files[GLTF])
    root, = [r for r in model["files"] if r["path"] == GLTF]
    root.update(byteCount=len(files[GLTF]), sha256=sha(files[GLTF]))
    model.update(assetContentId=catalog.asset_content_id(model["files"]),
                 contentIdentity=catalog.dependency_identity(model["files"]), modificationNotice=NOTICE)
    return {**files, "catalog.json": encode(doc)}


def material(data, index):
    """Read the fixed V2 layout in CookedMaterialArtifact.cpp::WritePayload."""
    check(len(data) > 68 and data[:24] == b"RVX_MATERIAL_ARTIFACT_V2" and
          struct.unpack_from("<IQ", data, 24) == (2, len(data)-68) and
          data[36:68] == hashlib.sha256(data[68:]).digest(), "Bad material envelope")
    pos = 68
    for skip, expected in ((0, "RVX_MATERIAL_ARTIFACT_WRITER_ABI_V2"), (0, f"{GLTF}#material_{index}"),
                           (18, "thin-transmission-v2" if index == 12 else "standard-lit-v2")):
        pos += skip
        n, = struct.unpack_from("<I", data, pos)
        pos += 4
        check(data[pos:pos+n] == expected.encode(), "Unexpected material identity")
        pos += n
    pos += 16 + 16*4  # layout hash, permutation, 16 floats preceding clearcoat
    coat, rough = struct.unpack_from("<ff", data, pos)
    transmission, ior = struct.unpack_from("<ff", data, pos+51)
    return pos, dict(factor=coat, roughness=rough, transmission=transmission, ior=ior)


def check_material(original, actual, index):
    offset, prior = material(original, index)
    _, values = material(actual, index)
    required = FACTORS.get(index, ("", 0.))[1]
    check(prior["factor"] == float(index in FACTORS) and values["factor"] == required and
          values["transmission"] == float(index == 12) and (index != 12 or values["ior"] == 1.5),
          f"Wrong material factors at {index}")
    # V2 header hash covers every payload byte. Permit only that hash and one float.
    check(actual[68:] == original[68:offset]+struct.pack("<f", required)+original[offset+4:],
          f"Unexpected parameter, binding or UV change at {index}")
    return values


def check_model(original, actual, replacements):
    """Only dependency hashes may differ in the V3 hierarchy, bounds and transforms."""
    head, payload = original.split(b"RVX_MODEL_PAYLOAD_BEGIN\n")
    payload = payload.removesuffix(b"RVX_MODEL_PAYLOAD_END\n")
    for i, (old, new) in replacements.items():
        name = f"materialArtifact.{i}.contentHash=".encode()
        check(payload.count(name+old.encode()) == 1, "Unexpected material reference")
        payload = payload.replace(name+old.encode(), name+new.encode())
    h = 14695981039346656037
    for byte in payload:
        h = ((h ^ byte)*1099511628211) & 0xffffffffffffffff
    head = re.sub(rb"contentHash=[a-f0-9]{16}", f"contentHash={h:016x}".encode(), head)
    check(actual == head+b"RVX_MODEL_PAYLOAD_BEGIN\n"+payload+b"RVX_MODEL_PAYLOAD_END\n",
          "Changed hierarchy, geometry reference, transforms or material identity")


def identities(manifest):
    """Mirror CookManifest.cpp BuildRecipeHash and ComputeCookedContentIdentity for this one model."""
    fields = dict(line.split("=", 1) for line in manifest.splitlines() if "=" in line)
    def entry(key):
        return fields["entry.0."+key]

    def files(name):
        return "".join(f"{name}.{field}={entry(f'{name}.{i}.{field}')}\n"
                       for i in range(int(entry(name+"Count"))) for field in ("path","byteCount","sha256"))

    tool = f"toolName={fields['toolName']}\ntoolVersion={fields['toolVersion']}\n"
    recipe = ("recipeSchema=RVX_COOK_RECIPE_V1\n"+tool+
              f"importer={entry('importer')}\nassetType=Model\noutput.path={RVA}\nsource.path={GLTF}\n"+
              f"source.byteCount={entry('source.byteCount')}\nsource.sha256={entry('source.sha256')}\n"+
              "sourceDependencyCount=1\n"+files("sourceDependency")+
              f"cookSettingsHash={entry('cookSettingsHash')}\ndependencyCount=25\n"+files("dependency"))
    fields["entry.0.recipeHash"] = sha(recipe.encode())
    closure = "RVX_COOKED_CONTENT_CLOSURE_V1\n"+tool+"entryCount=1\n"
    closure += "".join(f"entry.0.{key}={entry(key)}\n" for key in
                       ("source","output","type","importer","cookSettingsHash","recipeHash","artifactCount"))
    closure += "".join("entry.0."+line for line in files("artifact").splitlines(keepends=True))
    return entry("recipeHash"), sha(closure.encode())


def commands(work, package):
    source = work/"source"
    out = package/"cooked"/MODEL
    manifest = out/MANIFEST
    origin = read(SOURCE/"catalog.json")["assets"][0]
    credit = origin["source"]
    return [list(map(str, args)) for args in (
        [COOK, "--source", source, "--output", out, "--manifest", manifest,
         "--non-recursive", "--fail-on-errors", "--model-only"],
        [WRITER, "--input-catalog", work/"environment.json", "--output-catalog", package/"catalog.json",
         "--source-catalog", source/"catalog.json", "--asset-root", package, "--source-root", source,
         "--manifest", manifest, "--cooked-root", out, "--cooked-root-relative", f"cooked/{MODEL}",
         "--asset-id", MODEL, "--asset-kind", "model", "--asset-path-relative", f"cooked/{MODEL}/{RVA}",
         "--source-path", GLTF, "--source-name", credit["name"], "--source-uri", credit["uri"],
         "--source-version", credit["version"], "--attribution", origin["attribution"],
         "--modification-notice", NOTICE, "--derived-from", origin["id"], "--generation-recipe", RECIPE,
         "--usage-policy", "optional-nightly", "--qualification-eligible", "false"])]


def environment():
    doc = read(STOCK/"catalog.json")
    doc["assets"] = [a for a in doc["assets"] if a["id"] == ENV]
    return doc


def verify_package(package, inputs):
    actual = inventory(package)
    expected = read(STOCK/"catalog.json")
    model, sky = expected["assets"]
    relative = f"cooked/{MODEL}/"
    out = package/relative
    changes = {relative+f"living_room_extended.rvdeps/material_{i}.rvmat" for i in (1,2)}
    changed = changes | {relative+RVA, relative+MANIFEST}
    files = {r["path"]: r["sha256"] for a in (model,sky) for r in a["files"]}
    files[SAMPLES] = LOCKS[STOCK/SAMPLES]
    check(actual.keys() == files.keys() | {"catalog.json", MARKER} and
          {k for k,h in files.items() if actual[k] != h} == changed,
          "Expected exactly two material changes, their model and cook manifest")
    materials = {}
    links = {}
    for i in range(19):
        path = relative+f"living_room_extended.rvdeps/material_{i}.rvmat"
        values = check_material((STOCK/path).read_bytes(), (package/path).read_bytes(), i)
        if i in FACTORS or i == 12:
            materials[FACTORS[i][0] if i in FACTORS else "Glass"] = dict(index=i, **values)
        if path in changes:
            links[i] = (files[path], actual[path])
    check_model((STOCK/relative/RVA).read_bytes(), (out/RVA).read_bytes(), links)

    # Compare against the complete stock manifest, including settings, warnings,
    # every texture and the mesh artifact containing all geometry and UVs.
    manifest = (STOCK/relative/MANIFEST).read_text(encoding="utf8")
    for path in changes | {relative+RVA}:
        manifest = manifest.replace(files[path], actual[path])
    original = (SOURCE/GLTF).read_bytes()
    manifest = manifest.replace(sha(original), sha(inputs[GLTF])).replace(
        f"source.byteCount={len(original)}\n", f"source.byteCount={len(inputs[GLTF])}\n")
    recipe, closure = identities(manifest)
    cook = model["cook"]
    manifest = manifest.replace(cook["recipeHash"], recipe)
    check((out/MANIFEST).read_text(encoding="utf8") == manifest, "Unexpected cook recipe or dependency")
    for row in model["files"]:
        row["sha256"] = actual[row["path"]]
        check((package/row["path"]).stat().st_size == row["byteCount"], "Changed artifact size")
    model.update(modificationNotice=NOTICE, assetContentId=catalog.asset_content_id(model["files"]))
    model["generation"].update(recipe=RECIPE, recipeHash=recipe)
    model["contentIdentity"]["digest"] = actual[relative+RVA]
    cook["manifestContentIdentity"]["digest"] = actual[relative+MANIFEST]
    cook["cookedContentIdentity"]["digest"] = closure
    cook.update(recipeHash=recipe, sourceContentIdentity=json.loads(inputs["catalog.json"])["assets"][0]["contentIdentity"])
    expected["assets"] = [sky,model]  # CatalogWriter appends the derived model to the environment.
    check(read(package/"catalog.json") == expected and (package/MARKER).read_text().strip() == actual["catalog.json"],
          "Catalog, attribution, closure or ready marker mismatch")
    return actual, materials


def evidence(tag):
    root, work, package = locations(tag)
    pins = baseline()
    inputs = source_files()
    check(inventory(work/"source") == {k:sha(v) for k,v in inputs.items()}, "Private input drift")
    pins.update({work/"source"/k:sha(v) for k,v in inputs.items()})
    check(read(work/"environment.json") == environment(), "Environment input changed")
    for name in ("environment.json", "cook.log", "writer.log"):
        pins[work/name] = digest(work/name)
    files, materials = verify_package(package, inputs)
    doc = dict(schema=SCHEMA, passed=True, tag=tag, package=str(package), files=files,
               commands=commands(work,package), materials=materials, pins={str(k):v for k,v in pins.items()})
    return doc, pins


def validate(tag):
    root, _, package = locations(tag)
    path = root/"result.json"
    h = digest(path)
    doc, pins = evidence(tag)
    check(encode(read(path)) == encode(doc) and digest(path) == h, "Unbound material package receipt")
    pins.update({package/k:v for k,v in doc["files"].items()})
    pins[path] = h
    return package, pins


def main(tag):
    check(__debug__ and Path.cwd().resolve() == ROOT, "Run from the repository root")
    root, work, package = locations(tag, fresh=True)
    pins = baseline()
    inputs = source_files()
    root.mkdir(parents=True)
    work.mkdir(parents=True)
    (work/"source").mkdir()
    for name,data in inputs.items():
        write(work/"source"/name, data)
    sky = environment()
    write(work/"environment.json", encode(sky))
    (package/"cooked"/ENV).mkdir(parents=True)
    for row in sky["assets"][0]["files"]:
        write(package/row["path"], (STOCK/row["path"]).read_bytes())
    write(package/SAMPLES, (STOCK/SAMPLES).read_bytes())
    for cmd, log in zip(commands(work,package), ("cook.log", "writer.log"), strict=True):
        with (work/log).open("xb") as stream:
            subprocess.run(cmd, cwd=work, check=True, stdout=stream, stderr=subprocess.STDOUT,
                           creationflags=subprocess.CREATE_NO_WINDOW, timeout=480)
    write(package/MARKER, (digest(package/"catalog.json")+"\n").encode())
    doc, after = evidence(tag)
    check(all(after[k] == v for k,v in pins.items()), "Cook inputs changed during execution")
    write(root/"result.json", encode(doc))
    validate(tag)
    print("Verified", package, doc["materials"])


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("tag")
    main(**vars(cli.parse_args()))
