"""Compare the cost of the temporary recovery dispatches, isolated from ordinary queue throughput."""
import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

import dispatch_host

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
import capture
import evidence
from capture import HOME, ROOT, PACKAGE, read, digest, finish, require


def launch(root, app, backend, event, seed, commit):
    folder = root/f"{event}-142-{seed}"
    folder.mkdir()
    cfg = dict(backend=backend,commit=commit,mode=3,samples=8,adaptive=True,recovery=True)
    cmd = capture.command(root,folder,app,event,142,seed,cfg)
    args = cmd["args"]
    args[args.index("--validation")] = "--no-validation"
    args.remove("--exposure-qualification-probe")
    cmd["settings"].pop("RVX_DX12_DEBUG_QUEUE_REPORT_PATH",None)
    cmd["settings"]["RVX_COAT_TIMING"] = "1"
    capture.write_json(folder/"command.json",cmd)
    env = {k:v for k,v in os.environ.items() if not k.upper().startswith(("RVX_","GTEST_"))}
    with (folder/"host.log").open("xb") as target:
        subprocess.run(args,cwd=folder,stdout=target,stderr=subprocess.STDOUT,env={**env,**cmd["settings"]},
                       creationflags=subprocess.CREATE_NO_WINDOW,timeout=420,check=True)
    log = (folder/"host.log").read_text("utf8",errors="replace")
    require(re.findall(r"Selected GPU: ([^\r\n]+)",log)==[finish.compare.TARGET],"Wrong hardware")
    doc = read(folder/"sample.json")
    require(Path(doc["assetRoot"])==app/capture.station.ROOM and
            Path(doc["runtimeComposition"]["cookedShaderRoot"])==app/"Shaders" and
            not doc["runtimeComposition"]["sourceShaderFallbackEnabled"] and
            all(a["verified"] for a in doc["assets"]), "Wrong timing stage")
    result = dispatch_host.validate(folder,backend,event)
    require(0 < result["activeFrames"] <= 17 and result["ordinaryFrames"] > 0,"Missing cost bracket")
    print(backend, event, seed, result["byCount"],flush=True)
    return dict(name=folder.name,seed=seed,files=finish.inventory(folder),**result)


def main(tag,build,package):
    root = capture.destination(tag)
    exe,recipe,pins = capture.input_files(build,package,host=dispatch_host,suffix="recovery-timing")
    hp = HOME/build/"result.json"
    require((hp.relative_to(ROOT).as_posix(),digest(hp)) in evidence.receipts() and
            recipe==evidence.bind(package,pins) and recipe["recovery"] and
            capture.cook.inventory(HOME/package/"Perf/Shaders")==recipe["perfShaders"], "Stale timing data")
    capture.cook.check_package(recipe["stock"],recipe["perfShaders"],recipe["perfChanged"],
                               **{k:recipe[k] for k in ("primary","producer","resolve","extra","filter","trace","recovery")})
    for path in (Path(__file__).resolve(), Path(evidence.__file__)):
        pins[path]=digest(path)
    commit = subprocess.check_output(["git","rev-parse","HEAD"],text=True,creationflags=subprocess.CREATE_NO_WINDOW).strip()
    backend = recipe["backend"]
    report = dict(schema="RVX.Irradiance.RecoveryCost.v1",passed=False,backend=backend,commit=commit,
                  package=package,build=build,queue="GraphicsOnly",sensor=str(capture.station.LIVE),runs=[],
                  pins={str(k):v for k,v in pins.items()})
    root.mkdir()
    try:
        archive = root/"app"
        files = finish.room.stage(archive,HOME/package/"Perf/Shaders")
        shutil.copyfile(exe,archive/exe.name)
        files[exe.name] = digest(exe)
        require(all(files["Assets/AuthoredLivingRoomCooked/"+p.relative_to(PACKAGE).as_posix()]==h
                    for p,h in pins.items() if p.is_relative_to(PACKAGE)), "Changed asset inputs")
        with capture.station.activate(archive,files) as live:
            for event,seed in (("cut",2603),("object",2603),("object",2617),("cut",2617)):
                report["runs"].append(launch(root,live,backend,event,seed,commit))
        require(all(finish.inventory(root/r["name"])==r["files"] for r in report["runs"]), "Timing evidence changed")
        capture.verify(pins)
        report.update(stage=files,passed=True)
    except Exception as exc:
        report["failure"]=f"{type(exc).__name__}: {exc}"
        raise
    finally:
        capture.write_json(root/"result.json",report)


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("tag")
    cli.add_argument("--build",required=True)
    cli.add_argument("--package",required=True)
    main(**vars(cli.parse_args()))
