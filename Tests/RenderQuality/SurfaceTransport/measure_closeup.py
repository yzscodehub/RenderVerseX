"""Score the three near occurrences with the original refraction decision rule."""
import argparse
import math
from pathlib import Path
import struct

import numpy as np

import measure_refraction as original
from measure_refraction import EYE, FOCAL, H, RULE, W, assess, check_lab, correlation, lab, slopes
from stage_lab import read, require, sha


# Independent layout prescription, in metres. The first experiment's pixel
# thresholds, bare control rectangle, signal and decision function do not change.
LEFT, BOTTOM, PLANE = -0.432, -0.23, 0.46
CELL_X, CELL_Y = 0.004, 0.005
COLS, ROWS = 216, 34
TRIALS = ((14, 8, 5, 0.32), (15, 9, 10, 0.22), (16, 10, 20, 0.12))


def geometry(root):
    doc = read(root/"fixture.json")
    require(doc["camera"] == dict(eye=[0, 0, EYE], target=[0, 0, 0], up=[0, 1, 0],
            verticalFovDegrees=45.0, viewport=[W, H], pixelOrigin="top-left"), "Wrong camera")
    paths = ("source/SurfaceTransport.gltf", "source/SurfaceTransport.bin", "transport.profile")
    require(doc["files"] == {name:sha(root/name) for name in paths}, "Changed fixture input")
    scene, blob = read(root/paths[0]), (root/paths[1]).read_bytes()
    require(scene["scene"] == 0 and scene["scenes"] == [dict(nodes=list(range(17)))] and
            len(scene["meshes"]) == len(scene["materials"]) == 14 and len(scene["nodes"]) == 17 and
            scene["buffers"] == [dict(uri="SurfaceTransport.bin", byteLength=len(blob))],
            "Wrong near scene inventory")

    def stream(index, fmt, shape, component):
        a = scene["accessors"][index]
        v = scene["bufferViews"][a["bufferView"]]
        begin, size = v["byteOffset"], v["byteLength"]
        require(a["type"] == shape and a["componentType"] == component and not a.get("byteOffset") and
                not v.get("byteStride") and v["buffer"] == 0 and size == struct.calcsize(fmt)*a["count"] and
                0 <= begin <= len(blob)-size, "Unexpected vertex or index layout")
        return np.array(list(struct.iter_unpack(fmt, blob[begin:begin+size])))

    def positions(mesh):
        primitive, = scene["meshes"][mesh]["primitives"]
        require(primitive["material"] == mesh and primitive["mode"] == 4, "Wrong primitive")
        xyz = stream(primitive["attributes"]["POSITION"], "<3f", "VEC3", 5126)
        indices = stream(primitive["indices"], "<I", "SCALAR", 5125).ravel()
        return xyz[indices]

    for mesh in (12, 13):
        tiles = positions(mesh).reshape(-1, 6, 3)
        cells = [(i, j) for j in range(ROWS) for i in range(COLS) if (i+j) % 2 == mesh-12]
        corners = np.array([[0, 0], [1, 0], [1, 1], [0, 0], [1, 1], [0, 1]])
        expected = (np.array(cells)[:, None, :]+corners)*[CELL_X, CELL_Y]+[LEFT, BOTTOM]
        node = scene["nodes"][mesh]
        require(set(node) == {"mesh", "name"} and node["mesh"] == mesh and
                scene["materials"][mesh]["emissiveFactor"] == [0.003 if mesh == 12 else 0.92]*3 and
                np.array_equal(tiles[:, :, :2], expected.astype(np.float32)) and
                np.all(tiles[:, :, 2] == np.float32(PLANE)), "Changed checker position, pattern or shade")
    # Original controls must project above the checker, including its bare strip.
    for i in range(12):
        node = scene["nodes"][i]
        require(node["mesh"] == i and set(node) <= {"mesh", "name", "translation"}, "Changed control")
        vertices = positions(i)+node.get("translation", [0, 0, 0])
        require(np.all(vertices[:, 2] < PLANE) and
                np.all(vertices[:, 1]/(EYE-vertices[:, 2]) > (BOTTOM+ROWS*CELL_Y)/(EYE-PLANE)),
                "Original control falls behind the target")
    result = []
    for index, mesh, mm, centre in TRIALS:
        node = scene["nodes"][index]
        require(node["mesh"] == mesh and set(node) == {"name", "mesh", "translation", "scale"} and
                node["scale"] == [0.07/0.18, 0.07/0.18, 1.0], "Wrong mesh reuse or thickness scale")
        world = positions(mesh)*node["scale"]+node["translation"]
        lo, hi = world.min(axis=0), world.max(axis=0)
        ext = scene["materials"][mesh]["extensions"]
        require(len(world) == 36 and len(np.unique(world, axis=0)) == 8 and np.all((world == lo) | (world == hi))
                and np.allclose((hi+lo)/2, [centre, -0.15, 0.51], rtol=0, atol=1e-8)
                and np.allclose(hi-lo, [0.07, 0.07, mm/1000], rtol=0, atol=1e-8)
                and ext["KHR_materials_ior"]["ior"] == 1.5 and
                ext["KHR_materials_volume"]["thicknessFactor"] == mm/1000, "Changed optical trial")
        result.append(dict(node=index, name=node["name"], mesh=mesh, material=mesh, thicknessMm=mm,
                           minimum=lo.tolist(), maximum=hi.tolist(), ior=1.5))
    return result


