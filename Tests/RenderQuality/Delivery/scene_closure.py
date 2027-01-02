"""Bounded control and actual WM_CLOSE on this test's own live sample."""
import argparse
from datetime import datetime, timezone
import os
import re
from pathlib import Path
import subprocess
import time

import scene_transport as scene
from transport_cost import path_messages
from matrix import checked_bytes, digest, expect, parse, require, uint, write_output


def clock():
    return datetime.now(timezone.utc).isoformat()


def exercise_restore(child, exe, log):
    """Send a minimize and a restore only to the window of our own live child."""
    import ctypes
    from ctypes import wintypes

    user = ctypes.WinDLL("user32", use_last_error=True)
    user.GetWindowThreadProcessId.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.DWORD)]
    user.GetWindowThreadProcessId.restype = wintypes.DWORD
    user.ShowWindowAsync.argtypes = [wintypes.HWND, ctypes.c_int]
    user.ShowWindowAsync.restype = wintypes.BOOL
    user.IsIconic.argtypes = [wintypes.HWND]
    user.IsIconic.restype = wintypes.BOOL
    env = dict(os.environ, RVX_OWNED_SAMPLE=str(exe), RVX_OWNED_ID=str(child.pid))
    handle = int(subprocess.check_output(
        ["pwsh", "-NoProfile", "-NonInteractive", "-Command",
         "$ErrorActionPreference='Stop';"
         "$child=Get-Process -Id ([int]$env:RVX_OWNED_ID);"
         "if ($child.Path -ine $env:RVX_OWNED_SAMPLE) {exit 2};"
         "for ($i=0; $i -lt 400 -and $child.MainWindowHandle.ToInt64() -eq 0; $i++) "
         "{ Start-Sleep -Milliseconds 25; $child.Refresh() };"
         "$child.MainWindowHandle.ToInt64()"],
        env=env, timeout=15, creationflags=subprocess.CREATE_NO_WINDOW))

    def owned():
        pid = wintypes.DWORD()
        require(handle and child.poll() is None and
                user.GetWindowThreadProcessId(handle, ctypes.byref(pid)) and pid.value == child.pid,
                "Missing owned sample window")

    def show(command, minimized):
        owned()
        require(user.ShowWindowAsync(handle, command), "Window state request failed")
        until = time.monotonic() + 6
        while time.monotonic() < until:
            owned()
            if bool(user.IsIconic(handle)) == minimized:
                return clock()
            time.sleep(.02)
        raise ValueError("Owned window state was not observed")

    before = b"Scene GI paths: frame=" in log.read_bytes()
    minimized = show(6, True)  # SW_MINIMIZE
    time.sleep(1.1)
    restored = show(9, False)  # SW_RESTORE
    return dict(beforeFirstReadbackLog=not before, minimized=minimized, restored=restored)


def close_live(child, exe, log):
    # Verify that the owned process is alive and GI has already retired a
    # diagnostic readback. Never select windows by class, title or focus.
    deadline = time.monotonic() + 40
    while True:
        require(child.poll() is None, "Interactive process stopped before the close request")
        # Close normally even when readiness stalls, preserving the failure
        # reason in the report. The audit still requires an actual GPU row.
        if b"Scene GI paths: frame=" in log.read_bytes() or time.monotonic() >= deadline:
            time.sleep(1)
            require(child.poll() is None, "Interactive process exited on its own")
            env = dict(os.environ, RVX_OWNED_SAMPLE=str(exe), RVX_OWNED_ID=str(child.pid))
            res = subprocess.run(["pwsh", "-NoProfile", "-NonInteractive", "-Command",
                                  "$ErrorActionPreference='Stop';"
                                  "$child = Get-Process -Id ([int]$env:RVX_OWNED_ID);"
                                  "if ($child.Path -ine $env:RVX_OWNED_SAMPLE -or "
                                  "$child.MainWindowHandle.ToInt64() -eq 0 -or !$child.CloseMainWindow()) {exit 2}"],
                                 env=env, timeout=10, creationflags=subprocess.CREATE_NO_WINDOW)
            require(res.returncode == 0, "Could not close this process's window normally")
            return
        time.sleep(.25)


