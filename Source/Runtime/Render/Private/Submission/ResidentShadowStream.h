#pragma once

#include "Render/Submission/RasterInstanceStream.h"

namespace RVX
{
    // Only for the shadow pass's private cache, populated by the canonical
    // stream builder. A miss leaves both the slot and output unchanged.
    [[nodiscard]] bool TryReuseResidentShadowStream(
        IRHIDevice& device,
        const RenderInstanceBatchPlan& plan,
        const DirectDrawPacketBatch& directBatch,
        const RenderScene& scene,
        const RasterInstanceStreamCache& cache,
        RasterInstanceStream& outStream);
}
