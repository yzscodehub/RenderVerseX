"""Offline area audit for the selected V6 draw in eight registered Hero launches.

No scene is launched. The inputs are the actual fixed-count command receipts,
visibility words and row-major pre-dispatch matrices in the page / joint captures.
Areas are continuous projections of source faces, not pixel ownership.
"""
from __future__ import annotations

import argparse
from datetime import datetime
import hashlib
import json
import math
from pathlib import Path
import struct
import sys

import numpy as np
from joint_run import QUALIFICATION_PREFIXES


MATRIX_PREFIXES = ("vg64a", "vg64r", "vg64s", "vg64t", *QUALIFICATION_PREFIXES)
TICKS = (118, 119, 120)
EXTENT = (2560, 1440)
ROLES = ("pages", "joint")
BACKENDS = ("dx12", "vulkan")
SCENES = {"gorge": ("rainfall-gorge", 214, 90, 3), "bistro": ("bistro-showcase", 239, 589, 100)}
AREA_ZERO = 1.e-10
BINS = (.25, 1., 4.)
BIN_BAND = 1.e-8
MIN_W = 1.e-12
PIXEL_TOLERANCE = .25
DEPTH_TOLERANCE = 5.e-5
PLANES = np.asarray(((1, 0, 0, 1), (-1, 0, 0, 1), (0, 1, 0, 1),
                     (0, -1, 0, 1), (0, 0, 1, 0), (0, 0, -1, 1)), dtype=np.float64)


def require(value, message):
    if not value:
        raise ValueError(message)


def sha(raw):
    return hashlib.sha256(raw).hexdigest()


def canonical(data):
    return json.dumps(data, sort_keys=True, separators=(",", ":"), allow_nan=False).encode("utf8")


def row_matrix(words, *, factor=False):
    require(type(words) is list and len(words) == 16 and
            all(type(x) is int and 0 <= x < 2**32 for x in words), "Expected 16 uint32 matrix words")
    matrix = np.asarray(words, dtype="<u4").view("<f4").astype(np.float64).reshape(4, 4)
    require(np.isfinite(matrix).all(), "Nonfinite recorded transform")
    if factor:
        # A large translation can make the relative singular-value cutoff
        # exceed the smallest singular value even for a unit determinant.
        sign, scale = np.linalg.slogdet(matrix)
        require(sign != 0. and np.isfinite(scale), "Singular raster transform")
    else:
        require(np.linalg.matrix_rank(matrix) == 4, "Invalid local-to-clip transform")
    return matrix


def transform(vertices, rows):
    points = np.asarray(vertices, dtype=np.float64)
    require(points.ndim == 2 and points.shape[1] == 3 and len(points) and np.isfinite(points).all(),
            "Invalid vertex stream")
    # The capture explicitly serializes localToClip[column][row] to [row*4+column].
    # Dot each recorded row with (x,y,z,1), using the existing jitter exactly once.
    return np.einsum("ij,nj->ni", rows[:, :3], points, optimize=False) + rows[:, 3]



def staged_clip(world, view_projection, positions):
    """Replay two binary32 multiplies without collapsing the translated coordinates."""
    points = np.asarray(positions,dtype=np.float32)
    require(points.ndim==2 and points.shape[1]==3 and len(points)>0 and np.isfinite(points).all(),
            "Invalid staged source positions")
    homogeneous = np.column_stack((points,np.ones(len(points),dtype=np.float32)))
    for matrix in (world,view_projection):
        transform32 = np.asarray(matrix,dtype=np.float32)
        require(transform32.shape==(4,4) and np.isfinite(transform32).all(),"Invalid raster factor")
        homogeneous = np.einsum("ij,nj->ni",transform32,homogeneous,dtype=np.float32,optimize=False)
        require(np.isfinite(homogeneous).all(),"Nonfinite vertex in the staged transform")
    return homogeneous.astype(np.float64)


def check_raster_factors(binding, expected_world, expected_view, positions):
    world = row_matrix(binding["worldMatrixBits"],factor=True)
    view = row_matrix(binding["viewProjectionBits"],factor=True)
    require(np.array_equal(world[3],[0.,0.,0.,1.]),"Non-affine rigid transform")
    require(np.allclose(world,expected_world,rtol=3.e-5,atol=6.e-4),"Unexpected recorded object transform")
    require(np.allclose(view,expected_view,rtol=3.e-5,atol=6.e-4),"Unexpected recorded camera transform")
    return staged_clip(world,view,positions)


