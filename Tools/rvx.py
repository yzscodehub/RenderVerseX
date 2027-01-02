#!/usr/bin/env python3
"""Single entry point for building, testing and comparing RenderVerseX.

    python Tools/rvx.py build               build the Release validation targets
    python Tools/rvx.py test                run the four CTest lanes
    python Tools/rvx.py capture             render every fixed frame in captures.json
    python Tools/rvx.py lint                check format, size and commit subjects of changed code
    python Tools/rvx.py check               all of the above, compared with the baseline
    python Tools/rvx.py baseline            accept the latest results as the baseline

Results go to build/rvx. They record the commit, configuration and outcome.
"""
from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import time
import xml.etree.ElementTree as ET
from concurrent.futures import ThreadPoolExecutor

import lint

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "build/rvx"
LATEST = OUT / "latest"
BASELINE = OUT / "baseline"
# Lanes in the first group need no GPU and run side by side. Native tests compile shaders on all
# cores, so they get the machine for themselves. Those that open a window take turns on a CTest lock.
LANE_GROUPS = ((("unit", 8), ("integration", 6), ("architecture", 3)), (("native", 4),))
# Compilers that run at once over all projects. Most projects are tests with a single file.
COMPILERS = max(2, (os.cpu_count() or 4) - 2)
FIXED_DELTA = "0.0166666666666667"


def preset(config: str) -> str:
    return f"win_x64_{config}"


def git(*arguments: str) -> str:
    return subprocess.run(["git", *arguments], cwd=ROOT, capture_output=True, text=True,
                          check=True).stdout.strip()


def build(config: str, targets: list[str]) -> bool:
    if not os.environ.get("VCPKG_ROOT"):
        sys.exit("Set VCPKG_ROOT to the vcpkg folder first.")
    LATEST.mkdir(parents=True, exist_ok=True)
    tree = ROOT / "build" / preset(config)
    if not (tree / "CMakeCache.txt").is_file():
        subprocess.run(["cmake", "--preset", preset(config)], cwd=ROOT, check=True)
    log = LATEST / "build.log"
    start = time.monotonic()
    with log.open("wb") as stream:
        code = subprocess.run(
            ["cmake", "--build", "--preset", preset(config), "--target", *targets, "--",
             "-m:12", "-p:UseMultiToolTask=true", "-p:EnforceProcessCountAcrossBuilds=true",
             f"-p:CL_MPCount={COMPILERS}", "-nologo", "-v:m"],
            cwd=ROOT, stdout=stream, stderr=subprocess.STDOUT).returncode
    print(f"build: {'ok' if code == 0 else 'FAILED'} in {time.monotonic() - start:.0f} s")
    if code:
        errors = [line for line in log.read_text(errors="replace").splitlines()
                  if "error " in line or "error:" in line]
        print("\n".join(f"  {line.strip()[:240]}" for line in dict.fromkeys(errors[:20])))
    return code == 0


def read_junit(path: Path) -> dict[str, list[str] | int]:
    failed, not_run, total = [], [], 0
    for case in ET.parse(path).getroot().iter("testcase"):
        total += 1
        if case.get("status") == "fail" or case.find("failure") is not None:
            failed.append(case.get("name", ""))
        elif case.get("status") in ("notrun", "disabled") or case.find("skipped") is not None:
            not_run.append(case.get("name", ""))
    return {"total": total, "failed": sorted(failed), "notRun": sorted(not_run)}


def run_lane(config: str, lane: str, jobs: int) -> dict:
    report = LATEST / f"{lane}.xml"
    report.unlink(missing_ok=True)
    with (LATEST / f"{lane}.log").open("wb") as stream:
        subprocess.run(["ctest", "--preset", f"{preset(config)}_{lane}", "-j", str(jobs),
                        "--timeout", "120", "--output-junit", str(report)],
                       cwd=ROOT, stdout=stream, stderr=subprocess.STDOUT)
    if not report.is_file():
        return {"total": 0, "failed": [f"{lane} did not produce a report"], "notRun": []}
    return read_junit(report)


