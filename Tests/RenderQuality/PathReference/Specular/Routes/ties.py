"""Read-only replay of the six archived cold-pilot packages, two events each.

Use the recorded Windows assetRoot to reconstruct resource IDs. Only read
bytes from the archived app directory. --check never creates an artifact.
This is conditional attribution, not a rasterizer or a GPU draw-order trace.
"""
import argparse
from pathlib import Path, PureWindowsPath
import re
import sys

import numpy as np

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
import evidence
from evidence import HOME, capture, digest, read, readback, require, verify


SCHEMA = "RVX.Specular.PathTieReplay.v1"
ARMS = ("base", "on", "warm")
EVENTS = ("object", "cut")
ASSETS = "Assets/AuthoredLivingRoomCooked"
MODEL = "cooked/grey-white-room-v1/living_room_extended.rva"
ULP_WINDOW = 4


def resource_id(path):
    # ResourceRuntime/IResource.cpp GenerateResourceId. This archive is ASCII.
    h = 14695981039346656037
    for byte in str(path).encode("ascii"):
        h = ((h ^ byte) * 1099511628211) & 0xffffffffffffffff
    return h


def bind_app(root, archive, pins):
    stage = archive["stage"]
    for name, sha in stage.items():
        path = root/"app"/name
        require(path.is_relative_to(root/"app") and path.resolve(strict=True) == path and
                digest(path) == sha, "Changed or redirected archived input: "+name)
        pins[path] = sha
    model = root/"app"/ASSETS/MODEL
    require(model in pins and model.read_bytes().startswith(b"RVX_MODEL_ARTIFACT_V3\n"),
            "Unbound room artifact")
    fields = {}
    for line in model.read_bytes().splitlines():
        if line.startswith((b"meshArtifact=", b"materialArtifact", b"node.")):
            name, value = line.decode("ascii").split("=", 1)
            require(name not in fields, "Duplicate Cooked property")
            fields[name] = value
    count = int(fields["materialArtifactCount"])
    require(count == 19, "Unexpected room material count")
    materials = []
    for i in range(count):
        key = f"materialArtifact.{i}."
        relative = bytes.fromhex(fields[key+"path"]).decode("ascii")
        require(pins.get(model.parent/relative) == fields[key+"contentHash"], "Unbound material dependency")
        materials.append(relative)
    meshes = model.parent/bytes.fromhex(fields["meshArtifact"]).decode("ascii")
    require(meshes in pins, "Unbound mesh dependency")
    return model, materials, fields, meshes


def observation(root, row, archive, app, pins):
    folder = evidence.frame(root, row, pins)
    sample = read(folder/"sample.json")
    receipt, diagnostics = sample["visualContractReceipt"], sample["renderDiagnostics"]
    execution = receipt["renderExecutionReceipt"]
    names = [name for feature in execution["features"] for name in feature["graphPassNames"]]
    require(sample["pass"] and sample["backend"] == archive["backend"] and sample["actualRenderPath"] == "direct"
            and sample["sampleName"] == "authored-living-room" and (sample["width"], sample["height"]) == (2560,1440)
            and sample["presentedFrameSequence"] == row["frame"] == receipt["captureCarryingFrameSequence"]
            and execution["presented"] and execution["executionSucceeded"] and receipt["satisfied"]
            and receipt["captureTick"] == row["tick"] == 118 and receipt["deterministicSeed"] == row["seed"] == 2603
            and names.count("GBufferPass") == 1 and not any("DepthPrepass" in k for k in names)
            and not diagnostics["opaqueInstancingBatchCount"] and diagnostics["presentedMaterialBindingsAvailable"]
            and not diagnostics["presentedMaterialBindingsOverflow"], "Unexpected presentation or draw path")
    slots = sorted(v["materialSlot"] for v in diagnostics["presentedMaterialBindings"])
    model, materials, _, _ = app
    require(len(slots) == len(materials) and slots == list(range(slots[0], slots[0]+len(slots))),
            "Cannot infer the archive's contiguous material slots")
    asset, = [a for a in sample["assets"] if a["role"] == "model"]
    original = PureWindowsPath(sample["assetRoot"])/MODEL
    identity = asset["expectedContentIdentity"]
    require(original.is_absolute() and str(original) == asset["path"] and asset["verified"] and
            identity == asset["observedContentIdentity"] and identity["digest"] == pins[model] and
            identity["byteCount"] == model.stat().st_size and identity["schemaVersion"] == identity["fileCount"] == 1
            and (identity["domain"], identity["scope"], identity["algorithm"]) ==
            ("cooked-artifact", "self-contained-artifact", "sha256"), "Model identity drift")
    # ResourceManager::BuildAssetResourceIdentity, type Model, default options,
    # verified self-contained Cooked artifact. CookedModelLoader appends #mesh_i.
    model_id = (str(original)+"#rvx_asset_9_0_0_1_content_1_2_1_1_"+identity["digest"]+
                "_"+str(identity["byteCount"])+"_1")
    ids = {slot: resource_id(original.parent/path) for slot, path in zip(slots, materials, strict=True)}
    track = evidence.track(folder, row)
    require(readback.validate(folder, row["frame"], archive["mode"], archive["samples"], archive["adaptive"])
            == row["signal"], "Unmatched retrace evidence")
    data = readback.read(folder)
    planes = {k: data[k].copy() for k in ("depth", "material", "guide")}
    info = dict(assetRoot=sample["assetRoot"], modelIdentity=model_id, frame=row["frame"],
                cameraSHA256=row["files"]["camera.bin"], slotBase=slots[0],
                draws=diagnostics["opaqueInstancingSubmittedDrawCount"])
    return dict(info=info, ids=ids, sensor=track[-1], data=planes, objects=row["controls"]["camera"]["objects"])


