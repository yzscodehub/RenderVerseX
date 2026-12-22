#pragma once

#include "Render/Passes/DirectDrawPacketBatch.h"

namespace RVX
{
    struct SceneDirectDrawPacketBatches
    {
        DirectDrawPacketBatchBuildResult depth;
        DirectDrawPacketBatchBuildResult opaque;
        DirectDrawPacketBatchBuildResult shadow;
    };

    /** Validate the shared plan once and materialize each stream independently. */
    [[nodiscard]] SceneDirectDrawPacketBatches BuildSceneDirectDrawPacketBatches(
        const RenderFrameExecutionPlan& plan,
        const SceneMeshPassPreparation& preparation,
        const RenderVisibilityResult& visibility);
} // namespace RVX
