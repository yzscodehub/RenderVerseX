"""CPU-only diffuse irradiance bake. Run in Blender 5.1 with --background --factory-startup.

Example: blender -b -t 1 --python-exit-code 1 -P Scripts/Assets/bake_room_irradiance.py
         -- --output build/room.rvxprobes
"""
import argparse
import hashlib
from io import BytesIO
import json
import math
from pathlib import Path
import struct
import sys
import tempfile

import numpy as np

ROOT = Path(__file__).resolve().parents[2]
DEFAULT_ROOM = ROOT / "assets/models/grey-white-room"
AXES = np.repeat(np.eye(3), 2, axis=0) * np.tile([1, -1], 3)[:, None]
LIMIT = 32.0
EPSILON = 0.0002
CLEARANCE = 0.025
CONE_EXPONENT = 16
DEFAULT_GRID = (15, 9, 11)
# Halfway through the 10 cm clearance below the sofa. Placing the first
# layer against its underside invalidates all eight corners of some cells.
DEFAULT_FIRST = (.09375, .046875, -3.53125)
DEFAULT_STEP = (.3515625, .3359375, .34375)


def digest(blob):
    return hashlib.sha256(blob).hexdigest()


def verified_inputs(root):
    """Retain the exact bytes covered by the acquisition and output receipts."""
    manifest = (root / "acquisition.json").read_bytes()
    receipt = json.loads(manifest.decode("utf-8-sig"))
    records = {r["path"]: r for r in receipt["files"]}
    if len(records) != len(receipt["files"]):
        raise ValueError("Ambiguous acquisition paths")
    inputs = []
    blobs = {}
    for name in ("living_room_extended.gltf", "living_room.bin", "Sky19.pfm", "LICENSE.txt"):
        path = (root / name).resolve(strict=True)
        if not path.is_relative_to(root.resolve()):
            raise ValueError("Input outside acquisition root")
        data = path.read_bytes()
        sha = digest(data)
        if sha != records[name]["sha256"] or len(data) != records[name]["byteCount"]:
            raise ValueError(f"Acquired bytes changed: {name}")
        blobs[name] = data
        inputs.append(dict(path=name, sha256=sha, byteCount=len(data)))
    inputs.append(dict(path="acquisition.json", sha256=digest(manifest), byteCount=len(manifest)))
    return receipt, inputs, blobs


def local_matrix(node):
    if "matrix" in node:
        return np.asarray(node["matrix"], dtype=float).reshape(4, 4).T
    x, y, z, w = node.get("rotation", (0, 0, 0, 1))
    q = np.array([[1-2*(y*y+z*z), 2*(x*y-z*w), 2*(x*z+y*w)],
                  [2*(x*y+z*w), 1-2*(x*x+z*z), 2*(y*z-x*w)],
                  [2*(x*z-y*w), 2*(y*z+x*w), 1-2*(x*x+y*y)]])
    result = np.eye(4)
    result[:3, :3] = q @ np.diag(node.get("scale", (1, 1, 1)))
    result[:3, 3] = node.get("translation", (0, 0, 0))
    return result


def primitives(doc, binary):
    """Yield world-space triangles from the selected static glTF scene."""
    if doc["buffers"] != [{"uri": "living_room.bin", "byteLength": len(binary)}]:
        raise ValueError("Unexpected glTF buffer layout")

    def read(index):
        a = doc["accessors"][index]
        view = doc["bufferViews"][a["bufferView"]]
        dtype = np.dtype({5121: "u1", 5123: "<u2", 5125: "<u4", 5126: "<f4"}[a["componentType"]])
        n = {"VEC3": 3, "VEC2": 2, "SCALAR": 1}[a["type"]]
        offset = view.get("byteOffset", 0) + a.get("byteOffset", 0)
        stride = view.get("byteStride", n * dtype.itemsize)
        if "sparse" in a or a.get("normalized") or view["buffer"] != 0:
            raise ValueError("Unsupported accessor")
        return np.ndarray((a["count"], n), dtype, binary, offset, (stride, dtype.itemsize))

    visited = set()

    def visit(index, parent):
        if index in visited:
            raise ValueError("Repeated or cyclic glTF node")
        visited.add(index)
        node = doc["nodes"][index]
        world = parent @ local_matrix(node)
        if "mesh" in node:
            for p in doc["meshes"][node["mesh"]]["primitives"]:
                if p.get("mode", 4) != 4 or "skin" in node or "targets" in p:
                    raise ValueError("Static indexed triangles required")
                attrs = p["attributes"]
                vertices = read(attrs["POSITION"]) @ world[:3, :3].T + world[:3, 3]
                faces = read(p["indices"]).reshape(-1, 3)
                if np.linalg.det(world[:3, :3]) < 0:
                    faces = faces[:, ::-1]
                uv = read(attrs["TEXCOORD_0"]) if "TEXCOORD_0" in attrs else None
                yield p["material"], vertices, faces, uv
        for child in node.get("children", []):
            yield from visit(child, world)

    for index in doc["scenes"][doc["scene"]]["nodes"]:
        yield from visit(index, np.eye(4))


