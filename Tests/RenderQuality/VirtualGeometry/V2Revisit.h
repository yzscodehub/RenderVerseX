#pragma once

// Private opt-in experiment for RVXGeometryStreamingLab. Two real, fixed,
// device-local V2 slots, not a replacement for the product's V6 upload.
#include "Common/VirtualGeometryNative.h"
#include "Core/Hash/SHA256.h"
#include "Core/Job/JobSystem.h"
#include "Render/Context/FrameSynchronizer.h"
#include "Resource/Cooked/VirtualGeometryPageStream.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace RVX::Test::V2Revisit
{
    namespace fs = std::filesystem;
    namespace Native = VirtualGeometryNative;
    using Ticket = Resource::VirtualGeometryPageTicket;
    using Result = Resource::VirtualGeometryPageResult;
    using Status = Resource::VirtualGeometryPageStatus;
    using Stream = Resource::VirtualGeometryPageStream;
    using Pair = std::array<Result, 2>;
    constexpr uint32 Width = 2560, Height = 1440, Vertices = 3333, Faces = 6400;
    constexpr uint32 SlotBytes = 65536, IndexBytes = Faces * 12;
    static_assert(std::endian::native == std::endian::little && sizeof(Native::Position) == 12);
    static_assert(sizeof(Resource::VirtualGeometryPageTriangle) == 16 &&
                  offsetof(Resource::VirtualGeometryPageTriangle, indices) == 4);

    struct Options
    {
        RHIBackendType backend = RHIBackendType::None;
        fs::path input, original, damaged, shader, output;
    };
    inline Options s_options;

    inline void Check(bool ok, const char* error)
    {
        if (!ok)
            throw std::runtime_error(error);
    }

    struct Jobs
    {
        Jobs()
        {
            Check(!JobSystem::Get().IsInitialized(), "Lab must own the job system");
            JobSystem::Get().Initialize(2);
        }
        ~Jobs() { JobSystem::Get().Shutdown(); }
    };

    struct Mesh
    {
        uint32 index = 0, first = 0, material = 0;
        std::vector<Native::Position> positions;
        std::vector<uint32> indices;
        RHIBufferRef vertices, original;
    };

    struct Inputs
    {
        Hash::SHA256Digest meshDigest{}, directoryDigest{};
        std::array<float, 16> rows{};
        std::array<Mesh, 2> meshes{};

        void Read(const fs::path& filename)
        {
            std::ifstream input(filename, std::ios::binary);
            input.exceptions(std::ios::badbit | std::ios::failbit);
            const auto read = [&](auto& array)
            {
                input.read(reinterpret_cast<char*>(array.data()),
                           static_cast<std::streamsize>(array.size() * sizeof(array[0])));
            };
            std::array<char, 8> magic{};
            read(magic);
            Check(std::string_view(magic.data(), magic.size()) == "RVXV2R01", "Unexpected V2 input");
            read(meshDigest);
            read(directoryDigest);
            read(rows);
            Check(std::all_of(rows.begin(), rows.end(), [](float x) { return std::isfinite(x); }),
                  "Invalid Hero matrix");
            for (uint32 i = 0; i < 2; ++i)
            {
                std::array<uint32, 5> spec{};
                read(spec);
                Check(spec == std::array<uint32, 5>{214u-i, 290u-2u*i, 3u-i, Vertices, Faces},
                      "Wrong ridge selection");
                auto& m = meshes[i];
                m.index = spec[0];
                m.first = spec[1];
                m.material = spec[2];
                m.positions.resize(Vertices);
                m.indices.resize(Faces*3);
                read(m.positions);
                read(m.indices);
                for (const auto& p : m.positions)
                    for (const float value : p)
                        Check(std::isfinite(value), "Non-finite vertex");
                for (auto value : m.indices)
                    Check(value < Vertices, "Out-of-range source index");
            }
            Check(input.peek() == std::char_traits<char>::eof(), "Unexpected input tail");
            Check(meshes[0].positions != meshes[1].positions, "Duplicate ridge source");
        }
    };

    inline Pair ReadPair(Stream& stream, const Mesh& mesh, bool damaged)
    {
        const auto archive = stream.GetArchive();
        Check(archive && archive->GetClusterSize() == 128 &&
              archive->GetPages().size() > mesh.first+1u, "Unexpected V2 directory");
        Pair results;
        for (uint32 slot = 0; slot < 2; ++slot)
        {
            const uint32 id = mesh.first+slot;
            const auto& page = archive->GetPages()[id];
            Check(page.meshIndex == mesh.index && !page.sectionIndex && page.materialId == mesh.material &&
                  page.vertexCount == Vertices && !page.sectionFirstTriangle && page.sectionTriangleCount == Faces &&
                  page.triangleCount == (slot ? 2304u : 4096u) && page.clusterCount == (slot ? 18u : 32u),
                  "Foreign V2 page");
            auto& r = results[slot];
            r = stream.Request(id);
            Check(r.status == Status::Pending && !r.payload && r.ticket.pageIndex == id &&
                  stream.IsCurrent(r.ticket), "Expected a fresh page ticket");
        }
        Check(stream.GetStats().inFlight == 2 && results[0].ticket.generation == results[1].ticket.generation &&
              results[0].ticket.requestId != results[1].ticket.requestId, "Expected two outstanding page jobs");
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        for (int remaining = 2; remaining;)
        {
            Result done;
            if (!stream.Poll(done))
            {
                Check(std::chrono::steady_clock::now() < deadline, "Timed out waiting for V2 pages");
                std::this_thread::yield();
                continue;
            }
            const uint32 slot = done.ticket.pageIndex-mesh.first;
            Check(slot < 2 && results[slot].status == Status::Pending && done.ticket == results[slot].ticket,
                  "Stale or repeated page result");
            results[slot] = std::move(done);
            --remaining;
        }

        std::array<bool, Faces> seen{};
        for (uint32 slot = 0; slot < 2; ++slot)
        {
            const auto& r = results[slot];
            if (damaged && slot == 1)
            {
                Check(r.status == Status::Corrupt && !r.payload, "Damaged second page accepted");
                continue;
            }
            Check(r.status == Status::Ready && r.payload && stream.IsCurrent(r.ticket), "Page not ready");
            const auto& triangles = r.payload->GetTriangles();
            Check(triangles.size() == (slot ? 2304u : 4096u), "Missing decoded records");
            for (const auto& t : triangles)
            {
                Check(t.sourceTriangle < Faces && !seen[t.sourceTriangle] &&
                      std::equal(t.indices.begin(), t.indices.end(), mesh.indices.begin()+3u*t.sourceTriangle),
                      "Duplicate ordinal or non-source corners");
                seen[t.sourceTriangle] = true;
            }
        }
        Check(std::count(seen.begin(), seen.end(), true) == (damaged ? 4096 : Faces),
              "Incomplete V2 scatter");
        return results;
    }

    // Exact resource owners are held until this submission has been collected.
    struct Pending
    {
        uint32 tick = 0, slot = 0, uploads = 0;
        uint64 generation = 0, indexId = 0;
        const Mesh* mesh = nullptr;
        bool paged = false;
        GPUCompletionPoint completion{};
        Native::RasterReadbacks raster{};
        RHIBufferRef indices;
        std::array<RHIBufferRef, 2> pages{};
        std::array<Ticket, 2> owners{};
    };

    class Pool
    {
    public:
        ~Pool()
        {
            if (m_device)
                Finish();
        }

        void Start(Inputs& input)
        {
            RenderContextConfig config;
            config.backendType = s_options.backend;
            config.enableValidation = true;
            config.allowSoftwareAdapter = false;
            ASSERT_TRUE(m_context.Initialize(config));
            m_device = m_context.GetDevice();
            ASSERT_NE(m_device, nullptr);
            ASSERT_EQ(m_device->GetBackendType(), config.backendType);
            ASSERT_FALSE(IsSoftwareAdapterName(m_device->GetCapabilities().adapterName));
            m_meshes = &input.meshes;
            for (auto& mesh : input.meshes)
            {
                mesh.vertices = Native::Upload(*m_device, mesh.positions.data(), Vertices*12u, 12,
                                               RHIBufferUsage::Vertex, "RidgePositions");
                ASSERT_TRUE(mesh.vertices);
            }
            m_camera = Native::Upload(*m_device, input.rows.data(), sizeof(input.rows), 16,
                                       RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource, "RidgeHero");
            ASSERT_TRUE(m_camera);
            for (auto& page : m_pool)
            {
                RHIBufferDesc desc;
                desc.size = SlotBytes;
                desc.stride = 16;
                desc.usage = RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource |
                             RHIBufferUsage::CopyDst | RHIBufferUsage::CopySrc;
                desc.memoryType = RHIMemoryType::Default;
                desc.debugName = "RidgePhysicalPage";
                page = m_device->CreateBuffer(desc);
                ASSERT_TRUE(page && page->GetSize() == SlotBytes && page->GetResourceInstanceId().IsValid());
            }
            ASSERT_NE(m_pool[0]->GetResourceInstanceId(), m_pool[1]->GetResourceInstanceId());
            ASSERT_NO_FATAL_FAILURE(Pipelines());
            m_log.open(s_options.output/"frames.csv", std::ios::binary);
            ASSERT_TRUE(m_log);
            m_log << "tick,mesh,epoch,uploads,paged,slot,completion,lastSubmitted,pending,blocked,"
                     "pool0,pool1,page0,epoch0,request0,page1,epoch1,request1,indexId,l0Id,covered\n";
        }

        void Finish()
        {
            EXPECT_TRUE(m_context.DrainForShutdown());
            Diagnostics(m_device->GetNativeValidationDiagnostics());
            m_pending = {};
            m_pool = {};
            if (m_meshes)
                for (auto& mesh : *m_meshes)
                {
                    mesh.original.Reset();
                    mesh.vertices.Reset();
                }
            m_camera.Reset();
            m_raster.Reset();
            m_scatter.Reset();
            m_viewLayout.Reset();
            m_computeLayout.Reset();
            m_viewSet.Reset();
            m_computeSet.Reset();
            m_context.Shutdown();
            m_device = nullptr;
            Diagnostics(m_context.GetShutdownNativeValidationDiagnostics());
            if (m_log.is_open())
            {
                m_log.close();
                EXPECT_TRUE(m_log);
            }
        }

    private:
        static void Diagnostics(const RHINativeValidationDiagnostics& value)
        {
            EXPECT_TRUE(value.available && value.enabled && value.readComplete);
            EXPECT_EQ(value.warningCount, 0u);
            EXPECT_EQ(value.errorCount, 0u);
            EXPECT_EQ(value.corruptionCount, 0u);
        }

        void Pipelines()
        {
            std::ifstream input(s_options.shader, std::ios::binary);
            ASSERT_TRUE(input);
            const std::string code((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
            ASSERT_FALSE(code.empty());
            auto compiler = CreateShaderCompiler();
            ASSERT_TRUE(compiler);
            auto cs = Native::CompileShader(*m_device, *compiler, RHIShaderStage::Compute,
                                             code.c_str(), "CSMain", "cs_6_0", "V2Revisit.hlsl");
            auto vs = Native::CompileShader(*m_device, *compiler, RHIShaderStage::Vertex,
                                             Native::VertexShader, "VSMain", "vs_6_0", "V2RevisitRaster.hlsl");
            auto ps = Native::CompileShader(*m_device, *compiler, RHIShaderStage::Pixel,
                                             Native::PixelShader, "PSMain", "ps_6_0", "V2RevisitColor.hlsl");
            ASSERT_TRUE(cs && vs && ps);
            RHIDescriptorSetLayoutDesc compute;
            compute.AddBinding(0, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Compute);
            compute.AddBinding(1, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Compute);
            compute.AddBinding(2, RHIBindingType::StorageBuffer, RHIShaderStage::Compute);
            m_computeSet = m_device->CreateDescriptorSetLayout(compute);
            RHIDescriptorSetLayoutDesc view;
            view.AddBinding(0, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Vertex);
            m_viewSet = m_device->CreateDescriptorSetLayout(view);
            ASSERT_TRUE(m_computeSet && m_viewSet);
            RHIPipelineLayoutDesc layout;
            layout.setLayouts = {m_computeSet.Get()};
            m_computeLayout = m_device->CreatePipelineLayout(layout);
            layout.setLayouts = {m_viewSet.Get()};
            m_viewLayout = m_device->CreatePipelineLayout(layout);
            ASSERT_TRUE(m_computeLayout && m_viewLayout);
            RHIComputePipelineDesc scatter;
            scatter.pipelineLayout = m_computeLayout.Get();
            scatter.computeShader = cs.Get();
            scatter.debugName = "V2RevisitScatter";
            m_scatter = m_device->CreateComputePipeline(scatter);
            RHIGraphicsPipelineDesc graphics;
            graphics.vertexShader = vs.Get();
            graphics.pixelShader = ps.Get();
            graphics.pipelineLayout = m_viewLayout.Get();
            graphics.inputLayout.AddElement("POSITION", RHIFormat::RGB32_FLOAT);
            graphics.rasterizerState = RHIRasterizerState::NoCull();
            graphics.depthStencilState = RHIDepthStencilState::Default();
            graphics.numRenderTargets = 1;
            graphics.renderTargetFormats[0] = RHIFormat::RGBA8_UNORM;
            graphics.depthStencilFormat = RHIFormat::D32_FLOAT;
            graphics.primitiveTopology = RHIPrimitiveTopology::TriangleList;
            graphics.debugName = "V2RevisitDraw";
            m_raster = m_device->CreateGraphicsPipeline(graphics);
            ASSERT_TRUE(m_scatter && m_raster);
        }

        struct Copy
        {
            RGBufferHandle from, to;
        };

        void Transfer(RenderGraph& graph, RGBufferHandle from, RGBufferHandle to, uint64 bytes,
                      const char* label, bool exporting = false, uint64* sourceId = nullptr)
        {
            graph.AddPass<Copy>(label, RenderGraphPassType::Copy, RenderGraphQueueAffinity::Graphics,
                [=](RenderGraphBuilder& builder, Copy& data)
                {
                    data.from = builder.Read(from, RHIResourceState::CopySource);
                    data.to = builder.Write(to, RHIResourceState::CopyDest, RHIDiscardIntent::Discard);
                    if (exporting)
                        builder.SetExportState(data.to, RHIResourceState::CopyDest);
                },
                [bytes, sourceId](const Copy& data, RenderGraphPassContext& pass)
                {
                    auto* src = pass.GetBuffer(data.from);
                    auto* dst = pass.GetBuffer(data.to);
                    if (!src || !dst || src->GetSize() != bytes || dst->GetSize() != bytes ||
                        !src->GetResourceInstanceId().IsValid() || src == dst)
                    {
                        pass.MarkExecutionFailed("Wrong V2 transfer buffer");
                        return;
                    }
                    if (sourceId)
                        *sourceId = src->GetResourceInstanceId().value;
                    pass.Commands().CopyBuffer(src, dst, 0, 0, bytes);
                });
        }

        void Stage(RenderGraph& graph, RGBufferHandle target, const void* data, uint64 bytes, const char* label)
        {
            const auto upload = Native::Upload(*m_device, data, bytes, 4, RHIBufferUsage::CopySrc, label);
            ASSERT_TRUE(upload);
            Transfer(graph, graph.ImportBuffer(upload, RHIResourceState::CopySource), target, bytes, label);
        }

        static constexpr uint32 ScatterBytes = IndexBytes + Faces*4u;

        void Scatter(RenderGraph& graph, const std::array<RGBufferHandle, 2>& slots, RGBufferHandle& selected)
        {
            RHIBufferDesc desc;
            desc.size = ScatterBytes;
            desc.stride = sizeof(uint32);
            desc.memoryType = RHIMemoryType::Default;
            desc.usage = RHIBufferUsage::Structured | RHIBufferUsage::UnorderedAccess | RHIBufferUsage::Index |
                         RHIBufferUsage::CopyDst | RHIBufferUsage::CopySrc;
            desc.debugName = "RevisitR32AndProvenance";
            selected = graph.CreateBuffer(desc, RenderWorkClass::Geometry);
            ASSERT_TRUE(selected.IsValid());
            // A failed dispatch or a missing face must not inherit a valid result.
            const std::vector<uint32> clear(ScatterBytes / 4, 0u);
            ASSERT_NO_FATAL_FAILURE(Stage(graph, selected, clear.data(), ScatterBytes, "ResetV2Scatter"));
            struct Data { RGBufferHandle a, b, output; };
            graph.AddPass<Data>("ScatterV2ToSource", RenderGraphPassType::Compute,
                RenderGraphQueueAffinity::Graphics,
                [slots, selected](RenderGraphBuilder& builder, Data& data)
                {
                    data.a = builder.Read(slots[0], RHIResourceState::ShaderResource, RHIShaderStage::Compute);
                    data.b = builder.Read(slots[1], RHIResourceState::ShaderResource, RHIShaderStage::Compute);
                    data.output = builder.Write(selected, MakeRGAccessDesc(RHIResourceState::UnorderedAccess,
                                                                            RHIShaderStage::Compute));
                },
                [this](const Data& data, RenderGraphPassContext& pass)
                {
                    auto* a = pass.GetBuffer(data.a);
                    auto* b = pass.GetBuffer(data.b);
                    auto* target = pass.GetBuffer(data.output);
                    if (a != m_pool[0].Get() || b != m_pool[1].Get() || !target || target->GetSize() != ScatterBytes)
                    {
                        pass.MarkExecutionFailed("V2 pool identity changed");
                        return;
                    }
                    RHIDescriptorSetDesc set;
                    set.SetLayout(m_computeSet.Get()).BindBuffer(0, a).BindBuffer(1, b).BindBuffer(2, target);
                    const auto bindings = m_device->CreateDescriptorSet(set);
                    if (!bindings || !bindings->IsReadyForBinding(m_computeSet.Get()) ||
                        !pass.RetainSubmissionResource(Ref<RefCounted>(bindings)) ||
                        !pass.RetainSubmissionResource(Ref<RefCounted>(m_scatter)))
                    {
                        pass.MarkExecutionFailed("V2 compute bindings unavailable");
                        return;
                    }
                    pass.Commands().SetPipeline(m_scatter.Get());
                    pass.Commands().SetDescriptorSet(0, bindings.Get());
                    pass.Commands().Dispatch(Faces/64u, 1, 1);
                });
        }

        void Define(RenderGraph& graph, Mesh& mesh, const Pair& pair, Pending& read)
        {
            std::array<RGBufferHandle, 2> slots{};
            for (uint32 i = 0; i < 2; ++i)
            {
                const bool writing = (read.uploads & (1u << i)) != 0;
                if (!writing && !m_owners[i].generation)
                    continue;
                slots[i] = graph.ImportBuffer(m_pool[i], m_owners[i].generation ?
                    RHIResourceState::CopySource : RHIResourceState::Common);
                if (writing)
                {
                    const auto& r = pair[i];
                    ASSERT_TRUE(r.status == Status::Ready && r.payload &&
                                r.ticket.generation == read.generation && r.ticket.pageIndex == mesh.first+i);
                    const auto& triangles = r.payload->GetTriangles();
                    const size_t length = triangles.size()*sizeof(triangles[0]);
                    ASSERT_LE(length, SlotBytes);
                    std::vector<uint8> padded(SlotBytes, 0);
                    std::memcpy(padded.data(), triangles.data(), length);
                    ASSERT_NO_FATAL_FAILURE(Stage(graph, slots[i], padded.data(), SlotBytes,
                                                  i ? "ReplaceV2Slot1" : "ReplaceV2Slot0"));
                    read.owners[i] = r.ticket;
                }
                graph.SetExportState(slots[i], RHIResourceState::CopySource);
            }

            read.paged = read.generation != 0;
            for (uint32 i = 0; i < 2; ++i)
                read.paged &= read.owners[i].generation == read.generation &&
                              read.owners[i].pageIndex == mesh.first+i && read.owners[i].requestId != 0;
            RGBufferHandle selected;
            if (read.paged)
            {
                ASSERT_TRUE(mesh.original);
                ASSERT_NO_FATAL_FAILURE(Scatter(graph, slots, selected));
            }
            else
            {
                const bool first = !mesh.original;
                if (first)
                {
                    RHIBufferDesc ib;
                    ib.size = IndexBytes;
                    ib.stride = sizeof(uint32);
                    ib.usage = RHIBufferUsage::Index | RHIBufferUsage::CopyDst | RHIBufferUsage::CopySrc;
                    ib.memoryType = RHIMemoryType::Default;
                    ib.debugName = "RetainedLinearL0";
                    mesh.original = m_device->CreateBuffer(ib);
                    ASSERT_TRUE(mesh.original && mesh.original->GetResourceInstanceId().IsValid());
                }
                selected = graph.ImportBuffer(mesh.original, first ? RHIResourceState::Common :
                                                                     RHIResourceState::CopySource);
                if (first)
                {
                    ASSERT_NO_FATAL_FAILURE(Stage(graph, selected, mesh.indices.data(), IndexBytes, "UploadRealL0"));
                }
                graph.SetExportState(selected, RHIResourceState::CopySource);
            }

            read.raster.depth = Native::Readback(*m_device, Width*Height*4, "RidgeDepth");
            read.raster.color = Native::Readback(*m_device, Width*Height*4, "RidgeColor");
            ASSERT_TRUE(read.raster.depth && read.raster.color);
            const auto vertices = graph.ImportBuffer(mesh.vertices, RHIResourceState::VertexBuffer);
            const auto camera = graph.ImportBuffer(m_camera, RHIResourceState::ShaderResource);
            Native::AddRasterComparisonPasses(graph, vertices, selected, {}, *m_raster.Get(), read.raster,
                false, {Width, Height, 1, Faces*3, false}, camera, *m_device, *m_viewSet.Get(), {});
            const auto bytes = read.paged ? ScatterBytes : IndexBytes;
            read.indices = Native::Readback(*m_device, bytes, "BoundRidgeIndices");
            ASSERT_TRUE(read.indices);
            Transfer(graph, selected, graph.ImportBuffer(read.indices, RHIResourceState::CopyDest),
                     bytes, "ReadV2BoundIndex", true, &read.indexId);
            for (uint32 i = 0; i < 2; ++i)
            {
                if (!slots[i].IsValid())
                    continue;
                read.pages[i] = Native::Readback(*m_device, SlotBytes, "PhysicalSlotReadback");
                ASSERT_TRUE(read.pages[i]);
                Transfer(graph, slots[i], graph.ImportBuffer(read.pages[i], RHIResourceState::CopyDest),
                         SlotBytes, i ? "ReadV2Slot1" : "ReadV2Slot0", true);
            }
        }

        bool CanReplace() const noexcept
        {
            return std::none_of(m_pending.begin(), m_pending.end(), [](const Pending& p) { return p.tick != 0; });
        }

        bool AdmitWrite(const Mesh& mesh, const Pair& pair, uint32 uploads) const
        {
            if (!uploads)
                return true;
            Check(uploads < 4, "Invalid V2 slot mask");
            for (uint32 i = 0; i < 2; ++i)
                if (uploads & (1u << i))
                    Check(pair[i].status == Status::Ready && pair[i].payload &&
                          pair[i].ticket.pageIndex == mesh.first+i, "Not a valid replacement");
            return CanReplace();
        }

        template<class T>
        static void Save(const fs::path& path, const std::vector<T>& values, size_t offset = 0)
        {
            ASSERT_LT(offset, values.size());
            std::ofstream file(path, std::ios::binary);
            ASSERT_TRUE(file);
            file.write(reinterpret_cast<const char*>(values.data()+offset),
                       static_cast<std::streamsize>((values.size()-offset)*sizeof(T)));
            file.close();
            ASSERT_TRUE(file);
        }

    public:
        void Submit(uint32 tick, Mesh& mesh, uint64 generation, const Pair& pair, uint32 uploads)
        {
            ASSERT_EQ(tick, m_lastSubmitted+1);
            ASSERT_TRUE(AdmitWrite(mesh, pair, uploads)) << "Outstanding physical page lease";
            const auto slot = m_context.GetFrameIndex();
            ASSERT_LT(slot, m_pending.size());
            auto& read = m_pending[slot];
            ASSERT_EQ(read.tick, 0u);
            read.tick = tick;
            read.slot = slot;
            read.generation = generation;
            read.mesh = &mesh;
            read.uploads = uploads;
            read.owners = m_owners;

            RenderGraph graph;
            RenderGraphValidationAccess::SetDevice(graph, m_device);
            ASSERT_NO_FATAL_FAILURE(Define(graph, mesh, pair, read));
            RenderGraphCompileOptions options;
            options.queuePolicy = RGQueuePolicy::GraphicsOnly;
            options.hasCapabilitySnapshot = true;
            options.capabilities = m_device->GetCapabilities();
            RenderGraphValidationAccess::Compile(graph, options);
            ASSERT_TRUE(graph.GetCompileStats().compileValid);
            ASSERT_TRUE(m_context.BeginFrame());
            bool recording = true;
            try
            {
                Check(slot == m_context.GetFrameIndex(), "Wrong graphics slot");
                RenderGraphValidationAccess::Execute(graph, *m_context.GetGraphicsContext());
                const auto passes = graph.GetRecordedPassCount();
                bool sawDraw = false, sawOutput = false, sawScatter = false;
                for (size_t i = 0; i < passes; ++i)
                {
                    const auto name = graph.GetRecordedPassName(i);
                    Check(graph.DidPassSucceed(i, name), "Failed V2 graph pass");
                    sawDraw |= name == "DrawVirtualGeometryDirect";
                    sawOutput |= name == "CopyVirtualGeometryDirect";
                    sawScatter |= name == "ScatterV2ToSource";
                }
                Check(sawDraw && sawOutput && sawScatter == read.paged && read.indexId &&
                      (read.indexId != mesh.original->GetResourceInstanceId().value) == read.paged,
                      "Incomplete or misrouted V2 recording");
                Check(m_context.AdoptRenderGraphExecution(RenderGraphValidationAccess::TakeExecution(graph)),
                      "V2 graph adoption failed");
                recording = false;
            }
            catch (...)
            {
                if (recording)
                    EXPECT_TRUE(m_context.AbortFrame());
                RenderGraphValidationAccess::Reset(graph);
                throw;
            }
            RenderGraphValidationAccess::Reset(graph);
            read.completion = m_context.EndFrame();
            ASSERT_EQ(read.completion.domain, GPUQueueDomain::Graphics);
            ASSERT_GT(read.completion.value, m_completion);
            m_completion = read.completion.value;
            m_owners = read.owners;
            m_lastSubmitted = tick;
            ASSERT_EQ(m_context.Present(), RHIPresentResult::NotPresented);
        }

        void Collect(uint32 tick)
        {
            ASSERT_EQ(tick, m_retired+1);
            auto& r = m_pending[m_pending[0].tick == tick ? 0u : 1u];
            ASSERT_EQ(r.tick, tick);
            auto* sync = m_context.GetFrameSynchronizer();
            ASSERT_NE(sync, nullptr);
            const auto point = sync->GetFrameCompletionPoint(r.slot);
            ASSERT_EQ(point.domain, GPUQueueDomain::Graphics);
            ASSERT_EQ(point.value, r.completion.value);
            ASSERT_TRUE(sync->WaitForFrame(r.slot));
            ASSERT_TRUE(sync->IsFrameComplete(r.slot));
            const auto stem = s_options.output / std::to_string(tick);
            std::vector<uint32> indices(r.paged ? ScatterBytes/4 : IndexBytes/4);
            ASSERT_NO_FATAL_FAILURE(Native::ReadBytes(r.indices, indices));
            ASSERT_TRUE(std::equal(r.mesh->indices.begin(), r.mesh->indices.end(), indices.begin()));
            if (r.paged)
                ASSERT_NO_FATAL_FAILURE(Save(stem.string()+".writers", indices, Faces*3u));
            indices.resize(Faces*3u);
            ASSERT_NO_FATAL_FAILURE(Save(stem.string()+".r32", indices));
            for (uint32 i = 0; i < 2; ++i)
            {
                if (!r.pages[i])
                    continue;
                std::vector<uint8> raw(SlotBytes);
                ASSERT_NO_FATAL_FAILURE(Native::ReadBytes(r.pages[i], raw));
                ASSERT_NO_FATAL_FAILURE(Save(stem.string()+"."+std::to_string(i)+".page", raw));
            }
            std::vector<float> depth(Width*Height);
            ASSERT_NO_FATAL_FAILURE(Native::ReadBytes(r.raster.depth, depth));
            uint32 covered = 0;
            for (float d : depth)
            {
                if (!std::isfinite(d) || d < 0.f || d > 1.f)
                    FAIL() << "Invalid D32 at tick " << tick;
                covered += d < 1.f ? 1u : 0u;
            }
            ASSERT_GT(covered, 0u);
            ASSERT_NO_FATAL_FAILURE(Save(stem.string()+".d32", depth));
            const uint32 pending = m_lastSubmitted-m_retired;
            const auto& a = r.owners[0];
            const auto& b = r.owners[1];
            const bool blocked = !CanReplace();
            ASSERT_TRUE(blocked);
            m_log << tick << ',' << r.mesh->index << ',' << r.generation << ',' << r.uploads << ','
                  << r.paged << ',' << r.slot << ',' << point.value << ',' << m_lastSubmitted << ','
                  << pending << ',' << blocked << ',' << m_pool[0]->GetResourceInstanceId().value << ','
                  << m_pool[1]->GetResourceInstanceId().value << ',' << a.pageIndex << ',' << a.generation << ','
                  << a.requestId << ',' << b.pageIndex << ',' << b.generation << ',' << b.requestId << ','
                  << r.indexId << ',' << r.mesh->original->GetResourceInstanceId().value << ',' << covered << '\n';
            ASSERT_TRUE(m_log);
            r = {};
            m_retired = tick;
            ASSERT_EQ(CanReplace(), m_retired == m_lastSubmitted);
        }

        void Frame(uint32 tick, Mesh& mesh, uint64 generation, const Pair& pair, uint32 uploads)
        {
            ASSERT_NO_FATAL_FAILURE(Submit(tick, mesh, generation, pair, uploads));
            ASSERT_NO_FATAL_FAILURE(Collect(tick));
        }

        void Paired(Mesh& mesh, uint64 generation, const Pair& pair,
                    Stream& stream, Mesh& other, Pair& incoming)
        {
            ASSERT_NO_FATAL_FAILURE(Submit(3, mesh, generation, pair, 2));
            ASSERT_NO_FATAL_FAILURE(Submit(4, mesh, generation, pair, 0));
            ASSERT_EQ(m_pending[0].owners, m_pending[1].owners);
            ASSERT_NE(m_pending[0].indexId, m_pending[1].indexId);
            // The next source is actually read while two submitted frames
            // hold A. CPU eviction cannot authorize a device overwrite.
            incoming = ReadPair(stream, other, false);
            ASSERT_FALSE(stream.IsCurrent(pair[0].ticket));
            ASSERT_FALSE(stream.IsCurrent(pair[1].ticket));
            ASSERT_TRUE(pair[0].payload && pair[1].payload);
            std::ofstream attempts(s_options.output/"leases.csv", std::ios::binary);
            attempts << "submitted,collected,nextMesh,request0,request1,admitted\n";
            for (uint32 completed = 2; completed <= 4; ++completed)
            {
                const bool admitted = AdmitWrite(other, incoming, 1);
                attempts << m_lastSubmitted << ',' << m_retired << ',' << other.index << ','
                         << incoming[0].ticket.requestId << ',' << incoming[1].ticket.requestId << ','
                         << admitted << '\n';
                ASSERT_EQ(m_retired, completed);
                ASSERT_EQ(admitted, completed == 4);
                if (completed != 4)
                    ASSERT_NO_FATAL_FAILURE(Collect(completed+1));
            }
            attempts.close();
            ASSERT_TRUE(attempts);
        }

    private:
        RenderContext m_context;
        IRHIDevice* m_device = nullptr;
        std::array<Mesh, 2>* m_meshes = nullptr;
        RHIBufferRef m_camera;
        std::array<RHIBufferRef, 2> m_pool{};
        std::array<Ticket, 2> m_owners{};
        std::array<Pending, 2> m_pending{};
        RHIDescriptorSetLayoutRef m_computeSet, m_viewSet;
        RHIPipelineLayoutRef m_computeLayout, m_viewLayout;
        RHIPipelineRef m_scatter, m_raster;
        uint64 m_completion = 0;
        uint32 m_lastSubmitted = 0, m_retired = 0;
        std::ofstream m_log;
    };

    TEST(PhysicalV2Revisit, TwoRidgesColdHeldEvictedQuarantinedAndRestored)
    {
        ASSERT_TRUE(fs::create_directory(s_options.output));
        Inputs input;
        input.Read(s_options.input);
        auto& a = input.meshes[0];
        auto& b = input.meshes[1];
        Jobs jobs;
        ASSERT_GE(JobSystem::Get().GetWorkerCount(), 1u);
        auto budget = std::make_shared<RenderWorkBudget>(
            RenderWorkBudgetLimits{.io = SlotBytes*2u, .decoded = SlotBytes*5u});
        Stream stream(budget, 2, 2);
        std::ofstream io(s_options.output/"io.csv", std::ios::binary);
        ASSERT_TRUE(io);
        io << "tick,epoch,submitted,hits,published,evicted,corrupt,unavailable,cancelled,stale,inFlight,resident\n";
        const auto observe = [&](uint32 tick, uint64 epoch)
        {
            const auto s = stream.GetStats();
            io << tick << ',' << epoch << ',' << s.submitted << ',' << s.hits << ',' << s.published << ','
               << s.evicted << ',' << s.corrupt << ',' << s.unavailable << ',' << s.cancelled << ','
               << s.stale << ',' << s.inFlight << ',' << s.residentPages << '\n';
        };
        std::string error;
        ASSERT_TRUE(stream.Open(s_options.original, input.meshDigest, input.directoryDigest, error)) << error;
        Pool pool;
        ASSERT_NO_FATAL_FAILURE(pool.Start(input));
        ASSERT_NO_FATAL_FAILURE(pool.Frame(1, a, 0, {}, 0));
        Ticket original;
        {
            auto pair = ReadPair(stream, a, false);
            original = pair[0].ticket;
            observe(2, original.generation);
            ASSERT_NO_FATAL_FAILURE(pool.Frame(2, a, original.generation, pair, 1));
            for (uint32 i = 0; i < 2; ++i)
            {
                const auto hit = stream.Request(a.first+i);
                ASSERT_TRUE(hit.status == Status::Ready && hit.payload == pair[i].payload &&
                            hit.ticket == pair[i].ticket);
            }
            observe(4, original.generation);
            Pair incoming;
            ASSERT_NO_FATAL_FAILURE(pool.Paired(a, original.generation, pair, stream, b, incoming));
            pair = {};
            ASSERT_EQ(incoming[0].ticket.generation, original.generation);
            ASSERT_FALSE(stream.IsCurrent(original));
            observe(5, original.generation);
            ASSERT_NO_FATAL_FAILURE(pool.Frame(5, b, original.generation, incoming, 1));
            ASSERT_NO_FATAL_FAILURE(pool.Frame(6, b, original.generation, incoming, 2));
        }

        // No CPU or device slot belongs to A at the start of its return visit.
        ASSERT_NO_FATAL_FAILURE(pool.Frame(7, a, original.generation, {}, 0));
        Ticket revisit;
        {
            const auto pair = ReadPair(stream, a, false);
            revisit = pair[0].ticket;
            ASSERT_EQ(original.generation, revisit.generation);
            ASSERT_NE(original.requestId, revisit.requestId);
            observe(8, revisit.generation);
            ASSERT_NO_FATAL_FAILURE(pool.Frame(8, a, revisit.generation, pair, 1));
            ASSERT_NO_FATAL_FAILURE(pool.Frame(9, a, revisit.generation, pair, 2));
        }

        ASSERT_TRUE(stream.Open(s_options.damaged, input.meshDigest, input.directoryDigest, error)) << error;
        ASSERT_FALSE(stream.IsCurrent(revisit));
        Ticket good;
        {
            const auto pair = ReadPair(stream, a, true);
            good = pair[0].ticket;
            ASSERT_NE(good.generation, revisit.generation);
            observe(10, good.generation);
            // Slot one still physically contains the correct *old* A data.
            // It must never satisfy the new generation's damaged page.
            ASSERT_NO_FATAL_FAILURE(pool.Frame(10, a, good.generation, pair, 1));
            const auto submitted = stream.GetStats().submitted;
            const auto denied = stream.Request(a.first+1);
            ASSERT_TRUE(denied.status == Status::Corrupt && !denied.payload && !denied.ticket.requestId);
            ASSERT_EQ(stream.GetStats().submitted, submitted);
            ASSERT_TRUE(stream.IsCurrent(good));
            observe(11, good.generation);
            ASSERT_NO_FATAL_FAILURE(pool.Frame(11, a, good.generation, {}, 0));
        }
        ASSERT_TRUE(stream.Open(s_options.original, input.meshDigest, input.directoryDigest, error)) << error;
        ASSERT_FALSE(stream.IsCurrent(good));
        {
            const auto pair = ReadPair(stream, a, false);
            const auto epoch = pair[0].ticket.generation;
            ASSERT_NE(epoch, good.generation);
            ASSERT_NE(epoch, original.generation);
            observe(12, epoch);
            ASSERT_NO_FATAL_FAILURE(pool.Frame(12, a, epoch, pair, 3));
        }
        stream.Stop();
        ASSERT_EQ(budget->GetSnapshot().activeLeases, 0u);
        ASSERT_EQ(budget->GetSnapshot().used, RenderWorkBytes{});
        io.close();
        ASSERT_TRUE(io);
        pool.Finish();
        ASSERT_FALSE(::testing::Test::HasFailure());
        std::cout << "RVX_V2_REVISIT_DONE backend="
                  << (s_options.backend == RHIBackendType::DX12 ? "dx12" : "vulkan")
                  << " frames=12 physicalSlots=2 bytesPerSlot=" << SlotBytes
                  << " graphicsOnly=1 headless=1 finalLeases=" << budget->GetSnapshot().activeLeases
                  << " validationClean=1" << std::endl;
    }

    inline int Run(int argc, char** argv)
    {
        if (argc != 8 || std::string_view(argv[1]) != "--v2-revisit" ||
            (std::string_view(argv[2]) != "dx12" && std::string_view(argv[2]) != "vulkan"))
        {
            std::cerr << "Usage: RVXGeometryStreamingLab --v2-revisit <dx12|vulkan> "
                         "<models.bin> <geometry.rvpages> <damaged.rvpages> <V2Revisit.hlsl> <fresh-directory>\n";
            return 2;
        }
        s_options = {std::string_view(argv[2]) == "dx12" ? RHIBackendType::DX12 : RHIBackendType::Vulkan,
                     argv[3], argv[4], argv[5], argv[6], argv[7]};
        int count = 1;
        char* args[] = {argv[0], nullptr};
        ::testing::InitGoogleTest(&count, args);
        GTEST_FLAG_SET(filter, "PhysicalV2Revisit.TwoRidgesColdHeldEvictedQuarantinedAndRestored");
        const int result = RUN_ALL_TESTS();
        const auto* tests = ::testing::UnitTest::GetInstance();
        return tests->successful_test_count() == 1 && tests->skipped_test_count() == 0 ? result : 1;
    }
}
