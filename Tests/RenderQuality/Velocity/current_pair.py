"""Rebuild a matched C7 control from the same Release link, then replay both arms after a driver change."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import xml.etree.ElementTree as ET

import audit_velocity as audit
import stock_color
import velocity_build as builder
import velocity_capture as motion
import velocity_run as measurement
from run_gorge import ROOT, STOCK, RELEASE, TREE, digest, read, write, require, verify_pins, revision

HOME = motion.HOME
HERE = Path(__file__).resolve().parent
CONTROL = stock_color.control
VELOCITY = ROOT/builder.UNITS[1][0]
SCHEMA = "RVX.Velocity.CurrentPair.v1"


def separate(source):
    """Use the same function and snapshot type. Only the optional recording owner changes."""
    anchor = "return system.BuildMaterialBindingSnapshot(material, nullptr, options, *this, false, &cache);"
    return builder.replace(source, anchor, anchor.replace("&cache", "nullptr"))


def control_unit(path, source):
    require(path == VELOCITY, "Unexpected control substitution")
    return separate(source)


def capture_unit(path, source):
    return builder.transform(path, separate(source) if path == VELOCITY else source)


def host(tag, instrumented, pooled):
    units = builder.UNITS if instrumented else [builder.UNITS[1]]
    transform = (builder.transform if pooled else capture_unit) if instrumented else control_unit
    stem = "VelocityReadback" if instrumented else STOCK.stem
    builder.build_host(tag, base=HOME, image_stem=stem, schema="RVX.Velocity.Host.v1" if instrumented else SCHEMA,
                       unit_suffix="velocity" if instrumented else "control", replacements=units,
                       source_transform=transform, include_dir=HERE, source_files=[
                           HERE/"velocity_build.py", HERE/"VelocityReadback.h", builder.SHARED/"build.py", Path(__file__).resolve()])
    program = read(HOME/tag/"result.json")
    for name, obj in program["objects"].items():
        original = Path(obj["source"])
        expected = transform(original, original.read_text(encoding="utf-8-sig"))
        require(Path(obj["generated"]).read_text(encoding="utf-8") == expected and
                digest(Path(obj["object"])) == obj["objectSHA256"], "Unexpected generated code or object "+name)
    return program


def pair_name(tag, arm):
    return "pair-"+tag+"-"+arm


def dlls():
    rows = {str(p):digest(p) for p in RELEASE.glob("*.dll")}
    require(len(rows) == 7 and {Path(p).name.lower() for p in rows} ==
            {"d3d12ma.dll", "dxcompiler.dll", "fmt.dll", "glfw3.dll", "miniz.dll", "spdlog.dll", "vulkan-1.dll"},
            "Unexpected shared dependencies")
    return rows


def current_fingerprint():
    # Use the same source inventory as RequiredSuite. The Windows shim may be PS 5.
    shell = Path(os.environ["LOCALAPPDATA"])/"Microsoft/WindowsApps/pwsh.exe"
    command = """$ErrorActionPreference = 'Stop'
    Import-Module ./Scripts/BuildTruth/BuildTruthV3.psm1 -DisableNameChecking
    $root = (Get-Location).Path
    Get-BuildTruthWorkingSourceFingerprint -Root $root -GitSafeDirectory ($root.Replace('\\', '/')) |
        ConvertTo-Json -Compress"""
    return json.loads(subprocess.check_output([str(shell) if shell.exists() else "pwsh", "-NoProfile",
                                              "-NonInteractive", "-Command", command], cwd=ROOT,
                                              creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0)))


def require_snapshot(proof):
    source = proof["source"]
    expected = source["fingerprintBefore"]
    actual = current_fingerprint()
    require(expected == source["fingerprintAfter"] == actual,
            "Current source differs from the Architecture receipt")


def read_architecture_artifact(evidence, path):
    require(evidence.get("path") == path.relative_to(ROOT).as_posix(),
            f"Invalid Architecture artifact identity: {path.name}")
    require(path.resolve(strict=True) == path, f"Noncanonical Architecture artifact path: {path.name}")
    raw = path.read_bytes()
    require(evidence.get("sha256") == hashlib.sha256(raw).hexdigest(), f"Input changed: {path}")
    return raw


def validate_architecture_artifacts(proof, label):
    report_path = TREE / "BuildTruth" / f"RequiredSuite.{label}.json"
    junit_path = report_path.with_name(f"JUnit.{label}.xml")
    report = json.loads(read_architecture_artifact(proof["report"], report_path))
    junit_bytes = read_architecture_artifact(proof["junit"], junit_path)
    source = proof["source"]
    request = proof["request"]
    expected = dict(
        schema="RVX.RequiredSuite.Report", schemaVersion=1, status="passed", runId=proof["runId"],
        sourceCommit=source["commit"], sourceFingerprintBefore=source["fingerprintBefore"],
        sourceFingerprintAfter=source["fingerprintAfter"], selectedTests=proof["selectedTests"],
        junitSha256=proof["junit"]["sha256"], failure=None, failureCategory=None)
    expected.update({key: request[key] for key in (
        "baseRef", "configurePreset", "buildPreset", "testPreset", "configuration",
        "buildTargets", "requiredLabel", "expectedTestCount")})
    require(all(key in report and report[key] == value for key, value in expected.items())
            and Path(report["buildDir"]) == TREE and Path(report["junitPath"]) == junit_path,
            "Architecture report differs from the passed Release suite receipt")
    junit_evidence = proof["junit"]
    require(Path(report["junit"]["path"]) == junit_path
            and report["junit"]["sha256"] == junit_evidence["sha256"]
            and report["junit"]["outcome"] == junit_evidence["outcome"],
            "Architecture report has different JUnit evidence")

    junit = ET.fromstring(junit_bytes)
    cases = list(junit.iter("testcase"))
    names = [case.get("name", "") for case in cases]
    invalid_marks = {"failure", "error", "skipped"}
    require(junit.tag in ("testsuite", "testsuites") and sorted(names) == sorted(proof["selectedTests"])
            and all(not ({node.tag for node in case} & invalid_marks) and case.get("status") == "run"
                    and any(label in item.get("value", "").split(";")
                            for item in case.findall("properties/property[@name='cmake_labels']"))
                    for case in cases)
            and all(node.get(field, "0") == "0" for node in junit.iter()
                    for field in ("failures", "errors", "disabled", "skipped")),
            "Architecture JUnit contains a different selection or unsuccessful tests")


def read_architecture_receipt(receipt, commit):
    require(receipt and re.fullmatch("[0-9a-f]{32}", receipt), "An Architecture RequiredSuite run id is required")
    relative = f"build/Verification/RequiredSuite.{receipt}.json"
    architecture = ROOT / relative
    require(architecture.resolve(strict=True) == architecture, "Noncanonical Architecture receipt path")
    raw = architecture.read_bytes()
    proof = json.loads(raw)
    request = proof["request"]
    label = "lane.architecture"
    preset = "win_x64_release"
    build_dir = TREE.relative_to(ROOT).as_posix()
    required_request = dict(configurePreset=preset, buildPreset=preset, testPreset=preset + "_architecture",
                            buildDir=build_dir, configuration="Release", buildTargets=["RVXValidationArchitecture"],
                            requiredLabel=label)
    require(proof.get("schema") == "RVX.Verification.RequiredSuiteReceipt" and proof.get("schemaVersion") == 3
            and proof.get("immutableReceiptPath") == relative and proof.get("runId") == receipt
            and proof.get("requiredLabel") == label and proof["source"].get("commit") == commit
            and all(request.get(k) == v for k, v in required_request.items()),
            "Wrong Release Architecture RequiredSuite receipt")

    selected = proof["selectedTests"]
    outcome = proof["junit"]["outcome"]
    zero_fields = ("failureCount", "errorCount", "skippedCount", "notRunCount", "disabledSuiteCount")
    require(isinstance(selected, list), "Invalid Architecture test selection")
    count = len(selected)
    expected_count = request["expectedTestCount"]
    require(count > 0
            and all(isinstance(name, str) and name for name in selected) and len(set(selected)) == count
            and (expected_count is None or (type(expected_count) is int and expected_count == count))
            and type(outcome.get("testCaseCount")) is int and outcome["testCaseCount"] == count
            and all(type(outcome.get(k)) is int and outcome[k] == 0 for k in zero_fields),
            "Incomplete or unsuccessful Architecture test evidence")

    validate_architecture_artifacts(proof, label)
    require_snapshot(proof)
    # Subsequent runs replace the reports. Keep the immutable receipt as the pair pin.
    return proof["source"]["fingerprintBefore"]["digest"], {architecture: hashlib.sha256(raw).hexdigest()}


def build(tag, folder, receipt):
    commit = revision()
    source_digest, receipt_pins = read_architecture_receipt(receipt, commit)
    folder.mkdir(exist_ok=False)
    shared = dlls()
    sources = {**receipt_pins,
               **{p:digest(p) for p in [STOCK, VELOCITY, *HERE.glob("*.py"), HERE/"VelocityReadback.h"]}}
    _, shaders = measurement.shader_inputs(True)
    sources.update(shaders)
    verify_pins(sources)
    unpooled = host(pair_name(tag, "off"), False, False)
    before = host(tag+"-off-host", True, False)
    after = host(tag+"-on-host", True, True)
    require(before["inputs"] == after["inputs"] and all(before["inputs"][k] == v for k, v in unpooled["inputs"].items()),
            "Compiler, library or link inputs differ")
    require(all(p["stock"] == sources[STOCK] for p in (unpooled, before, after)), "Mixed Release executable")
    for unit in before["objects"]:
        left = Path(before["objects"][unit]["generated"]).read_text(encoding="utf-8")
        right = Path(after["objects"][unit]["generated"]).read_text(encoding="utf-8")
        require(left == (separate(right) if unit == VELOCITY.stem else right), "Unpaired motion capture code")
    live = HOME/pair_name(tag, "on")
    live.mkdir(exist_ok=False)
    shutil.copyfile(STOCK, live/STOCK.name)
    require(digest(live/STOCK.name) == sources[STOCK], "Candidate image differs from Release")
    for program in (unpooled, before, after):
        path = Path(program["image"])
        sources[path.parent/"result.json"] = digest(path.parent/"result.json")
        sources[path] = program["imageSHA256"]
        sources[path.with_suffix(".map")] = program["mapSHA256"]
        for unit in program["objects"].values():
            for name in ("source", "generated", "object"):
                sources[Path(unit[name])] = unit[name+"SHA256"]
    for arm in ("off", "on"):
        directory = HOME/pair_name(tag, arm)
        exe = directory/STOCK.name
        identity = dict(stock=str(STOCK), imageSHA256=digest(exe), dlls=shared, sourceCommit=commit,
                        sourceDigest=source_digest, architectureReceipt=receipt,
                        overlay=unpooled["objects"]["ObjectVelocityPass"]["generatedSHA256"] if arm == "off" else None,
                        recordingCache=arm == "on")
        write(directory/"identity.json", identity)
        _, _, bound = measurement.identity_for(pair_name(tag, arm))
        sources.update(bound)
    verify_pins(sources)
    require(revision() == commit and shared == dlls(), "Release inputs drifted")
    checked_digest, checked_pins = read_architecture_receipt(receipt, commit)
    require(checked_digest == source_digest and checked_pins == receipt_pins, "Release Architecture evidence drifted")
    return dict(schema=SCHEMA, tag=tag, stock=sources[STOCK], receipt=receipt, commit=commit,
                controlOverlay=unpooled["objects"]["ObjectVelocityPass"]["generatedSHA256"],
                pins={str(p):h for p, h in sources.items()})


def verify(tag, folder):
    proof = read(folder/"build.json")
    require(proof["schema"] == SCHEMA and proof["tag"] == tag and proof["commit"] == revision() and
            proof["stock"] == digest(STOCK), "Changed current pair")
    verify_pins({Path(p):h for p, h in proof["pins"].items()})
    for arm in ("off", "on"):
        path, item, _ = measurement.identity_for(pair_name(tag, arm))
        host_path = HOME/(tag+"-"+arm+"-host")
        require(not any(host_path.glob("*.dll")), "An unpinned DLL would shadow the motion host")
        require(item["overlay"] == (proof["controlOverlay"] if arm == "off" else None), "Mixed overlay")
        require(item["recordingCache"] == (arm == "on") and item["dlls"] == dlls() and
                (arm == "off" or digest(path) == proof["stock"]), "Mismatched control or candidate")
    return digest(folder/"build.json")


def capture(tag):
    for view in motion.VIEWS:
        for arm in ("off", "on"):
            name = tag+"-"+arm
            motion.capture(name+"-"+view, name+"-host", view, None if arm == "off" else tag+"-off-"+view, paired=True)
    pins = {}
    return dict(windows=audit.colors_and_motion(pins, tag+"-on", tag+"-off", tag+"-off-host"), reports=pins)


def colors(tag):
    """Keep the historical image check separate from the new same-source comparison."""
    pins = measurement.current_shaders(CONTROL.input_pins())
    pins.update({stock_color.REFERENCE:stock_color.REFERENCE_HASH})
    verify_pins(pins)
    original = read(stock_color.REFERENCE)
    require(original["passed"] and original["frameCount"] == 19, "Incomplete historical archive")
    off, _, archived = measurement.identity_for(pair_name(tag, "off"))
    pins.update(archived)
    base, target = HOME/(tag+"-control"), HOME/(tag+"-stock")
    base.mkdir()
    target.mkdir()
    env = {k:v for k, v in os.environ.items() if not k.upper().startswith("RVX_")}
    env["PATH"] = os.pathsep.join([str(RELEASE), str(TREE/"vcpkg_installed/x64-windows/bin"), env["PATH"]])
    rows, references = {}, {}
    for scene in CONTROL.SCENES:
        historical = stock_color.REFERENCE.parent/scene.name
        old, = [item for item in original["scenes"] if item["scene"] == scene.name]
        verify_pins({historical/name:h for name, h in old["evidence"].items()})
        CONTROL.validate_native(historical)
        prior = CONTROL.validate_window(scene, historical, read(historical/"launch.json")["settings"], pins)
        windows = []
        for folder, exe in ((base, off), (target, STOCK)):
            path = folder/scene.name
            path.mkdir()
            args = CONTROL.arguments(scene, path)
            settings = dict(RVX_VALIDATION_PRESET=CONTROL.PRESET, RVX_VALIDATION_SOURCE_COMMIT=revision(),
                            RVX_VALIDATION_RUN_ID=f"c7-{folder.name}-{scene.name}",
                            RVX_DX12_DEBUG_QUEUE_REPORT_PATH=str(path/"native.json"))
            write(path/"launch.json", dict(args=args, settings=settings, image=digest(exe), executable=str(exe),
                                           inputs={str(p):h for p, h in pins.items()}))
            with (path/"stdout.log").open("xb") as stream:
                subprocess.run(args, executable=str(exe), cwd=RELEASE, env={**env, **settings}, stdout=stream,
                               stderr=subprocess.STDOUT, check=True, timeout=600,
                               creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
            CONTROL.validate_native(path)
            windows.append(CONTROL.validate_window(scene, path, settings, pins))
        matched = CONTROL.compare(scene, *windows)
        references[scene.name] = [a["imageSha256"].lower() == b["imageSha256"].lower()
                                  for a, b in zip(prior, windows[1], strict=True)]
        rows[scene.name] = dict(matched=matched, files={p.name:digest(p) for p in (target/scene.name).iterdir()},
                                controlFiles={p.name:digest(p) for p in (base/scene.name).iterdir()})
        print(scene.name, len(matched), "same-source frames matched, historic matches", sum(references[scene.name]), flush=True)
    verify_pins(pins)
    write(target/"result.json", dict(schema="RVX.Velocity.Stock.v2", passed=True, image=digest(STOCK),
                                     scenes=rows, reference=stock_color.REFERENCE_HASH, historical=references))
    return dict(frameCount=audit.verify_stock({}, digest(STOCK), target.name), historical=references,
                stock=digest(target/"result.json"))


def measurements(tag, phase):
    names = (("before", "trace"), ("after", "trace")) if phase == "trace" else (
        ("before", "1"), ("after", "1"), ("after", "2"), ("before", "2"))
    results = {}
    for arm, suffix in names:
        name = tag+"-"+arm+"-"+suffix
        measurement.launch(name, pair_name(tag, "off" if arm == "before" else "on"),
                           "trace" if phase == "trace" else "bench")
        results[name] = digest(HOME/name/"result.json")
    return dict(reports=results)


def check_all(tag, folder, inputs):
    for phase in ("motion", "colors", "trace", "abba"):
        stage = read(folder/(phase+".json"))
        require(stage["inputs"] == inputs, "Mixed replay phase")
        for name, h in stage.get("reports", {}).items():
            verify_pins({HOME/name/"result.json":h})
    target = HOME/(tag+"-stock")
    verify_pins({target/"result.json":read(folder/"colors.json")["stock"]})
    stock = read(target/"result.json")
    before, _, _ = measurement.identity_for(pair_name(tag, "off"))
    pins = measurement.current_shaders(CONTROL.input_pins())
    for scene in CONTROL.SCENES:
        row = stock["scenes"][scene.name]
        windows = []
        for root, name, exe in ((HOME/(tag+"-control"), "controlFiles", before), (target, "files", STOCK)):
            d = root/scene.name
            verify_pins({d/n:h for n, h in row[name].items()})
            launch = read(d/"launch.json")
            require(launch["executable"] == str(exe) and launch["image"] == digest(exe) and
                    launch["args"] == CONTROL.arguments(scene, d), "Mixed color programs")
            CONTROL.validate_native(d)
            windows.append(CONTROL.validate_window(scene, d, launch["settings"], pins))
        require(CONTROL.compare(scene, *windows) == row["matched"], "Changed pair comparison")
    for view, (_, tick) in motion.VIEWS.items():
        scene = CONTROL.Scene(motion.gorge.SCENE_ID, view, tick, 3, motion.gorge.PACKAGE.name,
                              motion.gorge.ASSET_ID, motion.gorge.SEED)
        for arm in ("off", "on"):
            name = tag+"-"+arm+"-"+view
            d = HOME/name
            program = read(HOME/(tag+"-"+arm+"-host")/"result.json")
            launch = read(d/"launch.json")
            require(launch["executable"] == program["image"] and launch["args"] == CONTROL.arguments(scene, d)
                    and launch["inputPins"][program["image"]] == program["imageSHA256"] and
                    launch["settings"] == dict(RVX_VALIDATION_PRESET=CONTROL.PRESET,
                    RVX_VALIDATION_SOURCE_COMMIT=revision(), RVX_VALIDATION_RUN_ID="c7-"+name,
                    RVX_C7_OUTPUT=str(d/"velocity.csv"), RVX_DX12_DEBUG_QUEUE_REPORT_PATH=str(d/"native.json")),
                    "Wrong motion executable, window or capture binding")
            verify_pins({Path(p):h for p, h in launch["inputPins"].items()})
    proof = read(folder/"build.json")
    return dict(audit.audit(pair=tag), historical=stock["historical"], controlOverlay=proof["controlOverlay"])


def main(tag, phase, receipt):
    require(__debug__ and Path.cwd().resolve() == ROOT and re.fullmatch("[a-z][a-z0-9-]{0,11}", tag) and
            HOME.resolve() == HOME, "Expected a local checkout and a fresh tag")
    folder = HOME/(tag+"-pair")
    output = folder/(phase+".json")
    require(folder.resolve() == folder and not output.exists(), "Preserving prior pair evidence")
    if phase == "build":
        result = build(tag, folder, receipt)
    else:
        inputs = verify(tag, folder)
        if phase == "motion":
            result = capture(tag)
        elif phase == "colors":
            result = colors(tag)
        elif phase == "audit":
            result = check_all(tag, folder, inputs)
        else:
            result = measurements(tag, phase)
        require(verify(tag, folder) == inputs, "Mixed build")
        result["inputs"] = inputs
    write(output, result)
    print(phase, output, digest(output), flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("phase", choices=("build", "motion", "colors", "trace", "abba", "audit"))
    parser.add_argument("--receipt", help="Release lane.architecture RequiredSuite run id for the build phase")
    main(**vars(parser.parse_args()))
