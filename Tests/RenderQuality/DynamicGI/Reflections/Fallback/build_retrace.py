"""Link three private overrides for a same-frame incident-lit SSR fallback."""
import argparse
from pathlib import Path
import sys

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[4]
HOME = ROOT/"build/G3"
SHARED = ROOT/"Tests/ProbeVisibilityValidation/RoomCamera"
sys.path.insert(0,str(SHARED))
from build import build_host

SCHEMA = "RVX.Room.RetraceHost.v1"
ISOLATED = "RVX.Room.IndependentRetrace.v1"
SWITCH = "RVX_ROOM_RETRACE"
RENDER = "Source/Runtime/Render"
UNITS = (
    (RENDER+"/Private/RayTracing/DiffuseGI.cpp",RENDER,"RVX_RenderRayTracing","?Record@DiffuseGI@RVX@@"),
    (RENDER+"/Private/Features/ReflectionFeatureAdapter.cpp",RENDER,"RVX_RenderComposition",
     "?AddPasses@ReflectionFeatureAdapter@RVX@@"),
    (RENDER+"/Private/RenderSubsystem.cpp",RENDER,"RVX_Render","?Initialize@RenderSubsystem@RVX@@"),
)
PIPELINES = (RENDER+"/Private/Pipelines/RayTracingPipelines.cpp",RENDER,"RVX_RenderRayTracing",
             "?GetOrCreateDiffuseGIPipeline@RayTracingPipelines@")


def once(text,anchor,replacement):
    if text.count(anchor)!=1:
        raise ValueError("Changed or ambiguous retrace hook: "+anchor)
    return text.replace(anchor,replacement)


def transport(text):
    anchor = "    DiffuseGI::DiffuseGI() = default;"
    text = once(text,anchor,'#include "Retrace.inl"\n\n'+anchor)
    anchor = "        irradiance=frame->output; m_pending.push_back(frame); error.clear(); return true;"
    return once(text,anchor,"""        if (RoomRetrace::Mode() != 0)
        {
            auto* owner = RoomRetrace::current;
            if (!owner || owner->schedule || owner->evidence ||
                owner->sequence != frame->sequence || owner->surface != lighting.frameIdentity.surfaceGeneration ||
                lighting.viewIdentity.role != ViewRole::Main || lighting.viewIdentity.subViewIndex != 0 ||
                !lighting.viewIdentity.IsValid() || !lighting.frameIdentity.IsValid() ||
                split || context.enablePointLightDiffuseGI || context.pointBounceProbe || context.litReflections ||
                context.diffuseGIDiagnosticView != RenderDiffuseGIDiagnosticView::Beauty ||
                frame->pointLights.enabled || frame->textures.size() > 254 ||
                !context.lightingPlan || context.lightingPlan->GetPrimaryDirectionalLight() ||
                !context.lightingPlan->GetLocalLights().empty() || !lighting.baseIndirectSpecular.IsValid())
                return fail("Room retrace requires a single unlit primary beauty view and two free texture slots");
            owner->schedule = [frame,identity=context.identity,constants,baseline=lighting.baseIndirectSpecular,
                               provider=m_rtPipelines]
                (RenderFeatureGraphBuilder& builder, RGTextureHandle scene, RGTextureHandle mask,
                 RGTextureHandle& resolved)
            {
                return AddRetrace(builder,frame,identity,constants,scene,mask,baseline,resolved,provider);
            };
        }
"""+anchor)


def reflection(text):
    anchor = "            outputs.resolvedSceneColor = ssrOutput.resolvedSceneColor;"
    text = once(text,anchor,anchor+"""
            if (RoomRetrace::Mode() != 0 && m_recordContext.requiresDiffuseSurfaceData)
            {
                auto* owner = RoomRetrace::current;
                RGTextureHandle corrected;
                if (!owner || !owner->schedule || owner->sequence != m_preparedContext.frameIdentity.frameSequence ||
                    owner->surface != m_preparedContext.frameIdentity.surfaceGeneration ||
                    !ssrIdentity.requested || !ssrOutput.screenSpaceScheduled || !ssrOutput.routeMask.IsValid() ||
                    !owner->schedule(builder,ssrOutput.resolvedSceneColor,ssrOutput.routeMask,corrected) ||
                    !corrected.IsValid())
                {
                    SetCompositionFailure("Missing exact SSR trace, GI resources or secondary room dispatch");
                    return;
                }
                owner->schedule = {};
                outputs.resolvedSceneColor = corrected;
            }""")
    anchor = "    if (UsesHybridScreenSpaceReflectionRoute() && !m_ssrScheduled)"
    return once(text,anchor,"""    if (RoomRetrace::Mode() != 0 && m_recordContext.requiresDiffuseSurfaceData &&
        (!m_ssrScheduled || !RoomRetrace::current || !RoomRetrace::current->evidence))
    {
        SetCompositionFailure("Room retrace cannot fall back to a non-SSR graph");
        return;
    }
"""+anchor)


