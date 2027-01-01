"""A second optical fixture, with a nearer, finer checker and three thin slabs."""
import importlib.util
import json
from pathlib import Path
import argparse

from check_products import BIN, GLTF, fixture_inputs, require, sha
from material_fixture import encoded


def near_board():
    # The first fixture fixes its board dimensions at module scope. Reuse its
    # packing and projection code in a private module, leaving that fixture intact.
    spec = importlib.util.spec_from_file_location("_near_board", Path(__file__).with_name("backdrop.py"))
    board = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(board)
    board.LEFT, board.BOTTOM, board.PLANE = -0.432, -0.23, 0.46
    board.DX, board.DY = 0.004, 0.005
    board.COLS, board.ROWS = 216, 34
    return board


def generate(source, output):
    source, output = Path(source), Path(output)
    rows, scene, files, source_hash = fixture_inputs(source)
    manifest = json.loads((source/"fixture.json").read_bytes())
    require(manifest["front"] == "+Z" and manifest["up"] == "+Y", "Unexpected input basis")
    board = near_board()
    data = bytearray(files["source/"+BIN])
    board.append_checker(scene, data, rows)
    scene["buffers"][0]["byteLength"] = len(data)
    # The original positions already contain a translation. Move those four
    # controls to the ends of the two upper rows, clear of the foreground board.
    for index, (x, y) in enumerate(((-0.60, 0.24), (0.60, 0.24), (-0.60, 0.0), (0.60, 0.0)), 8):
        cx, cy, _ = rows[index]["center"]
        scene["nodes"][index]["translation"] = [x-cx, y-cy, 0.0]
    instances = []
    for mesh, x in enumerate((0.32, 0.22, 0.12), 8):
        scale = 0.07/0.18
        cx, cy, _ = rows[mesh]["center"]
        node = dict(name="Near"+rows[mesh]["name"], mesh=mesh, scale=[scale, scale, 1.0],
                    translation=[x-scale*cx, -0.15-scale*cy, 0.51])
        index = len(scene["nodes"])
        scene["nodes"].append(node)
        scene["scenes"][0]["nodes"].append(index)
        instances.append(dict(**node, node=index, material=mesh))
    objects = [board.measure(scene, data, i) for i in range(len(scene["nodes"]))]
    foreground = objects[:12]+objects[14:]
    left, top, right, bottom = objects[12]["screenRectPixels"]
    for i, obj in enumerate(foreground):
        x0, y0, x1, y1 = obj["screenRectPixels"]
        for prior in foreground[:i]:
            a, b, c, d = prior["screenRectPixels"]
            require(x1 < a or c < x0 or y1 < b or d < y0, "Foreground overlap")
        if obj["node"] < 12:
            require(y1 < top, "Board obscures an original control")
        else:
            require(left < x0 < x1 < right and top < y0 < y1 < bottom and
                    obj["minimum"][2] > board.PLANE, "Missing finite backing")
    glass = [board.comparison(obj, scene["materials"][obj["material"]]["extensions"]["KHR_materials_ior"]["ior"])
             for obj in objects[14:]]
    files["source/"+GLTF], files["source/"+BIN] = encoded(scene), bytes(data)
    manifest.update(materials=rows, parentFixtureSha256=source_hash,
        camera=dict(eye=[0, 0, board.EYE_Z], target=[0, 0, 0], up=[0, 1, 0], verticalFovDegrees=board.FOV,
                    viewport=[board.WIDTH, board.HEIGHT], pixelOrigin="top-left"),
        backdrop=dict(minimum=[board.LEFT, board.BOTTOM, board.PLANE],
                      maximum=[board.LEFT+board.DX*board.COLS, board.BOTTOM+board.DY*board.ROWS, board.PLANE],
                      cellSize=[board.DX, board.DY], grid=[board.COLS, board.ROWS], nodes=[12, 13], normal=[0, 0, 1]),
        instances=instances, nodes=objects, glass=glass,
        coordinates="Material rows describe the original mesh-local controls. Nodes and glass use world metres.",
        files={name:sha(blob) for name, blob in files.items()})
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
