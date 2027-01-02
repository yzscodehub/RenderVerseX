#pragma once

#include "Common/VirtualGeometryNative.h"
#include "RHI/RHIQuery.h"

#include <array>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <vector>

namespace RVX::Test::Visibility
{
    enum class Stage : uint8
    {
        Reference,
        Visibility,
        Resolve
    };

    // All six stamps are in the same graphics queue submission. The two
    // paths use separate images. Markers exclude query resolve and readback.
    class Timing final
    {
    public:
        static constexpr uint32 RVX_FRAMES = 136;
        static constexpr uint32 RVX_STAMPS = 6;

        void Initialize(IRHIDevice& device)
        {
            RHIQueryPoolDesc query;
            query.type = RHIQueryType::Timestamp;
            query.queueType = RHICommandQueueType::Graphics;
            query.count = RVX_STAMPS;
            query.debugName = "VisibilityComparison";
            m_pool = device.CreateQueryPool(query);
            ASSERT_TRUE(m_pool && m_pool->GetCount() == query.count);
            ASSERT_TRUE(ValidateRHIQueryPoolMetadata(*m_pool, query.type, query.queueType));
            m_results = VirtualGeometryNative::Readback(device, sizeof(uint64)*RVX_STAMPS, "VisibilityTimes");
            ASSERT_TRUE(m_results);
            m_ticks.reserve(RVX_FRAMES);
        }

        void Begin(uint32 tick)
        {
            ASSERT_EQ(tick, m_ticks.size()+1);
            m_first = (tick-1)%4 == 1 || (tick-1)%4 == 2;
            m_count = 0;
        }

        [[nodiscard]] bool VisibilityFirst() const { return m_first; }
        [[nodiscard]] const RHIBufferRef& Results() const { return m_results; }

        bool Mark(RenderGraphPassContext& pass, Stage stage, bool end)
        {
            const uint32 index = static_cast<uint32>(stage)*2 + static_cast<uint32>(end);
            const uint32 expected = m_first ? (m_count+2)%RVX_STAMPS : m_count;
            auto& commands = pass.Commands();
            if (m_count >= RVX_STAMPS || index != expected)
            {
                std::cerr << "Expected visibility stamp " << expected << ", received " << index << '\n';
                pass.MarkExecutionFailed("Visibility timestamp order mismatch");
                return false;
            }
            if ((!m_count && (!pass.RetainSubmissionResource(Ref<RefCounted>(m_pool)) ||
                              !commands.TryResetQueries(m_pool.Get(), 0, RVX_STAMPS))) ||
                !commands.TryWriteTimestamp(m_pool.Get(), index))
            {
                pass.MarkExecutionFailed("Visibility stamp order or timestamp operation failed");
                return false;
            }
            ++m_count;
            return true;
        }

        bool Resolve(RenderGraphPassContext& pass, RGBufferHandle target)
        {
            auto* buffer = pass.GetBuffer(target);
            if (!buffer || m_count != RVX_STAMPS ||
                !pass.Commands().TryResolveQueries(m_pool.Get(), 0, RVX_STAMPS, buffer, 0))
            {
                pass.MarkExecutionFailed("Unresolved visibility timestamps");
                return false;
            }
            return true;
        }

        void Collect(uint64 completion)
        {
            Frame row{};
            row.completion = completion;
            row.first = m_first;
            ASSERT_TRUE(m_ticks.empty() || m_ticks.back().completion < completion);
            ASSERT_NO_FATAL_FAILURE(VirtualGeometryNative::ReadBytes(m_results, row.timestamps));
            m_ticks.push_back(std::move(row));
        }

        void Save(const std::filesystem::path& path) const
        {
            ASSERT_EQ(m_ticks.size(), RVX_FRAMES);
            std::ofstream out(path);
            out << "tick,completion,visibilityFirst,frequency,bits,forwardBegin,forwardEnd,idBegin,idEnd,resolveBegin,resolveEnd\n";
            uint32 index = 0;
            for (const auto& frame : m_ticks)
            {
                out << ++index << ',' << frame.completion << ',' << frame.first << ','
                    << m_pool->GetTimestampFrequency() << ',' << uint32(m_pool->GetTimestampValidBits());
                for (auto stamp : frame.timestamps)
                    out << ',' << stamp;
                out << '\n';
            }
            out.close();
            ASSERT_TRUE(out);
        }

