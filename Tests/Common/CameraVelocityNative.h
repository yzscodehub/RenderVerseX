#pragma once

#include "Core/MathTypes.h"
#include "RHI/RHI.h"
#include "ShaderCompiler/ShaderCompiler.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace RVX::Test::CameraVelocity
{
    inline constexpr uint32 Width = 11, Height = 7;
    inline constexpr float32 Threshold = 1.e-6f;
    using Matrix = std::array<float32, 16>; // Mathematical rows, transposed only for upload.
    using Vector = std::array<double, 4>;

    struct Case
    {
        std::string name;
        Matrix inverse, previous;
        float32 history = 1.f, clear = 1.f;
    };

    inline std::vector<Case> Cases()
    {
        constexpr Matrix identity{1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
        constexpr Matrix inverse{
            0.75f,0.125f,-0.25f,0.33f, -0.21f,1.25f,0.17f,-0.09f,
            0.065f,-0.15f,1.2f,0.07f, 0.05f,-0.125f,0.21f,1.15f};
        constexpr Matrix previous{
            1.21f,-0.13f,0.24f,-0.25f, 0.15f,0.65f,-0.31f,0.13f,
            0.1f,-0.21f,0.75f,0.125f, -0.08f,0.17f,0.19f,0.95f};
        std::vector<Case> cases{
            {"Reset", inverse, previous, 0.f},
            {"HistoryThreshold", inverse, previous, 0.5f},
            {"PixelCenters", identity, {0,0,0,0, 0,0,0,0, 0,0,1,0, 0,0,0,1}},
            {"AsymmetricForward", inverse, previous},
            {"AsymmetricReverse", inverse, previous, std::nextafter(0.5f, 1.f), 0.f}
        };
        // A constant fourth row makes each comparison exact in FP32, even
        // with contraction. Scale the numerator so division stays in RG16F.
        for (float32 sign : {1.f, -1.f})
        for (float32 magnitude : {std::nextafter(Threshold, 0.f), Threshold, std::nextafter(Threshold, 1.f)})
        {
            const auto suffix = std::string(sign > 0 ? "Positive" : "Negative") +
                (magnitude < Threshold ? "Inside" : magnitude > Threshold ? "Outside" : "Equal");
            Matrix world = identity;
            world[15] = sign*magnitude;
            Matrix scaled = identity;
            scaled[0] = 0.25f*Threshold;
            scaled[5] = -0.5f*Threshold;
            scaled[3] = 0.125f;
            scaled[7] = -0.25f;
            cases.push_back({"WorldW" + suffix, world, scaled});
            scaled[3] *= Threshold;
            scaled[7] *= Threshold;
            scaled[15] = sign*magnitude;
            cases.push_back({"ClipW" + suffix, identity, scaled});
        }
        return cases;
    }

    inline Vector Transform(const Matrix& matrix, const Vector& point)
    {
        Vector result{};
        for (uint32 row = 0; row < 4; ++row)
        for (uint32 col = 0; col < 4; ++col)
            result[row] += double(matrix[row*4+col])*point[col];
        return result;
    }

    struct Reference
    {
        double x = 0, y = 0;
        bool zero = true;
    };

    inline Reference Project(const Case& test, uint32 x, uint32 y, float32 depth)
    {
        if (test.history <= 0.5f || std::abs(double(depth)-test.clear) <= Threshold) return {};
        // Pixel coordinates have an upper-left origin on both APIs.
        const Vector current{(2.0*x+1.0)/Width-1.0, 1.0-(2.0*y+1.0)/Height, depth, 1.0};
        auto world = Transform(test.inverse, current);
        if (std::abs(world[3]) > Threshold)
            for (uint32 i = 0; i < 3; ++i) world[i] /= world[3];
        world[3] = 1.0;
        const auto prior = Transform(test.previous, world);
        if (std::abs(prior[3]) <= Threshold) return {};
        return {current[0]-prior[0]/prior[3], current[1]-prior[1]/prior[3], false};
    }

    inline void Validate(IRHIDevice& device, const std::filesystem::path& shaderDirectory)
    {
        auto compiler = CreateShaderCompiler();
        ASSERT_TRUE(compiler);
        std::array<RHIShaderRef, 3> shaders;
        for (uint32 i = 0; i < shaders.size(); ++i)
        {
            const auto path = shaderDirectory / "PostProcess" / (i == 1 ? "ToneMapping.hlsl" : "CameraVelocity.hlsl");
            const auto name = path.string();
            std::ifstream file(path, std::ios::binary);
            ASSERT_TRUE(file) << name;
            const std::string source{std::istreambuf_iterator<char>(file), {}};
            ShaderCompileOptions options;
            options.sourcePath = name.c_str();
            options.sourceCode = source.c_str();
            options.targetBackend = device.GetBackendType();
            options.stage = i == 2 ? RHIShaderStage::Pixel : RHIShaderStage::Vertex;
            options.entryPoint = i == 2 ? "PSMain" : "VSMain";
            options.targetProfile = i == 2 ? "ps_6_0" : "vs_6_0";
            if (i == 1)
                options.defines.push_back({"RVX_FULLSCREEN_UV_Y_MATCHES_CLIP_Y",
                    options.targetBackend == RHIBackendType::Vulkan ? "1" : "0"});
            const auto code = compiler->Compile(options);
            ASSERT_TRUE(code.success) << name << " " << options.entryPoint << " " << code.errorMessage;
            RHIShaderDesc desc;
            desc.stage = options.stage;
            desc.entryPoint = options.entryPoint;
            desc.bytecode = code.bytecode.data();
            desc.bytecodeSize = code.bytecode.size();
            shaders[i] = device.CreateShader(desc);
            ASSERT_TRUE(shaders[i]);
        }
        RHIDescriptorSetLayoutDesc bindings;
        bindings.AddBinding(0, RHIBindingType::UniformBuffer, RHIShaderStage::Pixel);
        bindings.AddBinding(1, RHIBindingType::SampledTexture, RHIShaderStage::Pixel);
        bindings.AddBinding(2, RHIBindingType::Sampler, RHIShaderStage::Pixel);
        bindings.AddBinding(3, RHIBindingType::SampledTexture, RHIShaderStage::Pixel);
        auto setLayout = device.CreateDescriptorSetLayout(bindings);
        ASSERT_TRUE(setLayout);
        RHIPipelineLayoutDesc layoutDesc;
        layoutDesc.setLayouts = {setLayout.Get()};
        auto layout = device.CreatePipelineLayout(layoutDesc);
        ASSERT_TRUE(layout);
        std::array<RHIPipelineRef, 2> pipelines;
        for (uint32 i = 0; i < pipelines.size(); ++i)
        {
            RHIGraphicsPipelineDesc desc;
            desc.vertexShader = shaders[i].Get();
            desc.pixelShader = shaders[2].Get();
            desc.pipelineLayout = layout.Get();
            desc.rasterizerState = RHIRasterizerState::NoCull();
            desc.depthStencilState = RHIDepthStencilState::Disabled();
            desc.numRenderTargets = 1;
            desc.renderTargetFormats[0] = RHIFormat::RG16_FLOAT;
            desc.depthStencilFormat = RHIFormat::Unknown;
            desc.primitiveTopology = RHIPrimitiveTopology::TriangleList;
            pipelines[i] = device.CreateGraphicsPipeline(desc);
            ASSERT_TRUE(pipelines[i]);
        }

        constexpr uint32 pitch = 256;
        static_assert(Width*sizeof(uint32) <= pitch);
        const std::array<float32, Width> depths{
            0.f, std::nextafter(Threshold, 0.f), Threshold, std::nextafter(Threshold, 1.f),
            0.125f, 0.37f, 0.625f, 0.85f, 1.f-1.1e-6f, 1.f-0.5e-6f, 1.f};
        const auto sampleDepth = [&](uint32 x, uint32 y) { return depths[(x+3*y)%Width]; };
        auto depth = device.CreateTexture(RHITextureDesc::Texture2D(Width, Height, RHIFormat::D32_FLOAT,
            RHITextureUsage::DepthStencil | RHITextureUsage::ShaderResource | RHITextureUsage::CopyDst));
        constexpr RHIClearColor sentinel{16.f, -16.f, 0.f, 0.f};
        auto targetDesc = RHITextureDesc::Texture2D(Width, Height, RHIFormat::RG16_FLOAT,
            RHITextureUsage::RenderTarget | RHITextureUsage::CopySrc);
        targetDesc.SetOptimizedClearColor(sentinel);
        auto target = device.CreateTexture(targetDesc);
        ASSERT_TRUE(depth && target);
        RHITextureViewDesc view;
        view.type = RHITextureViewType::ShaderResource;
        view.format = RHIFormat::D32_FLOAT;
        view.subresourceRange.aspect = RHITextureAspect::Depth;
        auto srv = device.CreateTextureView(depth.Get(), view);
        view = {};
        view.type = RHITextureViewType::RenderTarget;
        view.format = RHIFormat::RG16_FLOAT;
        auto rtv = device.CreateTextureView(target.Get(), view);
        auto sampler = device.CreateSampler(RHISamplerDesc::PointClamp());
        ASSERT_TRUE(srv && rtv && sampler);
        RHIBufferDesc uploadDesc;
        uploadDesc.size = pitch*Height;
        uploadDesc.memoryType = RHIMemoryType::Upload;
        uploadDesc.usage = RHIBufferUsage::CopySrc;
        auto upload = device.CreateBuffer(uploadDesc);
        ASSERT_TRUE(upload);
        auto* data = static_cast<float32*>(upload->Map());
        ASSERT_TRUE(data);
        for (uint32 y = 0; y < Height; ++y)
        for (uint32 x = 0; x < Width; ++x)
            data[y*pitch/sizeof(float32)+x] = sampleDepth(x,y);
        ASSERT_TRUE(upload->CommitMappedWrite());

        struct Draw
        {
            RHIBufferRef constants, readback;
            RHIDescriptorSetRef set;
        };
        const auto cases = Cases();
        std::vector<Draw> draws(cases.size()*pipelines.size());
        for (size_t i = 0; i < draws.size(); ++i)
        {
            auto& draw = draws[i];
            const auto& test = cases[i/pipelines.size()];
            std::array<float32, 64> constants{};
            for (uint32 col = 0; col < 4; ++col)
            for (uint32 row = 0; row < 4; ++row)
            {
                constants[col*4+row] = test.inverse[row*4+col];
                constants[16+col*4+row] = test.previous[row*4+col];
            }
            constants[32] = Width; constants[33] = Height;
            constants[34] = 1.f/Width; constants[35] = 1.f/Height;
            constants[36] = test.history; constants[38] = test.clear; constants[39] = Threshold;
            RHIBufferDesc cb;
            cb.size = sizeof(constants);
            cb.memoryType = RHIMemoryType::Upload;
            cb.usage = RHIBufferUsage::Constant;
            draw.constants = device.CreateBuffer(cb);
            ASSERT_TRUE(draw.constants);
            auto* mapped = draw.constants->Map();
            ASSERT_TRUE(mapped);
            std::memcpy(mapped, constants.data(), sizeof(constants));
            ASSERT_TRUE(draw.constants->CommitMappedWrite());
            RHIDescriptorSetDesc binding;
            binding.SetLayout(setLayout.Get()).BindBuffer(0, draw.constants.Get(), 0, sizeof(constants))
                .BindTexture(1, srv.Get()).BindSampler(2, sampler.Get()).BindTexture(3, srv.Get());
            draw.set = device.CreateDescriptorSet(binding);
            ASSERT_TRUE(draw.set && draw.set->IsReadyForBinding(setLayout.Get()));
            RHIBufferDesc read;
            read.size = pitch*Height;
            read.memoryType = RHIMemoryType::Readback;
            read.usage = RHIBufferUsage::CopyDst;
            draw.readback = device.CreateBuffer(read);
            ASSERT_TRUE(draw.readback);
        }

        auto commands = device.CreateCommandContext(RHICommandQueueType::Graphics);
        auto fence = device.CreateFence(0);
        ASSERT_TRUE(commands && fence);
        commands->Begin();
        RHIBufferTextureCopyDesc copy;
        copy.bufferRowPitch = pitch;
        copy.textureRegion = {0,0,Width,Height};
        commands->TextureBarrier(depth.Get(), RHIResourceState::Undefined, RHIResourceState::CopyDest);
        commands->CopyBufferToTexture(upload.Get(), depth.Get(), copy);
        commands->TextureBarrier(depth.Get(), RHIResourceState::CopyDest, RHIResourceState::ShaderResource);
        RHIRenderPassDesc pass;
        pass.AddColorAttachment(rtv.Get(), RHILoadOp::Clear, RHIStoreOp::Store, sentinel);
        pass.SetRenderArea(0,0,Width,Height);
        for (size_t i = 0; i < draws.size(); ++i)
        {
            commands->TextureBarrier(target.Get(), i ? RHIResourceState::CopySource : RHIResourceState::Undefined,
                                     RHIResourceState::RenderTarget);
            commands->BeginRenderPass(pass);
            commands->SetViewport({0,0,float32(Width),float32(Height),0,1});
            commands->SetScissor({0,0,Width,Height});
            commands->SetPipeline(pipelines[i%pipelines.size()].Get());
            commands->SetDescriptorSet(0, draws[i].set.Get());
            commands->Draw(3,1,0,0);
            commands->EndRenderPass();
            commands->TextureBarrier(target.Get(), RHIResourceState::RenderTarget, RHIResourceState::CopySource);
            commands->CopyTextureToBuffer(target.Get(), draws[i].readback.Get(), copy);
        }
        commands->End();
        const auto submitted = device.SubmitCommandContext(commands.Get(), fence.Get());
        ASSERT_NE(submitted, 0u);
        device.WaitForFence(fence.Get(), submitted);
        ASSERT_GE(fence->GetCompletedValue(), submitted);
        ASSERT_EQ(device.QueryRuntimeStatus(), RHIDeviceRuntimeStatus::Ready);

        double maxError = 0;
        uint32 zeroPixels = 0, projectedPixels = 0;
        std::array<uint32, Width*Height> standalone{};
        for (size_t i = 0; i < draws.size(); ++i)
        {
            const auto& test = cases[i/pipelines.size()];
            const bool production = i%pipelines.size() != 0;
            SCOPED_TRACE(test.name);
            SCOPED_TRACE(production ? "ToneMapping VS" : "CameraVelocity VS");
            const auto* bytes = static_cast<const uint8*>(draws[i].readback->Map());
            ASSERT_TRUE(bytes);
            std::array<uint32, Width*Height> image{};
            for (uint32 y = 0; y < Height; ++y)
                std::memcpy(&image[y*Width], bytes+y*pitch, Width*sizeof(uint32));
            draws[i].readback->Unmap();
            if (!production) standalone = image;
            for (uint32 y = 0; y < Height; ++y)
            for (uint32 x = 0; x < Width; ++x)
            {
                const auto j = x+y*Width;
                ASSERT_EQ(image[j], standalone[j]) << x << "," << y;
                const auto velocity = glm::unpackHalf2x16(image[j]);
                const auto ref = Project(test, x, y, sampleDepth(x,y));
                if (ref.zero) ++zeroPixels;
                else ++projectedPixels;
                for (int c = 0; c < 2; ++c)
                {
                    const double actual = velocity[c], expected = c ? ref.y : ref.x;
                    ASSERT_TRUE(std::isfinite(actual) && std::isfinite(expected)) << x << "," << y << " channel " << c;
                    // Budget one half-precision spacing plus FP32 arithmetic.
                    // A disabled history, background or invalid clip W is exact.
                    const double spacing = std::ldexp(1.0, std::ilogb((std::max)(std::abs(expected), 0x1p-14))-10);
                    const double tolerance = ref.zero ? 0.0 : spacing + 2.e-6;
                    const double error = std::abs(actual-expected);
                    ASSERT_LE(error, tolerance) << x << "," << y << " channel " << c
                        << " projected " << expected << " read " << actual;
                    maxError = (std::max)(maxError, error);
                }
            }
        }
        ASSERT_GT(projectedPixels, 0u);
        ASSERT_GT(zeroPixels, 0u);
        ::testing::Test::RecordProperty("Adapter", device.GetCapabilities().adapterName);
        ::testing::Test::RecordProperty("Driver", device.GetCapabilities().driverVersion);
        ::testing::Test::RecordProperty("ProjectionCases", std::to_string(cases.size()));
        ::testing::Test::RecordProperty("VertexPrograms", std::to_string(pipelines.size()));
        ::testing::Test::RecordProperty("ZeroPixels", std::to_string(zeroPixels));
        ::testing::Test::RecordProperty("ProjectedPixels", std::to_string(projectedPixels));
        ::testing::Test::RecordProperty("MaxAbsError", std::to_string(maxError));
    }
}

namespace RVX::Test
{
    inline void ValidateCameraVelocityNative(IRHIDevice& device, const std::filesystem::path& shaderDirectory)
    {
        CameraVelocity::Validate(device, shaderDirectory);
    }
}
