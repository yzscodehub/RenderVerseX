"""Isolate image acquisition from the 900-tick no-validation alpha motion control."""
import argparse
import os
from pathlib import Path
import subprocess

import gorge_clock_reference as reference
from matrix import checked_bytes, digest, expect, parse, require, uint, write_output


def run(mode, root, arm="alpha"):
    root = root.absolute()
    name = f"sample05-endpoint-{mode}" + ("" if arm == "alpha" else "-" + arm)
    require(root == reference.HOME / name and not root.exists(), "Use an unused local endpoint control")
    old = reference.HOME / f"sample05-clock-view-{arm}-dx12"
    ledger, feature, gate, pin = reference.context("sample05", "dx12")
    base = reference.launch_for("sample05", "dx12", arm, old, feature, gate, pin)
    proof, _ = reference.registered(old / "receipt.json", ledger, old.name)
    require(proof["passed"] and base == parse(checked_bytes(old / "launch.json")), "Wrong source launch")
    args = base["arguments"].copy()
    args[args.index("--report") + 1] = str(root / reference.SAMPLE)
    i = args.index("--capture-window")
    require(args[i+1] == "3", "Unexpected window")
    del args[i:i+2]
    if mode == "finite":
        for option in ("--capture-tick", "--screenshot"):
            i = args.index(option)
            del args[i:i+2]
    else:
        args[args.index("--screenshot")+1] = str(root / reference.IMAGES[-1])
    env = dict(base["environment"], RVX_VALIDATION_RUN_ID=name)
    info = dict(schema="RVX.GorgeEndpoint.v1", mode=mode, arguments=args, environment=env,
                program=base["executableSha256"], source=base["runId"], visualApproval=False,
                performanceQualification=False, passed=False, started=reference.now())
    root.mkdir()
    try:
        with (root/"stdout.log").open("xb") as out, (root/"stderr.log").open("xb") as err:
            process = subprocess.run([base["executable"], *args], stdout=out, stderr=err,
                                     cwd=base["workingDirectory"], timeout=660, creationflags=subprocess.CREATE_NO_WINDOW,
                                     env={**{k:v for k,v in os.environ.items() if not k.upper().startswith("RVX_")}, **env})
        info["exitCode"] = process.returncode
        require(process.returncode == 0, "Native endpoint failed")
        pins = info["files"] = {f.name:digest(checked_bytes(f)) for f in root.iterdir() if f.is_file()}
        reference.check_logs(root,pins)
        report = parse(checked_bytes(root/reference.SAMPLE, pins[reference.SAMPLE]))
        expect(report, sampleName=reference.optical.NAME, validationRunId=name, diagnostics=False, width=2560,
               height=1440, backend="dx12", actualRenderPath="direct", **{"pass":True})
        frame = uint(report,"presentedFrameSequence",minimum=900)
        d = report["renderDiagnostics"]
        reference.timing.check_flags(d, arm)
        expect(d, sceneGIRequest="diffuse", sceneGISamples=1,
               nativeValidationEnabled=False, diffuseGICompleted=True, diffuseGIFrameSequence=frame,
               diffuseGIHistoryFrameSequence=frame, diffuseGIHistoryCommitted=True,
               diffuseGIInvalidSamples=0, diffuseGIFailureMask=0)
        require("Gorge tour elapsed seconds=15.000001" in report["resourceDiagnostics"], "Wrong route")
        if mode == "finite":
            require(not report["screenshotPath"] and not list(root.glob("*.ppm")), "Unexpected capture")
        else:
            expect(report["visualContractReceipt"],captureTick=900)
            info["image"] = pins[reference.IMAGES[-1]]
        info.update(frame=frame, rays=d["diffuseGIRays"], hits=d["diffuseGIHits"], work=d["sceneGI"],
                    jitter=d["postProcessActualExecution"]["currentJitterPixels"], passed=True)
        print(mode, info["rays"],info["hits"],info["jitter"])
    finally:
        info["finished"] = reference.now()
        write_output(root/"receipt.json",info)


if __name__ == "__main__":
    cli = argparse.ArgumentParser()
    cli.add_argument("--mode",choices=["finite","single"],required=True)
    cli.add_argument("--arm", choices=tuple(reference.timing.ORDER), default="alpha")
    cli.add_argument("--output",type=Path,required=True)
    args = cli.parse_args()
    run(args.mode,args.output,args.arm)
