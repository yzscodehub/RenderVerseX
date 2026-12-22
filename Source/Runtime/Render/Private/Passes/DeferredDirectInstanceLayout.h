#pragma once

#include "Render/Submission/RasterInstanceStream.h"

#include <cstring>
#include <type_traits>
#include <unordered_map>

namespace RVX
{
    /** Single-use proof of the slot-6 addresses consumed by a Deferred Direct recording. */
    class DeferredDirectInstanceLayout final
    {
    public:
        [[nodiscard]] const char* Begin(const RasterInstanceStream& stream,
                                        const RasterInstanceStreamCache& cache,
                                        std::span<const GPUInstanceData> inputs)
        {
            if (!stream.IsValid())
                return "invalid stream";
            m_resident = &cache.frameSlots[stream.activeFrameSlot];
            if (!m_resident->IsValid() ||
                m_resident->instances.Get() != stream.instances.Get() ||
                m_resident->instanceIndices.Get() != stream.instanceIndices.Get() ||
                m_resident->instanceCapacity != stream.activeInstanceCapacity ||
                m_resident->indexCapacity != stream.activeIndexCapacity ||
                m_resident->instanceCount != stream.instanceCount ||
                stream.activeInstanceCount != stream.instanceCount ||
                stream.instanceCount != inputs.size())
                return "stale slot or input count";

            m_inputs = inputs;
            m_seenRows.resize(m_resident->instanceCapacity);
            m_active.reserve(stream.batchBindings.size());
            for (const auto& segment : m_resident->residentBatches)
            {
                if (segment.activeCount != 0 && !m_active.emplace(segment.key, &segment).second)
                    return "duplicate active segment";
            }
            if (m_active.size() != stream.batchBindings.size())
                return "active segment count";
            return nullptr;
        }

        [[nodiscard]] const char* BeginBatch(const RasterInstanceStreamBatchBinding& binding,
                                             uint32 logicalFirst)
        {
            if (m_segment || logicalFirst != m_consumed ||
                binding.instanceCount > m_inputs.size() - m_consumed)
                return "logical range";
            const auto found = m_active.find(binding.key);
            if (found == m_active.end())
                return "missing or repeated segment";
            m_segment = found->second;
            m_active.erase(found);
            // IsValid() already proved the complete segment fits the index
            // buffer. Its physical base survives removal of preceding groups.
            if (m_segment->indexSegmentBase != binding.firstInstance ||
                m_segment->activeCount != binding.instanceCount)
                return "physical range";
            m_member = 0;
            return nullptr;
        }

        [[nodiscard]] const char* CheckMember(const RasterInstanceStreamKey& key)
        {
            if (!m_segment || m_segment->activeKeys[m_member] != key)
                return "member order";
            const uint32 index = m_segment->indexSegmentBase + m_member;
            const uint32 row = m_resident->residentDrawOrder[index];
            // Overlapping physical ranges necessarily address the same row.
            // This also rejects distinct index positions aliasing one row.
            if (row >= m_seenRows.size() || m_seenRows[row])
                return "invalid or overlapping row";
            if (m_resident->residentKeys[row] != key)
                return "resident object or submesh";
            // Match RasterInstanceStream's exact host-write comparison. The
            // ABI has two matrices, three vectors and twelve 32-bit scalars,
            // including two explicitly zero-initialized padding words.
            static_assert(std::is_trivially_copyable_v<GPUInstanceData>);
            static_assert(sizeof(GPUInstanceData) == (2 * 16 + 3 * 4 + 12) * sizeof(uint32));
            if (std::memcmp(&m_resident->residentInstances[row], &m_inputs[m_consumed],
                            sizeof(GPUInstanceData)) != 0)
                return "resident instance payload";
            m_seenRows[row] = true;
            ++m_consumed;
            if (++m_member == m_segment->activeCount)
                m_segment = nullptr;
            return nullptr;
        }

        [[nodiscard]] bool Complete() const noexcept
        {
            return m_resident && !m_segment && m_active.empty() && m_consumed == m_inputs.size();
        }

    private:
        const RasterInstanceStreamFrameSlot* m_resident = nullptr;
        const RasterInstanceStreamBatchResidency* m_segment = nullptr;
        std::span<const GPUInstanceData> m_inputs;
        std::unordered_map<RenderDrawGroupKey, const RasterInstanceStreamBatchResidency*,
                           RenderDrawGroupKeyHasher> m_active;
        std::vector<bool> m_seenRows;
        uint32 m_consumed = 0;
        uint32 m_member = 0;
    };
} // namespace RVX
