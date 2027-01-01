"""Independent audit of a two-device-slot, source-ordered V2 ridge experiment.

Only the explicitly selected lab is launched. The private corruption copy,
GPU readbacks and diagnostics are scoped to a new per-backend output directory.
The sample executable, ordinary shader catalog and existing archives are inputs
or out of scope. No real-time, display, full-scene or visual approval is implied.
"""
from __future__ import annotations

import argparse
import csv
import hashlib
import io
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import sys

import numpy as np


HERE = Path(__file__).resolve().parent
LAB = HERE.parent
ROOT = HERE.parents[3]
HOME = ROOT / "build/RVXBatch01"
HOST = ROOT / "build/win_x64_release/Tests/Release/RVXGeometryStreamingLab.exe"
SHADER = LAB / "V2Revisit.hlsl"
SCENE = "rainfall-gorge"
API = ("dx12", "vulkan")
SIZE = 65536
FACES = 6400
VERTICES = 3333
EXTENT = (2560, 1440)
# Index, first page, source material, authored node.
MODELS = ((214, 290, 3, 90), (213, 288, 2, 89))
COLUMNS = ("tick mesh epoch uploads paged slot completion lastSubmitted pending blocked "
           "pool0 pool1 page0 epoch0 request0 page1 epoch1 request1 indexId l0Id covered").split()
IO = "tick epoch submitted hits published evicted corrupt unavailable cancelled stale inFlight resident".split()
LEASES = "submitted collected nextMesh request0 request1 admitted".split()
# Only the admission decision and generation are predicted. Physical IDs and
# queue completion values have to come from this device and this run.
STEPS = (
    (214, 0, 0, False), (214, 1, 1, False), (214, 1, 2, True), (214, 1, 0, True),
    (213, 1, 1, False), (213, 1, 2, True), (214, 1, 0, False), (214, 1, 1, False),
    (214, 1, 2, True), (214, 2, 1, False), (214, 2, 0, False), (214, 3, 3, True))
TEST = "PhysicalV2Revisit.TwoRidgesColdHeldEvictedQuarantinedAndRestored"


def require(ok, message):
    if not ok:
        raise ValueError(message)


def digest(raw):
    return hashlib.sha256(raw).hexdigest()


def encoded(value):
    return json.dumps(value, allow_nan=False, sort_keys=True, separators=(",", ":")).encode("utf8")


def read(path, pin=None):
    require(path.is_absolute() and path.resolve(strict=True) == path and path.is_file(), f"Redirected file {path}")
    data = path.read_bytes()
    require(pin is None or digest(data) == pin, f"Wrong digest {path}")
    return data


def pins(paths):
    result = {}
    for path in sorted(set(paths)):
        require(path.resolve(strict=True) == path and path.is_file(), f"Invalid input {path}")
        with path.open("rb") as stream:
            result[path.relative_to(ROOT).as_posix()] = hashlib.file_digest(stream, "sha256").hexdigest()
    return result


def write(path, data):
    with path.open("xb") as out:
        out.write(data)


def writer_map(payload, indices):
    """Independent permutation from packed records to the GPU's source-ordered suffix."""
    require(len(payload) == len(indices)*16 and indices.shape == (len(indices), 3), "Invalid page pair length")
    records = np.frombuffer(payload, "<u4").reshape(-1, 4)
    ids = records[:, 0]
    require(np.array_equal(np.sort(ids), np.arange(len(indices))) and
            np.array_equal(records[:, 1:], indices[ids]), "Duplicate/missing ordinal or reordered L0 corners")
    writers = np.empty(len(indices), dtype="<u4")
    writers[ids] = np.arange(1, len(indices)+1, dtype="<u4")
    return writers.tobytes()