def checker(u, v):
    require(np.all((u > LEFT) & (u < LEFT+COLS*CELL_X) &
                   (v > BOTTOM) & (v < BOTTOM+ROWS*CELL_Y)), "Missing checker support")
    return -np.sin(math.pi*(u-LEFT)/CELL_X)*np.sin(math.pi*(v-BOTTOM)/CELL_Y)


def selection(box):
    lo, hi = np.array(box["minimum"]), np.array(box["maximum"])
    pad = RULE["borderFraction"]*(hi-lo)
    front, depth = EYE-hi[2], hi[2]-lo[2]
    x0, x1 = (W/2+FOCAL*v/front for v in (lo[0], hi[0]))
    y0, y1 = (H/2-FOCAL*v/front for v in (hi[1], lo[1]))
    require(400 < x0 < x1 < W and 0 < y0 < y1 < H, "Clipped glass or obscured bare control")
    y, x = np.mgrid[math.floor(y0):math.ceil(y1), math.floor(x0):math.ceil(x1)]
    sx, sy = slopes(x, y)
    n2 = box["ior"]**2
    k = 1/np.sqrt(n2+(n2-1)*(sx*sx+sy*sy))
    keep = np.ones_like(x, dtype=bool)
    for axis, slope in enumerate((sx, sy)):
        for distance in (front, front+depth*k):
            keep &= (lo[axis]+pad[axis] <= slope*distance) & (slope*distance <= hi[axis]-pad[axis])
    x, y, sx, sy, k = (v[keep] for v in (x, y, sx, sy, k))
    a, b = (EYE-PLANE)*sx, (EYE-PLANE)*sy
    dx, dy = depth*(k-1)*sx, depth*(k-1)*sy
    # Node 14 in this fixture is the 5 mm plate. There is no Z scaling
    # anywhere in this arm, hence no competing unscaled 60 mm instance.
    offsets = dict(snell=(dx, dy), straight=(0, 0), reverse=(-dx, -dy),
                   flipX=(-dx, dy), flipY=(dx, -dy), swapXY=(dy, dx))
    models = {key:checker(a+u, b+v) for key, (u, v) in offsets.items()}
    q = (x+0.5 > (x0+x1)/2).astype(int) + 2*(y+0.5 > (y0+y1)/2)
    scale = FOCAL/(EYE-PLANE)
    shift = np.hypot(dx, dy)*scale
    summary = dict(pixels=len(x), pixelBounds=[int(x.min()), int(y.min()), int(x.max()), int(y.max())],
                   medianDisplacementPixels=float(np.median(shift)), minDisplacementPixels=float(shift.min()),
                   maxDisplacementPixels=float(shift.max()), subpixelFraction=float(np.mean(shift < 1)),
                   medianXYShiftPixels=[float(np.median(dx))*scale, -float(np.median(dy))*scale])
    return y, x, q, models, summary


def control(luma):
    y, x = np.mgrid[960:1290, 95:400]
    sx, sy = slopes(x, y)
    ref = checker((EYE-PLANE)*sx, (EYE-PLANE)*sy)
    score, rms = correlation(luma[y, x], ref), float(luma[y, x].std())
    return dict(pixels=x.size, correlation=score, rmsCode=rms,
                usable=score >= RULE["minCorrelation"] and rms >= RULE["minRmsCode"])


