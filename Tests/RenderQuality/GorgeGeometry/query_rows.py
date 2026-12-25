"""Verify one native Gorge query capture; run with CAPTURE PROJECTION_JSON."""

import argparse
import csv
from hashlib import sha256
import io
import json
import math
from pathlib import Path
import re


TICKS = (22, 23, 24)
CAPACITY = 24
LAYERS = {1: "gbuffer", 2: "cascade0", 3: "cascade1", 4: "cascade2", 5: "forwardSpecial"}
REQUIRED_LAYERS = tuple(LAYERS)[:-1]
MESHES = {211: (153472, 11, 9), 212: (20174, 12, 15)}
CPU = ("visibilityNs", "prepareNs", "graphBuildNs", "graphCompileNs", "recordNs", "submitNs", "presentNs")
STATS = ("iaVertices", "iaPrimitives", "vs", "clipIn", "clipOut", "ps", "samples")
TIME = ("start", "end", "drawTicks")
MATRIX = tuple(f"m{i}" for i in range(16))
IDENTITY = ("graph", "generation", "epoch", "view")
ARGS = ("indexCount", "instances", "firstIndex", "vertexOffset", "firstInstance")
DRAW = ("layer", "draw", "drawCount", "geometryAsset", "materialAsset", "object", "meshSlot", "meshGeneration",
        "materialSlot", "materialGeneration", "submesh", "source", "ordinal", *ARGS, "mesh", "node")
HEADER = ("sequence", "request", "completion", *CPU, *IDENTITY, *DRAW, "frequency", "passTicks", "query",
          *STATS, *TIME, "reverse", *MATRIX)
UINT32 = {"view", "layer", "meshSlot", "meshGeneration", "materialSlot", "materialGeneration", "submesh",
          "source", "ordinal", "indexCount", "instances", "firstIndex", "firstInstance", "mesh", "node"}
REQUIRED_INT = HEADER[:HEADER.index("query")]
WRAP = 1 << 64
SHA = re.compile(r"[0-9a-f]{64}\Z")
INTEGER = re.compile(r"-?(0|[1-9][0-9]*)\Z")
FLOAT = re.compile(r"-?(?:[0-9]+(?:\.[0-9]*)?|\.[0-9]+)(?:[eE][+-]?[0-9]+)?\Z")
WINDOW = "rainfall-gorge-deferred-window.json"


def require(condition, message):
    if not condition:
        raise ValueError(message)


def json_objects(pairs):
    result = dict(pairs)
    require(len(result) == len(pairs), "duplicate JSON fields")
    return result


def json_constant(token):
    raise ValueError(f"Invalid JSON constant {token}")


def read_json(data):
    return json.loads(data, object_pairs_hook=json_objects, parse_constant=json_constant)


def content_digest(data):
    return sha256(data).hexdigest()


def signature(value):
    return content_digest(json.dumps(value, ensure_ascii=True, separators=(",", ":"), allow_nan=False).encode("ascii"))


def fields(row, names):
    return tuple(row[name] for name in names)


def uint(value, name, minimum=0, maximum=WRAP-1):
    require(type(value) is int and minimum <= value <= maximum, f"invalid {name}")
    return value


def csv_number(text, field):
    require(INTEGER.fullmatch(text), f"invalid {field}")
    value = int(text)
    if field == "vertexOffset":
        require(-(1 << 31) <= value < 1 << 31, "invalid vertexOffset")
        return value
    return uint(value, field, maximum=(1 << 32)-1 if field in UINT32 else WRAP-1)


def finite(value):
    return type(value) in (int, float) and -1.e10 < value < 1.e10


def matrix_from_projection(value):
    require(isinstance(value, list) and len(value) == 4 and
            all(isinstance(row, list) and len(row) == 4 for row in value), "expected four matrix rows")
    flat = tuple(v for row in value for v in row)
    require(all(finite(v) for v in flat) and flat[-4:] == (0, 0, 0, 1), "invalid projected world matrix")
    return flat


