"""Hermetic package tests. Synthetic PE and shader records are never executed."""
import hashlib
import json
from pathlib import Path
import struct
import tempfile
import unittest
from unittest.mock import patch

import make_scene_package as tool


def write(path, data):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(data)
    return path


def image(dependencies, dll=False):
    # Minimal non-executable x64 import metadata for the repository PE reader.
    data = bytearray(0x800)
    data[:2] = b"MZ"
    struct.pack_into("<I", data, 0x3C, 0x80)
    data[0x80:0x84] = b"PE\0\0"
    struct.pack_into("<HH", data, 0x84, 0x8664, 1)
    struct.pack_into("<HHH", data, 0x94, 0xF0, 0x2000 if dll else 0, 0x20B)
    struct.pack_into("<I", data, 0x98+108, 16)
    struct.pack_into("<II", data, 0x98+120, 0x1100, 20*(len(dependencies)+1))
    struct.pack_into("<IIII", data, 0x98+0xF0+8, 0x600, 0x1000, 0x600, 0x200)
    for i, dep in enumerate(dependencies):
        struct.pack_into("<I", data, 0x300+20*i+12, 0x1200+i*64)
        start = 0x400+i*64
        data[start:start+len(dep)] = dep.encode()
    return bytes(data)


def fake_shader(backend, stage, key):
    data = bytearray(204)
    struct.pack_into("<8s6I4Q", data, 0, b"RVXSHD2\0", 2, 0x01020304, 200,
                     backend, stage, 0, len(data), 17, key, 1)
    for i in range(4):
        struct.pack_into("<QQ", data, 72+i*16, 200+i, 1)
    struct.pack_into("<Q", data, 64, tool.fnv(data))
    return bytes(data)


# Golden filenames and stages read from the C++ cooked permutation sections.
# Build the fixture inventory without invoking the resolver under test.
GOLDEN_DX = {"DX12/91d967fea3110ccb.rvxshader": 1, "DX12/5a4c0a4aea2547e2.rvxshader": 16,
             "DX12/5b2da7a816839e67.rvxshader": 32}
GOLDEN_VK = {"Vulkan/05070686fbf6d1cd.rvxshader": 1, "Vulkan/46cac94ec9dcd240.rvxshader": 16,
             "Vulkan/a6550e459ae01190.rvxshader": 32}


def native_requests():
    macro = dict(name="RVX_FULLSCREEN_UV_Y_MATCHES_CLIP_Y", value="$backend.clipY")
    programs = [dict(asset="PostProcess/ToneMapping.hlsl", stage=stage, entry=entry,
                     backends=["DX12", "Vulkan"], defines=[macro])
                for stage, entry in (("Vertex", "VSMain"), ("Pixel", "PSMain"))]
    programs.append(dict(asset="Volumetric/FroxelVolumetricLighting.hlsl", stage="Compute",
                         entry="CSInjectFroxels", backends=["DX12", "Vulkan"]))
    catalog = dict(schema="RVX_SHADER_PROGRAM_CATALOG", version=2, programs=programs)
    return catalog


def fixtures(root):
    for api, backend in tool.APIS.items():
        stamp = f".rvx-gfx25-candidate-{api.lower()}-shaders"
        write(root/api/stamp, b"")
        records = GOLDEN_DX if api == "DX12" else GOLDEN_VK
        for name, stage in records.items():
            write(root/api/name, fake_shader(backend, stage, int(Path(name).stem, 16)))
        rows = [f"RVX.ShowcaseShaderFixture.v2 {api} " + "0"*20, "a"*64]
        rows += [tool.digest(path) + "  " + name for name, path in sorted(tool.tree(root/api).items())]
        write(root/(api+".sha256"), ("\n".join(rows)+"\n").encode())


def fixture_identity(domain, data, size=None, count=1):
    return dict(schemaVersion=1, algorithm="sha256", scope=("self-contained-artifact" if count == 1 else
                "dependency-closure"), domain=domain, digest=hashlib.sha256(data).hexdigest(),
                byteCount=len(data) if size is None else size, fileCount=count)


