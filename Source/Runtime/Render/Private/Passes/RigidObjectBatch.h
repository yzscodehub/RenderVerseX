#pragma once

#include "Render/PipelineCache.h"
#include "Render/Renderer/RenderScene.h"
#include "Render/Renderer/ViewData.h"

#include <algorithm>
#include <utility>
#include <vector>

namespace RVX
{
    // Depth and shadow use identical rigid object data, but different history projections.
    class RigidObjectBatch
    {
    public:
        explicit RigidObjectBatch(const auto& draws)
        {
            const auto count = std::count_if(draws.begin(), draws.end(),
                [](const auto& draw) { return !draw.instanced && !draw.skinned; });
            if (count > 1)
                m_expected = static_cast<size_t>(count);
        }

        [[nodiscard]] bool Includes(const auto& draw) const noexcept
        {
            return m_expected != 0 && !draw.instanced && !draw.skinned;
        }

        [[nodiscard]] bool Append(const RenderObject& object, const ViewData& view)
        {
            try
            {
                if (m_inputs.empty())
                    m_inputs.reserve(m_expected);
                m_inputs.push_back({object.worldMatrix, object.normalMatrix,
                    object.previousWorldMatrix, object.previousWorldMatrixValid != 0 &&
                        view.previousViewProjectionValid != 0 && !view.resetTemporalHistory,
                    true});
                return true;
            }
            catch (...)
            {
                return false;
            }
        }

        [[nodiscard]] bool Publish(PipelineCache& cache, const Mat4& previousProjection,
                                   auto& owner, auto& draws) const
        {
            if (m_expected == 0)
                return true;

            std::vector<ObjectConstantBinding> bindings;
            if (m_inputs.size() != m_expected ||
                !cache.CreateRigidObjectConstantBindings(m_inputs, previousProjection, bindings) ||
                bindings.size() != m_expected)
                return false;

            // AllocateBatch returns contiguous pages with one immutable fallback descriptor.
            // Retain all pages before assigning any draw its individual dynamic offset.
            uint64 retainedPage = 0;
            for (const auto& binding : bindings)
            {
                if (!binding.IsValid())
                    return false;
                if (binding.pageIdentity == retainedPage)
                    continue;
                if (!owner.RetainSubmissionResource(Ref<RefCounted>(binding.constantBuffer)) ||
                    (binding.instanceBuffer &&
                     !owner.RetainSubmissionResource(Ref<RefCounted>(binding.instanceBuffer))) ||
                    !owner.RetainSubmissionResource(Ref<RefCounted>(binding.descriptorSet)))
                    return false;
                retainedPage = binding.pageIdentity;
            }

            size_t index = 0;
            for (auto& draw : draws)
                if (Includes(draw))
                    draw.objectBinding = std::move(bindings[index++]);
            return true;
        }

    private:
        size_t m_expected = 0;
        std::vector<RigidObjectConstantInput> m_inputs;
    };
}
