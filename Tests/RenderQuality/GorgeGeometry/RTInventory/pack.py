"""Offline Gorge hit-shader address proof. Does not modify BLAS inputs or issue rays."""
import argparse
from dataclasses import dataclass
import hashlib
import json
from pathlib import Path
import re
import struct
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[1]/"VirtualGeometry/Residency"))
import working_set as ws
from working_set import ROOT, digest, gorge, np, require, save

HOME = ROOT/"build/N0"
REPORT = HOME/"gorge-rt-input/result.json"
REPORT_SHA = "f63598a7c8afacf347ddebdd87f2edcafc4d50cee8df5161f0e772ce674c32c1"
WIDTH = {"uv":8, "normal":12, "tangent":16}
TABLES = ("index", *WIDTH)
LIMIT = 64 << 20  # per stream, comfortably within 32-bit byte addressing


@dataclass(frozen=True)
class Mesh:
    vertices: int
    stride: int
    streams: dict
    wind: bool
    masked: bool


def check_uv0(blob):
    # After working_set's envelope/parameters validation, walk every V2
    # texture slot. No material in this scene should select the wind channel.
    i = len(ws.MATERIAL_MAGIC) + 44
    def skip_string(offset):
        length, = struct.unpack_from("<I", blob, offset)
        require(0 < length <= 4096, "Bad material string")
        return offset + 4 + length
    for extra in (0,18,16+143):  # writer ABI, logical id + descriptor, family + permutation/parameters
        i = skip_string(i) + extra
    count, = struct.unpack_from("<I", blob, i)
    i += 4
    require(count <= 32, "Unexpected binding count")
    for _ in range(count):
        i = skip_string(i+1)
        require(i+60 <= len(blob) and blob[i+35] == 0, "Non-UV0 material")
        i += 60  # content hash, usage/sRGB/fallback/uvSet, transform, sampler
    require(i+32 == len(blob), "Missing material dependency digest or trailing bytes")


def decode(data, materials):
    inventory = ws.mesh_inventory(data)
    meshes = {}
    pos = 0
    view = memoryview(data)
    for i, source in enumerate(inventory):
        tag, key = f"RVX_MESH_{i}_", f"mesh.{i}."
        start = gorge.geo._locate(data, (tag+"BEGIN\n").encode(), pos)
        pos = gorge.geo._locate(data, (tag+"INDEX_DATA_BEGIN").encode(), start)
        fields = gorge.geo._fields(data[start:pos])
        vertices = int(fields[key+"vertexCount"])
        stride = {"UInt16":2, "UInt32":4}[fields[key+"indexType"]]

        def take(name, size, suffix=""):
            nonlocal pos
            begin = (tag+name+"_DATA_BEGIN"+suffix+"\n").encode()
            end = ("\n"+tag+name+"_DATA_END\n").encode()
            require(data.startswith(begin, pos), "Wrong stream header")
            first = pos+len(begin)
            require(data.startswith(end, first+size), "Wrong stream size")
            pos = first+size+len(end)
            return view[first:first+size]

        streams = {"index":take("INDEX",source.index_bytes)}
        for n in range(int(fields[key+"attributeCount"])):
            prefix = key+f"attribute.{n}."
            name = fields[prefix+"name"]
            width = (WIDTH | {"uv1":8, "position":12}).get(name)
            require(width and name not in streams and fields[prefix+"type"] == "Float" and
                    fields[prefix+"normalized"] == "0" and int(fields[prefix+"components"])*4 == width and
                    int(fields[prefix+"byteSize"]) == vertices*width, "Unexpected vertex layout")
            streams[name] = take(f"ATTRIBUTE_{n}",vertices*width," name="+name)
        require(data.startswith((tag+"END\n").encode(),pos) and
                fields[key+"hasTangents"] == str(int("tangent" in streams)), "Bad mesh trailer or tangent flag")
        del streams["position"]  # remains the ordinary BLAS/raster input
        require(0 <= source.material < len(materials), "Missing material")
        material = materials[source.material]
        require(material["alpha"] == material["blend"] in (0,1), "Unknown mask policy")
        meshes[i] = Mesh(vertices,stride,streams,source.wind,bool(material["alpha"]))
    return inventory, meshes