def discover(config: str) -> None:
    """Let one CTest process write the test lists. Parallel lanes would write them at once."""
    listing = subprocess.run(["ctest", "--preset", f"{preset(config)}_unit", "-N"],
                             cwd=ROOT, capture_output=True, text=True, errors="replace")
    if listing.returncode:
        sys.exit(f"test discovery failed:\n{(listing.stderr or listing.stdout).strip()[:1000]}")


def test(config: str) -> dict:
    LATEST.mkdir(parents=True, exist_ok=True)
    discover(config)
    results = {}
    for group in LANE_GROUPS:
        start = time.monotonic()
        with ThreadPoolExecutor(len(group)) as pool:
            runs = {lane: pool.submit(run_lane, config, lane, jobs) for lane, jobs in group}
            results.update({lane: run.result() for lane, run in runs.items()})
        for lane, _ in group:
            result = results[lane]
            print(f"test {lane}: {result['total']} total, {len(result['failed'])} failed, "
                  f"{len(result['notRun'])} not run")
        print(f"  {time.monotonic() - start:.0f} s")
    return results


def capture_one(config: str, item: dict, folder: Path) -> str:
    """Render one fixed frame. Returns an empty string, or the reason it failed."""
    tree = ROOT / "build" / preset(config)
    image = folder / f"{item['id']}.ppm"
    image.unlink(missing_ok=True)
    log = folder / f"{item['id']}.log"
    if "scene" in item:
        missing = [path for path in item.get("needs", []) if not (ROOT / path).is_file()]
        if missing:
            return f"skipped: {missing[0]} is not on this machine"
        host = tree / "Samples/Viewer" / config.capitalize()
        command = [str(host / "RenderVerseViewer.exe"), str(ROOT / "Samples/Scenes" / f"{item['scene']}.json"),
                   "--capture", str(image), "--pipeline", item.get("pipeline", "deferred"),
                   "--backend", item.get("backend", "dx12"), "--render-path", item.get("renderPath", "direct")]
        return run_capture(command, host, image, log)
    host = tree / "Samples/RenderVerseSamples" / config.capitalize()
    cooked = item.get("cooked")
    if cooked and not (host / "Assets" / cooked).is_dir():
        return f"skipped: package {cooked} is not staged"
    tick = item.get("tick", 120)
    command = [str(host / ("RenderVerseSamplesCooked.exe" if cooked else "RenderVerseSamples.exe")),
               "--sample", item["sample"], "--backend", item.get("backend", "dx12"),
               "--pipeline", item["pipeline"], "--width", str(item.get("width", 1280)),
               "--height", str(item.get("height", 720)), "--frames", str(tick + 1),
               "--fixed-delta", FIXED_DELTA, "--capture-tick", str(tick), "--wait-ready",
               "--ready-timeout-ms", "45000", "--ready-max-frames", "10000", "--no-validation", "--screenshot", str(image),
               "--report", str(folder / f"{item['id']}.json"), *item.get("args", [])]
    if "renderPath" in item:
        command += ["--render-path", item["renderPath"]]
    if cooked:
        command += ["--cooked-shader-root", str(tree / "Tests/Fixtures/Gfx25CandidateShaders/DX12")]
    return run_capture(command, host, image, log)


def run_capture(command: list[str], host: Path, image: Path, log: Path) -> str:
    with log.open("wb") as stream:
        try:
            # The shader cache lives in the working directory. Sample tests run here too.
            code = subprocess.run(command, cwd=host, stdout=stream, stderr=subprocess.STDOUT,
                                  timeout=90).returncode
        except subprocess.TimeoutExpired:
            return "timed out after 90 s"
    if code == 0 and image.is_file():
        return ""
    lines = log.read_text(encoding="utf-8", errors="replace").splitlines()
    notable = [line for line in lines if line.strip() and "[info]" not in line and "[debug]" not in line]
    reason = next((line for line in notable if "[error]" in line),
                  notable[0] if notable else "no error message")
    return reason.strip()[:300]


