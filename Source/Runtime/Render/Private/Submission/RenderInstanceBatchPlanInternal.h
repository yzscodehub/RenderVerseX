#pragma once

#include "Render/Submission/RenderInstanceBatchPlan.h"

namespace RVX
{
    /** Preserve the visible Deferred Direct sequence, including every singleton. */
    [[nodiscard]] RenderInstanceBatchPlan BuildOrderedDeferredInstanceBatchPlan(
        const DirectDrawPacketBatch& directBatch, RenderInstancingMode mode);
} // namespace RVX