def translations(fields, objects):
    def vec(key, axes="xyz"):
        return np.array([float(fields[key+"."+c]) for c in axes], dtype=np.float32)
    positions = {}
    for node in range(66):
        key = f"node.{node}."
        require(np.array_equal(vec(key+"rotation", "wxyz"), [1,0,0,0]) and
                np.array_equal(vec(key+"scale"), [1,1,1]), "Expected translation-only room nodes")
        if node == 0:
            require(fields[key+"parent"] == "-1" and not vec(key+"position").any(), "Foreign root")
            continue
        i = int(fields[key+"meshIndex.0"])
        require(fields[key+"parent"] == "0" and fields[key+"meshIndexCount"] == "1" and i == node-1,
                "Unexpected mesh topology")
        positions[i] = vec(key+"position")
    if objects:
        stamp, = objects
        require(stamp["tick"] in (6,118) and stamp["delta"] == [0,0,.8] and
                [r["mesh"] for r in stamp["entities"]] == list(range(58,65)), "Unexpected object event")
        for r in stamp["entities"]:
            pos = positions[r["mesh"]]
            require(np.array_equal(pos, np.float32(r["before"])) and
                    np.array_equal(pos + np.float32(stamp["delta"]), np.float32(r["after"])) and
                    r["revisionAfter"] == r["revisionBefore"]+1, "Cooked/ECS transform mismatch")
            positions[r["mesh"]] = np.float32(r["after"])
    return np.stack(list(positions.values()))


def geometry(path, fields):
    raw = path.read_bytes()
    require(raw.startswith(b"RVX_MESH_PREBAKE_V1\n") and b"\nmeshCount=65\n" in raw[:256], "Unexpected meshes")
    for i in range(65):
        prefix = f"RVX_MESH_{i}_".encode()
        start = raw.index(prefix+b"BEGIN\n")
        marker = prefix+b"INDEX_DATA_BEGIN\n"
        end = raw.index(marker, start)
        header = dict(line.split("=", 1) for line in raw[start:end].decode("ascii").splitlines() if "=" in line)
        key = f"mesh.{i}."
        count, vertices = int(header[key+"indexCount"]), int(header[key+"vertexCount"])
        material = int(header[key+"subMesh.0.materialId"])
        require(header[key+"indexType"] == "UInt32" and header[key+"primitive"] == "Triangles" and
                header[key+"subMeshCount"] == "1" and header[key+"subMesh.0.baseVertex"] == "0" and
                header[key+"subMesh.0.indexOffset"] == "0" and int(header[key+"subMesh.0.indexCount"]) == count and
                material == int(fields[f"node.{i+1}.material.0"]), "Unexpected triangle section")
        indices = np.frombuffer(raw, "<u4", count, end+len(marker)).reshape(-1, 3)
        require(indices.max() < vertices, "Bad index")
        def attribute(name):
            a, = [j for j in range(int(header[key+"attributeCount"])) if header[key+f"attribute.{j}.name"] == name]
            offset = prefix+f"ATTRIBUTE_{a}_DATA_BEGIN name={name}\n".encode()
            return np.frombuffer(raw, "<f4", 3*vertices, raw.index(offset, end)+len(offset)).reshape(-1, 3)
        yield i, material, indices, attribute("position"), attribute("normal")


