"""Capture and audit the two DX12 Gorge cluster replay arms."""

import argparse
from collections import Counter
import csv
import os
from pathlib import Path
import re
import subprocess
import sys

import numpy as np

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
import query_rows
import run_gorge as gorge
from audit_gorge import raw_pixels
from run_order import LAYERS, cascades

sys.path.insert(0, str(HERE.parents[1]/"Velocity"))
from velocity_capture import exact_motion
from velocity_run import shader_inputs

HOME, ROOT, RELEASE, STOCK, TREE = gorge.HOME, gorge.ROOT, gorge.RELEASE, gorge.STOCK, gorge.TREE
require, digest, verify_pins, write = gorge.require, gorge.digest, gorge.verify_pins, gorge.write
TICKS = gorge.TICKS
STEM = gorge.STEM
MESH = gorge.PACKAGE/"cooked"/gorge.ASSET_ID/"scene.rvdeps/meshes.rva"
SOURCE_SHA = "d26acb330b34e52aa8b5205dedfbf959070e4f9ee52333cacafc53d0323b93c6"
TARGETS = {211: 460416, 212: 60522}
WALL_NODES = set(range(66, 83, 2))
ALL_NODES = set(range(66, 90))
SHA = re.compile("[0-9a-f]{64}")
DRAW_COLUMNS = ("frame", "completion", "node", "mesh", "materialSlot", "meshSlot", "meshGeneration",
                "inputCount", "submittedCount", "firstIndex", "originalBuffer", "boundBuffer", "decision",
                "qualified", "proofReused")
RANGE_COLUMNS = {"node", "indexCount", "firstIndex", "omittedClusters"}


def read(path):
    return query_rows.read_json(path.read_bytes())


def uint(value, label, minimum=0):
    return query_rows.uint(value, label, minimum)


def csv_rows(path, columns):
    with path.open(encoding="ascii", newline="") as file:
        reader = csv.reader(file, strict=True)
        require(tuple(next(reader, ())) == tuple(columns), f"Unexpected columns in {path.name}")
        for values in reader:
            require(len(values) == len(columns), f"Wrong column count in {path.name} line {reader.line_num}")
            yield dict(zip(columns, values, strict=True))