def embedded_png(doc, binary, image_index):
    image = doc["images"][image_index]
    if image["mimeType"] != "image/png" or "uri" in image:
        raise ValueError("Expected embedded PNG")
    view = doc["bufferViews"][image["bufferView"]]
    start = view.get("byteOffset", 0)
    length = view["byteLength"]
    if view["buffer"] != 0 or start < 0 or length <= 0 or start + length > len(binary):
        raise ValueError("Image outside verified glTF buffer")
    return binary[start:start+length]


def texture(doc, binary, index, scratch):
    # OpenImageIO ships with Blender. Its PNG reader returns associated alpha.
    import OpenImageIO as oi
    tex = doc["textures"][index]
    sampler = doc["samplers"][tex["sampler"]]
    if any(sampler.get(axis, 10497) != 10497 for axis in ("wrapS", "wrapT")):
        raise ValueError("Only repeat addressing supported")
    png = embedded_png(doc, binary, tex["source"])
    with tempfile.TemporaryDirectory(dir=scratch) as temp:
        path = Path(temp) / "embedded.png"
        path.write_bytes(png)
        config = oi.ImageSpec()
        config.attribute("oiio:UnassociatedAlpha", 1)
        reader = oi.ImageInput.open(str(path), config)
        if not reader:
            raise ValueError(oi.geterror())
        try:
            pixels = reader.read_image(format=oi.FLOAT)
        finally:
            reader.close()
    color = pixels[..., :3]
    pixels[..., :3] = np.where(color <= .04045, color / 12.92, ((color + .055) / 1.055)**2.4)
    return pixels


def bilinear(image, uv, repeat=False):
    size = np.array(image.shape[1::-1])
    position = uv * size - .5
    base = np.floor(position).astype(np.int64)
    u, v = (position - base).T[..., None]
    address = (lambda a: a % size) if repeat else (lambda a: np.clip(a, 0, size-1))
    x, y = address(base).T
    xx, yy = address(base + 1).T
    return ((1-v)*((1-u)*image[y, x] + u*image[y, xx]) +
            v*((1-u)*image[yy, x] + u*image[yy, xx]))


class _VerifiedPFM:
    """Binary-only in-memory input for prepare_grey_white_room.read_pfm."""
    def __init__(self, data):
        self.data = data

    def open(self, mode):
        if mode != "rb":
            raise ValueError("Expected a binary PFM read")
        return BytesIO(self.data)


def environment(pfm, doc):
    # Reuse the same world-to-light transform and source orientation as Sky19-world.hdr.
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    try:
        from prepare_grey_white_room import equal_area_uv, read_pfm
    finally:
        sys.path.pop(0)
    light, = doc["extras"]["pbrt"]["light_sources"]
    transform = np.asarray(light["pbrt_transform"]).reshape(4, 4).T[:3, :3]
    if light["pbrt"] != "infinite" or not np.allclose(transform.T @ transform, np.eye(3)):
        raise ValueError("Expected one orthonormal infinite light")
    sky = read_pfm(_VerifiedPFM(pfm))
    return lambda directions: np.maximum(0, bilinear(sky, equal_area_uv(directions @ transform)))


