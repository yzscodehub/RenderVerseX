#pragma once

#include "Core/Types.h"
#include "RHI/RHI.h"

#include <functional>
#include <unordered_map>

namespace RVX
{
    /** Owns the strong pipeline references selected by canonical state hashes. */
    class PipelineStateStore final
    {
    public:
        [[nodiscard]] const RHIPipelineRef* Find(uint64 stateHash) const noexcept;
        void Store(uint64 stateHash, const RHIPipelineRef& pipeline);
        void RemoveMatching(
            const std::function<bool(const RHIPipelineRef&)>& predicate);
        void Clear() noexcept;

    private:
        std::unordered_map<uint64, RHIPipelineRef> m_pipelines;
    };
} // namespace RVX
