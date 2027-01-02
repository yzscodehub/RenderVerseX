"""Compare a fixed, perspective Snell projection to archived checkerboard captures."""
import argparse
import math
from pathlib import Path
import struct

import numpy as np

import check_lab
import stage_lab as lab
from stage_lab import read, require, save, sha


# Fixed before measuring either framebuffer. Ideal first-harmonic correlation
# with a binary 2-D checker is 8/pi^2. No offset, phase or blur is fitted.
RULE = dict(borderFraction=0.10, minPixels=10000, minRmsCode=5.0,
            minCorrelation=0.55, minLead=0.08, minWinningQuadrants=3,
            minMedianDisplacementPixels=2.0, maxTemplateCorrelation=0.90)
W, H = 2560, 1440
EYE, Z = 1.05, -0.21
FOCAL = H / (2*math.tan(math.radians(45)/2))
LOW, CELL = (-0.9, -0.444), (0.01, 0.025)
GLASS = (8, 9, 10, 11, 14)


def geometry(fixture):
    """Measure indexed positions and apply node TRS. Ignore preselected sample rays."""
    doc = read(fixture/"fixture.json")
    require(doc["camera"] == dict(eye=[0, 0, EYE], target=[0, 0, 0], up=[0, 1, 0],
            verticalFovDegrees=45.0, viewport=[W, H], pixelOrigin="top-left"), "Unexpected camera")
    scene = read(fixture/doc["model"])
    blob = (fixture/"source/SurfaceTransport.bin").read_bytes()
    require(scene["scenes"] == [dict(nodes=list(range(15)))] and scene["scene"] == 0 and
            len(scene["meshes"]) == len(scene["materials"]) == 14, "Changed node inventory")

    def values(index, fmt, component, shape):
        accessor = scene["accessors"][index]
        view = scene["bufferViews"][accessor["bufferView"]]
        start, size = view["byteOffset"], view["byteLength"]
        require(accessor["componentType"] == component and accessor["type"] == shape and
                not accessor.get("byteOffset") and not view.get("byteStride") and view["buffer"] == 0 and
                0 <= start <= len(blob)-size and size == accessor["count"]*struct.calcsize(fmt),
                "Wrong fixture stream")
        return np.array(list(struct.iter_unpack(fmt, blob[start:start+size])))

    def triangles(index, mesh):
        node = scene["nodes"][index]
        allowed = {"name", "mesh", "translation", "scale"} if index == 14 else {"name", "mesh"}
        require(node["mesh"] == mesh and set(node) == allowed, "Wrong occurrence transform or mesh")
        primitive, = scene["meshes"][mesh]["primitives"]
        require(primitive["mode"] == 4 and primitive["material"] == mesh, "Unexpected material")
        positions = values(primitive["attributes"]["POSITION"], "<3f", 5126, "VEC3")
        indices = values(primitive["indices"], "<I", 5125, "SCALAR").reshape(-1, 3)
        return positions[indices] * node.get("scale", [1]*3) + node.get("translation", [0]*3)

    # Each tile has two complementary triangles. Validate the packed pattern
    # independently of the fixture's stored camera comparison points.
    for index in (12, 13):
        tiles = triangles(index, index).reshape(-1, 6, 3)
        cells = [(x, y) for y in range(12) for x in range(180) if (x+y) % 2 == index-12]
        offsets = np.array([[0, 0], [1, 0], [1, 1], [0, 0], [1, 1], [0, 1]])
        xy = (np.array(cells)[:, None, :] + offsets) * CELL + LOW
        require(np.allclose(tiles[:, :, :2], xy, rtol=0, atol=5e-8) and
                np.allclose(tiles[:, :, 2], Z, rtol=0, atol=1e-8), "Changed checker geometry")
        require(scene["materials"][index]["emissiveFactor"] == [0.003 if index == 12 else 0.92]*3,
                "Reversed checker shades")

    boxes = []
    for index, mm in zip(GLASS, (5, 10, 20, 40, 60), strict=True):
        mesh = index if index != 14 else 10
        node = scene["nodes"][index]
        vertices = triangles(index, mesh).reshape(-1, 3)
        low, high = vertices.min(axis=0), vertices.max(axis=0)
        bounds = doc["nodes"][index]
        require(len(vertices) == 36 and np.unique(vertices, axis=0).shape == (8, 3) and
                np.all((vertices == low) | (vertices == high)) and
                np.allclose(high-low, [0.18, 0.18, mm/1000], rtol=0, atol=5e-8) and
                low.tolist() == bounds["minimum"] and high.tolist() == bounds["maximum"],
                "Wrong measured box")
        ext = scene["materials"][mesh]["extensions"]
        require(ext["KHR_materials_ior"]["ior"] == 1.5 and
                ext["KHR_materials_volume"]["thicknessFactor"] == (0.02 if index == 14 else mm/1000),
                "Unexpected optical parameters")
        if index == 14:
            require(node["scale"] == [-1, 1, 3] and node["translation"] == [0.72, 0, 0],
                    "Missing mirrored, nonuniform instance")
        boxes.append(dict(node=index, name=node["name"], mesh=mesh, material=mesh, ior=1.5,
                          minimum=low.tolist(), maximum=high.tolist(), thicknessMm=mm))
    return boxes