def project(meshes, positions, vp, sites):
    """Double-precision pixel-centre interpolation. No fixed-point coverage emulation."""
    projected = {pixel: [] for pixel in sites}
    for i, mat, indices, vertices, normals in meshes:
        world = vertices.astype(np.float64) + positions[i]
        clip = world @ vp[:, :3].T + vp[:, 3]
        with np.errstate(divide="ignore", invalid="ignore"):
            q = clip[:, :3]/clip[:, 3:]
            q[:, :2] = q[:, :2]*[1280,-720] + [1280,720]
            a, b, c = (q[idx] for idx in indices.T)
            ex, ey = b[:, 0]-a[:, 0], b[:, 1]-a[:, 1]
            fx, fy = c[:, 0]-a[:, 0], c[:, 1]-a[:, 1]
            det = ex*fy - ey*fx
            for (x, y), z in sites.items():
                dx, dy = x+.5-a[:, 0], y+.5-a[:, 1]
                u, v = (dx*fy-dy*fx)/det, (ex*dy-ey*dx)/det
                depth = a[:, 2]+u*(b[:, 2]-a[:, 2])+v*(c[:, 2]-a[:, 2])
                delta = (depth-float(z))/float(np.spacing(np.float32(z)))
                bary = np.column_stack((1-u-v, u, v))/clip[indices, 3]
                inside = (bary >= -1.e-7).all(axis=1) & (np.abs(delta) <= ULP_WINDOW)
                for t in np.flatnonzero(inside):
                    normal = bary[t] @ normals[indices[t]]
                    normal /= np.linalg.norm(normal)
                    projected[x, y].append(dict(mesh=i, material=mat, triangle=int(t), normal=normal.tolist(),
                                                deviceDepth=float(depth[t]), deltaULP=float(delta[t])))
    return projected


def decode_normal(guide):
    xy = guide[:2].astype(np.float64)*2-1
    z = 1-np.abs(xy).sum()
    if z < 0:
        xy = (1-np.abs(xy[::-1]))*np.where(xy >= 0, 1., -1.)
    normal = np.array([*xy, z])
    return normal/np.linalg.norm(normal)


def explain(group, pixel, candidates):
    x, y = pixel
    j, i = y//4, x//4
    slots = sorted({int(obs["data"]["material"][j, i]) for obs in group.values()})
    slot_base = group["base"]["info"]["slotBase"]
    by_mesh = {c["mesh"]: c for c in candidates if c["material"]+slot_base in slots}
    require(set(slots) == {c["material"]+slot_base for c in by_mesh.values()} and len(by_mesh) >= 2,
            f"Missing projected competitors at {pixel}")
    kind = "material" if len(slots) > 1 else "mesh"
    result = dict(x=x, y=y, kind=kind, slots=slots, candidates=candidates,
                  depth=float(group["base"]["data"]["depth"][j, i]), predictions={})
    for arm, obs in group.items():
        ids = obs["ids"]
        slot = int(obs["data"]["material"][j, i])
        guide = obs["data"]["guide"][j, i]
        prediction = dict(observedSlot=slot, guide=guide.tolist(),
                          materialIds={str(k): f"{ids[k]:016x}" for k in slots})
        if kind == "material":
            prediction["predictedSlot"] = min(slots, key=ids.get)
            prediction["matched"] = prediction["predictedSlot"] == slot
        else:
            mesh_ids = {k: resource_id(obs["info"]["modelIdentity"]+f"#mesh_{k}") for k in by_mesh}
            normal = decode_normal(guide)
            scores = {k: max(float(normal @ c["normal"]) for c in candidates if c["mesh"] == k)
                      for k in by_mesh}
            best, runner_up = sorted(scores.values(), reverse=True)[:2]
            require(guide[3] > 0 and best > .99 and runner_up < .90, "Ambiguous normal witness")
            prediction.update(meshIds={str(k): f"{v:016x}" for k,v in mesh_ids.items()},
                              normalDots={str(k): v for k,v in scores.items()},
                              predictedMesh=min(mesh_ids, key=mesh_ids.get), observedMesh=max(scores, key=scores.get))
            prediction["matched"] = prediction["predictedMesh"] == prediction["observedMesh"]
        result["predictions"][arm] = prediction
    return result


