#pragma once

#include "Core/Types.h"
#include "Render/Graph/RenderGraph.h"
#include "RenderContracts/RenderFrameTypes.h"

namespace RVX
{
    class RenderFeatureGraphBuilder;
    struct RenderPassRecordContext;

    enum class IncidentStage : uint8 { Trace, Resolve };

    // Optional measurement hooks. Register runs during graph recording;
    // dispatch callbacks retain this object and never borrow the frame inputs.
    // Only the graph completion and presentation decisions authorize readback.
    class IIncidentObserver
    {
    public:
        virtual ~IIncidentObserver() = default;
        [[nodiscard]] virtual uint64 CaptureBytes(const RenderPassRecordContext&) const noexcept { return 0; }
        [[nodiscard]] virtual bool Register(RenderFeatureGraphBuilder&, const RenderPassRecordContext&,
                                            RGBufferHandle) = 0;
        [[nodiscard]] virtual bool Begin(RHICommandContext&, uint64, IncidentStage) { return true; }
        [[nodiscard]] virtual bool End(RHICommandContext&, uint64, IncidentStage) { return true; }
        virtual void Presented(const RenderViewHistoryIdentity&) noexcept {}
        virtual void Abandoned(uint64) noexcept {}
    };
}
