#!/usr/bin/env python3
"""Assemble one local x64 Windows cooked showcase, or audit a relocated copy.

make needs the approved host digest and a Release build with both published
shader fixtures. verify takes a package directory and an optional external
manifest digest. Neither command launches a program or searches PATH for DLLs.
Keep the returned manifest digest outside the package to identify a release.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import math
import os
from pathlib import Path, PureWindowsPath
import re
import shutil
import stat
import struct
import sys
import tempfile

# Use the existing PE import and delay-import parser. Never import from the
# package, the selected build tree, or an operator-supplied scripts directory.
REPO = next(p for p in Path(__file__).resolve().parents
            if (p / "Scripts/check_shipping_dynamic_dependencies.py").is_file()
            and (p / "Docs/module-boundaries.json").is_file())
sys.path.insert(0, str(REPO / "Scripts"))
try:
    import check_shipping_dynamic_dependencies as pe
finally:
    sys.path.pop(0)

HOST = "RenderVerseSamplesCooked.exe"
MANIFEST = "package.json"
APIS = {"DX12": 3, "Vulkan": 4}
PROFILES = {"realtime": ("diffuse", "1"), "cinematic": ("lit", "2")}
QHD_RENDER_BUDGET_MIB = 4096
UHD_RENDER_BUDGET_MIB = 6144
# Only these app-local DLLs have a pinned package-to-license mapping.
LIBS = {"fmt.dll": "fmt", "spdlog.dll": "spdlog", "glfw3.dll": "glfw3",
        "D3D12MA.dll": "d3d12-memory-allocator", "vulkan-1.dll": "vulkan-loader"}
LOCAL = {key.casefold(): key for key in LIBS}
OS_EXTRAS = ("d3d11.dll", "xinput1_4.dll")
SCENES = {
    "rainfall-gorge": ("RainfallGorgeCooked", ".rvx-rainfall-gorge-ready", "rainfall-gorge-v1"),
    "bistro-showcase": ("BistroCooked", ".rvx-bistro-ready", "bistro-v1"),
    "authored-living-room": ("AuthoredLivingRoomCooked", ".rvx-authored-scene-ready", "grey-white-room-v1"),
    "roadside-station": ("RoadsideStationCooked", ".rvx-roadside-station-ready", "roadside-station-v1"),
}
NATURE = {"Nature/heights.r16", "Nature/layout.json", "Nature/LICENSE.txt", "Nature/material-sources.json"}
GEOMETRY = {"Geometry/descriptor.json", "Geometry/geometry.rvpages"}
HEADER = struct.Struct("<8s8I2Q32s32s8s")
PAGE = struct.Struct("<8IQ2I32s")
STAGES = ("Vertex Hull Domain Geometry Pixel Compute Mesh Amplification RayGeneration AnyHit "
          "ClosestHit Miss Intersection Callable").split()
SHA = re.compile("[0-9a-f]{64}")


# Reviewed local source records. A recook can change artifact bytes, settings,
# recipe, host and shaders. A new source or notice needs its own review.
# Each entry binds source ID, SPDX, usage, notice SHA-256 and a digest of
# source metadata, attribution, modification notice and source identity.
SOURCE_NOTICES = {
    "bistro-v1": ("bistro-source", "CC-BY-4.0", "optional-nightly",
        "6100e40818a2a69c4ad302c1fd83f1856f9c6073cbe839aa6eb5b3fb0fa7c6d5",
        "d1d2dd4f372a50a4e7e78c6c48b785bc94d18cd9ea24aa0822984ceb156192c4"),
    "courtyard-environment-v1": ("kloofendal-48d-partly-cloudy-pure-sky", "CC0-1.0", "development-only",
        "5ee4dad93a40b40ab975b8c6772285a0aba0b2c122722855da63d934c2cdc8d7",
        "52944453738ab6e1b715af847332ef406d90d2f4ceaa1825c373a599324ff7f3"),
    "courtyard-porsche-v1": ("free-1975-porsche-911-930-turbo", "CC-BY-4.0", "optional-nightly",
        "8ae97c491345a3bb4e9d58aa081e715adc40ac8db30b245e29a97d0d2f17fc5d",
        "503ee1a7b3f153d662f169538ad50ff9798eb17a3d525bf2eb06f84c7e7697d1"),
    "grey-white-room-environment-v1": ("grey-white-room-environment-source", "CC-BY-3.0", "optional-nightly",
        "435582f9df0c4b7273723f733839f0dbc8dce44140177653ea3226e024b62512",
        "4de4e8500c6c99db78dac761437ae6d4283e30716de4153aa5fdc4e7df001f01"),
    "grey-white-room-v1": ("grey-white-room-source", "CC-BY-3.0", "optional-nightly",
        "435582f9df0c4b7273723f733839f0dbc8dce44140177653ea3226e024b62512",
        "976d12e5257246120c5de0dd9e4158d2db036d07a932bac73e851a7127fc56e7"),
    "rainfall-gorge-environment-v1": ("rainfall-gorge-sky-source", "CC0-1.0", "optional-nightly",
        "3d1ed8166ac8be6d597084771f613391309b2eec157ed9d7c1a5f99b5361507f",
        "fa02a7fd4fc2cb23d298de2b8236cf37b02e22c976c9d2516aee7620a1082c1d"),
    "rainfall-gorge-v1": ("rainfall-gorge-source", "CC0-1.0", "optional-nightly",
        "bb4182e253f999806fb13805c2510ce5b3dea89d51d67b1bd2ccc52d7c27ace9",
        "533fd9f40ed76a64e91b2862a9e832b042d8a2eaadfd1a548e87846be86682fe"),
    "roadside-station-v1": ("roadside-station-source", "CC0-1.0", "optional-nightly",
        "1968a5fc34dc59146a1723df2973ccb64e8cc7e06d39407bdad9eafd14b04b3a",
        "190ec1c1a67c7137026a8ea87854a20d5e6a12ba6104c94328f8b5850a28057f"),
    "service-bay-bench-v1": ("service-bay-bench-source", "CC0-1.0", "optional-nightly",
        "76d632d8213a0fed2ec85896343e4e25e9e40741e8de07d3d9c1131272990066",
        "b9216539989d0c108f088c27ca264c922d6d0742b3fff1ec62bd38a1865f207e"),
    "workshop-industrial-wall-lamp-cooked-v1": ("workshop-industrial-wall-lamp", "CC0-1.0", "optional-nightly",
        "7a467cdbac5c92a29529a39baa4669582ad24ebb4564af859b0be53cb95c3b4a",
        "afadf4df1169e0bf0f2393fb4b472b2f4f87ee93243515f9d8cb36d1e19cde60"),
    "workshop-metal-tool-chest-cooked-v1": ("workshop-metal-tool-chest", "CC0-1.0", "optional-nightly",
        "7a467cdbac5c92a29529a39baa4669582ad24ebb4564af859b0be53cb95c3b4a",
        "d9c24e347387e820feaba28f2f58ea7751832fb1398b5af6bad5c1b1b5f8a169"),
    "workshop-metal-toolbox-cooked-v1": ("workshop-metal-toolbox", "CC0-1.0", "optional-nightly",
        "7a467cdbac5c92a29529a39baa4669582ad24ebb4564af859b0be53cb95c3b4a",
        "8b434d98c7c12ed3885d7f77cc7ab5c32c4673ee3b1fdff754239a995b1a6d23"),
    "workshop-old-tyre-cooked-v1": ("workshop-old-tyre", "CC0-1.0", "optional-nightly",
        "7a467cdbac5c92a29529a39baa4669582ad24ebb4564af859b0be53cb95c3b4a",
        "5a2062314c7cdc1abc302ea1165a51c98773d04d35f8e8d175fe721a3a9ce8d8"),
    "workshop-shelf-01-cooked-v1": ("workshop-shelf-01", "CC0-1.0", "optional-nightly",
        "7a467cdbac5c92a29529a39baa4669582ad24ebb4564af859b0be53cb95c3b4a",
        "399417644be3a85c8f8e24a4b2531e6722ca16556ea0f27203a08d5cf15fc046"),
    "workshop-tool-cart-cooked-v1": ("workshop-tool-cart", "CC0-1.0", "optional-nightly",
        "7a467cdbac5c92a29529a39baa4669582ad24ebb4564af859b0be53cb95c3b4a",
        "fc84d42e42fd13b95de73befb3135f61ef80e45ee365af4b94765e783cb1cb79"),
}
SCENE_ASSETS = {
    "authored-living-room": [
        "grey-white-room-v1",
        "grey-white-room-environment-v1",
    ],
    "bistro-showcase": [
        "bistro-v1",
        "courtyard-environment-v1",
    ],
    "rainfall-gorge": [
        "rainfall-gorge-v1",
        "rainfall-gorge-environment-v1",
    ],
    "roadside-station": [
        "courtyard-porsche-v1",
        "courtyard-environment-v1",
        "roadside-station-v1",
        "workshop-tool-cart-cooked-v1",
        "workshop-metal-tool-chest-cooked-v1",
        "workshop-old-tyre-cooked-v1",
        "workshop-industrial-wall-lamp-cooked-v1",
        "workshop-shelf-01-cooked-v1",
        "workshop-metal-toolbox-cooked-v1",
        "service-bay-bench-v1",
    ],
}

def require(ok, message):
    if not ok:
        raise ValueError(message)


def sha(data):
    return hashlib.sha256(data).hexdigest()


def encoded(obj):
    return (json.dumps(obj, sort_keys=True, ensure_ascii=False, indent=2, allow_nan=False) + "\n").encode()


def unique(pairs):
    result = {}
    for key, value in pairs:
        require(key not in result, f"duplicate JSON key {key}")
        result[key] = value
    return result


def document(path):
    def invalid(value):
        raise ValueError("nonfinite JSON " + value)
    obj = json.loads(path.read_bytes().decode("utf-8-sig"), object_pairs_hook=unique, parse_constant=invalid)
    require(type(obj) is dict, f"expected JSON object in {path}")
    return obj


def rel(name):
    require(type(name) is str and 0 < len(name) <= 400 and
            all(re.fullmatch(r"[A-Za-z0-9_.+ -]+", p) and p[-1] not in ". " and p[0] != " "
                and not PureWindowsPath(p).is_reserved() for p in name.split("/")),
            f"unsafe relative path {name!r}")
    return name


def local(path, *, directory=False):
    path = Path(path)
    require(".." not in path.parts and not str(path).startswith(("\\\\", "//")), "need a local path without '..'")
    path = path.absolute()
    for part in (*reversed(path.parents), path):
        info = part.lstat()
        require(not stat.S_ISLNK(info.st_mode) and
                not getattr(info, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT,
                f"link or junction is forbidden: {part}")
    require(stat.S_ISDIR(info.st_mode) if directory else stat.S_ISREG(info.st_mode), f"unexpected path type: {path}")
    return path


def tree(root):
    root = local(root, directory=True)
    found, names = {}, set()

    def walk(folder):
        entries = list(folder.iterdir())
        require(entries, f"empty directory {folder}")
        for child in entries:
            key = rel(child.relative_to(root).as_posix())
            require(key.casefold() not in names, f"case collision {key}")
            names.add(key.casefold())
            directory = stat.S_ISDIR(child.lstat().st_mode)
            local(child, directory=directory)
            if directory:
                walk(child)
            else:
                found[key] = child

    walk(root)
    return found


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def check_file(path, size, expected):
    require(type(size) is int and size > 0 and path.stat().st_size == size and digest(path) == expected,
            f"wrong size or digest: {path}")


def binaries(root, vcpkg=None):
    policy = pe.load_dependency_policy(REPO / "Scripts/shipping-dynamic-dependency-policy.json", "windows")
    files, imports, queue = {}, {}, [HOST]
    while queue:
        name = queue.pop()
        if name in files:
            continue
        path = local(root / name)
        raw = path.read_bytes()
        deps = sorted({d.casefold() for d in pe.parse_pe_dependencies(raw)})
        base = struct.unpack_from("<I", raw, 0x3c)[0]
        require(struct.unpack_from("<H", raw, base+4)[0] == 0x8664 and
                struct.unpack_from("<H", raw, base+24)[0] == 0x20b and
                bool(struct.unpack_from("<H", raw, base+22)[0] & 0x2000) == (name != HOST),
                f"expected x64 PE image for {name}")
        require(deps and all(re.fullmatch(r"[a-z0-9._-]+\.dll", item) for item in deps), f"invalid imports for {name}")
        issues = pe.validate_dependencies(deps, policy, platform="windows", extra_allowed=(*LIBS, *OS_EXTRAS))
        require(not issues, f"{name}: {issues}")
        imports[name] = deps
        queue.extend(LOCAL[d] for d in deps if d in LOCAL)
        files[name] = path
        if name != HOST:
            notice = f"Licenses/{LIBS[name]}.txt"
            if vcpkg is not None:
                require(digest(local(vcpkg / "bin" / name)) == sha(raw), f"unverified DLL origin: {name}")
                files[notice] = local(vcpkg / "share" / LIBS[name] / "copyright")
            else:
                files[notice] = local(root / notice)
            require(files[notice].read_bytes().strip(), f"missing license for {name}")
    require("vulkan-1.dll" in files and "d3d12.dll" in imports[HOST], "expected the dual-backend sample host")
    return files, imports


def read_cook_v2(path):
    """Parse the single-success, package-only V2 shape published by these four scenes."""
    raw = path.read_bytes()
    require(raw.endswith(b"\n") and b"\0" not in raw and b"\r" not in raw, "invalid cook manifest bytes")
    lines = raw[:-1].decode("utf-8").split("\n")
    require(lines[0] == "RVX_COOK_MANIFEST_V2" and lines[-1] == "RVX_COOK_MANIFEST_END",
            "invalid cook manifest envelope")
    fields = {}
    escapes = {"\\": "\\", "n": "\n", "t": "\t", "r": "\r"}
    for line in lines[1:-1]:
        name, sep, value = line.partition("=")
        require(sep and name and name not in fields and re.fullmatch(r"(?:[^\\]|\\[\\nrt])*", value),
                "malformed or duplicate cook manifest field " + name)
        fields[name] = re.sub(r"\\(.)", lambda m: escapes[m[1]], value)

    def take(key):
        require(key in fields, "missing cook manifest field " + key)
        return fields.pop(key)

    def number(key):
        text = take(key)
        require(re.fullmatch(r"0|[1-9][0-9]{0,19}", text) and int(text) < 1 << 64, "bad count " + key)
        return int(text)

    def record(prefix, name=None):
        item = (rel(name if name is not None else take(prefix + ".path")),
                number(prefix + ".byteCount"), take(prefix + ".sha256"))
        require(item[1] > 0 and SHA.fullmatch(item[2]), "bad cook file record " + prefix)
        return item

    def group(kind):
        prefix = "entry.0." + kind
        count = number(prefix + "Count")
        require(count <= len(fields), "invalid manifest count " + kind)
        data = [(take if kind == "warning" else record)(f"{prefix}.{i}") for i in range(count)]
        names = data if kind == "warning" else [row[0] for row in data]
        require(names == sorted(set(names)), "duplicate or unordered " + kind)
        return data

    expected = {"schema": "RVX_COOK_MANIFEST", "version": "2", "toolName": "RVXCook",
                "toolVersion": "2.0.0", "sourceRoot": ".", "outputRoot": ".", "recursive": "0",
                "entryCount": "1", "successCount": "1", "failureCount": "0",
                "entry.0.success": "1", "entry.0.error": ""}
    for name, value in expected.items():
        require(take(name) == value, "wrong cook manifest field " + name)
    source = record("entry.0.source", take("entry.0.source"))
    selected = {key: take("entry.0." + key) for key in
                ("output", "type", "importer", "cookSettings", "cookSettingsHash", "recipeHash")}
    sources = group("sourceDependency")
    group("warning")
    deps, products = group("dependency"), group("artifact")
    require(not fields and products, "unexpected manifest fields or missing artifacts")
    return raw, selected, source, sources, deps, products


def content_identity(domain, digest_, size, count=1):
    require(0 < size < 1 << 64 and 0 < count < 1 << 32, "invalid content identity size")
    return dict(schemaVersion=1, algorithm="sha256", domain=domain, digest=digest_, byteCount=size,
                fileCount=count, scope="self-contained-artifact" if count == 1 else "dependency-closure")


def source_identity(source, dependencies):
    if not dependencies:
        return content_identity("source", source[2], source[1])
    # CookManifest.cpp encodes URI, NUL, big-endian uint64 and 32 raw digest bytes.
    h = hashlib.sha256(b"RVX.ResourceContentIdentity.DependencyClosure.v1\0")
    parent = source[0].rpartition("/")[0]
    prefix = parent + "/" if parent else ""
    total = 0
    for name, size, value in [source, *dependencies]:
        require(name.startswith(prefix), "source dependency outside source directory")
        uri = "" if name == source[0] else name[len(prefix):]
        h.update(uri.encode() + b"\0" + struct.pack(">Q", size) + bytes.fromhex(value))
        total += size
    return content_identity("source", h.hexdigest(), total, len(dependencies) + 1)


def validate_cook(entry, path, prefix):
    """Bind the runtime selector, source identity, settings and complete artifact list."""
    raw, data, source, sources, deps, products = read_cook_v2(path)
    cook, generation = entry["cook"], entry["generation"]
    tool = {"name": "RVXCook", "version": "2.0.0"}
    kind, output = data["type"], rel(data["output"])
    require(cook["tool"] == tool and generation["toolVersion"] == tool["version"] and
            type(generation["recipe"]) is str and generation["recipe"].strip(), "wrong cook tool or recipe")
    require(cook["selector"] == dict(sourcePath=source[0], outputPath=output, type=kind) and
            kind == entry["kind"].title() and data["importer"] == kind + "Importer",
            "cook selector or importer mismatch")
    settings = data["cookSettings"]
    require(settings.startswith(f"settingsSchema=RVX_COOK_SETTINGS_V1\nassetType={kind}\n") and
            sha(settings.encode()) == data["cookSettingsHash"] == cook["cookSettingsHash"],
            "cook settings mismatch")
    require(all(name != source[0] for name, _, _ in sources), "duplicate root source")
    expected = sorted((r["path"][len(prefix)+1:], r["byteCount"], r["sha256"]) for r in entry["files"]
                      if r["purpose"] in ("runtime-root", "cooked-artifact"))
    require(products == expected and deps == [r for r in products if r[0] != output],
            "cook artifact or dependency mismatch")

    def file_lines(label, item):
        name, size, value = item
        return f"{label}.path={name}\n{label}.byteCount={size}\n{label}.sha256={value}\n"

    # Match ResourceRuntime/CookManifest.cpp BuildRecipeHash and ComputeCookedContentIdentity.
    tools = "toolName=RVXCook\ntoolVersion=2.0.0\n"
    recipe = ("recipeSchema=RVX_COOK_RECIPE_V1\n" + tools +
              f"importer={data['importer']}\nassetType={kind}\noutput.path={output}\n" +
              file_lines("source", source) + f"sourceDependencyCount={len(sources)}\n" +
              "".join(file_lines("sourceDependency", r) for r in sources) +
              f"cookSettingsHash={data['cookSettingsHash']}\ndependencyCount={len(deps)}\n" +
              "".join(file_lines("dependency", r) for r in deps))
    require(sha(recipe.encode()) == data["recipeHash"] == cook["recipeHash"] == generation["recipeHash"],
            "cook recipe mismatch")
    closure = ("RVX_COOKED_CONTENT_CLOSURE_V1\n" + tools + "entryCount=1\n" +
               f"entry.0.source={source[0]}\n" +
               "".join(f"entry.0.{key}={data[key]}\n" for key in
                       ("output", "type", "importer", "cookSettingsHash", "recipeHash")) +
               f"entry.0.artifactCount={len(products)}\n" +
               "".join(file_lines("entry.0.artifact", r) for r in products))
    primary, = [row for row in products if row[0] == output]
    require(encoded(entry["contentIdentity"]) == encoded(content_identity("cooked-artifact", primary[2], primary[1])) and
            encoded(cook["manifestContentIdentity"]) == encoded(content_identity("cook-manifest", sha(raw), len(raw))) and
            encoded(cook["sourceContentIdentity"]) == encoded(source_identity(source, sources)) and
            encoded(cook["cookedContentIdentity"]) == encoded(content_identity(
                "cooked-artifact", sha(closure.encode()), sum(r[1] for r in products), len(products))),
            "cook identity mismatch")


def check_notice(entry, notice):
    # Bind local authorization to the source, not the changeable cooked products.
    raw = json.dumps([entry["source"], entry["attribution"], entry["modificationNotice"],
                      entry["cook"]["sourceContentIdentity"]], ensure_ascii=False, sort_keys=True,
                     separators=(",", ":")).encode()
    record = SOURCE_NOTICES.get(entry["id"])
    require(record and entry["derivedFrom"] == [record[0]] and
            entry["license"]["spdxId"] == record[1] and entry["usagePolicy"] == record[2] and
            entry["qualificationEligible"] is False and digest(notice) == record[3] and sha(raw) == record[4],
            "wrong source attribution, notice or usage policy " + entry["id"])


def asset(entry, files):
    aid = rel(entry["id"])
    prefix = "cooked/" + aid
    cook, license_ = entry["cook"], entry["license"]
    root, manifest, notice = entry["path"], cook["manifestPath"], license_["file"]
    require("/" not in aid and entry["kind"] in {"model", "environment"} and
            cook["selector"]["type"] == {"model": "Model", "environment": "Environment"}[entry["kind"]] and
            cook["packageOnly"] is True and cook["cookedRoot"] == prefix and
            root == prefix + "/" + rel(cook["selector"]["outputPath"]) and root.endswith(".rva") and
            manifest == prefix + "/CookManifest.rvxmanifest" and notice == prefix + "/LICENSE.source.txt" and
            entry["redistributable"] is True and license_["coverage"] == "complete-declared-package" and
            license_["spdxId"] in {"CC-BY-3.0", "CC-BY-4.0", "CC0-1.0"} and
            all(type(s) is str and s.strip() for s in
                (entry["source"]["author"], entry["source"]["uri"], entry["attribution"])),
            f"unqualified asset or license {aid}")
    rows = entry["files"]
    names, total, aggregate = [], 0, hashlib.sha256()
    required = {root: "runtime-root", manifest: "cook-manifest", notice: "license"}
    for row in rows:
        name = rel(row["path"])
        require(name.startswith(prefix + "/") and name in files and
                row["purpose"] == required.get(name, "cooked-artifact") and
                (name in required or name.endswith((".rva", ".rvmat"))), f"unexpected or missing file {name}")
        size, value = row["byteCount"], row["sha256"]
        check_file(files[name], size, value)
        aggregate.update(f"{value} {size} {name}\n".encode())
        names.append(name)
        total += size
        if name in (root, manifest):
            identity = entry["contentIdentity"] if name == root else cook["manifestContentIdentity"]
            require(identity["digest"] == value and identity["byteCount"] == size, f"identity mismatch {name}")
    require(names == sorted(set(names)) and set(required) <= set(names) and
            entry["assetContentId"] == dict(schemaVersion=1, algorithm="sha256", fileCount=len(rows),
                                            byteCount=total, digest=aggregate.hexdigest()), f"mixed asset {aid}")
    require(files[notice].read_bytes().strip(), "empty attribution file " + aid)
    validate_cook(entry, files[manifest], prefix)
    check_notice(entry, files[notice])
    return names


def assets(root, scene):
    folder, marker, main = SCENES[scene]
    files = tree(root)
    paths = {"catalog.json", "renderverse-samples.json", marker}
    require(paths <= files.keys(), "missing scene root file")
    catalog, registration = document(files["catalog.json"]), document(files["renderverse-samples.json"])
    require(catalog["schemaId"] == "RVX.SampleAssetCatalog" and catalog["schemaVersion"] == 4 and
            registration["schema"] == "RVX.SampleManifest" and registration["schemaVersion"] == 1,
            "unsupported scene catalog or sample manifest")
    ids = [row["id"] for row in registration["samples"]]
    require(len(ids) == len(set(ids)) and {scene, "render-quality-lab", "model-viewer", "pbr-materials",
            "transparent-materials"} <= set(ids), "missing or duplicate registered sample")
    expected = registration["samples"][ids.index(scene)]["cookedAssetIds"]
    require(expected == SCENE_ASSETS[scene], "unregistered asset set or order for " + scene)
    entries = {entry["id"]: entry for entry in catalog["assets"]}
    require(main in entries and len(entries) == len(catalog["assets"]) == len(expected)
            and set(entries) == set(expected) and entries[main]["kind"] == "model" and
            sum(v["kind"] == "environment" for v in entries.values()) == 1, "mixed scene catalog")
    for entry in entries.values():
        paths.update(asset(entry, files))
    stamp = files[marker]
    proof = {} if scene == "authored-living-room" else document(stamp)
    pinned = proof["catalogSha256"] if proof else stamp.read_text(encoding="ascii").strip()
    require(pinned == digest(files["catalog.json"]), "stale publication marker")
    if scene != "authored-living-room":
        field = "sampleManifest" if scene == "bistro-showcase" else "manifest"
        require(proof["inputs"][field] == digest(files["renderverse-samples.json"]), "stale sample manifest")
    if scene == "rainfall-gorge":
        require(set(proof["nature"]) == NATURE, "incomplete Nature sidecars")
        for name in NATURE:
            require(name in files and digest(files[name]) == proof["nature"][name], f"Nature mismatch {name}")
        paths.update(NATURE)
    require(set(files) == paths, f"unexpected files in {folder}: {set(files)-paths}")
    return {f"Assets/{folder}/{name}": path for name, path in files.items()}, entries[main]


def fnv(data):
    value = 0xcbf29ce484222325
    for byte in data:
        value = ((value ^ byte) * 0x100000001b3) & 0xffffffffffffffff
    return value


def shader_keys(catalog, api):
    """Match ShaderContracts/ShaderArtifact.cpp permutation lookup, independent of the build receipt."""
    def text(value):
        raw = value.encode()
        return struct.pack("<I", len(raw)) + raw

    require(catalog["schema"] == "RVX_SHADER_PROGRAM_CATALOG" and catalog["version"] == 2, "bad shader catalog")
    result = {}
    for program in catalog["programs"]:
        if api not in program["backends"]:
            continue
        stage = 1 << STAGES.index(program["stage"])
        definitions = program.get("defines", [])
        require(type(definitions) is list, "shader defines must be an array")
        resolved = {}
        for d in definitions:
            require(type(d) is dict and set(d) == {"name", "value"} and
                    type(d["name"]) is str and d["name"] and type(d["value"]) is str,
                    "invalid shader macro")
            macro, value = d["name"], d["value"]
            require(macro not in resolved, "duplicate shader macro " + macro)
            if value == "$backend.clipY":
                value = "1" if api == "Vulkan" else "0"
            else:
                require(not value.startswith("$"), "unknown symbolic shader macro " + value)
            resolved[macro] = value
        macros = sorted(resolved.items())
        key = text(program["asset"]) + text(program["entry"]) + struct.pack("<III", APIS[api], stage, len(macros))
        key += b"".join(text(name) + text(value) for name, value in macros)
        name = f"{api}/{fnv(key):016x}.rvxshader"
        require(name not in result, "duplicate shader request " + name)
        result[name] = stage
    require({1, 16, 32} <= set(result.values()), f"missing required {api} shader stages")
    return result


def shaders(root, catalog=None):
    output, abi = {}, set()
    for api, number in APIS.items():
        proof = local(root / (api + ".sha256"))
        lines = proof.read_text(encoding="ascii").splitlines()
        marker = f".rvx-gfx25-candidate-{api.lower()}-shaders"
        require(len(lines) >= 6 and re.fullmatch(r"RVX\.ShowcaseShaderFixture\.v2 " + api + r" [0-9a-f]{20}", lines[0])
                and SHA.fullmatch(lines[1]), f"wrong shader fixture {api}")
        files = tree(root / api)
        require(marker in files and files[marker].stat().st_size == 0 and
                lines[2:] == [f"{digest(files[n])}  {n}" for n in sorted(files)], f"stale shader list {api}")
        requests = {}
        for name, path in files.items():
            output[f"Shaders/{api}/{name}"] = path
            if name == marker:
                continue
            require(re.fullmatch(api + r"/[0-9a-f]{16}\.rvxshader", name), f"bad shader name {name}")
            data = path.read_bytes()
            magic, version, endian, size, backend, stage, flags, length, compiler, key, content, payload = (
                struct.unpack_from("<8s6I5Q", data))
            require((magic, version, endian, size, backend, flags, length) ==
                    (b"RVXSHD2\0", 2, 0x01020304, 200, number, 0, len(data)) and compiler and content and
                    key == int(path.stem, 16) and stage in {1 << i for i in range(len(STAGES))} and
                    not any(data[136:200]) and payload == fnv(data[:64]+bytes(8)+data[72:]),
                    f"wrong shader header or payload {name}")
            end = size
            for pos in (72, 88, 104, 120):
                start, count = struct.unpack_from("<QQ", data, pos)
                require(start == end and count > 0, "invalid shader directory " + name)
                end += count
            require(end == length, "bad shader size " + name)
            abi.add(compiler)
            requests[name] = stage
        require({1, 16, 32} <= set(requests.values()), "incomplete shader stages " + api)
        if catalog is not None:
            require(requests == shader_keys(catalog, api), "shader request set differs from release catalog " + api)
        output[f"Shaders/{api}.sha256"] = proof
    require(len(abi) == 1, "mixed shader compiler ABIs")
    return output


LEAF = struct.Struct("<5I6f")
FACE = struct.Struct("<4I")
POINT = struct.Struct("<3f")


def read_descriptor(path, scene):
    """Mirror SampleVirtualGeometry::ReadSelection, including unsigned JSON tokens."""
    def unsigned(token):
        require(not token.startswith("-"), "expected unsigned integer")
        return int(token)

    require(0 < path.stat().st_size <= 4096, "descriptor must occupy 1..4096 bytes")
    with path.open("rb") as stream:
        raw = stream.read(4097)
    require(0 < len(raw) <= 4096, "truncated or oversized descriptor")
    desc = json.loads(raw.decode("utf-8-sig"), object_pairs_hook=unique, parse_int=unsigned)
    digests = {"modelDigest", "meshDigest", "directoryDigest", "pagesSha256"}
    numbers = {"meshIndex", "maxResidentPages", "maxInFlight"}
    require(type(desc) is dict and set(desc) == digests | numbers | {"scene"} and desc["scene"] == scene
            and all(type(desc[k]) is str and SHA.fullmatch(desc[k]) and desc[k] != "0"*64 for k in digests)
            and all(type(desc[k]) is int for k in numbers)
            and 0 <= desc["meshIndex"] < 0xffffffff and 1 <= desc["maxResidentPages"] <= 4096
            and 1 <= desc["maxInFlight"] <= min(desc["maxResidentPages"], 16), "invalid geometry descriptor")
    return desc


def source_meshes(stream, count):
    """Read V1 source records in mesh order. Retain one index and position stream at a time."""
    def line():
        raw = stream.readline(8192)
        require(raw.endswith(b"\n"), "truncated mesh metadata")
        return raw[:-1].decode("utf-8")

    def fields(end, prefix=""):
        rows = {}
        for row in iter(line, end):
            key, eq, value = row.partition("=")
            require(eq and key.startswith(prefix) and key[len(prefix):] not in rows, "invalid mesh record")
            rows[key[len(prefix):]] = value
        return rows

    def blob(size, save=True):
        require(0 < size <= 512*1024**2, "invalid mesh byte size")
        if save:
            raw = stream.read(size)
            require(len(raw) == size, "truncated mesh data")
        else:
            stream.seek(size, 1)
            raw = None
        require(stream.read(1) == b"\n", "bad mesh data terminator")
        return raw

    require(line() == "RVX_MESH_PREBAKE_V1", "unsupported source mesh")
    header = fields("RVX_MESH_0_BEGIN")
    require(int(header["meshCount"]) == count and header["writtenLODCount"] == "1", "source count or LOD mismatch")
    for i in range(count):
        tag = f"RVX_MESH_{i}"
        if i:
            require(line() == tag+"_BEGIN", "missing source mesh")
        meta = fields(tag+"_INDEX_DATA_BEGIN", f"mesh.{i}.")
        vertices, n, section_count = (int(meta[k]) for k in ("vertexCount", "indexCount", "subMeshCount"))
        triple = struct.Struct({"UInt16": "<3H", "UInt32": "<3I"}[meta["indexType"]])
        require(meta["writtenLODCount"] == "1" and meta["primitive"] == "Triangles" and
                vertices > 0 and n > 0 and n % 3 == 0 and 1 <= section_count <= n//3 and
                int(meta["indexDataSize"]) == n//3*triple.size, "invalid source geometry")
        sections, cursor = [], 0
        for j in range(section_count):
            offset, size, base, material = (int(meta[f"subMesh.{j}."+key]) for key in
                                           ("indexOffset", "indexCount", "baseVertex", "materialId"))
            require(offset == cursor and not base and 0 < size <= n-offset and size % 3 == 0,
                    "noncontiguous source submesh")
            sections.append((material, offset//3, size//3))
            cursor += size
        require(cursor == n, "incomplete source sections")
        indices = blob(int(meta["indexDataSize"]))
        require(line() == tag+"_INDEX_DATA_END", "missing source index trailer")
        positions = None
        for j in range(int(meta["attributeCount"])):
            key, marker = f"attribute.{j}.", f"{tag}_ATTRIBUTE_{j}_DATA"
            name, size = meta[key+"name"], int(meta[key+"byteSize"])
            require(line() == marker+"_BEGIN name="+name, "unexpected source attribute")
            if name == "position":
                require(positions is None and size == vertices*POINT.size and meta[key+"type"] == "Float"
                        and meta[key+"components"] == "3" and meta[key+"normalized"] == "0", "invalid position stream")
                positions = blob(size)
            else:
                blob(size, False)
            require(line() == marker+"_END", "missing source attribute trailer")
        require(positions is not None and line() == tag+"_END", "no positions or bad mesh trailer")
        yield vertices, sections, indices, triple, positions
    require(line() == "RVX_MESH_PREBAKE_END" and not stream.read(1), "unexpected source tail")


def check_directory(stream, directory, source, desc, count, leaves, faces, meshes, leaf_limit):
    """Global cursors advance by cooked order. Source ordinals restart on each mesh."""
    sources = source_meshes(source, meshes)
    previous = None
    next_leaf = next_face = remaining = 0
    for i in range(count):
        m, sub, mat, first, n, vertices, origin, total, offset, length, triangles, expected = (
            PAGE.unpack_from(directory, i*PAGE.size))
        require(m < meshes and vertices and total and origin+total <= faces, f"invalid mesh section {i}")
        # FollowsSection also guards against skipping an unfinished section.
        if not previous or m != previous[0]:
            require(not remaining and not sub and not origin and m == (previous[0]+1 if previous else 0),
                    f"bad mesh sequence at page {i}")
            if previous:
                require(previous[1]+1 == len(sections), "source section omitted")
            vertex_count, sections, indices, triple, positions = next(sources)
        elif remaining:
            require(previous == (m, sub, mat, vertices, origin, total), f"section changed within page group {i}")
        else:
            require(sub == previous[1]+1 and origin == previous[4]+previous[5], f"bad section sequence at page {i}")
        require(vertex_count == vertices and sub < len(sections) and sections[sub] == (mat, origin, total),
                f"wrong source section {i}")
        if m == desc["meshIndex"]:
            require(len(sections) == 1 and mat != 0xffffffff, "selected mesh must be a single material section")
        previous = (m, sub, mat, vertices, origin, total)
        if not remaining:
            remaining = total
            seen = bytearray(total)
        require(first == next_leaf and n and first+n <= leaves and 0 < triangles <= remaining and
                next_face+triangles <= faces and stream.tell() == offset and
                0 < length == triangles*FACE.size <= 65536, f"invalid page interval {i}")
        payload = stream.read(length)
        require(len(payload) == length and hashlib.sha256(payload).digest() == expected, f"corrupt page {i}")
        end = next_face + triangles
        cursor = 0
        for leaf in range(first, first+n):
            cm, cs, material, ordinal, size, x0, y0, z0, x1, y1, z1 = LEAF.unpack_from(
                directory, count*PAGE.size + leaf*LEAF.size)
            require((cm, cs, material, ordinal) == (m, sub, mat, next_face) and
                    0 < size <= leaf_limit and next_face+size <= end and
                    all(map(math.isfinite, (x0, y0, z0, x1, y1, z1))) and x0 <= x1 and y0 <= y1 and z0 <= z1,
                    f"invalid leaf or bounds {leaf}")
            for _ in range(size):
                source_face, a, b, c = FACE.unpack_from(payload, cursor)
                cursor += FACE.size
                require(origin <= source_face < origin+total and not seen[source_face-origin],
                        f"duplicate or out-of-section source ordinal at leaf {leaf}")
                seen[source_face-origin] = 1
                require(max(a, b, c) < vertices and triple.unpack_from(indices, source_face*triple.size) == (a, b, c),
                        f"invalid vertex or changed corner order at leaf {leaf}")
                for vertex in (a, b, c):
                    x, y, z = POINT.unpack_from(positions, vertex*POINT.size)
                    require(x0 <= x <= x1 and y0 <= y <= y1 and z0 <= z <= z1, f"vertex outside leaf {leaf}")
            next_face += size
        require(next_face == end and cursor == length, f"leaves do not cover page {i}")
        next_leaf += n
        remaining -= triangles
    require(not remaining and next_leaf == leaves and next_face == faces and previous[0]+1 == meshes and
            previous[1]+1 == len(sections) and next(sources, None) is None and not stream.read(1),
            "incomplete V2 directory or source coverage")


def geometry(scene, entry, descriptor, pages, files):
    require(scene in ("rainfall-gorge", "bistro-showcase"), "geometry needs a gorge or Bistro package")
    descriptor, pages = local(descriptor), local(pages)
    desc = read_descriptor(descriptor, scene)
    meshes, = [f for f in entry["files"] if f["path"].endswith(".rvdeps/meshes.rva")]
    source = files[f"Assets/{SCENES[scene][0]}/{meshes['path']}"]
    require(desc["modelDigest"] == entry["contentIdentity"]["digest"] and
            desc["meshDigest"] == meshes["sha256"] == digest(source) and source.stat().st_size <= 512*1024**2 and
            HEADER.size <= pages.stat().st_size <= 1024**3 and desc["pagesSha256"] == digest(pages),
            "geometry identities or sizes differ from the selected cooked model")
    with pages.open("rb") as stream, source.open("rb") as original:
        head = stream.read(HEADER.size)
        magic, ver, header, limit, leaf_size, count, leaves, faces, mesh_count, start, size, mesh, pin, tail = (
            HEADER.unpack(head))
        require((magic, ver, header, limit) == (b"RVXVGPG2", 2, 128, 65536) and leaf_size in (64, 128) and
                desc["meshIndex"] < mesh_count <= count <= leaves <= faces <= leaves*leaf_size and
                faces*FACE.size <= count*limit and start == header + PAGE.size*count + LEAF.size*leaves <= 64*1024**2 and
                start + faces*FACE.size == size == pages.stat().st_size and mesh.hex() == desc["meshDigest"] and
                pin.hex() == desc["directoryDigest"] and not any(tail), "wrong V2 header or source")
        directory = stream.read(start-header)
        require(len(directory) == start-header and sha(head[:88] + bytes(32) + head[120:] + directory) == pin.hex(),
                "wrong V2 directory digest")
        check_directory(stream, directory, original, desc, count, leaves, faces, mesh_count, leaf_size)
    return {"Geometry/descriptor.json": descriptor, "Geometry/geometry.rvpages": pages}


def require_vg_option(host):
    # Static prefilter only. A string cannot prove that an option works or was executed.
    require(b"--virtual-geometry\x00" in host.read_bytes(), "host has no static --virtual-geometry option marker")


def budget_policy(document):
    """Return the effective per-resolution page budget for a package manifest."""
    vg = document.get("virtualGeometry")
    require(type(vg) is bool, "invalid geometry selection")
    if "renderBudgetMiB" not in document:
        return dict(qhd=QHD_RENDER_BUDGET_MIB, uhd=QHD_RENDER_BUDGET_MIB) if vg else None
    declared = document["renderBudgetMiB"]
    expected = dict(qhd=QHD_RENDER_BUDGET_MIB, uhd=UHD_RENDER_BUDGET_MIB)
    require(vg and type(declared) is dict and declared == expected and
            all(type(value) is int for value in declared.values()), "invalid package render budget")
    return expected


def launch(scene, profile, backend, vg, *, uhd_budget=QHD_RENDER_BUDGET_MIB):
    require(scene in SCENES and profile in PROFILES and backend in APIS, "unknown scene/profile/backend")
    require(type(uhd_budget) is int and
            (uhd_budget == QHD_RENDER_BUDGET_MIB or (vg and uhd_budget == UHD_RENDER_BUDGET_MIB)),
            "invalid launcher render budget")
    # All interpolated values are from the closed enums above. Paths are resolved
    # from the moved launcher, not the current directory or the original tree.
    extension = ""
    if vg:
        budget_argument = f"'{QHD_RENDER_BUDGET_MIB}'"
        if uhd_budget != QHD_RENDER_BUDGET_MIB:
            budget_argument = f"$(if ($UHD) {{ '{uhd_budget}' }} else {{ '{QHD_RENDER_BUDGET_MIB}' }})"
        extension = f"""\n$argsList += @('--virtual-geometry', (Join-Path $PSScriptRoot 'Geometry/descriptor.json'),
               '--render-budget-mib', {budget_argument})"""
    return f"""param(
    [ValidateSet('DX12','Vulkan')][string]$Backend = '{backend}',
    [ValidateSet('realtime','cinematic')][string]$Profile = '{profile}',
    [switch]$UHD,
    [switch]$SelfCheck
)
$ErrorActionPreference = 'Stop'
$api = if ($Backend -eq 'DX12') {{ 'DX12' }} else {{ 'Vulkan' }}
$tier = if ($Profile -eq 'realtime') {{ 'realtime' }} else {{ 'cinematic' }}
$gi = if ($tier -eq 'realtime') {{ 'diffuse' }} else {{ 'lit' }}
$samples = if ($tier -eq 'realtime') {{ '1' }} else {{ '2' }}
if ($UHD -and $tier -ne 'cinematic') {{ throw 'UHD requires -Profile cinematic' }}
$width = if ($UHD) {{ '3840' }} else {{ '2560' }}
$height = if ($UHD) {{ '2160' }} else {{ '1440' }}
$argsList = @('--sample', '{scene}', '--backend', $api.ToLowerInvariant(),
              '--cooked-shader-root', (Join-Path $PSScriptRoot "Shaders/$api"),
              '--showcase-profile', $tier, '--pipeline', 'deferred', '--quality', 'high',
              '--render-path', 'direct', '--view', 'hero', '--width', $width, '--height', $height,
              '--scene-gi', $gi, '--scene-gi-samples', $samples, '--no-validation'){extension}