def projection_instances(projection, view):
    require(projection["schema"] == "RVX.N0.GeometryProjection.v1" and projection["extent"] == [2560, 1440] and
            projection["camera"]["id"] == view, "projection and capture disagree")
    mesh_rows = projection["meshes"]
    require(len(mesh_rows) == len(MESHES) and {m["meshIndex"] for m in mesh_rows} == MESHES.keys(),
            "unexpected projection meshes")
    for mesh in mesh_rows:
        expected = MESHES[mesh["meshIndex"]]
        require(fields(mesh, ("triangles", "materialIndex")) == expected[:2], "unexpected source mesh or material")
    lookup = {mesh: {} for mesh in MESHES}
    all_nodes = set()
    for instance in projection["instances"]:
        mesh = instance["meshIndex"]
        node = uint(instance["nodeIndex"], "source node index")
        require(mesh in MESHES and node not in all_nodes and instance["meshOrdinal"] == instance["submeshIndex"] == 0 and
                instance["modelAssetId"] == "rainfall-gorge-v1" and instance["materialIndex"] == MESHES[mesh][1] and
                type(instance["sourceNodeName"]) is str and bool(instance["sourceNodeName"]) and
                instance["sourceNodeChain"][-1] == node, "invalid or repeated projected instance")
        matrix = matrix_from_projection(instance["worldMatrix"])
        det = instance["worldDeterminant"]
        require(finite(det) and det != 0, "invalid source winding")
        lookup[mesh][node] = (matrix, int(det < 0), instance["sourceNodeName"])
        all_nodes.add(node)
    require(all(len(lookup[mesh]) == values[2] for mesh, values in MESHES.items()), "missing projected rock instances")
    return lookup


def capture_frames(result, projection, *, omit_wall=False):
    require(result["schema"] == "RVX.GorgeGeometry.Capture.v1" and result["passed"] is True and
            result["mode"] in ("stats", "time", "pass") and result["view"] in ("hero", "forest"), "wrong capture receipt")
    require(type(omit_wall) is bool and (not omit_wall or result["view"] == "forest"),
            "Only Forest may omit a wall packet")
    frames = result["frames"]
    require(tuple(frame["tick"] for frame in frames) == tuple(frame["tick"] for frame in projection["frames"]) == TICKS,
            "wrong capture tick window")
    identities = ("sceneRuntimeId", "cameraIdentity", "sourceSceneRevision", "surfaceGeneration", "configurationRevision")
    sequences, requests = [], []
    for frame, expected in zip(frames, projection["frames"], strict=True):
        sequences.append(uint(frame["frameSequence"], "frameSequence", 1))
        requests.append(uint(frame["requestId"], "requestId", 1))
        for name in identities:
            uint(frame[name], name, 1)
        require(fields(frame, identities) == fields(frames[0], identities), "frame identity changed within capture")
        opaque = uint(frame["opaqueDraws"], "opaqueDraws", 1)
        shadow = uint(frame["shadowDraws"], "shadowDraws", 1)
        submission = frame["submission"]
        require(uint(frame["localShadowDraws"], "localShadowDraws") == 0 and frame["fallbackUsed"] is False and
                fields(submission, ("selectedTier", "executedTier", "tierFallbackReason")) == ("Direct", "Direct", "None") and
                uint(submission["directOpaqueDraws"], "directOpaqueDraws") == opaque and
                all(uint(submission[k], k) == 0 for k in ("indirectOpaqueBatches", "indirectSourcePackets")),
                "capture did not use the required Direct directional workload")
        jitter = fields(frame, ("jitterX", "jitterY"))
        require(all(finite(v) and abs(v) <= .5 for v in jitter) and list(jitter) == expected["jitterPixels"] and
                expected["observedSceneDrawTotals"] == {"opaque": opaque + int(omit_wall), "shadow": shadow} and
                (not omit_wall or frame["visibleObjects"] == opaque == 424),
                "capture jitter or workload differs from stock projection")
    require(sequences == list(range(sequences[0], sequences[0]+len(TICKS))) and len(set(requests)) == len(TICKS),
            "duplicate capture request or discontinuous frames")
    return frames


