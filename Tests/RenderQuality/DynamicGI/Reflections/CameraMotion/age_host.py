"""Private camera control plus capture-only copies of GI history age and current coverage."""
import argparse
from pathlib import Path

import host
from host import HERE, HOME, ROOT, RUNNER, SHARED, build_host

SCHEMA = "RVX.RoomAge.Host.v1"
SWITCH = "RVX_ROOM_AGE_REPORT"
RENDER = "Source/Runtime/Render"
UNITS = (
    (RUNNER,"Samples/Common","RVX_SampleCommon","?Run@SampleRunner@"),
    (RENDER+"/Private/Features/DiffuseGIHistory.cpp",RENDER,"RVX_RenderComposition","?Commit@DiffuseGIHistory@RVX@@"),
    (RENDER+"/Private/PostProcess/TAA.cpp",RENDER,"RVX_RenderPostProcess","?RecordResolve@TAA@RVX@@"),
    (RENDER+"/Private/RenderSubsystem.cpp",RENDER,"RVX_Render","?Initialize@RenderSubsystem@RVX@@"),
)


def once(text,anchor,replacement):
    if text.count(anchor)!=1:
        raise ValueError("Changed or ambiguous age hook: "+anchor)
    return text.replace(anchor,replacement)


def history(text):
    text = once(text,"        desc.usage = desc.usage | RHITextureUsage::ShaderResource;",
                "        desc.usage = desc.usage | RHITextureUsage::ShaderResource | RHITextureUsage::CopySrc;")
    anchor = "        const auto target = builder.CreateTexture(desc, RenderWorkClass::Lighting);"
    return once(text,anchor,anchor+"""
        if (auto* capture = RoomAge::active.load(); capture &&
            (environment || !capture->Expect(context,resolveInputs.historyIdentity,&resolve,target)))
        {
            failure = "Room age expects a unique single-layer main view";
            return false;
        }""")


def taa(text):
    # Both control and observed runs have identical texture capabilities.
    anchor = "    m_historyColor[0] = m_device->CreateTexture(colorDesc);"
    text = once(text,anchor,"""    const auto initialUsage = colorDesc.usage;
    if (m_purpose == TemporalResolvePurpose::DiffuseGI)
        colorDesc.usage = colorDesc.usage | RHITextureUsage::CopySrc;
"""+anchor)
    anchor = "    RHITextureDesc depthDesc = colorDesc;"
    text = once(text,anchor,anchor+"\n    depthDesc.usage = initialUsage;")
    anchor = "    m_lastResolveStats.inputsReady = true;"
    text = once(text,anchor,"""    if (auto* capture = RoomAge::active.load();
        capture && m_purpose == TemporalResolvePurpose::DiffuseGI &&
        (environmentHistory || !capture->Record(graph,this,frameInputs.historyIdentity,
            historyColorWrite,output,m_historyColor[writeHistoryIndex],writeHistoryIndex,useHistory,reprojection.mode)))
    {
        RecordUnsupported("Unbound room age readback", &frameInputs);
        return;
    }
"""+anchor)
    anchor = "    m_lastResolveStats.historyCommitted = true;"
    return once(text,anchor,anchor+"""
    if (auto* capture = RoomAge::active.load(); capture && m_purpose == TemporalResolvePurpose::DiffuseGI)
        capture->Committed(this,identity,m_committedHistoryIndex,m_historyColor[m_committedHistoryIndex],m_lastResolveStats);
    else if (capture && m_purpose == TemporalResolvePurpose::Presentation)
        capture->Presented(identity,m_lastResolveStats);""")


def owner(text):
    anchor = "            const auto frameBeginAcquireStart = std::chrono::steady_clock::now();"
    text = once(text,anchor,"""            std::unique_ptr<RoomAge::Capture> ageCapture;
            if (captureRequest.requestId && captureRequest.kind == RenderFrameCaptureKind::Color)
            {
                try
                {
                    auto path = RoomAge::Capture::OutputPath();
                    if (!path.empty())
                        ageCapture = std::make_unique<RoomAge::Capture>(*m_context->GetDevice(),frameSequence,
                            surfaceGeneration,captureRequest.requestId,std::move(path));
                }
                catch (const std::exception& exception)
                {
                    result.code = RenderRuntimeCode::RenderGraphValidationFailed;
                    result.message = exception.what();
                    return result;
                }
            }
"""+anchor)
    anchor = "            RecordFirstPresent(frameSequence);"
    return once(text,anchor,"""            if (ageCapture)
            {
                try
                {
                    auto* tracker = RenderContextInternalAccess::GetSubmissionTracker(*m_context);
                    RoomAge::Check(frameQualificationAccepted && presentAccepted && tracker &&
                                   submittedPoint.domain == GPUQueueDomain::Graphics &&
                                   tracker->Query(submittedPoint) == GPUCompletionStatus::Completed &&
                                   m_lastCaptureResult.IsComplete() &&
                                   m_lastCaptureResult.requestId == captureRequest.requestId &&
                                   m_lastCaptureResult.frameSequence == frameSequence,
                                   "Missing presented and completed room capture");
                    ageCapture->Complete(submittedPoint);
                }
                catch (const std::exception& exception)
                {
                    result.code = RenderRuntimeCode::RenderGraphValidationFailed;
                    result.message = exception.what();
                }
            }
"""+anchor)


def transform(path,text):
    if path == ROOT/RUNNER:
        return host.transform(path,text)
    transforms = {ROOT/UNITS[1][0]:history,ROOT/UNITS[2][0]:taa,ROOT/UNITS[3][0]:owner}
    if path not in transforms:
        raise ValueError("Unexpected room age host unit")
    return '#include "AgeCapture.h"\n'+transforms[path](text)


def main(tag):
    build_host(tag,base=HOME,image_stem="RoomAge",schema=SCHEMA,unit_suffix="age",replacements=UNITS,
               source_transform=transform,include_dir=HERE,
               source_files=[Path(__file__).resolve(),HERE/"AgeCapture.h",HERE/"host.py",SHARED/"build.py",
                             ROOT/"Samples/Common/Private/SampleShowcase.cpp",
                             ROOT/"Samples/Common/Include/Samples/SampleShowcase.h",
                             ROOT/"Source/Runtime/World/Private/ECS/WorldEcsCameraService.cpp"],
               extra_includes={rel:[ROOT/directory/"Private"] for rel,directory,*_ in UNITS})


if __name__=="__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    main(**vars(parser.parse_args()))