def ranges(data):
    require(isinstance(data, list) and len(data) == len(WALL_NODES), "Expected nine Gorge per-node ranges")
    lookup = {}
    selected = []
    for row in data:
        require(set(row) == RANGE_COLUMNS, "Wrong range schema")
        node, count, first, omitted = [uint(row[k], k) for k in ("node", "indexCount", "firstIndex", "omittedClusters")]
        require(node in WALL_NODES and node not in lookup and count % 3 == first % 3 == 0, "Bad node or IB alignment")
        if omitted:
            require(1 <= omitted <= 1199 and 0 < count < TARGETS[211] and
                    omitted <= (TARGETS[211]-count)//3 <= 128*omitted, "Invalid shortened index range")
            selected.append((first, first+count))
        else:
            require(first == count == 0, "An unshortened entry cannot reference the replay buffer")
        lookup[node] = row
    end = 0
    for begin, upper in sorted(selected):
        require(begin == end, "Gap or alias between replay buffer ranges")
        end = upper
    require(end > 0, "Plan has no candidate range")
    return lookup, end * 4


def preflight(view, host, plan_tag):
    plan_root = HOME/plan_tag
    plan_path = plan_root/"plan.bin"
    plan_result = plan_root/"result.json"
    require(plan_root.resolve(strict=True) == plan_root, "Plan path is redirected")
    plan = read(plan_result)
    require(plan["schema"] == "RVX.Gorge.ClusterPlan.v1" and plan["view"] == view and
            plan["sourceSha256"] == SOURCE_SHA and SHA.fullmatch(plan["planSha256"]) and
            SHA.fullmatch(plan["bufferSha256"]), "Wrong pinned Gorge plan")
    _, expected_bytes = ranges(plan["ranges"])
    require(plan["indexBytes"] == expected_bytes and plan["marginPixels"] > .5, "Unbound index size or jitter margin")
    shader_root, shaders = shader_inputs(True)
    pins = {STOCK:digest(STOCK), MESH:SOURCE_SHA, plan_path:plan["planSha256"], plan_result:digest(plan_result),
            **gorge.pinned_assets(view), **shaders,
            **gorge.launcher_pins(Path(__file__).resolve(), Path(query_rows.__file__).resolve())}
    for name, value in plan["pins"].items():
        relative = Path(name)
        path = ROOT/relative
        require(not relative.is_absolute() and not relative.drive and ".." not in relative.parts and
                SHA.fullmatch(value) and pins.get(path, value) == value, "Drifted or external plan input")
        pins[path] = value
    require(any(p.name == "geometry.rvvg" for p in pins), "Missing V1 companion pin")
    exe = gorge.executable_for(host, pins)
    program = read(HOME/host/"result.json")
    needed = {"RainfallGorgeSample", "RenderSubsystem", "OpaquePass", "DepthPrepass", "ShadowPass",
              "DeferredRecipeFeatureAdapter", "ObjectVelocityPass", "SceneRenderer", "RenderUploadProcessor"}
    require(set(program["objects"]) == needed and exe.stem == "GorgeCluster" and
            not list(exe.parent.glob("*.dll")), "Expected the isolated attachment, velocity and cluster host")
    folder = exe.parent
    pins[exe.with_suffix(".map")] = program["mapSHA256"]
    for unit in program["objects"].values():
        obj = Path(unit["object"])
        require(obj.parent == folder, "External replacement object")
        pins[obj] = unit["objectSHA256"]
    for name, value in program["inputs"].items():
        path = Path(name)
        require(pins.get(path, value) == value, "Host links a different pinned input")
        pins[path] = value
    dlls = {p:digest(p) for p in RELEASE.glob("*.dll")}
    require(len(dlls) == 7, "Unexpected Release dependency inventory")
    pins.update(dlls)
    verify_pins(pins)
    return exe, plan_path, plan, shader_root, pins, gorge.revision()


def check_upload(report, plan, arm):
    by_node, size = ranges(plan["ranges"])
    require(report["schema"] == "RVX.Gorge.ClusterReplay.v1" and report["valid"] is True and
            report["mode"] == arm and report["planSha256"] == plan["planSha256"] and
            report["bufferSha256"] == plan["bufferSha256"], "Host reports a different plan or uploaded payload")
    require(ranges(report["ranges"]) == (by_node, size) and report["selectedBytes"] == size,
            "Host replay ranges differ from the independent planned index stream")
    for key in ("meshSlot", "meshGeneration", "sourceRevision", "contentRevision", "uploadCompletion",
                "originalBuffer", "selectedBuffer", "frames", "draws"):
        uint(report[key], key, 1)
    require(report["originalBuffer"] != report["selectedBuffer"], "The replay buffer aliases the source IB")
    return by_node


def check_draws(rows, report, plan, arm):
    by_node = check_upload(report, plan, arm)
    seen, notes, previous = {}, Counter(), (0, 0)
    for raw in rows:
        row = {name:query_rows.csv_number(value, name) if name != "decision" else value
               for name, value in raw.items()}
        frame, node, mesh = (row[k] for k in ("frame", "node", "mesh"))
        point = row["completion"]
        require(node in ALL_NODES and mesh == (211 if node in WALL_NODES else 212) and
                row["inputCount"] == TARGETS[mesh] and row["qualified"] in (0, 1) and
                point > report["uploadCompletion"] and frame > 0 and
                (frame > previous[0] and point > previous[1] or (frame, point) == previous) and
                (frame, node) not in seen, "Invalid or duplicate runtime draw identity")
        require(all(row[k] > 0 for k in ("meshSlot", "meshGeneration", "materialSlot", "originalBuffer", "boundBuffer")),
                "Incomplete runtime IB or mesh/material handle")
        previous = frame, point
        decision = row["decision"]
        require(row["proofReused"] in (0, 1) and (not row["proofReused"] or decision == "selected"),
                "Reused exclusion proof on an incompatible range")
        if mesh == 211:
            source = by_node[node]
            require(row["originalBuffer"] == report["originalBuffer"] and
                    row["meshSlot"] == report["meshSlot"] and row["meshGeneration"] == report["meshGeneration"],
                    "A Gorge draw used another source mesh generation")
            if arm == "source":
                allowed = {"source"}
            elif source["indexCount"]:
                allowed = {"selected", "transform-fallback", "projection-fallback"}
            else:
                allowed = {"full-range"}
        else:
            source = None
            allowed = {"control"}
            require(row["originalBuffer"] not in (report["originalBuffer"], report["selectedBuffer"]),
                    "Mesh 212 shares the source or replay buffer for 211")
        require(decision in allowed, "Draw decision is inconsistent with the arm and selected range")
        if decision == "selected":
            expected = (source["indexCount"], source["firstIndex"], report["selectedBuffer"])
        else:
            expected = (TARGETS[mesh], 0, row["originalBuffer"])
        require(tuple(row[k] for k in ("submittedCount", "firstIndex", "boundBuffer")) == expected,
                "Unexpected index count, startIndex or IB identity")
        seen[frame, node] = row
        notes[decision] += 1
    require(len(seen) == report["draws"] and len({key[0] for key in seen}) <= report["frames"],
            "Incomplete per-draw runtime replay")
    return seen, dict(notes)


def capture_query_rows(path, frames, draws, view):
    raw = csv_rows(path, query_rows.HEADER)
    physical = {f["frameSequence"]: f for f in frames}
    groups = {}
    for row in raw:
        current = {k:query_rows.csv_number(row[k], k) for k in query_rows.REQUIRED_INT}
        sequence, layer = current["sequence"], current["layer"]
        require(sequence in physical and layer in query_rows.LAYERS and
                current["request"] == physical[sequence]["requestId"], "Foreign query capture frame or layer")
        group = groups.setdefault((sequence, layer), [])
        require(current["draw"] == len(group), "Missing or duplicated query entry")
        if current["mesh"]:
            require(current["mesh"] in TARGETS and current["node"] in ALL_NODES and layer in (1, 2, 3, 4),
                    "Unknown Gorge node, mesh or layer")
            ia = query_rows.csv_number(row["iaVertices"], "iaVertices")
            primitives = query_rows.csv_number(row["iaPrimitives"], "iaPrimitives")
            require(current["indexCount"] > 0 and current["indexCount"] % 3 == 0 and
                    ia == current["indexCount"] and primitives * 3 == ia and
                    current["submesh"] == current["vertexOffset"] ==
                    current["firstInstance"] == 0 and current["instances"] == 1,
                    "GPU query disagrees with the recorded draw")
            if layer == 1:
                record = draws.get((sequence, current["node"]))
                require(record is not None and record["qualified"] == 1 and
                        record["firstIndex"] == current["firstIndex"] and
                        record["submittedCount"] == ia and record["completion"] == current["completion"] and
                        all(record[k] == current[k] for k in ("mesh", "materialSlot", "meshSlot", "meshGeneration")),
                        "GBuffer IA counters and actual submitted range disagree")
            else:
                require(ia == TARGETS[current["mesh"]] and current["firstIndex"] == 0,
                        "The original shadow draw range changed")
        group.append(current)

    results = {}
    for seq in physical:
        summaries = {}
        completion = set()
        for layer, (count, expected_nodes) in enumerate(LAYERS[view], start=1):
            group = groups.get((seq, layer), [])
            require(len(group) == count and all(row["drawCount"] == len(group) for row in group),
                    "Unexpected physical draw count in GBuffer or shadow layer")
            target = [row for row in group if row["mesh"]]
            nodes = [r["node"] for r in target]
            require(sorted(nodes) == sorted(n+1 for n in expected_nodes), "Gorge target draw membership changed")
            if layer == 1:
                expected = {node for sequence, node in draws if sequence == seq}
                require(set(nodes) == expected, "GBuffer query and submission node inventories differ")
            completion.update(row["completion"] for row in group)
            identity = ("mesh", "node", "geometryAsset", "materialAsset", "submesh", "instances")
            summaries[str(layer)] = [dict(identity=tuple(row[k] for k in identity),
                                           count=row["indexCount"]) for row in group]
        require(len(completion) == 1, "Multiple completion values in one capture")
        results[seq] = dict(completion=completion.pop(), layers=summaries)
    return results


def run_arm(folder, view, arm, exe, plan_path, plan, shader_root, pins, commit):
    verify_pins(pins)
    folder.mkdir()
    run_id = f"gorge-cluster-{folder.parent.name}-{arm}"
    scene = gorge.stock_control.Scene(gorge.SCENE_ID, view, TICKS[-1], len(TICKS),
                                    gorge.PACKAGE.name, gorge.ASSET_ID, gorge.SEED)
    args = gorge.stock_control.arguments(scene, folder)
    args[args.index("--cooked-shader-root") + 1] = str(shader_root)
    settings = dict(RVX_VALIDATION_PRESET=gorge.PRESET, RVX_VALIDATION_SOURCE_COMMIT=commit,
                    RVX_VALIDATION_RUN_ID=run_id, RVX_DX12_DEBUG_QUEUE_REPORT_PATH=str(folder/"native.json"),
                    RVX_N0_MODE="stats", RVX_N0_OUTPUT=str(folder/"queries.csv"),
                    RVX_C7_OUTPUT=str(folder/"velocity.csv"), RVX_GORGE_CLUSTER_PLAN=str(plan_path),
                    RVX_GORGE_CLUSTER_SHA256=plan["planSha256"], RVX_GORGE_CLUSTER_MODE=arm,
                    RVX_GORGE_CLUSTER_REPORT=str(folder/"clusters.csv"))
    env = {k:v for k, v in os.environ.items() if not k.upper().startswith("RVX_")}
    env["PATH"] = os.pathsep.join([str(RELEASE), str(TREE/"vcpkg_installed/x64-windows/bin"), env["PATH"]])
    write(folder/"launch.json", dict(executable=str(exe), executableSha256=pins[exe], args=args,
                                  settings=settings, inputPins={str(p):value for p, value in pins.items()}))
    with (folder/"stdout.log").open("xb") as output:
        subprocess.run(args, executable=str(exe), cwd=RELEASE, env={**env, **settings}, stdout=output,
                       stderr=subprocess.STDOUT, timeout=600, check=True)


def audit_arm(folder, view, arm, shader_root, plan, diagnostics):
    launch = read(folder/"launch.json")
    native = gorge.stock_control.validate_native(folder)
    require(not re.search(rb"\[(?:RHI|CORE|RENDER)\]\s+\[(?:error|critical)\]",
                          (folder/"stdout.log").read_bytes(), re.I), "Renderer logged an error during cluster replay")
    frames = gorge.validate_window(folder, launch["settings"], shader_root, view)
    upload = read(folder/"cluster-upload.json")
    draws, counts = check_draws(csv_rows(folder/"clusters.csv", DRAW_COLUMNS), upload, plan, arm)
    queries = capture_query_rows(folder/"queries.csv", frames, draws, view)
    motion = exact_motion(folder/"velocity.csv", frames)
    velocity_columns = ("sequence", "request", "completion", "width", "height", "format", "rowBytes", "sha256", "nonzero")
    velocity = dict((int(row["sequence"]), int(row["completion"]))
                    for row in csv_rows(folder/"velocity.csv", velocity_columns))
    evidence = []
    for index, frame in enumerate(frames):
        seq, request = (frame[k] for k in ("frameSequence", "requestId"))
        require(queries[seq]["completion"] == velocity[seq], "Velocity and geometry readbacks belong to different submissions")
        attachment_paths = [folder/f"gbuffer-{request}-{i}.bin" for i in range(5)]
        (_, _, _, material, depth) = raw_pixels(folder, request)
        depth = depth.view("<f4")
        require(np.isfinite(depth).all() and np.all((depth >= 0) & (depth <= 1)), "Invalid native D32")
        selected = [row for (sequence, _), row in draws.items() if sequence == seq]
        slots = {mesh: {d["materialSlot"] for d in selected if d["mesh"] == mesh} for mesh in TARGETS}
        require(all(len(v) == 1 for v in slots.values()) and slots[211] != slots[212] and
                all(np.any(material == next(iter(v))) for v in slots.values()), "Missing target GBuffer material coverage")
        shadows = cascades(folder/f"csm-{request}.csv")
        evidence.append(dict(tick=frame["tick"], completion=velocity[seq], motion=motion[index], shadows=shadows,
                             attachmentHashes=[digest(p) for p in attachment_paths],
                             color=frame["imageSha256"].lower(), queries=queries[seq]["layers"],
                             draws=selected, materialPixels={str(mesh):int((material == next(iter(slot))).sum())
                                                             for mesh, slot in slots.items()}))
    diagnostics.update(native=native, upload=upload, decisions=counts, frames=frames, evidence=evidence)
    expected = {"stdout.log", "launch.json", "native.json", "velocity.csv", "clusters.csv", "cluster-upload.json",
                "queries.csv", STEM+".json", STEM+"-window.json"}
    expected.update(frame["image"] for frame in frames)
    for frame in frames:
        expected.update(f"gbuffer-{frame['requestId']}-{i}.bin" for i in range(5))
        expected.add(f"csm-{frame['requestId']}.csv")
    files = {p.name:digest(p) for p in folder.iterdir() if p.is_file()}
    require(files.keys() == expected, f"Unexpected cluster capture inventory: {files.keys() ^ expected}")
    diagnostics["files"] = files


def compare(source_folder, replay_folder, source, replay):
    findings = []
    differences = []
    planned, _ = ranges(replay["upload"]["ranges"])
    for old, new, before, after in zip(source["frames"], replay["frames"], source["evidence"],
                                      replay["evidence"], strict=True):
        tick = old["tick"]
        expected = [key for key in gorge.RENDER_REPLAY_FIELDS if old[key] != new[key]]
        a = raw_pixels(source_folder, old["requestId"])
        b = raw_pixels(replay_folder, new["requestId"])
        names = ("albedo", "normal", "emissive", "material", "depth")
        attachments = {}
        for i, name in enumerate(names):
            mismatches = int(np.count_nonzero(a[i] != b[i]))
            hash_matched = before["attachmentHashes"][i] == after["attachmentHashes"][i]
            require(hash_matched == (mismatches == 0), "Attachment hash or pixel report drift")
            attachments[name] = dict(pixels=mismatches, source=before["attachmentHashes"][i],
                                     replay=after["attachmentHashes"][i])
        layer_differences = {}
        for layer, first in before["queries"].items():
            second = after["queries"][layer]
            identity_mismatches = sum(l["identity"] != r["identity"] for l, r in zip(first, second, strict=True))
            index_mismatches = sum(l["count"] != r["count"] for l, r in zip(first, second, strict=True)
                                   if layer != "1" or l["identity"][0] != 211)
            layer_differences[layer] = dict(identity=identity_mismatches, outOfScopeIndices=index_mismatches)
        shadows = [a == b for a, b in zip(before["shadows"], after["shadows"], strict=True)]
        velocity = all(before["motion"][k] == after["motion"][k] for k in ("velocity", "active", "draws"))
        color = before["color"] == after["color"]
        scoped = [r for r in after["draws"] if r["mesh"] == 211]
        saved = sum(r["inputCount"] - r["submittedCount"] for r in scoped)
        expected_nodes = {row["node"] for row in scoped if planned[row["node"]]["indexCount"]}
        selected_nodes = {r["node"] for r in scoped if r["decision"] == "selected"}
        fallback = {r["node"]:r["decision"] for r in scoped if r["decision"].endswith("fallback")}
        differences.append(dict(tick=tick, viewState=expected, attachments=attachments, csm=shadows,
                                velocity=velocity, color=color, drawLayers=layer_differences, fallback=fallback,
                                savedMainTriangles=saved//3, selectedNodes=sorted(selected_nodes),
                                expectedSelectedNodes=sorted(expected_nodes)))
        if expected or any(d["pixels"] for d in attachments.values()) or not all(shadows) or not velocity or not color:
            findings.append(f"Frame {tick} differs from the source capture")
        if any(value for row in layer_differences.values() for value in row.values()):
            findings.append(f"Frame {tick} changed draw order, source identity or an out-of-scope index range")
        if selected_nodes != expected_nodes or fallback or (expected_nodes and not saved):
            findings.append(f"Frame {tick} did not exercise all planned, visible shortened ranges")
    return differences, findings


def run(view, tag, host, plan):
    require(__debug__ and os.name == "nt" and Path.cwd().resolve() == ROOT and HOME.resolve() == HOME and
            all(re.fullmatch(gorge.NAME_PATTERN, name) for name in (tag, host, plan)) and
            len({tag, host, plan}) == 3, "Use separate, local N0 tags at the checkout root")
    folder = HOME/tag
    folder.mkdir()
    result = dict(schema="RVX.Gorge.ClusterCapture.v1", view=view, passed=False, arms={}, errors=[], comparisons=[])
    try:
        exe, plan_path, expected, shader_root, pins, commit = preflight(view, host, plan)
        result.update(sourceCommit=commit, hostSha256=pins[exe], planSha256=expected["planSha256"],
                      planReportSha256=pins[plan_path.parent/"result.json"])
        for arm in ("source", "replay"):
            path = folder/arm
            current = {}
            result["arms"][arm] = current
            try:
                run_arm(path, view, arm, exe, plan_path, expected, shader_root, pins, commit)
                audit_arm(path, view, arm, shader_root, expected, current)
                print(f"{arm} {view}: verified native capture and recorded IB ranges", flush=True)
            except (OSError, ValueError, KeyError, AssertionError, subprocess.SubprocessError) as error:
                result["errors"].append(f"{arm}: {type(error).__name__}: {error}")
        verify_pins(pins)
        require(gorge.revision() == commit, "The source revision changed during cluster replay")
        if not result["errors"]:
            result["comparisons"], findings = compare(folder/"source", folder/"replay", **result["arms"])
            result["errors"].extend(findings)
            result["selectedFrames"] = sum(bool(row["selectedNodes"]) for row in result["comparisons"])
            result["expectedSelectedFrames"] = sum(bool(row["expectedSelectedNodes"]) for row in result["comparisons"])
        result["passed"] = not result["errors"]
    except (OSError, ValueError, KeyError, AssertionError, subprocess.SubprocessError) as error:
        result["errors"].append(f"{type(error).__name__}: {error}")
    finally:
        write(folder/"result.json", result)
    for finding in result["errors"]:
        print(finding, file=sys.stderr)
    print(folder/"result.json")
    return 0 if result["passed"] else 1


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("view", choices=("hero", "forest"))
    parser.add_argument("tag")
    parser.add_argument("--host", required=True)
    parser.add_argument("--plan", required=True)
    raise SystemExit(run(**vars(parser.parse_args())))
