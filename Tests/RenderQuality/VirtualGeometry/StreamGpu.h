#pragma once

#include "StreamShader.h"
#include "StreamTypes.h"

#include "Common/VirtualGeometryNative.h"
#include "RHI/RHIQuery.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <iostream>
#include <limits>
#include <span>
#include <utility>

namespace RVX::Test::Grid
{
    class StreamGpu
    {
        struct Readback
        {
            RHIBufferRef arguments;
            RHIBufferRef feedback;
            RHIBufferRef depth;
            GPUCompletionPoint completion{};
            uint32 tick = 0;
        };

    public:
        ~StreamGpu()
        {
            // A failed second recording or an invalid first readback can
            // return from the test with a valid submission still in flight.
            // Drain before member destruction, while all local owners live.
            if (m_device)
                ReleaseAfterDrain();
        }

        void Initialize(RHIBackendType backend, uint32 groupCount, PoolLayout pool)
        {
            ASSERT_EQ(m_device, nullptr);
            ASSERT_GT(groupCount, 0u);
            ASSERT_LE(groupCount, 16384u);
            ASSERT_GT(pool.slots, 0u);
            ASSERT_LE(pool.slots, 2048u);

            RenderContextConfig config;
            config.backendType = backend;
            config.enableValidation = true;
            config.allowSoftwareAdapter = false;
            ASSERT_TRUE(m_context.Initialize(config));
            m_device = m_context.GetDevice();
            ASSERT_NE(m_device, nullptr);
            ASSERT_EQ(m_device->GetBackendType(), backend);
            const auto& caps = m_device->GetCapabilities();
            ASSERT_FALSE(IsSoftwareAdapterName(caps.adapterName));
            ASSERT_TRUE(caps.indexedIndirectExecution.supportsFixedCount);
            ASSERT_GE(caps.indexedIndirectExecution.maxDrawCount, groupCount);
            ASSERT_EQ(caps.indexedIndirectExecution.indexedCommandSize, sizeof(IndirectDrawIndexedCommand));

            m_groupCount = groupCount;
            m_pool = pool;
            m_owners.resize(groupCount + pool.Capacity());
            const uint64 vertices = pool.VertexCount(groupCount);
            const uint64 indices = pool.IndexCount(groupCount);
            m_vertices = MakeBuffer(vertices * sizeof(Position), sizeof(Position),
                                    RHIBufferUsage::Vertex | RHIBufferUsage::CopyDst, "StreamVertexPool");
            m_indices = MakeBuffer(indices * sizeof(uint16), sizeof(uint16),
                                   RHIBufferUsage::Index | RHIBufferUsage::CopyDst, "StreamIndexPool");
            ASSERT_TRUE(m_vertices && m_indices);
            ASSERT_EQ(m_context.GetFrameSynchronizer()->GetFrameCount(), m_readbacks.size());
            for (auto& read : m_readbacks)
            {
                read.arguments = Native::Readback(*m_device, ArgumentBytes(), "StreamArgumentReadback");
                read.feedback = Native::Readback(*m_device, FeedbackBytes(), "StreamFeedbackReadback");
                ASSERT_TRUE(read.arguments && read.feedback);
            }
            ASSERT_NO_FATAL_FAILURE(InitializePipelines());
        }

        void SetReference(const TimingGeometry& geometry, bool directFirst)
        {
            ASSERT_NE(m_device, nullptr);
            ASSERT_EQ(m_lastTick, 0u);
            ASSERT_EQ(m_completion, 0u);
            ASSERT_FALSE(m_timestamps);
            ASSERT_FALSE(geometry.positions.empty());
            ASSERT_FALSE(geometry.indices.empty());
            ASSERT_FALSE(geometry.tiles.empty());
            ASSERT_LE(geometry.positions.size(), (std::numeric_limits<uint32>::max)());
            ASSERT_LE(geometry.indices.size(), (std::numeric_limits<uint32>::max)());
            ASSERT_LE(geometry.tiles.size(), m_groupCount);
            for (const auto& position : geometry.positions)
                ASSERT_TRUE(std::all_of(position.begin(), position.end(), [](float value) { return std::isfinite(value); }));
            ASSERT_TRUE(std::all_of(geometry.indices.begin(), geometry.indices.end(),
                                    [&](uint32 index) { return index < geometry.positions.size(); }));
            size_t nextIndex = 0;
            for (const auto& tile : geometry.tiles)
            {
                ASSERT_EQ(tile.vertexBase, 0u);
                ASSERT_EQ(tile.firstIndex, nextIndex);
                ASSERT_GT(tile.indexCount, 0u);
                ASSERT_EQ(tile.indexCount % 3u, 0u);
                ASSERT_LE(tile.indexCount, geometry.indices.size() - nextIndex);
                nextIndex += tile.indexCount;
            }
            ASSERT_EQ(nextIndex, geometry.indices.size());

            RHIQueryPoolDesc query;
            query.type = RHIQueryType::Timestamp;
            query.queueType = RHICommandQueueType::Graphics;
            query.count = RVX_TIMESTAMP_COUNT;
            query.debugName = "StreamComparisonTimestamps";
            const auto timestamps = m_device->CreateQueryPool(query);
            ASSERT_TRUE(timestamps && timestamps->GetCount() == RVX_TIMESTAMP_COUNT);
            ASSERT_TRUE(ValidateRHIQueryPoolMetadata(*timestamps, query.type, query.queueType));
            m_timestampReadback = Native::Readback(*m_device, RVX_TIMESTAMP_COUNT * sizeof(uint64),
                                                  "StreamComparisonReadback");
            ASSERT_TRUE(m_timestampReadback);

            ASSERT_NO_FATAL_FAILURE(UploadReference(geometry));
            m_referenceTiles = geometry.tiles;
            m_directFirst = directFirst;
            m_timestamps = timestamps;
        }

        void Execute(const FrameInput& input, FrameOutput& out)
        {
            ASSERT_NO_FATAL_FAILURE(Submit(input));
            ASSERT_NO_FATAL_FAILURE(Collect(input, out));
        }

