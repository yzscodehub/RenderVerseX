#pragma once

#include "Common/VirtualGeometryNative.h"
#include "Core/Hash/SHA256.h"
#include "Core/MathTypes.h"
#include "EngineDevelopmentComposition/EngineDevelopmentComposition.h"
#include "Passes/VirtualGeometryCapture.h"
#include "Passes/VirtualGeometryRaster.h"
#include "Resources/RenderResourceRegistry.h"
#include "Resources/RenderRetirementQueue.h"
#include "Resources/RenderSubmissionTracker.h"
#include "Resources/RenderUploadProcessor.h"
#include "Runtime/RenderResourceGateway.h"
#include "ShaderContracts/ShaderProgramProvider.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace RVX::Test::VirtualGeometryRasterNative
{
    namespace Native = VirtualGeometryNative;
    constexpr uint32 Width = 64, Height = 32, Pixels = Width * Height;
    constexpr uint32 Blocks = 4, Faces = 3 * 256 + 37, Leaves = 71;
    constexpr uint32 Words = Faces * 3;
    static_assert(Native::DrawStride == 20);
    constexpr std::array<float32, 16> Rows{
        0.5f, 0, 0, 0.5f, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};

    struct Reference
    {
        std::array<uint32, Leaves> visible{};
        std::array<uint32, Blocks> counts{};
        std::array<uint32, Words> compact{};
    };

    inline ResourceUploadRequestCreateInfo MakeMesh(AssetId asset, RenderResourceHandle handle,
                                                      Reference& cpu, bool prior = false)
    {
        using Point = Native::Position;
        std::vector<Point> vertices(Words);
        std::vector<uint32> original(Words);
        std::vector<VirtualGeometryUploadLeaf> leaves(Leaves);
        std::vector<VirtualGeometryUploadTriangle> faces(Faces);
        for (uint32 i = 0; i < Leaves; ++i)
        {
            // An independent visibility oracle. Each shape occupies a separate
            // screen region. Only the final source face straddles the near plane.
            cpu.visible[i] = (i < 16 && i % 2 == 0) || (i >= 32 && i < 64) ||
                             i == 64 || i == 67 || i == 70;
            // Force an observable visibility change across a same-handle replacement.
            if (prior && i == 0) cpu.visible[i] = 0;
            leaves[i].boundsMin.fill(4.0f);
            leaves[i].boundsMax.fill(-4.0f);
            leaves[i].pageIndex = i < 32 ? 7u : 8u;
        }
        for (uint32 i = 0; i < Faces; ++i)
        {
            const uint32 block = i / 256, lane = i % 256;
            // Interleave the leaves in source order. Block 1 is empty after
            // culling; block 2 keeps all 256. Tail lane 36 must still emit.
            const uint32 id = block == 0 ? (lane * 5 + 3) % 16 :
                              block == 1 ? 16 + (lane * 7 + 1) % 16 :
                              block == 2 ? 32 + (lane * 11 + 7) % 32 :
                              lane == 36 ? 70 : 64 + lane % 6;
            auto& leaf = leaves[id];
            auto& face = faces[i];
            face.leafIndex = id;
            ++leaf.triangleCount;
            float32 left = -0.875f, right = -0.375f, bottom = -0.75f, top = 0.75f, z = 0.25f;
            if (!cpu.visible[id])
            {
                // Some right-side rejects would survive an identity transform.
                switch (id % 4)
                {
                case 0: z = -0.25f; break;
                case 1: left = 1.125f; right = 1.375f; break;
                case 2: z = 1.25f; break;
                default: left = -1.375f; right = -1.125f; break;
                }
            }
            else if (block == 2) { left = 0.375f; right = 0.875f; z = 0.5f; }
            else if (block == 3)
            {
                left = -0.3125f; right = 0.3125f;
                if (id == 70) { bottom = -0.375f; top = 0.875f; z = 0.375f; }
                else { bottom = -0.9375f; top = -0.5f; z = 0.75f; }
            }
            const std::array<Point, 3> clip{{
                {left, bottom, id == 70 ? -0.5f : z}, {right, bottom, z},
                {(left + right) * 0.5f, top, z}}};
            for (uint32 k = 0; k < 3; ++k)
            {
                // Every source corner has a unique R32 index. An unstable or
                // sorted compaction cannot pass just by drawing identical faces.
                // Also change all three R32 indices of a face visible in both
                // versions, in a block unaffected by the visibility change.
                const uint32 rotation = prior && i == 512 ? 1u : 0u;
                const uint32 index = 3 * ((113 * i) % Faces) + (k + i + rotation) % 3;
                auto& point = vertices[index];
                point = clip[k];
                point[0] = point[0] * 2 - 1;
                for (uint32 axis = 0; axis < 3; ++axis)
                {
                    leaf.boundsMin[axis] = (std::min)(leaf.boundsMin[axis], point[axis]);
                    leaf.boundsMax[axis] = (std::max)(leaf.boundsMax[axis], point[axis]);
                }
                original[3 * i + k] = face.indices[k] = index;
                if (cpu.visible[id]) cpu.compact[block * 768 + cpu.counts[block]++] = index;
            }
        }

        MeshUploadPayload mesh;
        mesh.createInfo.vertexCount = vertices.size();
        mesh.createInfo.indexCount = original.size();
        mesh.createInfo.boundsMin = Vec3(-4.0f);
        mesh.createInfo.boundsMax = Vec3(4.0f);
        mesh.submeshes.push_back({0, Words, 0});
        const auto append = [&mesh]<typename T>(const std::vector<T>& records)
        {
            const size_t offset = mesh.bytes.size(), bytes = records.size() * sizeof(T);
            mesh.bytes.resize(offset + bytes);
            std::memcpy(mesh.bytes.data() + offset, records.data(), bytes);
            return UploadByteRange{offset, bytes, sizeof(T)};
        };
        mesh.positionRange = append(vertices);
        mesh.indexRange = append(original);
        auto& vg = mesh.virtualGeometry.emplace();
        // Synthetic identities for this fixture, independent of any cook.
        vg.modelDigest = Hash::ComputeSHA256(vertices.data(), vertices.size() * sizeof(Point));
        vg.meshDigest = Hash::ComputeSHA256(original.data(), original.size() * sizeof(uint32));
        vg.directoryDigest = Hash::ComputeSHA256(leaves.data(), leaves.size() * sizeof(VirtualGeometryUploadLeaf));
        vg.meshIndex = 2;
        vg.materialId = 0;
        vg.streamGeneration = 11;
        vg.firstPage = 7;
        vg.pageCount = 2;
        vg.leaves = append(leaves);
        vg.triangles = append(faces);
        ResourceUploadRequestCreateInfo info;
        info.schemaVersion = RVX_RESOURCE_UPLOAD_REQUEST_SCHEMA_VERSION_V6;
        info.sequence = 1;
        info.assetId = asset;
        info.handle = handle;
        info.kind = RenderResourceKind::Mesh;
        info.declaredPayloadBytes = mesh.bytes.size() + sizeof(MeshUploadSubmesh);
        info.payload = std::move(mesh);
        return info;
    }

    // Match the existing direct raster helper, with the product's required
    // recording guard in the dependent indirect draw callback.
    inline void AddIndirect(RenderGraph& graph, IRHIDevice& device,
        const VirtualGeometryRasterOutput& output, RGBufferHandle vertices, RGBufferHandle camera,
        RHIPipeline& pipeline, RHIDescriptorSetLayout& layout, const Native::RasterReadbacks& readbacks,
        std::shared_ptr<VirtualGeometryCapture> capture = {})
    {
        const RHIClearColor clear{0, 0, 0, 1};
        auto colorDesc = RHITextureDesc::RenderTarget(Width, Height, RHIFormat::RGBA8_UNORM);
        colorDesc.optimizedClearValue = RHIOptimizedClearValue::Color(clear);
        colorDesc.usage = colorDesc.usage | RHITextureUsage::CopySrc;
        auto depthDesc = RHITextureDesc::DepthStencil(Width, Height, RHIFormat::D32_FLOAT);
        depthDesc.optimizedClearValue = RHIOptimizedClearValue::DepthStencil({1.0f, 0});
        depthDesc.usage = depthDesc.usage | RHITextureUsage::CopySrc;
        const auto color = graph.CreateTexture(colorDesc);
        const auto depth = graph.CreateTexture(depthDesc);
        struct Draw
        {
            RGTextureViewHandle color, depth;
            RGBufferHandle camera, vertices, indices, arguments;
        };
        graph.AddPass<Draw>("DrawVirtualGeometryProduct", RenderGraphPassType::Graphics,
            [&](RenderGraphBuilder& b, Draw& d)
            {
                RHITextureViewDesc view;
                view.type = RHITextureViewType::RenderTarget;
                view.format = RHIFormat::RGBA8_UNORM;
                d.color = b.Write(b.CreateTextureView(color, view),
                    MakeRGAccessDesc(RHIResourceState::RenderTarget, RHIShaderStage::Pixel, RHIDiscardIntent::Discard));
                view.type = RHITextureViewType::DepthStencil;
                view.format = RHIFormat::D32_FLOAT;
                view.subresourceRange.aspect = RHITextureAspect::Depth;
                d.depth = b.Write(b.CreateTextureView(depth, view),
                    MakeRGAccessDesc(RHIResourceState::DepthWrite, RHIShaderStage::Pixel, RHIDiscardIntent::Discard));
                d.camera = b.Read(camera, RHIResourceState::ShaderResource, RHIShaderStage::Vertex);
                d.vertices = b.Read(vertices, RHIResourceState::VertexBuffer);
                d.indices = b.Read(output.indices, RHIResourceState::IndexBuffer);
                d.arguments = b.Read(output.arguments, RHIResourceState::IndirectArgument);
            },
            [output, &device, &layout, &pipeline, clear, capture](const Draw& d, RenderGraphPassContext& pass)
            {
                if (!output.ReadyForDraw())
                {
                    pass.MarkExecutionFailed("Production virtual geometry commands unavailable");
                    return;
                }
                auto* rtv = pass.GetTextureView(d.color);
                auto* dsv = pass.GetTextureView(d.depth);
                auto* viewRows = pass.GetBuffer(d.camera);
                auto* vb = pass.GetBuffer(d.vertices);
                auto* ib = pass.GetBuffer(d.indices);
                auto* args = pass.GetBuffer(d.arguments);
                if (!rtv || !dsv || !viewRows || !vb || !ib || !args)
                {
                    pass.MarkExecutionFailed("Production virtual geometry raster resources unavailable");
                    return;
                }
                RHIDescriptorSetDesc desc;
                desc.SetLayout(&layout).BindBuffer(0, viewRows);
                const auto set = device.CreateDescriptorSet(desc);
                if (!set || !set->IsReadyForBinding(&layout) || !pass.RetainSubmissionResource(Ref<RefCounted>(set)))
                {
                    pass.MarkExecutionFailed("Production virtual geometry view descriptor unavailable");
                    return;
                }
                RHIRenderPassDesc target;
                target.AddColorAttachment(rtv, RHILoadOp::Clear, RHIStoreOp::Store, clear);
                target.SetDepthStencil(dsv, RHILoadOp::Clear, RHIStoreOp::Store, 1.0f);
                target.SetRenderArea(0, 0, Width, Height);
                auto& commands = pass.Commands();
                commands.BeginRenderPass(target);
                commands.SetViewport({0, 0, float32(Width), float32(Height), 0, 1});
                commands.SetScissor({0, 0, Width, Height});
                commands.SetPipeline(&pipeline);
                commands.SetDescriptorSet(0, set.Get());
                commands.SetVertexBuffer(0, vb);
                commands.SetIndexBuffer(ib, RHIFormat::R32_UINT);
                commands.DrawIndexedIndirect(args, 0, output.blockCount, Native::DrawStride);
                commands.EndRenderPass();
                if (capture && !capture->MarkDrawRecorded(ib, args, output.blockCount))
                    pass.MarkExecutionFailed("Production virtual geometry draw identity mismatch");
            });
        struct Copy
        {
            RGTextureHandle src[2];
            RGBufferHandle dst[2];
        };
        const RGTextureHandle src[]{color, depth};
        const RGBufferHandle dst[]{graph.ImportBuffer(readbacks.color, RHIResourceState::CopyDest),
                                   graph.ImportBuffer(readbacks.depth, RHIResourceState::CopyDest)};
        graph.AddPass<Copy>("ReadVirtualGeometryProduct", RenderGraphPassType::Copy, RenderGraphQueueAffinity::Graphics,
            [&](RenderGraphBuilder& b, Copy& d)
            {
                for (uint32 i = 0; i < 2; ++i)
                {
                    d.src[i] = b.Read(src[i], RHIResourceState::CopySource);
                    d.dst[i] = b.Write(dst[i], RHIResourceState::CopyDest);
                    b.SetExportState(d.dst[i], RHIResourceState::CopyDest);
                }
            },
            [](const Copy& d, RenderGraphPassContext& pass)
            {
                RHIBufferTextureCopyDesc copy;
                copy.bufferRowPitch = Width * 4;
                copy.bufferImageHeight = Height;
                copy.textureRegion = {0, 0, Width, Height};
                for (uint32 i = 0; i < 2; ++i)
                {
                    auto* texture = pass.GetTexture(d.src[i]);
                    auto* buffer = pass.GetBuffer(d.dst[i]);
                    if (!texture || !buffer)
                    {
                        pass.MarkExecutionFailed("Production virtual geometry raster readback unavailable");
                        return;
                    }
                    pass.Commands().CopyTextureToBuffer(texture, buffer, copy);
                }
            });
    }

    inline void SubmitGraph(RenderContext& context, RenderGraph& graph,
                            const VirtualGeometryRasterOutput& output,
                            std::span<const char* const> passNames)
    {
        RenderGraphCompileOptions options;
        options.queuePolicy = RGQueuePolicy::GraphicsOnly;
        options.capabilities = context.GetDevice()->GetCapabilities();
        options.hasCapabilitySnapshot = true;
        RenderGraphValidationAccess::Compile(graph, options);
        ASSERT_TRUE(graph.GetCompileStats().compileValid);
        ASSERT_TRUE(context.BeginFrame());
        RenderGraphValidationAccess::Execute(graph, *context.GetGraphicsContext());
        bool success = output.ReadyForDraw() && graph.GetRecordedPassCount() == passNames.size();
        for (size_t i = 0; i < passNames.size(); ++i)
        {
            if (!graph.DidPassSucceed(i, passNames[i]))
            {
                ADD_FAILURE() << "Missing or failed " << passNames[i];
                success = false;
            }
        }
        if (!success || !context.AdoptRenderGraphExecution(RenderGraphValidationAccess::TakeExecution(graph)))
        {
            EXPECT_TRUE(context.AbortFrame());
            RenderGraphValidationAccess::Reset(graph);
            FAIL() << "Virtual geometry recording was not accepted";
        }
        RenderGraphValidationAccess::Reset(graph);
        ASSERT_NE(context.EndFrame().value, 0u);
        ASSERT_TRUE(context.WaitIdle());
    }

    enum class CaptureCase : uint8 { Exact, WrongFrame, WrongRequest };

    struct CaptureChecks
    {
        uint32 repeatedResolve = 0;
        uint32 wrongIdentity = 0;
    };

    // This is a real offscreen submission. Frame, request, object and material
    // IDs are synthetic fixture identities; no swapchain presentation is claimed.
    inline void CaptureFrame(RenderContext& context, const RenderResourceRegistry& registry,
        VirtualGeometryRaster& raster, RenderResourceHandle handle, const Mat4& transform,
        const RHIBufferRef& rows, RHIPipeline& pipeline, RHIDescriptorSetLayout& view,
        const Reference& cpu, uint64 frame, CaptureCase mode, CaptureChecks& checks,
        VirtualGeometryEvidence& result)
    {
        SCOPED_TRACE(frame);
        auto& device = *context.GetDevice();
        const auto streams = registry.ResolveVirtualGeometryBuffers(handle);
        const auto mesh = registry.ResolveMeshBuffers(handle);
        ASSERT_TRUE(streams && mesh.IsValid());
        const auto& vg = streams->metadata;
        VirtualGeometryEvidence id;
        id.frameSequence = frame;
        id.requestId = 6400 + frame;
        id.objectId = 65;
        id.meshAssetId = registry.GetExactAssetId(handle).value;
        id.materialAssetId = 77;
        id.meshContentRevision = registry.GetContentRevision(handle);
        id.streamGeneration = vg.streamGeneration;
        id.meshIndex = vg.meshIndex;
        id.materialId = vg.materialId;
        id.firstPage = vg.firstPage;
        id.pageCount = vg.pageCount;
        id.leafCount = Leaves;
        id.sourceTriangles = Faces;
        id.vertexCount = Words;
        id.submittedCommands = Blocks;
        id.modelDigest = vg.modelDigest;
        id.meshDigest = vg.meshDigest;
        id.directoryDigest = vg.directoryDigest;

        RenderGraph graph;
        RenderGraphValidationAccess::SetDevice(graph, &device);
        VirtualGeometryRasterOutput output;
        ASSERT_TRUE(raster.AddPasses(graph, registry, handle, id.meshContentRevision, Mat4(1.0f), transform, output));
        RHIBufferAccessSnapshot access;
        ASSERT_TRUE(registry.ResolveMeshBufferAccess(mesh.positionBuffer, access));
        const auto vb = graph.ImportBuffer(RHIBufferRef(mesh.positionBuffer), access);
        graph.SetExportAccess(vb, access.uniformAccess);
        const auto camera = graph.ImportBuffer(rows, RHIResourceState::ShaderResource);
        Native::RasterReadbacks images{Native::Readback(device, Pixels * 4, "VG64CaptureColor"),
                                       Native::Readback(device, Pixels * 4, "VG64CaptureDepth")};
        ASSERT_TRUE(images.color && images.depth);
        auto capture = std::make_shared<VirtualGeometryCapture>();
        AddIndirect(graph, device, output, vb, camera, pipeline, view, images, capture);
        ASSERT_TRUE(capture->AddReadback(graph, device, output, id));
        constexpr std::array<const char*, 5> passes{
            "VirtualGeometryCullLeaves", "VirtualGeometryCompactTriangles", "DrawVirtualGeometryProduct",
            "ReadVirtualGeometryProduct", "VirtualGeometryCaptureReadback"};
        ASSERT_NO_FATAL_FAILURE(SubmitGraph(context, graph, output, passes));

        if (mode != CaptureCase::Exact)
        {
            result = id;
            ASSERT_FALSE(capture->ResolveAfterIdle(frame + (mode == CaptureCase::WrongFrame),
                id.requestId + (mode == CaptureCase::WrongRequest), result));
            ASSERT_EQ(result.frameSequence, 0u);
            ASSERT_TRUE(result.visibleLeafWords.empty());
            ASSERT_FALSE(capture->ResolveAfterIdle(frame, id.requestId, result));
            ++checks.wrongIdentity;
            return;
        }
        ASSERT_TRUE(capture->ResolveAfterIdle(frame, id.requestId, result));
        EXPECT_EQ(result.frameSequence, id.frameSequence);
        EXPECT_EQ(result.requestId, id.requestId);
        EXPECT_EQ(result.meshContentRevision, id.meshContentRevision);
        EXPECT_EQ(result.streamGeneration, id.streamGeneration);
        EXPECT_EQ(result.meshDigest, id.meshDigest);
        EXPECT_EQ(result.directoryDigest, id.directoryDigest);
        std::vector<uint32> expectedMask((Leaves + 31u) / 32u);
        for (uint32 i = 0; i < Leaves; ++i)
            expectedMask[i / 32u] |= cpu.visible[i] << (i % 32u);
        EXPECT_EQ(result.visibleLeafWords, expectedMask);
        EXPECT_EQ(result.visibleLeaves, std::count(cpu.visible.begin(), cpu.visible.end(), 1u));
        EXPECT_EQ(result.visibilityDigest, Hash::ComputeSHA256(cpu.visible.data(), sizeof(cpu.visible)));

        // The production digest covers only valid prefixes. Build the byte
        // sequence independently, without using a single GPU-provided count.
        std::array<IndirectDrawIndexedCommand, Blocks> expectedDraws{};
        std::vector<uint32> prefixes;
        for (uint32 block = 0; block < Blocks; ++block)
        {
            const auto first = block * 768;
            expectedDraws[block] = {cpu.counts[block], 1, first, 0, 0};
            const auto start = cpu.compact.begin() + first;
            prefixes.insert(prefixes.end(), start, start + cpu.counts[block]);
        }
        EXPECT_EQ(result.nonEmptyCommands, 3u);
        EXPECT_EQ(result.visibleTriangles, prefixes.size() / 3);
        EXPECT_EQ(result.commandDigest, Hash::ComputeSHA256(expectedDraws.data(), sizeof(expectedDraws)));
        EXPECT_EQ(result.indexDigest, Hash::ComputeSHA256(prefixes.data(), prefixes.size() * sizeof(uint32)));
        auto duplicate = result;
        ASSERT_FALSE(capture->ResolveAfterIdle(frame, id.requestId, duplicate));
        EXPECT_EQ(duplicate.frameSequence, 0u);
        EXPECT_TRUE(duplicate.visibleLeafWords.empty());
        EXPECT_EQ(duplicate.indexDigest, Hash::SHA256Digest{});
        ++checks.repeatedResolve;
    }

    inline void CheckRasterRounding(RenderContext& context, const RenderResourceRegistry& registry,
        VirtualGeometryRaster& raster, RenderResourceHandle handle, uint64 revision,
        const MeshUploadPayload& payload, const Reference& ordinary,
        IShaderCompiler& compiler, RHIGraphicsPipelineDesc pipelineDesc, RHIDescriptorSetLayout& view)
    {
        auto& device = *context.GetDevice();
        constexpr float32 translation = 33'554'432.0f;
        Mat4 world(1.0f), projection(1.0f);
        world[0][0] = 1.5f;
        world[3][0] = translation;
        projection[0][0] = 0.625f;
        projection[3][0] = -0.625f * translation;
        // Leaf 1's local x = 1.25..1.75. The combined transform
        // rejects it, while the rounded world positions span the right plane.
        ASSERT_GT((projection * world)[0][0] * 1.25f, 1.0f);
        constexpr const char* vertex = R"(
            StructuredBuffer<float4> Rows : register(t0);
            float4 VSMain(float3 pos : POSITION) : SV_Position
            {
                float4 localPosition = float4(pos, 1.0);
                precise float4 worldPosition = float4(dot(Rows[0],localPosition), dot(Rows[1],localPosition),
                                                      dot(Rows[2],localPosition), dot(Rows[3],localPosition));
                precise float4 clip = float4(dot(Rows[4],worldPosition), dot(Rows[5],worldPosition),
                                             dot(Rows[6],worldPosition), dot(Rows[7],worldPosition));
                return clip;
            })";
        const auto vs = Native::CompileShader(device, compiler, RHIShaderStage::Vertex, vertex,
                                             "VSMain", "vs_6_0", "VirtualGeometryRounding.hlsl");
        ASSERT_TRUE(vs);
        pipelineDesc.vertexShader = vs.Get();
        const auto pipeline = device.CreateGraphicsPipeline(pipelineDesc);
        ASSERT_TRUE(pipeline);
        std::array<float32, 32> matrices{};
        for (uint32 row = 0; row < 4; ++row)
            for (uint32 column = 0; column < 4; ++column)
            {
                matrices[row * 4 + column] = world[column][row];
                matrices[16 + row * 4 + column] = projection[column][row];
            }
        auto rows = Native::Upload(device, matrices.data(), sizeof(matrices), 16,
            RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource, "VG64RoundingView");
        ASSERT_TRUE(rows && payload.virtualGeometry);

        Reference expected;
        for (uint32 leaf = 0; leaf < Leaves; ++leaf)
            expected.visible[leaf] = ordinary.visible[leaf] || (leaf % 2u != 0);
        const auto source = GetUploadPayloadBytes(payload);
        const auto offset = payload.virtualGeometry->triangles.offset;
        ASSERT_LE(offset + Faces * sizeof(VirtualGeometryUploadTriangle), source.size());
        for (uint32 i = 0; i < Faces; ++i)
        {
            VirtualGeometryUploadTriangle t;
            std::memcpy(&t, source.data() + offset + i * sizeof(t), sizeof(t));
            ASSERT_LT(t.leafIndex, Leaves);
            if (expected.visible[t.leafIndex])
                for (uint32 index : t.indices)
                    expected.compact[(i / 256u) * 768u + expected.counts[i / 256u]++] = index;
        }

        auto visibility = Native::Readback(device, sizeof(expected.visible), "VG64RoundingVisibility");
        auto indices = Native::Readback(device, sizeof(expected.compact), "VG64RoundingIndices");
        Native::RasterReadbacks direct{Native::Readback(device, Pixels * 4, "VG64RoundingDirectColor"),
                                       Native::Readback(device, Pixels * 4, "VG64RoundingDirectDepth")};
        Native::RasterReadbacks indirect{Native::Readback(device, Pixels * 4, "VG64RoundingIndirectColor"),
                                         Native::Readback(device, Pixels * 4, "VG64RoundingIndirectDepth")};
        ASSERT_TRUE(visibility && indices && direct.color && direct.depth && indirect.color && indirect.depth);
        const auto mesh = registry.ResolveMeshBuffers(handle);
        RHIBufferAccessSnapshot vbAccess, ibAccess;
        ASSERT_TRUE(registry.ResolveMeshBufferAccess(mesh.positionBuffer, vbAccess));
        ASSERT_TRUE(registry.ResolveMeshBufferAccess(mesh.indexBuffer, ibAccess));
        RenderGraph graph;
        RenderGraphValidationAccess::SetDevice(graph, &device);
        VirtualGeometryRasterOutput output;
        ASSERT_TRUE(raster.AddPasses(graph, registry, handle, revision, world, projection, output));
        const auto camera = graph.ImportBuffer(rows, RHIResourceState::ShaderResource);
        const auto vb = graph.ImportBuffer(RHIBufferRef(mesh.positionBuffer), vbAccess);
        const auto ib = graph.ImportBuffer(RHIBufferRef(mesh.indexBuffer), ibAccess);
        graph.SetExportAccess(vb, vbAccess.uniformAccess);
        graph.SetExportAccess(ib, ibAccess.uniformAccess);
        const Native::RasterSize size{Width, Height, Blocks, Words, false};
        Native::AddRasterComparisonPasses(graph, vb, ib, {}, *pipeline, direct, false, size,
                                          camera, device, view, {});
        AddIndirect(graph, device, output, vb, camera, *pipeline, view, indirect);
        Native::AddStableReadback(graph, "ReadVGRoundingVisibility", output.visibility, visibility, sizeof(expected.visible));
        Native::AddStableReadback(graph, "ReadVGRoundingIndices", output.indices, indices, sizeof(expected.compact));
        constexpr std::array<const char*, 8> passNames{
            "VirtualGeometryCullLeaves", "VirtualGeometryCompactTriangles",
            "DrawVirtualGeometryDirect", "CopyVirtualGeometryDirect",
            "DrawVirtualGeometryProduct", "ReadVirtualGeometryProduct",
            "ReadVGRoundingVisibility", "ReadVGRoundingIndices"};
        ASSERT_NO_FATAL_FAILURE(SubmitGraph(context, graph, output, passNames));
        std::vector<uint32> observedVisibility(Leaves), observedIndices(Words);
        ASSERT_NO_FATAL_FAILURE(Native::ReadBytes(visibility, observedVisibility));
        ASSERT_NO_FATAL_FAILURE(Native::ReadBytes(indices, observedIndices));
        EXPECT_TRUE(std::ranges::equal(observedVisibility, expected.visible));
        EXPECT_TRUE(std::ranges::equal(observedIndices, expected.compact));

        std::vector<uint32> color(Pixels), indirectColor(Pixels);
        std::vector<float32> depth(Pixels), indirectDepth(Pixels);
        ASSERT_NO_FATAL_FAILURE(Native::ReadBytes(direct.color, color));
        ASSERT_NO_FATAL_FAILURE(Native::ReadBytes(direct.depth, depth));
        ASSERT_NO_FATAL_FAILURE(Native::ReadBytes(indirect.color, indirectColor));
        ASSERT_NO_FATAL_FAILURE(Native::ReadBytes(indirect.depth, indirectDepth));
        EXPECT_EQ(Native::CountPixelDifferences(color, indirectColor), 0u);
        EXPECT_EQ(Native::CountPixelDifferences(depth, indirectDepth), 0u);
        uint32 rightHalfPixels = 0;
        for (uint32 i = 0; i < Pixels; ++i)
            rightHalfPixels += i % Width >= Width / 2 && depth[i] < 1.0f;
        EXPECT_GT(rightHalfPixels, 0u);
        ::testing::Test::RecordProperty("VGRoundingRightHalfPixels", std::to_string(rightHalfPixels));
    }

    inline void Run(RHIBackendType backend)
    {
        RenderContextConfig config;
        config.backendType = backend;
        config.enableValidation = true;
        config.allowSoftwareAdapter = NativeAllowsSoftwareAdapter();
        RenderContext context;
        if (!context.Initialize(config))
        {
            RHIDeviceDesc desc;
            desc.enableDebugLayer = true;
            auto probe = CreateNativeValidationDevice(backend, desc);
            RVX_GTEST_REQUIRE_GPU_DEVICE(probe, backend);
            FAIL() << "RenderContext initialization failed on an available device";
        }
        auto* device = context.GetDevice();
        ASSERT_TRUE(device);
        ASSERT_EQ(device->GetBackendType(), backend);
        const auto& caps = device->GetCapabilities();
        ASSERT_TRUE(config.allowSoftwareAdapter || !IsSoftwareAdapterName(caps.adapterName));
        ASSERT_GE(caps.indexedIndirectExecution.maxDrawCount, Blocks);

        // Upload through the real V6 processor, not a host-visible stand-in.
        RenderTransportConfig transport;
        transport.statusSlotCapacity = 1024;
        RenderResourceGateway gateway(transport);
        RenderSubmissionTracker tracker;
        RenderRetirementQueue retirement;
        RenderResourceRegistry registry;
        RenderUploadProcessor processor;
        ASSERT_TRUE(tracker.Initialize(device));
        ASSERT_TRUE(retirement.Initialize(&tracker));
        ASSERT_TRUE(registry.Initialize(&gateway.GetStatusTable(), &retirement));
        ASSERT_TRUE(processor.Initialize(device, &gateway.GetStatusTable(), &registry, &tracker));
        const auto shaderRoot = std::filesystem::path(__FILE__).parent_path().parent_path().parent_path() /
            "Source/Runtime/Render/Shaders";
        auto provider = CreateDevelopmentShaderProgramProviderFactory(shaderRoot)();
        ASSERT_TRUE(provider);
        VirtualGeometryRaster raster;
        ASSERT_TRUE(raster.Initialize(*device, *provider));
        ASSERT_TRUE(raster.IsReady());

        Mat4 transform(1.0f);
        for (int row = 0; row < 4; ++row)
            for (int column = 0; column < 4; ++column)
                transform[column][row] = Rows[4 * row + column];

        uint32 rejected = 0;
        const auto reject = [&](const char* reason, RenderResourceHandle target, uint64 revision)
        {
            SCOPED_TRACE(reason);
            RenderGraph probe;
            RenderGraphValidationAccess::SetDevice(probe, device);
            const uint64 generation = probe.GetRecordingGeneration();
            RHIBufferDesc marker;
            marker.size = 16;
            marker.stride = 4;
            marker.usage = RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource;
            // Creation and import append to the same table. Adjacent marker
            // IDs catch hidden imports even when no pass has been recorded.
            const auto before = probe.CreateBuffer(marker);
            ASSERT_TRUE(before.IsValid());
            VirtualGeometryRasterOutput attempted;
            attempted.visibility = attempted.indices = attempted.arguments = before;
            attempted.blockCount = attempted.leafCount = attempted.triangleCount = 1;
            ASSERT_FALSE(raster.AddPasses(probe, registry, target, revision, Mat4(1.0f), transform, attempted));
            ASSERT_FALSE(attempted.visibility.IsValid() || attempted.indices.IsValid() ||
                         attempted.arguments.IsValid() || attempted.ReadyForDraw());
            ASSERT_EQ(attempted.blockCount | attempted.leafCount | attempted.triangleCount, 0u);
            ASSERT_EQ(probe.GetRecordingGeneration(), generation);
            ASSERT_EQ(probe.GetRecordedPassCount(), 0u);
            const auto after = probe.CreateBuffer(marker);
            ASSERT_TRUE(after.IsValid());
            ASSERT_EQ(after.index, before.index + 1u);
            RenderGraphValidationAccess::Reset(probe);
            ++rejected;
        };
        const auto submit = [&](const ResourceUploadRequestCreateResult& created)
        {
            ASSERT_EQ(created.code, ResourceUploadRequestCreateCode::Created);
            ASSERT_TRUE(created.request);
            ASSERT_EQ(gateway.TryEnqueueUpload(created.request).code, RenderUploadEnqueueCode::Accepted);
            ASSERT_EQ(processor.ProcessUpload(gateway.TryDequeueUpload()), RenderUploadProcessCode::Accepted);
        };
        const auto finish = [&](RenderResourceHandle target)
        {
            const auto upload = registry.GetLastUse(target);
            ASSERT_GT(upload.count, 0u);
            ASSERT_EQ(tracker.Wait(upload), GPUCompletionStatus::Completed);
            ASSERT_EQ(processor.PollCompletion(), GPUCompletionStatus::Completed);
            ASSERT_TRUE(registry.ResolveMeshBuffers(target).IsValid());
        };

        // A real committed L0-only mesh, followed by reuse of its slot.
        const AssetId ordinaryAsset{6400};
        const auto ordinary = gateway.ReserveResource(ordinaryAsset, RenderResourceKind::Mesh);
        ASSERT_EQ(ordinary.code, RenderResourceReserveCode::Reserved);
        Reference unused;
        auto legacy = MakeMesh(ordinaryAsset, ordinary.handle, unused);
        auto& l0 = std::get<MeshUploadPayload>(legacy.payload);
        l0.bytes.resize(static_cast<size_t>(l0.virtualGeometry->leaves.offset));
        l0.virtualGeometry.reset();
        legacy.declaredPayloadBytes = l0.bytes.size() + sizeof(MeshUploadSubmesh);
        legacy.schemaVersion = RVX_RESOURCE_UPLOAD_REQUEST_SCHEMA_VERSION;
        ASSERT_NO_FATAL_FAILURE(submit(ResourceUploadRequest::Create(std::move(legacy))));
        ASSERT_NO_FATAL_FAILURE(finish(ordinary.handle));
        const auto ordinaryRevision = registry.GetContentRevision(ordinary.handle);
        ASSERT_GT(ordinaryRevision, 0u);
        ASSERT_NO_FATAL_FAILURE(reject("Committed L0 only", ordinary.handle, ordinaryRevision));
        ASSERT_EQ(gateway.RequestRelease(ordinary.handle).code, RenderReleaseCode::Accepted);
        processor.ProcessRelease(gateway.TryDequeueRelease());
        ASSERT_EQ(retirement.Poll(), GPUCompletionStatus::Completed);

        const AssetId asset{6401};
        const auto reservation = gateway.ReserveResource(asset, RenderResourceKind::Mesh);
        ASSERT_EQ(reservation.code, RenderResourceReserveCode::Reserved);
        const auto handle = reservation.handle;
        ASSERT_EQ(handle.slot, ordinary.handle.slot);
        ASSERT_NE(handle.generation, ordinary.handle.generation);
        ASSERT_NO_FATAL_FAILURE(reject("No resource", handle, ordinaryRevision));
        Reference initial;
        auto original = MakeMesh(asset, handle, initial, true);
        original.sequence = 2;
        ASSERT_NO_FATAL_FAILURE(submit(ResourceUploadRequest::Create(std::move(original))));
        ASSERT_FALSE(registry.ResolveVirtualGeometryBuffers(handle));
        ASSERT_NO_FATAL_FAILURE(reject("Upload pending", handle, ordinaryRevision));
        ASSERT_NO_FATAL_FAILURE(finish(handle));
        const auto previousRevision = registry.GetContentRevision(handle);
        ASSERT_GT(previousRevision, 0u);
        ASSERT_TRUE(registry.ResolveVirtualGeometryBuffers(handle));

        // Only the comparison VS/PS are fixture code. The two compute entries
        // are loaded by VirtualGeometryRaster from Geometry/VirtualGeometry.hlsl.
        auto compiler = CreateShaderCompiler();
        ASSERT_TRUE(compiler);
        const auto vs = Native::CompileShader(*device, *compiler, RHIShaderStage::Vertex, Native::VertexShader,
                                              "VSMain", "vs_6_0", "VirtualGeometryRaster.hlsl");
        const auto ps = Native::CompileShader(*device, *compiler, RHIShaderStage::Pixel, Native::PixelShader,
                                              "PSMain", "ps_6_0", "VirtualGeometryColor.hlsl");
        ASSERT_TRUE(vs && ps);
        RHIDescriptorSetLayoutDesc viewDesc;
        viewDesc.AddBinding(0, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Vertex);
        auto view = device->CreateDescriptorSetLayout(viewDesc);
        ASSERT_TRUE(view);
        RHIPipelineLayoutDesc layoutDesc;
        layoutDesc.setLayouts = {view.Get()};
        auto layout = device->CreatePipelineLayout(layoutDesc);
        ASSERT_TRUE(layout);
        RHIGraphicsPipelineDesc desc;
        desc.vertexShader = vs.Get();
        desc.pixelShader = ps.Get();
        desc.pipelineLayout = layout.Get();
        desc.inputLayout.AddElement("POSITION", RHIFormat::RGB32_FLOAT);
        desc.rasterizerState = RHIRasterizerState::NoCull();
        desc.depthStencilState = RHIDepthStencilState::Default();
        desc.numRenderTargets = 1;
        desc.renderTargetFormats[0] = RHIFormat::RGBA8_UNORM;
        desc.depthStencilFormat = RHIFormat::D32_FLOAT;
        desc.primitiveTopology = RHIPrimitiveTopology::TriangleList;
        auto pipeline = device->CreateGraphicsPipeline(desc);
        ASSERT_TRUE(pipeline);
        auto rows = Native::Upload(*device, Rows.data(), sizeof(Rows), 16,
            RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource, "VG64View");
        ASSERT_TRUE(rows);

        CaptureChecks checks;
        VirtualGeometryEvidence firstEvidence;
        ASSERT_NO_FATAL_FAILURE(CaptureFrame(context, registry, raster, handle, transform, rows, *pipeline, *view,
                                            initial, 1, CaptureCase::Exact, checks, firstEvidence));

        // Replace both GPU streams without changing the handle. Only the
        // new revision may be admitted after successful publication.
        Reference cpu;
        auto replacement = MakeMesh(asset, handle, cpu);
        ASSERT_NE(initial.visible, cpu.visible);
        ASSERT_NE(initial.compact, cpu.compact);
        ASSERT_EQ(initial.visible[0], 0u);
        ASSERT_EQ(cpu.visible[0], 1u);
        ASSERT_EQ(initial.counts[0], 336u);
        ASSERT_EQ(initial.counts[2], cpu.counts[2]);
        for (uint32 k = 0; k < 3; ++k)
            ASSERT_NE(initial.compact[1536 + k], cpu.compact[1536 + k]);
        replacement.sequence = 3;
        replacement.operation = RenderResourceContentOperation::Replace;
        replacement.sourceRevision = 1;
        std::get<MeshUploadPayload>(replacement.payload).virtualGeometry->streamGeneration = 12;
        const auto request = ResourceUploadRequest::Create(std::move(replacement));
        ASSERT_NO_FATAL_FAILURE(submit(request));
        ASSERT_EQ(registry.GetContentRevision(handle), previousRevision);
        ASSERT_NO_FATAL_FAILURE(finish(handle));
        const auto revision = registry.GetContentRevision(handle);
        ASSERT_GT(revision, previousRevision);
        ASSERT_NO_FATAL_FAILURE(reject("Stale handle generation", ordinary.handle, revision));
        ASSERT_NO_FATAL_FAILURE(reject("Stale content revision", handle, previousRevision));
        ASSERT_NO_FATAL_FAILURE(reject("Missing content revision", handle, 0));
        ASSERT_NO_FATAL_FAILURE(reject("Future content revision", handle, revision + 1));
        uint32 nonAffineRejected = 0;
        for (uint32 column = 0; column < 4u; ++column)
        {
            Mat4 projective(1.0f);
            projective[column][3] = column == 3u ? .25f : 1.0e-8f;
            ASSERT_FALSE(VirtualGeometryRaster::SupportsWorld(projective));
            RenderGraph probe;
            RenderGraphValidationAccess::SetDevice(probe, device);
            VirtualGeometryRasterOutput invalid;
            ASSERT_FALSE(raster.AddPasses(probe, registry, handle, revision, projective, transform, invalid));
            ASSERT_FALSE(invalid.ReadyForDraw() || invalid.visibility.IsValid() ||
                         invalid.indices.IsValid() || invalid.arguments.IsValid());
            ASSERT_EQ(probe.GetRecordedPassCount(), 0u);
            ++nonAffineRejected;
        }
        ::testing::Test::RecordProperty("VGNonAffineRejected", std::to_string(nonAffineRejected));
        const auto streams = registry.ResolveVirtualGeometryBuffers(handle);
        ASSERT_TRUE(streams);
        ASSERT_EQ(streams->metadata.streamGeneration, 12u);
        const auto mesh = registry.ResolveMeshBuffers(handle);
        ASSERT_TRUE(mesh.IsValid());
        ASSERT_GT(streams->metadata.leaves.offset, 0u);
        ASSERT_GT(streams->metadata.triangles.offset, streams->metadata.leaves.offset);
        const auto common = MakeRHIBufferAccessSnapshot(RHIResourceState::Common);
        ASSERT_EQ(streams->leavesAccess, common);
        ASSERT_EQ(streams->trianglesAccess, common);
        const auto usage = RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource | RHIBufferUsage::CopyDst;
        for (auto* buffer : {streams->leaves, streams->triangles})
        {
            ASSERT_TRUE(buffer);
            EXPECT_EQ(buffer->GetUsage(), usage);
            EXPECT_EQ(buffer->GetMemoryType(), RHIMemoryType::Default);
        }
        EXPECT_EQ(streams->leaves->GetStride(), 32u);
        EXPECT_EQ(streams->triangles->GetStride(), 16u);

        VirtualGeometryEvidence evidence, rejectedIdentity;
        ASSERT_NO_FATAL_FAILURE(CaptureFrame(context, registry, raster, handle, transform, rows, *pipeline, *view,
                                            cpu, 2, CaptureCase::Exact, checks, evidence));
        ASSERT_NE(firstEvidence.visibilityDigest, evidence.visibilityDigest);
        ASSERT_NE(firstEvidence.indexDigest, evidence.indexDigest);
        ASSERT_NE(firstEvidence.meshDigest, evidence.meshDigest);
        ASSERT_NE(firstEvidence.directoryDigest, evidence.directoryDigest);
        ASSERT_NO_FATAL_FAILURE(CaptureFrame(context, registry, raster, handle, transform, rows, *pipeline, *view,
                                            cpu, 3, CaptureCase::WrongFrame, checks, rejectedIdentity));
        ASSERT_NO_FATAL_FAILURE(CaptureFrame(context, registry, raster, handle, transform, rows, *pipeline, *view,
                                            cpu, 4, CaptureCase::WrongRequest, checks, rejectedIdentity));

        // Separate graph and independent raw readback, including unused slots.
        constexpr uint64 commandBytes = Blocks * Native::DrawStride;
        auto visibility = Native::Readback(*device, sizeof(cpu.visible), "VG64Visibility");
        auto indices = Native::Readback(*device, sizeof(cpu.compact), "VG64Indices");
        auto arguments = Native::Readback(*device, commandBytes, "VG64Arguments");
        Native::RasterReadbacks direct{Native::Readback(*device, Pixels * 4, "VG64DirectColor"),
                                       Native::Readback(*device, Pixels * 4, "VG64DirectDepth")};
        Native::RasterReadbacks indirect{Native::Readback(*device, Pixels * 4, "VG64IndirectColor"),
                                         Native::Readback(*device, Pixels * 4, "VG64IndirectDepth")};
        ASSERT_TRUE(visibility && indices && arguments && direct.color && direct.depth && indirect.color && indirect.depth);
        RenderGraph graph;
        RenderGraphValidationAccess::SetDevice(graph, device);
        VirtualGeometryRasterOutput out;
        ASSERT_TRUE(raster.AddPasses(graph, registry, handle, revision, Mat4(1.0f), transform, out));
        ASSERT_FALSE(out.ReadyForDraw());
        ASSERT_EQ(out.blockCount, Blocks);
        ASSERT_EQ(out.triangleCount, Faces);
        ASSERT_EQ(out.leafCount, Leaves);
        const auto camera = graph.ImportBuffer(rows, RHIResourceState::ShaderResource);
        const auto generation = graph.GetRecordingGeneration();
        const auto passCount = graph.GetRecordedPassCount();
        ASSERT_EQ(passCount, 2u);
        auto duplicate = out;
        const bool refused = !raster.AddPasses(graph, registry, handle, revision, Mat4(1.0f), transform, duplicate);
        ASSERT_TRUE(refused);
        ASSERT_FALSE(duplicate.visibility.IsValid() || duplicate.indices.IsValid() ||
                     duplicate.arguments.IsValid() || duplicate.ReadyForDraw());
        ASSERT_EQ(duplicate.blockCount | duplicate.leafCount | duplicate.triangleCount, 0u);
        ASSERT_EQ(graph.GetRecordingGeneration(), generation);
        ASSERT_EQ(graph.GetRecordedPassCount(), passCount);
        RHIBufferAccessSnapshot vbAccess, ibAccess;
        ASSERT_TRUE(registry.ResolveMeshBufferAccess(mesh.positionBuffer, vbAccess));
        ASSERT_TRUE(registry.ResolveMeshBufferAccess(mesh.indexBuffer, ibAccess));
        const auto vb = graph.ImportBuffer(RHIBufferRef(mesh.positionBuffer), vbAccess);
        const auto ib = graph.ImportBuffer(RHIBufferRef(mesh.indexBuffer), ibAccess);
        ASSERT_TRUE(camera.IsValid() && vb.IsValid());
        ASSERT_EQ(vb.index, camera.index + 1u); // Rejected duplicate imported no buffers.
        graph.SetExportAccess(vb, vbAccess.uniformAccess);
        graph.SetExportAccess(ib, ibAccess.uniformAccess);
        const Native::RasterSize size{Width, Height, Blocks, Words, false};
        Native::AddRasterComparisonPasses(graph, vb, ib, {}, *pipeline, direct, false, size,
                                          camera, *device, *view, {});
        AddIndirect(graph, *device, out, vb, camera, *pipeline, *view, indirect);
        Native::AddStableReadback(graph, "ReadVG64Visibility", out.visibility, visibility, sizeof(cpu.visible));
        Native::AddStableReadback(graph, "ReadVG64Indices", out.indices, indices, sizeof(cpu.compact));
        Native::AddStableReadback(graph, "ReadVG64Arguments", out.arguments, arguments, commandBytes);
        constexpr std::array<const char*, 9> passNames{
            "VirtualGeometryCullLeaves", "VirtualGeometryCompactTriangles",
            "DrawVirtualGeometryDirect", "CopyVirtualGeometryDirect",
            "DrawVirtualGeometryProduct", "ReadVirtualGeometryProduct",
            "ReadVG64Visibility", "ReadVG64Indices", "ReadVG64Arguments"};
        ASSERT_NO_FATAL_FAILURE(SubmitGraph(context, graph, out, passNames));
        ASSERT_TRUE(context.DrainForShutdown());

        std::vector<uint32> actualVisibility(Leaves), actualIndices(Words);
        std::vector<IndirectDrawIndexedCommand> draws(Blocks);
        ASSERT_NO_FATAL_FAILURE(Native::ReadBytes(visibility, actualVisibility));
        ASSERT_NO_FATAL_FAILURE(Native::ReadBytes(indices, actualIndices));
        ASSERT_NO_FATAL_FAILURE(Native::ReadBytes(arguments, draws));
        for (uint32 i = 0; i < Leaves; ++i)
            ASSERT_EQ(actualVisibility[i], cpu.visible[i]) << "Leaf " << i;
        constexpr std::array<uint32, Blocks> counts{384, 0, 768, 39};
        ASSERT_EQ(cpu.counts, counts);
        Hash::SHA256Hasher checkedPrefixes;
        std::string commands;
        for (uint32 block = 0; block < Blocks; ++block)
        {
            SCOPED_TRACE(block);
            const auto& draw = draws[block];
            const uint32 first = 768 * block;
            const uint32 capacity = (std::min)(768u, Words - first);
            ASSERT_EQ(draw.indexCount, counts[block]);
            ASSERT_EQ(draw.instanceCount, 1u);
            ASSERT_EQ(draw.firstIndex, first);
            ASSERT_EQ(draw.vertexOffset, 0);
            ASSERT_EQ(draw.firstInstance, 0u);
            ASSERT_LE(draw.indexCount, capacity);
            for (uint32 j = 0; j < capacity; ++j)
                ASSERT_EQ(actualIndices[first + j], cpu.compact[first + j])
                    << (j < draw.indexCount ? "Prefix " : "Zero suffix ") << j;
            if (draw.indexCount)
                checkedPrefixes.Update(actualIndices.data() + first, size_t{draw.indexCount} * sizeof(uint32));
            if (!commands.empty()) commands += " ";
            commands += std::to_string(draw.indexCount) + "," + std::to_string(draw.instanceCount) + "," +
                std::to_string(draw.firstIndex) + "," + std::to_string(draw.vertexOffset) + "," +
                std::to_string(draw.firstInstance);
        }

        EXPECT_EQ(evidence.visibilityDigest, Hash::ComputeSHA256(actualVisibility.data(), sizeof(cpu.visible)));
        EXPECT_EQ(evidence.commandDigest, Hash::ComputeSHA256(draws.data(), commandBytes));
        EXPECT_EQ(evidence.indexDigest, checkedPrefixes.FinalizeDigest());

        std::vector<uint32> color(Pixels), indirectColor(Pixels);
        std::vector<float32> depth(Pixels), indirectDepth(Pixels);
        ASSERT_NO_FATAL_FAILURE(Native::ReadBytes(direct.color, color));
        ASSERT_NO_FATAL_FAILURE(Native::ReadBytes(indirect.color, indirectColor));
        ASSERT_NO_FATAL_FAILURE(Native::ReadBytes(direct.depth, depth));
        ASSERT_NO_FATAL_FAILURE(Native::ReadBytes(indirect.depth, indirectDepth));
        const auto colorDiff = Native::CountPixelDifferences(color, indirectColor);
        const auto depthDiff = Native::CountPixelDifferences(depth, indirectDepth);
        uint32 covered = 0, clipped = 0;
        for (uint32 i = 0; i < Pixels; ++i)
        {
            ASSERT_TRUE(std::isfinite(depth[i]) && depth[i] >= 0 && depth[i] <= 1);
            const bool drawn = depth[i] < 1.0f;
            ASSERT_EQ(color[i], drawn ? 0xff0000ffu : 0xff000000u) << i;
            covered += drawn;
            clipped += depth[i] < 0.375f && depth[i] != 0.25f;
        }
        EXPECT_GT(std::count(depth.begin(), depth.end(), 0.25f), 100);
        EXPECT_GT(std::count(depth.begin(), depth.end(), 0.50f), 100);
        EXPECT_GT(std::count(depth.begin(), depth.end(), 0.75f), 20);
        EXPECT_GT(clipped, 20u);
        EXPECT_GT(Pixels - covered, 100u);
        EXPECT_EQ(colorDiff, 0u);
        EXPECT_EQ(depthDiff, 0u);
        const auto hash = [](const auto& v)
        {
            return Hash::FormatSHA256Digest(Hash::ComputeSHA256(v.data(), v.size() * sizeof(v[0])));
        };
        const auto property = [](const char* key, const auto& value)
        {
            ::testing::Test::RecordProperty(key, std::to_string(value));
        };
        ::testing::Test::RecordProperty("Adapter", caps.adapterName);
        ::testing::Test::RecordProperty("Driver", caps.driverVersion);
        ::testing::Test::RecordProperty("VGCommands", commands);
        ::testing::Test::RecordProperty("VGVisibilitySHA256", hash(actualVisibility));
        ::testing::Test::RecordProperty("VGIndicesSHA256", hash(actualIndices));
        ::testing::Test::RecordProperty("VGArgumentsSHA256", hash(draws));
        ::testing::Test::RecordProperty("VGDirectColorSHA256", hash(color));
        ::testing::Test::RecordProperty("VGIndirectColorSHA256", hash(indirectColor));
        ::testing::Test::RecordProperty("VGDirectDepthSHA256", hash(depth));
        ::testing::Test::RecordProperty("VGIndirectDepthSHA256", hash(indirectDepth));
        ::testing::Test::RecordProperty("VGFirstVisibilitySHA256", Hash::FormatSHA256Digest(firstEvidence.visibilityDigest));
        ::testing::Test::RecordProperty("VGFirstValidIndicesSHA256", Hash::FormatSHA256Digest(firstEvidence.indexDigest));
        ::testing::Test::RecordProperty("VGCaptureVisibilitySHA256", Hash::FormatSHA256Digest(evidence.visibilityDigest));
        ::testing::Test::RecordProperty("VGCaptureCommandsSHA256", Hash::FormatSHA256Digest(evidence.commandDigest));
        ::testing::Test::RecordProperty("VGCaptureValidIndicesSHA256", Hash::FormatSHA256Digest(evidence.indexDigest));
        property("VGFirstVisibleTriangles", firstEvidence.visibleTriangles);
        property("VGCaptureVisibleTriangles", evidence.visibleTriangles);
        property("VGCaptureNonEmptyCommands", evidence.nonEmptyCommands);
        EXPECT_EQ(checks.repeatedResolve, 2u);
        EXPECT_EQ(checks.wrongIdentity, 2u);
        property("VGDuplicateGraphRejections", static_cast<uint32>(refused));
        property("VGRepeatedResolveRejections", checks.repeatedResolve);
        property("VGIdentityRejections", checks.wrongIdentity);
        property("VGUploadSchema", request.request->GetSchemaVersion());
        property("VGPreviousGeneration", ordinary.handle.generation);
        property("VGGeneration", handle.generation);
        property("VGPreviousRevision", previousRevision);
        property("VGRevision", revision);
        property("VGLeafByteOffset", streams->metadata.leaves.offset);
        property("VGTriangleByteOffset", streams->metadata.triangles.offset);
        property("VGLeafCount", out.leafCount);
        property("VGVisibleLeaves", std::count(actualVisibility.begin(), actualVisibility.end(), 1u));
        property("VGTriangleCount", out.triangleCount);
        property("VGBlockCount", out.blockCount);
        property("VGLastBlockTriangles", out.triangleCount % 256u);
        property("VGCommandStride", Native::DrawStride);
        property("VGCheckedIndices", actualIndices.size());
        property("VGPixels", depth.size());
        property("VGCovered", covered);
        property("VGNearCrossingPixels", clipped);
        property("VGColorDifferences", colorDiff);
        property("VGDepthDifferences", depthDiff);

        ASSERT_NO_FATAL_FAILURE(CheckRasterRounding(context, registry, raster, handle, revision,
            std::get<MeshUploadPayload>(request.request->GetPayload()), cpu, *compiler, desc, *view));

        // The context has drained all graph submissions before the separately
        // tracked upload registry hands back its last strong references.
        ASSERT_EQ(gateway.RequestRelease(handle).code, RenderReleaseCode::Accepted);
        processor.ProcessRelease(gateway.TryDequeueRelease());
        EXPECT_FALSE(registry.ResolveVirtualGeometryBuffers(handle));
        ASSERT_NO_FATAL_FAILURE(reject("Released", handle, revision));
        ASSERT_EQ(rejected, 8u);
        property("VGRejectedWithoutGraphMutation", rejected);
        ASSERT_EQ(retirement.Poll(), GPUCompletionStatus::Completed);
        processor.Shutdown();
        registry.Shutdown();
        tracker.Shutdown();
        const auto diagnostics = device->GetNativeValidationDiagnostics();
        EXPECT_TRUE(diagnostics.available && diagnostics.enabled && diagnostics.readComplete);
        EXPECT_EQ(diagnostics.warningCount, 0u);
        EXPECT_EQ(diagnostics.errorCount, 0u);
        EXPECT_EQ(diagnostics.corruptionCount, 0u);
    }
}
