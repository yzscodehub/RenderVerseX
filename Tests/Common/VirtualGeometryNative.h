#pragma once

#include "Common/GpuTestUtils.h"
#include "Common/RenderGraphValidationAccess.h"
#include "Common/VirtualGeometryStable.h"
#include "RHI/RHIIndirectExecution.h"
#include "Render/Context/RenderContext.h"
#include "Resource/Cooked/VirtualGeometryArtifact.h"
#include "ShaderCompiler/ShaderCompiler.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <iostream>
#include <limits>
#include <map>
#include <vector>

namespace RVX::Test::VirtualGeometryNative
{
    // Each leaf is in clip space with w=1, as with an orthographic view.
    // The third leaf crosses the right plane and must remain a candidate.
    // Both the culled and retained leaves use ranges beyond offset zero.
    using Position = std::array<float32, 3>;
    inline constexpr std::array<Position, 13> Positions{{
        {-0.85f, -0.60f, 0.25f}, {-0.25f, -0.60f, 0.25f},
        {-0.25f, 0.60f, 0.25f}, {-0.85f, 0.60f, 0.25f},
        {1.10f, -0.60f, 0.50f}, {1.65f, -0.60f, 0.50f}, {1.30f, 0.60f, 0.50f},
        {0.25f, -0.60f, 0.50f}, {1.25f, -0.60f, 0.50f}, {0.75f, 0.60f, 0.50f},
        {-0.2f, -0.60f, -0.25f}, {0.2f, -0.60f, -0.25f}, {0.0f, 0.60f, -0.25f},
    }};
    inline constexpr std::array<uint32, 15> Indices{0, 1, 2, 0, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    using Cluster = Resource::VirtualGeometryCluster;
    inline constexpr std::array<Cluster, 4> Clusters{{
        {0, 0, 0, 0, 2, {-0.85f, -0.60f, 0.25f}, {-0.25f, 0.60f, 0.25f}},
        {0, 0, 0, 2, 1, {1.10f, -0.60f, 0.50f}, {1.65f, 0.60f, 0.50f}},
        {0, 0, 0, 3, 1, {0.25f, -0.60f, 0.50f}, {1.25f, 0.60f, 0.50f}},
        {0, 0, 0, 4, 1, {-0.2f, -0.60f, -0.25f}, {0.2f, 0.60f, -0.25f}},
    }};
    static_assert(sizeof(Cluster) == 44);
    static_assert(offsetof(Cluster, firstTriangle) == 12 && offsetof(Cluster, triangleCount) == 16);
    static_assert(offsetof(Cluster, boundsMin) == 20 && offsetof(Cluster, boundsMax) == 32);
    static_assert(sizeof(Position) == 12);

    struct SurfaceVertex
    {
        std::array<float, 3> normal{};
        std::array<float, 2> uv{};
        uint32 material = 0;
    };
    static_assert(sizeof(SurfaceVertex) == 24 && offsetof(SurfaceVertex, material) == 20);

    struct Workload
    {
        std::vector<Position> positions;
        std::vector<uint32> original;
        std::vector<uint32> ordered;
        std::vector<Cluster> clusters;
        bool compact = false;
        std::array<float, 16> clipRows{1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
        std::vector<SurfaceVertex> surfaces;
        std::array<float, 16> previousClipRows{};
        std::vector<uint32> sourceLeaves;
    };

    // Word indexing gives DXIL and SPIR-V the same layout even on platforms
    // where a structured float3 would impose different alignment.
    inline constexpr const char* CullShader = R"(
        StructuredBuffer<uint> Clusters : register(t0);
        RWStructuredBuffer<uint> Arguments : register(u1);

        StructuredBuffer<float4> ViewRows : register(t2);

        bool Reject(float4 plane, float3 low, float3 high)
        {
            float3 support = (low+high)*0.5;
            float3 radius = (high-low)*0.5;
            return dot(plane.xyz,support) + plane.w + dot(abs(plane.xyz),radius) < -1.e-5;
        }

        [numthreads(64, 1, 1)]
        void CSMain(uint3 thread : SV_DispatchThreadID)
        {
            uint wordCount, stride;
            Clusters.GetDimensions(wordCount, stride);
            uint cluster = thread.x;
            if (cluster >= wordCount / 11u)
                return;
            uint input = cluster * 11u;
            float3 low = asfloat(uint3(Clusters[input + 5u], Clusters[input + 6u], Clusters[input + 7u]));
            float3 high = asfloat(uint3(Clusters[input + 8u], Clusters[input + 9u], Clusters[input + 10u]));
            float4 x = ViewRows[0], y = ViewRows[1], z = ViewRows[2], w = ViewRows[3];
            bool outside = Reject(w+x,low,high) || Reject(w-x,low,high) ||
                           Reject(w+y,low,high) || Reject(w-y,low,high) ||
                           Reject(z,low,high) || Reject(w-z,low,high);

            // Exactly one thread per input leaf, emitting at most one command.
            // Slot zero stores the count and is never executed as a draw.
            uint slot = cluster;
#if RVX_COMPACT
            if (outside)
                return;
            InterlockedAdd(Arguments[0], 1u, slot);
            slot += 1u;
#endif
            uint output = slot * 5u;
            Arguments[output] = outside ? 0u : 3u * Clusters[input + 4u];
            Arguments[output + 1u] = 1u;
            Arguments[output + 2u] = 3u * Clusters[input + 3u];
            Arguments[output + 3u] = 0u;
            Arguments[output + 4u] = 0u;
        }
    )";

    inline constexpr const char* VertexShader = R"(
        StructuredBuffer<float4> ViewRows : register(t0);
        float4 VSMain(float3 position : POSITION) : SV_Position
        {
            float4 p = float4(position, 1.0);
            return float4(dot(ViewRows[0],p), dot(ViewRows[1],p), dot(ViewRows[2],p), dot(ViewRows[3],p));
        }
    )";