        void Submit(const FrameInput& input)
        {
            ASSERT_NE(m_device, nullptr);
            ASSERT_EQ(input.tick, m_lastTick + 1);
            const uint32 reservedSlot = m_context.GetFrameIndex();
            ASSERT_LT(reservedSlot, m_readbacks.size());
            auto& read = m_readbacks[reservedSlot];
            ASSERT_EQ(read.tick, 0u) << "Unconsumed frame readback";
            ASSERT_LT(m_lastTick - m_retiredTick, m_readbacks.size());
            ASSERT_EQ(input.groups.size(), m_groupCount);
            ASSERT_TRUE(std::all_of(input.clipRows.begin(), input.clipRows.end(),
                                    [](float value) { return std::isfinite(value); }));
            const bool compare = static_cast<bool>(m_timestamps);
            if (compare)
            {
                ASSERT_EQ(m_retiredTick, m_lastTick) << "The timing reference is single-buffered";
                ASSERT_TRUE(std::is_sorted(input.visibleTiles.begin(), input.visibleTiles.end()));
                ASSERT_TRUE(std::adjacent_find(input.visibleTiles.begin(), input.visibleTiles.end()) ==
                            input.visibleTiles.end());
                ASSERT_TRUE(input.visibleTiles.empty() || input.visibleTiles.back() < m_referenceTiles.size());
            }
            m_nextTimestamp = 0;

            auto nextOwners = m_owners;
            ASSERT_NO_FATAL_FAILURE(ValidateResidency(input, nextOwners));

            const auto groups = Native::Upload(*m_device, input.groups.data(), input.groups.size() * sizeof(Group),
                sizeof(uint32), RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource, "StreamGroups");
            const auto camera = Native::Upload(*m_device, input.clipRows.data(), sizeof(input.clipRows),
                4 * sizeof(float), RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource, "StreamCamera");
            ASSERT_TRUE(groups && camera);
            if (input.readDepth && !read.depth)
                read.depth = Native::Readback(*m_device, uint64(RVX_WIDTH) * RVX_HEIGHT * sizeof(float),
                                                   "StreamDepthReadback");
            ASSERT_TRUE(!input.readDepth || read.depth);
            if (compare && input.readDepth && !m_referenceDepthReadback)
                m_referenceDepthReadback = Native::Readback(*m_device, uint64(RVX_WIDTH) * RVX_HEIGHT * sizeof(float),
                                                            "StreamReferenceDepthReadback");
            ASSERT_TRUE(!compare || !input.readDepth || m_referenceDepthReadback);

            RenderGraph graph;
            RenderGraphValidationAccess::SetDevice(graph, m_device);
            const auto vertices = graph.ImportBuffer(m_vertices, m_lastTick ? RHIResourceState::VertexBuffer :
                                                                               RHIResourceState::Common);
            const auto indices = graph.ImportBuffer(m_indices, m_lastTick ? RHIResourceState::IndexBuffer :
                                                                             RHIResourceState::Common);
            const auto view = graph.ImportBuffer(camera, RHIResourceState::ShaderResource);
            const auto metadata = graph.ImportBuffer(groups, RHIResourceState::ShaderResource);
            const auto arguments = graph.CreateBuffer(Storage(ArgumentBytes(), RHIBufferUsage::IndirectArgs,
                                                               "StreamArguments"));
            const auto feedback = graph.CreateBuffer(Storage(FeedbackBytes(), RHIBufferUsage::None,
                                                              "StreamFeedback"));
            RasterTargets reference;
            const auto addReference = [&](RGTextureHandle predecessor)
            {
                const auto referenceVertices = graph.ImportBuffer(m_referenceVertices, RHIResourceState::VertexBuffer);
                const auto referenceIndices = graph.ImportBuffer(m_referenceIndices, RHIResourceState::IndexBuffer);
                return AddRaster(graph, referenceVertices, referenceIndices, {}, view, predecessor, true,
                                 input.visibleTiles);
            };
            if (compare && m_directFirst)
                reference = addReference({});
            ASSERT_NO_FATAL_FAILURE(AddUpload(graph, vertices, indices, input.uploads, reference.color));
            AddSelection(graph, metadata, view, arguments, feedback, reference.color);
            const auto stream = AddRaster(graph, vertices, indices, arguments, view, {}, false, {});
            if (compare && !m_directFirst)
                reference = addReference(stream.color);
            AddReadback(graph, arguments, feedback, stream, reference, input.readDepth, read);

            RenderGraphCompileOptions options;
            options.queuePolicy = RGQueuePolicy::GraphicsOnly;
            options.capabilities = m_device->GetCapabilities();
            options.hasCapabilitySnapshot = true;
            RenderGraphValidationAccess::Compile(graph, options);
            ASSERT_TRUE(graph.GetCompileStats().compileValid);
            ASSERT_TRUE(m_context.BeginFrame());
            const uint32 frameSlot = m_context.GetFrameIndex();
            if (frameSlot != reservedSlot)
            {
                EXPECT_TRUE(m_context.AbortFrame());
                FAIL() << "Readback slot changed during BeginFrame";
            }
            RenderGraphValidationAccess::Execute(graph, *m_context.GetGraphicsContext());
            size_t index = 0;
            if ((compare && m_directFirst && !graph.DidPassSucceed(index++, "RasterStreamReference")) ||
                (!input.uploads.empty() && !graph.DidPassSucceed(index++, "UploadStreamPages")) ||
                !graph.DidPassSucceed(index++, "SelectStreamPages") ||
                !graph.DidPassSucceed(index++, "RasterStreamPages") ||
                (compare && !m_directFirst && !graph.DidPassSucceed(index++, "RasterStreamReference")) ||
                !graph.DidPassSucceed(index++, "CopyStreamDiagnostics") ||
                graph.GetRecordedPassCount() != index)
            {
                EXPECT_TRUE(m_context.AbortFrame());
                RenderGraphValidationAccess::Reset(graph);
                FAIL() << "Missing or unsuccessful stream pass at index " << (index-1);
            }
            const bool adopted = m_context.AdoptRenderGraphExecution(RenderGraphValidationAccess::TakeExecution(graph));
            if (!adopted)
                EXPECT_TRUE(m_context.AbortFrame());
            ASSERT_TRUE(adopted);
            RenderGraphValidationAccess::Reset(graph);
            const auto completion = m_context.EndFrame();
            ASSERT_GT(completion.value, m_completion);
            ASSERT_EQ(completion.domain, GPUQueueDomain::Graphics);
            read.tick = input.tick;
            read.completion = completion;
            m_owners = std::move(nextOwners);
            m_lastTick = input.tick;
            m_completion = completion.value;
            // EndFrame submits work. Present advances RenderContext's slot
            // even for this headless host, which has no presentation image.
            ASSERT_EQ(m_context.Present(), RHIPresentResult::NotPresented);
            ASSERT_NE(m_context.GetFrameIndex(), frameSlot);
        }

