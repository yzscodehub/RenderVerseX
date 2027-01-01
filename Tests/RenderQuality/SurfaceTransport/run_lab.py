"""Run a single pre-staged material control, protecting existing reports."""
import argparse
from datetime import datetime, timezone
import os
from pathlib import Path
import subprocess

from stage_lab import ROOT, TREE, EXE, SHADERS, inventory, launch, read, require, save, sha


def run(stage: Path, expected: str, api: str) -> int:
    stage = stage.resolve(strict=True)
    root = stage.parent
    require(stage.name == "stage.json" and root.is_relative_to(ROOT / "build"), "Invalid staging directory")
    require(sha(stage) == expected, "Unrecognized stage identity")
    doc = read(stage)
    commit = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=ROOT, text=True).strip()
    require(doc["passed"] is True and doc["commit"] == commit, "Changed source identity")
    plan = launch(root, api, commit)
    require(doc["runs"][api] == plan, "Run plan does not match the staged material control")
    app = root / "app"
    shaders = TREE / "Tests/Fixtures/Gfx25CandidateShaders" / SHADERS[api]

    def check():
        require(inventory(app) == doc["files"] and sha(app / EXE) == doc["executableSha256"],
                "Private application files changed")
        require(inventory(shaders) == doc["shaders"][api]["files"], "Shader package changed")

    check()
    work = root / api
    require(work.is_dir() and not any(work.iterdir()), "Refusing to reuse a result directory")
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith("RVX_")}
    env.update(plan["environment"])
    start = datetime.now(timezone.utc).isoformat()
    with Path(plan["log"]).open("xb") as log:
        result = subprocess.run([plan["executable"], *plan["arguments"]], cwd=plan["cwd"],
                                stdout=log, stderr=subprocess.STDOUT, env=env,
                                creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    outputs = ("frame.ppm", "host.log", "sample.json", "native.json")
    evidence = {name: sha(work / name) for name in outputs if (work / name).is_file()}
    code = result.returncode
    save(work / "receipt.json", dict(schema="RVX.SurfaceTransport.Run.v1", stageSha256=expected, backend=api,
                                     start=start, end=datetime.now(timezone.utc).isoformat(),
                                     exitCode=code, artifacts=evidence))
    check()
    print(root.name, api, code, evidence)
    require(code == 0 and len(evidence) == len(outputs), "Incomplete material control, see host.log")
    return code


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--stage", required=True, type=Path)
    parser.add_argument("--sha256", required=True)
    parser.add_argument("--backend", required=True, choices=("dx12", "vulkan"))
    args = parser.parse_args()
    raise SystemExit(run(args.stage, args.sha256, args.backend))
