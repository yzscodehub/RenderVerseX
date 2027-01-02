"""Fixed off-camera thin-interface witness for the model viewer's mirror receiver."""
import argparse
import hashlib
import math
from pathlib import Path
import struct

from check_products import BIN, GLTF, LAYOUT, MANIFEST, MESH, MODEL, fields, fixture_inputs, require, sha
from material_fixture import encoded
import scene_lab as scene


SCHEMA = "RVX.SceneGI.ThinInterface.v1"
TAU = {"opaque": 0.0, "trace": 0.0001, "half": 0.5, "clear": 1.0}
LIMITS = dict(minimumOpaqueY8=32.0, maximumTraceGap=5.0, minimumOpaqueClearGap=16.0,
              minimumHalfClearGap=8.0, minimumHalfFraction=0.25)
NORMAL = (0.0, 0.8, -0.6)
HALF_SIZE = (0.30, 0.245)
BACK_SIZE = (0.23, 0.205)
REGIONS = {k: scene.rect(xy) for k, xy in scene.RECEIVERS.items()}


def geometry():
    # ModelViewerSample rotates local -Z, EcsFrozenSceneBridge extracts that
    # direction and SceneLightGI negates it when evaluating incident light.
    pitch, yaw = math.radians(-50), math.radians(25)
    sun = (math.sin(yaw)*math.cos(pitch), -math.sin(pitch), math.cos(yaw)*math.cos(pitch))
    no_l = sum(n*l for n, l in zip(NORMAL, sun, strict=True))
    require(no_l > 0.25, "Patch faces away from the sun")
    center = scene.ray_at(scene.STOP_Z)
    back = scene.ray_at(scene.LAMP_Z)
    require(scene.LAMP_Z > scene.EYE and
            center[0]-HALF_SIZE[0] > (scene.EYE-scene.STOP_Z + HALF_SIZE[1]*NORMAL[1])*1280/scene.FOCAL,
            "Interface or backstop in primary frustum")
    # Reflect the eye about the z=0 mirror. Intersect the four boundary
    # rays of the predeclared pixel box with each plane, including rounding.
    x, y, w, h = REGIONS["mirror"]
    for u in (x, x+w):
        for v in (y, y+h):
            dx, dy = (u-1280)/scene.FOCAL, (720-v)/scene.FOCAL
            denominator = NORMAL[1]*dy + NORMAL[2]
            require(denominator < -0.4, "Mirror sees the back of the interface")
            t = (NORMAL[1]*center[1]+NORMAL[2]*(scene.STOP_Z+scene.EYE))/denominator
            z = t-scene.EYE
            require(0 < z < scene.LAMP_Z and abs(dx*t-center[0]) < HALF_SIZE[0] and
                    abs((z-scene.STOP_Z)/NORMAL[1]) < HALF_SIZE[1], "Interface misses mirror ROI")
            require(all(abs(d*(scene.EYE+scene.LAMP_Z)-c) < radius
                        for d,c,radius in zip((dx,dy),back,BACK_SIZE,strict=True)), "Backstop misses transmitted ray")
            require(dy*t+(scene.LAMP_Z-z)*sun[1]/sun[2] > back[1]+BACK_SIZE[1],
                    "Backstop shadows the test patch")
    return dict(toSun=list(sun), normal=list(NORMAL), normalDotLight=no_l)


