#pragma once

#include "RHI/RHI.h"
#include "Render/RayTracing/SceneGIRequirements.h"
#include "ShaderCompiler/ShaderCompiler.h"

#include <gtest/gtest.h>

#include <array>
#include <cstring>
#include <limits>
#include <vector>

namespace RVX::Test
{
    /** Compute-only test of SceneGI's two static descriptor spaces. The caller
     * admits the native device. No ray pipeline or scene visibility is exercised. */
    inline void ValidateSceneMaterialTablesNative(IRHIDevice& device)
    {
        ASSERT_TRUE(device.GetBackendType() == RHIBackendType::DX12 ||
                    device.GetBackendType() == RHIBackendType::Vulkan);
        ASSERT_EQ(device.QueryRuntimeStatus(), RHIDeviceRuntimeStatus::Ready);
        const auto exercise = [&]()
        {
            constexpr uint32 slots = 640;
            constexpr uint32 generations = 5;
            constexpr uint32 paletteSize = 12;
            constexpr uint32 lanes = 64 + slots;
            static_assert(lanes % 64u == 0);
            constexpr uint32 words = 6; // Slot echo, texture and four raw SRVs.
            constexpr uint64 bytes = uint64{lanes} * words * sizeof(uint32);
            constexpr std::array<uint32, 8> probes{0, 127, 128, 255, 256, 550, 590, 639};
            constexpr std::array<uint32, 10> visits{0, 1, 2, 3, 4, 2, 0, 4, 1, 3};

            // All edge slots are unique within every generation. Other slots
            // reuse four markers, encoding all ten bits over the five visits.
            const auto marker = [&](uint32 generation, uint32 slot)
            {
                for (uint32 i = 0; i < probes.size(); ++i)
                {
                    if (probes[i] == slot)
                        return i;
                }
                return 8u + ((slot >> (2u * generation)) & 3u);
            };
            const auto word = [](uint32 generation, uint32 table, uint32 index)
            {
                return 0x5a000000u | (generation << 16u) | (table << 12u) | index;
            };

            // The first group crosses all boundaries even within a single wave.
            // Remaining groups cover every element of each array exactly once.
            static constexpr char source[] = R"(
RWStructuredBuffer<uint> Observed : register(u0, space0);
Texture2D<uint> Albedo[640] : register(t0, space1);
ByteAddressBuffer IndexData[640] : register(t0, space2);
ByteAddressBuffer UVData[640] : register(t640, space2);
ByteAddressBuffer NormalData[640] : register(t1280, space2);
ByteAddressBuffer TangentData[640] : register(t1920, space2);
static const uint Edges[8] = {0,127,128,255,256,550,590,639};

[numthreads(64,1,1)]
void CSMain(uint3 tid : SV_DispatchThreadID)
{
    if (tid.x >= 704u) return;
    uint slot = tid.x < 64u ? Edges[tid.x & 7u] : tid.x - 64u;
    uint base = 6u * tid.x;
    Observed[base] = slot;
    Observed[base+1u] = Albedo[NonUniformResourceIndex(slot)].Load(int3(0,0,0));
    Observed[base+2u] = IndexData[NonUniformResourceIndex(slot)].Load(0u);
    Observed[base+3u] = UVData[NonUniformResourceIndex(slot)].Load(0u);
    Observed[base+4u] = NormalData[NonUniformResourceIndex(slot)].Load(0u);
    Observed[base+5u] = TangentData[NonUniformResourceIndex(slot)].Load(0u);
}
)";
            auto compiler = CreateShaderCompiler();
            ASSERT_TRUE(compiler);
            ShaderCompileOptions options;
            options.stage = RHIShaderStage::Compute;
            options.entryPoint = "CSMain";
            options.sourceCode = source;
            // Virtual source name, no file lookup and no production catalog entry.
            options.sourcePath = "SceneMaterialTablesNative.hlsl";
            options.targetProfile = "cs_6_0";
            options.targetBackend = device.GetBackendType();
            options.enableDebugInfo = true;
            const auto compiled = compiler->Compile(options);
            ASSERT_TRUE(compiled.success) << compiled.errorMessage;
            ASSERT_FALSE(compiled.bytecode.empty());
            RHIShaderDesc shaderDesc;
            shaderDesc.stage = RHIShaderStage::Compute;
            shaderDesc.bytecode = compiled.bytecode.data();
            shaderDesc.bytecodeSize = compiled.bytecode.size();
            shaderDesc.entryPoint = "CSMain";
            shaderDesc.debugName = "SceneMaterialTablesNative";
            auto shader = device.CreateShader(shaderDesc);
            ASSERT_TRUE(shader);

            std::array<RHIDescriptorSetLayoutDesc, 3> layouts;
            layouts[0].AddBinding(0, RHIBindingType::StorageBuffer, RHIShaderStage::Compute);
            layouts[1].AddBinding(0, RHIBindingType::SampledTexture, RHIShaderStage::Compute, slots);
            for (uint32 table = 0; table < 4; ++table)
                layouts[2].AddBinding(table * slots, RHIBindingType::ShaderResourceBuffer,
                                      RHIShaderStage::Compute, slots);
            std::array<RHIDescriptorSetLayoutRef, 3> setLayouts;
            RHIPipelineLayoutDesc layout;
            for (uint32 i = 0; i < layouts.size(); ++i)
            {
                SCOPED_TRACE(i);
                const auto validation = ValidateRHIDescriptorSetLayoutCapabilities(layouts[i], device.GetCapabilities());
                ASSERT_TRUE(validation.valid) << validation.message;
                setLayouts[i] = device.CreateDescriptorSetLayout(layouts[i]);
                ASSERT_TRUE(setLayouts[i]);
                layout.setLayouts.push_back(setLayouts[i].Get());
            }
            auto pipelineLayout = device.CreatePipelineLayout(layout);
            ASSERT_TRUE(pipelineLayout);
            RHIComputePipelineDesc pipelineDesc;
            pipelineDesc.pipelineLayout = pipelineLayout.Get();
            pipelineDesc.computeShader = shader.Get();
            pipelineDesc.debugName = "SceneMaterialTablesNative";
            auto pipeline = device.CreateComputePipeline(pipelineDesc);
            ASSERT_TRUE(pipeline);

            RHIBufferDesc outputDesc;
            outputDesc.size = bytes;
            outputDesc.stride = sizeof(uint32);
            outputDesc.usage = RHIBufferUsage::Structured | RHIBufferUsage::UnorderedAccess |
                               RHIBufferUsage::CopySrc | RHIBufferUsage::CopyDst;
            auto output = device.CreateBuffer(outputDesc);
            ASSERT_TRUE(output);
            RHIBufferDesc readbackDesc;
            readbackDesc.size = bytes * visits.size();
            readbackDesc.usage = RHIBufferUsage::CopyDst;
            readbackDesc.memoryType = RHIMemoryType::Readback;
            auto readback = device.CreateBuffer(readbackDesc);
            ASSERT_TRUE(readback);
            RHIBufferDesc uploadDesc;
            uploadDesc.size = bytes;
            uploadDesc.usage = RHIBufferUsage::CopySrc;
            uploadDesc.memoryType = RHIMemoryType::Upload;
            auto poison = device.CreateBuffer(uploadDesc);
            ASSERT_TRUE(poison);
            void* initial = poison->Map();
            ASSERT_NE(initial, nullptr);
            std::memset(initial, 0xcd, static_cast<size_t>(bytes));
            ASSERT_TRUE(poison->CommitMappedWrite());

            // Snapshots hold raw addresses. Own every texture, view, buffer
            // and upload allocation until after the final copy's fence.
            struct Owners
            {
                RHITextureRef texture;
                RHITextureViewRef view;
                RHIBufferRef upload;
                std::array<RHIBufferRef, 4> raw;
            };
            std::array<std::array<Owners, paletteSize>, generations> storage;
            std::array<RHIDescriptorSetRef, generations> imageSets;
            std::array<RHIDescriptorSetRef, generations> rawSets;
            RHIDescriptorSetDesc outputSetDesc;
            outputSetDesc.SetLayout(setLayouts[0].Get()).BindBuffer(0, output.Get());
            auto outputSet = device.CreateDescriptorSet(outputSetDesc);
            ASSERT_TRUE(outputSet && outputSet->IsReadyForBinding(setLayouts[0].Get()));
            RHIBufferDesc rawDesc;
            rawDesc.size = 16;
            rawDesc.usage = RHIBufferUsage::ShaderResource; // No Structured bit: raw ByteAddressBuffer.
            rawDesc.memoryType = RHIMemoryType::Upload;
            uploadDesc.size = 256; // One row with DX12-compatible pitch.
            RHITextureViewDesc viewDesc;
            viewDesc.type = RHITextureViewType::ShaderResource;
            viewDesc.format = RHIFormat::R32_UINT;
            const auto textureDesc = RHITextureDesc::Texture2D(
                1, 1, viewDesc.format, RHITextureUsage::ShaderResource | RHITextureUsage::CopyDst);
            for (uint32 g = 0; g < generations; ++g)
            {
                SCOPED_TRACE(g);
                for (uint32 i = 0; i < paletteSize; ++i)
                {
                    SCOPED_TRACE(i);
                    auto& owner = storage[g][i];
                    owner.texture = device.CreateTexture(textureDesc);
                    ASSERT_TRUE(owner.texture);
                    owner.view = device.CreateTextureView(owner.texture.Get(), viewDesc);
                    ASSERT_TRUE(owner.view);
                    owner.upload = device.CreateBuffer(uploadDesc);
                    ASSERT_TRUE(owner.upload);
                    void* mapped = owner.upload->Map();
                    ASSERT_NE(mapped, nullptr);
                    const uint32 pixel = word(g, 0, i);
                    std::memset(mapped, 0, 256);
                    std::memcpy(mapped, &pixel, sizeof(pixel));
                    ASSERT_TRUE(owner.upload->CommitMappedWrite());
                    for (uint32 table = 0; table < owner.raw.size(); ++table)
                    {
                        SCOPED_TRACE(table);
                        auto& buffer = owner.raw[table];
                        buffer = device.CreateBuffer(rawDesc);
                        ASSERT_TRUE(buffer);
                        void* data = buffer->Map();
                        ASSERT_NE(data, nullptr);
                        const uint32 value = word(g, table + 1, i);
                        std::memset(data, 0, 16);
                        std::memcpy(data, &value, sizeof(value));
                        ASSERT_TRUE(buffer->CommitMappedWrite());
                    }
                }
                RHIDescriptorSetDesc images, buffers;
                images.SetLayout(setLayouts[1].Get());
                buffers.SetLayout(setLayouts[2].Get());
                images.bindings.reserve(slots);
                buffers.bindings.reserve(4 * slots);
                for (uint32 slot = 0; slot < slots; ++slot)
                {
                    const auto& owner = storage[g][marker(g, slot)];
                    images.BindTexture(0, owner.view.Get(), slot);
                    for (uint32 table = 0; table < 4; ++table)
                        buffers.BindBuffer(table * slots, owner.raw[table].Get(), 0, RVX_WHOLE_SIZE, slot);
                }
                imageSets[g] = device.CreateDescriptorSet(images);
                ASSERT_TRUE(imageSets[g] && imageSets[g]->IsReadyForBinding(setLayouts[1].Get()));
                rawSets[g] = device.CreateDescriptorSet(buffers);
                ASSERT_TRUE(rawSets[g] && rawSets[g]->IsReadyForBinding(setLayouts[2].Get()));
                for (uint32 earlier = 0; earlier < g; ++earlier)
                {
                    ASSERT_NE(imageSets[g].Get(), imageSets[earlier].Get());
                    ASSERT_NE(rawSets[g].Get(), rawSets[earlier].Get());
                }
            }

            // Validate all snapshots after the fifth allocation. No set may
            // silently inherit the last writer's descriptors or lose its tail.
            for (uint32 g = 0; g < generations; ++g)
            {
                SCOPED_TRACE(g);
                const auto& images = imageSets[g]->GetDescriptorSnapshot();
                const auto& buffers = rawSets[g]->GetDescriptorSnapshot();
                ASSERT_EQ(images.size(), slots);
                ASSERT_EQ(buffers.size(), 4u * slots);
                for (uint32 slot = 0; slot < slots; ++slot)
                {
                    const auto& owner = storage[g][marker(g, slot)];
                    if (images[slot].binding != 0 || images[slot].arrayElement != slot ||
                        images[slot].textureView != owner.view.Get())
                        FAIL() << "Unexpected sampled image descriptor at slot " << slot;
                    for (uint32 table = 0; table < 4; ++table)
                    {
                        const auto& binding = buffers[table * slots + slot];
                        if (binding.binding != table * slots || binding.arrayElement != slot ||
                            binding.buffer != owner.raw[table].Get())
                            FAIL() << "Unexpected raw descriptor in table " << table << " slot " << slot;
                    }
                }
            }

            auto fence = device.CreateFence(0);
            ASSERT_TRUE(fence);
            auto commands = device.CreateCommandContext(RHICommandQueueType::Graphics);
            ASSERT_TRUE(commands);
            commands->Begin();
            RHIBufferTextureCopyDesc copy;
            copy.bufferRowPitch = 256;
            copy.textureRegion = {0, 0, 1, 1};
            for (const auto& generation : storage)
            for (const auto& owner : generation)
            {
                commands->TextureBarrier(owner.texture.Get(), RHIResourceState::Undefined, RHIResourceState::CopyDest);
                commands->CopyBufferToTexture(owner.upload.Get(), owner.texture.Get(), copy);
                commands->TextureBarrier(owner.texture.Get(), RHIResourceState::CopyDest, RHIResourceState::ShaderResource);
            }
            commands->SetPipeline(pipeline.Get());
            for (size_t visit = 0; visit < visits.size(); ++visit)
            {
                const auto g = visits[visit];
                commands->BufferBarrier(output.Get(), visit == 0 ? RHIResourceState::Common :
                    RHIResourceState::CopySource, RHIResourceState::CopyDest);
                commands->CopyBuffer(poison.Get(), output.Get(), 0, 0, bytes);
                commands->BufferBarrier(output.Get(), RHIResourceState::CopyDest, RHIResourceState::UnorderedAccess);
                commands->SetDescriptorSet(0, outputSet.Get());
                commands->SetDescriptorSet(1, imageSets[g].Get());
                commands->SetDescriptorSet(2, rawSets[g].Get());
                commands->Dispatch(lanes / 64u, 1, 1);
                commands->BufferBarrier(output.Get(), RHIResourceState::UnorderedAccess, RHIResourceState::CopySource);
                commands->CopyBuffer(output.Get(), readback.Get(), 0, visit * bytes, bytes);
            }
            commands->End();
            const uint64 submitted = device.SubmitCommandContext(commands.Get(), fence.Get());
            if (!submitted)
            {
                device.WaitIdle();
                FAIL() << "Scene material table submission failed";
            }
            device.WaitForFence(fence.Get(), submitted);
            ASSERT_EQ(device.QueryRuntimeStatus(), RHIDeviceRuntimeStatus::Ready);
            ASSERT_NE(fence->GetCompletedValue(), (std::numeric_limits<uint64>::max)());
            ASSERT_GE(fence->GetCompletedValue(), submitted);
            std::vector<uint32> actual(visits.size() * lanes * words);
            const void* mapped = readback->Map();
            ASSERT_NE(mapped, nullptr);
            std::memcpy(actual.data(), mapped, actual.size() * sizeof(uint32));
            readback->Unmap();

            constexpr std::array<const char*, words> field{"slot", "texture", "index", "UV", "normal", "tangent"};
            for (size_t visit = 0; visit < visits.size(); ++visit)
            for (uint32 lane = 0; lane < lanes; ++lane)
            {
                const auto g = visits[visit];
                const auto slot = lane < 64 ? probes[lane % probes.size()] : lane - 64;
                for (uint32 column = 0; column < words; ++column)
                {
                    const auto expected = column == 0 ? slot : word(g, column - 1, marker(g, slot));
                    const auto observed = actual[(visit * lanes + lane) * words + column];
                    if (observed != expected)
                        FAIL() << "Visit " << visit << ", generation " << g << ", lane " << lane
                               << ", " << field[column] << " slot " << slot
                               << " expected " << expected << " observed " << observed;
                }
            }
        };
        exercise();
        const auto validation = device.GetNativeValidationDiagnostics();
        EXPECT_TRUE(validation.enabled);
        EXPECT_TRUE(validation.available);
        EXPECT_TRUE(validation.readComplete);
        EXPECT_EQ(validation.warningCount, 0u);
        EXPECT_EQ(validation.errorCount, 0u);
        EXPECT_EQ(validation.corruptionCount, 0u);
    }
} // namespace RVX::Test
