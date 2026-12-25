#pragma once

#include "RHI/RHICommandContext.h"
#include "RHI/RHIDevice.h"
#include "RHI/RHIQuery.h"
#include "Render/Graph/RenderGraph.h"

#include <array>
#include <cstring>
#include <limits>
#include <memory>
#include <utility>
#include <vector>

namespace RVX::Test
{
    // Bracket graph recording on the native Graphics queue. Resolve each pair
    // into a distinct range and audit it after the last measured submission.
    class ProbeTiming final
    {
    public:
        ProbeTiming() = default;
        ProbeTiming(const ProbeTiming&) = delete;
        ProbeTiming& operator=(const ProbeTiming&) = delete;

        [[nodiscard]] bool Initialize(IRHIDevice& device, uint32 maxFrames)
        {
            const auto& capabilities = device.GetCapabilities();
            if (m_storage || maxFrames == 0 ||
                maxFrames > (std::numeric_limits<uint32>::max)() / 2 ||
                device.GetBackendType() != RHIBackendType::DX12 ||
                !capabilities.supportsTimestampQueries || capabilities.timestampFrequency == 0)
                return false;

            RHIQueryPoolDesc queries;
            queries.type = RHIQueryType::Timestamp;
            queries.queueType = RHICommandQueueType::Graphics;
            queries.count = maxFrames * 2;
            queries.debugName = "ProbeFrameTimestamps";
            auto storage = std::make_shared<QueryStorage>();
            storage->pool = device.CreateQueryPool(queries);
            if (!storage->pool ||
                !ValidateRHIQueryPoolMetadata(*storage->pool, queries.type, queries.queueType) ||
                storage->pool->GetCount() != queries.count ||
                storage->pool->GetTimestampFrequency() != capabilities.timestampFrequency)
                return false;

            RHIBufferDesc buffer;
            buffer.size = static_cast<uint64>(queries.count) * sizeof(uint64);
            buffer.usage = RHIBufferUsage::CopyDst;
            buffer.memoryType = RHIMemoryType::Readback;
            buffer.debugName = "ProbeFrameTimestampReadback";
            storage->readback = device.CreateBuffer(buffer);
            if (!storage->readback || storage->readback->GetSize() < buffer.size)
                return false;

            m_storage = std::move(storage);
            return true;
        }

        // Register before compiling each measured graph. The execution keeps
        // both query resources alive through retirement, including failed tests.
        [[nodiscard]] bool Retain(RenderGraph& graph) const
        {
            return m_storage && graph.ObserveExecution(m_storage);
        }

        [[nodiscard]] bool Begin(RHICommandContext& commands)
        {
            if (!m_storage || m_recording || m_count >= m_storage->pool->GetCount() / 2 ||
                commands.GetQueueType() != RHICommandQueueType::Graphics ||
                !commands.TryWriteTimestamp(m_storage->pool.Get(), m_count * 2))
                return false;

            m_recording = &commands;
            return true;
        }

        [[nodiscard]] bool End(RHICommandContext& commands)
        {
            if (m_recording != &commands)
                return false;

            const uint32 first = m_count * 2;
            const uint64 offset = static_cast<uint64>(first) * sizeof(uint64);
            if (!commands.TryWriteTimestamp(m_storage->pool.Get(), first + 1) ||
                !commands.TryResolveQueries(m_storage->pool.Get(), first, 2,
                                            m_storage->readback.Get(), offset))
                return false;

            m_recording = nullptr;
            ++m_count;
            return true;
        }

        [[nodiscard]] uint32 Count() const { return m_count; }

        // The caller must wait for the last timestamped submission on this
        // Graphics timeline before reading. No fence waits occur in this helper.
        [[nodiscard]] bool Read(std::vector<double>& milliseconds) const
        {
            if (!m_storage || m_recording || m_count == 0)
                return false;

            const uint8 bits = m_storage->pool->GetTimestampValidBits();
            const double msPerTick = 1000.0 / static_cast<double>(m_storage->pool->GetTimestampFrequency());
            std::vector<double> measured(m_count);
            const auto* bytes = static_cast<const uint8*>(m_storage->readback->Map());
            if (!bytes)
                return false;

            bool valid = true;
            for (uint32 i = 0; i < m_count; ++i)
            {
                std::array<uint64, 2> pair{};
                std::memcpy(pair.data(), bytes + sizeof(pair) * i, sizeof(pair));
                const uint64 ticks = CalculateRHITimestampElapsedDelta(pair[0], pair[1], bits);
                if (ticks == 0)
                {
                    valid = false;
                    break;
                }
                measured[i] = static_cast<double>(ticks) * msPerTick;
            }
            m_storage->readback->Unmap();
            if (valid)
                milliseconds.swap(measured);
            return valid;
        }

    private:
        struct QueryStorage final : IRenderGraphExecutionTerminalObserver
        {
            RHIQueryPoolRef pool;
            RHIBufferRef readback;

            void OnRenderGraphSubmitted(const GPUCompletionToken&) noexcept override {}
            void OnRenderGraphAborted() noexcept override {}
            void OnRenderGraphDeviceLost() noexcept override {}
            void OnRenderGraphRetired() noexcept override {}
        };

        std::shared_ptr<QueryStorage> m_storage;
        RHICommandContext* m_recording = nullptr;
        uint32 m_count = 0;
    };
}