def bindings(model, inventory):
    resolve = gorge.geo._node_transforms(model)
    rows = []
    for i in range(int(model["nodeCount"])):
        key = f"node.{i}."
        for j in range(int(model[key+"meshIndexCount"])):
            mesh = int(model[key+f"meshIndex.{j}"])
            material = int(model[key+f"material.{j}"])
            require(resolve(i)[2] and model[key+"skinIndex"] == "-1" and 0 <= mesh < len(inventory)
                    and inventory[mesh].material == material, "Unexpected inactive, skinned or remapped binding")
            rows.append(dict(node=i, ordinal=j, mesh=mesh, material=material))
    require(len(rows) == 887 and sorted(r["mesh"] for r in rows if r["mesh"] < 192) == list(range(64))
            and {r["mesh"] for r in rows if r["mesh"] >= 192} == set(range(192,395)), "Incomplete scene")
    return rows


def terrain(position):
    # NatureScene.cpp BuildLandscapeLods, non-cinematic profile. All levels
    # use the same entity/material. Distances are to 32 m tiles, not centers.
    x, _, z = map(np.float32, position)
    levels = []
    for i in range(64):
        a, b = -128+32*(i%8), -128+32*(i//8)
        dx = x-np.float32(min(max(x,a),a+32))
        dz = z-np.float32(min(max(z,b),b+32))
        d = dx*dx+dz*dz
        levels.append(0 if d < 44**2 else 1 if d < 98**2 else 2)
    for i, level in enumerate(levels):
        if level == 0:
            for j in (i-8,i+8,i-1,i+1):
                if 0 <= j < 64 and abs(i%8-j%8) <= 1:
                    levels[j] = min(levels[j],1)
    return [i+64*level for i,level in enumerate(levels)]


def pack(meshes):
    buffers = {k:bytearray() for k in (*TABLES,"uv1")}
    rows = {}
    for i, m in meshes.items():
        require(m.stride in (2,4) and 0 < m.vertices <= LIMIT//16 and
                set(TABLES[:-1]) <= m.streams.keys() <= buffers.keys(), "Incomplete mesh")
        rows[i] = dict(tableIndices={k:0 if k in m.streams else 0xffffffff for k in TABLES},
                       indexElementOffset=len(buffers["index"])//m.stride,
                       baseVertex=len(buffers["uv"])//8, indexStride=m.stride,
                       indexCount=len(m.streams["index"])//m.stride, vertices=m.vertices,
                       tangent="tangent" in m.streams, masked=m.masked, wind=m.wind,
                       uv1Offset=len(buffers["uv1"]) if "uv1" in m.streams else None)
        for k, buf in buffers.items():
            src = m.streams.get(k,b"")
            hole = k == "tangent" and k not in m.streams
            size = m.vertices*16 if hole else len(src)
            require(len(buf)+size <= LIMIT, "Stream budget exceeded")
            buf.extend(bytes(size) if hole else src)  # address hole only, tangent flag remains off
            if k == "index":
                buf.extend(bytes(-len(buf)%4))
    return rows,buffers


def verify(meshes, rows, buffers):
    """Prove every lookup via exact index reconstruction and whole vertex domain equality."""
    require(list(meshes) == list(rows) and set(buffers) == {*TABLES,"uv1"} and
            all(len(b) <= LIMIT and len(b)%4 == 0 for b in buffers.values()), "Incomplete package")
    cursor = base = auxiliary = 0
    words = np.frombuffer(buffers["index"],"<u4")
    for i,m in meshes.items():
        r = rows[i]
        s, v = m.stride, m.vertices
        n, tail = divmod(len(m.streams["index"]),s)
        slots = dict(index=0,uv=0,normal=0,tangent=0 if "tangent" in m.streams else 0xffffffff)
        require(s in (2,4) and not tail and n > 0 and n%3 == 0 and v > 0 and
                r == dict(baseVertex=base, indexElementOffset=cursor//s, indexStride=s,
                          tableIndices=slots,vertices=v,indexCount=n,masked=m.masked,wind=m.wind,
                          tangent="tangent" in m.streams,
                          uv1Offset=auxiliary if "uv1" in m.streams else None), "Bad address metadata")
        # As in GILoadIndices, flatten PrimitiveIndex()*3 + corner, retaining order.
        start = r["indexElementOffset"]*s
        end = start+n*s
        require(end <= words.nbytes, "Index span outside buffer")
        if s == 4:
            actual = words[start//4:end//4]
        else:
            address = start + np.arange(n,dtype=np.uint32)*2
            actual = (words[address >> 2] >> ((address & 2)*8)) & 65535
        source = np.frombuffer(m.streams["index"],f"<u{s}")
        require(np.array_equal(actual,source) and int(source.max()) < v, "Wrong primitive order or vertex")
        cursor = (end+3)&~3
        require(not any(buffers["index"][end:cursor]), "Nonzero index padding")
        # A correct local index into an identical contiguous [base,base+v)
        # domain proves all three per-corner loads, including repeated instances.
        for k,width in WIDTH.items():
            offset = r["baseVertex"]*width
            src = m.streams[k] if k != "tangent" or r["tangent"] else bytes(v*16)
            require(len(src) == v*width and memoryview(buffers[k])[offset:offset+v*width] == src,
                    "Attribute mismatch: "+k)
        aux = m.streams.get("uv1",b"")
        require(("uv1" not in m.streams or len(aux) == v*8) and
                memoryview(buffers["uv1"])[auxiliary:auxiliary+len(aux)] == aux and
                bool(np.any(np.frombuffer(aux,"<f4")[::2] == -32768.0)) == m.wind, "Wind channel mismatch")
        auxiliary += len(aux)
        base += v
    require({k:len(b) for k,b in buffers.items()} ==
            {"index":cursor,"uv1":auxiliary,**{k:base*w for k,w in WIDTH.items()}}, "Trailing bytes")


def summarize(meshes):
    rows,buffers = pack(meshes)
    verify(meshes,rows,buffers)
    streams = {}
    for k in TABLES:
        present = [m for m in meshes.values() if k in m.streams]
        size = sum(len(m.streams[k]) for m in present)
        streams[k] = dict(count=len(present),masked=sum(m.masked for m in present),bytes=size,
                          packedBytes=len(buffers[k]),paddingBytes=len(buffers[k])-size,packedCount=1)
    total = sum(len(buffers[k]) for k in TABLES)
    original = sum(s["bytes"] for s in streams.values())
    return dict(meshes=len(rows),streams=streams,originalBytes=original,packedBytes=total,
                uint16Meshes=sum(m.stride == 2 for m in meshes.values()),
                uint32Meshes=sum(m.stride == 4 for m in meshes.values()),
                paddingBytes=total-original,additionalBytesIfDuplicated=total,combinedBytes=total+original,
                optionalUV1Bytes=len(buffers["uv1"]),windMeshes=sum(m.wind for m in meshes.values()),
                uniqueTriangles=sum(r["indexCount"]//3 for r in rows.values()),
                bufferSha256={k:hashlib.sha256(b).hexdigest() for k,b in buffers.items()},records=rows)


def compare(summary, observations):
    require([r["tick"] for r in observations] == [22,23,24], "Incomplete observation window")
    for obs in observations:
        require(obs["enumeratedInputsAccounted"] and obs["metadataChecksPassed"] and
                obs["objects"] == obs["represented"] == obs["instances"] == summary["instances"] and
                obs["blas"] == summary["meshes"] and obs["masked"] == summary["maskedInstances"],
                "Scene population mismatch")
        for k in TABLES:
            actual = obs["streams"][k]
            require(actual["matches"] == 1 and all(actual[f] == summary["streams"][k][f]
                    for f in ("count","bytes","masked")), "RT inventory differs: "+k)


def analyze():
    require(digest(REPORT) == REPORT_SHA, "Wrong diagnostic receipt")
    report = json.loads(REPORT.read_bytes())
    require(report["schema"] == "RVX.Gorge.RTInventory.v2" and report["passed"] is True and
            set(report["runs"]) == {"hero","forest"} and all(report["limits"][k] == 128 for k in TABLES),
            "Invalid diagnostic")
    assets = {gorge.MODEL:ws.MODEL_SHA,gorge.MESH:gorge.SOURCE,gorge.MANIFEST:ws.MANIFEST_SHA}
    require(all(digest(p) == h for p,h in assets.items()), "Wrong cooked inputs")
    model = gorge.geo._fields(gorge.MODEL.read_bytes())
    require(bytes.fromhex(model["meshArtifact"]) == b"scene.rvdeps/meshes.rva" and
            model["animationPresent"] == "0", "Unexpected scene binding")
    matpins = {}
    materials = ws.read_materials(model,matpins)
    for p in matpins:
        check_uv0(p.read_bytes())
    assets.update(matpins)
    require(all(report["pins"][str(p)] == h for p,h in assets.items()), "Unbound cooked asset")
    sources = [Path(__file__).resolve(),Path(ws.__file__),Path(gorge.__file__),Path(gorge.geo.__file__),
               ws.CAMERA_CODE,ROOT/"Source/Runtime/Nature/Private/NatureScene.cpp",
               ROOT/"Source/Runtime/Render/Shaders/Include/NatureWind.hlsli",
               ROOT/"Source/Runtime/Render/Shaders/RayTracing/RayTracingSceneMetadata.hlsli",
               ROOT/"Source/Runtime/ResourceRuntime/Private/Cooked/CookedMaterialArtifact.cpp",
               ROOT/"Source/Runtime/Render/Shaders/RayTracing/RayTracedDiffuseGI.hlsl",
               ROOT/"Source/Runtime/Render/Private/RayTracing/RayTracingScene.cpp"]
    pins = {**assets,REPORT:REPORT_SHA,**{p:digest(p) for p in sources}}
    require(all(report["pins"][str(p)] == pins[p] for p in sources[-2:]), "Runtime shader or input drift")
    inventory,meshes = decode(gorge.MESH.read_bytes(),materials)
    actors = bindings(model,inventory)
    doc = json.loads(gorge.MANIFEST.read_bytes())
    sample, = [s for s in doc["samples"] if s["id"] == "rainfall-gorge"]
    views = {}
    for view,run in report["runs"].items():
        launch = REPORT.parent/(view+"-probe")/"launch.json"
        pins[launch] = run["probe"]["launch.json"]
        args = json.loads(launch.read_bytes())["args"]
        require(args[args.index("--view")+1] == view and args[args.index("--showcase-profile")+1] == "realtime" and
                "--showcase-tour" not in args, "Unexpected camera profile")
        camera, = [b for b in sample["cameraBookmarks"] if b["id"] == view]
        lod = terrain(camera["position"])
        ids = [lod[a["mesh"]] if a["mesh"] < 64 else a["mesh"] for a in actors]
        require(all(inventory[i].material == a["material"] and
                    (a["mesh"] == i if a["mesh"] >= 64 else i%64 == a["mesh"] and i < 192)
                    for i,a in zip(ids,actors,strict=True)),
                "Terrain material mismatch")
        selected = sorted(set(ids))
        summary = summarize({i:meshes[i] for i in selected})
        summary.update(instances=len(ids),maskedInstances=sum(meshes[i].masked for i in ids),
                       windInstances=sum(meshes[i].wind for i in ids),terrainMeshes=lod,
                       instanceTriangles=sum(inventory[i].triangles for i in ids),
                       camera=camera["position"],instanceMeshes=ids)
        compare(summary,run["observations"])
        views[view] = summary
    resident = summarize(meshes)
    require(all(p.resolve(strict=True) == p and digest(p) == h for p,h in pins.items()), "Source drift")
    return dict(schema="RVX.Gorge.RTPack.v1",passed=True,status="measured",inventorySha256=REPORT_SHA,
                pins={p.relative_to(ROOT).as_posix():h for p,h in pins.items()},maxStreamBytes=LIMIT,
                sourceBindings=actors,views=views,allTerrainLevels=resident,
                scope="CPU only. Cooked node order, inferred non-cinematic terrain selection. Inventory "
                      "confirms totals, not per-object GPU identity or order. One slot 0 per table. "
                      "UV1 is an optional separate CPU copy, not an RT binding. No wind animation, BLAS "
                      "changes, texture parity, native dispatch, allocation or performance measurement.")


def main(tag):
    require(Path.cwd().resolve() == ROOT and HOME.resolve(strict=True) == HOME and
            re.fullmatch("[a-z][a-z0-9-]{0,39}",tag), "Expected a fresh N0 tag")
    folder = HOME/tag
    folder.mkdir()
    result = analyze()
    save(folder/"result.json",result)
    print({k:v["packedBytes"] for k,v in result["views"].items()})


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    main(**vars(parser.parse_args()))