def source(ledger):
    import scene_page_inputs as pages
    import geometry_projection as projection
    from scene_outliers import registered

    archive = HOME/"vg61b-pages.json"
    report, pin = registered(archive, ledger, "vg61b-pages")
    pages.expect(report, schema="RVX.RealScenePages.v1", passed=True, evidenceComplete=True, errors=[])
    rec, = [m for m in report["models"] if m["scene"] == SCENE]
    pages.expect(rec, assetId="rainfall-gorge-v1", uniqueMeshes=395, uniqueTriangles=2075964,
                 pageCount=757, clusterSize=128)
    def asset(key):
        path = ROOT/rec[key+"Path"]
        require(path.is_relative_to(ROOT) and ".." not in path.parts, "Invalid archive path")
        return read(path, rec[key+"Sha256"])
    catalog = pages.parse(asset("catalog"))
    model_record, = [e for e in catalog["assets"] if e["id"] == rec["assetId"]]
    require(model_record["contentIdentity"]["digest"] == rec["modelSha256"], "Wrong catalog model digest")
    model = pages.model_fields(asset("model"))
    model_path = ROOT/rec["modelPath"]
    require(pages.child(model_path.parent, bytes.fromhex(model["meshArtifact"]).decode("utf8")) ==
            ROOT/rec["meshPath"], "Wrong model-to-mesh link")
    meshes = pages.mesh_inventory(asset("mesh"))
    instances = pages.instance_rows(model, meshes, rec["materials"])
    require(encoded(instances) == encoded(pages.parse(asset("instances"))), "Changed scene hierarchy")
    raw = asset("pages")
    audit = pages.verify_geometry(asset("leaves"), raw, meshes, rec["meshSha256"])
    pages.expect(audit, directorySha256=rec["directorySha256"], pageCount=757, uniqueMeshes=395)
    sample, = [s for s in pages.parse(asset("manifest"))["samples"] if s["id"] == SCENE]
    hero, = [cam for cam in sample["cameraBookmarks"] if cam["id"] == "hero"]
    view = projection._view_projection(hero, EXTENT).T.astype("<f4")
    require(np.isfinite(view).all() and np.linalg.matrix_rank(view) == 4, "Invalid Hero camera")
    packed = bytearray(b"RVXV2R01" + bytes.fromhex(rec["meshSha256"]) +
                       bytes.fromhex(rec["directorySha256"]) + view.tobytes())
    payloads, controls = {}, {}
    for i, first, material, node in MODELS:
        row, = [r for r in instances if r["mesh"] == i]
        pages.expect(row, material=material, node=node, ordinal=0, reason="eligible")
        require(np.array_equal(row["world"], np.eye(4)), "Hero fixture requires the original identity transform")
        mesh = meshes[i]
        require(mesh.indexStride == 4 and mesh.material == material and mesh.triangles.shape == (FACES, 3)
                and mesh.positions.shape == (VERTICES, 3), "Unrecognized ridge")
        vertices = mesh.positions.astype("<f4", copy=False)
        indices = mesh.triangles.astype("<u4", copy=False)
        packed.extend(struct.pack("<5I", i, first, material, VERTICES, FACES))
        packed.extend(vertices.tobytes())
        packed.extend(indices.tobytes())
        for j in range(2):
            key = first+j
            table = pages.PAGE.unpack_from(raw, pages.HEADER.size + key*pages.PAGE.size)
            offset, length = table[8:10]
            data = raw[offset:offset+length]
            require(table[:3] == (i, 0, material) and length == (SIZE if j == 0 else 36864)
                    and table[-1] == hashlib.sha256(data).digest(), "Wrong ridge page")
            payloads[key] = data
            if key == 291:
                damage_at = offset+4
        clip = np.column_stack((vertices, np.ones(VERTICES))) @ view.astype(np.float64).T
        require(np.all(clip[:, 3] > 0), "Unexpected vertex behind the camera")
        z = clip[:, 2]/clip[:, 3]
        controls[i] = dict(indices=indices.tobytes(), writers=writer_map(payloads[first]+payloads[first+1], indices),
                           minDepth=float(z.min()), maxDepth=float(z.max()))
    require(controls[214]["writers"] != controls[213]["writers"], "Pages cannot be distinguished by source ownership")
    damaged = bytearray(raw)
    damaged[damage_at] ^= 1
    return dict(models=bytes(packed), pages=payloads, controls=controls, original=ROOT/rec["pagesPath"],
                damaged=bytes(damaged), identity=dict(
                    archiveSha256=pin, modelSha256=rec["modelSha256"], meshSha256=rec["meshSha256"],
                    directorySha256=rec["directorySha256"], originalSha256=digest(raw),
                    damagedSha256=digest(damaged), changedByte=damage_at, changedPage=291,
                    manifestSha256=rec["manifestSha256"], instancesSha256=rec["instancesSha256"],
                    camera=hero, rows=view.tolist(), inputSha256=digest(packed),
                    geometry=[dict(mesh=i, pages=[first, first+1], material=mat, node=node,
                                   indexSha256=digest(controls[i]["indices"]), writersSha256=digest(controls[i]["writers"]))
                              for i, first, mat, node in MODELS]))