def check_space(actual, expected, vertices, *, staged=None):
    # Check the independent Hero bookmark and authored instance, but never use
    # that approximation to decide visibility or accumulate the measured areas.
    require(np.allclose(actual, expected, rtol=3.e-5, atol=6.e-4), "Wrong matrix order, view, depth or model")
    clip, reference = transform(vertices, actual), transform(vertices, expected)
    require(np.isfinite(clip).all() and np.isfinite(reference).all(), "Nonfinite projected geometry")
    candidates = (reference[:, 3] > MIN_W) & np.all(reference @ PLANES.T >= 0., axis=1)
    if not candidates.any() and staged is not None:
        # A point that only enters after float32 world rounding is still a
        # valid reference for the independent authored matrix check.
        candidates = ((reference[:,3] > MIN_W) & (staged[:,3] > MIN_W) &
                      np.all(staged @ PLANES.T >= 0.,axis=1))
    require(candidates.any() and np.all(clip[candidates, 3] > MIN_W), "No comparable Hero vertices")
    def divide(values):
        valid = values[candidates]
        return valid[:, :3]/valid[:, 3:4]
    delta = np.abs(divide(clip)-divide(reference))
    pixel_error = float(np.max(delta[:, :2]*(np.asarray(EXTENT)/2)))
    depth_error = float(np.max(delta[:, 2]))
    require(pixel_error <= PIXEL_TOLERANCE and depth_error <= DEPTH_TOLERANCE,
            "Hero reprojection differs from captured local-to-clip matrix")
    return clip, dict(vertices=int(candidates.sum()), maxAxisPixels=pixel_error, maxDepth=depth_error)


def clip_polygon(points):
    # Sutherland-Hodgman clipping in homogeneous coordinates. Preserve input
    # winding and the original face identity, including near-plane crossings.
    for plane in PLANES:
        d = points @ plane
        keep = d >= 0.
        if keep.all():
            continue
        if not keep.any():
            return None
        result = []
        for i, a in enumerate(points):
            j = (i+1) % len(points)
            if keep[i]:
                result.append(a)
            if keep[i] != keep[j]:
                # Interpolate on the homogeneous edge, before perspective divide.
                t = d[i]/(d[i]-d[j])
                result.append(a + t*(points[j]-a))
        points = np.asarray(result, dtype=np.float64)
    return points


def screen(points):
    require(np.all(points[..., 3] > MIN_W), "Indeterminate homogeneous divide")
    ndc = points[..., :2]/points[..., 3:4]
    require(np.isfinite(ndc).all() and np.all(np.abs(ndc) <= 1.+1.e-8), "Clipping produced invalid coordinates")
    return (ndc * (1., -1.) + 1.) * (np.asarray(EXTENT)/2.)


def face_areas(clip, triangles):
    """One signed px² value per original source face, even after polygon clipping."""
    require(clip.ndim == 2 and clip.shape[1] == 4 and np.isfinite(clip).all() and
            triangles.ndim == 2 and triangles.shape[1] == 3 and len(triangles) and
            triangles.dtype.kind in "iu" and triangles.min() >= 0 and triangles.max() < len(clip),
            "Invalid clip positions or triangle index stream")
    clip = np.asarray(clip, dtype=np.float64)
    outside = clip @ PLANES.T < 0.
    codes = (outside * (1 << np.arange(6))).sum(axis=1)[triangles]
    inside = np.bitwise_or.reduce(codes, axis=1) == 0
    rejected = np.bitwise_and.reduce(codes, axis=1) != 0
    straddles = ~(inside | rejected)
    empty = np.zeros(len(triangles), dtype=bool)
    area = np.zeros(len(triangles), dtype=np.float64)
    points = screen(clip[triangles[inside]])
    a, b = points[:, 1]-points[:, 0], points[:, 2]-points[:, 0]
    area[inside] = .5*(a[:, 0]*b[:, 1]-a[:, 1]*b[:, 0])
    for index in np.flatnonzero(straddles):
        polygon = clip_polygon(clip[triangles[index]])
        if polygon is None:
            empty[index] = True
            continue
        xy = screen(polygon)
        xy -= xy[0].copy()
        # Sum a translated triangle fan; a clipped quadrilateral is still
        # one input triangle for the histogram and denominator.
        area[index] = .5*math.fsum(float(x1*y2-x2*y1)
                                  for (x1, y1), (x2, y2) in zip(xy[1:-1], xy[2:], strict=True))
    require(np.isfinite(area).all() and np.all(np.abs(area) <= math.prod(EXTENT)+1.e-6),
            "Invalid clipped area")
    return area, dict(unclipped=inside, trivialReject=rejected, straddling=straddles, emptyAfterClip=empty,
                      degenerate=(~rejected & ~empty & (np.abs(area) <= AREA_ZERO)))