def query_values(raw, row, mode, query):
    target = row["mesh"] != 0
    active = target and mode != "pass"
    needed = ("query", *(STATS if mode == "stats" else TIME)) if active else ()
    for name in ("query", *STATS, *TIME):
        if name in needed:
            row[name] = csv_number(raw[name], name)
        else:
            require(raw[name] == "", f"unexpected {name} without an active {mode} query")
    if active:
        require(row["query"] == query and query < CAPACITY, "misordered, duplicate or out-of-range query slot")
    if active and mode == "stats":
        require(row["iaVertices"] == row["indexCount"] and row["iaPrimitives"] == row["indexCount"]//3 and row["vs"] > 0,
                "statistics do not describe the indexed target draw")
    if active and mode == "time":
        require((row["end"]-row["start"]) % WRAP == row["drawTicks"] <= row["passTicks"], "invalid draw timestamp span")


def draw_row(raw, mode, query, lookup, wall_count=460416):
    row = {name: csv_number(raw[name], name) for name in REQUIRED_INT}
    require(row["geometryAsset"] > 0 and row["object"] > 0 and row["instances"] == 1 and row["indexCount"] > 0 and
            row["meshSlot"] > 0 and row["meshGeneration"] > 0, "missing Direct indexed draw identity")
    material = fields(row, ("materialAsset", "materialSlot", "materialGeneration"))
    require(not any(material) or all(material), "incomplete material identity")
    require((row["node"] > 0) == (row["mesh"] > 0), "partial rock identity")
    query_values(raw, row, mode, query)
    if row["mesh"] == 0:
        require(not any(raw[name] for name in ("reverse", *MATRIX)), "non-target draw has a world matrix or winding")
        row["sourceNodeIndex"] = None
        return row

    mesh = row["mesh"]
    require(mesh in lookup and row["layer"] in REQUIRED_LAYERS and
            fields(row, ("submesh", "firstIndex", "vertexOffset", "firstInstance")) == (0, 0, 0, 0) and
            row["indexCount"] == (wall_count if mesh == 211 and row["layer"] == 1 else 3*MESHES[mesh][0]) and
            all(material), "invalid target draw identity or arguments")
    require(raw["reverse"] in ("0", "1") and all(FLOAT.fullmatch(raw[name]) for name in MATRIX), "missing target world matrix")
    reverse = int(raw["reverse"])
    matrix = tuple(float(raw[name]) for name in MATRIX)
    require(all(finite(v) for v in matrix), "nonfinite or invalid target world matrix")
    matches = [(node, name) for node, (world, winding, name) in lookup[mesh].items()
               if all(math.isclose(actual, expected, rel_tol=2.e-6, abs_tol=1.e-5)
                      for actual, expected in zip(matrix, world, strict=True)) and reverse == winding]
    require(len(matches) == 1, "target transform or winding does not identify exactly one projected node")
    row["sourceNodeIndex"], row["sourceNodeName"] = matches[0]
    row["reverse"] = reverse
    return row


def parse_groups(text, mode, lookup, wall_count=460416):
    reader = csv.reader(io.StringIO(text, newline=""), strict=True)
    require(tuple(next(reader, ())) == HEADER, "unexpected query CSV header")
    groups, current, query = {}, None, 0
    for values in reader:
        try:
            require(len(values) == len(HEADER), "wrong CSV column count")
            require(tuple(values) != HEADER, "unexpected repeated query CSV header")
            raw = dict(zip(HEADER, values, strict=True))
            key = (csv_number(raw["sequence"], "sequence"), csv_number(raw["layer"], "layer"))
            require(key[1] in LAYERS, "unexpected deferred layer (independent depth is disabled)")
            if key != current:
                require(current is None or key > current, "disordered frame or layer group")
                groups[key], current, query = [], key, 0
            row = draw_row(raw, mode, query, lookup, wall_count)
            require(row["draw"] == len(groups[key]), "lost, repeated or unordered draw in layer")
            groups[key].append(row)
            query += row["mesh"] != 0
        except ValueError as error:
            raise ValueError(f"queries.csv line {reader.line_num}: {error}") from error
    require(groups, "empty query trace")
    return groups