def slopes(x, y):
    return (x+0.5-W/2)/FOCAL, (H/2-y-0.5)/FOCAL


def checker(x, y):
    # Bright when the cell indices have opposite parity.
    return -np.sin(math.pi*(x-LOW[0])/CELL[0])*np.sin(math.pi*(y-LOW[1])/CELL[1])


def selection(box):
    lo, hi = np.array(box["minimum"]), np.array(box["maximum"])
    pad = (hi-lo)*RULE["borderFraction"]
    front, depth = EYE-hi[2], hi[2]-lo[2]
    x0, x1 = (W/2 + FOCAL*v/front for v in (lo[0], hi[0]))
    y0, y1 = (H/2 - FOCAL*v/front for v in (hi[1], lo[1]))
    require(0 < x0 < x1 < W and 0 < y0 < y1 < H, "Clipped glass")
    y, x = np.mgrid[math.floor(y0):math.ceil(y1), math.floor(x0):math.ceil(x1)]
    sx, sy = slopes(x, y)
    # tan(theta_inside)/tan(theta_air), derived independently of the shader.
    n2 = box["ior"]**2
    k = 1/np.sqrt(n2+(n2-1)*(sx*sx+sy*sy))
    valid = np.ones_like(x, dtype=bool)
    for axis, slope in enumerate((sx, sy)):
        for t in (front, front+depth*k):
            valid &= (slope*t >= lo[axis]+pad[axis]) & (slope*t <= hi[axis]-pad[axis])
    x, y, sx, sy, k = (v[valid] for v in (x, y, sx, sy, k))
    base_x, base_y = (EYE-Z)*sx, (EYE-Z)*sy
    dx, dy = (k-1)*depth*sx, (k-1)*depth*sy
    shifts = dict(snell=(dx, dy), straight=(0, 0), reverse=(-dx, -dy),
                  flipX=(-dx, dy), flipY=(dx, -dy), swapXY=(dy, dx))
    if box["node"] == 14:
        shifts["shared20mm"] = (dx/3, dy/3)
    models = {}
    for name, (u, v) in shifts.items():
        px, py = base_x+u, base_y+v
        require(np.all((px > LOW[0]) & (px < LOW[0]+180*CELL[0]) &
                       (py > LOW[1]) & (py < LOW[1]+12*CELL[1])), "Projection misses checker")
        models[name] = checker(px, py)
    quadrant = (x+0.5 > (x0+x1)/2).astype(int) + 2*(y+0.5 > (y0+y1)/2)
    px_scale = FOCAL/(EYE-Z)
    shift = np.hypot(dx, dy)*px_scale
    summary = dict(pixels=len(x), pixelBounds=[int(x.min()), int(y.min()), int(x.max()), int(y.max())],
                   medianDisplacementPixels=float(np.median(shift)), minDisplacementPixels=float(shift.min()),
                   maxDisplacementPixels=float(shift.max()),
                   medianXYShiftPixels=[float(np.median(dx))*px_scale, -float(np.median(dy))*px_scale],
                   subpixelFraction=float(np.mean(shift < 1)))
    return y, x, quadrant, models, summary


def correlation(a, b):
    a, b = a-a.mean(), b-b.mean()
    scale = math.sqrt(float(np.sum(a*a))*float(np.sum(b*b)))
    return float(np.sum(a*b))/scale if scale else 0.0


def control(luma):
    # Bare strip to the left of all five panels; do not register to it.
    y, x = np.mgrid[960:1290, 95:400]
    sx, sy = slopes(x, y)
    ref = checker((EYE-Z)*sx, (EYE-Z)*sy)
    score, rms = correlation(luma[y, x], ref), float(luma[y, x].std())
    return dict(pixels=x.size, correlation=score, rmsCode=rms,
                usable=score >= RULE["minCorrelation"] and rms >= RULE["minRmsCode"])


def assess(signal, quadrant, models, summary, usable=True):
    alternatives = {k:correlation(models["snell"], v) for k, v in models.items() if k != "snell"}
    def score(mask):
        scores = {k:correlation(signal[mask], v[mask]) for k, v in models.items()}
        rival = max(alternatives, key=scores.get)
        return dict(correlations=scores, closestRival=rival, lead=scores["snell"]-scores[rival])
    full = score(slice(None))
    tiles = [score(quadrant == i) for i in range(4)]
    wins = sum(v["lead"] > 0 for v in tiles)
    rms = float(signal.std())
    if not usable or summary["pixels"] < RULE["minPixels"] or rms < RULE["minRmsCode"]:
        verdict = "insufficientEvidence"
    elif (summary["medianDisplacementPixels"] < RULE["minMedianDisplacementPixels"] or
          max(alternatives.values()) > RULE["maxTemplateCorrelation"]):
        verdict = "unresolved"
    elif (full["correlations"]["snell"] >= RULE["minCorrelation"] and
          full["lead"] >= RULE["minLead"] and wins >= RULE["minWinningQuadrants"]):
        verdict = "supported"
    else:
        verdict = "failed"
    return dict(**summary, **full, status=verdict, rmsCode=rms, quadrantWins=wins,
                quadrants=tiles, idealModelCorrelations=alternatives)