def build(source, variant):
    require(variant in TAU, "Unknown transmission variant")
    rows, model, files, parent = fixture_inputs(source)
    data = bytearray(files["source/"+BIN])

    def accessor(values, width):
        offset = len(data)
        fmt = struct.Struct(f"<{width}{'I' if width == 1 else 'f'}")
        for item in values:
            data.extend(fmt.pack(*item))
        index = len(model["bufferViews"])
        model["bufferViews"].append(dict(buffer=0, byteOffset=offset, byteLength=len(data)-offset,
                                          target=34963 if width == 1 else 34962))
        entry = dict(bufferView=index, componentType=5125 if width == 1 else 5126,
                     type="SCALAR" if width == 1 else f"VEC{width}", count=len(values))
        if width == 3:
            axes = list(zip(*fmt.iter_unpack(data[offset:])))
            entry.update(min=list(map(min, axes)), max=list(map(max, axes)))
        model["accessors"].append(entry)
        return len(model["accessors"])-1

    def panel(name, xy, z, radii, base, metal, roughness, normal=(0,0,1)):
        index = len(rows)
        facing = 1 if normal[2] > 0 else -1
        tangent = (facing,0,0,1)
        bitangent = (0, facing*normal[2], -facing*normal[1])
        uv = [(0,0),(1,0),(1,1),(0,1)]
        center = [*xy,z]
        xyz = [[center[k]+tangent[k]*(2*u-1)*radii[0]+bitangent[k]*(2*v-1)*radii[1]
                for k in range(3)] for u,v in uv]
        attributes = dict(POSITION=accessor(xyz,3), NORMAL=accessor([normal]*4,3), TEXCOORD_0=accessor(uv,2),
                          TANGENT=accessor([tangent]*4,4))
        indices = accessor([(v,) for v in (0,1,2,0,2,3)],1)
        model["meshes"].append(dict(name=name, primitives=[dict(attributes=attributes, indices=indices,
                                                                material=index, mode=4)]))
        model["materials"].append(dict(name=name, doubleSided=False, emissiveFactor=[0,0,0],
            pbrMetallicRoughness=dict(baseColorFactor=[base,base,base,1], metallicFactor=metal,
                                       roughnessFactor=roughness)))
        model["nodes"].append(dict(name=name, mesh=index))
        model["scenes"][0]["nodes"].append(index)
        rows.append(dict(index=index, name=name, mesh=index, node=index, expectedVersion=2, mode=None,
                         center=center, radii=[*radii,0], shape="flat", normal=list(normal),
                         vertexCount=4, triangleCount=2))

    panel("MirrorReceiver", scene.RECEIVERS["mirror"], 0, (0.105,0.105), 0.94, 1.0, 0.045)
    panel("MatteReceiver", scene.RECEIVERS["matte"], 0, (0.105,0.105), 0.78, 0.0, 0.80)
    panel("BlackBackstop", scene.ray_at(scene.LAMP_Z), scene.LAMP_Z, BACK_SIZE, 0, 1.0, 1.0, (0,0,-1))
    panel("WhiteInterface", scene.ray_at(scene.STOP_Z), scene.STOP_Z, HALF_SIZE, 1.0, 0, 0.8, NORMAL)
    if TAU[variant]:
        model["materials"][15]["extensions"] = {
            "KHR_materials_transmission": dict(transmissionFactor=TAU[variant]),
            "KHR_materials_ior": dict(ior=1.5)}
    model["buffers"][0]["byteLength"] = len(data)
    files["source/"+GLTF], files["source/"+BIN] = encoded(model), bytes(data)
    doc = dict(schema=SCHEMA, variant=variant, transmission=TAU[variant], units="metres", up="+Y", front="+Z",
               parentSha256=parent, model="source/"+GLTF, profile="transport.profile", controlVersion=2,
               files={name:sha(raw) for name,raw in files.items()}, materials=rows, camera=scene.lab.CAMERA,
               regions=REGIONS, geometry=geometry(), limits=LIMITS)
    return doc, files


def create(source, variant, output):
    doc, files = build(source, variant)
    output.mkdir(parents=True, exist_ok=False)
    (output/"source").mkdir()
    for path, raw in {**files, "fixture.json":encoded(doc)}.items():
        with (output/path).open("xb") as stream:
            stream.write(raw)
    return doc