def stable(mapping, key, value, error):
    require(mapping.setdefault(key, value) == value, error)


def bind_sources(groups):
    mesh_ids, nodes, runtime_nodes, objects = {}, {}, {}, {}
    draw_ranges = {}
    for rows in groups.values():
        for row in rows:
            mesh, node = fields(row, ("mesh", "sourceNodeIndex"))
            if not mesh:
                continue
            geometry = fields(row, ("geometryAsset", "meshSlot", "meshGeneration"))
            material = fields(row, ("materialAsset", "materialSlot", "materialGeneration"))
            stable(mesh_ids, mesh, (geometry, material), "target mesh or material handle changed")
            # Main-view LODs preserve the source asset and shadow buffer.
            # draw_row validates each range against its exact expected length.
            stable(draw_ranges, (mesh, row["layer"]), fields(row, ("indexCount", "firstIndex", "vertexOffset")),
                   "target draw range changed within a layer")
            stable(nodes, node, (row["node"], row["object"]), "projected node acquired a different runtime identity")
            stable(runtime_nodes, row["node"], node, "runtime source node aliases two projected nodes")
            stable(objects, row["object"], node, "render object aliases two projected nodes")
    geometry_assets = {value[0][0] for value in mesh_ids.values()}
    geometry_slots = {value[0][1] for value in mesh_ids.values()}
    material_assets = {value[1][0] for value in mesh_ids.values()}
    material_slots = {value[1][1] for value in mesh_ids.values()}
    require(all(len(ids) == len(mesh_ids) for ids in (geometry_assets, geometry_slots, material_assets, material_slots)),
            "two target meshes share a geometry or material identity")
    for rows in groups.values():
        for row in rows:
            if not row["mesh"]:
                require(row["geometryAsset"] not in geometry_assets and row["meshSlot"] not in geometry_slots and
                        row["materialAsset"] not in material_assets and row["materialSlot"] not in material_slots and
                        row["object"] not in objects, "target geometry, object or material slot is shared by a non-target draw")
    return ({str(mesh): dict(geometryAsset=g[0], meshSlot=g[1], meshGeneration=g[2], materialAsset=m[0],
                             materialSlot=m[1], materialGeneration=m[2]) for mesh, (g, m) in mesh_ids.items()},
            [dict(nodeIndex=node, runtimeSourceNode=ident[0], renderObject=ident[1]) for node, ident in sorted(nodes.items())])


