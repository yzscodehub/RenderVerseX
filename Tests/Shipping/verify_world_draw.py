"""Independently verify a real World draw in addition to the five required Shipping checks."""
import argparse
import hashlib
import json
from pathlib import Path
import re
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


def registered(feature, key):
    task, = (t for t in feature["verification"] if t["id"] == key)
    record, = (e for e in feature["evidence"] if e["verificationId"] == key)
    expect(task, required=True)
    expect(record, result="passed", exitCode=0, command=task["command"], artifact=task["expectedArtifact"])
    return record, parse(load(ROOT/record["artifact"],record["artifactSha256"]))


def verify_smoke_consumer(junit_xml, current_binary):
    try:
        suite = ElementTree.fromstring(junit_xml)
    except ElementTree.ParseError as exc:
        raise ValueError("Invalid required Shipping JUnit") from exc
    cases = [case for case in suite.iter("testcase") if case.get("name") == SMOKE_TEST]
    require(len(cases) == 1, "Expected one original Shipping.CookedOnlySmoke result")
    case = cases[0]
    require(case.get("status") == "run" and
            not any(case.find(tag) is not None for tag in ("failure", "error", "skipped")),
            "Original Shipping.CookedOnlySmoke did not pass")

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
    raw = subprocess.check_output(
        ["pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", command], cwd=ROOT)
    return parse(raw)


def verify_source_fingerprint(frozen):
    require(working_source_fingerprint() == frozen,
            "Current product source differs from the required Shipping suite")


def suite_context():
    ledger = parse(load(ROOT/"feature_list.json"))
    feature, = (x for x in ledger["features"] if x["id"] == "gfx-24")
    record, = (x for x in feature["evidence"] if x["verificationId"] == "ship09-required-suite")
    plan, = (x for x in feature["verification"] if x["id"] == "ship09-required-suite")
    expect(record, command=plan["command"], exitCode=0, result="passed")
    handle = plan["expectedArtifact"].replace("{runId}",record["runId"])
    expect(record, artifact=handle)
    proof = parse(load(ROOT/handle,record["artifactSha256"]))
    expect(proof, runId=record["runId"], immutableReceiptPath=handle, requiredLabel="lane.shipping")
    expect(proof["request"], configuration="Release", configurePreset=PRESET, buildTargets=["RVXValidationShipping"],
           testPreset=PRESET+"_shipping", expectedTestCount=5, fresh=False)
    expected = {"Shipping."+k for k in ("TargetClosure","HostCookFixture","CookedOnlySmoke","SmokeEvidence","DynamicDependencies")}
    require(len(proof["selectedTests"]) == 5 and set(proof["selectedTests"]) == expected,
            "Wrong original Shipping tests")
    source = proof["source"]
    head = subprocess.check_output(["git","-c","safe.directory="+ROOT.as_posix(),"-C",str(ROOT),
                                    "rev-parse","HEAD"],text=True).strip()
    expect(source, commit=head, fingerprintAfter=source["fingerprintBefore"])
    expect(record, sourceCommit=head, sourceDigest=source["fingerprintBefore"]["digest"])
    verify_source_fingerprint(source["fingerprintBefore"])
    expect(proof["junit"]["outcome"], testCaseCount=5, failureCount=0, errorCount=0, skippedCount=0,
           notRunCount=0, disabledSuiteCount=0)
    junit = proof["junit"]
    binary = verify_smoke_consumer(load(ROOT/junit["path"], junit["sha256"].lower()), digest(load(PROGRAM)))
    for item in (proof["report"], *proof["semanticArtifacts"]):
        load(ROOT/item["path"],item["sha256"].lower())
    require({ROOT/x["path"] for x in proof["semanticArtifacts"]} == {
        FIXTURE/"shipping-fixture-receipt.json", FIXTURE/"shipping-smoke.json"}, "Wrong original fixtures")
    return head, record["artifactSha256"], binary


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
    ledger = parse(load(ROOT/"feature_list.json"))
    feature, = (x for x in ledger["features"] if x["id"] == "gfx-24")
    record, doc = registered(feature, "ship09-world")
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
    key, control = registered(feature, "ship09-world-negative")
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
