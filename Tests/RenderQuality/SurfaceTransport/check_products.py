"""Read back both RVXCook products of the fixed SurfaceTransport optical fixture."""
import argparse
import hashlib
import json
from pathlib import Path
import struct


NAMES = ("Base", "Clearcoat", "Thin", "Anisotropy", "Cloth", "Leaf", "Subsurface", "Fiber",
         "Glass05mm", "Glass10mm", "Glass20mm", "Glass40mm")
MODES = (None, None, None, "anisotropy", "sheen", "leaf", "subsurface", "fiber") + ("solid",)*4
FLAGS = {None:0, "anisotropy":1, "sheen":2, "leaf":4, "solid":8, "subsurface":16, "fiber":32}
LAYOUT = {2:0xc2bcc477c4ed67b3, 3:0x70dbdba5f88c5ba1}
DEFAULTS = dict(anisotropyStrength=0, anisotropyRotation=0, sheenColor=[0]*3, sheenRoughness=0.5,
                leafColor=[1]*3, leafWeight=0, meanFreePathMeters=[0.001]*3, subsurfaceWeight=0,
                fiberAbsorption=[0]*3, longitudinalRoughness=0.3, azimuthalRoughness=0.5)
MODEL, MESH = "SurfaceTransport.rva", "SurfaceTransport.rvdeps/meshes.rva"
GLTF, BIN = "SurfaceTransport.gltf", "SurfaceTransport.bin"
MANIFEST = "CookManifest.rvxmanifest"
MATERIALS = [f"SurfaceTransport.rvdeps/material_{i}.rvmat" for i in range(len(NAMES))]


def require(ok, reason):
    if not ok:
        raise ValueError(reason)


def sha(blob):
    return hashlib.sha256(blob).hexdigest()


def fields(lines):
    result = {}
    for line in lines:
        key, sep, value = line.partition("=")
        require(key and sep and key not in result, f"Invalid or duplicate field {key!r}")
        result[key] = value
    return result


def parameters(row, defaults=False):
    values = row["parameters"]
    require(values.keys() <= DEFAULTS.keys(), "Unexpected profile parameter")
    for key, value in (DEFAULTS | values if defaults else values).items():
        if isinstance(value, list):
            for channel, x in zip(("red","green","blue"),value,strict=True):
                yield f"{key}.{channel}", x
        else:
            yield key, value


def fixture_inputs(root):
    raw = (root/"fixture.json").read_bytes()
    fixture = json.loads(raw)
    require(fixture["schema"] == "RVX.SurfaceTransport.Fixture.v1" and fixture["units"] == "metres" and
            fixture["model"] == "source/"+GLTF and fixture["profile"] == "transport.profile" and
            fixture["controlVersion"] == 2, "Wrong fixture identity")
    inputs = {name:(root/name).read_bytes() for name in ("source/"+GLTF, "source/"+BIN, "transport.profile")}
    require({k:sha(v) for k,v in inputs.items()} == fixture["files"], "Fixture hash mismatch")
    gltf = json.loads(inputs["source/"+GLTF])
    require(gltf["buffers"] == [dict(uri=BIN, byteLength=len(inputs["source/"+BIN]))] and
            gltf["scenes"] == [dict(nodes=list(range(12)))] and len(gltf["meshes"]) == 12,
            "Source geometry inventory mismatch")
    profile = inputs["transport.profile"].decode("ascii").splitlines()
    require(profile[0] == "RVX_COOK_PROFILE_V1", "Wrong profile")
    authored = fields(profile[1:])
    for i,(row,mat,node) in enumerate(zip(fixture["materials"],gltf["materials"],gltf["nodes"],strict=True)):
        require(row["index"] == row["node"] == row["mesh"] == i and row["name"] == mat["name"] == NAMES[i]
                and node == dict(name=NAMES[i],mesh=i) and row["mode"] == MODES[i] and
                row["expectedVersion"] == (3 if MODES[i] else 2), f"Fixture material order {i}")
        if row["mode"]:
            key = f"model.material.{NAMES[i]}.transport"
            require(authored.pop(key,None) == MODES[i], f"Wrong mode {i}")
            for param, value in parameters(row):
                require(float(authored.pop(key+"."+param,"nan")) == value, f"Wrong profile value {param}")
        if i >= 8:
            require(row["ray"]["pathLength"] == mat["extensions"]["KHR_materials_volume"]["thicknessFactor"]
                    == (0.005,0.01,0.02,0.04)[i-8], "Thickness step mismatch")
    require(len(fixture["materials"]) == 12 and not authored, "Unmatched fixture rows")
    return fixture["materials"], gltf, inputs, sha(raw)


