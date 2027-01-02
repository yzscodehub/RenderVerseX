#pragma once

#include "Render/Passes/ParticleFeaturePass.h"
#include "Render/Passes/WaterFeaturePass.h"
#include "RenderContracts/FeatureRenderSnapshot.h"

namespace RVX::Detail
{
    // A scheduled producer must report the exact recording. An absent
    // producer may contribute zero only when this accepted frame contains
    // a complete, empty inventory and there is no sign of work or stale data.
    [[nodiscard]] inline bool HasExactFeatureUploadEvidence(
        const RenderFrameIdentity& frame,
        const RenderFrameIdentity& accepted,
        const RenderFeatureSnapshot& snapshot,
        const ParticleFeaturePassStats& particles,
        const WaterFeaturePassStats& water) noexcept
    {
        if (!frame.IsValid())
            return false;
        if (particles.recordFrameIdentity == frame && water.recordFrameIdentity == frame)
            return true;

        // Static scene updates retain the original channel sequence. The
        // accepted header owns the current frame, while channel generations
        // must match their retained aggregate.
        const auto& inventory = snapshot.metadata;
        if (accepted != frame || !inventory.complete ||
            inventory.status != RenderFeatureSnapshotStatus::Complete ||
            inventory.schemaVersion != RVX_RENDER_FEATURE_SNAPSHOT_SCHEMA_VERSION ||
            inventory.sequence == 0 || inventory.sequence > frame.frameSequence ||
            inventory.skippedProviderCount != 0)
            return false;

        const auto absent = [&inventory](const auto& stats, const auto& channel)
        {
            return stats.recordFrameIdentity == RenderFrameIdentity{} &&
                   !stats.requested && !stats.enabled && !stats.graphPassScheduled &&
                   !stats.drawSubmitted && !stats.uploadPublished && !stats.uploadBytes &&
                   !stats.itemCount && !stats.drawCallCount && !stats.recordEpoch &&
                   !stats.recordGraphIdentity && !stats.recordGraphGeneration &&
                   channel.items.empty() && channel.metadata.complete &&
                   channel.metadata.itemCount == 0 &&
                   channel.metadata.sequence == inventory.sequence;
        };
        const auto& particleSource = snapshot.particles;
        const auto& waterSource = snapshot.water;
        return (particles.recordFrameIdentity == frame ||
                (absent(particles, particleSource) && !inventory.particleItemCount &&
                 !particles.recordFrameSequence && !particles.totalAliveParticles &&
                 !particleSource.metadata.totalAliveParticles &&
                 !particleSource.metadata.skippedInstanceCount &&
                 particleSource.metadata.schemaVersion == RVX_PARTICLE_RENDER_SNAPSHOT_SCHEMA_VERSION &&
                 particleSource.metadata.status == ParticleRenderSnapshotStatus::Complete)) &&
               (water.recordFrameIdentity == frame ||
                (absent(water, waterSource) && !inventory.waterItemCount &&
                 waterSource.metadata.schemaVersion == RVX_WATER_RENDER_SNAPSHOT_SCHEMA_VERSION &&
                 waterSource.metadata.status == WaterRenderSnapshotStatus::Complete));
    }
} // namespace RVX::Detail
