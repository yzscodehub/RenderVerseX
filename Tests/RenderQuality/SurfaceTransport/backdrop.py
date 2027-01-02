"""Append a finite checker target and a mirrored instance to the optical fixture."""
import argparse
from itertools import product
import json
import math
from pathlib import Path
import struct

from check_products import BIN, GLTF, fixture_inputs, require, sha
from material_fixture import encoded


WIDTH, HEIGHT = 2560, 1440
EYE_Z, FOV = 1.05, 45.0
FOCAL = HEIGHT / (2 * math.tan(math.radians(FOV / 2)))
LEFT, BOTTOM, PLANE = -0.9, -0.444, -0.21
DX, DY = 0.01, 0.025
COLS, ROWS = 180, 12
SHARED = 10
INSTANCE = 14


def project(point):
    """Pixel coordinates from the upper left, with pixel centres at i+0.5."""
    x, y, z = point
    require(z < EYE_Z, "Vertex reaches the camera plane")
    return [WIDTH / 2 + FOCAL * x / (EYE_Z - z), HEIGHT / 2 - FOCAL * y / (EYE_Z - z)]


def append_checker(scene, data, rows):
    def accessor(values, width):
        fmt = struct.Struct("<" + str(width) + ("I" if width == 1 else "f"))
        start = len(data)
        for value in values:
            data.extend(fmt.pack(*value))
        view = len(scene["bufferViews"])
        scene["bufferViews"].append(dict(buffer=0, byteOffset=start, byteLength=len(data)-start,
                                         target=34963 if width == 1 else 34962))
        entry = dict(bufferView=view, componentType=5125 if width == 1 else 5126,
                     count=len(values), type="SCALAR" if width == 1 else f"VEC{width}")
        if width == 3:
            columns = list(zip(*fmt.iter_unpack(data[start:])))
            entry.update(min=list(map(min, columns)), max=list(map(max, columns)))
        scene["accessors"].append(entry)
        return len(scene["accessors"]) - 1

    # One opaque primitive per shade. Shared boundaries have identical f32
    # positions, so no overlay, depth bias or texture filtering is involved.
    for parity, (name, level) in enumerate((("CheckInk", 0.003), ("CheckLight", 0.92))):
        index = len(scene["materials"])
        positions, uv, indices = [], [], []
        for y in range(ROWS):
            for x in range((parity + y) % 2, COLS, 2):
                first = len(positions)
                for u, v in ((0, 0), (1, 0), (1, 1), (0, 1)):
                    positions.append((LEFT + (x+u)*DX, BOTTOM + (y+v)*DY, PLANE))
                    uv.append((u, v))
                indices.extend((first+i,) for i in (0, 1, 2, 0, 2, 3))
        attributes = dict(POSITION=accessor(positions, 3), NORMAL=accessor([(0, 0, 1)]*len(uv), 3),
                          TEXCOORD_0=accessor(uv, 2), TANGENT=accessor([(1, 0, 0, 1)]*len(uv), 4))
        primitive = dict(attributes=attributes, indices=accessor(indices, 1), material=index, mode=4)
        scene["materials"].append(dict(name=name, doubleSided=False, emissiveFactor=[level]*3,
            pbrMetallicRoughness=dict(baseColorFactor=[level]*3+[1.0], metallicFactor=0.0, roughnessFactor=1.0)))
        scene["meshes"].append(dict(name=name, primitives=[primitive]))
        scene["nodes"].append(dict(name=name, mesh=index))
        scene["scenes"][0]["nodes"].append(index)
        rows.append(dict(index=index, name=name, mesh=index, node=index, mode=None, parameters={},
                         expectedVersion=2, center=[LEFT+COLS*DX/2, BOTTOM+ROWS*DY/2, PLANE],
                         radii=[COLS*DX/2, ROWS*DY/2, 0], shape="checker", parity=parity,
                         vertexCount=len(positions), triangleCount=len(indices)//3, frontTangent=[1, 0, 0],
                         ray=dict(origin=[LEFT+(parity+0.5)*DX, BOTTOM+0.5*DY, 0.5],
                                  direction=[0, 0, -1], entry=0.5-PLANE, exit=0.5-PLANE, pathLength=0)))


def measure(scene, data, node_id):
    node = scene["nodes"][node_id]
    primitive, = scene["meshes"][node["mesh"]]["primitives"]
    pos = scene["accessors"][primitive["attributes"]["POSITION"]]
    view = scene["bufferViews"][pos["bufferView"]]
    start = view["byteOffset"]
    points = tuple(struct.iter_unpack("<3f", data[start:start+view["byteLength"]]))
    require(len(points) == pos["count"] and pos["type"] == "VEC3" and pos["componentType"] == 5126,
            "Unsupported fixture position stream")
    scale = node.get("scale", [1]*3)
    translation = node.get("translation", [0]*3)
    world = [[s*x+t for s, x, t in zip(scale, p, translation, strict=True)] for p in points]
    bounds = list(zip(*world))
    low, high = list(map(min, bounds)), list(map(max, bounds))
    projected = list(zip(*(project(p) for p in product(*zip(low, high)))))
    rect = [*map(min, projected), *map(max, projected)]
    require(0 < rect[0] < rect[2] < WIDTH and 0 < rect[1] < rect[3] < HEIGHT, "Clipped fixture node")
    return dict(node=node_id, mesh=node["mesh"], material=primitive["material"], name=node["name"],
                minimum=low, maximum=high, screenRectPixels=rect)


