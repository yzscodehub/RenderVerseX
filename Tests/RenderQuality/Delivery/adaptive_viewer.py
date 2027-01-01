"""Package the registered adaptive windows for a local viewer without resampling any pixels."""
import argparse
import base64
import gzip
import json
from pathlib import Path
import re
import shlex
import tempfile

import numpy as np

import adaptive_capture as capture
import adaptive_map
import gorge_first_hit as first
import gorge_sampling as audit
import matrix
from matrix import checked_bytes, checksum, digest, expect, parse, require, uint
import scene_transport as scene


HOME = scene.ROOT / "build/RVXBatch01"
ARMS = {"full": capture.FULL, "base": capture.BASE, "observe": capture.OBSERVE, "reuse": capture.REUSE}
GEOMETRY = ("physicalFallback", "sharedQuads", "safeMasked", "historyRejected", "contactRejected",
            "varianceRejected", "plannedQuads", "fullQuads", "sourceFrame")


def relative(path):
    return path.relative_to(scene.ROOT).as_posix()


def canonical(value):
    # Render owner IDs start as integers in memory, then become JSON keys.
    # Normalize first so that 13 and 2 sort in the same order on both sides.
    normalized = parse(json.dumps(value, allow_nan=False).encode("utf8"))
    return json.dumps(normalized, sort_keys=True, separators=(",", ":"), allow_nan=False)


def read_report(prefix, api, feature, ledger):
    label = f"{prefix}-compare-{api}"
    path = HOME / (label + ".json")
    task, = (t for t in feature["verification"] if t["id"] == label)
    receipt, = (e for e in feature["evidence"] if e["verificationId"] == label)
    expect(task, expectedArtifact=relative(path), required=True)
    expect(receipt, command=task["command"], artifact=relative(path))
    command = shlex.split(task["command"])
    script = "Tests/RenderQuality/Delivery/adaptive_capture.py"
    require(len(command) == 12 and command[0] == "&" and command[2:] ==
            ["-B", "-X", "utf8", script, "--prefix", prefix, "--backend", api, "--output", relative(path)],
            "Unexpected comparison command")
    pin = checksum(receipt["artifactSha256"], label)
    report = parse(checked_bytes(path, pin))
    expect(report, schema="RVX.AdaptiveCapture.v1", prefix=prefix, backend=api, evidenceComplete=True,
           errors=[], visualApproval=False, performanceQualification=False, limits=audit.LIMITS,
           incrementalTemporalLimits=capture.TEMPORAL)
    require(set(report["shots"]) == set(capture.SHOTS), "Missing or unexpected comparison views")
    passed = all(s["passed"] for s in report["shots"].values())
    expect(report, passed=passed)
    # An optical failure is publishable evidence. A broken or partial study is not.
    expect(receipt, exitCode=0 if passed else 1, result="passed" if passed else "failed")
    product = first.product(prefix, api, ledger)
    require(canonical(product) == canonical(report["product"]), "Unbound executable or shader archive")
    return report, dict(file=relative(path), sha256=pin, passed=passed)


def write_file(path, data):
    with path.open("xb") as stream:
        stream.write(data)
    pin = digest(data)
    checked_bytes(path, pin)
    return pin


def asset(folder, key, source, source_pin, data):
    require(re.fullmatch("[a-z0-9-]+", key), "Invalid asset key")
    encoded = base64.b64encode(gzip.compress(data, mtime=0))
    require(gzip.decompress(base64.b64decode(encoded, validate=True)) == data, "Lossy asset encoding")
    script = b'window.RVX_LOAD("' + key.encode("ascii") + b'","' + encoded + b'");\n'
    return dict(key=key, sha256=digest(data), bytes=len(data), jsSha256=write_file(folder / (key+".js"), script),
                source=relative(source), sourceSha256=checksum(source_pin, "source"))


def frame_info(api, shot, index, result):
    runs = result["observations"]
    rows = {key: runs[arm]["frames"][index] for key, arm in ARMS.items()}
    row = rows["reuse"]
    tick = row["tick"]
    sampling = row["sceneGI"]["sampling"]
    geometry = {k: uint(sampling["adaptive"], k, bits=53) for k in GEOMETRY}
    geometry["fallback"] = uint(sampling["gather"], "fallbackReceivers", bits=32)
    rays = {key: uint(value["diffuseGI"], "rays", bits=32, minimum=1) for key, value in rows.items()}
    matched, issues, pairs = True, [], []
    for pair, (left, right) in zip(result["comparisons"], capture.PAIRS, strict=True):
        expect(pair, reference=left, trial=right)
        frame = pair["frames"][index]
        checks = frame["checks"]
        failed = [k for k, value in checks.items() if not value]
        expect(frame, tick=tick, passed=not failed)
        matched = matched and checks["matchedInputs"]
        if left == capture.OBSERVE and right == capture.REUSE:
            matched = matched and checks["planExact"] and checks["decisionsExact"] and checks["classCountsExact"]
        if failed:
            pairs.append(dict(reference=left, trial=right, failed=failed))
            issues.extend(failed)
    return dict(api=api, shot=shot, tick=tick, scene=capture.SHOTS[shot],
                frameSequence=uint(row, "frameSequence", bits=53, minimum=1), rays=rays, geometry=geometry,
                matched=matched, passed=not issues, issues=list(dict.fromkeys(issues)), issuePairs=pairs, files={})