def numeric_csv(raw, columns):
    data = csv.reader(io.StringIO(raw.decode("ascii")), strict=True)
    require(next(data, None) == columns, "Unexpected CSV header")
    result = []
    for row in data:
        require(len(row) == len(columns) and all(re.fullmatch("0|[1-9][0-9]{0,19}", x) and int(x) < 2**64
                                                for x in row), "Malformed measurement row")
        result.append(dict(zip(columns, map(int, row), strict=True)))
    return result


def audit_io(rows, leases):
    # Cache statistics are cumulative through reopen; request IDs restart in
    # each new epoch. A second request for the corrupt page must not read it.
    require(len(rows) == 7, "Missing page-stream checkpoints")
    epochs = [0, rows[0]["epoch"], rows[4]["epoch"], rows[6]["epoch"]]
    require(0 < epochs[1] < epochs[2] < epochs[3], "Reused archive epoch")
    expected = ((2, 1, 2, 0, 2, 0, 0, 2), (4, 1, 2, 2, 2, 0, 0, 2),
                (5, 1, 4, 2, 4, 2, 0, 2), (8, 1, 6, 2, 6, 4, 0, 2),
                (10, 2, 8, 2, 7, 4, 1, 1), (11, 2, 8, 2, 7, 4, 1, 1),
                (12, 3, 10, 2, 9, 4, 1, 2))
    for row, (tick, epoch, submitted, hits, published, evicted, corrupt, resident) in zip(rows, expected, strict=True):
        require(row == dict(zip(IO, [tick, epochs[epoch], submitted, hits, published, evicted, corrupt,
                                     0, 0, 0, 0, resident], strict=True)), f"Page state drift at {tick}")
    require(leases == [dict(zip(LEASES, [4, retired, 213, 3, 4, int(retired == 4)], strict=True))
                       for retired in (2, 3, 4)], "Wrong lease rejection, completion order or next source")
    return epochs