def histogram(signed):
    area = np.abs(signed)
    require(np.isfinite(area).all() and np.all(area > AREA_ZERO), "Expected nondegenerate projected areas")
    cumulative = [int((area < v).sum()) for v in BINS]
    total = len(area)
    return dict(faces=total, underQuarterPx2=cumulative[0], underOnePx2=cumulative[1], underFourPx2=cumulative[2],
                underOneFraction=cumulative[1]/total if total else None,
                nearCutoffs=[int((np.abs(area-v) <= BIN_BAND).sum()) for v in BINS],
                summedPx2=float(area.sum(dtype=np.float64)),
                p10p50p90Px2=np.quantile(area, [.1, .5, .9], method="linear").tolist() if total else None)


def summarize(area, masks, selection):
    require(selection.dtype == np.bool_ and selection.shape == area.shape and area.ndim == 1 and
            all(mask.shape == area.shape and mask.dtype == np.bool_ for mask in masks.values()),
            "Face masks must cover the same source domain")
    facts = {k:int(np.count_nonzero(v & selection)) for k, v in masks.items()}
    selected = int(selection.sum())
    valid = area[selection & (np.abs(area) > AREA_ZERO)]
    require(selected == facts["unclipped"]+facts["trivialReject"]+facts["straddling"] and
            selected == facts["trivialReject"]+facts["emptyAfterClip"]+facts["degenerate"]+len(valid),
            "Clipped face partition is incomplete")
    return dict(sourceFaces=selected, clipping=facts, projected=histogram(valid),
                canonicalFront=histogram(valid[valid < 0.]), canonicalBack=histogram(valid[valid > 0.]))


def partition(clip, triangles, kept, *, staged=None):
    area, masks = face_areas(clip, triangles)
    selected = summarize(area, masks, kept)
    omitted = summarize(area, masks, ~kept)
    require(selected["sourceFaces"] + omitted["sourceFaces"] == len(triangles), "Face partition mismatch")
    require(omitted["projected"]["faces"] == 0, "A rejected leaf contains nondegenerate projected geometry")
    if staged is not None:
        # No omitted face may project in either calculation. Require a
        # nonempty staged result, including the cancellation-only case.
        retained32, rejected32 = partition(staged,triangles,kept)
        return selected, omitted, retained32, rejected32
    require(selected["projected"]["faces"] > 0, "The measured packet has no projected area")
    return selected, omitted