def fixture_manifest(aid, kind, products):
    # Independent single-entry wire writer. Include a source dependency and
    # a distinct cooked dependency for models. No authoring files are mounted.
    model = kind == "model"
    source = "scene.gltf" if model else "sky.hdr"
    raw = b"fixture-source-" + aid.encode()
    source_id = fixture_identity("source", raw)
    sources = [("scene.bin", b"binary source")] if model else []
    if sources:
        stream = bytearray(b"RVX.ResourceContentIdentity.DependencyClosure.v1\0")
        for path, blob in [("", raw), *sources]:
            stream.extend(path.encode() + b"\0" + struct.pack(">Q", len(blob)) + hashlib.sha256(blob).digest())
        source_id = fixture_identity("source", bytes(stream), len(raw) + len(sources[0][1]), 2)
    settings = f"settingsSchema=RVX_COOK_SETTINGS_V1\nassetType={kind.title()}\n"
    settings_hash = hashlib.sha256(settings.encode()).hexdigest()
    types = [f"type={kind.title()}", f"importer={kind.title()}Importer"]
    def records(label, rows, numbered):
        result = []
        for i, (name, payload) in enumerate(rows):
            field = f"{label}.{i}" if numbered else label
            result.extend([field + ".path=" + name, field + ".byteCount=" + str(len(payload)),
                           field + ".sha256=" + hashlib.sha256(payload).hexdigest()])
        return result

    def packed(lines):
        return ("\n".join(lines) + "\n").encode()

    tools = ["toolName=RVXCook", "toolVersion=2.0.0"]
    dependencies = [row for row in products if row[0] != "scene.rva"]
    src_count = f"sourceDependencyCount={len(sources)}"
    dep_count = f"dependencyCount={len(dependencies)}"
    art_count = f"artifactCount={len(products)}"
    recipe = ["recipeSchema=RVX_COOK_RECIPE_V1", *tools, types[1], f"assetType={kind.title()}",
              "output.path=scene.rva", *records("source", [(source, raw)], False), src_count,
              *records("sourceDependency", sources, False), "cookSettingsHash=" + settings_hash,
              dep_count, *records("dependency", dependencies, False)]
    recipe_hash = hashlib.sha256(packed(recipe)).hexdigest()
    core = ["source=" + source, "output=scene.rva", *types]
    hashes = ["cookSettingsHash=" + settings_hash, "recipeHash=" + recipe_hash]
    closure = [*core, *hashes, art_count, *records("artifact", products, False)]
    cooked = packed(["RVX_COOKED_CONTENT_CLOSURE_V1", *tools, "entryCount=1",
                     *("entry.0." + line for line in closure)])
    fields = [*core, "success=1", "source.byteCount=" + str(len(raw)),
              "source.sha256=" + hashlib.sha256(raw).hexdigest(), src_count,
              *records("sourceDependency", sources, True), "cookSettings=" + settings.replace("\n", "\\n"),
              *hashes, "warningCount=0", dep_count, *records("dependency", dependencies, True),
              art_count, *records("artifact", products, True), "error="]
    text = packed(["RVX_COOK_MANIFEST_V2", "schema=RVX_COOK_MANIFEST", "version=2", *tools,
                   "sourceRoot=.", "outputRoot=.", "recursive=0", "entryCount=1", "successCount=1",
                   "failureCount=0", *("entry.0." + field for field in fields), "RVX_COOK_MANIFEST_END"])
    return text, dict(tool=dict(name="RVXCook", version="2.0.0"), cookSettingsHash=settings_hash,
                      recipeHash=recipe_hash, sourceContentIdentity=source_id,
                      cookedContentIdentity=fixture_identity("cooked-artifact", cooked,
                          sum(len(b) for _, b in products), len(products)),
                      manifestContentIdentity=fixture_identity("cook-manifest", text),
                      selector=dict(sourcePath=source, outputPath="scene.rva", type=kind.title()))


def synthetic_entry(root, aid, kind):
    prefix = "cooked/" + aid
    name = prefix + "/scene.rva"
    notice = prefix + "/LICENSE.source.txt"
    manifest = prefix + "/CookManifest.rvxmanifest"
    products = [("scene.rva", aid.encode())]
    if kind == "model":
        products.append(("scene.rvdeps/meshes.rva", mesh_bytes()))
    text, cook = fixture_manifest(aid, kind, products)
    credit = ("test-only license for " + aid).encode()
    values = {name: ("runtime-root", aid.encode()), manifest: ("cook-manifest", text), notice: ("license", credit)}
    for product, raw in products[1:]:
        values[prefix + "/" + product] = ("cooked-artifact", raw)
    rows = []
    for path, (purpose, raw) in sorted(values.items()):
        write(root / path, raw)
        rows.append(dict(path=path, purpose=purpose, byteCount=len(raw), sha256=tool.sha(raw)))
    entry = dict(id=aid, kind=kind, path=name, files=rows, redistributable=True,
                 license=dict(coverage="complete-declared-package", spdxId="CC0-1.0", file=notice),
                 source=dict(author="Fixture", uri="urn:unit", version="1", name=aid), attribution="Unit test",
                 modificationNotice="Fixture only", usagePolicy="development-only", qualificationEligible=False,
                 derivedFrom=[aid + "-source"], generation=dict(recipe="unit", toolVersion="2.0.0",
                                                              recipeHash=cook["recipeHash"]),
                 contentIdentity=fixture_identity("cooked-artifact", aid.encode()),
                 cook=dict(cookedRoot=prefix, packageOnly=True, manifestPath=manifest, **cook))
    refresh_asset(root, entry)
    meta = json.dumps([entry["source"], "Unit test", "Fixture only", cook["sourceContentIdentity"]],
                      sort_keys=True, separators=(",", ":")).encode()
    tool.SOURCE_NOTICES[aid] = (aid + "-source", "CC0-1.0", "development-only",
                                hashlib.sha256(credit).hexdigest(), hashlib.sha256(meta).hexdigest())
    return entry