# Keep logs and Vulkan cache outside the immutable package, even on double launch.
$run = Join-Path ([IO.Path]::GetTempPath()) ('RVX-{scene}-' + [guid]::NewGuid().ToString('N'))
[IO.Directory]::CreateDirectory($run) | Out-Null
Write-Host "Runtime log directory $run"
if ($SelfCheck) {{
    $argsList += @('--smoke', '--frames', '8', '--capture-tick', '8', '--fixed-delta', '0.0166666666666667',
                   '--wait-ready', '--ready-timeout-ms', '1200000', '--ready-max-frames', '2400',
                   '--report', (Join-Path $run 'report.json'), '--screenshot', (Join-Path $run 'frame.ppm'),
                   '--borderless-window', '--diagnostics')
}} elseif ($UHD) {{
    $argsList += '--borderless-window'
}}
$start = [Diagnostics.ProcessStartInfo]::new()
$start.UseShellExecute = $false
$start.FileName = Join-Path $PSScriptRoot '{HOST}'
$start.WorkingDirectory = $run
# Scrub only the child copy. Snapshot the keys before removing entries.
foreach ($name in @($start.Environment.Keys)) {{
    if ($name.StartsWith('RVX_', [StringComparison]::OrdinalIgnoreCase) -or
        $name.StartsWith('VK_', [StringComparison]::OrdinalIgnoreCase)) {{
        [void]$start.Environment.Remove($name)
    }}
}}
$system = [Environment]::SystemDirectory
$start.Environment['PATH'] = $system + ';' + [IO.Directory]::GetParent($system).FullName
foreach ($item in $argsList) {{ $start.ArgumentList.Add($item) }}
$child = [Diagnostics.Process]::Start($start)
if ($null -eq $child) {{ throw 'Sample launch failed' }}
try {{
    if ($SelfCheck) {{
        if (-not $child.WaitForExit(1320000)) {{
            $child.Kill()
            $child.WaitForExit()
            throw 'The packaged self-check timed out'
        }}
    }} else {{
        $child.WaitForExit()
    }}
    $result = $child.ExitCode
    if ($SelfCheck -and $result -eq 0) {{
        $report = Get-Content -LiteralPath (Join-Path $run 'report.json') -Raw | ConvertFrom-Json -Depth 100
        $image = Get-Item -LiteralPath (Join-Path $run 'frame.ppm')
        if (-not $report.pass -or -not $report.readiness.ready -or $report.backend -ne $api -or
            $report.sampleName -ne '{scene}' -or $report.showcaseProfile -ne $tier -or
            $report.width -ne [int]$width -or $report.height -ne [int]$height -or
            -not $report.renderDiagnostics.diffuseGICompleted -or $image.Length -le 3*[int]$width*[int]$height) {{
            throw 'Missing or incorrect packaged presentation'
        }}
        Write-Host 'RVX package self-check passed'
    }}
}} finally {{
    $child.Dispose()
}}
exit $result
""".replace("\n", "\r\n").encode("ascii")


def merge(*groups):
    result = {}
    for group in groups:
        require(not set(group).intersection(result), "duplicate file in planned package")
        result.update(group)
    require(len({rel(k).casefold() for k in result}) == len(result), "non-portable output path collision")
    return result


def inventory(files):
    return [{"path": name, "bytes": path.stat().st_size, "sha256": digest(path)}
            for name, path in sorted(files.items())]


def metadata(scene, version, backend, profile, vg, imports, files, *, budget=None):
    require(type(version) is str and re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9._+-]{0,95}", version), "invalid version")
    require(type(vg) is bool, "invalid geometry selection")
    result = dict(schema="RVX.LocalCookedScene", schemaVersion=1, scene=scene, version=version,
                  backend=backend, profile=profile, virtualGeometry=vg, launcher="Launch.ps1",
                  platform="windows-x64", imports=imports, files=inventory(files),
                  requirements=["PowerShell 7", "x64 Microsoft Visual C++ runtime", "Windows UCRT",
                                "Direct3D 12 and Vulkan drivers with hardware ray tracing"],
                  assetUse={aid: SOURCE_NOTICES[aid][2] for aid in SCENE_ASSETS[scene]},
                  scope="Local cooked sample only. Preserve each source's usage policy and notices. "
                        "Verification does not authorize redistribution or qualify Shipping or runtime behavior.")
    if budget is not None:
        result["renderBudgetMiB"] = budget
    return result


def verify(package, manifest_sha256=None, scene=None):
    package = local(package, directory=True)
    actual = tree(package)
    manifest = actual.pop(MANIFEST)
    initial = digest(manifest)
    if manifest_sha256 is not None:
        require(manifest_sha256.lower() == initial, "wrong external package manifest digest")
    doc = document(manifest)
    selected, vg = doc["scene"], doc["virtualGeometry"]
    budget = budget_policy(doc)
    require(selected in SCENES and (scene is None or scene == selected), "wrong packaged scene")
    folder = SCENES[selected][0]
    runtime, imports = binaries(package)
    content, main = assets(package / "Assets" / folder, selected)
    if vg:
        require_vg_option(runtime[HOST])
    extra = (geometry(selected, main, package/"Geometry/descriptor.json", package/"Geometry/geometry.rvpages", content)
             if vg else {})
    script = actual["Launch.ps1"]
    uhd_budget = budget["uhd"] if budget is not None else QHD_RENDER_BUDGET_MIB
    require(script.read_bytes() == launch(selected, doc["profile"], doc["backend"], vg, uhd_budget=uhd_budget),
            "altered launch command")
    files = merge(runtime, content, shaders(package / "Shaders"), extra, {"Launch.ps1": script})
    require(set(files) == set(actual), f"unexpected or missing files {set(files) ^ set(actual)}")
    declared_budget = budget if "renderBudgetMiB" in doc else None
    expected = metadata(selected, doc["version"], doc["backend"], doc["profile"], vg, imports, files,
                        budget=declared_budget)
    require(sha(encoded(expected)) == initial == digest(manifest), "manifest or package contents changed")
    return dict(scene=selected, version=doc["version"], fileCount=len(files), manifestSha256=initial)


def make(build_dir, scene, version, host_sha256, output, profile="realtime", backend="DX12",
         descriptor=None, pages=None, *, catalog=None):
    require(scene in SCENES and bool(descriptor) == bool(pages), "need both --descriptor and --pages, or neither")
    output = Path(output)
    require(output.name and ".." not in output.parts and not os.path.lexists(output), "use a new package directory")
    parent = local(output.parent, directory=True)
    output = parent / rel(output.name)
    build = local(build_dir, directory=True)
    require(not output.is_relative_to(build), "choose a destination outside the build tree")
    exe = build / "Samples/RenderVerseSamples/Release"
    source = build / "Tests/Fixtures/Gfx25CandidateShaders"
    require(SHA.fullmatch(host_sha256.lower()) and digest(local(exe / HOST)) == host_sha256.lower(),
            "not the approved release host")
    runtime, imports = binaries(exe, build / "vcpkg_installed/x64-windows")
    content, main = assets(exe / "Assets" / SCENES[scene][0], scene)
    if catalog is None:
        catalog = document(REPO / "Source/Runtime/Render/Shaders/Programs.rvxshadercatalog.json")
    programs = shaders(source, catalog)
    if pages:
        require_vg_option(runtime[HOST])
    extra = geometry(scene, main, descriptor, pages, content) if pages else {}
    files = merge(runtime, content, programs, extra)
    # Capture before copying and verify each written byte independently. A
    # concurrent rebuild invalidates the candidate instead of mixing snapshots.
    original = inventory(files)
    with tempfile.TemporaryDirectory(prefix=".rvx-scene-", dir=parent) as temp:
        root = Path(temp) / "candidate"
        root.mkdir()
        for record in original:
            name = record["path"]
            dest = root / name
            dest.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(files[name], dest)
            require(digest(dest) == record["sha256"], "input changed during copy: " + name)
        require(original == inventory(files) and digest(root / HOST) == host_sha256.lower(),
                "source tree changed during packaging")
        budget = dict(qhd=QHD_RENDER_BUDGET_MIB, uhd=UHD_RENDER_BUDGET_MIB) if extra else None
        uhd_budget = budget["uhd"] if budget is not None else QHD_RENDER_BUDGET_MIB
        (root / "Launch.ps1").write_bytes(launch(scene, profile, backend, bool(extra), uhd_budget=uhd_budget))
        doc = metadata(scene, version, backend, profile, bool(extra), imports, tree(root), budget=budget)
        (root / MANIFEST).write_bytes(encoded(doc))
        result = verify(root, sha(encoded(doc)), scene)
        require(not os.path.lexists(output), "package destination already exists")
        root.rename(output)
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    make_cmd = commands.add_parser("make", help="assemble one scene in a new local directory")
    make_cmd.add_argument("--build-dir", type=Path, required=True)
    make_cmd.add_argument("--scene", choices=SCENES, required=True)
    make_cmd.add_argument("--version", required=True)
    make_cmd.add_argument("--host-sha256", required=True, help="independently approved Release PE digest")
    make_cmd.add_argument("--output", type=Path, required=True)
    make_cmd.add_argument("--backend", choices=APIS, default="DX12")
    make_cmd.add_argument("--profile", choices=PROFILES, default="realtime")
    make_cmd.add_argument("--descriptor", type=Path)
    make_cmd.add_argument("--pages", type=Path)
    check = commands.add_parser("verify", help="audit an existing package, without executing it")
    check.add_argument("--package", type=Path, required=True)
    check.add_argument("--manifest-sha256", help="recorded independently by make")
    check.add_argument("--scene", choices=SCENES)
    options = vars(parser.parse_args())
    action = options.pop("command")
    try:
        result = (make if action == "make" else verify)(**options)
    except (OSError, ValueError, KeyError, TypeError, IndexError, AttributeError, RuntimeError, struct.error) as exc:
        parser.error(str(exc))
    print(json.dumps(result, sort_keys=True))


if __name__ == "__main__":
    main()
