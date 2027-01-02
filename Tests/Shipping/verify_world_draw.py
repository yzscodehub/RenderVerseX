"""Independently verify a real World draw in addition to the five required Shipping checks."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
from xml.etree import ElementTree


ROOT = Path(__file__).resolve().parents[2]
TREE = ROOT / "build/win_x64_shipping_release"
FIXTURE = TREE / "Tests/Shipping/ShippingFixtures/Release"
PROGRAM = TREE / "Tests/ShippingConsumer/Release/RVXShippingConsumer.exe"
BAD = "RVXShippingConsumer: Shipping world draw rejected: no resident model or executed draw"
SMOKE_TEST = "Shipping.CookedOnlySmoke"
SMOKE_BINARY_MARKER = "RVX_SHIPPING_CONSUMER_SHA256="
PRESET = "win_x64_shipping_release"
SUITE = "lane.shipping"
SHIPPING_TESTS = {"Shipping.TargetClosure", "Shipping.HostCookFixture", SMOKE_TEST,
                  "Shipping.SmokeEvidence", "Shipping.DynamicDependencies"}
HEADER = b"P6\n320 180\n255\n"
ADOPTION = ("requestHandle", "resourceRequestId", "rootEntity", "renderableEntity", "modelAssetId", "meshAssetId",
            "memberCount", "structuralRevision", "frozenRevision", "renderSceneRevision", "firstPresented",
            "visibilityVersion")
FIELDS = ("frameSequence", "submitted", "presented", "sceneRuntimeId", "cameraEntity", "sceneRevision",
          "surfaceGeneration", "configurationRevision", "objectCount", "directDraws", "executedDraws", "captureId")


def require(ok, why):
    if not ok:
        raise ValueError(why)


def expect(obj, **expected):
    for k, value in expected.items():
        require(type(obj[k]) is type(value) and obj[k] == value, "Unexpected "+k)


def digest(raw):
    return hashlib.sha256(raw).hexdigest()


def load(path, pin=None):
    require(path.resolve(strict=True) == path and path.is_file(), "Missing or redirected "+str(path))
    data = path.read_bytes()
    if pin is not None:
        require(digest(data) == pin, "Different bytes in "+str(path))
    return data


def load_pinned(path, pin):
    require(type(pin) is str and re.fullmatch(r"[0-9a-f]{64}", pin), "Invalid SHA-256 for "+str(path))
    return load(path, pin)


def once(items):
    result = dict(items)
    require(len(result) == len(items), "Duplicate JSON key")
    return result


def parse(raw):
    return json.loads(raw, object_pairs_hook=once)


def unsigned(record, names, allow_zero=()):
    require(type(record) is dict and record.keys() == set(names), "Unexpected identity or frame fields")
    for k in names:
        require(type(record[k]) is int and int(k not in allow_zero) <= record[k] < (1 << 64), "Bad "+k)


def presentation(report):
    expect(report, schema="RVX_SHIPPING_WORLD_DRAW", schemaVersion=2, mode="model", preset=PRESET,
           frames=8, width=320, height=180, quality="Low", renderPath="Direct",
           requestedBackend="DX12", actualBackend="DX12", fallbackUsed=False, softwareAdapter=False,
           softwareAdapterAllowed=False, cookedLoadSucceeded=True, sourceLoadRejected=True, shutdownClean=True,
           model="cooked://R7Triangle.rva", shaderProvider="CookedShaderArtifactV2")
    require(type(report["adapterName"]) is str and report["adapterName"].strip(), "No actual adapter")
    for k in ("shaderLoads", "shaderVertexLoads", "shaderPixelLoads"):
        require(type(report[k]) is int and report[k] > 0, "Missing actual shader load")
    require(report["shaderLoads"] >= report["shaderVertexLoads"]+report["shaderPixelLoads"], "Shader count mismatch")
    adoption, empty, draws = report["adoption"], report["empty"], report["draws"]
    warmup = report.get("warmup")
    unsigned(warmup, FIELDS, ("objectCount", "directDraws", "executedDraws", "captureId"))
    expect(warmup, submitted=warmup["frameSequence"], presented=warmup["frameSequence"], objectCount=0,
           executedDraws=0, directDraws=0, captureId=0)
    expect(empty, frameSequence=warmup["frameSequence"]+1, **{k:warmup[k] for k in (
        "sceneRuntimeId", "cameraEntity", "surfaceGeneration", "configurationRevision")})
    unsigned(adoption, ADOPTION)
    unsigned(empty, FIELDS, ("objectCount", "directDraws", "executedDraws"))
    expect(empty, submitted=empty["frameSequence"], presented=empty["frameSequence"], objectCount=0,
           executedDraws=0, directDraws=0, captureId=1)
    require(type(draws) is list and len(draws) == 8, "Need eight actual draws")
    previous = empty["frameSequence"]
    for n, row in enumerate(draws):
        unsigned(row, FIELDS, ("captureId",))
        expect(row, submitted=row["frameSequence"], presented=row["frameSequence"], captureId=2 if n == 7 else 0,
               objectCount=1, directDraws=1, executedDraws=1, **{k:empty[k] for k in (
                   "sceneRuntimeId", "cameraEntity", "surfaceGeneration", "configurationRevision")})
        require(row["frameSequence"] > previous and (not n or row["frameSequence"] == previous + 1),
                "Repeated, skipped or reversed presentation")
        require(row["sceneRevision"] >= adoption["renderSceneRevision"], "Draw predated adopted scene")
        previous = row["frameSequence"]
    require(empty["frameSequence"] < adoption["firstPresented"] < draws[0]["frameSequence"],
            "Invalid model presentation interval")


def image_delta(empty, model):
    for raw in (empty, model):
        require(raw.startswith(HEADER) and len(raw) == len(HEADER)+320*180*3, "Not an original 320x180 RGB8 frame")
    changed = center = maximum = 0
    inside = covered = outside = background = 0
    for i in range(320*180):
        offset = len(HEADER)+i*3
        difference = max(abs(model[offset+c]-empty[offset+c]) for c in range(3))
        maximum = max(maximum, difference)
        y, x = divmod(i, 320)
        if 70 <= y <= 103 and abs(x-160) <= y-65:
            inside += 1
            covered += difference >= 8
        if x < 96 or x >= 224 or y < 46 or y >= 124:
            outside += 1
            background += difference >= 8
        if difference >= 8:
            changed += 1
            if 148 <= i%320 < 172 and 78 <= i//320 < 102:
                center += 1
    require(changed >= 64 and center >= 32, "No visible model near the fixed camera target")
    require(10*covered >= 9*inside and 100*background <= outside,
            "Model does not cover the expected triangle or changed the distant background")
    return dict(changedPixels=changed, centerChangedPixels=center, maxChannelDelta=maximum,
                interiorPixels=inside, interiorChangedPixels=covered,
                backgroundPixels=outside, backgroundChangedPixels=background)


def registered(index, key):
    task, = (t for t in index["verification"] if t["id"] == key)
    record, = (e for e in index["evidence"] if e["verificationId"] == key)
    expect(task, required=True)
    expect(record, result="passed", exitCode=0, command=task["command"], artifact=task["expectedArtifact"])
    return record, parse(load_pinned(ROOT/record["artifact"], record["artifactSha256"]))


def verify_smoke_consumer(junit_xml, current_binary):
    try:
        suite = ElementTree.fromstring(junit_xml)
    except ElementTree.ParseError as exc:
        raise ValueError("Invalid required Shipping JUnit") from exc
    cases = list(suite.iter("testcase"))
    require(len(cases) == len(SHIPPING_TESTS) and
            {item.get("name") for item in cases} == SHIPPING_TESTS, "Wrong Shipping JUnit test selection")
    require(not any(re.fullmatch(r"[1-9][0-9]*", element.get("disabled", "0"))
                    for element in suite.iter()), "Shipping JUnit reports disabled tests")
    require(all(item.get("status") == "run" and
                not any(item.find(tag) is not None for tag in ("failure", "error", "skipped"))
                for item in cases), "Required Shipping JUnit did not pass")
    case, = (item for item in cases if item.get("name") == SMOKE_TEST)

    def markers(output):
        return [line for line in (output.text or "").splitlines() if line.startswith(SMOKE_BINARY_MARKER)]

    outputs = case.findall("system-out")
    require(len(outputs) == 1, "Expected one Shipping.CookedOnlySmoke output")
    hashes = markers(outputs[0])
    require(len(hashes) == 1 and sum(len(markers(out)) for out in suite.iter("system-out")) == 1,
            "Expected one Shipping consumer hash in the original smoke output")
    smoke_binary = hashes[0].removeprefix(SMOKE_BINARY_MARKER)
    require(re.fullmatch(r"[0-9a-f]{64}", smoke_binary) is not None,
            "Invalid Shipping consumer hash in the original smoke output")
    require(smoke_binary == current_binary, "Shipping consumer differs from the original smoke executable")
    return smoke_binary


def working_source_fingerprint():
    # Invoke the same source enumeration and hashing implementation used by the required suite.
    command = """
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path -LiteralPath '.').Path
$gitSafeDirectory = $root.Replace([IO.Path]::DirectorySeparatorChar, [IO.Path]::AltDirectorySeparatorChar)
Import-Module (Join-Path $root 'Scripts/BuildTruth/BuildTruthV3.psm1') -Force -DisableNameChecking
Get-BuildTruthWorkingSourceFingerprint -Root $root -GitSafeDirectory $gitSafeDirectory |
    ConvertTo-Json -Compress