def replay(result, pins):
    for suffix, api in (("dx", "dx12"), ("vk", "vulkan")):
        groups = {event: {} for event in EVENTS}
        common = None
        for arm in ARMS:
            label = f"spec-cold-pilot-{arm}-{suffix}"
            doc = evidence.bind(label, pins)
            result["archives"][label] = pins[HOME/label/"result.json"]
            require(doc["schema"] == "RVX.Specular.RecoveryCapture.v1" and doc["backend"] == api and
                    doc["suite"] == ("warm" if arm == "warm" else "pilot") and doc["recovery"] == (arm == "on")
                    and len(doc["runs"]) == 2, "Unexpected cold pilot")
            inputs = [doc[k] for k in ("build", "package", "commit", "mode", "samples", "adaptive", "stage")]
            if common is None:
                common = inputs
            require(inputs == common, "Different engine, shaders or snapshot within backend")
            app = bind_app(HOME/label, doc, pins)
            for event in EVENTS:
                pose = ("warm" if arm == "warm" else "")+event
                row, = [r for r in doc["runs"] if r["pose"] == pose and r["name"] == pose+"-118-2603"]
                groups[event][arm] = observation(HOME/label, row, doc, app, pins)
        _, _, fields, path = app
        meshes = list(geometry(path, fields))
        for event, group in groups.items():
            base = group["base"]
            positions = translations(fields, base["objects"])
            data = base["data"]
            changed = np.zeros(data["depth"].shape, bool)
            for arm, item in group.items():
                sample = item["data"]
                require(item["sensor"] == base["sensor"] and
                        item["info"]["slotBase"] == base["info"]["slotBase"] and
                        item["info"]["draws"] == base["info"]["draws"] and
                        np.array_equal(data["depth"].view("<u4"), sample["depth"].view("<u4")) and
                        bool(item["objects"]) == (event == "object") and
                        np.array_equal(positions, translations(fields, item["objects"])), "Different sensor or geometry")
                changed |= (sample["material"] != data["material"]) | (sample["guide"] != data["guide"]).any(axis=2)
            sites = {(int(4*x+2), int(4*y+2)): data["depth"][y,x] for y,x in np.argwhere(changed)}
            vp = np.array(base["sensor"][1:17]).reshape(4, 4).T
            projections = project(meshes, positions, vp, sites)
            points = [explain(group, pixel, hits) for pixel, hits in projections.items()]
            result["events"][api+"/"+event] = dict(observations={k:v["info"] for k,v in group.items()},
                depthIdentical=True, samples=int(changed.size), changed=len(points), points=points)
            for point in points:
                counts = result[point["kind"]]
                counts["sites"] += 1
                for entry in point["predictions"].values():
                    counts["tested"] += 1
                    counts["matched"] += int(entry["matched"])
    for kind in ("material", "mesh"):
        stats = result[kind]
        require(stats["tested"] > 0 and stats["matched"] == stats["tested"], "Unexplained "+kind+" tie")


def main(tag, check):
    require((not check and tag) or (check and tag is None), "Use a fresh tag or --check alone")
    root = None if check else capture.destination(tag)
    pins = {p:digest(p) for p in (Path(__file__).resolve(), Path(evidence.__file__), Path(readback.__file__),
                                 Path(capture.__file__), HERE.parent/"ray.py")}
    result = dict(schema=SCHEMA, passed=False, archives={}, events={}, projectionWindowULP=ULP_WINDOW,
                  material=dict(sites=0, tested=0, matched=0), mesh=dict(sites=0, tested=0, matched=0),
                  scope=[
                      "Conditioned on the union of changed 4x4-grid sites and observed material contenders.",
                      "Slot-to-material mapping assumes contiguous Cooked source order for this archived room.",
                      "Mesh winners inferred from projected normals. No GPU draw-order or primitive-ID readback.",
                      "Double projection near D32 is not bit-exact GPU clipping, coverage, culling or depth rounding.",
                      "Predictions use the recorded absolute Windows path and ascending asset IDs with writable Less.",
                      "Identical bytes in different folders do not prove an identical raster order or a filter effect."])
    try:
        replay(result, pins)
        verify(pins)
        result["passed"] = True
        print("Tie replay", result["material"], result["mesh"], flush=True)
    except Exception as exc:
        result["failure"] = f"{type(exc).__name__}: {exc}"
        raise
    finally:
        if root is not None:
            root.mkdir()
            result["pins"] = {str(p):h for p,h in pins.items()}
            capture.write_json(root/"result.json", result)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag", nargs="?")
    parser.add_argument("--check", action="store_true")
    main(**vars(parser.parse_args()))