def group_summary(rows, mode, object_labels):
    first = rows[0]
    require(all(row["drawCount"] == len(rows) for row in rows), "declared layer draw count differs from captured count")
    require(len({row["source"] for row in rows}) == len(rows) and
            len({fields(row, ("object", "submesh")) for row in rows}) == len(rows), "duplicate Direct packet in a layer")
    frequency, duration = fields(first, ("frequency", "passTicks"))
    require(all(fields(row, ("frequency", "passTicks")) == (frequency, duration) for row in rows), "layer timer changed")
    require((frequency == duration == 0) if mode == "stats" else frequency > 0 and 0 < duration < WRAP//2,
            "invalid mode or pass timer")
    target = [row for row in rows if row["mesh"]]
    if mode == "time" and target:
        zero = target[0]["start"]
        previous_end = 0
        for row in target:
            start, end = ((row[key]-zero) % WRAP for key in ("start", "end"))
            require(previous_end <= start <= end <= duration and end-start == row["drawTicks"],
                    "ordered draw timestamps exceed the pass interval")
            previous_end = end

    by_mesh = {}
    for mesh in MESHES:
        selected = [row for row in target if row["mesh"] == mesh]
        per_draw = []
        for row in selected:
            draw = {key: row[key] for key in ("draw", "source", "ordinal", "sourceNodeIndex", "sourceNodeName", *ARGS)}
            if mode == "stats":
                draw.update(query=row["query"], counters={key: row[key] for key in STATS})
            elif mode == "time":
                draw.update(query=row["query"], drawTicks=row["drawTicks"], drawMs=row["drawTicks"]*1000/frequency)
            per_draw.append(draw)
        summary = dict(drawCount=len(selected), submittedTriangles=sum(row["indexCount"]//3 for row in selected), draws=per_draw)
        if mode == "stats":
            summary["counters"] = {key: sum(row[key] for row in selected) for key in STATS}
        elif mode == "time":
            summary["drawTicks"] = sum(row["drawTicks"] for row in selected)
            summary["drawMs"] = summary["drawTicks"]*1000/frequency
        by_mesh[str(mesh)] = summary
    topology = []
    for row in rows:
        label = object_labels.setdefault(row["object"], len(object_labels))
        topology.append([label, row["sourceNodeIndex"], row.get("reverse"),
                         *fields(row, ("geometryAsset", "materialAsset", "submesh", "source", "ordinal", *ARGS))])
    return dict(drawCount=len(rows), targetDrawCount=len(target), byMesh=by_mesh,
                drawSignature=signature(topology), timestampFrequency=frequency or None,
                passTicks=duration if frequency else None, passMs=duration*1000/frequency if frequency else None)


def summarize_capture(result, text, projection, *, wall_count=460416, omit_wall=False):
    require(type(wall_count) is int and 0 < wall_count <= 460416 and wall_count % 3 == 0,
            "Invalid wall triangle count")
    require(not omit_wall or wall_count == 460416, "The bound experiment must preserve the original index range")
    frames = capture_frames(result, projection, omit_wall=omit_wall)
    mode, view = fields(result, ("mode", "view"))
    groups = parse_groups(text, mode, projection_instances(projection, view), wall_count)
    require({sequence for sequence, _ in groups} == {frame["frameSequence"] for frame in frames},
            "query trace does not cover all captured physical frames")
    materials, nodes = bind_sources(groups)
    summaries, object_labels = [], {}
    previous_completion = previous_epoch = 0
    frequencies = set()
    for frame in frames:
        sequence = frame["frameSequence"]
        by_layer = {layer: rows for (seq, layer), rows in groups.items() if seq == sequence}
        require(all(layer in by_layer for layer in REQUIRED_LAYERS), "missing GBuffer or directional cascade layer")
        first = by_layer[1][0]
        prefix = ("sequence", "request", "completion", *CPU, *IDENTITY)
        require(first["request"] == frame["requestId"] and first["completion"] > previous_completion and
                first["epoch"] > previous_epoch and first["graph"] > 0 and first["generation"] > 0 and first["view"] == 0,
                "request, completion or graph recording identity mismatch")
        require(all(fields(row, prefix) == fields(first, prefix) for rows in by_layer.values() for row in rows),
                "recording or CPU scope changed within a captured frame")
        previous_completion, previous_epoch = fields(first, ("completion", "epoch"))
        require(sum(len(by_layer[layer]) for layer in (1, 5) if layer in by_layer) == frame["opaqueDraws"] and
                sum(len(by_layer[layer]) for layer in (2, 3, 4)) == frame["shadowDraws"],
                "recorded layers disagree with presented draw totals")
        if omit_wall:
            wall = {row["sourceNodeIndex"] for row in by_layer[1] if row["mesh"] == 211}
            control = {row["sourceNodeIndex"] for row in by_layer[1] if row["mesh"] == 212}
            require(len(wall) == 6 and 79 not in wall and len(control) == 14 and
                    all(any(row["mesh"] == 211 and row["sourceNodeIndex"] == 79 for row in by_layer[layer])
                        for layer in (3, 4)), "Wrong main-view omission or missing node 79 in the shadow layers")
        layers = {LAYERS[layer]: group_summary(rows, mode, object_labels) for layer, rows in by_layer.items()}
        frequencies.update(layer["timestampFrequency"] for layer in layers.values())
        stable_frame = [frame["tick"], frame["jitterX"], frame["jitterY"],
                        [(name, layer["drawSignature"]) for name, layer in layers.items()]]
        summaries.append(dict(tick=frame["tick"], frameSequence=sequence, requestId=first["request"],
                              completionValue=first["completion"], graphIdentity=dict(zip(IDENTITY, fields(first, IDENTITY))),
                              cpuNs={key: first[key] for key in CPU}, layers=layers, drawSignature=signature(stable_frame)))
    require(len(frequencies) == 1, "Graphics timestamp frequency changed within capture")
    return dict(schema="RVX.N0.GorgeQuerySummary.v1", mode=mode, view=view, frames=summaries,
                targetMaterials=materials, sourceNodes=nodes,
                cpuScope="host frame phases including query instrumentation and capture; repeated in each CSV draw",
                cpuRangesNs={key: dict(min=min(f["cpuNs"][key] for f in summaries),
                                       max=max(f["cpuNs"][key] for f in summaries)) for key in CPU},
                drawSignature=signature([view, [f["drawSignature"] for f in summaries]]))


def read_capture(directory: Path, projection: dict, *, wall_count=460416, omit_wall=False) -> dict:
    """Read a hash-bound run_gorge receipt and validate its CSV against the stock CPU projection."""
    receipt_bytes = (directory/"result.json").read_bytes()
    try:
        result = read_json(receipt_bytes)
        files = result["files"]
        captured = {}
        for name in ("queries.csv", WINDOW, "launch.json"):
            data = (directory/name).read_bytes()
            require(SHA.fullmatch(files[name]) and content_digest(data) == files[name], f"{name} digest mismatch")
            captured[name] = data
        launch = read_json(captured["launch.json"])
        settings, input_pins = fields(launch, ("settings", "inputPins"))
        require(launch["mode"] == settings["RVX_N0_MODE"] == result["mode"] and launch["view"] == result["view"] and
                settings["RVX_VALIDATION_SOURCE_COMMIT"] == result["sourceCommit"] and
                launch["executableSha256"] == result["executableSha256"] and
                launch["changedPrograms"] == result["changedPrograms"] and
                Path(settings["RVX_N0_OUTPUT"]).name == "queries.csv", "capture receipt and launch provenance disagree")
        setting = settings.get("RVX_N1_BOUNDS")
        if setting is not None or omit_wall:
            require(setting in ("base", "dop") and omit_wall == (setting == "dop" and result["view"] == "forest"),
                    "Bound capture receipt and omission scope disagree")
        inputs = projection["inputs"]
        require(input_pins[inputs["window"]] == inputs["windowSha256"], "projection is not bound to the pinned stock window")
        window = read_json(captured[WINDOW])
        require(window["schema"] == "RVX.TemporalCaptureWindow" and type(window["schemaVersion"]) is int and
                window["schemaVersion"] == 1 and fields(window, ("width", "height")) == (2560, 1440) and
                window["frames"] == result["frames"], "receipt frames do not match the pinned capture window")
        report = summarize_capture(result, captured["queries.csv"].decode("ascii"), projection,
                                   wall_count=wall_count, omit_wall=omit_wall)
        return dict(report, receiptSha256=content_digest(receipt_bytes), queriesSha256=files["queries.csv"],
                    changedPrograms=result["changedPrograms"])
    except (KeyError, TypeError, IndexError, csv.Error) as error:
        raise ValueError(f"Malformed Gorge capture at {directory}: {error}") from error


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("capture", type=Path)
    parser.add_argument("projection", type=Path)
    args = parser.parse_args()
    report = read_capture(args.capture, read_json(args.projection.read_bytes()))
    print(json.dumps(report, indent=2, allow_nan=False))


if __name__ == "__main__":
    main()