class Scene:
    def __init__(self, doc, binary, scratch):
        from mathutils.bvhtree import BVHTree
        self.colors = []
        self.textures = {}
        self.masks = {}
        self.glass = set()
        for index, mat in enumerate(doc["materials"]):
            pbr = mat["pbrMetallicRoughness"]
            transmission = mat.get("extensions", {}).get("KHR_materials_transmission", {})
            if transmission.get("transmissionFactor", 0) == 1:
                self.glass.add(index)
            elif transmission.get("transmissionFactor", 0) != 0:
                raise ValueError("Partial transmission not supported")
            self.colors.append(np.asarray(pbr["baseColorFactor"][:3]) * (1-pbr["metallicFactor"]))
            if "baseColorTexture" in pbr:
                tex = pbr["baseColorTexture"]
                if tex.get("texCoord", 0) != 0:
                    raise ValueError("Expected UV0")
                self.textures[index] = texture(doc, binary, tex["index"], scratch)
            if mat.get("alphaMode") == "MASK":
                self.masks[index] = mat.get("alphaCutoff", .5)
        self.colors = np.asarray(self.colors)
        verts, triangles, uvs, materials = [], [], [], []
        offset = 0
        self.transmitted = 0
        for mat, vertices, faces, uv in primitives(doc, binary):
            if mat in self.glass:
                self.transmitted += len(faces)
                continue
            if mat in self.textures and uv is None:
                raise ValueError("Missing texture coordinates")
            verts.append(vertices)
            triangles.append(faces.astype(np.int32) + offset)
            uvs.append(uv if uv is not None else np.zeros((len(vertices), 2)))
            materials.append(np.full(len(faces), mat))
            offset += len(vertices)
        vertices = np.concatenate(verts)
        faces = np.concatenate(triangles)
        self.bvh = BVHTree.FromPolygons(vertices.tolist(), faces.tolist(), all_triangles=True)
        self.mat = np.concatenate(materials)
        self.uv = np.concatenate(uvs)[faces]
        self.xyz = vertices[faces]

    def surface(self, ids, points):
        materials = self.mat[ids]
        rgb = self.colors[materials]
        holes = np.zeros(len(ids), dtype=bool)
        for mat, image in self.textures.items():
            which = materials == mat
            if not which.any():
                continue
            faces = ids[which]
            a, b, c = self.xyz[faces].transpose(1, 0, 2)
            p = points[which] - a
            e1, e2 = b-a, c-a
            normal = np.cross(e1, e2)
            norm2 = np.maximum((normal*normal).sum(axis=1), 1e-30)
            u = (normal*np.cross(p, e2)).sum(axis=1)/norm2
            v = (normal*np.cross(e1, p)).sum(axis=1)/norm2
            weights = np.stack((1-u-v, u, v), axis=1)
            pixel = bilinear(image, (self.uv[faces]*weights[..., None]).sum(axis=1), True)
            rgb[which] *= pixel[:, :3]
            if mat in self.masks:
                holes[which] = pixel[:, 3] < self.masks[mat]
        return rgb, holes

    def cast(self, origins, directions):
        n = len(directions)
        distance = np.full(n, LIMIT)
        normals = np.zeros((n, 3))
        albedo = np.zeros((n, 3))
        pending = np.arange(n)
        advance = np.zeros(n)
        cast = self.bvh.ray_cast
        for _ in range(64):
            start = origins[pending] + directions[pending]*advance[pending, None]
            hits = [(i, index, t, normal) for i, origin, vector in
                    zip(pending.tolist(), start.tolist(), directions[pending].tolist())
                    for _, normal, index, t in [cast(origin, vector)] if index is not None]
            if not hits:
                break
            rows, ids, t, norm = zip(*hits)
            rows = np.asarray(rows)
            total = advance[rows] + t
            color, holes = self.surface(np.asarray(ids), origins[rows] + directions[rows]*total[:, None])
            solid = rows[~holes]
            normals[solid] = np.asarray(norm)[~holes]
            distance[solid] = np.minimum(total[~holes], LIMIT)
            albedo[solid] = color[~holes]
            pending = rows[holes]
            if not pending.size:
                break
            advance[pending] = total[holes] + EPSILON
        else:
            raise ValueError("Too many alpha-cutout intersections")
        return distance, normals, albedo

def sequence(count, bounces):
    """Equal-area latitude strata plus independent low-discrepancy path dimensions."""
    out = [(np.arange(count) + .5) / count]
    for base in (2, 3, 5, 7, 11, 13, 17, 19, 23)[:1 + 2*bounces]:
        digits = np.arange(count)
        values = np.zeros(count)
        scale = 1.0
        while digits.any():
            scale /= base
            digits, remainder = np.divmod(digits, base)
            values += scale * remainder
        out.append(values)
    return np.stack(out, axis=1)


