"""Verify the two measured shader publications surrounding the Cooked raster order revision.

The CMake input digest includes RVXCook.exe. Re-linking it changes the receipt
even when every shader byte is identical. This is an exact, archived transition,
not an allowance for arbitrary receipt or program changes.
"""
import hashlib
import json
from pathlib import Path
import re


ROOT = Path(__file__).resolve().parents[4]
LAB = ROOT / "build/RVXBatch01"
SHADERS = ROOT / "Source/Runtime/Render/Shaders"
TOOLS = ROOT / "build/win_x64_release/Source/Programs/RVXCook/Release"
FIXTURES = "Tests/Fixtures/Gfx25CandidateShaders/"
ARCHIVES = {
    "joint09b": "16f42c41839e78326b0c13f2728d1de0b0cf169a06c3b279d45992f7f3f5c1ed",
    "joint09c": "6747285cb453623f2e56bd609a51f7c38534aede36a904d355aaffadd674a049",
}
COOKERS = {
    "joint09b": "db4873d4538cb68459f80c8fe8cb78f50e5b6c66652c8248e18b6cef4db6a97f",
    "joint09c": "c0075a4cd22bbe56c92de9e6185c4367239eb4ed5008fe230a2ef0e6f763abdb",
}
EXECUTABLE = "Samples/RenderVerseSamples/Release/RenderVerseSamplesCooked.exe"
RECIPE = "e89e2bf4d21ea91bb98740f8ce7629bb3a866bb2597e07d8b22811c6b3630111"


def require(condition, message):
    if not condition:
        raise ValueError(message)


def digest(raw):
    return hashlib.sha256(raw).hexdigest()


def read(path, expected=None):
    require(path.resolve(strict=True) == path and path.is_file(), "Missing or redirected publication input")
    raw = path.read_bytes()
    if expected is not None:
        require(digest(raw) == expected, "Changed publication input " + str(path))
    return raw


def shared_libraries(root):
    """Match the four CMake filename expressions, including versioned shared objects."""
    return sorted({p.name for pattern in ("*.dll", "*.dylib", "*.so", "*.so.*")
                   for p in root.glob(pattern) if p.is_file()})


def inputs():
    # Recompute Tests/CMake/ShowcaseShaderFixture.cmake::input_digest in
    # case-sensitive CMake path order. Artifacts and manifests are separate.
    read(ROOT / "Tests/CMake/ShowcaseShaderFixture.cmake", RECIPE)
    shaders = sorted(p.relative_to(SHADERS).as_posix() for p in SHADERS.rglob("*") if p.is_file())
    libs = shared_libraries(TOOLS)
    require("Programs.rvxshadercatalog.json" in shaders and "dxcompiler.dll" in libs, "Missing source or DXC")
    return ("".join(f"source {digest(read(SHADERS / p))} {p}\n" for p in shaders) +
            "".join(f"library {digest(read(TOOLS / p))} {p}\n" for p in libs))


def verify_text(api, cooker, shared, inventory, receipt):
    # Do not normalize line endings or trust the output set from the receipt.
    root = FIXTURES + api + "/"
    entries = sorted((key[len(root):], value) for key, value in inventory.items() if key.startswith(root))
    marker = f".rvx-gfx25-candidate-{api.lower()}-shaders"
    require(len(entries) == 173 and entries[0] == (marker, digest(b"")), "Wrong publication stamp")
    require(all(re.fullmatch(api+r"/[0-9a-f]{16}\.rvxshader", name) and re.fullmatch(r"[0-9a-f]{64}", h)
                for name, h in entries[1:]), "Wrong backend or shader file")
    first, rest = receipt.split(b"\n", 1)
    require(re.fullmatch(rb"RVX\.ShowcaseShaderFixture\.v2 " + api.encode() + rb" [0-9a-f]{20}", first),
            "Wrong fixture generation")
    token = digest((f"recipe {RECIPE}\nbackend {api}\nRVXCook {cooker}\n" + shared).encode())
    outputs = "".join(f"{pin}  {name}\n" for name, pin in entries).encode()
    require(rest == token.encode() + b"\n" + outputs, "Wrong cooker, dependencies or published shader bytes")
    return dict(cooker=cooker, generation=first.rsplit(b" ", 1)[1].decode(), inputs=token,
                publication=digest(receipt), programList=digest(outputs), programs=172)


def check_files(previous, current, executable):
    require(executable == EXECUTABLE and previous.keys() == current.keys() and len(previous) == 357,
            "Unmatched original and ordered release inventory")
    changed = {name for name in current if previous[name] != current[name]}
    require(changed == {executable, FIXTURES+"DX12.sha256", FIXTURES+"Vulkan.sha256"},
            "Ordered qualification changed a shader, manifest or unregistered file")


def verify(previous, current, executable, *, live=False):
    check_files(previous, current, executable)
    if live:
        read(TOOLS / "RVXCook.exe", COOKERS["joint09c"])
    common = inputs()
    proof = {}
    for label, files in (("joint09b", previous), ("joint09c", current)):
        path = LAB / (label+"-inputs")
        archive = json.loads(read(path / "index.json", ARCHIVES[label]))
        require(archive["prefix"] == label and archive["files"] == files, "Wrong sealed release " + label)
        proof[label] = {}
        for api in ("DX12", "Vulkan"):
            receipt = FIXTURES + api + ".sha256"
            proof[label][api] = verify_text(api, COOKERS[label], common, files, read(path / receipt, files[receipt]))
    for api in ("DX12", "Vulkan"):
        left, right = (proof[p][api] for p in ("joint09b","joint09c"))
        require(left["generation"] != right["generation"] and left["programList"] == right["programList"],
                "Unmatched or reused publication")
    return proof
