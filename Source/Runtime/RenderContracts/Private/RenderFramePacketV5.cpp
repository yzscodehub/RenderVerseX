#include "RenderContracts/RenderFramePacketV5.h"

#include "RenderContracts/RenderFrameValidation.h"

#include <cmath>
#include <utility>

namespace RVX
{

std::unique_ptr<const RenderFramePacketV5> RenderFramePacketV5::Create(
    RenderFrameHeaderV5 header, RenderViewSnapshot view, RenderFrameSettings settings,
    RenderFrameCaptureRequest captureRequest, RenderExtractionDiagnostics diagnostics, RenderChannelSet channels)
{
    const bool validHeader =
        header.schemaId == RVX_RENDER_FRAME_PACKET_V5_SCHEMA_ID &&
        header.schemaVersion == RVX_RENDER_FRAME_PACKET_V5_SCHEMA_VERSION &&
        header.sequence != 0 && header.requiredSceneRevision != 0 &&
        header.worldRevision != 0 && header.temporalEpoch != 0 &&
        header.viewFamilyId != 0 && header.surfaceGeneration != 0 &&
        header.configurationRevision != 0 && header.formatRevision != 0 &&
        std::isfinite(header.effectFixedDeltaSeconds) &&
        header.effectFixedDeltaSeconds >= 0.0f &&
        std::isfinite(header.effectSimulationSeconds) &&
        header.effectSimulationSeconds >= 0.0 &&
        header.deterministicSeed != 0 &&
        header.outputWidth != 0 && header.outputHeight != 0;

    RenderViewFamilySnapshot viewFamily;
    viewFamily.frame = {
        .sequence = header.sequence,
        .absoluteTimeSeconds = view.absoluteTime,
        .deltaTimeSeconds = view.deltaTime,
    };
    viewFamily.identity = {
        .frameSequence = header.sequence,
        .sceneRevision = header.requiredSceneRevision,
        .surfaceGeneration = header.surfaceGeneration,
        .configurationRevision = header.configurationRevision,
    };
    viewFamily.effectTime = {
        .simulationTick = header.simulationTick,
        .fixedDeltaSeconds = header.effectFixedDeltaSeconds,
        .simulationSeconds = header.effectSimulationSeconds,
        .deterministicSeed = header.deterministicSeed,
    };
    viewFamily.extent = {
        .width = header.outputWidth,
        .height = header.outputHeight,
    };
    viewFamily.familyId = header.viewFamilyId;
    viewFamily.views.push_back(std::move(view));

    const bool complete = diagnostics.complete &&
                          diagnostics.code == RenderExtractionCode::Complete;
    if (!validHeader || !IsValidSingleRenderViewFamily(viewFamily) || !complete ||
        !IsValidRenderFrameSettings(settings) ||
        !IsValidRenderFrameCaptureRequest(captureRequest))
    {
        return {};
    }

    // Intermediate-input diagnostics require a full, one-to-one copy.
    // The same settings may remain present during non-capture warmup.
    if (settings.postProcess.captureDisplayInput && captureRequest.kind != RenderFrameCaptureKind::None &&
        (captureRequest.kind != RenderFrameCaptureKind::Color || captureRequest.pixelProbeEnabled ||
         header.outputWidth != 2560 || header.outputHeight != 1440 ||
         captureRequest.width != header.outputWidth || captureRequest.height != header.outputHeight ||
         viewFamily.views.front().viewportWidth != header.outputWidth ||
         viewFamily.views.front().viewportHeight != header.outputHeight))
        return {};

    RenderViewHistoryIdentity historyIdentity = MakeRenderViewHistoryIdentity(
        viewFamily,
        header.worldRevision,
        header.temporalEpoch,
        header.formatRevision);
    if (!historyIdentity.IsValid())
        return {};

    return std::unique_ptr<const RenderFramePacketV5>(new RenderFramePacketV5(
        std::move(header), std::move(viewFamily), std::move(historyIdentity), std::move(settings),
        std::move(captureRequest), std::move(diagnostics), std::move(channels)));
}

RenderFramePacketV5::RenderFramePacketV5(RenderFrameHeaderV5 header, RenderViewFamilySnapshot viewFamily,
                                         RenderViewHistoryIdentity historyIdentity, RenderFrameSettings settings,
                                         RenderFrameCaptureRequest captureRequest,
                                         RenderExtractionDiagnostics diagnostics, RenderChannelSet channels)
    : m_header(std::move(header)),
      m_viewFamily(std::move(viewFamily)),
      m_historyIdentity(std::move(historyIdentity)),
      m_settings(std::move(settings)),
      m_captureRequest(std::move(captureRequest)),
      m_diagnostics(std::move(diagnostics)),
      m_channels(std::move(channels))
{
}

} // namespace RVX
