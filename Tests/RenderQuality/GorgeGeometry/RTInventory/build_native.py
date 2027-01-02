"""Link an isolated Gorge host for the four streamed material-hit arrays."""
import argparse
from pathlib import Path
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0,str(HERE.parent))
from build_gorge import GORGE, RENDER, ROOT, SHARED, UNITS, build_host, replace
from index_upload import SPEC as UPLOAD

HOME = ROOT/"build/N0"
TRANSPORT = (RENDER+"/Private/RayTracing/DiffuseGI.cpp",RENDER,"RVX_RenderRayTracing","?Record@DiffuseGI@RVX@@")
SOURCES = (UNITS[0],UNITS[1],UPLOAD,TRANSPORT)
SCHEMA = "RVX.Gorge.PackedHost.v1"


def scenario(text):
    first = '    constexpr uint32 RVX_GORGE_SEED = 3461;'
    text = '#include <cstdlib>\n#include <cstring>\n'+replace(text,first,first+"""
    bool UsePackedGorge()
    {
        char value[8]{};
        size_t count = 0;
        return getenv_s(&count,value,sizeof(value),"RVX_GORGE_PACK") == 0 && count!=0 &&
               std::strcmp(value,"1")==0;
    }""")
    where = """    if (!m_natureAttached)
    {
        // Initial LOD writes"""
    text = replace(text,where,"""    if (UsePackedGorge() && m_nature.HasPublished() &&
        !context.renderSettings.rayTracing.enableDiffuseGI)
    {
        auto& rt = context.renderSettings.rayTracing;
        rt.enabled = true;
        rt.enableDiffuseGI = true;
        rt.enableLitReflections = false;
        rt.enablePointLightDiffuseGI = false;
        rt.enableSplitPointLightGIHistory = false;
        rt.enableShadows = false;
        rt.enableReflections = false;
        rt.diffuseGIDiagnosticView = RenderDiffuseGIDiagnosticView::Beauty;
        rt.maxRaysPerPixel = 1;
        context.renderSettings.temporal.resetHistory = true;
        context.renderSettingsDirty = true;
    }
"""+where)
    anchor = "    return SampleReadiness::Ready();"
    return replace(text,anchor,"""    if (UsePackedGorge())
    {
        const auto gi = ProjectSampleDiffuseGIEvidence(diagnostics);
        if (gi.invalidSamples)
            return SampleReadiness::Failed("Invalid GPU material result in packed Gorge");
        if (!gi.requested || !gi.completed || !gi.rays)
            return SampleReadiness::Pending("Awaiting complete packed Gorge diffuse frame");
    }
"""+anchor)


def owner(text):
    anchor = "            const auto frameBeginAcquireStart = std::chrono::steady_clock::now();"
    text = replace(text,anchor,"""            GorgePack::Capture packCapture(frameSequence,
                captureRequest.kind == RenderFrameCaptureKind::Color ? captureRequest.requestId : 0u);
"""+anchor)
    end = "            RecordFirstPresent(frameSequence);"
    return '#include "PackedProof.h"\n'+replace(text,end,"""            if (packCapture.request && GorgePack::Enabled())
            {
                auto* tracker = RenderContextInternalAccess::GetSubmissionTracker(*m_context);
                if (!presentAccepted || !frameQualificationAccepted || !tracker ||
                    submittedPoint.domain!=GPUQueueDomain::Graphics ||
                    tracker->Query(submittedPoint)!=GPUCompletionStatus::Completed ||
                    !m_lastCaptureResult.IsComplete() || m_lastCaptureResult.frameSequence!=frameSequence ||
                    m_lastCaptureResult.requestId!=packCapture.request || !packCapture.Publish(submittedPoint))
                {
                    result.code = RenderRuntimeCode::RenderGraphValidationFailed;
                    result.message = "Packed Gorge lacks the exact submitted, completed and presented capture";
                }
            }
"""+end)


def upload(text):
    start = text.index("    bool RenderUploadProcessor::RecordMeshBuffer(")
    end = text.index("    bool RenderUploadProcessor::RecordMaterialConstants(",start)
    anchor = "        bufferDesc.usage = usage | RHIBufferUsage::CopyDst;"
    part = replace(text[start:end],anchor,anchor+"""
        if (GorgePack::Enabled() &&
            (semantic==RenderMeshBufferSemantic::Index || semantic==RenderMeshBufferSemantic::UV ||
             semantic==RenderMeshBufferSemantic::Normal || semantic==RenderMeshBufferSemantic::Tangent))
            bufferDesc.usage = bufferDesc.usage | RHIBufferUsage::CopySrc;""")
    return '#include "PackedProof.h"\n'+text[:start]+part+text[end:]