        void Collect(const FrameInput& input, FrameOutput& out)
        {
            ASSERT_NE(m_device, nullptr);
            ASSERT_EQ(input.tick, m_retiredTick + 1);
            ASSERT_LE(input.tick, m_lastTick);
            ASSERT_EQ(input.groups.size(), m_groupCount);
            const uint32 frameSlot = m_readbacks[0].tick == input.tick ? 0u : 1u;
            auto& read = m_readbacks[frameSlot];
            ASSERT_EQ(read.tick, input.tick);
            const bool compare = static_cast<bool>(m_timestamps);
            FrameOutput completed;
            completed.frameSlot = frameSlot;
            completed.lastSubmitted = m_lastTick;
            completed.completion = read.completion.value;
            completed.readyBeforeWait = m_context.GetFrameSynchronizer()->IsFrameComplete(frameSlot);
            const auto start = std::chrono::steady_clock::now();
            ASSERT_NO_FATAL_FAILURE(WaitForSubmission(frameSlot, read.completion));
            completed.waitNs = static_cast<uint64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - start).count());
            if (compare)
                ASSERT_NO_FATAL_FAILURE(ReadTimings(completed));
            completed.feedback.resize(m_groupCount);
            std::vector<IndirectDrawIndexedCommand> commands(m_groupCount);
            ASSERT_NO_FATAL_FAILURE(Native::ReadBytes(read.arguments, commands));
            ASSERT_NO_FATAL_FAILURE(Native::ReadBytes(read.feedback, completed.feedback));
            for (uint32 group = 0; group < m_groupCount; ++group)
            {
                SCOPED_TRACE(group);
                const auto result = completed.feedback[group];
                const auto& command = commands[group];
                ASSERT_LE(result.wanted, RVX_NO_LEVEL);
                ASSERT_LE(result.selected, RVX_NO_LEVEL);
                ASSERT_EQ(command.instanceCount, 1u);
                ASSERT_EQ(command.firstInstance, 0u);
                Range expected{};
                if (result.wanted != RVX_NO_LEVEL)
                {
                    uint32 level = result.wanted;
                    while (level < RVX_NO_LEVEL && !input.groups[group].ranges[level].indexCount)
                        ++level;
                    ASSERT_LT(level, RVX_NO_LEVEL);
                    ASSERT_EQ(result.selected, level);
                    expected = input.groups[group].ranges[level];
                }
                else
                    ASSERT_EQ(result.selected, RVX_NO_LEVEL);
                ASSERT_EQ(command.indexCount, expected.indexCount);
                ASSERT_EQ(command.firstIndex, expected.firstIndex);
                ASSERT_EQ(command.vertexOffset, static_cast<int32>(expected.vertexBase));
                completed.triangles += expected.indexCount / 3;
            }
            if (input.readDepth)
            {
                completed.depth.resize(size_t(RVX_WIDTH) * RVX_HEIGHT);
                ASSERT_NO_FATAL_FAILURE(Native::ReadBytes(read.depth, completed.depth));
                ASSERT_TRUE(std::all_of(completed.depth.begin(), completed.depth.end(),
                                        [](float value) { return value >= 0.0f && value <= 1.0f; }));
            }
            if (compare && input.readDepth)
            {
                completed.referenceDepth.resize(size_t(RVX_WIDTH) * RVX_HEIGHT);
                ASSERT_NO_FATAL_FAILURE(Native::ReadBytes(m_referenceDepthReadback, completed.referenceDepth));
                ASSERT_TRUE(std::all_of(completed.referenceDepth.begin(), completed.referenceDepth.end(),
                                        [](float value) { return value >= 0.0f && value <= 1.0f; }));
            }
            read.tick = 0;
            read.completion = {};
            m_retiredTick = input.tick;
            out = std::move(completed);
        }

        void Finish()
        {
            ASSERT_NE(m_device, nullptr);
            ASSERT_EQ(m_retiredTick, m_lastTick);
            ASSERT_NO_FATAL_FAILURE(ReleaseAfterDrain());
        }

    private:
        void ReleaseAfterDrain()
        {
            ASSERT_TRUE(m_context.DrainForShutdown());
            EXPECT_NO_FATAL_FAILURE(CheckDiagnostics(m_device->GetNativeValidationDiagnostics()));
            m_readbacks = {};
            m_referenceDepthReadback.Reset();
            m_timestampReadback.Reset();
            m_timestamps.Reset();
            m_referenceVertices.Reset();
            m_referenceIndices.Reset();
            m_vertices.Reset();
            m_indices.Reset();
            m_selectPipeline.Reset();
            m_rasterPipeline.Reset();
            m_selectPipelineLayout.Reset();
            m_rasterPipelineLayout.Reset();
            m_selectionLayout.Reset();
            m_viewLayout.Reset();
            m_context.Shutdown();
            m_device = nullptr;
            EXPECT_NO_FATAL_FAILURE(CheckDiagnostics(m_context.GetShutdownNativeValidationDiagnostics()));
            if (m_retiredTick != m_lastTick)
                std::cout << "RVX_STREAM_EARLY_DRAIN " << m_lastTick-m_retiredTick << '\n';
        }

        // Import and execution helpers are shared with the paired resident lab.
        struct Native
        {
            static constexpr auto CompileShader = &VirtualGeometryNative::CompileShader;
            static constexpr auto Upload = &VirtualGeometryNative::Upload;
            static constexpr auto Readback = &VirtualGeometryNative::Readback;
            template <typename T>
            static void ReadBytes(const RHIBufferRef& source, std::vector<T>& output)
            {
                VirtualGeometryNative::ReadBytes(source, output);
            }
        };
        using Position = VirtualGeometryNative::Position;
        static_assert(sizeof(Position) == 12);
        inline static constexpr std::array<uint32, 4> LevelVertices{1089, 353, 177, 137};
        inline static constexpr std::array<uint32, 4> LevelIndices{6144, 1728, 672, 432};

        struct RasterTargets
        {
            RGTextureHandle color;
            RGTextureHandle depth;
        };

        enum Timestamp : uint32
        {
            DirectStart,
            DirectEnd,
            StreamStart,
            StreamEnd,
        };
        static constexpr uint32 RVX_TIMESTAMP_COUNT = 4;

        struct Owner
        {
            uint32 group = (std::numeric_limits<uint32>::max)();
            uint32 level = RVX_NO_LEVEL;
            bool operator==(const Owner&) const = default;
        };

        struct CopyRange
        {
            uint64 vertexSource;
            uint64 vertexTarget;
            uint64 vertexBytes;
            uint64 indexSource;
            uint64 indexTarget;
            uint64 indexBytes;
        };

        [[nodiscard]] uint64 ArgumentBytes() const
        {
            return uint64(m_groupCount) * sizeof(IndirectDrawIndexedCommand);
        }

        [[nodiscard]] uint64 FeedbackBytes() const
        {
            return uint64(m_groupCount) * sizeof(Feedback);
        }

        RHIBufferRef MakeBuffer(uint64 bytes, uint32 stride, RHIBufferUsage usage, const char* name)
        {
            RHIBufferDesc desc;
            desc.size = bytes;
            desc.stride = stride;
            desc.usage = usage;
            desc.memoryType = RHIMemoryType::Default;
            desc.debugName = name;
            return m_device->CreateBuffer(desc);
        }

        static RHIBufferDesc Storage(uint64 bytes, RHIBufferUsage extra, const char* name)
        {
            RHIBufferDesc desc;
            desc.size = bytes;
            desc.stride = sizeof(uint32);
            desc.usage = RHIBufferUsage::Structured | RHIBufferUsage::UnorderedAccess | RHIBufferUsage::CopySrc | extra;
            desc.debugName = name;
            return desc;
        }

        size_t Slot(uint32 group, uint32 level, const Range& range) const
        {
            if (level >= RVX_NO_LEVEL || range.indexCount != LevelIndices[level])
                return m_owners.size();
            if (level == 3)
                return range.vertexBase == group * RVX_ROOT_VERTICES && range.firstIndex == group * RVX_ROOT_INDICES
                    ? group : m_owners.size();
            const auto pool = m_pool.Class(level);
            const uint32 vertexStart = m_groupCount * RVX_ROOT_VERTICES + pool.vertexStart;
            const uint32 indexStart = m_groupCount * RVX_ROOT_INDICES + pool.indexStart;
            if (range.vertexBase < vertexStart || range.firstIndex < indexStart)
                return m_owners.size();
            const uint32 vertexOffset = range.vertexBase - vertexStart;
            const uint32 indexOffset = range.firstIndex - indexStart;
            const uint32 slot = vertexOffset / pool.vertices;
            if (slot >= pool.count || vertexOffset % pool.vertices || indexOffset != slot * pool.indices)
                return m_owners.size();
            return m_groupCount + pool.first + slot;
        }

        void ValidateResidency(const FrameInput& input, std::vector<Owner>& owners) const
        {
            std::vector<bool> touched(owners.size(), false);
            for (const auto& upload : input.uploads)
            {
                ASSERT_LT(upload.group, m_groupCount);
                ASSERT_LT(upload.level, RVX_NO_LEVEL);
                const auto& target = input.groups[upload.group].ranges[upload.level];
                ASSERT_EQ(upload.target.indexCount, target.indexCount);
                ASSERT_EQ(upload.target.vertexBase, target.vertexBase);
                ASSERT_EQ(upload.target.firstIndex, target.firstIndex);
                const size_t slot = Slot(upload.group, upload.level, target);
                ASSERT_LT(slot, owners.size());
                ASSERT_FALSE(touched[slot]);
                ASSERT_TRUE(upload.level != 3 || m_lastTick == 0);
                touched[slot] = true;
                owners[slot] = {upload.group, upload.level};
                ASSERT_EQ(upload.page.positions.size(), LevelVertices[upload.level]);
                ASSERT_EQ(upload.page.indices.size(), target.indexCount);
                ASSERT_TRUE(std::all_of(upload.page.indices.begin(), upload.page.indices.end(),
                                        [&](uint16 index) { return index < upload.page.positions.size(); }));
            }
            for (uint32 group = 0; group < m_groupCount; ++group)
            {
                SCOPED_TRACE(group);
                const auto& metadata = input.groups[group];
                ASSERT_LE(metadata.prior, RVX_NO_LEVEL);
                ASSERT_TRUE(!input.cut || metadata.prior == RVX_NO_LEVEL);
                ASSERT_EQ(metadata.reserved, 0u);
                ASSERT_EQ(metadata.errors.front(), 0.0f);
                ASSERT_TRUE(std::is_sorted(metadata.errors.begin(), metadata.errors.end()));
                ASSERT_TRUE(std::all_of(metadata.errors.begin(), metadata.errors.end(),
                                        [](float value) { return std::isfinite(value); }));
                for (uint32 axis = 0; axis < 3; ++axis)
                {
                    ASSERT_TRUE(std::isfinite(metadata.lower[axis]) && std::isfinite(metadata.upper[axis]));
                    ASSERT_LE(metadata.lower[axis], metadata.upper[axis]);
                }
                for (uint32 level = 0; level < RVX_NO_LEVEL; ++level)
                {
                    const auto& range = metadata.ranges[level];
                    if (level != 3 && !range.indexCount)
                        continue;
                    const auto slot = Slot(group, level, range);
                    ASSERT_LT(slot, owners.size());
                    ASSERT_TRUE((owners[slot] == Owner{group, level})) << "Unpublished geometry range";
                }
            }
        }

        void WaitForSubmission(uint32 frameSlot, GPUCompletionPoint completion)
        {
            // Wait for this submission only. The diagnostic consumes its
            // feedback synchronously, without draining unrelated queues.
            auto* sync = m_context.GetFrameSynchronizer();
            ASSERT_NE(sync, nullptr);
            const auto point = sync->GetFrameCompletionPoint(frameSlot);
            ASSERT_EQ(point.domain, GPUQueueDomain::Graphics);
            ASSERT_EQ(point.domain, completion.domain);
            ASSERT_EQ(point.value, completion.value);
            ASSERT_TRUE(sync->WaitForFrame(frameSlot));
            ASSERT_TRUE(sync->IsFrameComplete(frameSlot));
        }

        void UploadReference(const TimingGeometry& geometry)
        {
            const uint64 vertexBytes = geometry.positions.size() * sizeof(Position);
            const uint64 indexBytes = geometry.indices.size() * sizeof(uint32);
            m_referenceVertices = MakeBuffer(vertexBytes, sizeof(Position),
                RHIBufferUsage::Vertex | RHIBufferUsage::CopyDst, "StreamReferenceVertices");
            m_referenceIndices = MakeBuffer(indexBytes, sizeof(uint32),
                RHIBufferUsage::Index | RHIBufferUsage::CopyDst, "StreamReferenceIndices");
            ASSERT_TRUE(m_referenceVertices && m_referenceIndices);
            const auto vertexStaging = Native::Upload(*m_device, geometry.positions.data(), vertexBytes, 0,
                                                     RHIBufferUsage::CopySrc, "StreamReferenceVertexStaging");
            const auto indexStaging = Native::Upload(*m_device, geometry.indices.data(), indexBytes, 0,
                                                    RHIBufferUsage::CopySrc, "StreamReferenceIndexStaging");
            ASSERT_TRUE(vertexStaging && indexStaging);
            RenderGraph graph;
            RenderGraphValidationAccess::SetDevice(graph, m_device);
            const auto sourceVertices = graph.ImportBuffer(vertexStaging, RHIResourceState::CopySource);
            const auto sourceIndices = graph.ImportBuffer(indexStaging, RHIResourceState::CopySource);
            const auto vertices = graph.ImportBuffer(m_referenceVertices, RHIResourceState::Common);
            const auto indices = graph.ImportBuffer(m_referenceIndices, RHIResourceState::Common);
            struct Copy
            {
                RGBufferHandle sourceVertices, sourceIndices, vertices, indices;
            };
            graph.AddPass<Copy>("UploadStreamReference", RenderGraphPassType::Copy,
                [&](RenderGraphBuilder& builder, Copy& data)
                {
                    data.sourceVertices = builder.Read(sourceVertices, RHIResourceState::CopySource);
                    data.sourceIndices = builder.Read(sourceIndices, RHIResourceState::CopySource);
                    data.vertices = builder.Write(vertices, RHIResourceState::CopyDest);
                    data.indices = builder.Write(indices, RHIResourceState::CopyDest);
                    builder.SetExportState(vertices, RHIResourceState::VertexBuffer);
                    builder.SetExportState(indices, RHIResourceState::IndexBuffer);
                },
                [vertexBytes, indexBytes](const Copy& data, RenderGraphPassContext& pass)
                {
                    auto* srcVertices = pass.GetBuffer(data.sourceVertices);
                    auto* srcIndices = pass.GetBuffer(data.sourceIndices);
                    auto* dstVertices = pass.GetBuffer(data.vertices);
                    auto* dstIndices = pass.GetBuffer(data.indices);
                    if (!srcVertices || !srcIndices || !dstVertices || !dstIndices)
                    {
                        pass.MarkExecutionFailed("Missing stream reference upload buffers");
                        return;
                    }
                    auto& commands = pass.Commands();
                    commands.CopyBuffer(srcVertices, dstVertices, 0, 0, vertexBytes);
                    commands.CopyBuffer(srcIndices, dstIndices, 0, 0, indexBytes);
                });

            RenderGraphCompileOptions options;
            options.queuePolicy = RGQueuePolicy::GraphicsOnly;
            options.capabilities = m_device->GetCapabilities();
            options.hasCapabilitySnapshot = true;
            RenderGraphValidationAccess::Compile(graph, options);
            ASSERT_TRUE(graph.GetCompileStats().compileValid);
            ASSERT_TRUE(m_context.BeginFrame());
            const uint32 frameSlot = m_context.GetFrameIndex();
            RenderGraphValidationAccess::Execute(graph, *m_context.GetGraphicsContext());
            if (graph.GetRecordedPassCount() != 1 || !graph.DidPassSucceed(0, "UploadStreamReference"))
            {
                EXPECT_TRUE(m_context.AbortFrame());
                RenderGraphValidationAccess::Reset(graph);
                FAIL() << "Unsuccessful reference upload";
            }
            const bool adopted = m_context.AdoptRenderGraphExecution(RenderGraphValidationAccess::TakeExecution(graph));
            if (!adopted)
                EXPECT_TRUE(m_context.AbortFrame());
            ASSERT_TRUE(adopted);
            RenderGraphValidationAccess::Reset(graph);
            const auto completion = m_context.EndFrame();
            ASSERT_GT(completion.value, m_completion);
            ASSERT_EQ(m_context.Present(), RHIPresentResult::NotPresented);
            ASSERT_NE(m_context.GetFrameIndex(), frameSlot);
            ASSERT_NO_FATAL_FAILURE(WaitForSubmission(frameSlot, completion));
            m_completion = completion.value;
        }

        bool BeginStreamTiming(RenderGraphPassContext& pass)
        {
            if (!m_timestamps)
                return true;
            const uint32 streamEndStep = m_directFirst ? 3u : 1u;
            if (m_nextTimestamp == streamEndStep)
                return true;
            return WriteTimestamp(pass, StreamStart);
        }

        bool WriteTimestamp(RenderGraphPassContext& pass, Timestamp index)
        {
            if (!m_timestamps)
                return true;
            const uint32 expected = m_directFirst ? m_nextTimestamp : (m_nextTimestamp + 2u) % RVX_TIMESTAMP_COUNT;
            if (m_nextTimestamp >= RVX_TIMESTAMP_COUNT || index != expected)
            {
                pass.MarkExecutionFailed("Stream comparison submitted timestamps out of order");
                return false;
            }
            auto& commands = pass.Commands();
            if (m_nextTimestamp == 0 &&
                (!pass.RetainSubmissionResource(Ref<RefCounted>(m_timestamps)) ||
                 !commands.TryResetQueries(m_timestamps.Get(), 0, RVX_TIMESTAMP_COUNT)))
            {
                pass.MarkExecutionFailed("Stream comparison query reset failed");
                return false;
            }
            if (!commands.TryWriteTimestamp(m_timestamps.Get(), index))
            {
                pass.MarkExecutionFailed("Stream comparison timestamp write failed");
                return false;
            }
            ++m_nextTimestamp;
            return true;
        }

        void ReadTimings(FrameOutput& out)
        {
            std::vector<uint64> ticks(RVX_TIMESTAMP_COUNT);
            ASSERT_NO_FATAL_FAILURE(Native::ReadBytes(m_timestampReadback, ticks));
            const auto bits = m_timestamps->GetTimestampValidBits();
            ASSERT_GE(bits, 2u);
            ASSERT_LE(bits, 64u);
            const auto delta = [&](Timestamp a, Timestamp b)
            {
                return CalculateRHITimestampElapsedDelta(ticks[a], ticks[b], bits);
            };

            const Timestamp first = m_directFirst ? DirectStart : StreamStart;
            const Timestamp firstEnd = m_directFirst ? DirectEnd : StreamEnd;
            const Timestamp second = m_directFirst ? StreamStart : DirectStart;
            const Timestamp last = m_directFirst ? StreamEnd : DirectEnd;
            const uint64 firstDuration = delta(first, firstEnd);
            const uint64 secondStart = delta(first, second);
            const uint64 total = delta(first, last);
            // Interpret all queries in the same counter epoch. The observed
            // intervals must fit within half a wrap and may touch but not overlap.
            ASSERT_LE(firstDuration, secondStart);
            ASSERT_LT(secondStart, total);
            ASSERT_GT(firstDuration, 0u);
            ASSERT_LT(total, uint64{1} << (bits - 1));

            out.frequency = m_timestamps->GetTimestampFrequency();
            out.validBits = bits;
            out.directTicks = delta(DirectStart, DirectEnd);
            out.streamTicks = delta(StreamStart, StreamEnd);
            out.directStart = ticks[DirectStart];
            out.directEnd = ticks[DirectEnd];
            out.streamStart = ticks[StreamStart];
            out.streamEnd = ticks[StreamEnd];
        }

        void InitializePipelines()
        {
            const auto compiler = CreateShaderCompiler();
            ASSERT_TRUE(compiler);
            const auto cs = Native::CompileShader(*m_device, *compiler, RHIShaderStage::Compute,
                RVX_STREAM_CS, "CSMain", "cs_6_0", "StreamSelection.hlsl");
            const auto vs = Native::CompileShader(*m_device, *compiler, RHIShaderStage::Vertex,
                VirtualGeometryNative::VertexShader, "VSMain", "vs_6_0", "StreamRaster.hlsl");
            const auto ps = Native::CompileShader(*m_device, *compiler, RHIShaderStage::Pixel,
                VirtualGeometryNative::PixelShader, "PSMain", "ps_6_0", "StreamColor.hlsl");
            ASSERT_TRUE(cs && vs && ps);
            RHIDescriptorSetLayoutDesc selection;
            selection.AddBinding(0, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Compute);
            selection.AddBinding(1, RHIBindingType::StorageBuffer, RHIShaderStage::Compute);
            selection.AddBinding(2, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Compute);
            selection.AddBinding(3, RHIBindingType::StorageBuffer, RHIShaderStage::Compute);
            m_selectionLayout = m_device->CreateDescriptorSetLayout(selection);
            RHIDescriptorSetLayoutDesc view;
            view.AddBinding(0, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Vertex);
            m_viewLayout = m_device->CreateDescriptorSetLayout(view);
            ASSERT_TRUE(m_selectionLayout && m_viewLayout);
            RHIPipelineLayoutDesc layout;
            layout.setLayouts = {m_selectionLayout.Get()};
            m_selectPipelineLayout = m_device->CreatePipelineLayout(layout);
            layout.setLayouts = {m_viewLayout.Get()};
            m_rasterPipelineLayout = m_device->CreatePipelineLayout(layout);
            ASSERT_TRUE(m_selectPipelineLayout && m_rasterPipelineLayout);

            RHIComputePipelineDesc compute;
            compute.computeShader = cs.Get();
            compute.pipelineLayout = m_selectPipelineLayout.Get();
            compute.debugName = "StreamSelection";
            m_selectPipeline = m_device->CreateComputePipeline(compute);
            RHIGraphicsPipelineDesc raster;
            raster.vertexShader = vs.Get();
            raster.pixelShader = ps.Get();
            raster.pipelineLayout = m_rasterPipelineLayout.Get();
            raster.inputLayout.AddElement("POSITION", RHIFormat::RGB32_FLOAT);
            raster.rasterizerState = RHIRasterizerState::NoCull();
            raster.depthStencilState = RHIDepthStencilState::Default();
            raster.numRenderTargets = 1;
            raster.renderTargetFormats[0] = RHIFormat::RGBA8_UNORM;
            raster.depthStencilFormat = RHIFormat::D32_FLOAT;
            raster.primitiveTopology = RHIPrimitiveTopology::TriangleList;
            raster.debugName = "StreamRaster";
            m_rasterPipeline = m_device->CreateGraphicsPipeline(raster);
            ASSERT_TRUE(m_selectPipeline && m_rasterPipeline);
        }

        void AddUpload(RenderGraph& graph, RGBufferHandle vertices, RGBufferHandle indices,
                       const std::vector<Upload>& uploads, RGTextureHandle timingPredecessor)
        {
            if (uploads.empty())
                return;
            std::vector<Position> positions;
            std::vector<uint16> indexData;
            std::vector<CopyRange> copies;
            copies.reserve(uploads.size());
            for (const auto& upload : uploads)
            {
                copies.push_back({positions.size() * sizeof(Position), upload.target.vertexBase * sizeof(Position),
                                  upload.page.positions.size() * sizeof(Position), indexData.size() * sizeof(uint16),
                                  upload.target.firstIndex * sizeof(uint16), upload.page.indices.size() * sizeof(uint16)});
                positions.insert(positions.end(), upload.page.positions.begin(), upload.page.positions.end());
                indexData.insert(indexData.end(), upload.page.indices.begin(), upload.page.indices.end());
            }
            const auto stagingVertices = Native::Upload(*m_device, positions.data(), positions.size() * sizeof(Position),
                0, RHIBufferUsage::CopySrc, "StreamStagingVertices");
            const auto stagingIndices = Native::Upload(*m_device, indexData.data(), indexData.size() * sizeof(uint16),
                0, RHIBufferUsage::CopySrc, "StreamStagingIndices");
            ASSERT_TRUE(stagingVertices && stagingIndices);
            const auto srcVertices = graph.ImportBuffer(stagingVertices, RHIResourceState::CopySource);
            const auto srcIndices = graph.ImportBuffer(stagingIndices, RHIResourceState::CopySource);
            struct Data { RGBufferHandle sourceVertices, sourceIndices, vertices, indices; };
            graph.AddPass<Data>("UploadStreamPages", RenderGraphPassType::Copy,
                [&](RenderGraphBuilder& builder, Data& data)
                {
                    // The predecessor stays live through this graph. This
                    // access orders the first stream work after direct raster.
                    if (timingPredecessor.IsValid())
                        builder.Read(timingPredecessor, RHIResourceState::CopySource);
                    data.sourceVertices = builder.Read(srcVertices, RHIResourceState::CopySource);
                    data.sourceIndices = builder.Read(srcIndices, RHIResourceState::CopySource);
                    // Keep all ranges that this frame did not upload.
                    data.vertices = builder.Write(vertices, RHIResourceState::CopyDest);
                    data.indices = builder.Write(indices, RHIResourceState::CopyDest);
                },
                [this, copies = std::move(copies)](const Data& data, RenderGraphPassContext& pass)
                {
                    auto* sourceVertices = pass.GetBuffer(data.sourceVertices);
                    auto* sourceIndices = pass.GetBuffer(data.sourceIndices);
                    auto* vertexBuffer = pass.GetBuffer(data.vertices);
                    auto* indexBuffer = pass.GetBuffer(data.indices);
                    if (!sourceVertices || !sourceIndices || !vertexBuffer || !indexBuffer)
                    {
                        pass.MarkExecutionFailed("Missing stream upload buffers");
                        return;
                    }
                    auto& commands = pass.Commands();
                    if (!BeginStreamTiming(pass))
                        return;
                    for (const auto& copy : copies)
                    {
                        commands.CopyBuffer(sourceVertices, vertexBuffer, copy.vertexSource, copy.vertexTarget,
                                            copy.vertexBytes);
                        commands.CopyBuffer(sourceIndices, indexBuffer, copy.indexSource, copy.indexTarget,
                                            copy.indexBytes);
                    }
                });
        }

        void AddSelection(RenderGraph& graph, RGBufferHandle metadata, RGBufferHandle view,
                          RGBufferHandle arguments, RGBufferHandle feedback, RGTextureHandle timingPredecessor)
        {
            struct Data { RGBufferHandle metadata, view, arguments, feedback; };
            graph.AddPass<Data>("SelectStreamPages", RenderGraphPassType::Compute,
                [&](RenderGraphBuilder& builder, Data& data)
                {
                    if (timingPredecessor.IsValid())
                        builder.Read(timingPredecessor, RHIResourceState::CopySource);
                    data.metadata = builder.Read(metadata, RHIResourceState::ShaderResource, RHIShaderStage::Compute);
                    data.view = builder.Read(view, RHIResourceState::ShaderResource, RHIShaderStage::Compute);
                    const auto access = MakeRGAccessDesc(RHIResourceState::UnorderedAccess, RHIShaderStage::Compute,
                                                        RHIDiscardIntent::Discard);
                    data.arguments = builder.Write(arguments, access);
                    data.feedback = builder.Write(feedback, access);
                },
                [this](const Data& data, RenderGraphPassContext& pass)
                {
                    auto* metadataBuffer = pass.GetBuffer(data.metadata);
                    auto* viewBuffer = pass.GetBuffer(data.view);
                    auto* argumentBuffer = pass.GetBuffer(data.arguments);
                    auto* feedbackBuffer = pass.GetBuffer(data.feedback);
                    if (!metadataBuffer || !viewBuffer || !argumentBuffer || !feedbackBuffer)
                    {
                        pass.MarkExecutionFailed("Missing stream selection buffers");
                        return;
                    }
                    RHIDescriptorSetDesc desc;
                    desc.SetLayout(m_selectionLayout.Get()).BindBuffer(0, metadataBuffer).BindBuffer(1, argumentBuffer)
                        .BindBuffer(2, viewBuffer).BindBuffer(3, feedbackBuffer);
                    const auto set = m_device->CreateDescriptorSet(desc);
                    if (!RetainBindings(pass, set, m_selectionLayout, m_selectPipelineLayout, m_selectPipeline))
                        return;
                    auto& commands = pass.Commands();
                    if (!BeginStreamTiming(pass))
                        return;
                    commands.SetPipeline(m_selectPipeline.Get());
                    commands.SetDescriptorSet(0, set.Get());
                    commands.Dispatch((m_groupCount + 63) / 64, 1, 1);
                });
        }

        RasterTargets AddRaster(RenderGraph& graph, RGBufferHandle vertices, RGBufferHandle indices,
                                RGBufferHandle arguments, RGBufferHandle view, RGTextureHandle timingPredecessor,
                                bool direct, std::span<const uint32> visibleTiles)
        {
            auto colorDesc = RHITextureDesc::RenderTarget(RVX_WIDTH, RVX_HEIGHT, RHIFormat::RGBA8_UNORM);
            if (m_timestamps)
                colorDesc.usage = colorDesc.usage | RHITextureUsage::CopySrc;
            colorDesc.optimizedClearValue = RHIOptimizedClearValue::Color({0, 0, 0, 1});
            const auto color = graph.CreateTexture(colorDesc);
            auto depthDesc = RHITextureDesc::DepthStencil(RVX_WIDTH, RVX_HEIGHT, RHIFormat::D32_FLOAT);
            depthDesc.optimizedClearValue = RHIOptimizedClearValue::DepthStencil({1.0f, 0});
            depthDesc.usage = depthDesc.usage | RHITextureUsage::CopySrc;
            const auto depth = graph.CreateTexture(depthDesc);
            struct Data
            {
                RGTextureViewHandle color, depth;
                RGBufferHandle vertices, indices, arguments, view;
            };
            graph.AddPass<Data>(direct ? "RasterStreamReference" : "RasterStreamPages", RenderGraphPassType::Graphics,
                [&](RenderGraphBuilder& builder, Data& data)
                {
                    if (timingPredecessor.IsValid())
                        builder.Read(timingPredecessor, RHIResourceState::CopySource);
                    RHITextureViewDesc rtv;
                    rtv.format = RHIFormat::RGBA8_UNORM;
                    rtv.type = RHITextureViewType::RenderTarget;
                    RHITextureViewDesc dsv;
                    dsv.format = RHIFormat::D32_FLOAT;
                    dsv.type = RHITextureViewType::DepthStencil;
                    dsv.subresourceRange.aspect = RHITextureAspect::Depth;
                    data.color = builder.Write(builder.CreateTextureView(color, rtv),
                        MakeRGAccessDesc(RHIResourceState::RenderTarget, RHIShaderStage::Pixel, RHIDiscardIntent::Discard));
                    data.depth = builder.Write(builder.CreateTextureView(depth, dsv),
                        MakeRGAccessDesc(RHIResourceState::DepthWrite, RHIShaderStage::Pixel, RHIDiscardIntent::Discard));
                    data.vertices = builder.Read(vertices, RHIResourceState::VertexBuffer);
                    data.indices = builder.Read(indices, RHIResourceState::IndexBuffer);
                    if (!direct)
                        data.arguments = builder.Read(arguments, RHIResourceState::IndirectArgument);
                    data.view = builder.Read(view, RHIResourceState::ShaderResource, RHIShaderStage::Vertex);
                    builder.SetExportState(color, RHIResourceState::RenderTarget);
                    builder.SetExportState(vertices, RHIResourceState::VertexBuffer);
                    builder.SetExportState(indices, RHIResourceState::IndexBuffer);
                },
                [this, direct, visibleTiles](const Data& data, RenderGraphPassContext& pass)
                {
                    auto* rtv = pass.GetTextureView(data.color);
                    auto* dsv = pass.GetTextureView(data.depth);
                    auto* vertexBuffer = pass.GetBuffer(data.vertices);
                    auto* indexBuffer = pass.GetBuffer(data.indices);
                    auto* argumentBuffer = direct ? nullptr : pass.GetBuffer(data.arguments);
                    auto* viewBuffer = pass.GetBuffer(data.view);
                    if (!rtv || !dsv || !vertexBuffer || !indexBuffer || (!direct && !argumentBuffer) || !viewBuffer)
                    {
                        pass.MarkExecutionFailed("Missing stream raster inputs");
                        return;
                    }
                    RHIDescriptorSetDesc view;
                    view.SetLayout(m_viewLayout.Get()).BindBuffer(0, viewBuffer);
                    const auto set = m_device->CreateDescriptorSet(view);
                    if (!RetainBindings(pass, set, m_viewLayout, m_rasterPipelineLayout, m_rasterPipeline))
                        return;
                    RHIRenderPassDesc desc;
                    desc.AddColorAttachment(rtv, RHILoadOp::Clear, RHIStoreOp::Store, {0, 0, 0, 1});
                    desc.SetDepthStencil(dsv, RHILoadOp::Clear, RHIStoreOp::Store, 1.0f);
                    desc.SetRenderArea(0, 0, RVX_WIDTH, RVX_HEIGHT);
                    auto& commands = pass.Commands();
                    if (direct && !WriteTimestamp(pass, DirectStart))
                        return;
                    commands.BeginRenderPass(desc);
                    commands.SetViewport({0.0f, 0.0f, float32(RVX_WIDTH), float32(RVX_HEIGHT), 0.0f, 1.0f});
                    commands.SetScissor({0, 0, RVX_WIDTH, RVX_HEIGHT});
                    commands.SetPipeline(m_rasterPipeline.Get());
                    commands.SetDescriptorSet(0, set.Get());
                    commands.SetVertexBuffer(0, vertexBuffer);
                    commands.SetIndexBuffer(indexBuffer, direct ? RHIFormat::R32_UINT : RHIFormat::R16_UINT);
                    if (direct)
                    {
                        for (const auto tile : visibleTiles)
                        {
                            const auto& range = m_referenceTiles[tile];
                            commands.DrawIndexed(range.indexCount, 1, range.firstIndex, 0, 0);
                        }
                    }
                    else
                        commands.DrawIndexedIndirect(argumentBuffer, 0, m_groupCount, sizeof(IndirectDrawIndexedCommand));
                    commands.EndRenderPass();
                    (void)WriteTimestamp(pass, direct ? DirectEnd : StreamEnd);
                });
            return {color, depth};
        }

        void AddReadback(RenderGraph& graph, RGBufferHandle arguments, RGBufferHandle feedback,
                         RasterTargets stream, RasterTargets reference, bool readDepth, const Readback& read)
        {
            const auto argumentsOut = graph.ImportBuffer(read.arguments, RHIResourceState::CopyDest);
            const auto feedbackOut = graph.ImportBuffer(read.feedback, RHIResourceState::CopyDest);
            const bool compare = static_cast<bool>(m_timestamps);
            const auto depthOut = readDepth ? graph.ImportBuffer(read.depth, RHIResourceState::CopyDest) : RGBufferHandle{};
            const auto referenceDepthOut = compare && readDepth
                ? graph.ImportBuffer(m_referenceDepthReadback, RHIResourceState::CopyDest) : RGBufferHandle{};
            const auto timingOut = compare
                ? graph.ImportBuffer(m_timestampReadback, RHIResourceState::CopyDest) : RGBufferHandle{};
            struct Data
            {
                RGBufferHandle arguments, feedback, argumentsOut, feedbackOut, depthOut, referenceDepthOut, timingOut;
                RGTextureHandle depth, referenceDepth;
            };
            graph.AddPass<Data>("CopyStreamDiagnostics", RenderGraphPassType::Copy,
                [&](RenderGraphBuilder& builder, Data& data)
                {
                    data.arguments = builder.Read(arguments, RHIResourceState::CopySource);
                    data.feedback = builder.Read(feedback, RHIResourceState::CopySource);
                    data.argumentsOut = builder.Write(argumentsOut, RHIResourceState::CopyDest);
                    data.feedbackOut = builder.Write(feedbackOut, RHIResourceState::CopyDest);
                    builder.SetExportState(argumentsOut, RHIResourceState::CopyDest);
                    builder.SetExportState(feedbackOut, RHIResourceState::CopyDest);
                    if (compare)
                    {
                        // Resolve only once both timed raster completions
                        // are ordered before the diagnostic copy.
                        builder.Read(stream.color, RHIResourceState::CopySource);
                        builder.Read(reference.color, RHIResourceState::CopySource);
                        data.timingOut = builder.Write(timingOut, RHIResourceState::CopyDest);
                        builder.SetExportState(timingOut, RHIResourceState::CopyDest);
                    }
                    if (readDepth)
                    {
                        data.depth = builder.Read(stream.depth, RHIResourceState::CopySource);
                        data.depthOut = builder.Write(depthOut, RHIResourceState::CopyDest);
                        builder.SetExportState(depthOut, RHIResourceState::CopyDest);
                        if (compare)
                        {
                            data.referenceDepth = builder.Read(reference.depth, RHIResourceState::CopySource);
                            data.referenceDepthOut = builder.Write(referenceDepthOut, RHIResourceState::CopyDest);
                            builder.SetExportState(referenceDepthOut, RHIResourceState::CopyDest);
                        }
                    }
                },
                [this, compare, readDepth](const Data& data, RenderGraphPassContext& pass)
                {
                    auto* arguments = pass.GetBuffer(data.arguments);
                    auto* feedback = pass.GetBuffer(data.feedback);
                    auto* argumentsOut = pass.GetBuffer(data.argumentsOut);
                    auto* feedbackOut = pass.GetBuffer(data.feedbackOut);
                    if (!arguments || !feedback || !argumentsOut || !feedbackOut)
                    {
                        pass.MarkExecutionFailed("Missing stream diagnostic buffers");
                        return;
                    }
                    auto& commands = pass.Commands();
                    if (compare)
                    {
                        auto* timing = pass.GetBuffer(data.timingOut);
                        if (!timing || m_nextTimestamp != RVX_TIMESTAMP_COUNT ||
                            !commands.TryResolveQueries(m_timestamps.Get(), 0, RVX_TIMESTAMP_COUNT, timing, 0))
                        {
                            pass.MarkExecutionFailed("Incomplete stream comparison query resolve");
                            return;
                        }
                    }
                    commands.CopyBuffer(arguments, argumentsOut, 0, 0, ArgumentBytes());
                    commands.CopyBuffer(feedback, feedbackOut, 0, 0, FeedbackBytes());
                    if (readDepth)
                    {
                        auto* depth = pass.GetTexture(data.depth);
                        auto* depthOut = pass.GetBuffer(data.depthOut);
                        if (!depth || !depthOut)
                        {
                            pass.MarkExecutionFailed("Missing stream depth readback");
                            return;
                        }
                        RHIBufferTextureCopyDesc copy;
                        copy.bufferRowPitch = RVX_WIDTH * sizeof(float);
                        copy.bufferImageHeight = RVX_HEIGHT;
                        copy.textureRegion = {0, 0, RVX_WIDTH, RVX_HEIGHT};
                        commands.CopyTextureToBuffer(depth, depthOut, copy);
                        if (compare)
                        {
                            auto* referenceDepth = pass.GetTexture(data.referenceDepth);
                            auto* referenceDepthOut = pass.GetBuffer(data.referenceDepthOut);
                            if (!referenceDepth || !referenceDepthOut)
                            {
                                pass.MarkExecutionFailed("Missing stream reference depth readback");
                                return;
                            }
                            commands.CopyTextureToBuffer(referenceDepth, referenceDepthOut, copy);
                        }
                    }
                });
        }

        static bool RetainBindings(RenderGraphPassContext& pass, const RHIDescriptorSetRef& set,
                                   const RHIDescriptorSetLayoutRef& layout, const RHIPipelineLayoutRef& pipelineLayout,
                                   const RHIPipelineRef& pipeline)
        {
            if (set && layout && pipelineLayout && pipeline && set->IsReadyForBinding(layout.Get()) &&
                pass.RetainSubmissionResource(Ref<RefCounted>(layout)) &&
                pass.RetainSubmissionResource(Ref<RefCounted>(pipelineLayout)) &&
                pass.RetainSubmissionResource(Ref<RefCounted>(pipeline)) &&
                pass.RetainSubmissionResource(Ref<RefCounted>(set)))
                return true;
            pass.MarkExecutionFailed("Could not retain stream bindings through submission");
            return false;
        }

        static void CheckDiagnostics(const RHINativeValidationDiagnostics& diagnostics)
        {
            EXPECT_TRUE(diagnostics.available && diagnostics.enabled && diagnostics.readComplete);
            EXPECT_EQ(diagnostics.warningCount, 0u);
            EXPECT_EQ(diagnostics.errorCount, 0u);
            EXPECT_EQ(diagnostics.corruptionCount, 0u);
        }

        RenderContext m_context;
        IRHIDevice* m_device = nullptr;
        RHIBufferRef m_vertices;
        RHIBufferRef m_indices;
        std::array<Readback, 2> m_readbacks{};
        RHIBufferRef m_referenceVertices;
        RHIBufferRef m_referenceIndices;
        RHIBufferRef m_referenceDepthReadback;
        RHIBufferRef m_timestampReadback;
        RHIQueryPoolRef m_timestamps;
        std::vector<Range> m_referenceTiles;
        uint32 m_nextTimestamp = 0;
        bool m_directFirst = false;
        RHIDescriptorSetLayoutRef m_selectionLayout;
        RHIDescriptorSetLayoutRef m_viewLayout;
        RHIPipelineLayoutRef m_selectPipelineLayout;
        RHIPipelineLayoutRef m_rasterPipelineLayout;
        RHIPipelineRef m_selectPipeline;
        RHIPipelineRef m_rasterPipeline;
        uint32 m_groupCount = 0;
        PoolLayout m_pool{};
        uint32 m_lastTick = 0;
        uint32 m_retiredTick = 0;
        uint64 m_completion = 0;
        std::vector<Owner> m_owners;
    };
}