def hemisphere(normals, u, v):
    """Cosine-weighted hemisphere; Lambertian BRDF*cos/pdf cancels to albedo."""
    axis = np.zeros_like(normals)
    axis[:, 0] = 1
    axis[np.abs(normals[:, 0]) > .9] = (0, 1, 0)
    tangent = np.cross(normals, axis)
    tangent /= np.linalg.norm(tangent, axis=1, keepdims=True)
    bitangent = np.cross(normals, tangent)
    phi = 2*np.pi*v[:, None]
    return (normals*np.sqrt(1-u[:, None]) +
            np.sqrt(u[:, None])*(np.cos(phi)*tangent + np.sin(phi)*bitangent))


def integrate(directions, radiance, distances, valid):
    cosines = np.maximum(directions @ AXES.T, 0)
    weights = cosines**CONE_EXPONENT
    weights /= weights.sum(axis=0)
    packed = np.zeros((8, 4))
    packed[:6, :3] = (4*np.pi / len(directions)) * (cosines.T @ radiance)
    packed[:6, 3] = distances @ weights
    packed[6:].reshape(-1)[:6] = (distances**2) @ weights
    packed[7, 2] = valid
    return packed


def probe(scene, sky, point, samples, bounces, seed):
    n = len(samples)
    rng = np.random.Generator(np.random.PCG64(seed))
    # Cranley-Patterson shifts decorrelate neighbouring probes, including the
    # position inside each latitude stratum. No camera or frame dependence.
    shift = rng.random(samples.shape[1])
    shift[0] = (shift[0]-.5) / n
    uv = (samples + shift) % 1
    y = 2*uv[:, 0]-1
    r = np.sqrt(1-y*y)
    phi = uv[:, 1]*2*np.pi
    directions = np.stack((r*np.cos(phi), y, r*np.sin(phi)), axis=1)
    origin = np.broadcast_to(point, directions.shape)
    ray = directions
    active = np.arange(n)
    throughput = np.ones_like(directions)
    radiance = np.zeros_like(directions)
    energy = np.zeros(bounces+1)
    for depth in range(bounces+1):
        distance, normals, color = scene.cast(origin, ray)
        escaped = ~np.any(normals, axis=1)
        backfaces = (normals*ray).sum(axis=1) > 0
        if depth == 0:
            first = distance
            valid = backfaces.mean() < .5 and first.min() >= CLEARANCE
            visibility = escaped.mean()
        if escaped.any():
            rows = active[escaped]
            radiance[rows] = throughput[rows] * sky(ray[escaped])
            energy[depth] = radiance[rows].sum() / (3*n)
        keep = ~escaped & np.any(color > 0, axis=1)
        if depth == bounces or not keep.any():
            break
        normals[backfaces] *= -1
        surface = normals[keep]
        origin = origin[keep] + ray[keep] * distance[keep, None] + surface*EPSILON
        active = active[keep]
        throughput[active] *= color[keep]
        ray = hemisphere(surface, uv[active, 2+2*depth], uv[active, 3+2*depth])
    return integrate(directions, radiance, first, valid), visibility, energy


def layout(grid, first, step):
    nx, ny, nz = grid
    if min(grid) < 2 or max(grid) > 64:
        raise ValueError("Each grid dimension must be in [2,64]")
    image = np.zeros((1+ny*nz, 8*nx, 4), dtype="<f2")
    image[0, 0] = (*grid, 1)
    image[0, 1, :3] = first
    image[0, 2, :3] = step
    if not np.isfinite(image[0]).all() or np.any(image[0, 2, :3] <= 0):
        raise ValueError("Invalid grid origin or spacing")
    return image


def encode(image):
    if not np.isfinite(image).all() or (image[1:] < 0).any():
        raise ValueError("Invalid probe payload")
    return struct.pack("<8sII", b"RVXIPV01", image.shape[1], image.shape[0]) + image.astype("<f2").tobytes()


def load_scene(root, scratch):
    receipt, inputs, blobs = verified_inputs(root)
    doc = json.loads(blobs["living_room_extended.gltf"])
    binary = blobs["living_room.bin"]
    sky = environment(blobs["Sky19.pfm"], doc)
    scene = Scene(doc, binary, scratch)
    return receipt, inputs, sky, scene


