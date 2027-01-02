#pragma once

#include "Render/Features/RenderFeatureTypes.h"
#include "Render/Features/RenderGraphBlackboard.h"
#include "Render/Passes/RenderPassRecordContext.h"

#include <cstddef>

namespace RVX
{
    // Both incident-light transports consume the same frozen producer.
    [[nodiscard]] inline bool MatchesIncidentExposure(const RenderPassRecordContext& context, const LightingOutputs& lighting) noexcept
    {
        const auto& view = context.view;
        const auto& state = lighting.exposureState;
        const auto& metadata = lighting.exposureStateMetadata;
        return state.IsValid() && view.exposureState.IsValid() &&
               state.index == view.exposureState.index && !state.hasRange && !view.exposureState.hasRange &&
               context.identity.graphIdentity != 0 && context.identity.graphRecordingGeneration != 0 &&
               HasCurrentGraphProvenance(state, context.identity) &&
               HasCurrentGraphProvenance(view.exposureState, context.identity) &&
               metadata.IsValid() && metadata.mode == RenderExposureMode::ManualEV100 &&
               metadata.schemaVersion == view.exposureStateSchemaVersion && metadata.stride == view.exposureStateStride &&
               metadata.mode == view.exposureStateMode && metadata.configurationHash == view.exposureStateConfigurationHash &&
               lighting.exposureStateContentHash != 0 && lighting.exposureStateContentHash == view.exposureStateContentHash;
    }

    struct ReflectionRecording
    {
        uint64 graphIdentity = 0;
        uint64 recordingGeneration = 0;
        RenderFrameIdentity frameIdentity{};
        RenderViewIdentity viewIdentity{};
        size_t recordedPassCount = 0;
        RenderFeatureId owner = BuiltinRenderFeatureIds::ReflectionResolve;

        [[nodiscard]] bool MatchesExecution(
            const RenderFeatureGraphExecutionEvidence& evidence) const noexcept;
    };

    inline bool ReflectionRecording::MatchesExecution(
        const RenderFeatureGraphExecutionEvidence& evidence) const noexcept
    {
        return recordedPassCount != 0 &&
            evidence.featureId == owner &&
            evidence.graphIdentity == graphIdentity &&
            evidence.recordingGeneration == recordingGeneration &&
            evidence.frameIdentity == frameIdentity &&
            evidence.viewIdentity == viewIdentity &&
            !evidence.contractCompletedWithoutGraphWork &&
            (owner == BuiltinRenderFeatureIds::DiffuseGI
                 ? evidence.executedGraphPassCount == recordedPassCount
                 : evidence.executedGraphPassCount >= recordedPassCount) &&
            evidence.HasExactExecution();
    }
}
