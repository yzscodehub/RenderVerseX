"""Create a self-contained glTF and optional RVXCook transport profile in a fresh directory."""
import argparse
import hashlib
import json
import math
from pathlib import Path
import struct


MODEL = "SurfaceTransport"
SPHERE = (0.09, 0.09, 0.09)
GLASS_MM = (5, 10, 20, 40)


def samples():
    # Geometry, optical material and transport selection stay independent.
    # Without the profile even the volume controls take the existing V2 route.
    def sample(name, rgb, roughness, *, radii=SPHERE, metal=0.0, extensions=None,
               mode=None, fields=None, panel=False, two_sided=False):
        material = dict(name=name, doubleSided=two_sided, pbrMetallicRoughness=dict(
            baseColorFactor=[*rgb, 1.0], metallicFactor=metal, roughnessFactor=roughness))
        if extensions:
            material["extensions"] = extensions
        return material, radii, panel, mode, fields or {}

    lacquer = (0.48, 0.05, 0.025)
    yield sample("Base", lacquer, 0.42)
    yield sample("Clearcoat", lacquer, 0.42, extensions={
        "KHR_materials_clearcoat": dict(clearcoatFactor=0.95, clearcoatRoughnessFactor=0.11)})
    glass = {"KHR_materials_transmission": dict(transmissionFactor=1.0),
             "KHR_materials_ior": dict(ior=1.5)}
    yield sample("Thin", (1, 1, 1), 0.08, radii=(0.09, 0.09, 0.0005), extensions=glass, panel=True)
    yield sample("Anisotropy", (0.83, 0.52, 0.24), 0.32, metal=1.0, mode="anisotropy",
                 fields=dict(anisotropyStrength=0.8, anisotropyRotation=0.0))
    yield sample("Cloth", (0.045, 0.09, 0.24), 0.7, mode="sheen",
                 fields=dict(sheenColor=(0.35, 0.57, 0.92), sheenRoughness=0.38))
    yield sample("Leaf", (0.055, 0.29, 0.045), 0.63, radii=(0.073, 0.098, 0.011),
                 two_sided=True, mode="leaf", fields=dict(leafColor=(0.21, 0.8, 0.08), leafWeight=0.63))
    yield sample("Subsurface", (0.83, 0.37, 0.21), 0.49, mode="subsurface",
                 fields=dict(meanFreePathMeters=(0.005, 0.0025, 0.0012), subsurfaceWeight=0.72))
    yield sample("Fiber", (0.25, 0.075, 0.035), 0.4, radii=(0.067, 0.099, 0.067), mode="fiber",
                 fields=dict(fiberAbsorption=(1000, 4800, 9000), longitudinalRoughness=0.19,
                             azimuthalRoughness=0.59))
    for mm in GLASS_MM:
        depth = mm / 1000
        volume = dict(thicknessFactor=depth, attenuationDistance=0.025, attenuationColor=[0.18, 0.68, 0.95])
        yield sample(f"Glass{mm:02d}mm", (1, 1, 1), 0.08, radii=(0.09, 0.09, depth / 2),
                     extensions={**glass, "KHR_materials_volume": volume}, mode="solid", panel=True)


def normalize(v):
    length = math.hypot(*v)
    return tuple(x / length for x in v)


def ellipsoid(radii, vertical):
    """Smooth ellipsoid with split UV seam and one tangent per polar wedge."""
    meridians, bands = 64, 32
    vertices, indices = [], []

    def vertex(u, v):
        lon, lat = math.tau * (u - 0.5), math.pi * (v - 0.5)
        # Exact cardinal zeros ensure the welded surface has no numerical seam.
        s, c, h, r = (0.0 if abs(a) < 1e-14 else a for a in
                      (math.sin(lon), math.cos(lon), math.sin(lat), math.cos(lat)))
        direction, tangent = (s*r, h, c*r), (c, 0, -s)
        if vertical:
            direction, tangent = (-h, s*r, c*r), (0, c, -s)
        position = tuple(x*a for x, a in zip(direction, radii))
        normal = normalize(tuple(x/a for x, a in zip(direction, radii)))
        axis = normalize(tuple(x*a for x, a in zip(tangent, radii)))
        vertices.append((position, normal, (u, v), (*axis, 1.0)))
        return len(vertices) - 1

    rings = [[vertex(i/meridians, j/bands) for i in range(meridians + 1)] for j in range(1, bands)]
    for i in range(meridians):
        mid = (i + 0.5) / meridians
        indices.extend((vertex(mid, 0), rings[0][i+1], rings[0][i]))
        for lower, upper in zip(rings, rings[1:]):
            a, b, c, d = lower[i], lower[i+1], upper[i+1], upper[i]
            indices.extend((a, b, c, a, c, d))
        indices.extend((rings[-1][i], rings[-1][i+1], vertex(mid, 1)))
    return vertices, indices


