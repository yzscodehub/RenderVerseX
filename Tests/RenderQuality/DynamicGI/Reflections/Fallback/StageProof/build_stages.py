"""Build the isolated, copy-only room stage probe from the independent retrace hooks."""
import argparse
import importlib.util
from pathlib import Path
import sys

HERE = Path(__file__).resolve().parent
FALLBACK = HERE.parent
ROOT = FALLBACK.parents[4]
SHARED = ROOT/"Tests/ProbeVisibilityValidation/RoomCamera"
HOME = ROOT/"build/G3"
SCHEMA = "RVX.Room.StageHost.v1"
EXE = "RenderVerseSamplesCooked.exe"
SOURCES = [Path(__file__).resolve(),HERE/"StageBindings.h",FALLBACK/"build_retrace.py",
           FALLBACK/"Retrace.h",FALLBACK/"Retrace.inl",SHARED/"build.py",SHARED/"instrument.py"]


def load(path):
    spec = importlib.util.spec_from_file_location(path.stem,path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


# RoomCamera imports generic names. Bind the exact files without leaking
# those names into other callers that replay the transform for auditing.
previous = sys.path.copy()
original = {name:sys.modules.get(name) for name in ("instrument","build")}
try:
    sys.modules["instrument"] = load(SHARED/"instrument.py")
    sys.modules["build"] = load(SHARED/"build.py")
    base = load(FALLBACK/"build_retrace.py")
finally:
    sys.path[:] = previous
    for name,module in original.items():
        if module is None:
            sys.modules.pop(name,None)
        else:
            sys.modules[name] = module

once = base.once
UNITS = (*base.UNITS,base.PIPELINES)


def header():
    text = (FALLBACK/"Retrace.h").read_text(encoding="utf-8-sig")
    text = once(text,"#pragma once",'#include "StageBindings.h"')
    text = once(text,"2560ull * 1440ull / 2","640ull * 360ull * 64ull")
    text = once(text,"if (!length) return 0;","if (!length) return -1;")
    text = once(text,'            if (std::strcmp(text,"trace") == 0) return 3;\n',"")
    text = once(text,"        Schedule schedule;","        StageInputs stages;\n        Schedule schedule;")
    return once(text,"if (!installed || !request || current != this",
                "if (!installed || !request || stages.recordedFrame != sequence || current != this")


def dispatch():
    text = (FALLBACK/"Retrace.inl").read_text(encoding="utf-8-sig")
    text = once(text,"// Reuse source handles and immutable inputs, never the GI output, counters,",
                "// Read the primary output via a separate SRV. Do not share writable counters,")
    for anchor in ("f.textures.size() > 254","frame->textures.size() > 254","i<254"):
        text = once(text,anchor,anchor.replace("254","250"))
    anchor = "        std::shared_ptr<RoomRetrace::Evidence> evidence;"
    text = once(text,anchor,"        std::array<RGTextureViewHandle,4> stages{};\n"+anchor)
    anchor = "        desc.BindTexture(10,scene,254).BindTexture(10,baseline,255);"
    text = once(text,anchor,"""        for (uint32 i=0; i<4; ++i)
        {
            auto* stage = c.GetTextureView(r.stages[i]);
            if (!stage)
            {
                c.MarkExecutionFailed("Missing room stage SRV");
                return;
            }
            desc.BindTexture(10,stage,250u+i);
        }
"""+anchor)
    anchor = "        auto r = MakeRef<RetraceResources>();"
    text = once(text,anchor,"""        const auto stages = owner->stages.Textures();
        if (owner->stages.recordedFrame != frame->sequence ||
            !RoomRetrace::StageInputs::Same(stages[0],frame->output))
            return false;
        for (const auto& h : stages)
            if (!valid(h,RHIFormat::RGBA16_FLOAT))
                return false;
"""+anchor)
    text = once(text,"[r,scene,mask,baseline,target]","[r,scene,mask,baseline,target,stages]")
    anchor = "                r->baseline = ReadTexture(b,baseline);"
    return once(text,anchor,anchor+"""
                for (uint32 i=0; i<4; ++i)
                    r->stages[i] = ReadTexture(b,stages[i]);""")


def transport(text):
    text = once(text,"frame->textures.size() > 254","frame->textures.size() > 250")
    text = once(text,"two free texture slots","six free texture slots")
    anchor = "            owner->schedule = [frame,identity=context.identity,constants,baseline=lighting.baseIndirectSpecular,"
    text = once(text,anchor,"""            static_assert(sizeof(context.view.jitteredViewProjectionMatrix) == 64);
            static_assert(offsetof(GIConstants,inverseViewProjection) == 0 &&
                          offsetof(GIConstants,cameraAndDistance) == 64 &&
                          offsetof(GIConstants,extentSamplesSeed) == 80 &&
                          offsetof(GIConstants,environmentAndBias) == 96);
            static RoomRetrace::CameraJournal journal;
            if (!journal.Append(frame->sequence,context.effectTime.simulationTick,
                                &context.view.jitteredViewProjectionMatrix,constantsBytes.data()))
                return fail("Could not record the primary GI camera");
            owner->stages.raw = frame->output;
            owner->stages.deferred = lighting.hdrSceneColor;
            owner->stages.recordedFrame = frame->sequence;
"""+anchor)
    anchor = '        if(!composed) {error="GI replacement could not be registered";return false;}'
    text = once(text,anchor,anchor+"""
        auto* stageOwner = RoomRetrace::current;
        if (!stageOwner || split || !stageOwner->schedule ||
            stageOwner->stages.recordedFrame != resources.frame->sequence ||
            stageOwner->stages.composite.IsValid() ||
            !RoomRetrace::StageInputs::Same(stageOwner->stages.raw,resources.frame->output) ||
            !RoomRetrace::StageInputs::Same(stageOwner->stages.deferred,lighting.hdrSceneColor))
        {
            error = "Foreign or missing primary GI stage";
            return false;
        }
        stageOwner->stages.filtered = filteredIrradiance;
        stageOwner->stages.composite = output;""")
    return once(text,'#include "Retrace.inl"',dispatch())


def transform(path,text):
    text = base.independent_transform(path,text)
    if path == ROOT/base.PIPELINES[0]:
        return text
    text = once(text,'#include "Retrace.h"',header())
    if path == ROOT/base.UNITS[0][0]:
        return transport(text)
    if path == ROOT/base.UNITS[1][0]:
        anchor = "                    !owner->schedule(builder,ssrOutput.resolvedSceneColor,ssrOutput.routeMask,corrected) ||"
        text = once(text,anchor,"""                    !RoomRetrace::StageInputs::Same(owner->stages.composite,inputs.sceneColor) ||
"""+anchor)
    return text


def main(tag):
    base.build_host(tag,base=HOME,image_stem=Path(EXE).stem,schema=SCHEMA,unit_suffix="stages",
                    replacements=UNITS,source_transform=transform,include_dir=HERE,source_files=SOURCES,
                    extra_includes={u[0]:[ROOT/base.RENDER/"Private"] for u in UNITS})


if __name__=="__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    main(**vars(parser.parse_args()))
