#pragma once

#include "Geometry.h"
#include "Raster.h"
#include "Trace.h"

#include "Geometry/Asset/Mesh.h"
#include "Geometry/Asset/VertexAttribute.h"
#include "Resource/Cooked/VirtualGeometryPageCache.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>
#include <fstream>
#include <iostream>
#include <limits>
#include <numeric>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace RVX::Test::Proxy16
{
    namespace Input
    {
        using RockProxy::Detail::Require;

        // Independent asset bindings from the accepted 128-triangle cook.
        inline constexpr std::string_view RVX_MESH =
            "d26acb330b34e52aa8b5205dedfbf959070e4f9ee52333cacafc53d0323b93c6";
        inline constexpr std::string_view RVX_DIRECTORY =
            "dec27ee059b4b06a2b2345b235b745c97cf4839555a73cdf190adb3800389a06";

        inline Hash::SHA256Digest DirectoryDigest()
        {
            std::string_view text = RVX_DIRECTORY;
            Hash::SHA256Digest result{};
            for (auto& byte : result)
            {
                const auto parsed = std::from_chars(text.data(), text.data() + 2, byte, 16);
                Require(parsed.ec == std::errc{} && parsed.ptr == text.data() + 2, "Invalid directory binding");
                text.remove_prefix(2);
            }
            return result;
        }

        struct Receipt
        {
            uint32 requested = 0;
            uint32 validated = 0;
            uint64 peakPayload = 0;
            uint32 failedPage = (std::numeric_limits<uint32>::max)();
            std::string fallback;
        };

        inline Block Remap(const Mesh& mesh, uint32 meshIndex, uint32 part,
                           std::vector<uint32> ordinals, bool narrow)
        {
            const auto* pos = mesh.GetAttribute(VertexBufferNames::Position);
            Require(pos && pos->GetVertexCount() == mesh.GetVertexCount() &&
                    pos->GetComponents() == 3 && pos->GetType() == AttributeType::Float &&
                    !pos->IsNormalized() && pos->GetData() && !ordinals.empty(), "Missing full-precision proxy data");
            const auto* source = static_cast<const float*>(pos->GetData());
            const auto indices = mesh.GetIndices32();
            constexpr uint32 none = (std::numeric_limits<uint32>::max)();
            std::vector<uint32> local(mesh.GetVertexCount(), none);
            Block block;
            block.mesh = meshIndex;
            block.part = part;
            block.sourceTriangles = std::move(ordinals);
            block.indices.reserve(block.sourceTriangles.size() * 3);
            for (const uint32 tri : block.sourceTriangles)
            {
                Require(tri < indices.size() / 3, "Unbound proxy triangle");
                for (uint32 j = 0; j < 3; ++j)
                {
                    const uint32 vertex = indices[3 * tri + j];
                    Require(vertex < local.size(), "Invalid proxy vertex");
                    local[vertex] = 0;
                    block.indices.push_back(vertex);
                }
            }
            // Preserve the relative source order for vertices in each block.
            for (size_t i = 0; i < local.size(); ++i)
            {
                if (local[i] == none)
                    continue;
                Require(!narrow || block.positions.size() < 65536, "Local index exceeds UInt16");
                local[i] = static_cast<uint32>(block.positions.size());
                const float* p = source + 3 * i;
                Require(RockProxy::Detail::IsFinite({p, 3}), "Nonfinite proxy vertex");
                block.positions.push_back({p[0], p[1], p[2]});
            }
            for (auto& vertex : block.indices)
            {
                const uint32 index = local[vertex];
                Require(index < block.positions.size() &&
                        !std::memcmp(source + 3 * vertex, block.positions[index].data(), sizeof(Position)),
                        "Proxy remap changed a vertex");
                vertex = index;
            }
            return block;
        }

        using Meshes = std::span<const Resource::CookedMeshRecord>;

        inline std::vector<Block> Original(Meshes meshes)
        {
            std::vector<Block> result;
            for (uint32 index : RockProxy::Detail::RVX_MESH_IDS)
            {
                const auto& mesh = *meshes[index].lodMeshes.front();
                std::vector<uint32> ordinals(mesh.GetIndexCount() / 3);
                std::iota(ordinals.begin(), ordinals.end(), 0u);
                result.push_back(Remap(mesh, index, 0, std::move(ordinals), false));
            }
            return result;
        }

        inline std::vector<Block> Partition(Meshes meshes, const Hash::SHA256Digest& source,
                                            const std::filesystem::path& path, bool narrow, bool ordered, Receipt& io)
        {
            using Status = Resource::VirtualGeometryPageReadStatus;
            std::string error;
            auto cache = Resource::VirtualGeometryPageCache::Open(path, source, DirectoryDigest(), 12, error);
            if (!cache)
            {
                io.fallback = "archive";
                return {};
            }
            const auto& archive = cache->GetArchive();
            const auto pages = archive.GetPages();
            Require(archive.GetClusterSize() == 128 && pages.size() == 757, "Wrong proxy page directory");
            std::vector<Block> result;
            for (uint32 index : RockProxy::Detail::RVX_MESH_IDS)
            {
                const auto& mesh = *meshes[index].lodMeshes.front();
                const auto indices = mesh.GetIndices32();
                std::vector<bool> seen(indices.size() / 3);
                std::vector<uint32> ordinals;
                uint32 part = 0, count = 0;
                for (uint32 id = 0; id < pages.size(); ++id)
                {
                    const auto& page = pages[id];
                    if (page.meshIndex != index)
                        continue;
                    Require(page.sectionIndex == 0 && page.materialId == mesh.GetSubMeshes().front().materialId &&
                            page.vertexCount == mesh.GetVertexCount() && page.sectionFirstTriangle == 0 &&
                            page.sectionTriangleCount == seen.size(), "Unexpected proxy section");
                    std::span<const Resource::VirtualGeometryPageTriangle> decoded;
                    ++io.requested;
                    const auto status = cache->Acquire(id, decoded, error);
                    if (status != Status::Ready)
                    {
                        Require(decoded.empty() && (status == Status::Corrupt || status == Status::Unavailable),
                                "Invalid proxy page request");
                        io.failedPage = id;
                        io.fallback = status == Status::Corrupt ? "corrupt" : "unavailable";
                        return {}; // Never expose blocks built from an incomplete asset.
                    }
                    ++io.validated;
                    io.peakPayload = (std::max)(io.peakPayload, cache->GetResidentPayloadBytes());
                    Require(decoded.size() == page.triangleCount && io.peakPayload <= 12u * 65536u,
                            "Invalid proxy page residency");
                    for (const auto& t : decoded)
                    {
                        Require(t.sourceTriangle < seen.size() && !seen[t.sourceTriangle] &&
                                std::equal(t.indices.begin(), t.indices.end(), indices.begin() + 3 * t.sourceTriangle),
                                "Unbound ordinal or reordered triangle corners");
                        seen[t.sourceTriangle] = true;
                        ordinals.push_back(t.sourceTriangle);
                    }
                    if (++count == 20 && index == 211)
                    {
                        if (ordered)
                            std::sort(ordinals.begin(), ordinals.end());
                        result.push_back(Remap(mesh, index, part++, std::move(ordinals), narrow));
                        ordinals.clear();
                    }
                }
                Require(count == (index == 211 ? 38u : 5u) && std::find(seen.begin(), seen.end(), false) == seen.end(),
                        "Incomplete proxy coverage");
                if (ordered)
                    std::sort(ordinals.begin(), ordinals.end());
                result.push_back(Remap(mesh, index, part, std::move(ordinals), narrow));
            }
            Require(result.size() == 3 && io.validated == 43, "Missing proxy block");
            return result;
        }
    }

    namespace Transfer
    {
        struct Item
        {
            RGBufferHandle source;
            RGBufferHandle target;
            uint64 bytes = 0;
        };

        inline void Upload(RenderContext& context, Geometry& geometry)
        {
            static_assert(sizeof(Position) == 12);
            std::vector<RHIBufferRef> staging;
            std::vector<Item> copies;
            RenderGraph graph;
            auto& device = *context.GetDevice();
            RenderGraphValidationAccess::SetDevice(graph, &device);
            const auto stage = [&]<typename T>(const std::vector<T>& values, RHIBufferUsage role, const char* label)
            {
                const auto input = RockProxy::Detail::Upload(
                    device, std::span<const T>(values), RHIBufferUsage::CopySrc, label);
                staging.push_back(input);
                RHIBufferDesc desc;
                desc.size = uint64(values.size()) * sizeof(T);
                desc.stride = sizeof(T);
                desc.usage = role | RHIBufferUsage::AccelerationStructureInput |
                             RHIBufferUsage::DeviceAddress | RHIBufferUsage::CopyDst;
                desc.memoryType = RHIMemoryType::Default;
                desc.debugName = label;
                auto target = device.CreateBuffer(desc);
                RockProxy::Detail::Require(target && target->GetSize() == desc.size &&
                                           target->GetMemoryType() == RHIMemoryType::Default,
                                           "Cannot allocate geometry in default memory");
                copies.push_back({graph.ImportBuffer(input, RHIResourceState::CopySource),
                                  graph.ImportBuffer(target, RHIResourceState::Common), desc.size});
                return target;
            };
            for (auto& b : geometry.blocks)
            {
                b.vertices = stage(b.positions, RHIBufferUsage::Vertex, "ProxyPositions");
                if (geometry.narrow)
                {
                    ASSERT_LT(*std::max_element(b.indices.begin(), b.indices.end()), 65536u);
                    const std::vector<uint16> local(b.indices.begin(), b.indices.end());
                    b.elements = stage(local, RHIBufferUsage::Index, "ProxyIndices16");
                }
                else
                    b.elements = stage(b.indices, RHIBufferUsage::Index, "ProxyIndices32");
            }
            using Batch = std::vector<Item>;
            graph.AddPass<Batch>("UploadProxyBlocks", RenderGraphPassType::Copy,
                [&](RenderGraphBuilder& builder, Batch& batch)
                {
                    batch = copies;
                    for (auto& item : batch)
                    {
                        item.source = builder.Read(item.source, RHIResourceState::CopySource);
                        item.target = builder.Write(item.target, RHIResourceState::CopyDest);
                        builder.SetExportState(item.target, RHIResourceState::Common);
                    }
                },
                [](const Batch& batch, RenderGraphPassContext& pass)
                {
                    for (const auto& item : batch)
                    {
                        auto* src = pass.GetBuffer(item.source);
                        auto* dst = pass.GetBuffer(item.target);
                        if (!src || !dst || !item.bytes)
                        {
                            pass.MarkExecutionFailed("Missing proxy buffer");
                            return;
                        }
                        pass.Commands().CopyBuffer(src, dst, 0, 0, item.bytes);
                    }
                });
            RenderGraphCompileOptions options;
            options.queuePolicy = RGQueuePolicy::GraphicsOnly;
            options.capabilities = device.GetCapabilities();
            options.hasCapabilitySnapshot = true;
            RenderGraphValidationAccess::Compile(graph, options);
            ASSERT_TRUE(graph.GetCompileStats().compileValid);
            ASSERT_TRUE(context.BeginFrame());
            RenderGraphValidationAccess::Execute(graph, *context.GetGraphicsContext());
            const bool executed = graph.GetRecordedPassCount() == 1 && graph.DidPassSucceed(0, "UploadProxyBlocks");
            const bool adopted = executed &&
                context.AdoptRenderGraphExecution(RenderGraphValidationAccess::TakeExecution(graph));
            if (!adopted)
                EXPECT_TRUE(context.AbortFrame());
            RenderGraphValidationAccess::Reset(graph);
            ASSERT_TRUE(adopted);
            const auto completion = context.EndFrame();
            const auto presented = context.Present();
            ASSERT_TRUE(context.DrainForShutdown());
            ASSERT_EQ(completion.domain, GPUQueueDomain::Graphics);
            ASSERT_GT(completion.value, 0u);
            ASSERT_EQ(presented, RHIPresentResult::NotPresented);
        }
    }

    inline void WriteInventory(const Geometry& geometry, const Input::Receipt& io, std::string_view mode,
                               const std::filesystem::path& path)
    {
        std::ofstream out(path, std::ios::binary);
        out.exceptions(std::ios::badbit | std::ios::failbit);
        out << "{\"schema\":\"RVX.Proxy16.Geometry.v1\",\"mode\":\"" << mode
            << "\",\"narrow\":" << (geometry.narrow ? "true" : "false")
            << ",\"requested\":" << io.requested << ",\"validated\":" << io.validated
            << ",\"peakPayload\":" << io.peakPayload << ",\"failedPage\":" << io.failedPage
            << ",\"fallback\":\"" << io.fallback << "\",\"blocks\":[";
        const auto digest = []<typename T>(const std::vector<T>& v)
        {
            return Hash::FormatSHA256Digest(Hash::ComputeSHA256(v.data(), v.size() * sizeof(T)));
        };
        uint64 bytes = 0;
        for (const auto& block : geometry.blocks)
        {
            const auto vb = block.vertices->GetSize(), ib = block.elements->GetSize();
            const auto hash = geometry.narrow
                ? digest(std::vector<uint16>(block.indices.begin(), block.indices.end())) : digest(block.indices);
            out << (bytes ? "," : "") << "{\"mesh\":" << block.mesh << ",\"part\":" << block.part
                << ",\"vertices\":" << block.positions.size() << ",\"triangles\":" << block.sourceTriangles.size()
                << ",\"vbBytes\":" << vb << ",\"ibBytes\":" << ib
                << ",\"positionSha256\":\"" << digest(block.positions) << "\",\"indexSha256\":\"" << hash
                << "\",\"ordinalSha256\":\"" << digest(block.sourceTriangles) << "\"}";
            bytes += vb + ib;
        }
        out << "],\"geometryBytes\":" << bytes << "}\n";
        out.close();
    }

    inline void Run(RHIBackendType backend, Input::Meshes meshes, const Hash::SHA256Digest& digest,
                    const std::filesystem::path& archive, std::span<const RockProxy::Instance> instances,
                    const std::array<float, 16>& current, const std::array<float, 16>& previous,
                    std::span<const RockProxy::Ray> rays, std::span<const uint32> cuts,
                    const std::filesystem::path& shader, std::string_view mode, const std::filesystem::path& output)
    {
        namespace RP = RockProxy::Detail;
        RP::Validate(meshes, instances, rays, cuts, output);
        const bool ordered = mode == "order32" || mode == "order16";
        RP::Require((mode == "source32" || mode == "parts32" || mode == "parts16" || ordered) &&
                    Hash::FormatSHA256Digest(digest) == Input::RVX_MESH, "Unexpected proxy layout or source");

        RenderContext context;
        Geometry geometry;
        geometry.instances.assign(instances.begin(), instances.end());
        geometry.current = current;
        geometry.previous = previous;
        Input::Receipt io;
        if (mode != "source32")
        {
            geometry.narrow = mode == "parts16" || mode == "order16";
            geometry.blocks = Input::Partition(meshes, digest, archive, geometry.narrow, ordered, io);
        }
        if (mode == "source32" || !io.fallback.empty())
        {
            geometry.narrow = false;
            geometry.blocks = Input::Original(meshes);
        }
        RenderContextConfig config;
        config.backendType = backend;
        config.enableValidation = true;
        config.allowSoftwareAdapter = false;
        ASSERT_TRUE(context.Initialize(config));
        auto& device = *context.GetDevice();
        const auto& caps = device.GetCapabilities();
        ASSERT_EQ(device.GetBackendType(), backend);
        ASSERT_FALSE(caps.adapterName.empty());
        ASSERT_FALSE(IsSoftwareAdapterName(caps.adapterName));
        ASSERT_TRUE(caps.supportsRaytracingPipeline);
        RP::CheckNative(device);
        ASSERT_TRUE(std::filesystem::create_directory(output));
        ASSERT_NO_FATAL_FAILURE(Transfer::Upload(context, geometry));
        ASSERT_NO_FATAL_FAILURE(Raster(context, geometry, output));
        ASSERT_NO_FATAL_FAILURE(Trace(context, geometry, rays, cuts, shader, output));
        ASSERT_TRUE(context.DrainForShutdown());
        RP::CheckNative(device);
        WriteInventory(geometry, io, mode, output/"geometry.json");
        geometry.blocks.clear();
        context.Shutdown();
        const auto report = context.GetShutdownNativeValidationDiagnostics();
        ASSERT_TRUE(report.available && report.enabled && report.readComplete);
        ASSERT_EQ(report.warningCount, 0u);
        ASSERT_EQ(report.errorCount, 0u);
        ASSERT_EQ(report.corruptionCount, 0u);
        std::cout << "RVX_PROXY16_CLEAN " << mode << '\n';
    }
}