def check_panel(blob, i, material):
    """Exact V2 encoding for the four additional, texture-free panel slots."""
    def string(text):
        return struct.pack("<I", len(text)) + text.encode("ascii")

    pbr = material["pbrMetallicRoughness"]
    tau = material.get("extensions", {}).get("KHR_materials_transmission", {}).get("transmissionFactor", 0)
    thin = tau > 0
    model, blend, shadow, phase = (3,2,2,1) if thin else (0,0,3,0)
    features = int(thin) << 34
    payload = string("RVX_MATERIAL_ARTIFACT_WRITER_ABI_V2") + string(f"{GLTF}#material_{i}")
    payload += struct.pack("<6BiQ", 0,model,blend,0,shadow,phase,0,features)
    payload += string("thin-transmission-v2" if thin else "standard-lit-v2")
    payload += struct.pack("<QQ", LAYOUT[2], (model << 56) | (blend << 48) | features)
    payload += struct.pack("<19fIBfBB14fI", *pbr["baseColorFactor"],pbr["metallicFactor"],pbr["roughnessFactor"],
                           1,1, 0,0,0,1, 1,1,1,1, 0,0,1,0,blend,0.5,0,0,4,0.5,0,0,0.5,0.5,0.5,
                           tau,1.5,0,1,1,1,0,0)
    payload += hashlib.sha256(bytes(4)).digest()
    header = b"RVX_MATERIAL_ARTIFACT_V2" + struct.pack("<IQ", 2, len(payload))
    require(blob == header + hashlib.sha256(payload).digest() + payload, f"Wrong interface panel {i}")
    return thin


def validate_package(doc, root, package, model_fields):
    """Bind this extension to its exact parent, generated streams and cooked inventory."""
    expected, inputs = build(scene.lab.HOME/"surface-fixture", doc["variant"])
    require(encoded(doc) == encoded(expected) and scene.lab.inventory(root) ==
            {**expected["files"], "fixture.json":sha(encoded(expected))}, "Interface source changed")
    lines = (package/MANIFEST).read_text(encoding="ascii").splitlines()
    require(lines[0] == "RVX_COOK_MANIFEST_V2" and lines[-1] == "RVX_COOK_MANIFEST_END", "Cook manifest framing")
    receipt = fields(lines[1:-1])
    entry = {k[8:]:v for k,v in receipt.items() if k.startswith("entry.0.")}
    require(receipt["entryCount"] == receipt["successCount"] == entry["success"] == "1" and
            receipt["failureCount"] == entry["warningCount"] == "0" and entry["source"] == GLTF and
            entry["output"] == MODEL and entry["source.sha256"] == sha(inputs["source/"+GLTF]) and
            entry["sourceDependencyCount"] == "1" and entry["sourceDependency.0.path"] == BIN and
            entry["sourceDependency.0.sha256"] == sha(inputs["source/"+BIN]), "Unbound interface cook")
    paths = [MODEL,*sorted([MESH,*(f"SurfaceTransport.rvdeps/material_{i}.rvmat" for i in range(16))])]
    inventory = scene.lab.inventory(package)
    require(set(inventory) == {MANIFEST,*paths}, "Unexpected package inventory")
    for kind, names in (("artifact",paths),("dependency",paths[1:])):
        require(entry[kind+"Count"] == str(len(names)), "Wrong package population")
        for i, name in enumerate(names):
            key = f"{kind}.{i}."
            require(entry[key+"path"] == name and entry[key+"sha256"] == inventory[name] and
                    entry[key+"byteCount"] == str((package/name).stat().st_size), f"Wrong cook identity {name}")
    for i, row in enumerate(doc["materials"]):
        key = f"node.{i+1}."
        require(model_fields[key+"name"] == row["name"].encode().hex() and
                model_fields[key+"meshIndex"] == model_fields[key+"meshIndex.0"] ==
                model_fields[key+"material.0"] == str(i) and model_fields[key+"materialCount"] == "1",
                f"Interface node mapping {i}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="command", required=True)
    cli = sub.add_parser("create")
    cli.add_argument("--source", type=Path, required=True)
    cli.add_argument("--output", type=Path, required=True)
    cli.add_argument("--variant", choices=TAU, required=True)
    args = parser.parse_args()
    create(args.source,args.variant,args.output)