    private:
        struct Frame
        {
            uint64 completion = 0;
            bool first = false;
            std::vector<uint64> timestamps = std::vector<uint64>(RVX_STAMPS);
        };

        RHIQueryPoolRef m_pool;
        RHIBufferRef m_results;
        std::vector<Frame> m_ticks;
        uint32 m_count = 0;
        bool m_first = false;
    };

    inline void UploadResidentStreams(RenderContext& context, std::array<RHIBufferRef, 3>& streams)
    {
        RenderGraph graph;
        auto* device = context.GetDevice();
        RenderGraphValidationAccess::SetDevice(graph, device);
        struct Item
        {
            RGBufferHandle input;
            RGBufferHandle output;
            uint64 size = 0;
        };
        using Batch = std::array<Item, 3>;
        Batch batch{};
        std::array<RHIBufferRef, 3> local;
        for (size_t i = 0; i < streams.size(); ++i)
        {
            ASSERT_TRUE(streams[i]);
            RHIBufferDesc desc;
            desc.size = streams[i]->GetSize();
            desc.stride = streams[i]->GetStride();
            desc.usage = RHIBufferUsage::ShaderResource | RHIBufferUsage::Structured | RHIBufferUsage::CopyDst;
            desc.memoryType = RHIMemoryType::Default;
            desc.debugName = "VisibilityResidentSource";
            local[i] = device->CreateBuffer(desc);
            ASSERT_TRUE(local[i]);
            batch[i] = {graph.ImportBuffer(streams[i], RHIResourceState::CopySource),
                        graph.ImportBuffer(local[i], RHIResourceState::Common), desc.size};
        }
        graph.AddPass<Batch>("UploadVisibilityGeometry", RenderGraphPassType::Copy,
            [&](RenderGraphBuilder& builder, Batch& data)
            {
                data = batch;
                for (auto& item : data)
                {
                    item.input = builder.Read(item.input, RHIResourceState::CopySource);
                    item.output = builder.Write(item.output, RHIResourceState::CopyDest);
                    builder.SetExportState(item.output, RHIResourceState::ShaderResource);
                }
            },
            [](const Batch& data, RenderGraphPassContext& pass)
            {
                for (const auto& item : data)
                {
                    auto* src = pass.GetBuffer(item.input);
                    auto* dst = pass.GetBuffer(item.output);
                    if (!src || !dst || !item.size)
                    {
                        pass.MarkExecutionFailed("Missing visibility stream upload");
                        return;
                    }
                    pass.Commands().CopyBuffer(src,dst,0,0,item.size);
                }
            });
        RenderGraphCompileOptions options;
        options.queuePolicy = RGQueuePolicy::GraphicsOnly;
        options.capabilities = device->GetCapabilities();
        options.hasCapabilitySnapshot = true;
        RenderGraphValidationAccess::Compile(graph, options);
        ASSERT_TRUE(graph.GetCompileStats().compileValid);
        ASSERT_TRUE(context.BeginFrame());
        RenderGraphValidationAccess::Execute(graph, *context.GetGraphicsContext());
        if (graph.GetRecordedPassCount() != 1 || !graph.DidPassSucceed(0, "UploadVisibilityGeometry"))
        {
            EXPECT_TRUE(context.AbortFrame());
            RenderGraphValidationAccess::Reset(graph);
            FAIL() << "Missing visibility stream upload";
        }
        const bool adopted = context.AdoptRenderGraphExecution(RenderGraphValidationAccess::TakeExecution(graph));
        if (!adopted)
            EXPECT_TRUE(context.AbortFrame());
        ASSERT_TRUE(adopted);
        RenderGraphValidationAccess::Reset(graph);
        const auto completion = context.EndFrame();
        ASSERT_EQ(completion.domain, GPUQueueDomain::Graphics);
        ASSERT_GT(completion.value, 0u);
        ASSERT_EQ(context.Present(), RHIPresentResult::NotPresented);
        ASSERT_TRUE(context.DrainForShutdown());
        streams = std::move(local);
    }
}