def replay_owners(rows, epochs):
    require(len(rows) == 12, "Missing or duplicate submissions")
    slots = (rows[0]["pool0"], rows[0]["pool1"])
    require(min(slots) > 0 and slots[0] != slots[1], "Aliased physical slots")
    owners = [(0, 0, 0), (0, 0, 0)]
    l0, generated, history = {}, set(), []
    last = 0
    for tick, (row, (mesh, session, uploads, paged)) in enumerate(zip(rows, STEPS, strict=True), 1):
        require((row["tick"], row["mesh"], row["epoch"], row["uploads"]) ==
                (tick, mesh, epochs[session], uploads), "Unexpected source, generation or replacement")
        require((row["pool0"], row["pool1"]) == slots and row["completion"] > last and
                row["slot"] in (0, 1) and (tick == 1 or row["slot"] != rows[tick-2]["slot"]) and
                row["lastSubmitted"] == (4 if tick == 3 else tick) and
                row["pending"] == (2 if tick == 3 else 1) and row["blocked"] == 1, "Invalid graphics lifetime")
        last = row["completion"]
        first = 290 if mesh == 214 else 288
        for slot in range(2):
            if uploads & (1 << slot):
                request = {2:1, 3:2, 5:3, 6:4, 8:5, 9:6, 10:1, 12:1+slot}[tick]
                owners[slot] = (first+slot, row["epoch"], request)
            require(tuple(row[field+str(slot)] for field in ("page", "epoch", "request")) == owners[slot],
                    "Stale device page, wrong ticket or mixed generation")
        ready = all(a == first+i and b == row["epoch"] and c for i, (a,b,c) in enumerate(owners))
        require(ready == paged and row["paged"] == int(paged), "Stale slot drew instead of full L0 or missed reuse")
        require(l0.setdefault(mesh, row["l0Id"]) == row["l0Id"] and row["l0Id"] > 0 and
                row["l0Id"] not in slots and row["indexId"] > 0 and row["indexId"] not in slots and
                (row["indexId"] != row["l0Id"]) == paged, "Wrong physical index binding")
        if paged:
            generated.add(row["indexId"])
        history.append(tuple(owners))
    require(len(set(l0.values())) == 2 and generated.isdisjoint(l0.values()) and
            rows[2]["indexId"] != rows[3]["indexId"], "Aliased live result or original index stream")
    return history


def depth_check(raw, control, covered, extent=EXTENT):
    require(len(raw) == extent[0]*extent[1]*4, "Truncated native D32")
    values = np.frombuffer(raw, "<f4")
    require(np.isfinite(values).all() and np.all((values >= 0.) & (values <= 1.)), "Invalid native depth")
    rendered = values[values < 1.]
    require(len(rendered) == covered and 0 < covered < len(values) and np.ptp(rendered) > 0,
            "Empty, uniform or inconsistent D32 coverage")
    require(rendered.min() >= control["minDepth"] - 4.e-6 and
            rendered.max() <= control["maxDepth"] + 4.e-6, "Depth outside the ridge projection")


def validate_files(folder, inputs):
    """Reconstruct both slot owners at every graphics completion, then audit actual output bytes."""
    blobs = {}

    def artifact(name):
        raw = read(folder/name)
        blobs[name] = digest(raw)
        return raw

    io_rows = numeric_csv(artifact("io.csv"), IO)
    leases = numeric_csv(artifact("leases.csv"), LEASES)
    rows = numeric_csv(artifact("frames.csv"), COLUMNS)
    epochs = audit_io(io_rows, leases)
    owners = replay_owners(rows, epochs)
    references = {}
    for row, slots in zip(rows, owners, strict=True):
        tick, mesh = row["tick"], row["mesh"]
        control = inputs["controls"][mesh]
        require(artifact(f"{tick}.r32") == control["indices"], "GPU index order differs from original")
        if row["paged"]:
            require(artifact(f"{tick}.writers") == control["writers"], "Wrong GPU page-to-source scatter")
        for slot, (page, generation, ticket) in enumerate(slots):
            if page:
                require(generation and ticket and
                        artifact(f"{tick}.{slot}.page") == inputs["pages"][page].ljust(SIZE, b"\0"),
                        f"Wrong physical page bytes for tick {tick}, slot {slot}")
        depth = artifact(f"{tick}.d32")
        depth_check(depth, control, row["covered"])
        stamp = digest(depth)
        require(references.setdefault(mesh, stamp) == stamp, "D32 differs from the full original mesh")
    require(len(set(references.values())) == 2, "The two real ridges did not produce distinct D32")
    require({p.name for p in folder.iterdir()} == set(blobs), "Missing or foreign GPU files")
    return dict(frames=rows, pageStream=io_rows, replacementAttempts=leases,
                originalDepthSha256={str(k):v for k, v in references.items()}, files=blobs,
                selected=[r["tick"] for r in rows if r["paged"]],
                fallback=[r["tick"] for r in rows if not r["paged"]])


