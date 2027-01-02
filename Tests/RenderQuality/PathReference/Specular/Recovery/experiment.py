"""Record matched resets and settled controls with the same camera, seed and table pose."""
import argparse
from pathlib import Path
import sys

import numpy as np
import schedule
import history_host

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
import capture
from capture import require, read, digest

SCHEMA = "RVX.Specular.RecoveryCapture.v1"
TICKS = (118, 119, 120, 122, 126, 134, 142)
SUITES = {
    "pilot": (("cut", 118), ("object", 118)),
    "warm": (("warmcut", 118), ("warmobject", 118)),
    "exit": (("cut", 134), ("object", 134)),
    "steady": (("fixed", 120), ("move", 120)),
    "cold": tuple((p, t) for t in TICKS for p in ("cut", "object")),
    "settled": tuple((p, t) for t in TICKS for p in ("warmcut", "warmobject")),
    "independent": tuple((p, t) for t in (118, 120, 134) for p in ("cut", "object")),
    "heldout": tuple((p, t) for t in (118, 120, 134) for p in ("warmcut", "warmobject")),
}
PASSES = (("IrradianceRecovery4", 16), ("IrradianceRecovery8", 8), ("IrradianceRecovery16", 4))


def expected_age(pose, tick, camera):
    if pose in schedule.CAMERAS:
        last = schedule.trigger(pose) if tick >= schedule.trigger(pose) else 1
    elif pose in schedule.OBJECTS:
        frames = camera["frames"]
        require(tick == len(frames), "Incomplete scene revision track")
        last = max([1]+[b["tick"] for a,b in zip(frames,frames[1:]) if a["sceneRevision"] != b["sceneRevision"]])
    else:
        last = 1
    return min(17, 1 + tick - last)


def check_output(folder, row, enabled):
    stamp, planes = history_host.read(folder, row["frame"])
    require(stamp["schema"] == history_host.CAPTURE_SCHEMA and
            all(stamp["beforeHashes"][k] == stamp["fullHashes"][k] for k in ("depth","input","candidate")),
            "The pre- and post-filter GPU witnesses must agree within this frame")
    expected = expected_age(row["pose"], row["tick"], row["controls"]["camera"])
    names = [k for k,duration in PASSES if enabled and expected <= duration]
    execution = read(folder/"sample.json")["visualContractReceipt"]["renderExecutionReceipt"]
    passes = [k for feature in execution["features"] for k in feature["graphPassNames"]]
    start = passes.index("DiffuseGITemporalResolve")
    end = passes.index(history_host.PASS)
    require([k for k in passes if k.startswith("IrradianceRecovery")] ==
            [history_host.BEFORE, *names, history_host.PASS] and
            passes[start+1:end] == [history_host.BEFORE, *names] and stamp["enabled"] == enabled and stamp["age"] == expected and
            stamp["applied"] == bool(names) and stamp["historySampled"] == (expected > 1),
            "Incorrect reset, attempted reuse or retirement schedule")
    before, after = planes["input"], planes["output"]
    require(np.array_equal(before[:,:,3], after[:,:,3]) and
            np.array_equal(before[before[:,:,3]<.999], after[before[:,:,3]<.999]), "Coverage or missing irradiance changed")
    delta = np.abs(after[:,:,:3].astype(np.float32) - before[:,:,:3].astype(np.float32))
    require(np.any(delta != 0) == bool(names), "Expected a nonempty, short-lived display change")
    return dict(age=expected, passes=names, history=stamp["historySampled"], changed=int((delta.max(axis=-1)>0).sum()),
                peak=float(delta.max()), mean=float(delta.mean()), hashes=stamp["fullHashes"],
                  before=stamp["beforeHashes"], serial=[stamp["beforeSerial"],stamp["afterSerial"]])


def inspect(root, app, pose, tick, seed, settings):
    row = capture.inspect(root, app, pose, tick, seed, settings, recovery_events=schedule)
    row["recovery"] = check_output(root/row["name"], row, settings["recovery"])
    return row


def run(tag, build, package, suite, enabled, seed):
    require(seed in capture.SEEDS and enabled in (0,1) and suite in SUITES, "Unknown capture controls")
    require(not enabled or suite not in ("settled","warm","heldout"), "Warm references never enable recovery")
    exe, recipe, pins = capture.input_files(build, package, host=history_host, suffix="recovery")
    require(recipe["grid"] and recipe.get("recovery") and history_host.EXE == capture.host.EXE,
            "Need matched native grid and reconstruction programs")
    pins[Path(__file__).resolve()] = digest(Path(__file__))
    plan = capture.Observations(SCHEMA, SUITES[suite], (seed,), inspect, 3, 8, True)
    capture.record(tag, build, package, suite, (exe,recipe,pins), plan, recovery=bool(enabled))


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("tag")
    cli.add_argument("--build", required=True)
    cli.add_argument("--package", required=True)
    cli.add_argument("--suite", required=True, choices=SUITES)
    cli.add_argument("--enabled", required=True, type=int, choices=(0,1))
    cli.add_argument("--seed", required=True, type=int, choices=capture.SEEDS)
    run(**vars(cli.parse_args()))
