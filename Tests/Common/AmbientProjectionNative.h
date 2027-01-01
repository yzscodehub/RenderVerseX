#pragma once

#include "Core/MathTypes.h"
#include "RHI/RHI.h"
#include "ShaderCompiler/ShaderCompiler.h"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

namespace RVX::Test
{
    // Exercise the five production GTAO stages with controlled depth and history.
    // Keep the native R8 stores between passes, including both bilateral axes.
    template<uint32 width, uint32 height>
    inline void ValidateAmbientProjectionExtent(IRHIDevice& device, const std::filesystem::path& directory)
    {
        static_assert(width >= 32 && height >= 16 && width <= 64);
        SCOPED_TRACE(std::to_string(width) + "x" + std::to_string(height));
        constexpr uint32 pixels = width*height, pitch = 256;
        constexpr auto at = [](uint32 x, uint32 y) { return y*width+x; };
        using F4 = std::array<float32, 4>;
        using Matrix = std::array<float32, 16>;
        struct Constants
        {
            F4 size{float32(width),float32(height),1.f/width,1.f/height};
            F4 depth{0,2,0,1};
            F4 horizon{0.125f,0.5f,1,0};
            std::array<uint32,4> samples{4,1,1,0};
            F4 filter{0.005f,0.8f,0.75f,0};
            F4 temporal{1,0.1f,0.85f,1};
            F4 position{0,0,0,1};
            F4 forward{0,0,1,0};
            // Keep the same 1/16 metre per pixel on both axes.
            Matrix inverse{width/32.f,0,0,0, 0,height/32.f,0,0, 0,0,2,0, 0,0,0,1};
            Matrix previous = inverse;
        };
        static_assert(sizeof(Constants) == 256 && offsetof(Constants, samples) == 48 &&
                      offsetof(Constants, inverse) == 128 && offsetof(Constants, previous) == 192);

        auto compiler = CreateShaderCompiler();
        ASSERT_TRUE(compiler);
        constexpr const char* entries[] = {"VSMain", "PSSurface", "PSHorizon",
            "PSBilateralHorizontal", "PSBilateralVertical", "PSTemporal"};
        std::array<RHIShaderRef, 6> shaders;
        for (uint32 i = 0; i < shaders.size(); ++i)
        {
            // PipelineCache pairs GTAO with the shared ToneMapping vertex program.
            const auto path = directory / (i ? "Lighting/GTAO.hlsl" : "PostProcess/ToneMapping.hlsl");
            const auto name = path.string();
            std::ifstream file(path, std::ios::binary);
            ASSERT_TRUE(file) << name;
            const std::string source{std::istreambuf_iterator<char>(file), {}};
            ShaderCompileOptions options;
            options.sourcePath = name.c_str();
            options.sourceCode = source.c_str();
            options.targetBackend = device.GetBackendType();
            options.stage = i ? RHIShaderStage::Pixel : RHIShaderStage::Vertex;
            options.entryPoint = entries[i];
            options.targetProfile = i ? "ps_6_0" : "vs_6_0";
            options.defines.push_back({"RVX_FULLSCREEN_UV_Y_MATCHES_CLIP_Y",
                options.targetBackend == RHIBackendType::Vulkan ? "1" : "0"});
            const auto code = compiler->Compile(options);
            ASSERT_TRUE(code.success) << name << " " << entries[i] << " " << code.errorMessage;
            RHIShaderDesc desc;
            desc.stage = options.stage;
            desc.entryPoint = entries[i];
            desc.bytecode = code.bytecode.data();
            desc.bytecodeSize = code.bytecode.size();
            shaders[i] = device.CreateShader(desc);
            ASSERT_TRUE(shaders[i]);
        }
        RHIDescriptorSetLayoutDesc bindings;
        bindings.AddBinding(0, RHIBindingType::UniformBuffer, RHIShaderStage::Pixel);
        for (uint32 slot = 1; slot <= 6; ++slot)
            bindings.AddBinding(slot, RHIBindingType::SampledTexture, RHIShaderStage::Pixel);
        bindings.AddBinding(7, RHIBindingType::Sampler, RHIShaderStage::Pixel);
        auto setLayout = device.CreateDescriptorSetLayout(bindings);
        ASSERT_TRUE(setLayout);
        RHIPipelineLayoutDesc layoutDesc;
        layoutDesc.setLayouts = {setLayout.Get()};
        auto layout = device.CreatePipelineLayout(layoutDesc);
        auto sampler = device.CreateSampler(RHISamplerDesc::LinearClamp());
        ASSERT_TRUE(layout && sampler);
        std::array<RHIPipelineRef, 5> pipelines;
        for (uint32 i = 0; i < pipelines.size(); ++i)
        {
            RHIGraphicsPipelineDesc desc;
            desc.vertexShader = shaders[0].Get();
            desc.pixelShader = shaders[i+1].Get();
            desc.pipelineLayout = layout.Get();
            desc.rasterizerState = RHIRasterizerState::NoCull();
            desc.depthStencilState = RHIDepthStencilState::Disabled();
            desc.numRenderTargets = 1;
            desc.renderTargetFormats[0] = i ? RHIFormat::R8_UNORM : RHIFormat::R32_FLOAT;
            desc.depthStencilFormat = RHIFormat::Unknown;
            desc.primitiveTopology = RHIPrimitiveTopology::TriangleList;
            pipelines[i] = device.CreateGraphicsPipeline(desc);
            ASSERT_TRUE(pipelines[i]) << entries[i+1];
        }

        using BytePlane = std::array<uint8, pixels>;
        std::array<float32, pixels> depth{}, historyDepth{}, flat{};
        std::array<std::array<uint8,4>, pixels> normals{};
        std::array<uint32, pixels> velocity{};
        BytePlane history{}, pattern{};
        for (uint32 y = 0; y < height; ++y)
        for (uint32 x = 0; x < width; ++x)
        {
            const auto p = at(x,y);
            flat[p] = 0.5f;
            depth[p] = y == 0 ? 1.f : x < 16 ? 0.5f : 0.375f;
            historyDepth[p] = depth[p];
            history[p] = 255;
            // Oct (1,1) is exactly -Z. A small side-facing patch bounds
            // independent horizontal and vertical filter controls.
            normals[p] = {255,255,0,255};
            if (x >= 8 && x < 11 && y >= 8 && y < 11) normals[p][1] = 128;
            pattern[p] = x >= 8 && y >= 8 ? 255 : 0;
        }
        historyDepth[at(15,10)] = 0.75f;
        history[at(14,7)] = 212;
        // Isolated edge impulses distinguish a skipped out-of-range tap from
        // a duplicated edge texel. Keep them away from the normal patch.
        pattern[at(0,5)] = 255;
        pattern[at(width-1,5)] = 255;
        pattern[at(5,0)] = 255;
        pattern[at(5,height-1)] = 255;
        velocity[at(15,6)] = glm::packHalf2x16(Vec2(2.f/width, 2.f/height));
        velocity[at(15,12)] = glm::packHalf2x16(Vec2(-2.f, 0.f));

        struct Texture
        {
            RHITextureRef texture;
            RHITextureViewRef srv, rtv;
            RHIBufferRef transfer;
            RHIBufferRef constants;
            RHIDescriptorSetRef set;
        };
        constexpr RHIClearColor sentinel{0.125f,0,0,0};
        const auto create = [&](Texture& t, RHIFormat format, bool target)
        {
            auto usage = RHITextureUsage::ShaderResource | (target
                ? RHITextureUsage::RenderTarget | RHITextureUsage::CopySrc : RHITextureUsage::CopyDst);
            if (format == RHIFormat::D32_FLOAT) usage = usage | RHITextureUsage::DepthStencil;
            auto desc = RHITextureDesc::Texture2D(width,height,format,usage);
            if (target) desc.SetOptimizedClearColor(sentinel);
            t.texture = device.CreateTexture(desc);
            ASSERT_TRUE(t.texture);
            RHITextureViewDesc view;
            view.format = format;
            view.type = RHITextureViewType::ShaderResource;
            if (format == RHIFormat::D32_FLOAT) view.subresourceRange.aspect = RHITextureAspect::Depth;
            t.srv = device.CreateTextureView(t.texture.Get(), view);
            ASSERT_TRUE(t.srv);
            if (target)
            {
                view.type = RHITextureViewType::RenderTarget;
                t.rtv = device.CreateTextureView(t.texture.Get(), view);
                ASSERT_TRUE(t.rtv);
            }
            RHIBufferDesc buffer;
            buffer.size = pitch*height;
            buffer.usage = target ? RHIBufferUsage::CopyDst : RHIBufferUsage::CopySrc;
            buffer.memoryType = target ? RHIMemoryType::Readback : RHIMemoryType::Upload;
            t.transfer = device.CreateBuffer(buffer);
            ASSERT_TRUE(t.transfer);
        };
        Texture scene, normal, prior, motion, oldDepth, signal, plane;
        Texture surface, horizon, horizontal, vertical, reset, temporal, testX, testY, flatSurface, unoccluded, rotated;
        Texture borderY;
        auto commands = device.CreateCommandContext(RHICommandQueueType::Graphics);
        auto fence = device.CreateFence(0);
        ASSERT_TRUE(commands && fence);
        RHIBufferTextureCopyDesc copy;
        copy.bufferRowPitch = pitch;
        copy.textureRegion = {0,0,width,height};
        commands->Begin();
        const auto upload = [&](Texture& t, RHIFormat format, const auto& data)
        {
            ASSERT_NO_FATAL_FAILURE(create(t, format, false));
            auto* bytes = static_cast<uint8*>(t.transfer->Map());
            ASSERT_TRUE(bytes);
            static_assert(width*sizeof(data[0]) <= pitch);
            for (uint32 y = 0; y < height; ++y)
                std::memcpy(bytes+y*pitch, &data[y*width], width*sizeof(data[0]));
            ASSERT_TRUE(t.transfer->CommitMappedWrite());
            commands->TextureBarrier(t.texture.Get(), RHIResourceState::Undefined, RHIResourceState::CopyDest);
            commands->CopyBufferToTexture(t.transfer.Get(), t.texture.Get(), copy);
            commands->TextureBarrier(t.texture.Get(), RHIResourceState::CopyDest, RHIResourceState::ShaderResource);
        };
        ASSERT_NO_FATAL_FAILURE(upload(scene, RHIFormat::D32_FLOAT, depth));
        ASSERT_NO_FATAL_FAILURE(upload(normal, RHIFormat::RGBA8_UNORM, normals));
        ASSERT_NO_FATAL_FAILURE(upload(prior, RHIFormat::R8_UNORM, history));
        ASSERT_NO_FATAL_FAILURE(upload(motion, RHIFormat::RG16_FLOAT, velocity));
        ASSERT_NO_FATAL_FAILURE(upload(oldDepth, RHIFormat::R32_FLOAT, historyDepth));
        ASSERT_NO_FATAL_FAILURE(upload(signal, RHIFormat::R8_UNORM, pattern));
        ASSERT_NO_FATAL_FAILURE(upload(plane, RHIFormat::D32_FLOAT, flat));

        const auto draw = [&](uint32 stage, const Texture& z, const Texture& input,
                              Texture& output, const Constants& params)
        {
            SCOPED_TRACE(entries[stage+1]);
            ASSERT_NO_FATAL_FAILURE(create(output, stage ? RHIFormat::R8_UNORM : RHIFormat::R32_FLOAT, true));
            RHIBufferDesc desc;
            desc.size = sizeof(params);
            desc.memoryType = RHIMemoryType::Upload;
            desc.usage = RHIBufferUsage::Constant;
            output.constants = device.CreateBuffer(desc);
            ASSERT_TRUE(output.constants);
            auto* mapped = output.constants->Map();
            ASSERT_TRUE(mapped);
            std::memcpy(mapped, &params, sizeof(params));
            ASSERT_TRUE(output.constants->CommitMappedWrite());
            RHIDescriptorSetDesc binding;
            binding.SetLayout(setLayout.Get()).BindBuffer(0, output.constants.Get(), 0, sizeof(params))
                .BindTexture(1, z.srv.Get()).BindTexture(2, normal.srv.Get()).BindTexture(3, input.srv.Get())
                .BindTexture(4, prior.srv.Get()).BindTexture(5, motion.srv.Get()).BindTexture(6, oldDepth.srv.Get())
                .BindSampler(7, sampler.Get());
            output.set = device.CreateDescriptorSet(binding);
            ASSERT_TRUE(output.set && output.set->IsReadyForBinding(setLayout.Get()));
            auto* target = output.texture.Get();
            commands->TextureBarrier(target, RHIResourceState::Undefined, RHIResourceState::RenderTarget);
            RHIRenderPassDesc pass;
            pass.AddColorAttachment(output.rtv.Get(), RHILoadOp::Clear, RHIStoreOp::Store, sentinel);
            pass.SetRenderArea(0,0,width,height);
            commands->BeginRenderPass(pass);
            commands->SetViewport({0,0,float32(width),float32(height),0,1});
            commands->SetScissor({0,0,width,height});
            commands->SetPipeline(pipelines[stage].Get());
            commands->SetDescriptorSet(0, output.set.Get());
            commands->Draw(3,1,0,0);
            commands->EndRenderPass();
            commands->TextureBarrier(target, RHIResourceState::RenderTarget, RHIResourceState::CopySource);
            commands->CopyTextureToBuffer(target, output.transfer.Get(), copy);
            commands->TextureBarrier(target, RHIResourceState::CopySource, RHIResourceState::ShaderResource);
        };
        Constants params;
        ASSERT_NO_FATAL_FAILURE(draw(0, scene, scene, surface, params));
        ASSERT_NO_FATAL_FAILURE(draw(1, scene, surface, horizon, params));
        ASSERT_NO_FATAL_FAILURE(draw(2, scene, horizon, horizontal, params));
        ASSERT_NO_FATAL_FAILURE(draw(3, scene, horizontal, vertical, params));
        ASSERT_NO_FATAL_FAILURE(draw(4, scene, vertical, reset, params));
        params.filter[3] = 1.f;
        ASSERT_NO_FATAL_FAILURE(draw(4, scene, vertical, temporal, params));
        params.filter[3] = 0.f;
        ASSERT_NO_FATAL_FAILURE(draw(2, scene, signal, testX, params));
        ASSERT_NO_FATAL_FAILURE(draw(3, scene, signal, testY, params));
        // The original depth pattern has a background row at y=0.
        ASSERT_NO_FATAL_FAILURE(draw(3, plane, signal, borderY, params));
        ASSERT_NO_FATAL_FAILURE(draw(0, plane, plane, flatSurface, params));
        ASSERT_NO_FATAL_FAILURE(draw(1, plane, flatSurface, unoccluded, params));
        // Rigidly rotate the orthographic camera and reconstruct the normal
        // from depth. All three coordinates now enter the view-depth dot.
        params.depth[3] = 0.f;
        params.position = {1.25f,-2.5f,0.75f,1};
        params.forward = {2,-2,1,0};
        params.inverse = {1.f/3,2.f/3,2.f/3,0, -1.f/3,-1.f/6,1.f/3,0,
                          4.f/3,-4.f/3,2.f/3,0, 1.25f,-2.5f,0.75f,1};
        for (uint32 component = 0; component < 3; ++component)
        {
            params.inverse[component] *= width / 32.f;
            params.inverse[4 + component] *= height / 16.f;
        }
        ASSERT_NO_FATAL_FAILURE(draw(1, scene, surface, rotated, params));
        commands->End();
        const auto submitted = device.SubmitCommandContext(commands.Get(), fence.Get());
        ASSERT_NE(submitted, 0u);
        device.WaitForFence(fence.Get(), submitted);
        ASSERT_GE(fence->GetCompletedValue(), submitted);
        ASSERT_EQ(device.QueryRuntimeStatus(), RHIDeviceRuntimeStatus::Ready);

        const auto read = [&](const Texture& t, auto& data)
        {
            const auto* bytes = static_cast<const uint8*>(t.transfer->Map());
            ASSERT_TRUE(bytes);
            for (uint32 y = 0; y < height; ++y)
                std::memcpy(&data[y*width], bytes+y*pitch, width*sizeof(data[0]));
            t.transfer->Unmap();
        };
        std::array<float32,pixels> observedDepth;
        ASSERT_NO_FATAL_FAILURE(read(surface, observedDepth));
        ASSERT_EQ(observedDepth, depth);
        ASSERT_NO_FATAL_FAILURE(read(flatSurface, observedDepth));
        ASSERT_EQ(observedDepth, flat);
        BytePlane ao, xPass, yPass, current, blended, edgeX, edgeY, white, tilt, flatEdgeY;
        ASSERT_NO_FATAL_FAILURE(read(horizon, ao));
        ASSERT_NO_FATAL_FAILURE(read(horizontal, xPass));
        ASSERT_NO_FATAL_FAILURE(read(vertical, yPass));
        ASSERT_NO_FATAL_FAILURE(read(reset, current));
        ASSERT_NO_FATAL_FAILURE(read(temporal, blended));
        ASSERT_NO_FATAL_FAILURE(read(testX, edgeX));
        ASSERT_NO_FATAL_FAILURE(read(testY, edgeY));
        ASSERT_NO_FATAL_FAILURE(read(borderY, flatEdgeY));
        ASSERT_NO_FATAL_FAILURE(read(unoccluded, white));
        ASSERT_NO_FATAL_FAILURE(read(rotated, tilt));
        for (uint32 i = 0; i < pixels; ++i)
        {
            ASSERT_EQ(white[i], 255u) << i;
            ASSERT_EQ(current[i], yPass[i]) << i;
            if (i < width || i%width >= 16)
            {
                ASSERT_EQ(ao[i], 255u) << i;
                ASSERT_EQ(xPass[i], 255u) << i;
                ASSERT_EQ(yPass[i], 255u) << i;
                ASSERT_EQ(blended[i], 255u) << i;
            }
        }
        // At two pixels (0.125 m), the four directions cross the 0.25 m
        // step twice at x=15, once at x=14. Each contributes 0.25^2 /
        // (0.125^2 + 0.25^2) = 0.8. Visibility is therefore 0.6 / 0.8.
        EXPECT_EQ(ao[at(13,8)], 255u);
        EXPECT_EQ(ao[at(14,8)], 204u);
        EXPECT_EQ(ao[at(15,8)], 153u);
        EXPECT_EQ(tilt[at(14,8)], 204u);
        EXPECT_EQ(tilt[at(15,8)], 153u);
        // Radius one has neighbor weight exp(-1/2). The depth edge
        // suppresses the right term at x=15, leaving (153+204*w)/(1+w).
        EXPECT_EQ(xPass[at(15,8)], 172u);
        EXPECT_EQ(yPass[at(15,8)], 172u);
        // At y=2 one direction lands on background row zero. The vertical
        // pass therefore mixes the resulting 204 into the 172 at y=3.
        EXPECT_EQ(xPass[at(15,2)], 204u);
        EXPECT_EQ(yPass[at(15,3)], 181u);
        // Inject a binary AO step independent of the horizon. Equal-depth
        // aligned normals mix with w/(1+2*w), the side-facing patch must not.
        EXPECT_EQ(edgeX[at(7,12)], 70u);
        EXPECT_EQ(edgeX[at(8,12)], 185u);
        EXPECT_EQ(edgeX[at(7,9)], 0u);
        EXPECT_EQ(edgeX[at(8,9)], 255u);
        EXPECT_EQ(edgeY[at(12,7)], 70u);
        EXPECT_EQ(edgeY[at(12,8)], 185u);
        EXPECT_EQ(edgeY[at(9,7)], 0u);
        EXPECT_EQ(edgeY[at(9,8)], 255u);
        // Only the in-bounds neighbor contributes to the denominator.
        // R8 round(255/(1+w)) = 159, whereas clamping the missing tap gives 185.
        EXPECT_EQ(edgeX[at(0,5)], 159u);
        EXPECT_EQ(edgeX[at(width-1,5)], 159u);
        EXPECT_EQ(flatEdgeY[at(5,0)], 159u);
        EXPECT_EQ(flatEdgeY[at(5,height-1)], 159u);
        EXPECT_EQ(blended[at(15,8)], 234u); // 25% 172, 75% 255
        EXPECT_EQ(blended[at(14,8)], 232u); // 255 clamped to neighbor maximum 241
        EXPECT_EQ(blended[at(15,6)], 202u); // reprojects onto (14,7), history 212
        EXPECT_EQ(blended[at(15,10)], 172u); // history depth mismatch
        EXPECT_EQ(blended[at(15,12)], 172u); // out-of-bounds velocity
        ::testing::Test::RecordProperty("Adapter", device.GetCapabilities().adapterName);
        ::testing::Test::RecordProperty("Driver", device.GetCapabilities().driverVersion);
        const auto record = [](const char* key, uint8 value)
        {
            const std::string prefix = width == 32 && height == 16
                ? std::string{} : "Extent" + std::to_string(width) + "x" + std::to_string(height);
            ::testing::Test::RecordProperty(prefix + key, std::to_string(value));
        };
        record("Plane", white[at(15,8)]);
        record("Background", blended[at(15,0)]);
        record("Horizon", ao[at(15,8)]);
        record("RotatedHorizon", tilt[at(15,8)]);
        record("Horizontal", xPass[at(15,8)]);
        record("Vertical", yPass[at(15,3)]);
        record("NormalEdgeX", edgeX[at(7,9)]);
        record("NormalEdgeY", edgeY[at(9,7)]);
        record("FlatMixX", edgeX[at(7,12)]);
        record("FlatMixY", edgeY[at(12,7)]);
        record("Reset", current[at(15,8)]);
        record("History", blended[at(15,8)]);
        record("Clamped", blended[at(14,8)]);
        record("Reprojected", blended[at(15,6)]);
        record("RejectedDepth", blended[at(15,10)]);
        record("Outside", blended[at(15,12)]);
        record("LeftEdge", edgeX[at(0,5)]);
        record("RightEdge", edgeX[at(width-1,5)]);
        record("TopEdge", flatEdgeY[at(5,0)]);
        record("BottomEdge", flatEdgeY[at(5,height-1)]);
    }

    inline void ValidateAmbientProjectionNative(IRHIDevice& device, const std::filesystem::path& directory)
    {
        ASSERT_NO_FATAL_FAILURE((ValidateAmbientProjectionExtent<32, 16>(device, directory)));
        // Neither dimension has an exact binary reciprocal at this size.
        ASSERT_NO_FATAL_FAILURE((ValidateAmbientProjectionExtent<48, 27>(device, directory)));
    }
}