def cell(point):
    col, row = (point[0]-LEFT)/DX, (point[1]-BOTTOM)/DY
    require(0 <= col < COLS and 0 <= row < ROWS, "Comparison ray misses the checker")
    margin = min(abs(col-round(col))*DX, abs(row-round(row))*DY)
    return dict(point=point, pixel=project(point), material=12+(math.floor(col)+math.floor(row)) % 2,
                edgeClearancePixels=margin*FOCAL/(EYE_Z-PLANE))


def comparison(box, ior):
    low, high = box["minimum"], box["maximum"]
    center = [(a+b)/2 for a, b in zip(low, high)]
    size = [b-a for a, b in zip(low, high)]
    spans = []
    for axis in range(3):
        a, b = center.copy(), center.copy()
        a[axis], b[axis] = low[axis], high[axis]
        spans.append(math.dist(project(a), project(b)))
    front = project([*center[:2], high[2]])

    def ray(x, y):
        # Parallel faces: Snell's law at the entry, original direction after exit.
        incident = [(x-WIDTH/2)/FOCAL, (HEIGHT/2-y)/FOCAL, -1.0]
        length = math.hypot(*incident)
        inside_xy = [v / (length*ior) for v in incident[:2]]
        inside_z = -math.sqrt(1-sum(v*v for v in inside_xy))
        path = size[2] / -inside_z
        entry = [v*(EYE_Z-high[2]) for v in incident[:2]] + [high[2]]
        exit_point = [entry[i]+path*inside_xy[i] for i in range(2)] + [low[2]]
        require(all(low[i] < p[i] < high[i] for p in (entry, exit_point) for i in range(2)),
                "Comparison ray exits through a side")
        straight = cell([v*(EYE_Z-PLANE) for v in incident[:2]] + [PLANE])
        bent = cell([exit_point[i]+incident[i]*(low[2]-PLANE) for i in range(2)] + [PLANE])
        return dict(pixelCenter=[x, y], entry=entry, exit=exit_point, pathMeters=path,
                    straight=straight, refracted=bent,
                    shiftPixels=[b-a for a, b in zip(straight["pixel"], bent["pixel"])])

    # A second, nearby pixel crosses a shade boundary. Report the clearance
    # because subpixel changes need not produce a full checker colour change.
    candidates = (ray(math.floor(front[0])+i+0.5, math.floor(front[1])+j+0.5)
                  for i, j in product(range(-20, 21), repeat=2))
    cross = [r for r in candidates if r["straight"]["material"] != r["refracted"]["material"]]
    require(cross, "No contrasting comparison point")
    best = max(cross, key=lambda r: min(r[k]["edgeClearancePixels"] for k in ("straight", "refracted")))
    return dict(**box, axisLengthsMeters=size, projectedAxisLengthsPixels=spans, ior=ior,
                centerRay=ray(*front), comparisonRay=best)


def generate(source, output):
    source, output = Path(source), Path(output)
    rows, scene, files, source_hash = fixture_inputs(source)
    data = bytearray(files["source/"+BIN])
    append_checker(scene, data, rows)
    instance = dict(name="Glass20mmMirroredZ3", mesh=SHARED, translation=[0.72, 0, 0], scale=[-1, 1, 3])
    scene["nodes"].append(instance)
    scene["scenes"][0]["nodes"].append(INSTANCE)
    scene["buffers"][0]["byteLength"] = len(data)
    objects = [measure(scene, data, i) for i in range(len(scene["nodes"]))]
    foreground = objects[:12]+[objects[INSTANCE]]
    for i, obj in enumerate(foreground):
        x0, y0, x1, y1 = obj["screenRectPixels"]
        for other in foreground[:i]:
            a, b, c, d = other["screenRectPixels"]
            require(x1 < a or c < x0 or y1 < b or d < y0, "Overlapping foreground objects")
    glass = []
    for obj in objects[8:12]+[objects[INSTANCE]]:
        require(obj["mesh"] == obj["material"] and PLANE < obj["minimum"][2], "Wrong glass binding")
        ext = scene["materials"][obj["material"]]["extensions"]
        glass.append(comparison(obj, ext["KHR_materials_ior"]["ior"]))
    manifest = json.loads((source/"fixture.json").read_bytes())
    manifest.update(materials=rows, parentFixtureSha256=source_hash,
        camera=dict(eye=[0, 0, EYE_Z], target=[0, 0, 0], up=[0, 1, 0], verticalFovDegrees=FOV,
                    viewport=[WIDTH, HEIGHT], pixelOrigin="top-left"),
        backdrop=dict(minimum=[LEFT, BOTTOM, PLANE], maximum=[LEFT+DX*COLS, BOTTOM+DY*ROWS, PLANE],
                      cellSize=[DX, DY], grid=[COLS, ROWS], nodes=[12, 13], normal=[0, 0, 1]),
        instance=dict(**instance, node=INSTANCE, material=SHARED, mirrored=True),
        nodes=objects, glass=glass)
    files["source/"+GLTF], files["source/"+BIN] = encoded(scene), bytes(data)
    manifest["files"] = {name:sha(blob) for name, blob in files.items()}
    require(sha((source/"fixture.json").read_bytes()) == source_hash, "Parent fixture changed")
    output.mkdir(parents=True, exist_ok=False)
    (output/"source").mkdir()
    for name, blob in {**files, "fixture.json":encoded(manifest)}.items():
        with (output/name).open("xb") as stream:
            stream.write(blob)
    return manifest


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    result = generate(args.source, args.output)
    print(result["model"], len(result["materials"]), "materials,", len(result["nodes"]), "nodes")