def command(backend, directory, inputs):
    return [str(HOST), "--v2-revisit", backend, str(directory/"models.bin"), str(inputs["original"]),
            str(directory/"damaged.rvpages"), str(SHADER), str(directory/"out")]


def program_pins(ledger):
    import history_parity

    path = HOME/"vg66-build.log"
    pin = history_parity.registered_hash(path, ledger, "vg66-build")
    read(path, pin)
    feature, = [row for row in ledger["features"] if row["id"] == "gfx-24"]
    task, = [row for row in feature["verification"] if row["id"] == "vg66-build"]
    proof, = [row for row in feature["evidence"] if row["verificationId"] == "vg66-build"]
    require(task["required"] is True and task["command"] == proof["command"] and
            task["expectedArtifact"] == proof["artifact"] == path.relative_to(ROOT).as_posix() and
            "RVXGeometryStreamingLab" in task["command"], "Missing streaming lab build binding")
    tools = [path, HOST, SHADER, LAB/"V2Revisit.h", LAB/"StreamMain.cpp", *HOST.parent.glob("*.dll"),
             HERE/"revisit_model.py", HERE/"scene_page_inputs.py", LAB.parent/"GorgeGeometry/geometry_projection.py",
             ROOT/"Tests/Common/VirtualGeometryNative.h", ROOT/"Tests/Common/RenderGraphValidationAccess.h",
             ROOT/"Tests/CMake/NativeTests.cmake",
             ROOT/"Source/Runtime/ResourceRuntime/Private/Cooked/VirtualGeometryPageStream.cpp",
             ROOT/"Source/Runtime/ResourceRuntime/Private/Cooked/VirtualGeometryPages.cpp"]
    return pins(tools)


def verify_log(log, backend):
    text = log.decode("utf-8", errors="replace")
    devices = re.findall(r"Selected GPU: ([^\r\n]+)", text)
    marker = (f"RVX_V2_REVISIT_DONE backend={backend} frames=12 physicalSlots=2 bytesPerSlot=65536 "
              "graphicsOnly=1 headless=1 finalLeases=0 validationClean=1")
    require(len(devices) == 1 and devices[0].strip() == "NVIDIA GeForce RTX 4070 Ti" and
            text.splitlines().count(marker) == 1 and text.count("[  PASSED  ] 1 test.") == 1 and
            "[ RUN      ] "+TEST in text and not re.search(
                r"\[(?:error|critical|fatal|corruption|  FAILED  |  SKIPPED )\]|VK_ERROR_|DXGI_ERROR_", text, re.I),
            "Unexpected adapter, incomplete validation or failed native run")
    return devices[0].strip()


def replay(backend, directory, ledger, inputs=None):
    """Can also be called without inputs to reconstruct a saved raw run without executing the lab."""
    import scene_page_inputs as pages
    require(backend in API and directory == HOME/f"vg66-model-{backend}-data" and
            directory.resolve(strict=True) == directory and
            (directory/"out").resolve(strict=True) == directory/"out", "Wrong replay directory")
    inputs = source(ledger) if inputs is None else inputs
    require(read(directory/"models.bin") == inputs["models"] and
            read(directory/"damaged.rvpages") == inputs["damaged"], "Changed native fixture or private mutation")
    program = program_pins(ledger)
    launch_bytes = read(directory/"launch.json")
    launch = pages.parse(launch_bytes)
    expected = dict(arguments=command(backend, directory, inputs), inputs=inputs["identity"],
                    programs=program, backend=backend, exitCode=0)
    require(encoded(launch) == encoded(expected), "Wrong host invocation, source or program generation")
    log = read(directory/"host.log")
    adapter = verify_log(log, backend)
    audit = validate_files(directory/"out", inputs)
    require(digest(read(inputs["original"])) == inputs["identity"]["originalSha256"] and
            program == program_pins(ledger), "Input drift during independent replay")
    return dict(backend=backend, adapter=adapter, launchSha256=digest(launch_bytes), logSha256=digest(log),
                programs=program, inputs=inputs["identity"], **audit)


