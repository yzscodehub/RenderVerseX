"""Exercise the Showcase CMake script with an isolated project and real RVXCook."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile


def require(condition, message):
    if not condition:
        raise AssertionError(message)


def snapshot(root):
    """Include empty directories and detect rewrites even with identical content."""
    return {p.relative_to(root): (p.stat().st_mtime_ns,
                                  hashlib.sha256(p.read_bytes()).digest() if p.is_file() else None)
            for p in root.rglob("*")}


def rewrite(path, data):
    old = path.stat()
    path.write_bytes(data)
    os.utime(path, ns=(old.st_atime_ns, old.st_mtime_ns))
    require(path.stat().st_mtime_ns == old.st_mtime_ns, f"mtime changed: {path}")


def exercise(work, script, cook, backend):
    src, build = work / "fixture source", work / "fixture build"
    shaders = src / "Source/Runtime/Render/Shaders"
    shaders.mkdir(parents=True)
    (src / "CMakeLists.txt").write_text(
        "cmake_minimum_required(VERSION 3.25)\nproject(Probe LANGUAGES NONE)\n",
        encoding="utf-8")
    header = shaders / "Color.inc"
    header.write_bytes(b"#define PROBE_GREEN 0.25\n")
    programs = []
    for name, red in (("First", "0.10"), ("Second", "0.20")):
        shader = shaders / f"{name}.hlsl"
        shader.write_text('#include "Color.inc"\n'
                          'float4 PSMain() : SV_Target0 { return float4('
                          + red + ', PROBE_GREEN, 0.0, 1.0); }\n', encoding="utf-8")
        programs.append(dict(asset=shader.name, stage="Pixel", entry="PSMain", backends=[backend]))
    (shaders / "Programs.rvxshadercatalog.json").write_text(json.dumps(
        dict(schema="RVX_SHADER_PROGRAM_CATALOG", version=2, programs=programs)), encoding="utf-8")

    env = dict(os.environ, TEMP=str(work), TMP=str(work), TMPDIR=str(work))

    def cmake(*args, failure=None):
        result = subprocess.run(["cmake", *args], cwd=work, env=env, timeout=120,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                text=True, errors="replace")
        ok = (result.returncode == 0 if failure is None else
              result.returncode != 0 and failure in " ".join(result.stdout.split()))
        require(ok, f"cmake {args} expected {failure or 'success'}, got "
                    f"{result.returncode}\n{result.stdout}")

        return result.stdout

    cmake("-S", src, "-B", build)
    parent = build / "Tests/Fixtures/Gfx25CandidateShaders"
    root = parent / backend
    proof = parent / f"{backend}.sha256"
    stale = "Missing, incomplete or stale shader fixture"

    def invoke(mode, failure=None, target=backend):
        before = snapshot(build)
        log = cmake(f"-DRVX_FIXTURE_MODE={mode}", f"-DRVX_BACKEND={target}",
              f"-DRVX_SOURCE_DIR={src.as_posix()}", f"-DRVX_BUILD_DIR={build.as_posix()}",
              f"-DRVX_COOKER={cook.as_posix()}", "-P", script, failure=failure)
        if mode == "Verify":
            require(snapshot(build) == before, "Verify modified the configured tree")
            if failure is None:
                expected = hashlib.sha256(proof.read_bytes()).hexdigest()
                require(f"RVX_SHADER_FIXTURE_SHA256={expected}" in log, "receipt bytes disagree")

    def publish():
        invoke("Ensure")
        invoke("Verify")
        files = sorted((root / backend).glob("*.rvxshader"))
        require(len(files) == 2 and all(p.stat().st_size for p in files), "expected two shaders")
        require(proof.is_file(), "missing published manifest")
        return {p: hashlib.sha256(p.read_bytes()).digest() for p in files}

    invoke("Verify", stale)
    require(not parent.exists(), "cold Verify created the fixture directory")
    outputs = publish()
    before = snapshot(build)
    invoke("Ensure")
    require(snapshot(build) == before, "hot Ensure rewrote files or created a transaction")

    for path, old, new in ((shaders / "Second.hlsl", b"0.20", b"0.30"),
                           (header, b"0.25", b"0.75")):
        rewrite(path, path.read_bytes().replace(old, new))
        invoke("Verify", stale)
        updated = publish()
        require(updated.keys() == outputs.keys(), "shader identities changed")
        changes = sum(updated[p] != outputs[p] for p in outputs)
        require(changes == (2 if path == header else 1), f"wrong cooked changes for {path}")
        outputs = updated

    # An include outside the declared source tree must not be hidden by
    # the cache. A byte-identical header at a different origin is still external.
    remote = shaders.parent / "outside.inc"
    remote.write_bytes(header.read_bytes())
    first = shaders / "First.hlsl"
    initial = first.read_bytes()
    for directive in (b'#include "../outside.inc"', b'#include"../outside.inc"',
                      b'#include "..\\outside.inc"'):
        rewrite(first, initial.replace(b'#include "Color.inc"', directive))
        invoke("Verify", "outside the shader root")
        invoke("Ensure", "outside the shader root")
    rewrite(first, initial)
    invoke("Verify")
    lock = parent / f"{backend}.lock"
    lock.write_bytes(b"unmanaged")
    invoke("Verify", "Nonempty fixture lock")
    invoke("Ensure", "Nonempty fixture lock")
    require(lock.read_bytes() == b"unmanaged", "lock content destroyed")
    lock.write_bytes(b"")
    invoke("Verify")

    # A failed cook may retain its staging directory. The live pair must not change.
    def live():
        return snapshot(root), proof.read_bytes(), proof.stat().st_mtime_ns

    prior = live()
    second = shaders / "Second.hlsl"
    good = second.read_bytes()
    rewrite(second, b"#error deliberate fixture failure\n" + good)
    invoke("Verify", stale)
    invoke("Ensure", "RVXCook failed")
    require(live() == prior, "failed cook changed the published fixture")
    rewrite(second, good)
    invoke("Verify")

    other = "Vulkan" if backend == "DX12" else "DX12"
    invoke("Verify", stale, other)
    invoke("Ensure", "RVXCook failed", other)  # Catalog deliberately excludes this backend.
    require(not (parent / other).exists() and not (parent / f"{other}.sha256").exists(),
            "wrong backend published an output")
    require(live() == prior, "wrong backend modified the selected fixture")
    invoke("Verify")

    generation = proof.read_bytes()
    artifact = next(iter(outputs))
    artifact.unlink()
    invoke("Verify", stale)
    publish()
    require(generation != proof.read_bytes(), "replacement retained stale generation")
    data = artifact.read_bytes()
    rewrite(artifact, bytes([data[0] ^ 1]) + data[1:])
    invoke("Verify", stale)
    publish()

    for directory, reason in ((root, "Unrecognized fixture entry"),
                              (root / backend, "Unrecognized shader entry")):
        unknown = directory / "legacy.keep"
        unknown.write_bytes(b"unmanaged")
        before = snapshot(build)
        invoke("Verify", reason)
        invoke("Ensure", reason)
        require(snapshot(build) == before, f"modified unmanaged content at {directory}")
        unknown.unlink()
    invoke("Verify")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--script", type=Path, required=True)
    parser.add_argument("--cook", type=Path, required=True)
    parser.add_argument("--backend", choices=("DX12", "Vulkan"), required=True)
    args = parser.parse_args()
    for path in (args.script, args.cook):
        if not path.is_absolute() or not path.is_file():
            parser.error(f"expected an absolute file path: {path}")
    with tempfile.TemporaryDirectory(prefix="rvx-fixture-") as temp:
        exercise(Path(temp).resolve(), args.script, args.cook, args.backend)
    print(f"Showcase shader fixture passed ({args.backend})")