def load_captures() -> list[dict]:
    return json.loads((ROOT / "Tools/captures.json").read_text(encoding="utf-8"))["captures"]


def refresh_sample_lists(config: str, packages: set[str]) -> None:
    """A package is staged by hand once and keeps the list of samples of that day."""
    assets = ROOT / "build" / preset(config) / "Samples/RenderVerseSamples" / config.capitalize() / "Assets"
    for package in packages:
        if (assets / package).is_dir():
            shutil.copyfile(ROOT / "Samples/RenderVerseSamples/Manifests/renderverse-samples.json",
                            assets / package / "renderverse-samples.json")


def capture(config: str, only: list[str]) -> dict:
    folder = LATEST / "images"
    folder.mkdir(parents=True, exist_ok=True)
    items = [item for item in load_captures() if not only or item["id"] in only]
    refresh_sample_lists(config, {item["cooked"] for item in items if "cooked" in item})
    start = time.monotonic()
    with ThreadPoolExecutor(3) as pool:
        reasons = list(pool.map(lambda item: capture_one(config, item, folder), items))
    results = {item["id"]: reason or "ok" for item, reason in zip(items, reasons)}
    good = sum(reason == "ok" for reason in results.values())
    print(f"capture: {good} of {len(items)} rendered in {time.monotonic() - start:.0f} s")
    for name, reason in results.items():
        if reason != "ok":
            print(f"  {name}: {reason}")
    return results


def read_ppm(path: Path) -> tuple[int, int, bytes]:
    data = path.read_bytes()
    fields, offset = [], 0
    while len(fields) < 4:
        while data[offset:offset + 1].isspace():
            offset += 1
        if data[offset:offset + 1] == b"#":
            offset = data.index(b"\n", offset)
            continue
        end = offset
        while not data[end:end + 1].isspace():
            end += 1
        fields.append(data[offset:end])
        offset = end
    if fields[0] != b"P6" or fields[3] != b"255":
        raise ValueError(f"{path} is not an 8-bit binary PPM")
    return int(fields[1]), int(fields[2]), data[offset + 1:]


def compare_images(expected: Path, actual: Path, tolerance: dict | None) -> str:
    """Return an empty string when the images match within tolerance."""
    width, height, left = read_ppm(expected)
    other_width, other_height, right = read_ppm(actual)
    if (width, height) != (other_width, other_height) or len(left) != len(right):
        return f"size changed from {width}x{height} to {other_width}x{other_height}"
    if left == right:
        return ""
    differences = [abs(a - b) for a, b in zip(left, right) if a != b]
    largest, mean = max(differences), sum(differences) / len(left)
    if tolerance and largest <= tolerance["max"] and mean <= tolerance["mean"]:
        return ""
    return f"{len(differences)} channels differ, largest {largest}, mean {mean:.5f}"


