"""Build the isolated Northline Bay DX12 qualification host."""

import argparse
from functools import partial
import os
from pathlib import Path
import sys

from bay_instrument import transform


HERE = Path(__file__).resolve().parent
ROOM_CAMERA = HERE.parent / "RoomCamera"
sys.path.insert(0, str(ROOM_CAMERA))
from build import ROOT, build_host


STATION_SOURCE = "Samples/RenderVerseSamples/Scenes/RoadsideStationSample.cpp"
REPLACEMENTS = (
    (STATION_SOURCE, "Samples/RenderVerseSamples", "RVX_Gfx25SampleScenarios",
     "?Setup@RoadsideStationSample@"),
    ("Samples/Common/Private/SampleRunner.cpp", "Samples/Common", "RVX_SampleCommon",
     "?Run@SampleRunner@"),
    ("Source/Runtime/Render/Private/RayTracing/DiffuseGI.cpp", "Source/Runtime/Render",
     "RVX_RenderRayTracing", "?Record@DiffuseGI@RVX@@"),
    ("Source/Runtime/Render/Private/Pipelines/RayTracingPipelines.cpp", "Source/Runtime/Render",
     "RVX_RenderRayTracing", "?CreateRayTracingPipelines@RVX@@"),
)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag", help="New output directory tag")
    parser.add_argument("--coverage", action="store_true", help="Build the three-panel host under build/G291")
    args = parser.parse_args()
    base = ROOT / "build" / ("G291" if args.coverage else "G28")
    source_transform = transform
    schema = "RVX.BayCamera.Host.v1"
    if args.coverage:
        if os.name != "nt" or Path.cwd().resolve() != ROOT or base.resolve() != base:
            raise ValueError("Expected a local build/G291 directory in the Windows repository")
        base.mkdir(exist_ok=True)
        source_transform = partial(transform, coverage=True)
        schema = "RVX.BayCoverage.Host.v1"
    sources = [
        Path(__file__).resolve(), HERE / "bay_instrument.py", HERE / "lamp.py",
        HERE / "descriptors.py", ROOM_CAMERA / "build.py",
        *(path for path in HERE.iterdir() if path.is_file() and path.suffix in {".h", ".hpp"}),
    ]
    build_host(
        args.tag, base=base, image_stem="BayCamera",
        schema=schema, unit_suffix="bay", replacements=REPLACEMENTS,
        source_transform=source_transform, include_dir=HERE, source_files=sources,
        extra_includes={STATION_SOURCE: (ROOT / "Source/Runtime/RenderExtraction/Include",)},
    )


if __name__ == "__main__":
    main()