def visible_faces(e, mapping, triangles):
    # This second expansion is independent of command_replay.commands()'s unpackbits.
    count = e["leafCount"]
    words = e["visibleLeafWords"]
    require(type(count) is int and count > 0 and type(words) is list and len(words) == (count+31)//32 and
            all(type(v) is int and 0 <= v < 1 << 32 for v in words) and
            not (count % 32 and words[-1] >> (count % 32)), "Invalid or padded visibility bitmap")
    flags = np.fromiter(((words[i//32] >> (i%32)) & 1 for i in range(count)), dtype="<u4", count=count)
    require(int(flags.sum()) == e["visibleLeaves"] and sha(flags.tobytes()) == e["visibilityDigest"],
            "Visible leaf identity mismatch")
    require(mapping.shape == (len(triangles),) and mapping.dtype.kind in "iu" and
            np.all(mapping >= 0) and np.all(mapping < count) and len(triangles) == e["sourceTriangles"],
            "Wrong source-to-leaf map")
    kept = flags[mapping].astype(bool)
    require(0 < int(kept.sum()) == e["visibleTriangles"] and
            sha(triangles[kept].astype("<u4", copy=False).tobytes()) == e["indexDigest"],
            "Wrong source order or visible triangle count")
    return kept


def check_window(rows, joint_enabled):
    require(type(rows) is list and len(rows) == len(TICKS), "Missing or extra capture frame")
    first = rows[0]["frame"]
    require(type(first) is int and first >= TICKS[0], "Invalid initial frame")
    for index, (tick, row) in enumerate(zip(TICKS, rows, strict=True)):
        for key, expected in (("tick", tick), ("request", index+1), ("frame", first+index)):
            require(type(row[key]) is int and row[key] == expected, f"Repeated, missing or reordered {key}")
        for item in (row["binding"], row["geometry"]):
            require(type(item["frameSequence"]) is int and type(item["requestId"]) is int and
                    item["frameSequence"] == row["frame"] and item["requestId"] == row["request"],
                    "Capture identity does not match the submitted frame")
        require(type(row["jitter"]) is list and len(row["jitter"]) == 2 and
                all(type(v) in (float, int) and math.isfinite(v) and abs(v) <= .5 for v in row["jitter"]),
                "Invalid pixel jitter")
        require(row["camera"] == rows[0]["camera"] and
                (isinstance(row["transport"], dict) if joint_enabled else row["transport"] is None),
                "Changed camera or transport mode")


def source_geometry(joint, record, nick, e):
    """Bind the archive permutation, unique unmirrored instance and real material policy."""
    import geometry_projection as projection

    scene, mesh_id, node_id, slot = SCENES[nick]
    require(record["scene"] == scene and e["meshIndex"] == mesh_id and e["materialId"] == slot,
            "Unexpected source selection")
    command = joint.command_replay
    command.validate(e, mesh_id, True)
    model = joint.ROOT/record["modelPath"]
    mesh = joint.ROOT/record["meshPath"]
    meshes = command.assets(e, model, mesh)
    pages = command.read(joint.ROOT/record["pagesPath"], 1 << 30, record["pagesSha256"])
    mapping, limit = command.scatter(pages, meshes, e)
    require(limit == 128, "Unexpected leaf capacity")
    selected = meshes[mesh_id]
    nodes = joint.source.model_fields(joint.checked_bytes(model, record["modelSha256"]))
    instances = joint.source.instance_rows(nodes, meshes, record["materials"])
    bound = joint.parse(joint.checked_bytes(joint.ROOT/record["instancesPath"], record["instancesSha256"]))
    require(canonical(instances) == canonical(bound), "Cooked hierarchy differs from the registered instances")
    actor, = [row for row in instances if row["mesh"] == mesh_id]
    joint.expect(actor, node=node_id, material=slot, ordinal=0, reason="eligible")
    material = record["materials"][slot]
    joint.expect(material, index=slot, cull=0, doubleSided=False, alpha=0, blend=0)
    joint.checked_bytes(joint.ROOT/material["path"], material["sha256"])
    world = np.asarray(actor["world"], dtype=np.float64)
    require(world.shape == (4, 4) and np.isfinite(world).all() and np.array_equal(world[3], [0., 0., 0., 1.]) and
            np.linalg.det(world[:3, :3]) > 1.e-12, "Mirrored, non-affine or singular source transform")
    manifest = joint.parse(joint.checked_bytes(joint.ROOT/record["manifestPath"], record["manifestSha256"]))
    sample, = [s for s in manifest["samples"] if s["id"] == scene]
    camera, = [item for item in sample["cameraBookmarks"] if item["id"] == "hero"]
    # The established helper works with row vectors. Convert once to the
    # column-vector contract used by the captured compute-stage matrix.
    base = projection._view_projection(camera, EXTENT)
    fixed = ("meshIndex", "materialId", "firstPage", "pageCount", "leafCount", "sourceTriangles", "vertexCount",
             "submittedCommands", "modelDigest", "meshDigest", "directoryDigest")
    return dict(mapping=mapping, positions=selected.positions.copy(), triangles=selected.triangles.copy(),
                world=world, camera=base, scene=scene, fixed={k:e[k] for k in fixed},
                description=dict(meshName=selected.name, authorNode=node_id, material=slot,
                                 originalIndexStride=selected.indexStride, actor=actor, bookmark=camera,
                                 meshIndex=mesh_id, materialSha256=material["sha256"],
                                 **{k:record[k] for k in ("manifestSha256", "instancesSha256", "pagesSha256",
                                                        "meshSha256", "modelSha256", "directorySha256")}))


def measure(joint, source, row):
    import geometry_projection as projection

    e = row["geometry"]
    binding = row["binding"]
    joint.expect(e, **source["fixed"])
    triangles, mapping = source["triangles"], source["mapping"]
    joint.command_replay.validate(e, source["fixed"]["meshIndex"], True)
    count = joint.command_replay.commands(e, triangles, mapping, True)
    kept = visible_faces(e, mapping, triangles)
    require(count == int(kept.sum()) and row["validIndexBytes"] == count*12, "Wrong indirect workload")
    words = binding["localToClipBits"]
    recorded = row_matrix(words)
    view = projection._apply_jitter(source["camera"], row["jitter"], EXTENT).T
    expected = view @ source["world"]
    staged = check_raster_factors(binding,source["world"],view,source["positions"])
    clip, agreement = check_space(recorded, expected, source["positions"],staged=staged)
    selected, omitted, retained32, rejected32 = partition(clip,triangles,kept,staged=staged)
    agreement.update(twoStageRetained=retained32["projected"]["faces"],
                     twoStageOmitted=rejected32["projected"]["faces"],
                     stagedMatrixBits={k:binding[k] for k in ("worldMatrixBits","viewProjectionBits")})
    require(selected["sourceFaces"] == e["visibleTriangles"], "Visible face count changed")
    return dict(tick=row["tick"], frameSequence=row["frame"], requestId=row["request"], camera=row["camera"],
                jitterPixels=row["jitter"], sceneRevision=row["sceneRevision"], source=joint.frozen_binding(e, binding),
                clipMatrixWords=words, clipMatrixSha256=sha(struct.pack("<16I", *words)), matrixCheck=agreement,
                sourceTriangles=len(triangles), leaves=e["leafCount"], visibleLeaves=e["visibleLeaves"],
                submittedCommands=e["submittedCommands"], nonEmptyCommands=e["nonEmptyCommands"],
                visibilityDigest=e["visibilityDigest"], commandDigest=e["commandDigest"], indexDigest=e["indexDigest"],
                visibleSourceOrdinalsSha256=sha(np.flatnonzero(kept).astype("<u4").tobytes()),
                sourceFaceToLeafSha256=sha(mapping.astype("<u4", copy=False).tobytes()),
                imageSha256=row["imageSha256"], surfaces=row["surfaces"],
                visibilityCheck=row["visibilityCheck"], selected=selected, omitted=omitted)


def registered_launch(joint, ledger, prefix, nick, role, api, frozen, entry, record):
    key = joint.registered_task(ledger, prefix, "capture", nick=nick, role=role, api=api)
    path = joint.LAB/(key+".json")
    original = joint.load_evidence(ledger, key, path)
    joint.expect(original, passed=True, evidenceComplete=True, errors=[], diagnosticOnly=True,
                 performanceQualification=False, visualApproval=False)
    checked = joint.inspect_run(prefix, nick, api, role, frozen, entry, record)
    require(canonical(original["data"]) == canonical(checked), "Capture replay drift: "+key)
    joint.expect(checked, schema="RVX.JointSceneLaunch.v1", prefix=prefix, runId=key, role=role, backend=api,
                 scene=SCENES[nick][0], host=frozen["host"], commit=frozen["commit"])
    check_window(checked["frames"], role == "joint")
    proof, = [p for p in joint.active(ledger)["evidence"] if p["verificationId"] == key]
    pin = joint.checksum(proof["artifactSha256"], key)
    joint.checked_bytes(path, pin)
    return checked, pin


def paired(left, right):
    fields = ("tick", "requestId", "camera", "jitterPixels", "clipMatrixWords", "visibilityDigest",
              "commandDigest", "indexDigest", "visibleSourceOrdinalsSha256", "selected", "omitted")
    require(len(left) == len(right) == len(TICKS), "Missing transport arm frames")
    for a, b in zip(left, right, strict=True):
        require(all(canonical(a[key]) == canonical(b[key]) for key in fields),
                "The two transport arms do not share the same projected source geometry")


def collect(joint, ledger, prefix):
    require(prefix in MATRIX_PREFIXES and joint.SELECTION == {k:v[1] for k,v in SCENES.items()} and
            joint.NAMES == {k:v[0] for k,v in SCENES.items()} and joint.WINDOW == 3 and joint.FRAME == 120 and
            joint.QHD == dict(width=EXTENT[0], height=EXTENT[1]), "Wrong capture contract")
    identity = joint.product(ledger, prefix, "gallery56d", live=False)
    launches, assets, spans = [], {}, []
    for nick in SCENES:
        source = None
        for api in BACKENDS:
            frozen, entry, record = joint.verify_product(ledger, prefix, identity, nick, api, live=False)
            arms = {}
            for role in ROLES:
                data, pin = registered_launch(joint, ledger, prefix, nick, role, api, frozen, entry, record)
                if source is None:
                    source = source_geometry(joint, record, nick, data["frames"][0]["geometry"])
                    assets[nick] = source["description"]
                start, end = (datetime.fromisoformat(data[k]) for k in ("start", "end"))
                require(start.utcoffset() is not None and end.utcoffset() is not None and start < end,
                        "Unbound capture interval")
                spans.append((start, end))
                frames = [measure(joint, source, row) for row in data["frames"]]
                arms[role] = frames
                launches.append(dict(launch=data["runId"], launchSha256=pin, scene=data["scene"], backend=api,
                                     role=role, host=data["host"], commit=data["commit"], files=data["files"],
                                     descriptorSha256=entry["descriptorSha256"], frames=frames))
            paired(arms["pages"], arms["joint"])
    spans.sort()
    require(len(spans) == 8 and all(a[1] < b[0] for a, b in zip(spans, spans[1:])) and
            len({entry["launch"] for entry in launches}) == 8 and sum(len(r["frames"]) for r in launches) == 24,
            "Missing, overlapping or duplicate capture")
    pins = {}
    for key in ("vg61b-pages", joint.preparation_label(prefix), prefix+"-input-archive", "gallery56d-input-archive"):
        proof, = [p for p in joint.active(ledger)["evidence"] if p["verificationId"] == key]
        pins[key] = joint.checksum(proof["artifactSha256"], key)
        joint.checked_bytes(joint.ROOT/proof["artifact"], pins[key])
    return dict(product=identity, inputHashes=pins, assets=assets, records=launches, launches=len(launches), frames=24)


def main():
    import joint_run as joint

    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--prefix", choices=MATRIX_PREFIXES, required=True)
    cli.add_argument("--output", type=Path, required=True)
    args = cli.parse_args()
    key = args.prefix+"-projection"
    relative = "build/RVXBatch01/"+key+".json"
    output = joint.ROOT/relative
    require(Path.cwd() == joint.ROOT and args.output.absolute() == output and not output.exists() and
            output.parent.resolve(strict=True) == joint.LAB, "Wrong workspace, duplicate or redirected output")
    fields = ["--prefix", args.prefix, "--output", relative]
    command = (f"& '{Path(sys.executable).as_posix()}' -B -X utf8 "
               "Tests/RenderQuality/VirtualGeometry/Delivery/page_projection.py " + " ".join(fields))
    ledger_bytes = joint.checked_bytes(joint.ROOT/"feature_list.json")
    ledger = joint.parse(ledger_bytes)
    feature = joint.active(ledger)
    task, = [t for t in feature["verification"] if t["id"] == key]
    joint.expect(task, required=True, command=command, expectedArtifact=relative)
    require(sys.argv[1:] == fields and not any(e["verificationId"] == key for e in feature["evidence"]),
            "Unexpected invocation or reused receipt")
    result = dict(schema="RVX.PageProjection.v1", prefix=args.prefix, ledgerSha256=sha(ledger_bytes),
                  passed=False, evidenceComplete=False, errors=[], visualApproval=False,
                  performanceQualification=False, diagnosticOnly=True, extent=list(EXTENT), ticks=list(TICKS),
                  projection=dict(precision="float64 over captured float32 row-major words",
                                  homogeneous="x,y in [-w,w], z in [0,w], w positive after clipping",
                                  minW=MIN_W, areaZeroPx2=AREA_ZERO, cutoffsPx2=list(BINS), cutoffBandPx2=BIN_BAND,
                                  maxHeroAxisPixels=PIXEL_TOLERANCE, maxHeroDepth=DEPTH_TOLERANCE,
                                  orientation="Top-left screen coordinates. Negative signed area is canonical front "
                                              "(CCW in Y-up NDC). Both selected instances have positive determinant."),
                  scope="Per original source face, after clipping, before back-face or depth tests. "
                        "Each surviving polygon contributes once. Sizes are continuous px², not GPU samples, "
                        "unique covered pixels, fragment work, timings or a software-rasterization recommendation.")
    errors = joint.ERRORS + (AttributeError, FloatingPointError, np.linalg.LinAlgError)
    try:
        result.update(collect(joint, ledger, args.prefix), evidenceComplete=True, passed=True)
    except errors as exc:
        result["errors"].append(f"{type(exc).__name__}: {exc}")
    joint.matrix.write_output(output, result)
    print(key, result["evidenceComplete"], result["passed"], result["errors"])
    return 0 if result["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