    inline constexpr const char* PixelShader = R"(
        float4 PSMain() : SV_Target0
        {
            return float4(1.0, 0.0, 0.0, 1.0);
        }
    )";

    // This lab uses the admitted material ID as an integer attachment and
    // captures source attributes before production material evaluation.
    inline constexpr const char* SurfaceShader = R"(
        StructuredBuffer<float4> ViewRows : register(t0);
        StructuredBuffer<uint> SurfaceWords : register(t1);

        struct SurfaceOutput
        {
            float4 position : SV_Position;
            float4 currentClip : TEXCOORD0;
            float4 clipDelta : TEXCOORD1;
            float3 normal : TEXCOORD2;
            float2 uv : TEXCOORD3;
            nointerpolation uint material : TEXCOORD4;
        };

        float4 Project(float4 p, uint row)
        {
            return float4(dot(ViewRows[row], p), dot(ViewRows[row + 1u], p),
                          dot(ViewRows[row + 2u], p), dot(ViewRows[row + 3u], p));
        }

        SurfaceOutput VSMain(float3 position : POSITION, uint vertex : SV_VertexID)
        {
            SurfaceOutput o;
            const uint base = vertex * 6u;
            const float4 p = float4(position, 1.0);
            o.position = o.currentClip = Project(p, 0u);
            // Interpolate a clip-space difference. Subtracting two separately
            // interpolated perspective divides produced nonzero static motion.
            o.clipDelta = float4(dot(ViewRows[0] - ViewRows[4], p), dot(ViewRows[1] - ViewRows[5], p),
                                 dot(ViewRows[2] - ViewRows[6], p), dot(ViewRows[3] - ViewRows[7], p));
            o.normal = asfloat(uint3(SurfaceWords[base], SurfaceWords[base + 1u], SurfaceWords[base + 2u]));
            o.uv = asfloat(uint2(SurfaceWords[base + 3u], SurfaceWords[base + 4u]));
            o.material = SurfaceWords[base + 5u];
            return o;
        }

        struct Attachments
        {
            uint material : SV_Target0;
            float4 normal : SV_Target1;
            float2 uv : SV_Target2;
            float2 velocity : SV_Target3;
        };

        Attachments PSMain(SurfaceOutput input)
        {
            Attachments result;
            result.material = input.material;
            result.normal = float4(input.normal, 1.0);
            result.uv = input.uv;
            // NDC offset for the same static world-space sample under two
            // cameras. Previous samples behind the camera have no velocity.
            result.velocity = 0;
            float previousW = input.currentClip.w - input.clipDelta.w;
            if (previousW > 1.e-5 && input.currentClip.w > 1.e-5)
                result.velocity = (input.clipDelta.xy - input.currentClip.xy *
                                  (input.clipDelta.w / input.currentClip.w)) / previousW;
            return result;
        }
    )";

    inline RHIShaderRef CompileShader(IRHIDevice& device, IShaderCompiler& compiler,
                                      RHIShaderStage stage, const char* source, const char* entry,
                                      const char* profile, const char* name)
    {
        ShaderCompileOptions options;
        options.stage = stage;
        options.entryPoint = entry;
        options.sourceCode = source;
        options.sourcePath = name;
        options.targetProfile = profile;
        options.targetBackend = device.GetBackendType();
        options.enableDebugInfo = true;
        const auto compiled = compiler.Compile(options);
        if (!compiled.success)
        {
            ADD_FAILURE() << name << ": " << compiled.errorMessage;
            return {};
        }
        RHIShaderDesc desc;
        desc.stage = stage;
        desc.bytecode = compiled.bytecode.data();
        desc.bytecodeSize = compiled.bytecode.size();
        desc.entryPoint = entry;
        desc.debugName = name;
        return device.CreateShader(desc);
    }

    inline RHIBufferRef Upload(IRHIDevice& device, const void* bytes, uint64 size, uint32 stride,
                                RHIBufferUsage usage, const char* name)
    {
        RHIBufferDesc desc;
        desc.size = size;
        desc.stride = stride;
        desc.usage = usage;
        desc.memoryType = RHIMemoryType::Upload;
        desc.debugName = name;
        auto buffer = device.CreateBuffer(desc);
        if (!buffer)
            return {};
        void* destination = buffer->Map();
        if (!destination)
            return {};
        std::memcpy(destination, bytes, static_cast<size_t>(size));
        return buffer->CommitMappedWrite() ? buffer : RHIBufferRef{};
    }

    inline RHIBufferRef Readback(IRHIDevice& device, uint64 size, const char* name)
    {
        RHIBufferDesc desc;
        desc.size = size;
        desc.usage = RHIBufferUsage::CopyDst;
        desc.memoryType = RHIMemoryType::Readback;
        desc.debugName = name;
        return device.CreateBuffer(desc);
    }

    inline constexpr uint32 DrawStride = sizeof(IndirectDrawIndexedCommand);

    struct RasterSize
    {
        uint32 width;
        uint32 height;
        uint32 drawCount;
        uint32 indexCount;
        bool compact;
    };

    struct RasterReadbacks
    {
        RHIBufferRef color;
        RHIBufferRef depth;
        std::array<RHIBufferRef, 3> attributes{};
    };

    inline constexpr std::array<RHIFormat, 4> SurfaceFormats{
        RHIFormat::R32_UINT, RHIFormat::RGBA32_FLOAT, RHIFormat::RG32_FLOAT, RHIFormat::RG32_FLOAT};
    inline constexpr std::array<uint32, 4> SurfacePixelBytes{4, 16, 8, 8};

    inline void AddRasterComparisonPasses(
        RenderGraph& graph, RGBufferHandle vertices, RGBufferHandle indices,
        RGBufferHandle arguments, RHIPipeline& pipeline, const RasterReadbacks& output,
        bool indirect, RasterSize size, RGBufferHandle camera, IRHIDevice& device,
        RHIDescriptorSetLayout& viewLayout, RGBufferHandle surfaces)
    {
        const uint32 width = size.width, height = size.height;
        const bool surfaceMode = surfaces.IsValid();
        const uint32 colorCount = surfaceMode ? static_cast<uint32>(SurfaceFormats.size()) : 1u;
        const RHIClearColor clear{0, 0, 0, surfaceMode ? 0.0f : 1.0f};
        std::array<RGTextureHandle, 4> colors{};
        for (uint32 target = 0; target < colorCount; ++target)
        {
            const auto format = surfaceMode ? SurfaceFormats[target] : RHIFormat::RGBA8_UNORM;
            auto desc = RHITextureDesc::RenderTarget(width, height, format);
            desc.optimizedClearValue = RHIOptimizedClearValue::Color(clear);
            desc.usage = desc.usage | RHITextureUsage::CopySrc;
            desc.debugName = indirect ? "VirtualGeometryIndirectColor" : "VirtualGeometryDirectColor";
            colors[target] = graph.CreateTexture(desc);
        }
        auto depthDesc = RHITextureDesc::DepthStencil(width, height, RHIFormat::D32_FLOAT);
        depthDesc.optimizedClearValue = RHIOptimizedClearValue::DepthStencil({1.0f, 0});
        depthDesc.usage = depthDesc.usage | RHITextureUsage::CopySrc;
        depthDesc.debugName = indirect ? "VirtualGeometryIndirectDepth" : "VirtualGeometryDirectDepth";
        const auto depth = graph.CreateTexture(depthDesc);

        RHITextureViewDesc dsv;
        dsv.format = RHIFormat::D32_FLOAT;
        dsv.type = RHITextureViewType::DepthStencil;
        dsv.subresourceRange.aspect = RHITextureAspect::Depth;

        struct Raster
        {
            std::array<RGTextureViewHandle, 4> colors{};
            RGTextureViewHandle depth;
            RGBufferHandle camera;
            RGBufferHandle vertices;
            RGBufferHandle indices;
            RGBufferHandle arguments;
            RGBufferHandle surfaces;
        };
        graph.AddPass<Raster>(indirect ? "DrawVirtualGeometryIndirect" : "DrawVirtualGeometryDirect",
            RenderGraphPassType::Graphics,
            [&](RenderGraphBuilder& builder, Raster& data)
            {
                for (uint32 target = 0; target < colorCount; ++target)
                {
                    RHITextureViewDesc rtv;
                    rtv.format = surfaceMode ? SurfaceFormats[target] : RHIFormat::RGBA8_UNORM;
                    rtv.type = RHITextureViewType::RenderTarget;
                    data.colors[target] = builder.Write(builder.CreateTextureView(colors[target], rtv),
                        MakeRGAccessDesc(RHIResourceState::RenderTarget, RHIShaderStage::Pixel,
                                         RHIDiscardIntent::Discard));
                }
                data.depth = builder.Write(builder.CreateTextureView(depth, dsv),
                    MakeRGAccessDesc(RHIResourceState::DepthWrite, RHIShaderStage::Pixel,
                                     RHIDiscardIntent::Discard));
                data.camera = builder.Read(camera, RHIResourceState::ShaderResource, RHIShaderStage::Vertex);
                data.vertices = builder.Read(vertices, RHIResourceState::VertexBuffer);
                data.indices = builder.Read(indices, RHIResourceState::IndexBuffer);
                if (surfaceMode)
                    data.surfaces = builder.Read(surfaces, RHIResourceState::ShaderResource, RHIShaderStage::Vertex);
                if (indirect)
                    data.arguments = builder.Read(arguments, RHIResourceState::IndirectArgument);
            },
            [&pipeline, &device, &viewLayout, size, indirect, surfaceMode, colorCount, clear]
            (const Raster& data, RenderGraphPassContext& pass)
            {
                auto* viewBuffer = pass.GetBuffer(data.camera);
                if (!viewBuffer)
                {
                    pass.MarkExecutionFailed("Virtual geometry projection unavailable");
                    return;
                }
                RHIDescriptorSetDesc setDesc;
                setDesc.SetLayout(&viewLayout).BindBuffer(0, viewBuffer);
                if (surfaceMode)
                {
                    auto* attributes = pass.GetBuffer(data.surfaces);
                    if (!attributes)
                    {
                        pass.MarkExecutionFailed("Virtual geometry surface attributes unavailable");
                        return;
                    }
                    setDesc.BindBuffer(1, attributes);
                }
                const auto viewSet = device.CreateDescriptorSet(setDesc);
                if (!viewSet || !viewSet->IsReadyForBinding(&viewLayout) ||
                    !pass.RetainSubmissionResource(Ref<RefCounted>(viewSet)))
                {
                    pass.MarkExecutionFailed("Virtual geometry projection descriptor unavailable");
                    return;
                }
                auto* depthView = pass.GetTextureView(data.depth);
                auto* vertexBuffer = pass.GetBuffer(data.vertices);
                auto* indexBuffer = pass.GetBuffer(data.indices);
                auto* argumentBuffer = indirect ? pass.GetBuffer(data.arguments) : nullptr;
                if (!depthView || !vertexBuffer || !indexBuffer || (indirect && !argumentBuffer))
                {
                    pass.MarkExecutionFailed("Virtual geometry raster inputs unavailable");
                    return;
                }

                RHIRenderPassDesc desc;
                for (uint32 target = 0; target < colorCount; ++target)
                {
                    auto* view = pass.GetTextureView(data.colors[target]);
                    if (!view)
                    {
                        pass.MarkExecutionFailed("Virtual geometry color attachment unavailable");
                        return;
                    }
                    desc.AddColorAttachment(view, RHILoadOp::Clear, RHIStoreOp::Store, clear);
                }
                desc.SetDepthStencil(depthView, RHILoadOp::Clear, RHIStoreOp::Store, 1.0f);
                desc.SetRenderArea(0, 0, size.width, size.height);
                auto& commands = pass.Commands();
                commands.BeginRenderPass(desc);
                commands.SetViewport({0.0f, 0.0f, float32(size.width), float32(size.height), 0.0f, 1.0f});
                commands.SetScissor({0, 0, size.width, size.height});
                commands.SetPipeline(&pipeline);
                commands.SetDescriptorSet(0, viewSet.Get());
                commands.SetVertexBuffer(0, vertexBuffer);
                commands.SetIndexBuffer(indexBuffer, RHIFormat::R32_UINT);
                if (indirect && size.compact)
                    commands.DrawIndexedIndirectCount(argumentBuffer, DrawStride, argumentBuffer, 0,
                                                      size.drawCount, DrawStride);
                else if (indirect)
                    commands.DrawIndexedIndirect(argumentBuffer, 0, size.drawCount, DrawStride);
                else
                    commands.DrawIndexed(size.indexCount, 1, 0, 0, 0);
                commands.EndRenderPass();
            });

        struct Copy
        {
            std::array<RGTextureHandle, 4> colors{};
            RGTextureHandle depth;
            std::array<RGBufferHandle, 4> colorDestinations{};
            RGBufferHandle depthDestination;
        };
        std::array<RGBufferHandle, 4> colorDestinations{};
        colorDestinations[0] = graph.ImportBuffer(output.color, RHIResourceState::CopyDest);
        for (uint32 target = 1; target < colorCount; ++target)
            colorDestinations[target] = graph.ImportBuffer(output.attributes[target - 1], RHIResourceState::CopyDest);
        const auto depthDestination = graph.ImportBuffer(output.depth, RHIResourceState::CopyDest);
        graph.AddPass<Copy>(indirect ? "CopyVirtualGeometryIndirect" : "CopyVirtualGeometryDirect",
            RenderGraphPassType::Copy,
            [&](RenderGraphBuilder& builder, Copy& data)
            {
                for (uint32 target = 0; target < colorCount; ++target)
                {
                    data.colors[target] = builder.Read(colors[target], RHIResourceState::CopySource);
                    data.colorDestinations[target] = builder.Write(colorDestinations[target], RHIResourceState::CopyDest);
                    builder.SetExportState(colorDestinations[target], RHIResourceState::CopyDest);
                }
                data.depth = builder.Read(depth, RHIResourceState::CopySource);
                data.depthDestination = builder.Write(depthDestination, RHIResourceState::CopyDest);
                builder.SetExportState(depthDestination, RHIResourceState::CopyDest);
            },
            [size, colorCount](const Copy& data, RenderGraphPassContext& pass)
            {
                auto* depthTexture = pass.GetTexture(data.depth);
                auto* depthBuffer = pass.GetBuffer(data.depthDestination);
                if (!depthTexture || !depthBuffer)
                {
                    pass.MarkExecutionFailed("Virtual geometry raster readbacks unavailable");
                    return;
                }
                RHIBufferTextureCopyDesc copy;
                copy.bufferRowPitch = size.width * 4;
                copy.bufferImageHeight = size.height;
                copy.textureRegion = {0, 0, size.width, size.height};
                pass.Commands().CopyTextureToBuffer(depthTexture, depthBuffer, copy);
                for (uint32 target = 0; target < colorCount; ++target)
                {
                    auto* texture = pass.GetTexture(data.colors[target]);
                    auto* buffer = pass.GetBuffer(data.colorDestinations[target]);
                    if (!texture || !buffer)
                    {
                        pass.MarkExecutionFailed("Virtual geometry color readback unavailable");
                        return;
                    }
                    copy.bufferRowPitch = size.width * SurfacePixelBytes[target];
                    pass.Commands().CopyTextureToBuffer(texture, buffer, copy);
                }
            });
    }

    template <typename T>
    inline void ReadBytes(const RHIBufferRef& source, std::vector<T>& destination)
    {
        const void* mapped = source->Map();
        ASSERT_NE(mapped, nullptr);
        std::memcpy(destination.data(), mapped, destination.size()*sizeof(T));
        source->Unmap();
    }

    template <typename T, typename U>
    inline size_t CountPixelDifferences(const std::vector<T>& direct, const std::vector<U>& indirect)
    {
        static_assert(sizeof(T) == sizeof(U));
        size_t differences = 0;
        for (size_t pixel = 0; pixel < direct.size(); ++pixel)
            differences += std::memcmp(&direct[pixel], &indirect[pixel], sizeof(T)) != 0;
        return differences;
    }

    inline bool ValidSurfaceTriangles(
        const std::vector<uint32>& indices, const std::vector<SurfaceVertex>& surfaces)
    {
        if (indices.size() % 3 != 0)
            return false;
        for (size_t i = 0; i < indices.size(); i += 3)
        {
            const auto a = indices[i], b = indices[i + 1], c = indices[i + 2];
            if (a >= surfaces.size() || b >= surfaces.size() || c >= surfaces.size() ||
                surfaces[a].material != surfaces[b].material ||
                surfaces[a].material != surfaces[c].material)
                return false;
        }
        return true;
    }

    struct SurfaceExport
    {
        std::vector<uint32> material;
        std::vector<std::array<float, 4>> normal;
        std::vector<std::array<float, 2>> uv;
        std::vector<std::array<float, 2>> velocity;
    };

    inline void CompareSurfaces(
        const Workload& work, const RasterReadbacks& direct, const RasterReadbacks& indirect,
        const std::vector<float>& directDepth, const std::vector<float>& indirectDepth, SurfaceExport* output)
    {
        using Normal = std::array<float, 4>;
        using Vector = std::array<float, 2>;
        const size_t pixels = directDepth.size();
        std::vector<uint32> materials(pixels), indirectMaterials(pixels);
        std::vector<Normal> normals(pixels), indirectNormals(pixels);
        std::vector<Vector> uvs(pixels), indirectUVs(pixels), velocity(pixels), indirectVelocity(pixels);
        ASSERT_NO_FATAL_FAILURE(ReadBytes(direct.color, materials));
        ASSERT_NO_FATAL_FAILURE(ReadBytes(indirect.color, indirectMaterials));
        ASSERT_NO_FATAL_FAILURE(ReadBytes(direct.attributes[0], normals));
        ASSERT_NO_FATAL_FAILURE(ReadBytes(indirect.attributes[0], indirectNormals));
        ASSERT_NO_FATAL_FAILURE(ReadBytes(direct.attributes[1], uvs));
        ASSERT_NO_FATAL_FAILURE(ReadBytes(indirect.attributes[1], indirectUVs));
        ASSERT_NO_FATAL_FAILURE(ReadBytes(direct.attributes[2], velocity));
        ASSERT_NO_FATAL_FAILURE(ReadBytes(indirect.attributes[2], indirectVelocity));

        std::map<uint32, size_t> materialCoverage;
        for (const auto& surface : work.surfaces)
            materialCoverage.try_emplace(surface.material, 0);

        size_t coverageDiff = 0, invalidPixels = 0, motionPixels = 0;
        Vector minimum{(std::numeric_limits<float>::max)(), (std::numeric_limits<float>::max)()};
        Vector maximum{(std::numeric_limits<float>::lowest)(), (std::numeric_limits<float>::lowest)()};
        const auto finite = [](const auto& values) {
            return std::all_of(values.begin(), values.end(), [](float value) { return std::isfinite(value); });
        };
        const auto valid = [&finite, &materialCoverage](float depth, uint32 material,
                const Normal& normal, const Vector& uv, const Vector& motion) {
            if (!(depth >= 0.0f && depth <= 1.0f) || !finite(normal) || !finite(uv) || !finite(motion))
                return false;
            if (depth == 1.0f)
                return material == 0 && normal == Normal{} && uv == Vector{} && motion == Vector{};
            return materialCoverage.contains(material) && normal[3] == 1.0f &&
                   (normal[0] != 0 || normal[1] != 0 || normal[2] != 0);
        };
        for (size_t pixel = 0; pixel < pixels; ++pixel)
        {
            const bool foreground = directDepth[pixel] != 1.0f;
            coverageDiff += foreground != (indirectDepth[pixel] != 1.0f);
            invalidPixels += !valid(directDepth[pixel], materials[pixel], normals[pixel], uvs[pixel], velocity[pixel]) ||
                !valid(indirectDepth[pixel], indirectMaterials[pixel], indirectNormals[pixel],
                       indirectUVs[pixel], indirectVelocity[pixel]);
            if (foreground)
            {
                const auto it = materialCoverage.find(materials[pixel]);
                if (it != materialCoverage.end())
                    ++it->second;
                motionPixels += velocity[pixel] != Vector{};
                for (size_t axis = 0; axis < 2; ++axis)
                {
                    minimum[axis] = std::min(minimum[axis], velocity[pixel][axis]);
                    maximum[axis] = std::max(maximum[axis], velocity[pixel][axis]);
                }
            }
        }
        const auto depthDiff = CountPixelDifferences(directDepth, indirectDepth);
        const auto materialDiff = CountPixelDifferences(materials, indirectMaterials);
        const auto normalDiff = CountPixelDifferences(normals, indirectNormals);
        const auto uvDiff = CountPixelDifferences(uvs, indirectUVs);
        const auto velocityDiff = CountPixelDifferences(velocity, indirectVelocity);
        std::cout << "RVX_VG_SURFACE {\"motionMin\":[" << minimum[0] << ',' << minimum[1]
                  << "],\"motionMax\":[" << maximum[0] << ',' << maximum[1] << "],\"depthDiff\":" << depthDiff
                  << ",\"coverageDiff\":" << coverageDiff << ",\"materialDiff\":" << materialDiff
                  << ",\"normalDiff\":" << normalDiff << ",\"uvDiff\":" << uvDiff
                  << ",\"velocityDiff\":" << velocityDiff << ",\"motionPixels\":" << motionPixels
                  << ",\"invalidPixels\":" << invalidPixels << ",\"materials\":{";
        bool first = true;
        for (const auto& [material, covered] : materialCoverage)
        {
            if (!first)
                std::cout << ',';
            first = false;
            std::cout << '"' << material << "\":" << covered;
        }
        std::cout << "}}\n";
        EXPECT_EQ(invalidPixels, 0u);
        if (work.clipRows == work.previousClipRows)
        {
            EXPECT_EQ(motionPixels, 0u);
        }
        else
        {
            EXPECT_GT(motionPixels, 100u);
        }
        EXPECT_EQ(coverageDiff, 0u);
        EXPECT_EQ(depthDiff, 0u);
        EXPECT_EQ(materialDiff, 0u);
        EXPECT_EQ(normalDiff, 0u);
        EXPECT_EQ(uvDiff, 0u);
        EXPECT_EQ(velocityDiff, 0u);
        if (output && !::testing::Test::HasFailure())
            *output = {std::move(materials), std::move(normals), std::move(uvs), std::move(velocity)};
    }

    inline void RunWorkload(RHIBackendType backend, const Workload& work, uint32 width, uint32 height,
                            std::vector<float32>* depthOutput = nullptr, SurfaceExport* surfaceOutput = nullptr)
    {
        ASSERT_TRUE((width == 64 && height == 32) || (width == 2560 && height == 1440));
        ASSERT_EQ(work.original.size(), work.ordered.size());
        ASSERT_FALSE(work.clusters.empty());
        ASSERT_FALSE(work.positions.empty());
        ASSERT_FALSE(work.ordered.empty());
        ASSERT_LE(work.ordered.size(), (std::numeric_limits<uint32>::max)());
        ASSERT_LE(work.clusters.size(), 65535u * 64u);
        const bool surfaceMode = !work.surfaces.empty();
        if (surfaceMode)
        {
            ASSERT_EQ(width, 2560u);
            ASSERT_EQ(work.surfaces.size(), work.positions.size());
            ASSERT_LE(work.surfaces.size(), (std::numeric_limits<uint32>::max)() / 6u);
            const auto finite = [](const auto& values) {
                return std::all_of(values.begin(), values.end(), [](float value) { return std::isfinite(value); });
            };
            ASSERT_TRUE(finite(work.clipRows) && finite(work.previousClipRows));
            ASSERT_TRUE(std::all_of(work.surfaces.begin(), work.surfaces.end(), [&finite](const SurfaceVertex& v) {
                return v.material != 0 && finite(v.normal) && finite(v.uv);
            }));
            ASSERT_TRUE(ValidSurfaceTriangles(work.original, work.surfaces));
            ASSERT_TRUE(ValidSurfaceTriangles(work.ordered, work.surfaces));
        }
        const uint32 drawCount = static_cast<uint32>(work.clusters.size());
        const bool stable = !work.sourceLeaves.empty();
        const bool atomicCompact = work.compact && !stable;
        const uint32 blocks = static_cast<uint32>((work.sourceLeaves.size() + RVX_TRIANGLES_PER_BLOCK - 1) /
                                                   RVX_TRIANGLES_PER_BLOCK);
        if (stable)
        {
            ASSERT_EQ(work.original.size() / 3, work.sourceLeaves.size());
            ASSERT_EQ(work.original.size() % 3, 0u);
            ASSERT_LE(blocks, 65535u);
            ASSERT_TRUE(std::all_of(work.sourceLeaves.begin(), work.sourceLeaves.end(),
                                    [drawCount](uint32 i) { return i < drawCount; }));
        }
        const uint64 argumentBytes = (uint64(drawCount) + uint64(atomicCompact)) * DrawStride;
        const uint64 imageBytes = uint64(width) * height * 4;
        const RasterSize size{width, height, drawCount, static_cast<uint32>(work.original.size()), work.compact};
        RenderContextConfig config;
        config.backendType = backend;
        config.enableValidation = true;
        config.allowSoftwareAdapter = NativeAllowsSoftwareAdapter();
        RenderContext context;
        if (!context.Initialize(config))
        {
            RHIDeviceDesc probeDesc;
            probeDesc.enableDebugLayer = config.enableValidation;
            auto probe = CreateNativeValidationDevice(backend, probeDesc);
            RVX_GTEST_REQUIRE_GPU_DEVICE(probe, backend);
            FAIL() << "RenderContext initialization failed on an available " << ToString(backend) << " device";
        }
        auto* const device = context.GetDevice();
        ASSERT_NE(device, nullptr);
        ASSERT_EQ(device->GetBackendType(), backend);
        const auto& caps = device->GetCapabilities();
        ASSERT_TRUE(config.allowSoftwareAdapter || !IsSoftwareAdapterName(caps.adapterName));
        ASSERT_TRUE(caps.indexedIndirectExecution.supportsFixedCount);
        ASSERT_GE(caps.maxComputeWorkGroupSize[0], stable ? RVX_TRIANGLES_PER_BLOCK : 64u);
        ASSERT_GE(caps.maxComputeWorkGroupCount, std::max(blocks, (drawCount + 63u) / 64u));
        if (work.compact)
        {
            ASSERT_TRUE(caps.indexedIndirectExecution.supportsCountBuffer);
            ASSERT_GT(caps.indexedIndirectExecution.argumentOffsetAlignment, 0u);
            ASSERT_EQ(DrawStride % caps.indexedIndirectExecution.argumentOffsetAlignment, 0u);
        }
        ASSERT_GE(caps.indexedIndirectExecution.maxDrawCount, stable ? blocks : drawCount);
        ASSERT_EQ(caps.indexedIndirectExecution.indexedCommandSize, DrawStride);

        auto compiler = CreateShaderCompiler();
        ASSERT_TRUE(compiler);
        const std::string cullSource = std::string(atomicCompact ? "#define RVX_COMPACT 1\n" :
                                                                "#define RVX_COMPACT 0\n") + CullShader;
        const auto cs = CompileShader(*device, *compiler, RHIShaderStage::Compute, cullSource.c_str(),
                                      "CSMain", "cs_6_0", "VirtualGeometryCull.hlsl");
        const auto vs = CompileShader(*device, *compiler, RHIShaderStage::Vertex, surfaceMode ? SurfaceShader : VertexShader,
                                      "VSMain", "vs_6_0", "VirtualGeometryRaster.hlsl");
        const auto ps = CompileShader(*device, *compiler, RHIShaderStage::Pixel, surfaceMode ? SurfaceShader : PixelShader,
                                      "PSMain", "ps_6_0", "VirtualGeometryColor.hlsl");
        ASSERT_TRUE(cs && vs && ps);

        RHIDescriptorSetLayoutDesc setLayoutDesc;
        setLayoutDesc.AddBinding(0, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Compute);
        setLayoutDesc.AddBinding(1, RHIBindingType::StorageBuffer, RHIShaderStage::Compute);
        setLayoutDesc.AddBinding(2, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Compute);
        const auto setLayout = device->CreateDescriptorSetLayout(setLayoutDesc);
        ASSERT_TRUE(setLayout);
        RHIPipelineLayoutDesc cullLayoutDesc;
        cullLayoutDesc.setLayouts = {setLayout.Get()};
        const auto cullLayout = device->CreatePipelineLayout(cullLayoutDesc);
        RHIDescriptorSetLayoutDesc viewDesc;
        viewDesc.AddBinding(0, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Vertex);
        if (surfaceMode)
            viewDesc.AddBinding(1, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Vertex);
        const auto viewLayout = device->CreateDescriptorSetLayout(viewDesc);
        ASSERT_TRUE(viewLayout);
        RHIPipelineLayoutDesc rasterLayoutDesc;
        rasterLayoutDesc.setLayouts = {viewLayout.Get()};
        const auto rasterLayout = device->CreatePipelineLayout(rasterLayoutDesc);
        ASSERT_TRUE(cullLayout && rasterLayout);
        RHIComputePipelineDesc cullDesc;
        cullDesc.computeShader = cs.Get();
        cullDesc.pipelineLayout = cullLayout.Get();
        cullDesc.debugName = "VirtualGeometryCull";
        const auto cullPipeline = device->CreateComputePipeline(cullDesc);
        ASSERT_TRUE(cullPipeline);
        RHIGraphicsPipelineDesc rasterDesc;
        rasterDesc.vertexShader = vs.Get();
        rasterDesc.pixelShader = ps.Get();
        rasterDesc.pipelineLayout = rasterLayout.Get();
        rasterDesc.inputLayout.AddElement("POSITION", RHIFormat::RGB32_FLOAT);
        rasterDesc.rasterizerState = RHIRasterizerState::NoCull();
        rasterDesc.depthStencilState = RHIDepthStencilState::Default();
        rasterDesc.numRenderTargets = 1;
        rasterDesc.renderTargetFormats[0] = RHIFormat::RGBA8_UNORM;
        if (surfaceMode)
        {
            rasterDesc.numRenderTargets = static_cast<uint32>(SurfaceFormats.size());
            std::copy(SurfaceFormats.begin(), SurfaceFormats.end(), rasterDesc.renderTargetFormats);
        }
        rasterDesc.depthStencilFormat = RHIFormat::D32_FLOAT;
        rasterDesc.primitiveTopology = RHIPrimitiveTopology::TriangleList;
        rasterDesc.debugName = "VirtualGeometryRaster";
        const auto rasterPipeline = device->CreateGraphicsPipeline(rasterDesc);
        ASSERT_TRUE(rasterPipeline);

        std::array<float, 32> viewRows{};
        std::copy(work.clipRows.begin(), work.clipRows.end(), viewRows.begin());
        std::copy(work.previousClipRows.begin(), work.previousClipRows.end(), viewRows.begin() + work.clipRows.size());
        const auto projection = Upload(*device, viewRows.data(), surfaceMode ? sizeof(viewRows) : sizeof(work.clipRows), 16,
            RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource, "VirtualGeometryView");
        ASSERT_TRUE(projection);
        const auto clusterBuffer = Upload(*device, work.clusters.data(), work.clusters.size()*sizeof(Cluster), sizeof(uint32),
            RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource, "VirtualGeometryClusterWords");
        const auto vertexBuffer = Upload(*device, work.positions.data(), work.positions.size()*sizeof(Position), sizeof(Position),
            RHIBufferUsage::Vertex, "VirtualGeometryPositions");
        const auto originalBuffer = Upload(*device, work.original.data(), work.original.size()*sizeof(uint32), sizeof(uint32),
            RHIBufferUsage::Index, "VirtualGeometryOriginalIndices");
        RHIBufferRef indexBuffer;
        if (!stable)
            indexBuffer = Upload(*device, work.ordered.data(), work.ordered.size()*sizeof(uint32), sizeof(uint32),
                                 RHIBufferUsage::Index, "VirtualGeometryIndices");
        ASSERT_TRUE(clusterBuffer && vertexBuffer && originalBuffer && (stable || indexBuffer));

        const auto argumentReadback = Readback(*device, argumentBytes, "VirtualGeometryCommandReadback");
        RasterReadbacks direct{
            Readback(*device, imageBytes, "VirtualGeometryDirectColorReadback"),
            Readback(*device, imageBytes, "VirtualGeometryDirectDepthReadback")};
        RasterReadbacks indirect{
            Readback(*device, imageBytes, "VirtualGeometryIndirectColorReadback"),
            Readback(*device, imageBytes, "VirtualGeometryIndirectDepthReadback")};
        ASSERT_TRUE(argumentReadback && direct.color && direct.depth && indirect.color && indirect.depth);

        RenderGraph graph;
        RenderGraphValidationAccess::SetDevice(graph, device);
        const auto camera = graph.ImportBuffer(projection, RHIResourceState::ShaderResource);
        const auto clusters = graph.ImportBuffer(clusterBuffer, RHIResourceState::ShaderResource);
        const auto vertices = graph.ImportBuffer(vertexBuffer, RHIResourceState::VertexBuffer);
        RGBufferHandle indices{};
        if (!stable)
            indices = graph.ImportBuffer(indexBuffer, RHIResourceState::IndexBuffer);
        const auto reference = graph.ImportBuffer(originalBuffer, RHIResourceState::IndexBuffer);
        RHIBufferRef surfaceBuffer;
        RGBufferHandle surfaces{};
        if (surfaceMode)
        {
            surfaceBuffer = Upload(*device, work.surfaces.data(), work.surfaces.size()*sizeof(SurfaceVertex),
                sizeof(uint32), RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource,
                "VirtualGeometrySurfaceWords");
            ASSERT_TRUE(surfaceBuffer);
            surfaces = graph.ImportBuffer(surfaceBuffer, RHIResourceState::ShaderResource);
            for (size_t i = 0; i < direct.attributes.size(); ++i)
            {
                const uint64 bytes = uint64(width) * height * SurfacePixelBytes[i + 1];
                direct.attributes[i] = Readback(*device, bytes, "VirtualGeometryDirectSurfaceReadback");
                indirect.attributes[i] = Readback(*device, bytes, "VirtualGeometryIndirectSurfaceReadback");
                ASSERT_TRUE(direct.attributes[i] && indirect.attributes[i]);
            }
        }
        RHIBufferDesc argumentDesc;
        argumentDesc.size = argumentBytes;
        argumentDesc.stride = sizeof(uint32);
        argumentDesc.usage = RHIBufferUsage::Structured | RHIBufferUsage::UnorderedAccess |
                             RHIBufferUsage::IndirectArgs | RHIBufferUsage::CopySrc;
        if (stable)
            argumentDesc.usage = argumentDesc.usage | RHIBufferUsage::ShaderResource;
        if (atomicCompact)
            argumentDesc.usage = argumentDesc.usage | RHIBufferUsage::CopyDst;
        argumentDesc.debugName = "VirtualGeometryArguments";
        const auto arguments = graph.CreateBuffer(argumentDesc);
        RHIBufferRef zeros;
        if (atomicCompact)
        {
            // Initialize even the unused tail so the diagnostic never reads
            // uninitialized memory. This upload is excluded from speed claims.
            const std::vector<uint8> blank(static_cast<size_t>(argumentBytes));
            zeros = Upload(*device, blank.data(), argumentBytes, 0, RHIBufferUsage::CopySrc, "VirtualGeometryZero");
            ASSERT_TRUE(zeros);
            const auto initial = graph.ImportBuffer(zeros, RHIResourceState::CopySource);
            struct Reset { RGBufferHandle src; RGBufferHandle dst; };
            graph.AddPass<Reset>("ResetVirtualGeometryCount", RenderGraphPassType::Copy,
                [&](RenderGraphBuilder& builder, Reset& data)
                {
                    data.src = builder.Read(initial, RHIResourceState::CopySource);
                    data.dst = builder.Write(arguments, RHIResourceState::CopyDest);
                },
                [argumentBytes](const Reset& data, RenderGraphPassContext& pass)
                {
                    auto* src = pass.GetBuffer(data.src);
                    auto* dst = pass.GetBuffer(data.dst);
                    if (!src || !dst)
                    {
                        pass.MarkExecutionFailed("Missing virtual geometry reset buffer");
                        return;
                    }
                    pass.Commands().CopyBuffer(src, dst, 0, 0, argumentBytes);
                });
        }
        struct Cull
        {
            RGBufferHandle camera;
            RGBufferHandle clusters;
            RGBufferHandle arguments;
        };
        graph.AddPass<Cull>("CullVirtualGeometry", RenderGraphPassType::Compute,
            [&](RenderGraphBuilder& builder, Cull& data)
            {
                data.camera = builder.Read(camera, RHIResourceState::ShaderResource, RHIShaderStage::Compute);
                data.clusters = builder.Read(clusters, RHIResourceState::ShaderResource, RHIShaderStage::Compute);
                data.arguments = atomicCompact
                    ? builder.ReadWrite(arguments, MakeRGAccessDesc(
                        RHIResourceState::UnorderedAccess, RHIShaderStage::Compute))
                    : builder.Write(arguments, MakeRGAccessDesc(
                        RHIResourceState::UnorderedAccess, RHIShaderStage::Compute, RHIDiscardIntent::Discard));
            },
            [&](const Cull& data, RenderGraphPassContext& pass)
            {
                auto* clusterWords = pass.GetBuffer(data.clusters);
                auto* argumentWords = pass.GetBuffer(data.arguments);
                auto* viewBuffer = pass.GetBuffer(data.camera);
                if (!clusterWords || !argumentWords || !viewBuffer)
                {
                    pass.MarkExecutionFailed("Virtual geometry cull buffers unavailable");
                    return;
                }
                RHIDescriptorSetDesc desc;
                desc.SetLayout(setLayout.Get()).BindBuffer(0, clusterWords).BindBuffer(1, argumentWords).BindBuffer(2, viewBuffer);
                const auto set = device->CreateDescriptorSet(desc);
                if (!set || !set->IsReadyForBinding(setLayout.Get()) ||
                    !pass.RetainSubmissionResource(Ref<RefCounted>(set)))
                {
                    pass.MarkExecutionFailed("Virtual geometry cull descriptor unavailable");
                    return;
                }
                auto& commands = pass.Commands();
                commands.SetPipeline(cullPipeline.Get());
                commands.SetDescriptorSet(0, set.Get());
                commands.Dispatch((drawCount + 63) / 64, 1, 1);
            });

        StableProgram scan, merge;
        RHIBufferRef sourceBuffer, stableIndexReadback, stableDrawReadback;
        auto drawArguments = arguments;
        auto indirectSize = size;
        const uint64 indexBytes = work.original.size() * sizeof(uint32);
        const uint64 drawBytes = (uint64(blocks) + uint64(work.compact)) * DrawStride;
        if (stable)
        {
            const auto compile = [&](bool mergeBlocks)
            {
                const std::string code = std::string(mergeBlocks ? "#define RVX_MERGE 1\n" :
                                                                   "#define RVX_MERGE 0\n") + StableShader;
                return CompileShader(*device, *compiler, RHIShaderStage::Compute, code.c_str(), "CSMain", "cs_6_0",
                                     mergeBlocks ? "StableCommands.hlsl" : "StableIndices.hlsl");
            };
            ASSERT_TRUE(scan.Init(*device, compile(false).Get(), false));
            std::vector<std::array<uint32, 4>> source(work.sourceLeaves.size());
            for (size_t i = 0; i < source.size(); ++i)
                source[i] = {work.original[3*i], work.original[3*i+1], work.original[3*i+2], work.sourceLeaves[i]};
            sourceBuffer = Upload(*device, source.data(), source.size()*sizeof(source[0]), sizeof(source[0]),
                                  RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource, "StableSources");
            stableIndexReadback = Readback(*device, indexBytes, "StableIndexCheck");
            stableDrawReadback = Readback(*device, drawBytes, "StableCommandCheck");
            ASSERT_TRUE(sourceBuffer && stableIndexReadback && stableDrawReadback);
            RHIBufferDesc indexDesc;
            indexDesc.size = indexBytes;
            indexDesc.stride = sizeof(uint32);
            indexDesc.usage = RHIBufferUsage::Structured | RHIBufferUsage::UnorderedAccess |
                              RHIBufferUsage::Index | RHIBufferUsage::CopySrc;
            indexDesc.debugName = "StableIndices";
            indices = graph.CreateBuffer(indexDesc);
            auto blockDesc = argumentDesc;
            blockDesc.size = uint64(blocks) * DrawStride;
            blockDesc.debugName = "StableBlocks";
            drawArguments = graph.CreateBuffer(blockDesc);
            scan.Add(graph, *device, blocks, arguments, drawArguments,
                     graph.ImportBuffer(sourceBuffer, RHIResourceState::ShaderResource), indices);
            if (work.compact)
            {
                ASSERT_TRUE(merge.Init(*device, compile(true).Get(), true));
                const auto fixed = drawArguments;
                blockDesc.size = drawBytes;
                blockDesc.debugName = "StableDrawCount";
                drawArguments = graph.CreateBuffer(blockDesc);
                merge.Add(graph, *device, 1, fixed, drawArguments);
            }
            indirectSize.drawCount = blocks;
        }
        AddRasterComparisonPasses(graph, vertices, reference, arguments, *rasterPipeline, direct,
                                  false, size, camera, *device, *viewLayout, surfaces);
        AddRasterComparisonPasses(graph, vertices, indices, drawArguments, *rasterPipeline, indirect,
                                  true, indirectSize, camera, *device, *viewLayout, surfaces);
        if (stable)
        {
            AddStableReadback(graph, "ReadStableIndices", indices, stableIndexReadback, indexBytes);
            AddStableReadback(graph, "ReadStableCommands", drawArguments, stableDrawReadback, drawBytes);
        }
        const auto argumentDestination = graph.ImportBuffer(argumentReadback, RHIResourceState::CopyDest);
        struct CopyArguments
        {
            RGBufferHandle arguments;
            RGBufferHandle destination;
        };
        graph.AddPass<CopyArguments>("CopyVirtualGeometryArguments", RenderGraphPassType::Copy,
            [&](RenderGraphBuilder& builder, CopyArguments& data)
            {
                data.arguments = builder.Read(arguments, RHIResourceState::CopySource);
                data.destination = builder.Write(argumentDestination, RHIResourceState::CopyDest);
                builder.SetExportState(argumentDestination, RHIResourceState::CopyDest);
            },
            [argumentBytes](const CopyArguments& data, RenderGraphPassContext& pass)
            {
                auto* source = pass.GetBuffer(data.arguments);
                auto* destination = pass.GetBuffer(data.destination);
                if (!source || !destination)
                {
                    pass.MarkExecutionFailed("Virtual geometry command readback unavailable");
                    return;
                }
                pass.Commands().CopyBuffer(source, destination, 0, 0, argumentBytes);
            });

        RenderGraphCompileOptions options;
        options.queuePolicy = RGQueuePolicy::GraphicsOnly;
        options.capabilities = caps;
        options.hasCapabilitySnapshot = true;
        RenderGraphValidationAccess::Compile(graph, options);
        ASSERT_TRUE(graph.GetCompileStats().compileValid);
        ASSERT_TRUE(context.BeginFrame());
        RenderGraphValidationAccess::Execute(graph, *context.GetGraphicsContext());
        size_t passIndex = 0;
        if ((atomicCompact && !graph.DidPassSucceed(passIndex++, "ResetVirtualGeometryCount")) ||
            !graph.DidPassSucceed(passIndex++, "CullVirtualGeometry") ||
            (stable && !graph.DidPassSucceed(passIndex++, "StableTriangleScan")) ||
            (stable && work.compact && !graph.DidPassSucceed(passIndex++, "StableCommandScan")) ||
            !graph.DidPassSucceed(passIndex++, "DrawVirtualGeometryDirect") ||
            !graph.DidPassSucceed(passIndex++, "CopyVirtualGeometryDirect") ||
            !graph.DidPassSucceed(passIndex++, "DrawVirtualGeometryIndirect") ||
            !graph.DidPassSucceed(passIndex++, "CopyVirtualGeometryIndirect") ||
            (stable && !graph.DidPassSucceed(passIndex++, "ReadStableIndices")) ||
            (stable && !graph.DidPassSucceed(passIndex++, "ReadStableCommands")) ||
            !graph.DidPassSucceed(passIndex++, "CopyVirtualGeometryArguments") ||
            graph.GetRecordedPassCount() != passIndex)
        {
            EXPECT_TRUE(context.AbortFrame());
            RenderGraphValidationAccess::Reset(graph);
            FAIL() << "Missing or unsuccessful resident pass at index " << (passIndex-1);
        }
        const bool adopted = context.AdoptRenderGraphExecution(RenderGraphValidationAccess::TakeExecution(graph));
        if (!adopted)
            EXPECT_TRUE(context.AbortFrame());
        ASSERT_TRUE(adopted);
        RenderGraphValidationAccess::Reset(graph);
        ASSERT_NE(context.EndFrame().value, 0u);
        ASSERT_TRUE(context.DrainForShutdown());

        std::vector<IndirectDrawIndexedCommand> actual(drawCount + uint32(atomicCompact));
        ASSERT_NO_FATAL_FAILURE(ReadBytes(argumentReadback, actual));
        if (atomicCompact)
        {
            const uint32 count = actual.front().indexCount;
            ASSERT_LE(count, drawCount);
            actual.resize(count+1u);
            actual.erase(actual.begin());
            // Atomic order is unconstrained. Verify every command in source
            // order while comparing the original GPU render without sorting.
            std::sort(actual.begin(), actual.end(), [](const auto& a, const auto& b) {
                return a.firstIndex < b.firstIndex;
            });
        }
        uint32 visible = 0;
        uint64 indexCount = 0;
        size_t source = 0;
        for (size_t i = 0; i < actual.size(); ++i)
        {
            if (atomicCompact)
            {
                ASSERT_NE(actual[i].indexCount, 0u);
                while (source < work.clusters.size() &&
                       work.clusters[source].firstTriangle * 3u < actual[i].firstIndex)
                    ++source;
            }
            ASSERT_LT(source, work.clusters.size());
            const auto& leaf = work.clusters[source++];
            ASSERT_LT(leaf.firstTriangle, work.ordered.size() / 3);
            ASSERT_LE(leaf.triangleCount, work.ordered.size() / 3 - leaf.firstTriangle);
            ASSERT_EQ(actual[i].firstIndex, 3u * leaf.firstTriangle) << i;
            ASSERT_EQ(actual[i].instanceCount, 1u);
            ASSERT_EQ(actual[i].vertexOffset, 0);
            ASSERT_EQ(actual[i].firstInstance, 0u);
            ASSERT_TRUE(actual[i].indexCount == 0u || actual[i].indexCount == 3u * leaf.triangleCount) << i;
            visible += actual[i].indexCount != 0;
            indexCount += actual[i].indexCount;
        }
        if (stable)
        {
            std::vector<IndirectDrawIndexedCommand> draws(blocks + uint32(work.compact));
            std::vector<uint32> stableIndices(work.original.size());
            ASSERT_NO_FATAL_FAILURE(ReadBytes(stableDrawReadback, draws));
            ASSERT_NO_FATAL_FAILURE(ReadBytes(stableIndexReadback, stableIndices));
            ASSERT_TRUE(CheckStableDraws(work.original, work.sourceLeaves, actual, stableIndices, draws, work.compact));
            std::cout << "RVX_VG_STABLE " << (work.compact ? draws.front().indexCount : blocks) << ' '
                      << Hash::FormatSHA256Digest(Hash::ComputeSHA256(stableIndices.data(), indexBytes))
                      << ' ' << Hash::FormatSHA256Digest(Hash::ComputeSHA256(draws.data(), drawBytes)) << '\n';
        }

        std::vector<uint8> directColor(imageBytes), indirectColor(imageBytes);
        std::vector<float32> directDepth(width*height), indirectDepth(width*height);
        ASSERT_NO_FATAL_FAILURE(ReadBytes(direct.color, directColor));
        ASSERT_NO_FATAL_FAILURE(ReadBytes(indirect.color, indirectColor));
        ASSERT_NO_FATAL_FAILURE(ReadBytes(direct.depth, directDepth));
        ASSERT_NO_FATAL_FAILURE(ReadBytes(indirect.depth, indirectDepth));
        if (surfaceMode)
        {
            ASSERT_NO_FATAL_FAILURE(CompareSurfaces(work, direct, indirect, directDepth, indirectDepth, surfaceOutput));
        }
        else
        {
            ASSERT_EQ(directColor, indirectColor);
            ASSERT_EQ(directDepth, indirectDepth);
            ASSERT_EQ(std::memcmp(directDepth.data(), indirectDepth.data(), imageBytes), 0);
        }

        if (width == 64)
        {
            constexpr std::array<uint32, 4> expected{6, 0, 3, 0};
            ASSERT_EQ(actual.size(), expected.size());
            for (size_t i = 0; i < actual.size(); ++i)
                EXPECT_EQ(actual[i].indexCount, expected[i]);
            EXPECT_GT(std::count(directDepth.begin(), directDepth.end(), 0.25f), 100);
            EXPECT_GT(std::count(directDepth.begin(), directDepth.end(), 0.50f), 100);
            EXPECT_GT(std::count(directDepth.begin(), directDepth.end(), 1.0f), 100);
        }
        size_t covered = 0;
        for (size_t i = 0; i < directDepth.size(); ++i)
        {
            if (!(directDepth[i] >= 0.0f && directDepth[i] <= 1.0f))
                FAIL() << "Non-finite or invalid depth at pixel " << i;
            const bool foreground = directDepth[i] != 1.0f;
            covered += foreground;
            if (!surfaceMode && directColor[i * 4] != (foreground ? 255u : 0u))
                FAIL() << "Color and depth coverage differ at pixel " << i;
        }
        ASSERT_GT(covered, 100u);
        const auto diagnostics = device->GetNativeValidationDiagnostics();
        EXPECT_TRUE(diagnostics.available && diagnostics.enabled && diagnostics.readComplete);
        EXPECT_EQ(diagnostics.warningCount, 0u);
        EXPECT_EQ(diagnostics.errorCount, 0u);
        EXPECT_EQ(diagnostics.corruptionCount, 0u);
        std::cout << "RVX_VG_RESULT " << drawCount << ' ' << visible << ' ' << indexCount / 3 << ' ' << covered
                  << ' ' << Hash::FormatSHA256Digest(Hash::ComputeSHA256(actual.data(), actual.size()*DrawStride))
                  << ' ' << Hash::FormatSHA256Digest(Hash::ComputeSHA256(directDepth.data(), imageBytes))
                  << ' ' << Hash::FormatSHA256Digest(Hash::ComputeSHA256(directColor.data(), imageBytes))
                  << '\n';
        if (depthOutput && !::testing::Test::HasFailure())
            *depthOutput = std::move(directDepth);
    }

    inline void Run(RHIBackendType backend)
    {
        // Use an independent original order. Recover the raster index stream
        // through the same validated sidecar representation as an offline cook.
        constexpr std::array<uint32, 5> sourceOrder{3, 1, 4, 2, 0};
        std::array<uint32, Indices.size()> original{};
        for (size_t i = 0; i < sourceOrder.size(); ++i)
            std::copy_n(Indices.begin() + 3*i, 3, original.begin() + 3*sourceOrder[i]);
        auto mesh = std::make_shared<Mesh>();
        std::vector<Vec3> sourcePositions;
        for (const auto& p : Positions)
            sourcePositions.emplace_back(p[0], p[1], p[2]);
        mesh->SetPositions(sourcePositions);
        mesh->SetIndices(std::vector<uint32>(original.begin(), original.end()));
        SubMesh section;
        section.indexCount = static_cast<uint32>(original.size());
        mesh->AddSubMesh(section);
        const std::vector<Resource::CookedMeshRecord> meshes{{{mesh}}};
        Resource::VirtualGeometryArtifact artifact;
        Hash::SHA256Hasher hasher;
        hasher.Update(Positions.data(), sizeof(Positions));
        hasher.Update(original.data(), sizeof(original));
        artifact.meshDigest = hasher.FinalizeDigest();
        artifact.clusterSize = 64;
        artifact.clusters.assign(Clusters.begin(), Clusters.end());
        artifact.sourceTriangles.assign(sourceOrder.begin(), sourceOrder.end());
        std::string error;
        std::vector<uint8> encoded;
        ASSERT_TRUE(Resource::SerializeVirtualGeometryArtifact(artifact, meshes, encoded, error)) << error;
        Resource::VirtualGeometryArtifact decoded;
        ASSERT_TRUE(Resource::DeserializeVirtualGeometryArtifact(
            encoded, artifact.meshDigest, meshes, decoded, error)) << error;
        ASSERT_EQ(decoded.clusters.size(), Clusters.size());
        ASSERT_EQ(decoded.sourceTriangles.size(), sourceOrder.size());
        std::array<uint32, Indices.size()> ordered{};
        for (size_t i = 0; i < decoded.sourceTriangles.size(); ++i)
            std::copy_n(original.begin() + 3*decoded.sourceTriangles[i], 3, ordered.begin() + 3*i);
        ASSERT_EQ(ordered, Indices);
        Workload work;
        work.positions.assign(Positions.begin(), Positions.end());
        work.original.assign(original.begin(), original.end());
        work.ordered.assign(ordered.begin(), ordered.end());
        work.clusters = std::move(decoded.clusters);
        RunWorkload(backend, work, 64, 32);
    }
}