def owner(text):
    anchor = "            const auto frameBeginAcquireStart = std::chrono::steady_clock::now();"
    text = once(text,anchor,"""            RoomRetrace::Frame retrace(frameSequence,surfaceGeneration,
                captureRequest.kind == RenderFrameCaptureKind::Color ? captureRequest.requestId : 0u);
            if (RoomRetrace::Mode() < 0 || (RoomRetrace::Mode() && !retrace.installed))
            {
                m_sceneRenderer->ReleaseUnsubmittedFrame();
                result.code = RenderRuntimeCode::RenderGraphValidationFailed;
                result.message = "Invalid or overlapping private retrace mode";
                return result;
            }
"""+anchor)
    anchor = "            RecordFirstPresent(frameSequence);"
    return once(text,anchor,"""            if (retrace.installed && retrace.request)
            {
                auto* tracker = RenderContextInternalAccess::GetSubmissionTracker(*m_context);
                if (!presentAccepted || !frameQualificationAccepted || !tracker ||
                    submittedPoint.domain != GPUQueueDomain::Graphics ||
                    tracker->Query(submittedPoint) != GPUCompletionStatus::Completed ||
                    !m_lastCaptureResult.IsComplete() ||
                    m_lastCaptureResult.frameSequence != frameSequence ||
                    m_lastCaptureResult.requestId != retrace.request ||
                    !retrace.Report(submittedPoint))
                {
                    result.code = RenderRuntimeCode::RenderGraphValidationFailed;
                    result.message = "Room retrace needs the completed copy and its exact presented screenshot";
                }
            }
"""+anchor)


def transform(path,text):
    overrides = {ROOT/spec[0]:fn for spec,fn in zip(UNITS,(transport,reflection,owner),strict=True)}
    if path not in overrides:
        raise ValueError("Unexpected room retrace translation unit")
    return '#include "Retrace.h"\n'+overrides[path](text)


def independent_transform(path,text):
    if path == ROOT/PIPELINES[0]:
        # This private executable admits only one ordinary diffuse layer.
        # Reserve the unused second pipeline cache entry for the retrace,
        # leaving the entire primary pipeline and its shaders untouched.
        original = 'desc.path = m_shaderDir + (layered ? "/RayTracing/LayeredDiffuseGI.hlsl" : "/RayTracing/RayTracedDiffuseGI.hlsl");'
        text = once(text,original,'desc.path = m_shaderDir + (layered && i==0 ? "/RayTracing/RoomRetrace.hlsl" : "/RayTracing/RayTracedDiffuseGI.hlsl");')
        return once(text,"""    if (layered)
        bindings.AddBinding(782, RHIBindingType::StorageTexture, visibility);""",
                    "    // Both ray pipelines use one output in this single-layer lab.")
    result = transform(path,text)
    if path.name == "DiffuseGI.cpp":
        anchor = '        const bool split = context.enableSplitPointLightGIHistory;'
        # Only the first function has a separate point output argument.
        result = once(result,anchor+'\n        if (pointIrradiance)',
                      anchor+'\n        if (split) return fail("Single layer only");\n        if (pointIrradiance)')
        result = "#define RVX_SEPARATE_RETRACE_PIPELINE 1\n"+result
    return result


def main(tag,independent=False):
    units = (*UNITS,PIPELINES) if independent else UNITS
    build_host(tag,base=HOME,image_stem="RenderVerseSamplesCooked",schema=ISOLATED if independent else SCHEMA,
               unit_suffix="retrace",replacements=units,source_transform=independent_transform if independent else transform,
               include_dir=HERE,
               source_files=[Path(__file__).resolve(),HERE/"Retrace.h",HERE/"Retrace.inl",SHARED/"build.py"],
               extra_includes={spec[0]:[ROOT/RENDER/"Private"] for spec in units})


if __name__=="__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--independent",action="store_true")
    main(**vars(parser.parse_args()))