def check_material(blob, row, material, version):
    i = row["index"]
    label = f"material {i} ({row['name']})"
    require(len(blob) >= 68 and blob[:24] == f"RVX_MATERIAL_ARTIFACT_V{version}".encode(), label+" magic")
    payload = blob[68:]
    require(struct.unpack_from("<IQ",blob,24) == (version,len(payload)) and
            hashlib.sha256(payload).digest() == blob[36:68], label+" envelope")
    cursor = 0

    def expect(data, kind):
        nonlocal cursor
        require(payload[cursor:cursor+len(data)] == data, f"{label} {kind} at payload byte {cursor}")
        cursor += len(data)

    def string(text):
        encoded = text.encode()
        expect(struct.pack("<I",len(encoded)) + encoded, "string")

    string(f"RVX_MATERIAL_ARTIFACT_WRITER_ABI_V{version}")
    string(f"{GLTF}#material_{i}")
    flags = FLAGS[row["mode"]] if version == 3 else 0
    transparent = i == 2 or i >= 8
    model, blend, shadow, phase = (3,2,2,1) if transparent else (0,0,3,0)
    features = (flags << 37) | ((i == 1) << 33) | (transparent << 34) | ((i >= 8) << 35)
    require(material["doubleSided"] == (i == 5), label+" culling")
    expect(struct.pack("<6BiQ",0,model,blend,int(i == 5),shadow,phase,0,features), "static descriptor")
    string("thin-transmission-v2" if transparent else "standard-lit-v2")
    permutation = (model << 56) | (blend << 48) | features
    expect(struct.pack("<QQ",LAYOUT[version],permutation), "layout/permutation")

    # Compare IEEE-754 bytes, including every disabled default and binding count.
    pbr, ext = material["pbrMetallicRoughness"], material.get("extensions",{})
    coat, volume = ext.get("KHR_materials_clearcoat",{}), ext.get("KHR_materials_volume",{})
    base = struct.pack("<19fIBfBB14fI", *pbr["baseColorFactor"],pbr["metallicFactor"],pbr["roughnessFactor"],
                       1,1, 0,0,0,1, 1,1,1,1, coat.get("clearcoatFactor",0),coat.get("clearcoatRoughnessFactor",0),
                       1,0,blend,0.5,0,int(i == 5),4,0.5,0,0,0.5,0.5,0.5,
                       ext.get("KHR_materials_transmission",{}).get("transmissionFactor",0),
                       ext.get("KHR_materials_ior",{}).get("ior",1.5),volume.get("thicknessFactor",0),
                       *volume.get("attenuationColor",[1,1,1]),volume.get("attenuationDistance",0),0)
    expect(base, "base parameters")
    if version == 3:
        expect(struct.pack("<IIQ",1,80,LAYOUT[3]), "transport header")
        expect(struct.pack("<I19f",flags,*(v for _,v in parameters(row,True))), "transport parameters")
    expect(hashlib.sha256(bytes(4)).digest(), "empty texture dependency digest")
    require(cursor == len(payload), label+" trailing data")
    return sha(blob)


def fnv64(payload):
    value = 14695981039346656037
    for byte in payload:
        value = ((value ^ byte) * 1099511628211) & 0xffffffffffffffff
    return f"{value:016x}"


