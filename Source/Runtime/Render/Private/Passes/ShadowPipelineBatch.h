#pragma once

#include "Render/PipelineCache.h"
#include "Render/Pipelines/RasterPipelines.h"

#include <utility>
#include <vector>

namespace RVX
{
    enum class ShadowVertexPath : uint8
    {
        Rigid,
        Skinned,
        Instanced
    };

    /** Single caster preflight. The builder retains successful pipelines until submission. */
    template<class Retain>
    class ShadowPipelineBatch final
    {
    public:
        ShadowPipelineBatch(PipelineCache& cache, ShadowDepthBiasState bias, Retain retain)
            : m_cache(cache), m_bias(bias), m_retain(std::move(retain))
        {
        }

        [[nodiscard]] RHIPipeline* Resolve(ShadowDepthPipelineUsage usage, ShadowVertexPath path,
                                           bool masked, MaterialCullMode cull, bool reverseWinding)
        {
            const Key key{usage, path, masked, cull, reverseWinding, m_cache.GetConfig().reverseZ};
            for (const auto& entry : m_entries)
            {
                if (entry.first == key)
                    return entry.second;
            }
            RHIPipeline* const pipeline = Select(key);
            if (!pipeline || !m_retain(pipeline))
                return nullptr;
            m_entries.emplace_back(key, pipeline);
            return pipeline;
        }

    private:
        struct Key
        {
            ShadowDepthPipelineUsage usage;
            ShadowVertexPath path;
            bool masked;
            MaterialCullMode cull;
            bool reverseWinding;
            bool reverseZ;

            bool operator==(const Key&) const noexcept = default;
        };

        [[nodiscard]] RHIPipeline* Select(const Key& key) const
        {
            const bool local = key.usage == ShadowDepthPipelineUsage::LocalForwardZ;
            if (!local && key.usage != ShadowDepthPipelineUsage::Directional)
                return nullptr;
            if (key.path == ShadowVertexPath::Instanced)
            {
                if (key.masked)
                    return nullptr;
                return local
                    ? m_cache.GetInstancedLocalShadowDepthPipeline(m_bias, key.cull, key.reverseWinding)
                    : m_cache.GetInstancedShadowDepthPipeline(m_bias, key.cull, key.reverseWinding);
            }
            if (key.path != ShadowVertexPath::Rigid && key.path != ShadowVertexPath::Skinned)
                return nullptr;
            const auto input = key.path == ShadowVertexPath::Skinned
                ? DefaultLitDirectVertexInputMode::Skinned : DefaultLitDirectVertexInputMode::Rigid;
            if (key.masked)
            {
                return local
                    ? m_cache.GetMaskedLocalShadowDepthPipeline(m_bias, input, key.cull, key.reverseWinding)
                    : m_cache.GetMaskedShadowDepthPipeline(m_bias, input, key.cull, key.reverseWinding);
            }
            return local
                ? m_cache.GetLocalShadowDepthPipeline(m_bias, input, key.cull, key.reverseWinding)
                : m_cache.GetShadowDepthPipeline(m_bias, input, key.cull, key.reverseWinding);
        }

        // All entries share this recorder's pipeline owner, shader/layout
        // generation and full bias state. Never carry these pointers to another graph.
        PipelineCache& m_cache;
        const ShadowDepthBiasState m_bias;
        Retain m_retain;
        std::vector<std::pair<Key, RHIPipeline*>> m_entries;
    };
}