def run(backend, directory, ledger):
    inputs = source(ledger)
    programs = program_pins(ledger)
    directory.mkdir(exist_ok=False)
    write(directory/"models.bin", inputs["models"])
    write(directory/"damaged.rvpages", inputs["damaged"])
    args = command(backend, directory, inputs)
    env = {k:v for k, v in os.environ.items() if not k.upper().startswith(("RVX_", "GTEST_"))}
    with (directory/"host.log").open("xb") as stdout:
        launched = subprocess.run(args, cwd=directory, env=env, stdout=stdout, stderr=subprocess.STDOUT,
                                  timeout=300, creationflags=subprocess.CREATE_NO_WINDOW)
    write(directory/"launch.json", encoded(dict(arguments=args, backend=backend, inputs=inputs["identity"],
                                               programs=programs, exitCode=launched.returncode)))
    require(launched.returncode == 0, f"V2 lab failed, see {directory/'host.log'}")
    return replay(backend, directory, ledger, inputs)


def main():
    import scene_page_inputs as pages
    import matrix
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--backend", choices=API, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    key = f"vg66-model-{args.backend}"
    folder, output = HOME/(key+"-data"), HOME/(key+".json")
    relative = output.relative_to(ROOT).as_posix()
    fields = ["--backend", args.backend, "--output", relative]
    command_line = (f"& '{Path(sys.executable).as_posix()}' -B -X utf8 "
                    "Tests/RenderQuality/VirtualGeometry/Delivery/revisit_model.py " + " ".join(fields))
    ledger = pages.parse(read(ROOT/"feature_list.json"))
    feature, = [f for f in ledger["features"] if f["id"] == "gfx-24"]
    spec, = [s for s in feature["verification"] if s["id"] == key]
    pages.expect(spec, required=True, command=command_line, expectedArtifact=relative)
    require(Path.cwd() == ROOT and sys.argv[1:] == fields and HOME.resolve(strict=True) == HOME and
            args.output.absolute() == output and not os.path.lexists(folder) and not os.path.lexists(output) and
            not any(e["verificationId"] == key for e in feature["evidence"]), "Wrong task or occupied output")
    result = dict(schema="RVX.PhysicalV2Revisit.v1", runId=key, evidenceComplete=False, passed=False, errors=[],
                  diagnosticOnly=True, visualApproval=False, performanceQualification=False, productQualification=False,
                  backend=args.backend, extent=list(EXTENT), physicalSlots=2, bytesPerSlot=SIZE, slotPoolBytes=2*SIZE,
                  frameScatterBytes=FACES*16, retainedIndexBytes=2*FACES*12, retainedVertexBytes=2*VERTICES*12,
                  scope="Two isolated real Gorge ridge meshes and a fixed Hero matrix. Explicit pressure sequence, "
                        "not camera-driven streaming. Concurrent ownership means submitted before collection, "
                        "not hardware overlap. The complete original L0 streams remain available. No parent LOD, "
                        "sample presentation, material, shadow, motion or GI qualification. Byte counts are logical "
                        "geometry ranges, excluding staging, readbacks, allocator granularity and graph overhead.")
    try:
        result.update(run(args.backend, folder, ledger), evidenceComplete=True, passed=True)
    except (OSError, KeyError, ValueError, TypeError, AttributeError, RuntimeError, IndexError, OverflowError,
            csv.Error, struct.error, subprocess.SubprocessError, np.linalg.LinAlgError) as exc:
        result["errors"].append(f"{type(exc).__name__}: {exc}")
    matrix.write_output(output, result)
    print(key, result["passed"], result["errors"])
    return 0 if result["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