def evaluate(fixture, captures):
    fixture, captures = fixture.resolve(strict=True), captures.resolve(strict=True)
    stage_hash = sha(captures/"stage.json")
    record, viewer = check_lab.verify_stage(captures, "v3")
    product = record["product"]
    require(record["fixture"] == str(fixture) and product["fixtureSha256"] == sha(fixture/"fixture.json") and
            (product["draws"], product["transparent"], product["meshes"], product["nodes"]) == (17, 8, 14, 18),
            "Wrong near experiment")
    regions = [(box, selection(box)) for box in geometry(fixture)]
    runs = {}
    for api in ("dx12", "vulkan"):
        folder = captures/api
        receipt = sha(folder/"receipt.json")
        evidence, rgb = check_lab.observation(captures, record, viewer, api)
        execution = read(folder/"sample.json")["visualContractReceipt"]["renderExecutionReceipt"]
        temporal = execution["postProcess"]
        check_lab.expect(temporal, historyCommitted=True, historyAbandoned=False,
                         exposureHistoryCommitted=True, taaExecuted=True)
        pixels = np.frombuffer(rgb, dtype=np.uint8).reshape(H, W, 3)
        bare_luma = sum(pixels[:, :, i]*w for i, w in enumerate((0.2126, 0.7152, 0.0722)))
        bare = control(bare_luma)
        results = []
        for box, (y, x, q, models, summary) in regions:
            outcome = assess(bare_luma[y, x], q, models, summary, bare["usable"])
            material = product["materials"][box["material"]]
            candidates = evidence["materialCandidates"][box["material"]]["candidates"]
            results.append(dict(**box, materialSha256=material["sha256"], candidateSlots=candidates, **outcome))
        check_lab.verify_run(folder, api, stage_hash)
        require(receipt == sha(folder/"receipt.json"), "Changed run receipt")
        runs[api] = dict(receiptSha256=receipt, evidence=evidence, glass=results, bareChecker=bare,
                         frameIdentity=execution["frameIdentity"], viewIdentity=execution["viewIdentity"],
                         currentJitterPixels=temporal["currentJitterPixels"], taaSampled=temporal["historySampled"])
    require(stage_hash == sha(captures/"stage.json") and product["fixtureSha256"] == sha(fixture/"fixture.json"),
            "Changed experiment")
    joint = {}
    for i, (box, _) in enumerate(regions):
        statuses = {run["glass"][i]["status"] for run in runs.values()}
        joint[str(box["node"])] = next(s for s in ("failed", "insufficientEvidence", "unresolved", "supported")
                                       if s in statuses)
    return dict(schema="RVX.SurfaceTransport.NearRefraction.v1", auditComplete=True,
                passed=all(v == "supported" for v in joint.values()), jointStatusByNode=joint,
                fixtureSha256=product["fixtureSha256"], stageSha256=stage_hash,
                sourceSha256={p.name:sha(p) for p in (Path(__file__), Path(original.__file__),
                                                       Path(check_lab.__file__), Path(lab.__file__),
                                                       Path(lab.products.__file__))},
                modelSha256=product["modelSha256"], meshSha256=product["meshSha256"], camera=lab.CAMERA,
                criteria=RULE, runs=runs,
                method="Independent close-up. The first experiment's fixed rule, first-harmonic checker, display "
                       "code luma, 10% inset on both faces, four quadrants and unregistered reference strip apply.",
                identity="Bounds and occurrence IDs are derived from indexed source geometry and TRS. Receipts "
                         "match a multiset of signatures, not per-pixel draw IDs or constant values.",
                scope="Evidence is limited to this near fixture. Earlier unresolved results stand. A supported "
                      "projection is not a measurement of GPU exit positions, HDR energy or general physical "
                      "accuracy. Filtering, reflections, jitter, occlusion and TAA can change phase and contrast.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("fixture", "captures", "output"):
        parser.add_argument("--"+name, type=Path, required=True)
    args = parser.parse_args()
    report = evaluate(args.fixture, args.captures)
    lab.save(args.output, report)
    print("Near optical status by source node:", report["jointStatusByNode"])
