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
    experiment = parser.add_mutually_exclusive_group()
    experiment.add_argument("--coverage", action="store_true", help="Build the three-panel host under build/G291")
    experiment.add_argument("--motion", action="store_true", help="Build the moving-cart host under build/G292")
    experiment.add_argument("--layers", action="store_true", help="Build the layer-transport host under build/G293")
    parser.add_argument("--parked", action="store_true", help="Keep the cart at B for the final 120-tick image")
    args = parser.parse_args()
    if args.parked and not args.motion:
        parser.error("--parked requires --motion")
    base = ROOT / "build" / (
        "G293" if args.layers else "G292" if args.motion else "G291" if args.coverage else "G28"
    )
    source_transform = transform
    schema = "RVX.BayCamera.Host.v1"
    if args.coverage or args.motion or args.layers:
        if os.name != "nt" or Path.cwd().resolve() != ROOT or base.resolve() != base:
            raise ValueError(f"Expected a local build/{base.name} directory in the Windows repository")
        base.mkdir(exist_ok=True)
        source_transform = partial(transform, coverage=True)
        schema = "RVX.BayCoverage.Host.v1"
    if args.motion:
        source_transform = partial(transform, coverage=True, motion=True, parked=args.parked)
        schema = "RVX.BayMotion.ParkedHost.v1" if args.parked else "RVX.BayMotion.Host.v1"
    if args.layers:
        source_transform = partial(transform, coverage=True, layers=True)
        schema = "RVX.BayLayer.Host.v1"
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