def refresh_asset(root, entry):
    # Rebind the enclosing hashes so validation must examine the inner fields.
    for row in entry["files"]:
        data = (root / row["path"]).read_bytes()
        row.update(byteCount=len(data), sha256=tool.sha(data))
        if row["purpose"] == "cook-manifest":
            entry["cook"]["manifestContentIdentity"] = fixture_identity("cook-manifest", data)
    rows = entry["files"]
    aggregate = "".join(f"{f['sha256']} {f['byteCount']} {f['path']}\n" for f in rows)
    entry["assetContentId"] = dict(schemaVersion=1, fileCount=len(rows),
                                   byteCount=sum(v["byteCount"] for v in rows),
                                   algorithm="sha256", digest=tool.sha(aggregate.encode()))


def scene_tree(base, scene):
    folder, marker, main = tool.SCENES[scene]
    root = base/"Assets"/folder
    entries = [synthetic_entry(root, main, "model"), synthetic_entry(root, "test-env", "environment")]
    tool.SCENE_ASSETS[scene] = [e["id"] for e in entries]
    catalog = write(root/"catalog.json", tool.encoded(dict(schemaId="RVX.SampleAssetCatalog",
                                                           schemaVersion=4, assets=entries)))
    rows = [dict(id=key) for key in ("render-quality-lab", "model-viewer", "pbr-materials", "transparent-materials")]
    rows.append(dict(id=scene, cookedAssetIds=[e["id"] for e in entries]))
    write(root/"renderverse-samples.json", tool.encoded(dict(schema="RVX.SampleManifest", schemaVersion=1, samples=rows)))
    field = "sampleManifest" if scene == "bistro-showcase" else "manifest"
    proof = dict(catalogSha256=tool.digest(catalog), inputs={field: tool.digest(root/"renderverse-samples.json")})
    if scene == "rainfall-gorge":
        proof["nature"] = {k: tool.digest(write(root/k, k.encode())) for k in tool.NATURE}
    write(root/marker, proof["catalogSha256"].encode() if scene == "authored-living-room" else tool.encoded(proof))
    return root


TRIANGLES = (((0, 1, 2), (1, 3, 2), (0, 2, 3)), ((0, 1, 2), (1, 3, 2)))
# Mesh 0 has two pages in one section. Mesh 1 exercises a section transition.
SECTIONS = (((7, 0, 3),), ((8, 0, 1), (9, 1, 1)))


def mesh_bytes():
    data = bytearray(b"RVX_MESH_PREBAKE_V1\nmeshCount=2\nwrittenLODCount=1\n")
    for i, triangles in enumerate(TRIANGLES):
        tag = f"RVX_MESH_{i}"
        data.extend((tag+"_BEGIN\n").encode())
        indices = b"".join(struct.pack("<3I", *tri) for tri in triangles)
        values = dict(name="test", writtenLODCount=1, primitive="Triangles", indexCount=len(triangles)*3,
                      vertexCount=4, subMeshCount=len(SECTIONS[i]), indexType="UInt32", indexDataSize=len(indices),
                      attributeCount=1)
        for j, (material, first, count) in enumerate(SECTIONS[i]):
            for key, value in dict(indexOffset=first*3, indexCount=count*3, baseVertex=0, materialId=material).items():
                values[f"subMesh.{j}."+key] = value
        for key, value in dict(name="position", type="Float", normalized=0, components=3, byteSize=48).items():
            values["attribute.0."+key] = value
        for key, value in values.items():
            data.extend(f"mesh.{i}.{key}={value}\n".encode())
        data.extend((tag+"_INDEX_DATA_BEGIN\n").encode()+indices+("\n"+tag+"_INDEX_DATA_END\n").encode())
        data.extend((tag+"_ATTRIBUTE_0_DATA_BEGIN name=position\n").encode())
        data.extend(struct.pack("<12f", 0, 0, 0, 1, 0, 0, 0, 1, 0, 1, 1, 0))
        data.extend(("\n"+tag+"_ATTRIBUTE_0_DATA_END\n"+tag+"_END\n").encode())
    return bytes(data)+b"RVX_MESH_PREBAKE_END\n"


def sidecar(root, scene, mutation=None):
    mesh = hashlib.sha256(mesh_bytes()).digest()
    pages, leaves, chunks = [], [], []
    start = tool.HEADER.size + 4*tool.PAGE.size + 5*tool.LEAF.size
    cursor = 0
    for m, s, order in [(0, 0, (2, 0)), (0, 0, (1,)), (1, 0, (0,)), (1, 1, (1,))]:
        mat, origin, total = SECTIONS[m][s]
        pages.append([m, s, mat, len(leaves), len(order), 4, origin, total,
                      start+16*cursor, 16*len(order), len(order)])
        chunks.append([])
        for ordinal in order:
            leaves.append([m, s, mat, cursor, 1, 0., 0., 0., 1., 1., 0.])
            chunks[-1].append([ordinal, *TRIANGLES[m][ordinal]])
            cursor += 1
    if mutation:
        mutation(pages, leaves, chunks)
    # Rebind page, directory and archive hashes even for malformed fixtures.
    payloads = [b"".join(tool.FACE.pack(*face) for face in chunk) for chunk in chunks]
    head = tool.HEADER.pack(b"RVXVGPG2", 2, 128, 65536, 128, 4, 5, 5, 2, start, start+16*5,
                            mesh, bytes(32), bytes(8))
    table = b"".join(tool.PAGE.pack(*page, hashlib.sha256(raw).digest()) for page, raw in zip(pages, payloads))
    table += b"".join(tool.LEAF.pack(*leaf) for leaf in leaves)
    pin = hashlib.sha256(head + table).digest()
    archive = write(root/"geometry.rvpages", head[:88]+pin+head[120:]+table+b"".join(payloads))
    desc = dict(scene=scene, modelDigest=tool.sha(tool.SCENES[scene][2].encode()), meshDigest=mesh.hex(),
                directoryDigest=pin.hex(), meshIndex=0, maxResidentPages=12, maxInFlight=4,
                pagesSha256=tool.digest(archive))
    return write(root/"descriptor.json", tool.encoded(desc)), archive