def check_model(blob, products):
    header, marker, tail = blob.partition(b"RVX_MODEL_PAYLOAD_BEGIN\n")
    end = b"RVX_MODEL_PAYLOAD_END\n"
    require(marker and tail.endswith(end), "Model boundary")
    payload = tail[:-len(end)]
    lines = header.decode("ascii").splitlines()
    require(lines[0] == "RVX_MODEL_ARTIFACT_V3" and fields(lines[1:]) == dict(
        schemaVersion="3", writerAbi="RVX_MODEL_ARTIFACT_WRITER_ABI_V3", flags="0",
        contentHash=fnv64(payload),payloadSize=str(len(payload))), "Model envelope or FNV mismatch")
    first = fields(payload.decode("ascii").splitlines())
    require(first["logicalAssetId"] == GLTF.encode().hex() and first["meshArtifact"] == MESH.encode().hex() and
            first["animationPresent"] == "0" and first["boundsValid"] == "1" and
            first["materialArtifactCount"] == "12" and first["nodeCount"] == "13", "Wrong model identity")
    for i, path in enumerate(MATERIALS):
        key = f"materialArtifact.{i}."
        require(first[key+"path"] == path.encode().hex() and first.pop(key+"contentHash") == sha(products[path]),
                f"Wrong model reference {i}")
    for i, name in enumerate(("Root",*NAMES)):
        key = f"node.{i}."
        expected = dict(name=name.encode().hex(), parent="0" if i else "-1", active="1", meshIndex=str(i-1),
                        skinIndex="-1", meshIndexCount=str(int(i>0)), materialCount=str(int(i>0)))
        if i:
            expected.update({"meshIndex.0":str(i-1),"material.0":str(i-1)})
        for axis in "xyz":
            expected.update({"position."+axis:"0","rotation."+axis:"0","scale."+axis:"1"})
        expected["rotation.w"] = "1"
        require({k[len(key):]:v for k,v in first.items() if k.startswith(key)} == expected,
                f"Wrong node, mesh or material mapping {i}")
    return first


def check_mesh(blob, rows, gltf, source):
    """Check actual packed geometry, not just identical hashes between two potentially bad cooks."""
    cursor = 0

    def consume(data):
        nonlocal cursor
        require(blob.startswith(data,cursor), f"Mesh framing at {cursor}")
        cursor += len(data)

    def before(marker):
        nonlocal cursor
        end = blob.index(marker, cursor)
        result = fields(blob[cursor:end].decode("ascii").splitlines())
        cursor = end
        return result

    consume(b"RVX_MESH_PREBAKE_V1\n")
    header = before(b"RVX_MESH_0_BEGIN\n")
    require(header["meshCount"] == "12" and header["source"] == GLTF and header["scaleFactor"] == "1",
            "Mesh identity")
    for i,row in enumerate(rows):
        tag = f"RVX_MESH_{i}_"
        consume((tag+"BEGIN\n").encode())
        meta = before((tag+"INDEX_DATA_BEGIN\n").encode())
        text = lambda k: meta[f"mesh.{i}."+k]
        vertices, indices = row["vertexCount"], row["triangleCount"]*3
        require(text("name") == text("subMesh.0.name") == NAMES[i] and text("subMesh.0.materialId") == str(i)
                and text("primitive") == "Triangles" and text("subMeshCount") == text("writtenLODCount") == "1"
                and text("indexType") == "UInt32" and text("indexCount") == text("subMesh.0.indexCount") == str(indices)
                and text("subMesh.0.baseVertex") == text("subMesh.0.indexOffset") == "0"
                and text("vertexCount") == str(vertices) and text("attributeCount") == "4"
                and text("indexDataSize") == str(indices*4) and text("hasTangents") == "1", f"Mesh mapping {i}")
        primitive, = gltf["meshes"][i]["primitives"]
        require(primitive["material"] == i and primitive["mode"] == 4, "Source mesh slot")
        def stream(accessor, count, width, indexed=False):
            a = gltf["accessors"][accessor]
            view = gltf["bufferViews"][a["bufferView"]]
            start = view["byteOffset"]
            size = count*width*4
            require(a["count"] == count and a["componentType"] == (5125 if indexed else 5126)
                    and a["type"] == ("SCALAR" if indexed else f"VEC{width}") and view["buffer"] == 0
                    and view["byteLength"] == size and 0 <= start <= len(source)-size, "Source accessor")
            return source[start:start+size]
        consume((tag+"INDEX_DATA_BEGIN\n").encode())
        consume(stream(primitive["indices"], indices, 1, True))
        consume(("\n"+tag+"INDEX_DATA_END\n").encode())
        for j,(name, key, width) in enumerate((("normal","NORMAL",3), ("position","POSITION",3),
                                                ("tangent","TANGENT",4), ("uv","TEXCOORD_0",2))):
            prefix = f"attribute.{j}."
            expected = stream(primitive["attributes"][key], vertices, width)
            require(text(prefix+"name") == name and text(prefix+"components") == str(width)
                    and text(prefix+"type") == "Float" and text(prefix+"byteSize") == str(len(expected)),
                    f"Mesh format {i}/{name}")
            label = tag+f"ATTRIBUTE_{j}_DATA_"
            consume((label+"BEGIN name="+name+"\n").encode())
            if name in ("normal","tangent"):
                # GLTFImporter normalizes authored bases in float32.
                actual = blob[cursor:cursor+len(expected)]
                require(len(actual) == len(expected) and all(abs(x[0]-y[0]) <= 2e-6 for x,y in
                        zip(struct.iter_unpack("<f",actual),struct.iter_unpack("<f",expected),strict=True)),
                        f"Mesh basis {i}/{name}")
                cursor += len(expected)
            else:
                consume(expected)
            consume(("\n"+label+"END\n").encode())
        consume((tag+"END\n").encode())
    consume(b"RVX_MESH_PREBAKE_END\n")
    require(cursor == len(blob), "Unexpected mesh tail")