def compare(results: dict) -> list[str]:
    """List regressions against the baseline. Known failures are not regressions."""
    path = BASELINE / "result.json"
    if not path.is_file():
        failures = [f"test fails: {name}" for result in results.get("tests", {}).values()
                    for name in result["failed"]]
        failures += [f"capture {name}: {state}" for name, state in results.get("captures", {}).items()
                     if state != "ok"]
        print("compare: no baseline yet, run 'rvx.py baseline' to accept these results")
        print("".join(f"  {failure}\n" for failure in failures), end="")
        return failures
    known = json.loads(path.read_text(encoding="utf-8"))
    problems = []
    for lane, result in results.get("tests", {}).items():
        before = known.get("tests", {}).get(lane, {"failed": [], "notRun": [], "total": 0})
        problems += [f"test now fails: {name}"
                     for name in result["failed"] if name not in before["failed"]]
        problems += [f"test no longer runs: {name}" for name in result["notRun"]
                     if name not in before["notRun"]]
    tolerances = {item["id"]: item.get("tolerance") for item in load_captures()}
    for name, state in results.get("captures", {}).items():
        reference = BASELINE / "images" / f"{name}.ppm"
        if known.get("captures", {}).get(name) != "ok" or not reference.is_file():
            continue
        if state != "ok":
            problems.append(f"capture {name} no longer renders: {state}")
            continue
        difference = compare_images(reference, LATEST / "images" / f"{name}.ppm", tolerances.get(name))
        if difference:
            problems.append(f"capture {name} changed: {difference}")
    print(f"compare with {known['commit'][:8]}: "
          + ("no regressions" if not problems else f"{len(problems)} regressions"))
    print("".join(f"  {problem}\n" for problem in problems), end="")
    return problems


def save(config: str, **parts: dict) -> dict:
    LATEST.mkdir(parents=True, exist_ok=True)
    path = LATEST / "result.json"
    result = {"commit": git("rev-parse", "HEAD"), "modified": bool(git("status", "--porcelain")),
              "configuration": preset(config), **parts}
    path.write_text(json.dumps(result, indent=1), encoding="utf-8", newline="\n")
    return result


def accept_baseline(allow_failures: bool) -> int:
    path = LATEST / "result.json"
    if not path.is_file():
        sys.exit("Run 'rvx.py check' first.")
    result = json.loads(path.read_text(encoding="utf-8"))
    if result["modified"]:
        sys.exit("The latest results come from uncommitted changes. Commit and run the check again.")
    failed = [name for lane in result.get("tests", {}).values() for name in lane["failed"]]
    # Large models are not on every machine. Leaving them out is not a failure.
    failed += [name for name, state in result.get("captures", {}).items()
               if state != "ok" and not state.startswith("skipped")]
    if failed and not allow_failures:
        sys.exit("Not accepted, these failed:\n  " + "\n  ".join(failed)
                 + "\nFix them, or pass --known-failures to record them.")
    if BASELINE.exists():
        shutil.rmtree(BASELINE)
    BASELINE.mkdir(parents=True)
    shutil.copy2(path, BASELINE / "result.json")
    if (LATEST / "images").is_dir():
        shutil.copytree(LATEST / "images", BASELINE / "images")
    print(f"baseline: accepted {result['commit'][:8]}")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("command", choices=("build", "test", "capture", "lint", "check", "baseline"))
    parser.add_argument("names", nargs="*", help="build targets or capture ids")
    parser.add_argument("--config", choices=("release", "debug"), default="release")
    parser.add_argument("--known-failures", action="store_true",
                        help="let 'baseline' accept results that contain failures")
    parser.add_argument("--fix", action="store_true", help="let 'lint' format the changed lines")
    parser.add_argument("--tidy", action="store_true", help="let 'lint' also run clang-tidy, takes a minute or two")
    options = parser.parse_args()
    targets = ["RVXValidationAll", "RenderVerseViewer", "RenderVerseSamplesCooked", "RVXCook"]
    if options.command == "baseline":
        return accept_baseline(options.known_failures)
    if options.command == "lint":
        return lint.run(fix=options.fix, tidy=options.tidy)
    if options.command == "build":
        return 0 if build(options.config, options.names or targets) else 1
    if options.command == "test":
        results = save(options.config, tests=test(options.config))
    elif options.command == "capture":
        results = save(options.config, captures=capture(options.config, options.names))
    else:
        if lint.run() or not build(options.config, targets):
            return 1
        # Captures come first: they fill the shader cache, and some tests time out without it.
        captures = capture(options.config, [])
        results = save(options.config, tests=test(options.config), captures=captures)
    return 1 if compare(results) else 0


if __name__ == "__main__":
    sys.exit(main())