def transport(text):
    text = '#include "RetainedPack.h"\n#include "PackedProof.h"\n'+text
    anchor = "        IRHIDevice* device = nullptr;"
    text = replace(text,anchor,anchor+"\n        std::shared_ptr<GorgePack::Readback> packProof;\n"
                   "        GorgePack::Observation packUse;")
    anchor = "    DiffuseGI::DiffuseGI() = default;"
    text = replace(text,anchor,'#include "PackedDispatch.inl"\n\n'+anchor)
    text = replace(text,"    DiffuseGI::~DiffuseGI() = default;",
                   "    DiffuseGI::~DiffuseGI() { GorgePack::CompletedPacks::Clear(this); }")
    for marker in ("        m_device=device; m_pipelines=pipelines; m_scene=scene; m_resources=resources;",
                   "                DiffuseGICompletion::Lost(m_completed, frame->sequence);"):
        text = replace(text,marker,"        GorgePack::CompletedPacks::Clear(this);\n"+marker)
    shutdown = "    void DiffuseGI::Shutdown()\n    {"
    text = replace(text,shutdown,shutdown+"\n        GorgePack::CompletedPacks::Clear(this);")
    anchor = "            DiffuseGICompletion::Accept(m_completed, result);"
    text = replace(text,anchor,"""            frame->packUse.Finish(this,frame->sequence,frame->completion,
                frame->dispatched && frame->readbackRecorded && counts[0] && !counts[1] && !counts[4]);
"""+anchor)
    anchor = "        const auto& geometry=m_scene->GetGeometryRecords();"
    text = replace(text,anchor,"""        GorgePack::Plan packedStreams;
        const bool gather=GorgePack::Enabled();
        if (gather && (split || context.litReflections || context.pointBounceProbe ||
            context.enablePointLightDiffuseGI || context.diffuseGISamplesPerPixel!=1))
            return fail("Expected single sample environment-only diffuse transport");
        if (gather && !GorgePack::Build(*m_scene,packedStreams,error)) return false;
        const auto& geometry=gather ? packedStreams.geometry : m_scene->GetGeometryRecords();""")
    anchor = 'RHIBufferUsage::Structured|RHIBufferUsage::ShaderResource,"GIGeometrySnapshot"'
    text = replace(text,anchor,'RHIBufferUsage::Structured|RHIBufferUsage::ShaderResource|'
                   '(gather ? RHIBufferUsage::CopySrc : RHIBufferUsage::None),"GIGeometrySnapshot"')
    anchor = "        for(size_t table=0;table<4;++table)"
    text = replace(text,anchor,"""        if (gather)
        {
            frame->packUse.Observe(this,m_device,packedStreams,*m_scene,context.effectTime.simulationTick);
            if (frame->packUse.mode<0) return fail("Invalid private Gorge retention mode");
            if (!GorgePack::Assemble(graph,context,frame,packedStreams,*m_resources,*m_scene))
                return fail("Could not stage complete Gorge geometry");
        }
        else
"""+anchor)
    # Complete the proof only after the primary trace successfully dispatched.
    # The secondary trace may share the same owner but cannot publish this flag.
    return replace(text, "                        d.owner->dispatched = true;", """                    {
                        d.owner->dispatched = true;
                        if (d.owner->packProof) d.owner->packProof->traced = true;
                    }""")


def transform(path,source):
    edits = {ROOT/GORGE:scenario,ROOT/UNITS[1][0]:owner,ROOT/UPLOAD[0]:upload,ROOT/TRANSPORT[0]:transport}
    return edits[path](source)


def main(tag):
    files = [Path(__file__).resolve(),SHARED/"build.py",HERE.parent/"build_gorge.py",HERE.parent/"index_upload.py",
             HERE/"NativePlan.h",HERE/"PackedDispatch.inl",HERE/"PackedProof.h",HERE/"RetainedPack.h"]
    build_host(tag,base=HOME,image_stem="GorgePacked",schema=SCHEMA,unit_suffix="gipack",
               replacements=SOURCES,source_transform=transform,include_dir=HERE,source_files=files,
               extra_includes={spec[0]:[ROOT/RENDER/"Private"] for spec in SOURCES[1:]})


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    main(**vars(parser.parse_args()))
