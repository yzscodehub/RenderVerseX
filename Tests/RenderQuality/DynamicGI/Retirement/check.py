"""Suspend only the isolated sample's own window after a completed 2K capture."""
import argparse
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import time

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[3]
HOME = ROOT/"build/G3"
SHARED = ROOT/"Tests/ProbeVisibilityValidation/RoomCamera"
sys.path[:0] = [str(HERE.parent),str(SHARED)]
import room
from build import build_host
from layered import catalog
from room import check, sha, write

RUNNER = "Samples/Common/Private/SampleRunner.cpp"


def transform(path,text):
    anchor = "            sample->Shutdown(context);\n            const bool baselineCameraRestored"
    check(path==ROOT/RUNNER and text.count(anchor)==1, "Teardown insertion site changed")
    injection = r"""            const auto testSurface = window->CaptureRenderSurface();
            const HWND testWindow = reinterpret_cast<HWND>(testSurface.nativeWindow);
            DWORD ownerProcess = 0;
            if (!succeeded || !report.pass || testSurface.platform != HAL::NativeSurfacePlatform::Win32 ||
                !testWindow || !::GetWindowThreadProcessId(testWindow, &ownerProcess) ||
                ownerProcess != ::GetCurrentProcessId())
                std::abort();
            ::ShowWindow(testWindow, SW_SHOWMINNOACTIVE);
            if (!::IsIconic(testWindow))
                std::abort();
            RVX_CORE_INFO("RVX_TEST_OWN_SURFACE_MINIMIZED");
"""
    return text.replace(anchor,injection+anchor)


def main(tag,backend):
    check(os.name=="nt" and Path.cwd().resolve()==ROOT and HOME.resolve()==HOME and
          re.fullmatch("[a-z][a-z0-9-]{0,22}",tag),"Expected new Windows trial")
    root = HOME/tag
    root.mkdir()
    build = HOME/(tag+"-app")
    build_host(build.name,base=HOME,image_stem="RetireProbe",schema="RVX.TestRetirementHost.v1",
               unit_suffix="retire",replacements=[(RUNNER,"Samples/Common","RVX_SampleCommon","?Run@SampleRunner@")],
               source_transform=transform,include_dir=HERE,source_files=[Path(__file__).resolve(),SHARED/"build.py"],
               extra_includes={RUNNER:[ROOT/"Samples/Common/Private"]})
    pins = catalog(root,backend)
    control, interrupted = root/"regular", root/"suspended"
    room.capture(root/"baseline",control,2621,"history","sweep",layers=True,backend=backend,samples=4)
    args = json.loads((control/"command.json").read_bytes())
    program = "RenderVerseSamplesCooked.exe"
    target = root/"candidate"/program
    check(args[0]==str(root/"baseline"/program) and sha(target)==pins["binaries"]["baseline"][program],
          "Unbound stock host")
    shutil.copyfile(build/"RetireProbe.exe",target)
    identity = sha(target)
    args = [v.replace(str(root/"baseline"),str(root/"candidate")).replace(str(control),str(interrupted))
            for v in args]
    interrupted.mkdir()
    write(interrupted/"command.json",args)
    log = interrupted/"host.log"
    start = time.monotonic()
    with log.open("xb") as f:
        status = subprocess.run(args,cwd=interrupted,env={k:v for k,v in os.environ.items()
                                if not k.upper().startswith("RVX_")},stdout=f,stderr=subprocess.STDOUT,timeout=120)
    elapsed = time.monotonic()-start
    text = log.read_text(encoding="utf-8",errors="replace")
    checks = {"rejected":text.count("ECS source surface rejected:"),"pending":text.count("ECS World shutdown drain pending:")}
    d = json.loads((interrupted/"report.json").read_bytes())
    frame = d["visualContractReceipt"]
    messages = [s for s in d["resourceDiagnostics"] if "Presentation surface unavailable during sample retirement" in s]
    check(status.returncode==1 and not d["pass"] and d["backend"]==backend and len(messages)==1 and
          "0x0" in messages[0] and "generation=" in messages[0] and
          "RVX_TEST_OWN_SURFACE_MINIMIZED" in text and "RenderVerseX Engine Shutdown Complete" in text and
          1<=checks["rejected"]<=12 and checks["pending"]<=12, "Wrong surface failure or teardown retry count")
    check(frame["satisfied"] and frame["captureTick"]==120 and
          0<d["presentedFrameSequence"]==frame["captureCarryingFrameSequence"] and
          d["width"]==2560 and d["height"]==1440 and not d["fallbackReasons"] and sha(target)==identity and
          all(d["renderDiagnostics"]["nativeValidation"+k] is True for k in ("Available","Enabled","ReadComplete")) and
          all(d["renderDiagnostics"]["nativeValidation"+k+"Count"]==0 for k in ("Warning","Error","Corruption")),
          "Missing complete presentation, device identity or clean native diagnostics")
    paths = [Path(__file__).resolve(),build/"result.json",root/"inputs.json",target,ROOT/RUNNER,
             *(folder/leaf for folder in (control,interrupted) for leaf in ("command.json","report.json","host.log","frame.ppm"))]
    write(root/"result.json",dict(schema="RVX.SurfaceRetirement.v1",backend=backend,passed=True,
          controlExit=0,interruptedExit=status.returncode,interruptedRunSeconds=elapsed,
          frame=d["presentedFrameSequence"],diagnostic=messages[0],counts=checks,files={str(p):sha(p) for p in paths}))
    print(backend,"ordinary capture passed, suspended capture failed closed",messages[0],checks)


if __name__=="__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--backend",choices=("dx12","vulkan"),required=True)
    main(**vars(parser.parse_args()))
