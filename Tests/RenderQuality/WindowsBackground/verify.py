"""Check only the sample process's own Windows surfaces during a real bounded presentation."""
import argparse
import ctypes as ct
from ctypes import wintypes as wt
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import time

ROOT = Path(__file__).resolve().parents[3]
TREE = ROOT/"build/win_x64_release"
EXE = TREE/"Samples/RenderVerseSamples/Release/RenderVerseSamplesCooked.exe"
HOME = ROOT/"build/DXRecovery"
USER = ct.WinDLL("user32", use_last_error=True)
CALLBACK = ct.WINFUNCTYPE(wt.BOOL, wt.HWND, wt.LPARAM)
HWND_BOTTOM = 1
WS_EX_TOPMOST = 8
GWL_EXSTYLE = -20


def win(name, result, *args):
    method = getattr(USER, name)
    method.restype, method.argtypes = result, args
    return method


create = win("CreateWindowExW", wt.HWND, wt.DWORD, wt.LPCWSTR, wt.LPCWSTR, wt.DWORD,
             ct.c_int, ct.c_int, ct.c_int, ct.c_int, wt.HWND, wt.HMENU, wt.HINSTANCE, wt.LPVOID)
destroy = win("DestroyWindow", wt.BOOL, wt.HWND)
position = win("SetWindowPos", wt.BOOL, wt.HWND, wt.HWND, ct.c_int, ct.c_int, ct.c_int, ct.c_int, wt.UINT)
visible = win("IsWindowVisible", wt.BOOL, wt.HWND)
iconic = win("IsIconic", wt.BOOL, wt.HWND)
foreground = win("GetForegroundWindow", wt.HWND)
enumerate_windows = win("EnumWindows", wt.BOOL, CALLBACK, wt.LPARAM)
get_owner = win("GetWindowThreadProcessId", wt.DWORD, wt.HWND, ct.POINTER(wt.DWORD))
style = win("GetWindowLongPtrW", ct.c_ssize_t, wt.HWND, ct.c_int)
rect = win("GetClientRect", wt.BOOL, wt.HWND, ct.POINTER(wt.RECT))
window_dpi = win("GetWindowDpiAwarenessContext", wt.HANDLE, wt.HWND)
set_probe_dpi = win("SetThreadDpiAwarenessContext", wt.HANDLE, wt.HANDLE)


def require(condition, message):
    if not condition:
        raise ValueError(message)


def sha(path):
    with path.open("rb") as handle:
        return hashlib.file_digest(handle, "sha256").hexdigest()


def read(path):
    return json.loads(path.read_bytes())


def owned(handle, pid):
    owner = wt.DWORD()
    return bool(handle and get_owner(handle, ct.byref(owner)) and owner.value == pid)


def inspect(pid, marker, stats):
    # Relative position against a private, invisible marker. No external
    # window title, image, handle or process information is retained.
    passed_marker = False
    active = foreground()
    stats["polls"] += 1
    stats["foreground"] += int(owned(active, pid))

    @CALLBACK
    def visit(handle, unused):
        nonlocal passed_marker
        if handle == marker:
            passed_marker = True
        elif owned(handle, pid) and visible(handle):
            # Record placement before checking DPI or area. An iconic
            # surface can have no client area and must still fail.
            stats["visible"] += 1
            stats["aboveMarker"] += int(not passed_marker)
            stats["topmost"] += int(bool(style(handle, GWL_EXSTYLE) & WS_EX_TOPMOST))
            stats["minimized"] += int(bool(iconic(handle)))
            area = wt.RECT()
            logical = wt.RECT()
            rect(handle, ct.byref(logical))
            # The Python observer may see virtualized coordinates. Match the
            # window only for this thread's measurement, then restore it.
            context = window_dpi(handle)
            previous = set_probe_dpi(context) if context else None
            if not previous:
                stats["missingClient"] += 1
                return True
            try:
                available = rect(handle, ct.byref(area))
            finally:
                if not set_probe_dpi(previous):
                    stats["dpiRestoreFailures"] += 1
            if available and area.right > 0 and area.bottom > 0:
                for metric, size in (("observerSizes", logical), ("clientSizes", area)):
                    key = f"{size.right}x{size.bottom}"
                    stats[metric][key] = stats[metric].get(key, 0)+1
                stats["fullSize"] += int((area.right, area.bottom) == (2560, 1440))
            else:
                stats["missingClient"] += 1
        return True

    require(enumerate_windows(visit, 0) and passed_marker, "Window order marker unavailable")