def check(root, api, mode, info):
    report = parse(checked_bytes(root / "sample.json"))
    native = parse(checked_bytes(root / "native.json"))
    scene.check_native(native, api)
    log = checked_bytes(root / "native.log").decode("utf-8-sig", errors="replace")
    scene.check_log(log, api)
    scene.matrix.check_log(root / "native.log")  # Include errors during and after the clean-up drain.
    info["submitted"] = uint(report, "submittedFrameSequence", minimum=1)
    info["presented"] = frame = uint(report, "presentedFrameSequence", minimum=1)
    messages = path_messages(log, 1, frame)
    require(messages["duringMeasurement"] > 0 and messages["observedPathMax"] > 0
            and not messages["reportedTruncations"], "Missing GI work or a truncated path")
    info["paths"] = messages
    startup = re.findall(r"Scene GI live presentation: frame=(\d+)", log)
    if mode == "finite":
        require(not startup, "Bounded sample incorrectly entered live activation")
    else:
        require(len(startup) == 1 and 0 < int(startup[0]) <= frame, "Missing initial presented GI execution")
        info["firstQualifiedLiveFrame"] = int(startup[0])
    require(info["exitCode"] == 0, "Native sample rejected shutdown, see sample.json and native.log")
    expect(report, backend=api, requestedBackend=api, sampleName="authored-living-room", actualRenderPath="direct",
           requestedRenderPath="direct", width=2560, height=1440, quality="high", visualContractReceipt=None,
           validationRunId=root.name, fallbackReasons=[], assetLoaded=True, **{"pass": True})
    expect(report["readiness"], ready=True)
    d = report["renderDiagnostics"]
    expect(d, sceneGIRequest="diffuse", sceneGISamples=1, diffuseGIRequested=True,
           diffuseGIFailureMask=0, diffuseGIInvalidSamples=0)
    require("sceneGIExecutionReceipt" not in d, "Only a benchmark may export this execution receipt")
    if mode == "finite" or "sceneGI" in d:
        expect(d, diffuseGIFrameSequence=frame, diffuseGIHistoryFrameSequence=frame,
               diffuseGIHistoryCommitted=True, diffuseGICompleted=True)
        require(frame == info["submitted"] and uint(d["sceneGI"], "receivers", minimum=1)
                and uint(d, "diffuseGIRays", minimum=1), "Unmatched or empty GI readback")
    info["hasPresentedGIReadback"] = "sceneGI" in d


def run(root, api, mode):
    root = root.resolve()
    require(os.name == "nt" and root.is_relative_to(scene.ROOT / "build/RVXBatch01"), "Invalid Windows test root")
    root.mkdir(exist_ok=False)
    exe = scene.EXE
    shader = scene.BUILD / "Tests/Fixtures/Gfx25CandidateShaders" / scene.history.BACKENDS[api]
    args = [str(exe), "--sample", "authored-living-room", "--backend", api, "--cooked-shader-root", str(shader),
            "--quality", "high", "--pipeline", "deferred", "--render-path", "direct", "--width", "2560",
            "--height", "1440", "--borderless-window", "--scene-gi", "diffuse", "--scene-gi-samples", "1",
            "--showcase-profile", "realtime", "--report", str(root / "sample.json"), "--diagnostics", "--validation"]
    if mode == "finite":
        args += ["--frames", "8", "--smoke", "--wait-ready", "--ready-max-frames", "2400"]
    elif mode == "zero":
        args += ["--frames", "0"]
    commit = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=scene.ROOT, text=True).strip()
    spec = dict(RVX_VALIDATION_RUN_ID=root.name, RVX_VALIDATION_SOURCE_COMMIT=commit,
                RVX_VALIDATION_PRESET="win_x64_release")
    name = "RVX_DX12_DEBUG_QUEUE_REPORT_PATH" if api == "dx12" else "RVX_VULKAN_VALIDATION_REPORT_PATH"
    spec[name] = str(root / "native.json")
    env = {k:v for k,v in os.environ.items() if not k.upper().startswith("RVX_")}
    env.update(spec)
    info = dict(schema="RVX.SceneGI.WindowClosure.v1", backend=api, mode=mode, arguments=args,
                environment=spec, started=clock(), closeRequested=False, passed=False,
                executableSha256=digest(checked_bytes(exe)), fixtureSha256=digest(checked_bytes(shader.with_suffix(".sha256"))))
    try:
        log = root / "native.log"
        with log.open("xb") as out, subprocess.Popen(args, cwd=root, env=env, stdout=out,
                stderr=subprocess.STDOUT, creationflags=subprocess.CREATE_NO_WINDOW) as child:
            try:
                if mode == "restore":
                    info["window"] = exercise_restore(child, exe, log)
                if mode != "finite":
                    close_live(child, exe, log)
                    info.update(closeRequested=True, closeRequestedAt=clock())
                info["exitCode"] = child.wait(timeout=150 if mode == "finite" else 40)
            finally:
                if child.poll() is None:
                    # Scope cleanup to the exact child created above.
                    info["timedOutOrInterrupted"] = True
                    child.kill()
                    child.wait(timeout=10)
        check(root, api, mode, info)
        require(digest(checked_bytes(exe)) == info["executableSha256"] and
                digest(checked_bytes(shader.with_suffix(".sha256"))) == info["fixtureSha256"], "Deployment changed")
        info["passed"] = True
    except Exception as exc:
        info["error"] = str(exc)
        raise
    finally:
        info["finished"] = clock()
        info["sha256"] = {f.name:digest(checked_bytes(f)) for f in root.iterdir() if f.is_file()}
        write_output(root / "result.json", info)
    print(api, mode, info["presented"], "graceful:", info["passed"])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--mode", choices=("default", "zero", "finite", "restore"), required=True)
    parser.add_argument("--backend", choices=scene.APIS, required=True)
    options = parser.parse_args()
    run(options.output, options.backend, options.mode)