"""
    flags = ["-NoLogo", "-NoProfile", "-NonInteractive", "-Command"]
    for folder in os.get_exec_path():
        shell = shutil.which("pwsh", path=folder)
        if shell is None:
            continue
        version = subprocess.run([shell, *flags, "$PSVersionTable.PSVersion.Major"], cwd=ROOT,
                                 stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        major = version.stdout.strip()
        if version.returncode == 0 and major.isdigit() and int(major) >= 7:
            raw = subprocess.check_output([shell, *flags, command], cwd=ROOT)
            return parse(raw)
    raise ValueError("Shipping source fingerprinting requires PowerShell 7")


def verify_source_fingerprint(frozen):
    require(working_source_fingerprint() == frozen,
            "Current product source differs from the required Shipping suite")


def suite_context():
    directory = "build/Verification"
    pointer = parse(load(ROOT / directory / f"RequiredSuite.{SUITE}.latest.json"))
    expect(pointer, schema="RVX.Verification.ImmutableReceiptPointer", schemaVersion=1, receiptKind="RequiredSuite")
    run_id = pointer["runId"]
    require(type(run_id) is str and re.fullmatch(r"[0-9a-f]{32}", run_id), "Invalid Shipping run id")
    handle = f"{directory}/RequiredSuite.{run_id}.json"
    expect(pointer, immutableReceiptPath=handle)
    receipt_hash = pointer["immutableReceiptSha256"]
    proof = parse(load_pinned(ROOT / handle, receipt_hash))
    expect(proof, schema="RVX.Verification.RequiredSuiteReceipt", schemaVersion=3,
           runId=run_id, immutableReceiptPath=handle, requiredLabel=SUITE)
    expected_request = dict(configuration="Release", configurePreset=PRESET, buildPreset=PRESET,
                            buildTargets=["RVXValidationShipping"], testPreset=PRESET+"_shipping",
                            requiredLabel=SUITE, expectedTestCount=len(SHIPPING_TESTS))
    expect(proof["request"], buildDir=TREE.relative_to(ROOT).as_posix(), **expected_request)
    selection = proof["selectedTests"]
    require(type(selection) is list and len(selection) == len(SHIPPING_TESTS) and
            set(selection) == SHIPPING_TESTS, "Wrong original Shipping tests")
    source = proof["source"]
    head = subprocess.check_output(["git","-c","safe.directory="+ROOT.as_posix(),"-C",str(ROOT),
                                    "rev-parse","HEAD"],text=True).strip()
    fingerprint = source["fingerprintBefore"]
    expect(source, commit=head, fingerprintAfter=fingerprint)
    verify_source_fingerprint(fingerprint)
    expect(proof["junit"]["outcome"], testCaseCount=len(SHIPPING_TESTS), failureCount=0, errorCount=0, skippedCount=0,
           notRunCount=0, disabledSuiteCount=0)

    report_path = TREE / "BuildTruth" / f"RequiredSuite.{SUITE}.json"
    expect(proof["report"], path=report_path.relative_to(ROOT).as_posix())
    report = parse(load_pinned(report_path, proof["report"]["sha256"]))
    expect(report, schema="RVX.RequiredSuite.Report", schemaVersion=1, status="passed",
           runId=run_id, sourceCommit=head, sourceFingerprintBefore=fingerprint, sourceFingerprintAfter=fingerprint,
           selectedTests=selection, **expected_request)
    require(Path(report["buildDir"]) == TREE, "Foreign Shipping report build directory")

    junit = proof["junit"]
    junit_path = TREE / "BuildTruth" / f"JUnit.{SUITE}.xml"
    expect(junit, path=junit_path.relative_to(ROOT).as_posix())
    expect(report, junitSha256=junit["sha256"])
    require(Path(report["junitPath"]) == junit_path, "Foreign Shipping report JUnit path")
    binary = verify_smoke_consumer(load_pinned(junit_path, junit["sha256"]), digest(load(PROGRAM)))
    expected_artifacts = {(FIXTURE / name).relative_to(ROOT).as_posix()
                          for name in ("shipping-fixture-receipt.json", "shipping-smoke.json")}
    artifacts = proof["semanticArtifacts"]
    require(type(artifacts) is list and len(artifacts) == len(expected_artifacts) and
            {item["path"] for item in artifacts} == expected_artifacts, "Wrong original fixtures")
    for item in artifacts:
        load_pinned(ROOT / item["path"], item["sha256"])
    return head, receipt_hash, binary


def world_args(commit, mode, report):
    return [str(PROGRAM), "--backend", "DX12", "--cooked-root", str(FIXTURE/"Cooked/Resources"),
            "--shader-root", str(FIXTURE/"Cooked/Shaders"), "--model", "cooked://R7Triangle.rva",
            "--fixture-receipt", str(FIXTURE/"shipping-fixture-receipt.json"), "--commit", commit,
            "--preset", PRESET, "--frames", "8", "--width", "320", "--height", "180",
            "--world-draw", mode, "--report", str(report)]


def evidence_context():
    sys.path.insert(0, str(ROOT/"Scripts"))
    import check_shipping_evidence as gates
    head, proof, binary = suite_context()
    receipt = FIXTURE/"shipping-fixture-receipt.json"
    smoke = FIXTURE/"shipping-smoke.json"
    r, paths = gates.validate_receipt(receipt)
    require("Cooked/Resources/R7Triangle.rva" in paths, "The registered mesh fixture is missing")
    issues = gates.validate_shipping_evidence(smoke, receipt, repository_root=ROOT, expected_backend="DX12",
                                              expected_commit=head, expected_preset=PRESET)
    require(not issues, str(issues))
    return dict(commit=head, requiredSuiteSha256=proof, fixtureReceiptSha256=digest(load(receipt)),
                artifactPayloadHash=r["artifactPayloadHash"], modelSha256=digest(load(FIXTURE/"Cooked/Resources/R7Triangle.rva")),
                binarySha256=binary, originalSmokeSha256=digest(load(smoke)))


def reject_empty(code, stdout, stderr, artifacts):
    require(code == 1 and not artifacts, "Empty scene succeeded or published model evidence")
    require(stderr.splitlines().count(BAD) == 1 and BAD not in stdout, "Empty scene did not reach intended rejection")


def negative(context, base):
    work = base/"ship09-negative-run"
    work.mkdir()
    report = work/"empty.json"
    command = world_args(context["commit"], "empty", report)
    run = subprocess.run(command, cwd=work, capture_output=True, timeout=240,
                         creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    for name, data in (("stdout.log",run.stdout), ("stderr.log",run.stderr)):
        with (work/name).open("xb") as stream:
            stream.write(data)
    reject_empty(run.returncode, run.stdout.decode("utf8","replace"), run.stderr.decode("utf8","replace"),
                 report.exists() or any(work.glob("*.ppm")))
    return dict(schema="RVX.EmptyWorldControl.v1", passed=True, exitCode=run.returncode, command=command,
                stdoutSha256=digest(run.stdout), stderrSha256=digest(run.stderr), **context)


def verify(context, report):
    sys.path.insert(0, str(ROOT/"Scripts"))
    from render_evidence import load_index

    index = load_index(ROOT)
    record, doc = registered(index, "ship09-world")
    require(ROOT/record["artifact"] == report, "Unexpected model report path")
    args = world_args(context["commit"], "model", report)
    for i in (0, 4, 6, 10, len(args)-1):
        args[i] = Path(args[i]).relative_to(ROOT).as_posix()
    expect(record, command="& ./"+" ".join(args))
    presentation(doc)
    expect(doc, binarySha256=context["binarySha256"], **{k:context[k] for k in ("commit","fixtureReceiptSha256","artifactPayloadHash","modelSha256")})
    for k, folder in (("cookedRoot","Resources"), ("shaderRoot","Shaders")):
        require(Path(doc[k]).resolve(strict=True) == FIXTURE/"Cooked"/folder, "Foreign "+folder)
    stats = image_delta(load(report.with_name(report.stem+"-empty.ppm"), doc["emptySha256"]),
                        load(report.with_name(report.stem+"-model.ppm"), doc["modelImageSha256"]))
    expect(doc, **stats)
    key, control = registered(index, "ship09-world-negative")
    expect(control, schema="RVX.EmptyWorldControl.v1", passed=True, exitCode=1, **context)
    work = report.parent/"ship09-negative-run"
    expect(control, command=world_args(context["commit"], "empty", work/"empty.json"))
    reject_empty(control["exitCode"], load(work/"stdout.log",control["stdoutSha256"]).decode("utf8","replace"),
                 load(work/"stderr.log",control["stderrSha256"]).decode("utf8","replace"),
                 (work/"empty.json").exists() or any(work.glob("*.ppm")))
    return dict(schema="RVX.WorldDrawCheck.v1", passed=True, frames=8, actualBackend=doc["actualBackend"],
                adapter=doc["adapterName"], first=doc["draws"][0], last=doc["draws"][-1], adoption=doc["adoption"],
                reportSha256=record["artifactSha256"], negativeSha256=key["artifactSha256"], **stats, **context)


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    choice = cli.add_mutually_exclusive_group(required=True)
    choice.add_argument("--report", type=Path)
    choice.add_argument("--empty-control", action="store_true", help="Run the separate empty Shipping World case")
    cli.add_argument("--output", required=True, type=Path)
    args = cli.parse_args()
    output = args.output.absolute()
    require(output.parent.resolve(strict=True) == ROOT/"build/RVXBatch01", "Unexpected output root")
    with output.open("x",encoding="utf8") as out:
        try:
            context = evidence_context()
            data = negative(context, output.parent) if args.empty_control else verify(context,args.report.absolute())
            require(evidence_context() == context, "Shipping inputs changed")
        except (ValueError, OSError, TypeError, KeyError, RuntimeError, subprocess.SubprocessError) as exc:
            json.dump(dict(passed=False, error=str(exc)),out)
            raise
        json.dump(data,out,indent=2)
        out.write("\n")


if __name__ == "__main__":
    main()