def bake(args):
    import bpy
    root = args.root.resolve()
    output = args.output
    if output.suffix != ".rvxprobes" or not 512 <= args.samples <= 65536:
        raise ValueError("Expected .rvxprobes output and 512..65536 directions")
    image = layout(args.grid, args.first, args.step)
    # Trace the exact half-float coordinates the shader will reconstruct.
    first, step = image[0, 1:3, :3].astype(float)
    output.parent.mkdir(parents=True, exist_ok=True)
    receipt, inputs, sky, scene = load_scene(root, output.parent)
    samples = sequence(args.samples, args.bounces)
    nx, ny, nz = args.grid
    visibility, energy = [], []
    for iz in range(nz):
        for iy in range(ny):
            for ix in range(nx):
                index = ix + nx*(iy+ny*iz)
                point = first + step*np.array([ix, iy, iz])
                packed, visible, path_energy = probe(
                    scene, sky, point, samples, args.bounces, [args.seed, index])
                image[1+iy+ny*iz, 8*ix:8*ix+8] = packed
                if packed[7, 2]:
                    visibility.append(visible)
                    energy.append(path_energy)
        print(f"Completed z slice {iz+1}/{nz}", flush=True)
    if not visibility:
        raise ValueError("No valid probes")
    data = encode(image)
    probes = image[1:].reshape(-1, 8, 4)
    valid = probes[probes[:, 7, 2] == 1].astype(float)
    rgb = valid[:, :6, :3]
    report = {
        "schema": "RVX.StaticIrradianceBake", "version": 1,
        "scene": receipt["scene"], "author": receipt["author"], "license": receipt["license"],
        "licenseUrl": "https://creativecommons.org/licenses/by/3.0/",
        "source": receipt["source"], "adaptation": receipt["adaptation"], "commit": receipt["commit"],
        "modifications": "Derived static diffuse irradiance and distance moments from mesh and sky.",
        "inputRoot": root.relative_to(ROOT).as_posix() if root.is_relative_to(ROOT) else str(root),
        "inputs": inputs,
        "tools": {"blender": bpy.app.version_string, "numpy": np.__version__,
                  "scripts": {p.name: digest(p.read_bytes()) for p in
                              (Path(__file__), Path(__file__).with_name("prepare_grey_white_room.py"))}},
        "grid": {"counts": args.grid, "firstMeters": first.tolist(), "spacingMeters": step.tolist()},
        "sampling": {"seed": args.seed, "directions": args.samples, "diffuseBounces": args.bounces,
                     "method": "Stratified equal-area sphere and shifted Halton cosine hemispheres",
                     "environment": "Sky19 PFM, PBRT equal-area map and original light transform",
                     "irradiance": "Integral of incoming radiance times clamped cosine, without 1/pi",
                     "axes": ["+X", "-X", "+Y", "-Y", "+Z", "-Z"],
                     "distanceCosineExponent": CONE_EXPONENT, "distanceLimitMeters": LIMIT,
                     "invalidIfBackfaceFractionAtLeast": .5, "minClearanceMeters": CLEARANCE,
                     "rayOffsetMeters": EPSILON,
                     "surface": "Linear base color times (1-metallic), geometric normals, bilinear UV0, alpha masks",
                     "limitations": "Straight-through glass, no Fresnel, glossy paths or refraction"},
        "statistics": {"opaqueAndMaskedTriangles": len(scene.mat), "transmittedTriangles": scene.transmitted,
                       "valid": len(valid), "invalid": len(probes)-len(valid),
                       "meanSkyVisibility": float(np.mean(visibility)),
                       "meanRadianceByBounce": np.mean(energy, axis=0).tolist(),
                       "meanIrradianceByAxisRGB": rgb.mean(axis=0).tolist(),
                       "maxIrradiance": float(rgb.max())},
        "output": {"path": output.name, "width": image.shape[1], "height": image.shape[0],
                   "sha256": digest(data), "byteCount": len(data)}
    }
    output.write_bytes(data)
    output.with_suffix(".json").write_text(json.dumps(report, indent=2, allow_nan=False)+"\n", encoding="utf-8")
    print(json.dumps(report["statistics"]))


if __name__ == "__main__":
    sys.dont_write_bytecode = True
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=DEFAULT_ROOM)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--grid", type=int, nargs=3, default=DEFAULT_GRID)
    parser.add_argument("--first", type=float, nargs=3, default=DEFAULT_FIRST)
    parser.add_argument("--step", type=float, nargs=3, default=DEFAULT_STEP)
    parser.add_argument("--samples", type=int, default=2048)
    parser.add_argument("--bounces", type=int, choices=range(1, 5), default=2)
    parser.add_argument("--seed", type=int, default=2603)
    bake(parser.parse_args(sys.argv[sys.argv.index("--")+1:]))