def export_shot(folder, prefix, api, shot, report, ledger, frames):
    # Replay all four registered studies, including the actual histories, plans,
    # RGB8 and temporal/region gates. Do not trust a copied verdict or map path.
    verified = capture.inspect_shot(prefix, api, shot, ledger, report["product"])
    require(verified["evidenceComplete"] and not verified["errors"],
            f"Incomplete replay of {api}/{shot}: {verified['errors']}")
    require(canonical(verified) == canonical(report["shots"][shot]), f"Changed optical evidence for {api}/{shot}")
    runs = verified["observations"]
    reuse = runs[capture.REUSE]
    log = scene.CAPTURES / reuse["run"] / (capture.SHOTS[shot] + "-deferred.log")
    maps = adaptive_map.bind(checked_bytes(log, reuse["logSha256"]), reuse["frames"], "reuse",
                             reuse["deterministicSeed"])
    ticks = audit.TICKS if shot == "window" else (118, 119, 120)
    for i, (tick, words) in enumerate(zip(ticks, maps, strict=True)):
        name = f"{api}-{shot}-{tick}"
        require(name not in frames, "Repeated viewer frame")
        info = frames[name] = frame_info(api, shot, i, verified)
        expect(info, tick=tick)
        for key, arm in ARMS.items():
            state = runs[arm]
            row = state["frames"][i]
            expect(row, tick=tick)
            path = scene.CAPTURES / state["run"] / row["image"]
            raw = checked_bytes(path, row["imageSha256"])
            require(raw.startswith(matrix.HEADER) and len(raw) == len(matrix.HEADER)+scene.PIXELS*3,
                    f"Expected native P6 RGB8: {path}")
            info["files"][key] = asset(folder, name+"-"+key, path, row["imageSha256"], raw[len(matrix.HEADER):])
        require(words.shape == (57600, 8) and words.dtype == np.dtype("<u4") and words.flags.c_contiguous,
                "Expected exact row-major little-endian tile bytes")
        data = words.tobytes()
        require(digest(data) == report["shots"][shot]["observations"][capture.REUSE]["frames"][i]["adaptiveResult"]["map"],
                "Changed reuse tile bytes")
        info["files"]["map"] = asset(folder, name+"-map", log, reuse["logSha256"], data)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    prefix = args.prefix
    require(re.fullmatch("[A-Za-z0-9][A-Za-z0-9-]*", prefix), "Invalid prefix")
    output = HOME / (prefix+"-viewer")
    require(HOME.resolve(strict=True) == HOME and args.output.absolute() == output and not output.exists(),
            "Expected a new local viewer directory")
    ledger = parse(checked_bytes(scene.ROOT / "feature_list.json"))
    feature, = (f for f in ledger["features"] if f["id"] == "gfx-24")
    manifest = dict(schema="RVX.AdaptiveViewer.v1", prefix=prefix, width=2560, height=1440,
                    visualApproval=False, performanceQualification=False, reports={}, frames={})
    reports = {}
    for api in scene.APIS:
        reports[api], manifest["reports"][api] = read_report(prefix, api, feature, ledger)
    identities = {(doc["product"]["archiveSha256"], doc["product"]["executableSha256"], state["sourceCommit"])
                  for doc in reports.values() for shot in doc["shots"].values() for state in shot["observations"].values()}
    require(len(identities) == 1, "Mixed builds or input archives")
    manifest["archiveSha256"], manifest["executableSha256"], manifest["sourceCommit"] = identities.pop()
    with tempfile.TemporaryDirectory(dir=HOME, prefix=prefix+"-packing-") as stage:
        folder = Path(stage) / "viewer"
        folder.mkdir()
        for api, report in reports.items():
            for shot in capture.SHOTS:
                export_shot(folder, prefix, api, shot, report, ledger, manifest["frames"])
            require(read_report(prefix, api, feature, ledger)[1] == manifest["reports"][api], "Changed report")
        require(len(manifest["frames"]) == 30 and len(list(folder.glob("*.js"))) == 150, "Incomplete viewer")
        packed = json.dumps(manifest, ensure_ascii=False, separators=(",", ":"), allow_nan=False).encode("utf8")
        write_file(folder / "catalog.js", b"window.RVX_ADAPTIVE=" + packed + b";\n")
        write_file(folder / "manifest.json", packed + b"\n")
        folder.rename(output)


if __name__ == "__main__":
    main()