class PortableScene(unittest.TestCase):
    def setUp(self):
        # Only the synthetic tests install their own source/notice registry.
        # Packaging has no command-line switch to bypass attribution.
        for registry in ("SOURCE_NOTICES", "SCENE_ASSETS"):
            mock = patch.object(tool, registry, {})
            mock.start()
            self.addCleanup(mock.stop)
        temp = tempfile.TemporaryDirectory(dir=Path(__file__).resolve().parent)
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.build = self.root/"release"
        self.exe = self.build/"Samples/RenderVerseSamples/Release"
        self.host = image(["d3d12.dll", "vulkan-1.dll", "glfw3.dll", "XINPUT1_4.dll"])
        write(self.exe/tool.HOST, self.host)
        self.vcpkg = self.build/"vcpkg_installed/x64-windows"
        for name in ("vulkan-1.dll", "glfw3.dll", "fmt.dll"):
            data = image(["fmt.dll" if name == "glfw3.dll" else "KERNEL32.dll"], dll=True)
            write(self.exe/name, data)
            write(self.vcpkg/"bin"/name, data)
            write(self.vcpkg/"share"/tool.LIBS[name]/"copyright", b"mock library")
        write(self.exe/"dxcompiler.dll", b"do not distribute")
        write(self.exe/"ShaderCache"/"ignore.log", b"ignored")
        self.shader = self.build/"Tests/Fixtures/Gfx25CandidateShaders"
        self.catalog = native_requests()
        fixtures(self.shader)
        self.scene = "bistro-showcase"
        self.source = scene_tree(self.exe, self.scene)
        self.dest = self.root/"New Package"

    def make(self, **options):
        return tool.make(self.build, self.scene, "release-1", tool.sha(self.host), self.dest,
                         catalog=self.catalog, **options)

    def test_all_scenes_and_relocation(self):
        for scene in tool.SCENES:
            with self.subTest(scene=scene):
                self.scene = scene
                scene_tree(self.exe, scene)
                result = self.make(profile="cinematic", backend="Vulkan")
                moved = self.dest.rename(self.root/scene)
                self.assertEqual(result, tool.verify(moved, result["manifestSha256"], scene))
                self.assertEqual([p.name for p in (moved/"Assets").iterdir()], [tool.SCENES[scene][0]])
                self.assertTrue((moved/"fmt.dll").exists())
                self.assertFalse((moved/"dxcompiler.dll").exists())
                self.assertFalse((moved/"ShaderCache").exists())
                script = (moved/"Launch.ps1").read_text()
                self.assertNotIn(str(self.root), script)
                self.assertIn("--scene-gi-samples", script)
                self.assertNotIn("--render-budget-mib", script)
                self.assertIn("PSScriptRoot", script)
                self.assertIn("$start.Environment['PATH']", script)
                self.assertNotIn("$env:PATH", script)
                self.assertNotIn("Push-Location", script)
                self.assertIn("@($start.Environment.Keys)", script)
                self.assertIn("StartsWith('RVX_', [StringComparison]::OrdinalIgnoreCase)", script)
                self.assertIn("$start.Environment.Remove($name)", script)
                self.assertIn("StartsWith('VK_', [StringComparison]::OrdinalIgnoreCase)", script)
                self.assertIn("[switch]$SelfCheck", script)
                self.assertIn("UHD requires -Profile cinematic", script)
                self.assertIn("'--capture-tick', '8'", script)
                self.assertEqual(script.count("'--no-validation'"),1)
                self.assertNotIn("'--validation'",script)
                self.assertIn("RVX package self-check passed", script)
                self.assertIn("[guid]::NewGuid()", script)
                self.assertIn("$start.WorkingDirectory = $run", script)
                self.assertIn("$api.ToLowerInvariant()", script)
                self.assertNotIn("$env:", script.lower())
                document = tool.document(moved/tool.MANIFEST)
                self.assertNotIn("renderBudgetMiB", document)
                self.assertIsNone(tool.budget_policy(document))
                self.assertEqual(document["assetUse"], {aid: "development-only" for aid in tool.SCENE_ASSETS[scene]})

    def test_medium_layout_request_sets_are_disjoint_from_legacy_keys(self):
        catalog = native_requests()
        program = catalog["programs"][-1]
        self.assertEqual(program["entry"],"CSInjectFroxels")
        program["defines"] = [dict(name="RVX_FROXEL_VOLUME_LAYOUT",value="2")]
        for api,prior,old,new in (("DX12",GOLDEN_DX,"5b2da7a816839e67","fc8c34d1233d77ec"),
                                  ("Vulkan",GOLDEN_VK,"a6550e459ae01190","a814b9d14f67e139")):
            approved = prior.copy()
            self.assertEqual(approved.pop(api+"/"+old+".rvxshader"),32)
            approved[api+"/"+new+".rvxshader"] = 32
            self.assertEqual(tool.shader_keys(catalog,api),approved)
            self.assertNotIn(api+"/"+old+".rvxshader",approved)

    def test_shader_keys_match_native_permutations(self):
        catalog = native_requests()
        programs = catalog["programs"]
        macro = programs[0]["defines"][0]
        dx, vk = GOLDEN_DX, GOLDEN_VK
        self.assertEqual(tool.shader_keys(catalog, "DX12"), dx)
        self.assertEqual(tool.shader_keys(catalog, "Vulkan"), vk)
        macro["value"] = "0"
        self.assertNotEqual(tool.shader_keys(catalog, "Vulkan"), vk)
        macro["value"] = "1"
        self.assertNotEqual(tool.shader_keys(catalog, "DX12"), dx)
        for bad in ([dict(name="A", value="$unknown")], [dict(name="", value="1")],
                    [dict(name="A", value="1"), dict(name="A", value="2")],
                    [dict(name="A", value=1)], [dict(name="A", value="$")]):
            programs[0]["defines"] = bad
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                tool.shader_keys(catalog, "DX12")

    def test_reject_rebound_cook_manifest(self):
        entry = tool.document(self.source/"catalog.json")["assets"][0]
        path = self.source/entry["cook"]["manifestPath"]
        raw = path.read_bytes()
        for old, new in ((b"source=scene.gltf", b"source=other.gltf"),
                         (b"output=scene.rva", b"output=other.rva"),
                         (b"type=Model", b"type=Environment"),
                         (b"importer=ModelImporter", b"importer=EnvironmentImporter"),
                         (b"toolVersion=2.0.0", b"toolVersion=2.0.1"),
                         (b"entryCount=1", b"entryCount=2"), (b"success=1", b"success=0"),
                         (b"entry.0.source.byteCount=", b"entry.0.source.byteCount=1"),
                         (b"sourceDependency.0.path=scene.bin", b"sourceDependency.0.path=texture.bin"),
                         (b"dependency.0.path=scene.rvdeps/meshes.rva", b"dependency.0.path=ghost.rva"),
                         (b"artifact.0.path=scene.rva", b"artifact.0.path=other.rva"),
                         (b"artifact.1.byteCount=", b"artifact.1.byteCount=1"),
                         (b"artifact.1.sha256=", b"artifact.1.sha256=0"),
                         (b"assetType=Model", b"assetType=Environment"),
                         (b"error=\n", b"error=\nentry.0.error=\n"),
                         (b"error=\n", b"error=\nunlisted=1\n"),
                         (b"error=\n", b"error=\\q\n"), (raw, b"manifest")):
            self.assertIn(old, raw)
            with self.subTest(field=old[:42]):
                write(path, raw.replace(old, new, 1))
                refresh_asset(self.source, entry)
                with self.assertRaises(ValueError):
                    tool.asset(entry, tool.tree(self.source))

    def test_reject_unbound_artifacts_metadata_and_licenses(self):
        def value():
            return tool.document(self.source/"catalog.json")["assets"][0]

        files = tool.tree(self.source)
        for path, bad in (
            (("cook", "sourceContentIdentity", "digest"), "e"*64),
            (("cook", "sourceContentIdentity", "fileCount"), 1),
            (("cook", "cookedContentIdentity", "digest"), "d"*64),
            (("cook", "manifestContentIdentity", "scope"), "dependency-closure"),
            (("contentIdentity", "domain"), "source"),
            (("cook", "selector", "sourcePath"), "other.gltf"),
            (("cook", "tool", "name"), "OtherCook"),
            (("cook", "recipeHash"), "1"*64), (("cook", "cookSettingsHash"), "2"*64),
            (("generation", "recipeHash"), "3"*64),
            (("source", "author"), "Other author"), (("license", "spdxId"), "CC-BY-4.0"),
            (("derivedFrom",), ["other-source"]), (("usagePolicy",), "optional-nightly"),
            (("attribution",), "Other work"), (("modificationNotice",), "Unchanged"),
            (("qualificationEligible",), True)):
            item = value()
            target = item
            for key in path[:-1]:
                target = target[key]
            target[path[-1]] = bad
            with self.subTest(path=path), self.assertRaises(ValueError):
                tool.asset(item, files)
        item = value()
        side = next(r for r in item["files"] if r["purpose"] == "cooked-artifact")
        write(files[side["path"]], b"other cooked bytes")
        refresh_asset(self.source, item)
        with self.assertRaisesRegex(ValueError, "artifact"):
            tool.asset(item, files)
        write(files[side["path"]], mesh_bytes())
        write(files[item["license"]["file"]], b"notice belonging to another asset")
        refresh_asset(self.source, item)
        with self.assertRaisesRegex(ValueError, "attribution"):
            tool.asset(item, files)

    def test_reject_tampering_and_mix(self):
        self.make()
        for name in ("Launch.ps1", "fmt.dll", "Licenses/glfw3.txt", "Shaders/DX12.sha256",
                     "Assets/BistroCooked/catalog.json", "package.json"):
            with self.subTest(name=name):
                item = self.dest/name
                raw = item.read_bytes()
                item.write_bytes(raw+b"!")
                with self.assertRaises((ValueError, RuntimeError)):
                    tool.verify(self.dest)
                item.write_bytes(raw)
        with self.assertRaises(ValueError):
            tool.verify(self.dest, "f"*64)
        with self.assertRaises(ValueError):
            tool.verify(self.dest, scene="rainfall-gorge")
        write(self.dest/"Assets/RainfallGorgeCooked/rogue.txt", b"other")
        with self.assertRaises(ValueError):
            tool.verify(self.dest)

    def test_missing_dependency_and_shader(self):
        self.make()
        (self.dest/"fmt.dll").unlink()
        with self.assertRaises(OSError):
            tool.verify(self.dest)
        write(self.dest/"fmt.dll", (self.exe/"fmt.dll").read_bytes())
        next((self.dest/"Shaders/Vulkan/Vulkan").iterdir()).unlink()
        with self.assertRaises(ValueError):
            tool.verify(self.dest)

    def test_dll_provenance_and_unknown_import(self):
        write(self.vcpkg/"bin/glfw3.dll", b"changed")
        with self.assertRaises(ValueError):
            self.make()
        write(self.vcpkg/"bin/glfw3.dll", (self.exe/"glfw3.dll").read_bytes())
        self.host = image(["vulkan-1.dll", "d3d12.dll", "dxcompiler.dll"])
        write(self.exe/tool.HOST, self.host)
        with self.assertRaises(ValueError):
            self.make()

    def test_reject_stale_input(self):
        with self.assertRaises(ValueError):
            tool.make(self.build, self.scene, "v1", "0"*64, self.dest, catalog=self.catalog)
        write(self.source/"cooked/bistro-v1/scene.rva", b"altered input")
        with self.assertRaises(ValueError):
            self.make()
        self.assertFalse(self.dest.exists())

    def test_incomplete_shader_catalog(self):
        self.catalog["programs"].append(dict(asset="Future.hlsl", stage="Pixel", entry="PS", backends=["DX12"]))
        with self.assertRaises(ValueError):
            self.make()

    def test_missing_notice_and_unlicensed_entry(self):
        (self.vcpkg/"share/glfw3/copyright").unlink()
        with self.assertRaises(OSError):
            self.make()
        write(self.vcpkg/"share/glfw3/copyright", b"fixture")
        catalog = self.source/"catalog.json"
        values = tool.document(catalog)
        values["assets"][0]["redistributable"] = False
        write(catalog, tool.encoded(values))
        with self.assertRaisesRegex(ValueError, "unqualified asset"):
            self.make()

    def test_catalog_escape_and_extra_source(self):
        catalog = self.source/"catalog.json"
        values = tool.document(catalog)
        values["assets"][0]["files"][0]["path"] = "cooked/bistro-v1/../../external.rva"
        write(catalog, tool.encoded(values))
        with self.assertRaisesRegex(ValueError, "unsafe relative path"):
            self.make()
        scene_tree(self.exe, self.scene)
        write(self.source/"debug.gltf", b"source")
        with self.assertRaisesRegex(ValueError, "unexpected files"):
            self.make()

    def test_wrong_backend_even_with_updated_proof(self):
        # Keep the DX12 filename and update the outer receipt. Reject the wrong backend in the header.
        victim = next((self.shader/"DX12/DX12").iterdir())
        before = tool.digest(victim)
        write(victim, fake_shader(4, 16, int(victim.stem, 16)))
        proof = self.shader/"DX12.sha256"
        write(proof, proof.read_bytes().replace(before.encode(), tool.digest(victim).encode()))
        with self.assertRaisesRegex(ValueError, "wrong shader header"):
            self.make()

    def test_unsafe_paths_and_existing_directory(self):
        for name in ("../escape", "/absolute", "C:/a", "foo\\bar", "a:/b", "foo//b", "con.txt", "dot./a"):
            with self.assertRaises(ValueError, msg=name):
                tool.rel(name)
        self.dest.mkdir()
        with self.assertRaises(ValueError):
            self.make()

    def test_missing_nature(self):
        self.scene = "rainfall-gorge"
        source = scene_tree(self.exe, self.scene)
        (source/"Nature/heights.r16").unlink()
        with self.assertRaises(ValueError):
            self.make()

    def vg_inputs(self):
        files, entry = tool.assets(self.source, self.scene)
        desc, pages = sidecar(self.root, self.scene)
        return files, entry, desc, pages

    def test_descriptor_contract(self):
        files, entry, desc, pages = self.vg_inputs()
        good = tool.document(desc)
        for resident, inflight in ((1, 1), (16, 16), (4096, 16), (12, 6)):
            raw = tool.encoded({**good, "maxResidentPages": resident, "maxInFlight": inflight})
            write(desc, raw.ljust(4096))
            tool.geometry(self.scene, entry, desc, pages, files)
        for changed in (dict(maxResidentPages=4097), dict(maxInFlight=17), dict(maxResidentPages=0),
                        dict(maxInFlight=0), dict(maxInFlight=5, maxResidentPages=4), dict(meshIndex=False),
                        dict(meshIndex=0xffffffff), dict(meshIndex=-1), dict(meshIndex=1.0),
                        dict(maxResidentPages="12"), dict(maxInFlight=True), dict(scene="rainfall-gorge"),
                        dict(meshDigest="0"*64), dict(directoryDigest="A"*64), dict(pagesSha256="f"*63),
                        dict(nested={"meshIndex": 0}), dict(path="x")):
            with self.subTest(changed=changed), self.assertRaises(ValueError):
                write(desc, tool.encoded({**good, **changed}))
                tool.read_descriptor(desc, self.scene)
        raw = tool.encoded(good)
        for bad in (b"", raw.ljust(4097), raw[:-4], raw.replace(b'"meshIndex": 0', b'"meshIndex": -0'),
                    b'{"meshIndex":0,'+raw[1:], raw+b'{}', raw+b'\x00'):
            with self.subTest(raw=bad[:25]), self.assertRaises(ValueError):
                tool.read_descriptor(write(desc, bad), self.scene)

    def test_v2_leaf_and_bounds_even_with_correct_hashes(self):
        files, entry, desc, pages = self.vg_inputs()
        for index, bad in ((0, 1), (1, 2), (2, 19), (3, 2), (4, 0), (4, 129), (4, 2),
                           (5, float("nan")), (6, 3.), (7, -float("inf")), (8, .5), (9, float("inf"))):
            with self.subTest(field=index, value=bad), self.assertRaisesRegex(ValueError, "leaf|leaves"):
                sidecar(self.root, self.scene, lambda p, l, c: l[0].__setitem__(index, bad))
                tool.geometry(self.scene, entry, desc, pages, files)
        with self.assertRaisesRegex(ValueError, "leaf"):
            sidecar(self.root, self.scene, lambda p, l, c: l[0].__setitem__(slice(None), [0]*11))
            tool.geometry(self.scene, entry, desc, pages, files)

    def test_v2_pages_and_sections(self):
        files, entry, desc, pages = self.vg_inputs()
        for page, field, bad in ((0, 0, 1), (0, 1, 1), (1, 0, 1), (1, 2, 8), (1, 3, 0),
                                 (1, 4, 0), (1, 5, 6), (1, 6, 1), (1, 7, 1), (2, 0, 0),
                                 (3, 1, 0), (3, 6, 0), (1, 8, 0), (0, 9, 48), (1, 10, 2)):
            with self.subTest(page=page, field=field), self.assertRaisesRegex(ValueError, "section|sequence|interval"):
                sidecar(self.root, self.scene, lambda p, l, c: p[page].__setitem__(field, bad))
                tool.geometry(self.scene, entry, desc, pages, files)
        desc, pages = sidecar(self.root, self.scene)
        with self.assertRaisesRegex(ValueError, "single material"):
            write(desc, tool.encoded({**tool.document(desc), "meshIndex": 1}))
            tool.geometry(self.scene, entry, desc, pages, files)

    def test_v2_source_ordinals_and_exact_corners(self):
        files, entry, desc, pages = self.vg_inputs()
        for page, face, replacement in ((0, 1, [2, 0, 2, 3]), (1, 0, [0, 0, 1, 2]),
                                        (2, 0, [1, 1, 3, 2]), (3, 0, [0, 0, 1, 2]),
                                        (0, 0, [2, 0, 2, 4]), (0, 0, [2, 0, 3, 2])):
            with self.subTest(face=replacement), self.assertRaisesRegex(ValueError, "ordinal|corner"):
                sidecar(self.root, self.scene, lambda p, l, c: c[page].__setitem__(face, replacement))
                tool.geometry(self.scene, entry, desc, pages, files)

    def test_v2_truncation_corrupt_payload_and_trailer(self):
        files, entry, desc, pages = self.vg_inputs()
        raw, metadata = pages.read_bytes(), tool.document(desc)
        for wrong in (raw[:127], raw[:160], raw[:-1], raw+b"x", raw[:-1]+b"x", raw[:260]+b"x"+raw[261:]):
            with self.subTest(length=len(wrong)), self.assertRaises((ValueError, struct.error)):
                write(pages, wrong)
                write(desc, tool.encoded({**metadata, "pagesSha256": tool.digest(pages)}))
                tool.geometry(self.scene, entry, desc, pages, files)

    def test_vg_needs_host_marker(self):
        desc, pages = sidecar(self.root, self.scene)
        with self.assertRaisesRegex(ValueError, "static --virtual-geometry"):
            self.make(descriptor=desc, pages=pages)
        self.make()
        self.assertNotIn("--virtual-geometry", (self.dest/"Launch.ps1").read_text())

    def test_registered_scene_hashes(self):
        for scene in ("bistro-showcase", "rainfall-gorge", "roadside-station"):
            folder = scene_tree(self.exe, scene)
            manifest = folder/"renderverse-samples.json"
            write(manifest, manifest.read_bytes()+b"\n")
            with self.subTest(scene=scene), self.assertRaisesRegex(ValueError, "stale sample manifest"):
                tool.assets(folder, scene)

    def test_package_budget_policy(self):
        declared = dict(qhd=4096, uhd=6144)
        self.assertEqual(tool.budget_policy(dict(virtualGeometry=True, renderBudgetMiB=declared)), declared)
        self.assertEqual(tool.budget_policy(dict(virtualGeometry=True)), dict(qhd=4096, uhd=4096))
        self.assertIsNone(tool.budget_policy(dict(virtualGeometry=False)))
        for budget in (None, [], dict(qhd=4096), dict(qhd=4096, uhd=4096),
                       dict(qhd=6144, uhd=6144), dict(qhd=4096, uhd=6144.0),
                       dict(qhd="4096", uhd=6144), dict(qhd=4096, uhd=6144, custom=8192)):
            with self.subTest(budget=budget), self.assertRaisesRegex(ValueError, "invalid package render budget"):
                tool.budget_policy(dict(virtualGeometry=True, renderBudgetMiB=budget))
        with self.assertRaisesRegex(ValueError, "invalid package render budget"):
            tool.budget_policy(dict(virtualGeometry=False, renderBudgetMiB=declared))
        with self.assertRaisesRegex(ValueError, "invalid geometry selection"):
            tool.budget_policy(dict(virtualGeometry=1))

    def test_vg_budget_declaration_and_launcher_bytes_agree(self):
        self.host += b"--virtual-geometry\x00"
        write(self.exe/tool.HOST, self.host)
        desc, pages = sidecar(self.root, self.scene)
        result = self.make(descriptor=desc, pages=pages)
        manifest = self.dest/tool.MANIFEST
        launcher = self.dest/"Launch.ps1"
        document = tool.document(manifest)
        self.assertEqual(document["renderBudgetMiB"], dict(qhd=4096, uhd=6144))
        self.assertEqual(tool.verify(self.dest, result["manifestSha256"]), result)
        current = launcher.read_bytes()
        self.assertEqual(current.count(b"--render-budget-mib"), 1)
        self.assertIn(b"'--render-budget-mib', $(if ($UHD) { '6144' } else { '4096' })", current)
        self.assertIn(b"$samples = if ($tier -eq 'realtime') { '1' } else { '2' }", current)

        # Archived r1 launcher hashes from the two original paged deliveries.
        legacy = tool.launch(self.scene, "realtime", "DX12", True)
        self.assertEqual(tool.sha(legacy), "701bf76e9698ff988e3be0153105d0fc1efe5e75141a71ffc1e19af6d3197092")
        self.assertEqual(tool.sha(tool.launch("rainfall-gorge", "realtime", "DX12", True)),
                         "e8fa136309eb317662b92ab0efc7bc6776cf3ee35f271be8a668bea1d9f28a45")
        previous = dict(document)
        del previous["renderBudgetMiB"]

        def pin_launcher(data, script):
            launcher.write_bytes(script)
            files = [dict(item, bytes=len(script), sha256=tool.sha(script))
                     if item["path"] == launcher.name else item for item in document["files"]]
            raw = tool.encoded(dict(data, files=files))
            manifest.write_bytes(raw)
            return tool.sha(raw)

        old_pin = pin_launcher(previous, legacy)
        self.assertEqual(tool.verify(self.dest, old_pin), dict(result, manifestSha256=old_pin))
        for data, script in ((document, legacy), (previous, current)):
            with self.subTest(declared="renderBudgetMiB" in data):
                pin = pin_launcher(data, script)
                with self.assertRaisesRegex(ValueError, "altered launch command"):
                    tool.verify(self.dest, pin)

    def test_geometry_binding(self):
        self.host += b"--virtual-geometry\x00"
        write(self.exe/tool.HOST, self.host)
        desc, pages = sidecar(self.root, self.scene)
        with self.assertRaises(ValueError):
            self.make(pages=pages)
        self.make(descriptor=desc, pages=pages)
        self.assertIn("--virtual-geometry", (self.dest/"Launch.ps1").read_text())
        descriptor = self.dest/"Geometry/descriptor.json"
        original = tool.document(descriptor)
        for extra in (dict(path="../elsewhere"), dict(meshIndex=True), dict(meshIndex=8),
                      dict(maxInFlight=13), dict(scene="rainfall-gorge"), dict(modelDigest="0"*64)):
            descriptor.write_bytes(tool.encoded({**original, **extra}))
            with self.assertRaises(ValueError):
                tool.verify(self.dest)
        descriptor.write_bytes(tool.encoded(original))
        packed = self.dest/"Geometry/geometry.rvpages"
        packed.write_bytes(packed.read_bytes()[:-1] + b"x")
        with self.assertRaises(ValueError):
            tool.verify(self.dest)


if __name__ == "__main__":
    unittest.main()
