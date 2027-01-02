"""Link an isolated production GI demand host using saved Release build commands."""
import argparse
from hashlib import sha256
from pathlib import Path
import sys

from overlay import HERE, HOST_SOURCE, ROOT, host_transform, shader_transform, SHADER_SOURCE

SHARED = ROOT / "Tests/ProbeVisibilityValidation/RoomCamera"
sys.path.insert(0, str(SHARED))
from build import build_host, require

HOME = ROOT / "build/G4"
RUNNER = "Samples/Common/Private/SampleRunner.cpp"


def fixed_epoch(path, source):
    if path == ROOT / HOST_SOURCE:
        return host_transform(path, source)
    require(path == ROOT / RUNNER, "Unexpected G4 startup substitution")
    anchor = """                    if (options.deterministicContractActive && sampleReady &&
                        !deterministicEpochActive)"""
    require(source.count(anchor) == 1, "Sample epoch entry changed")
    # Preserve the normal readiness and history reset contract. Give the
    # resource pre-roll a fixed duration, never start before actual Ready.
    return source.replace(anchor, anchor[:-1] + " && executedFrames >= 64u)")


def preflight():
    host = ROOT / HOST_SOURCE
    shader = ROOT / "Source/Runtime/Render/Shaders" / SHADER_SOURCE
    host_source = host.read_text(encoding="utf-8-sig")
    shader_source = shader.read_text(encoding="utf-8-sig")
    return {key: sha256(content.encode()).hexdigest() for key, content in (
        ("host", host_transform(host, host_source)), ("shader", shader_transform(shader_source)))}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--preflight-only", action="store_true")
    parser.add_argument("--fixed-preroll", action="store_true")
    options = parser.parse_args()
    print("Checked G4 overlay transforms", preflight(), flush=True)
    if options.preflight_only:
        return
    require(Path.cwd().resolve() == ROOT and HOME.resolve() == HOME, "Expected checkout-local G4 run")
    HOME.mkdir(exist_ok=True)
    module = "Source/Runtime/Render"
    units = [(HOST_SOURCE, module, "RVX_RenderRayTracing", "?Record@DiffuseGI@RVX@@")]
    if options.fixed_preroll:
        units.append((RUNNER, "Samples/Common", "RVX_SampleCommon", "?Run@SampleRunner@"))
    build_host(
        options.tag, base=HOME, image_stem="RenderVerseSamplesCooked",
        schema="RVX.G4.DemandHost.v1", unit_suffix="demand",
        replacements=units, source_transform=fixed_epoch if options.fixed_preroll else host_transform, include_dir=HERE,
        source_files=[Path(__file__).resolve(), HERE/"overlay.py", HERE/"SurfaceDemandReadback.h",
                      HERE/"SurfaceDemand.hlsl", SHARED/"build.py"],
        extra_includes={HOST_SOURCE: [ROOT/module/"Private"]},
    )


if __name__ == "__main__":
    main()
