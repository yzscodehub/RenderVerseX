"""One composition adapter, plus the camera and scene adapters used for events.

The production Render library owns scene bindings, both pipelines, the graph and
the independent history. No pipeline swaps, shader-table surgery or thread-local
callbacks. A timing build replaces only the measurement adapter.
"""
import argparse
import importlib.util
from pathlib import Path

import events

HERE = Path(__file__).resolve().parent
SPEC = importlib.util.spec_from_file_location("specular_parent",HERE.parent/"Hybrid/host.py")
parent = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(parent)
ROOT, HOME, EXE = parent.ROOT, parent.HOME, parent.EXE
SHARED = ROOT/"Tests/ProbeVisibilityValidation/RoomCamera"
build_host = parent.stage.base.build_host
once = events.once
RENDER = "Source/Runtime/Render"
RUNTIME = ROOT/RENDER/"Private"
COMPOSITION = (RENDER+"/Private/Features/DefaultForwardComposition.cpp",RENDER,"RVX_RenderComposition",
               "?InitializeDefaultFeatures@DefaultRenderComposition@RVX@@")
UNITS = (COMPOSITION,parent.UNITS[-1],*events.UNITS)
RUNTIME_SOURCES = [
    *[RUNTIME/"RayTracing"/(name+suffix) for name in ("CoatFilter","CoatTrace","IncidentTrace") for suffix in (".cpp",".h")],
    *[RUNTIME/"RayTracing"/(name+".h") for name in ("CoatHistory","CoatSettings","IncidentObserver")],
    *[RUNTIME/"Features"/(name+suffix) for name in ("CoatReflections","DefaultRenderComposition","DiffuseGIFeatureAdapter",
        "PostProcessPipelineFeatureAdapter","ReflectionFeatureAdapter") for suffix in (".cpp",".h")],
    RUNTIME/"Features/ReflectionRecording.h", RUNTIME/"Features/IndirectLighting.h",
    RUNTIME/"RayTracing/DiffuseGI.cpp",
    RUNTIME/"RayTracing/IrradianceRecovery.h", RUNTIME/"Features/DiffuseGIHistory.cpp",
    RUNTIME/"Features/DiffuseGIHistory.h", RUNTIME/"Features/DiffuseGIFrameRecorder.cpp",
    RUNTIME/"Pipelines/RayTracingPipelines.cpp", ROOT/RENDER/"Include/Render/Pipelines/RayTracingPipelines.h",
    ROOT/RENDER/"Include/Render/RayTracing/DiffuseGI.h",ROOT/RENDER/"CMakeLists.txt"]
COMMON = [Path(__file__).resolve(),HERE/"Controls.h",HERE/"ExecutionProof.h",SHARED/"build.py",SHARED/"instrument.py",
          Path(parent.__file__),Path(parent.stage.__file__),Path(parent.stage.base.__file__),*RUNTIME_SOURCES]
SOURCES = [*COMMON,*events.SOURCES,HERE/"Capture.h",parent.PROOF/"StageBindings.h",
           ROOT/"Samples/Common/Private/SampleShowcase.cpp",ROOT/"Samples/Common/Include/Samples/SampleShowcase.h"]
SCHEMA = "RVX.Specular.Host.v2"


def composition(text,header,observer):
    anchor = "        dependencies.resourceViewCache, dependencies.submissionTracker);"
    changed = once(text,anchor,anchor+"""
    if (!CoatStudy::Install(m_coat, *GetDiffuseGI(), dependencies.pipelineCache,
                            """+observer+"""))
    {
        Shutdown();
        return false;
    }""")
    return '#include "Controls.h"\n#include "'+header+'"\n'+changed


def transform(path,text):
    if path==ROOT/COMPOSITION[0]:
        return composition(text,"Capture.h","std::make_shared<CoatStudy::Capture>(*dependencies.device)")
    if path==ROOT/events.RUNNER:
        text = parent.transform(path,text)
    return events.transform(path,text)


def main(tag):
    includes={COMPOSITION[0]:[RUNTIME,parent.PROOF],
              events.RUNNER:[ROOT/"Samples/Common/Private"],
              events.SAMPLE:[ROOT/"Samples/RenderVerseSamples"]}
    build_host(tag,base=HOME,image_stem=Path(EXE).stem,schema=SCHEMA,unit_suffix="specular",
               replacements=UNITS,source_transform=transform,include_dir=HERE,source_files=SOURCES,
               extra_includes=includes)


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    main(**vars(parser.parse_args()))