def check_manifest(products, inputs, rows, enabled):
    lines = products[MANIFEST].decode("ascii").splitlines()
    require(lines[0] == "RVX_COOK_MANIFEST_V2" and lines[-1] == "RVX_COOK_MANIFEST_END", "Manifest framing")
    receipt = fields(lines[1:-1])
    require(receipt["schema"] == "RVX_COOK_MANIFEST" and receipt["version"] == "2" and
            receipt["toolName"] == "RVXCook" and receipt["toolVersion"] == "2.0.0" and
            receipt["entryCount"] == receipt["successCount"] == "1" and receipt["failureCount"] == "0",
            "Cooker identity or status")
    e = {k[8:]:v for k,v in receipt.items() if k.startswith("entry.0.")}
    require(e["source"] == GLTF and e["output"] == MODEL and e["type"] == "Model" and
            e["success"] == "1" and e["importer"] == "ModelImporter" and e["warningCount"] == "0"
            and e["error"] == "", "Cook entry mismatch or diagnostics")
    settings = e["cookSettings"].replace("\\n","\n")
    require(sha(settings.encode()) == e["cookSettingsHash"], "Cook settings digest")
    config = fields(settings.splitlines())
    active = sorted((r for r in rows if enabled and r["mode"]), key=lambda r:r["name"])
    require(config["model.material.override.count"] == str(len(active)), "Wrong material override count")
    for index,row in enumerate(active):
        base = f"model.material.override[{index}]."
        key = base+"transport."
        require(config[base+"name"] == row["name"] and config[key+"writerAbi"] == "RVX_MATERIAL_ARTIFACT_WRITER_ABI_V3"
                and config[key+"schemaVersion"] == "3" and config[key+"layout"] == str(LAYOUT[3])
                and config[key+"flags"] == str(FLAGS[row["mode"]]), f"Cook profile identity {index}")
        for name,value in parameters(row,True):
            require(struct.pack("<f",float(config[key+name])) == struct.pack("<f",value),
                    f"Cook profile value {index}/{name}")

    recipe = ["recipeSchema=RVX_COOK_RECIPE_V1","toolName=RVXCook","toolVersion=2.0.0","importer=ModelImporter",
              "assetType=Model","output.path="+MODEL]
    def identity(prefix, path, blob, recipe_key=None):
        record = dict(path=path, byteCount=str(len(blob)), sha256=sha(blob))
        for field,value in record.items():
            key = prefix+"."+field if prefix != "source" or field != "path" else prefix
            require(e[key] == value, f"Manifest {key} for {path}")
            if recipe_key:
                recipe.append(f"{recipe_key}.{field}={value}")
    identity("source",GLTF,inputs["source/"+GLTF],"source")
    require(e["sourceDependencyCount"] == "1", "Source dependency count")
    recipe.append("sourceDependencyCount=1")
    identity("sourceDependency.0",BIN,inputs["source/"+BIN],"sourceDependency")
    dependencies = sorted([*MATERIALS, MESH])
    recipe.extend(("cookSettingsHash="+e["cookSettingsHash"], f"dependencyCount={len(dependencies)}"))
    for key, names in (("dependency",dependencies),("artifact",[MODEL,*dependencies])):
        require(e[key+"Count"] == str(len(names)), "Manifest inventory")
        for index,name in enumerate(names):
            identity(f"{key}.{index}",name,products[name],key if key == "dependency" else None)
    require(sha(("\n".join(recipe)+"\n").encode()) == e["recipeHash"], "Cook recipe digest")
    return dict(model=sha(products[MODEL]),manifest=sha(products[MANIFEST]),
                recipe=e["recipeHash"],settings=e["cookSettingsHash"])


