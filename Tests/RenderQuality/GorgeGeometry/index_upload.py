"""Add the paired index upload to a private copy of the Release upload processor."""

from pathlib import Path
from textwrap import indent

from build_gorge import RENDER, replace


SPEC = (
    RENDER + "/Private/Resources/RenderUploadProcessor.cpp",
    RENDER,
    "RVX_RenderRuntimeCore",
    "?ProcessUpload@RenderUploadProcessor@RVX@@",
)


def transform(path, source):
    if Path(path).name != Path(SPEC[0]).name:
        raise ValueError(path)

    start = "    bool RenderUploadProcessor::RecordMeshBuffer(\n"
    end = "    bool RenderUploadProcessor::RecordMaterialConstants(\n"
    recording = source.split(start, 1)[1].split(end, 1)[0]
    copy_start = "        RHIStagingBufferDesc stagingDesc;\n"
    buffer_copy = recording.split(copy_start, 1)[1].removesuffix("    }\n\n")
    buffer_copy = copy_start + buffer_copy
    buffer_copy = replace(buffer_copy, "bytes.data() + static_cast<size_t>(range.offset)",
                          "contents.data()")
    # Both staging and the copy command must describe the actual IB length.
    if buffer_copy.count("range.size") != 4:
        raise ValueError("Unexpected staged mesh buffer copy shape")
    buffer_copy = buffer_copy.replace("range.size", "contents.size()")
    buffer_copy = replace(buffer_copy, "                           buffer.Get(),", "                           destination,")
    buffer_copy = replace(buffer_copy, "MakeUploadFinalBarrier(m_device, buffer.Get());",
                          "MakeUploadFinalBarrier(m_device, destination);")

    paired = """        const auto record = [&](RHIBuffer* destination, std::span<const uint8> contents)
        {
""" + indent(buffer_copy, "    ") + """        };
        const auto original = bytes.subspan(static_cast<size_t>(range.offset), static_cast<size_t>(range.size));
        if (!record(buffer.Get(), original))
            return false;

        using namespace GorgeLab::IndexDetail;
        if (recording && semantic == RenderMeshBufferSemantic::Index)
        {
            try
            {
                const auto candidate = ReadCandidate(handle, original, range.stride);
                if (!candidate.empty())
                {
                    evidence.original = buffer;
                    bufferDesc.size = candidate.size();
                    evidence.selected = m_device->CreateBuffer(bufferDesc);
                    if (!evidence.selected || evidence.selected.Get() == buffer.Get() ||
                        evidence.selected->GetMemoryType() != bufferDesc.memoryType ||
                        evidence.selected->GetSize() != bufferDesc.size ||
                        evidence.selected->GetUsage() != bufferDesc.usage ||
                        evidence.selected->GetStride() != bufferDesc.stride ||
                        !record(evidence.selected.Get(), candidate))
                    {
                        Reject("failed to record a distinct matching default-heap index copy");
                    }
                }
            }
            catch (...)
            {
                // Abort the unsubmitted context if recording or footprint allocation threw.
                Reject("exception while admitting the candidate index upload");
                return false;
            }
        }
        return true;
    }

"""
    copy_body = recording[recording.index(copy_start):]
    source = replace(source, start + recording + end,
                     start + replace(recording, copy_body, paired) + end)

    begin = "        context->Begin();\n        bool built = false;"
    source = replace(source, begin, """        GorgeLab::IndexDetail::UploadScope gorgeUpload(
            this, request->GetAssetId().value, handle, request->GetSourceRevision(),
            !replacement && request->GetKind() == RenderResourceKind::Mesh &&
            m_device->GetBackendType() == RHIBackendType::DX12 &&
            m_submissionTracker->GetTopology().completionMode == RHIQueueCompletionMode::NativeTimeline);
""" + begin)
    accepted = "        InFlightUpload inFlight;"
    source = replace(source, accepted, """        if (GorgeLab::IndexDetail::recording)
            GorgeLab::IndexDetail::evidence.completion = point;

""" + accepted)

    complete = "        m_stats.inFlightBytes -= upload.retainedBytes;\n        upload.request.reset();"
    source = replace(source, complete, """        const bool gorgeTarget = upload.request &&
            upload.request->GetAssetId().value == GorgeLab::IndexDetail::Asset;
        const GPUCompletionToken gorgeCompletion = gorgeTarget ? upload.completion : GPUCompletionToken{};
""" + complete)
    terminal = """        static_cast<void>(PublishTerminal(handle,
                                          terminalState,
                                          failure,
                                          publishCommittedContentRevision));"""
    source = replace(source, terminal, """        const bool terminalPublished =
            PublishTerminal(handle, terminalState, failure, publishCommittedContentRevision);
        if (gorgeTarget)
        {
            using namespace GorgeLab::IndexDetail;
            if (!terminalPublished || !publishCommittedContentRevision || gorgeCompletion.count != 1 ||
                completionStatus != GPUCompletionStatus::Completed)
            {
                Reject("target upload did not commit after exact native completion");
            }
            else
            {
                RHIBuffer* original = nullptr;
                if (const auto* mesh = m_registry->ResolveMesh(handle))
                {
                    for (const auto& buffer : mesh->buffers)
                        if (buffer.semantic == RenderMeshBufferSemantic::Index)
                            original = buffer.buffer.Get();
                }
                Publish(handle, m_registry->GetCommittedSourceRevision(handle),
                        m_registry->GetContentRevision(handle), gorgeCompletion.points[0], original);
            }
        }""")

    for signature in ("Shutdown()", "ShutdownDeviceLost()"):
        start = f"    void RenderUploadProcessor::{signature}\n"
        stop = "        m_stats = {};\n"
        prefix = source.split(start, 1)[1].split(stop, 1)[0]
        source = replace(source, start + prefix + stop,
                         start + prefix + "        GorgeLab::IndexDetail::DiscardIfOwned(this);\n" + stop)
    return '#include "GorgeIndex.h"\n' + source
