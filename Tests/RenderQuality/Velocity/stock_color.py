"""Recheck the production image against the existing four-scene, 19-frame archive."""
import argparse
from pathlib import Path
import os
import re
import subprocess

from velocity_capture import HOME, gorge
from run_gorge import STOCK, RELEASE, ROOT, TREE, digest, read, require, revision, write

control = gorge.stock_control
REFERENCE = ROOT/"build/G295/control/stock.json"
REFERENCE_HASH = "67153d6ffa818cdf2ddcd0de74b7233703105234136a1d845184cd7841c14105"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    options = parser.parse_args()
    require(__debug__ and Path.cwd().resolve() == ROOT and re.fullmatch(gorge.NAME_PATTERN, options.tag),
            "Expected the Windows checkout and an isolated tag")
    target = HOME/options.tag
    commit = revision()
    pins = control.input_pins()
    pins.update({REFERENCE: REFERENCE_HASH, **gorge.launcher_pins(Path(__file__).resolve())})
    control.verify_pins(pins)
    original = read(REFERENCE)
    require(original["passed"] is True and original["frameCount"] == 19, "Incomplete baseline archive")
    target.mkdir(exist_ok=False)
    env = {key: value for key, value in os.environ.items() if not key.upper().startswith("RVX_")}
    env["PATH"] = os.pathsep.join([str(RELEASE), str(TREE/"vcpkg_installed/x64-windows/bin"), env["PATH"]])
    results = {}
    for scene in control.SCENES:
        reference = REFERENCE.parent/scene.name
        previous, = [entry for entry in original["scenes"] if entry["scene"] == scene.name]
        control.verify_pins({reference / n: sha for n, sha in previous["evidence"].items()})
        prior = read(reference/"launch.json")
        control.validate_native(reference)
        expected = control.validate_window(scene, reference, prior["settings"], pins)
        current = target/scene.name
        current.mkdir()
        args = control.arguments(scene, current)
        settings = dict(RVX_VALIDATION_PRESET=control.PRESET, RVX_VALIDATION_SOURCE_COMMIT=commit,
                        RVX_VALIDATION_RUN_ID=f"c7-{options.tag}-{scene.name}",
                        RVX_DX12_DEBUG_QUEUE_REPORT_PATH=str(current/"native.json"))
        write(current/"launch.json", dict(args=args, settings=settings, image=digest(STOCK),
              inputs={str(p): h for p, h in pins.items()}))
        with (current/"stdout.log").open("xb") as output:
            subprocess.run(args, cwd=RELEASE, env={**env, **settings}, stdout=output,
                           stderr=subprocess.STDOUT, check=True, timeout=500,
                           creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
        control.validate_native(current)
        frames = control.validate_window(scene, current, settings, pins)
        matched = control.compare(scene, expected, frames)
        results[scene.name] = dict(matched=matched, files={p.name: digest(p) for p in current.iterdir()})
        print(scene.name, len(matched), "matched", flush=True)
    control.verify_pins(pins)
    require(revision() == commit and sum(len(a["matched"]) for a in results.values()) == 19,
            "Incomplete or mixed snapshot")
    write(target/"result.json", dict(schema="RVX.Velocity.Stock.v1", passed=True, sourceCommit=commit,
          image=digest(STOCK), reference=REFERENCE_HASH, scenes=results))


if __name__ == "__main__":
    main()
