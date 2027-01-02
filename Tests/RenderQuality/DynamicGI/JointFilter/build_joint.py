"""Build a private Release executable with only the fused filter translation units."""
import argparse
from pathlib import Path
import sys

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[3]
SHARED = ROOT/"Tests/ProbeVisibilityValidation/RoomCamera"
sys.path.insert(0, str(SHARED))
from build import build_host, require

HOME = ROOT/"build/G3"
SCHEMA = "RVX.G3.JointFilterHost.v1"
RENDER = "Source/Runtime/Render"
UNITS = (
    (RENDER+"/Private/RayTracing/DiffuseGI.cpp", RENDER, "RVX_RenderRayTracing", "?Record@DiffuseGI@RVX@@"),
    (RENDER+"/Private/Pipelines/RayTracingPipelines.cpp", RENDER,
     "RVX_RenderRayTracing", "?CreateRayTracingPipelines@RVX@@"),
)
BODY = HERE/"Filter.cpp.in"


def replace_once(source, anchor, replacement):
    require(source.count(anchor) == 1, ("Joint GI source changed at", anchor))
    return source.replace(anchor, replacement)


def region(source, start, end):
    require(source.count(start) == 1, ("Joint GI start anchor changed", start))
    first = source.index(start)
    last = source.find(end, first+len(start))
    require(last > first, ("Joint GI end anchor changed", end))
    return first, last


def transform(path, text):
    text = '#include "JointMode.h"\n' + text
    if path.name == "DiffuseGI.cpp":
        anchor = "        RGTextureHandle pointOutput{};\n"
        text = replace_once(text, anchor, anchor + "        RGTextureHandle pointFiltered{};\n"
                            "        bool pointFilterReturned = false;\n")
        first, last = region(text, "    bool DiffuseGI::Filter(", "    bool DiffuseGI::Composite(")
        reference = text[first:last].strip()
        fused = BODY.read_text(encoding="utf-8").strip()
        start = reference.index("{")
        require(reference[:start] == fused[:fused.index("{")], "Mismatched filter parameter contract")
        function = "\n    " + fused[:start+1] + "\n        if (!JointFilter::Enabled())\n        " + \
                   reference[start:] + "\n" + fused[start+1:]
        return text[:first] + function + "\n\n" + text[last:]

    require(path.name == "RayTracingPipelines.cpp", ("Unexpected joint GI source", path))
    first, last = region(text, "RHIPipeline* RayTracingPipelines::GetDiffuseGISpatialPipeline()",
                         "RHIPipeline* RayTracingPipelines::GetRayTracedReflectionCompositePipeline(")
    anchor = "    bindings.AddBinding(5,RHIBindingType::SampledTexture,RHIShaderStage::Compute);\n"
    function = replace_once(text[first:last], anchor,
                            anchor + "    if (JointFilter::Enabled()) {\n"
                            "        bindings.AddBinding(6, RHIBindingType::SampledTexture, RHIShaderStage::Compute);\n"
                            "        bindings.AddBinding(7, RHIBindingType::StorageTexture, RHIShaderStage::Compute);\n    }\n")
    return text[:first] + function + text[last:]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    args = parser.parse_args()
    require(HOME.is_dir() and HOME.resolve() == HOME, "Expected the established build/G3 directory")
    build_host(args.tag, base=HOME, image_stem="RenderVerseSamplesCooked", schema=SCHEMA,
               unit_suffix="joint", replacements=UNITS, source_transform=transform,
               include_dir=HERE, source_files=[Path(__file__).resolve(), BODY, HERE/"JointMode.h", SHARED/"build.py"],
               extra_includes={spec[0]: [ROOT/RENDER/"Private"] for spec in UNITS})


if __name__ == "__main__":
    main()