def evaluate(fixture, captures):
    fixture, captures = fixture.resolve(strict=True), captures.resolve(strict=True)
    stage_hash = sha(captures/"stage.json")
    record, viewer = check_lab.verify_stage(captures, "v3")
    require(record["fixture"] == str(fixture) and record["product"]["fixtureSha256"] == sha(fixture/"fixture.json"),
            "Capture does not bind the supplied fixture")
    product = record["product"]
    require((product["draws"], product["transparent"], product["meshes"], product["nodes"]) == (15, 6, 14, 16),
            "Unexpected cooked scene")
    # Complete the geometry-only masks and rival predictions before opening either image.
    regions = [(box, selection(box)) for box in geometry(fixture)]
    runs = {}
    for api in ("dx12", "vulkan"):
        folder = captures / api
        receipt = sha(folder/"receipt.json")
        evidence, rgb = check_lab.observation(captures, record, viewer, api)
        sample = read(folder/"sample.json")
        view = sample["visualContractReceipt"]
        execution = view["renderExecutionReceipt"]
        temporal = execution["postProcess"]
        require(temporal["historyCommitted"] is True and temporal["historyAbandoned"] is False and
                temporal["exposureHistoryCommitted"] is True and temporal["taaExecuted"] is True,
                "Uncommitted display history")
        pixels = np.frombuffer(rgb, dtype=np.uint8).reshape(H, W, 3)
        luma = sum(pixels[:, :, i]*w for i, w in enumerate((0.2126, 0.7152, 0.0722)))
        bare = control(luma)
        results = []
        for box, (y, x, quadrant, models, summary) in regions:
            measured = assess(luma[y, x], quadrant, models, summary, bare["usable"])
            material = product["materials"][box["material"]]
            candidates = evidence["materialCandidates"][box["material"]]["candidates"]
            results.append(dict(**box, materialSha256=material["sha256"], candidateSlots=candidates, **measured))
        check_lab.verify_run(folder, api, stage_hash)
        require(receipt == sha(folder/"receipt.json"), "Changed capture receipt")
        runs[api] = dict(receiptSha256=receipt, evidence=evidence, glass=results, bareChecker=bare,
                         frameIdentity=execution["frameIdentity"], viewIdentity=execution["viewIdentity"],
                         currentJitterPixels=temporal["currentJitterPixels"], taaSampled=temporal["historySampled"])
    require(stage_hash == sha(captures/"stage.json") and product["fixtureSha256"] == sha(fixture/"fixture.json"),
            "Changed stage or fixture")
    verdicts = {box["node"]: [run["glass"][i]["status"] for run in runs.values()]
                for i, (box, _) in enumerate(regions)}
    joint = {str(node): next((v for v in ("failed", "insufficientEvidence", "unresolved") if v in statuses),
                             "supported") for node, statuses in verdicts.items()}
    return dict(schema="RVX.SurfaceTransport.Refraction.v1", auditComplete=True,
                passed=all(v == "supported" for v in joint.values()), jointStatusByNode=joint,
                fixtureSha256=product["fixtureSha256"], stageSha256=stage_hash,
                sourceSha256={p.name:sha(p) for p in (Path(__file__), Path(check_lab.__file__),
                                                       Path(lab.__file__), Path(lab.products.__file__))},
                modelSha256=product["modelSha256"], meshSha256=product["meshSha256"], camera=lab.CAMERA,
                criteria=RULE, runs=runs,
                method="All pixel centres inside both 10%-inset faces. Pearson correlation of final RGB8 "
                       "Rec.709-weighted code values with a fixed checker first harmonic. Quadrant wins "
                       "require positive lead over every rival. No fitting to either capture.",
                identity="Node IDs and transformed boxes come from the staged glTF. Per-frame material signatures "
                         "are matched as a multiset. Equal signatures cannot identify individual glass slots. "
                         "Projected regions do not prove which draw, object constant or shader branch wrote a pixel.",
                scope="A supported result distinguishes tested image projections only. The comparison does not "
                      "measure the GPU exit point, linear transmittance, or physical accuracy. Geometry predicts "
                      "a finite background behind parallel faces. Filtering, reflections, occlusion, jitter and "
                      "TAA can alter contrast and phase. No depth, coverage or object-ID readback is assumed.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("fixture", "captures", "output"):
        parser.add_argument("--"+name, type=Path, required=True)
    args = parser.parse_args()
    report = evaluate(args.fixture, args.captures)
    lab.save(args.output, report)
    print("Evidence verified. Optical status by source node:", report["jointStatusByNode"])