def slab(radii):
    """Flat-shaded six-face solid with per-face UVs and outward winding."""
    vertices, indices = [], []
    for axis in range(3):
        u, v = (axis + 1) % 3, (axis + 2) % 3
        for sign in (-1, 1):
            first = len(vertices)
            n = tuple(sign if i == axis else 0 for i in range(3))
            t = tuple(sign if i == u else 0 for i in range(3))
            for a, b in ((0, 0), (1, 0), (1, 1), (0, 1)):
                pos = [0.0] * 3
                pos[axis], pos[u], pos[v] = sign*radii[axis], sign*(2*a-1)*radii[u], (2*b-1)*radii[v]
                vertices.append((pos, n, (a, b), (*t, 1.0)))
            indices.extend(first+i for i in (0, 1, 2, 0, 2, 3))
    return vertices, indices


def profile_lines(name, mode, fields):
    key = f"model.material.{name}.transport"
    yield f"{key}={mode}"
    for field, value in fields.items():
        if isinstance(value, tuple):
            for channel, x in zip(("red", "green", "blue"), value, strict=True):
                yield f"{key}.{field}.{channel}={x}"
        else:
            yield f"{key}.{field}={value}"


def encoded(value):
    return (json.dumps(value, indent=2, ensure_ascii=True, allow_nan=False) + "\n").encode("ascii")


def generate(output):
    output = Path(output)
    output.mkdir(parents=True, exist_ok=False)
    source = output / "source"
    source.mkdir()
    data = bytearray()
    scene = dict(asset=dict(version="2.0", generator="RVX Surface Transport"), scene=0,
                 scenes=[dict(nodes=[])], nodes=[], meshes=[], materials=[], bufferViews=[], accessors=[])
    profile = ["RVX_COOK_PROFILE_V1"]
    rows = []

    def accessor(values, width, *, position=False):
        indexed = width == 1
        packer = struct.Struct(f"<{width}{'I' if indexed else 'f'}")
        start = len(data)
        for value in values:
            data.extend(packer.pack(*value))
        view = len(scene["bufferViews"])
        scene["bufferViews"].append(dict(buffer=0, byteOffset=start, byteLength=len(data)-start,
                                         target=34963 if indexed else 34962))
        record = dict(bufferView=view, componentType=5125 if indexed else 5126, count=len(values),
                      type="SCALAR" if indexed else f"VEC{width}")
        if position:
            # Bounds describe the actual serialized f32 positions.
            columns = list(zip(*packer.iter_unpack(data[start:])))
            record.update(min=list(map(min, columns)), max=list(map(max, columns)))
        scene["accessors"].append(record)
        return len(scene["accessors"]) - 1

    for index, (material, radii, panel, mode, fields) in enumerate(samples()):
        name = material["name"]
        center = ((index % 4 * 2 - 3) * 0.12, (1 - index // 4) * 0.24, 0.0)
        vertical = mode == "fiber"
        vertices, indices = slab(radii) if panel else ellipsoid(radii, vertical)
        xyz, normals, uv, tangents = zip(*vertices)
        world = [tuple(x+c for x, c in zip(p, center)) for p in xyz]
        attributes = dict(POSITION=accessor(world, 3, position=True), NORMAL=accessor(normals, 3),
                          TEXCOORD_0=accessor(uv, 2), TANGENT=accessor(tangents, 4))
        primitive = dict(attributes=attributes, indices=accessor([(i,) for i in indices], 1), material=index, mode=4)
        scene["materials"].append(material)
        scene["meshes"].append(dict(name=name, primitives=[primitive]))
        scene["nodes"].append(dict(name=name, mesh=index))
        scene["scenes"][0]["nodes"].append(index)
        if mode:
            profile.extend(profile_lines(name, mode, fields))
        rows.append(dict(index=index, name=name, mesh=index, node=index, mode=mode, parameters=fields,
                         expectedVersion=3 if mode else 2, center=center, radii=radii,
                         shape="slab" if panel else "sphere" if radii == SPHERE else "ellipsoid",
                         vertexCount=len(vertices), triangleCount=len(indices)//3,
                         frontTangent=[0, 1, 0] if vertical else [1, 0, 0],
                         ray=dict(origin=[center[0], center[1], 0.5], direction=[0, 0, -1],
                                  entry=0.5-radii[2], exit=0.5+radii[2], pathLength=2*radii[2])))
    scene["extensionsUsed"] = sorted({k for mat in scene["materials"] for k in mat.get("extensions", {})})
    scene["buffers"] = [dict(uri=MODEL+".bin", byteLength=len(data))]
    files = {source/(MODEL+".gltf"): encoded(scene), source/(MODEL+".bin"): data,
             output/"transport.profile": ("\n".join(profile)+"\n").encode("ascii")}
    hashes = {}
    for path, content in files.items():
        with path.open("xb") as stream:
            stream.write(content)
        hashes[path.relative_to(output).as_posix()] = hashlib.sha256(content).hexdigest()
    manifest = dict(schema="RVX.SurfaceTransport.Fixture.v1", units="metres", up="+Y", front="+Z",
                    model=f"source/{MODEL}.gltf", profile="transport.profile", controlVersion=2,
                    files=hashes, materials=rows)
    with (output/"fixture.json").open("xb") as stream:
        stream.write(encoded(manifest))
    return manifest


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    receipt = generate(parser.parse_args().output)
    print(receipt["model"], len(receipt["materials"]), "materials", receipt["files"])