def capture(root, backend, variant):
    folder = root/variant
    folder.mkdir()
    shader = TREE/"Tests/Fixtures/Gfx25CandidateShaders"/("DX12" if backend == "dx12" else "Vulkan")
    command = [str(EXE), "--sample", "authored-living-room", "--backend", backend,
               "--cooked-shader-root", str(shader), "--pipeline", "deferred", "--render-path", "direct",
               "--quality", "high", "--view", "hero", "--frames", "120", "--capture-tick", "120",
               "--fixed-delta", "0.0166666666666667", "--wait-ready", "--ready-timeout-ms", "240000",
               "--ready-max-frames", "2400", "--width", "2560", "--height", "1440",
               "--screenshot", str(folder/"frame.ppm"), "--report", str(folder/"sample.json"),
               "--diagnostics", "--validation", "--showcase-profile", "cinematic", "--showcase-tour",
               "--room-gi", "--room-gi-ssr", "--room-gi-seed", "2603", "--room-exposure-ev100", "1"]
    if variant == "borderless-smoke":
        command.extend(["--borderless-window", "--smoke"])
    run_id = root.name+"-"+variant
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith(("RVX_", "GTEST_"))}
    env.update(RVX_VALIDATION_RUN_ID=run_id, RVX_VALIDATION_PRESET="win_x64_release",
               RVX_VALIDATION_SOURCE_COMMIT=subprocess.check_output(
                   ["git", "rev-parse", "HEAD"], text=True, creationflags=subprocess.CREATE_NO_WINDOW).strip())
    key = "RVX_DX12_DEBUG_QUEUE_REPORT_PATH" if backend == "dx12" else "RVX_VULKAN_VALIDATION_REPORT_PATH"
    env[key] = str(folder/"native.json")
    stats = dict(polls=0, visible=0, fullSize=0, aboveMarker=0, topmost=0, foreground=0, minimized=0,
                 missingClient=0, dpiRestoreFailures=0, observerSizes={}, clientSizes={})
    # WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, WS_POPUP. Never show the marker.
    marker = create(0x08000080, "STATIC", "RVX background order witness", 0x80000000,
                    0, 0, 16, 16, None, None, None, None)
    require(marker, "Cannot create order marker")
    try:
        require(position(marker, HWND_BOTTOM, 0, 0, 0, 0, 0x0013 | 0x0200), "Cannot set marker order")
        with (folder/"host.log").open("xb") as log, subprocess.Popen(
                command, cwd=folder, env=env, stdout=log, stderr=subprocess.STDOUT,
                creationflags=subprocess.CREATE_NO_WINDOW) as child:
            start = time.monotonic()
            try:
                while child.poll() is None:
                    inspect(child.pid, marker, stats)
                    require(not stats["foreground"] and not stats["aboveMarker"] and not stats["topmost"],
                            "Sample window was foreground or above the background marker")
                    require(time.monotonic()-start < 300, "Bounded capture timed out")
                    try:
                        child.wait(timeout=.025)
                    except subprocess.TimeoutExpired:
                        pass
            finally:
                if child.poll() is None:
                    child.terminate()
                    child.wait()
                (folder/"observation.json").write_text(json.dumps(dict(
                    stats=stats, command=command, exitCode=child.returncode), indent=2), encoding="utf8")
    finally:
        destroy(marker)
    require(child.returncode == 0 and stats["fullSize"] == stats["visible"] >= 10 and not stats["minimized"] and
            not stats["missingClient"] and not stats["dpiRestoreFailures"],
            "A real, visible, non-minimized 2K surface must present")
    report, native = read(folder/"sample.json"), read(folder/"native.json")
    frame = report["presentedFrameSequence"]
    d = report["renderDiagnostics"]
    trace = d["presentedSSRTrace"]
    receipt = report["visualContractReceipt"]
    require(report["pass"] and report["validationRunId"] == run_id and report["backend"] == backend and
            report["assetLoaded"] and report["showcaseTour"] and report["showcaseProfile"] == "cinematic" and
            [report["width"], report["height"]] == [2560, 1440] and receipt["cameraBookmarkId"] == "hero" and
            receipt["captureTick"] == 120 and receipt["captureCarryingFrameSequence"] == frame and
            frame == d["diffuseGIFrameSequence"] == d["diffuseGIHistoryFrameSequence"] == trace["frameSequence"] and
            d["diffuseGIHistoryCommitted"] and d["diffuseGIHistorySampled"] and not d["diffuseGIInvalidSamples"] and
            0 < d["diffuseGIRays"]*.01 <= d["diffuseGIHits"] <= d["diffuseGIRays"] and trace["executed"] and
            trace["tracePassCount"] == trace["resolvePassCount"] == 1 and trace["hiZPassCount"] == 12 and
            native["available"] and native["readComplete"] and
            not any(native[k] for k in ("warningCount", "errorCount", "corruptionCount")), "Invalid GPU capture")
    pixels = (folder/"frame.ppm").read_bytes()
    header = b"P6\n2560 1440\n255\n"
    require(pixels.startswith(header) and len(pixels) == len(header)+2560*1440*3 and
            len(set(pixels[len(header)::3075])) >= 64, "Empty or corrupt framebuffer readback")
    return dict(stats=stats, frame=frame, rays=d["diffuseGIRays"], hits=d["diffuseGIHits"],
                files={p.name: sha(p) for p in folder.iterdir() if p.is_file()})


def verify(tag, backend):
    require(ROOT == Path.cwd() and HOME.resolve() == HOME and re.fullmatch("[a-z][a-z0-9-]{0,45}", tag),
            "Use a new local verification tag")
    root = HOME/tag
    root.mkdir()
    keys = [EXE, Path(__file__).resolve(), ROOT/"Source/Runtime/HAL/Private/GLFW/GLFWWindow.cpp",
            ROOT/"Samples/Common/Private/SampleRunner.cpp", ROOT/"Samples/Common/Include/Samples/SampleRunner.h"]
    pins = {str(p.relative_to(ROOT)): sha(p) for p in keys}
    doc = dict(backend=backend, pins=pins, runs={}, passed=False)
    try:
        for variant in ("borderless-smoke", "decorated-bounded"):
            doc["runs"][variant] = capture(root, backend, variant)
            print(variant, doc["runs"][variant]["stats"], flush=True)
        require(all(sha(ROOT/k) == v for k, v in pins.items()), "Inputs changed")
        doc["passed"] = True
    except Exception as exc:
        doc["error"] = str(exc)
        raise
    finally:
        (root/"result.json").write_text(json.dumps(doc, indent=2, allow_nan=False), encoding="utf8")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--backend", choices=("dx12", "vulkan"), required=True)
    verify(**vars(parser.parse_args()))