def product_files(root):
    expected = {MODEL,MESH,MANIFEST,*MATERIALS}
    require({p.relative_to(root).as_posix() for p in root.rglob("*") if p.is_file()} == expected,
            "Unexpected product inventory")
    result = {}
    for name in expected:
        path = root/name
        require(path.resolve(strict=True) == path.absolute(), f"Redirected product {name}")
        result[name] = path.read_bytes()
    return result


def verify(fixture, legacy, transport):
    rows, gltf, inputs, fixture_hash = fixture_inputs(fixture)
    old, new = product_files(legacy), product_files(transport)
    require(old[MESH] == new[MESH], "Geometry differs between cooks")
    check_mesh(old[MESH], rows, gltf, inputs["source/"+BIN])
    require(check_model(old[MODEL],old) == check_model(new[MODEL],new), "Model mappings differ")
    report = []
    for i,(row,material,path) in enumerate(zip(rows,gltf["materials"],MATERIALS,strict=True)):
        version = row["expectedVersion"]
        a = check_material(old[path],row,material,2)
        b = check_material(new[path],row,material,version)
        require((old[path] == new[path]) == (version == 2), f"Unexpected change to {path}")
        report.append(dict(index=i,name=row["name"],mode=row["mode"],version=version,
                           flags=FLAGS[row["mode"]],legacy=a,transport=b))
    return dict(schema="RVX.SurfaceTransport.Products.v1",passed=True,fixture=fixture_hash,
                checker=sha(Path(__file__).read_bytes()),mesh=sha(old[MESH]),geometryIdentical=True,
                sourceNormalTangentTolerance=2e-6,layouts={str(v):f"{h:016x}" for v,h in LAYOUT.items()},
                legacy=check_manifest(old,inputs,rows,False),transport=check_manifest(new,inputs,rows,True),
                unchanged=sum(r["version"] == 2 for r in report),upgraded=sum(r["version"] == 3 for r in report),
                materials=report)


def run(fixture, legacy, transport, output):
    if output.exists() or output.is_symlink():
        raise FileExistsError(output)
    result = verify(fixture,legacy,transport)
    result["inputs"] = dict(fixture=fixture.as_posix(),legacy=legacy.as_posix(),transport=transport.as_posix())
    with output.open("x", encoding="utf8", newline="\n") as stream:
        json.dump(result, stream, indent=2)
        stream.write("\n")
    print("Verified",result["unchanged"],"V2 controls and",result["upgraded"],"V3 extensions",result["mesh"])


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    for key in ("fixture","legacy","transport","output"):
        cli.add_argument("--"+key,required=True,type=Path)
    run(**vars(cli.parse_args()))
