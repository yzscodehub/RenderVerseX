#pragma once

#include "Common/GpuTestUtils.h"
#include "Core/MathTypes.h"
#include "EngineDevelopmentComposition/EngineDevelopmentComposition.h"
#include "Render/PipelineCache.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <limits>
#include <string>
#include <vector>

namespace RVX::Test
{
inline void RunTAAStableGridReference(RHIBackendType backend)
{
    RHIDeviceDesc deviceDesc;
    auto device = CreateNativeValidationDevice(backend, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, backend);
    const auto shaderRoot = std::filesystem::path(__FILE__).parent_path().parent_path().parent_path() /
        "Source/Runtime/Render/Shaders";
    auto provider = CreateDevelopmentShaderProgramProviderFactory(shaderRoot)();
    ASSERT_TRUE(provider);
    PipelineCache cache(*provider);
    ASSERT_TRUE(cache.Initialize(device.get(), shaderRoot.string())) << cache.GetLastError();
    auto* pipeline = cache.GetTAAResolvePipeline(RHIFormat::RGBA32_FLOAT);
    auto* layout = cache.GetTAASetLayout();
    ASSERT_TRUE(pipeline && layout) << cache.GetLastError();

    constexpr uint32 width = 8, height = 4, pitch = 256;
    struct Case { Vec2 current, previous, motion; bool history; bool reactive;
                  bool opaque = false; bool depthReject = false; bool gi = false;
                  float32 giHistoryCount = 31.0f; bool frozenGrid = false;
                  bool hdrEdge = false; bool staticCoverage = false;
                  bool invalidCenterDepth = false; };
    const std::array<Case, 21> cases{{
        // Exact binary fractions isolate resolve arithmetic from the native
        // sampler's 8-bit fractional filtering precision. Production Halton
        // jitter is additionally exercised by the full-resolution series.
        {{0.25f, -0.25f}, {-0.375f, 0.375f}, {0, 0}, false, false},
        {{-0.375f, 0.375f}, {0.25f, -0.25f}, {0, 0}, true, true},
        {{0.25f, -0.25f}, {-0.375f, 0.375f}, {0, 0}, true, false},
        {{-0.375f, 0.375f}, {0.25f, -0.25f}, {0.5f, -0.25f}, true, false},
        {{0.25f, -0.25f}, {-0.375f, 0.375f}, {0, 0}, false, false, true},
        {{0.25f, -0.25f}, {-0.375f, 0.375f}, {0, 0}, true, false, true},
        {{-0.375f, 0.375f}, {0.25f, -0.25f}, {0.5f, -0.25f}, true, false, true},
        {{0.25f, -0.25f}, {-0.375f, 0.375f}, {0, 0}, true, false, true, true},
        {{0, 0}, {0, 0}, {0, 0}, true, false, false, false, true},
        {{0, 0}, {0, 0}, {0, 0}, false, false, false, false, true},
        {{0, 0}, {0, 0}, {0, 0}, true, true, false, false, true},
        {{0, 0}, {0, 0}, {0, 0}, true, false, false, true, true},
        {{0, 0}, {0, 0}, {0, 0}, true, false, false, false, true, 1.0f},
        {{0, 0}, {0, 0}, {0, 0}, true, false, false, false, true, 256.0f},
        {{0, 0}, {0, 0}, {0.5f, 0}, true, false, false, false, true},
        {{0, 0}, {0, 0}, {0.5f, 0}, true, false, false, false, true, 31.0f, true},
        {{0, 0}, {0, 0}, {0, 0}, false, false, false, false, false, 1.0f, false, true},
        // The prior depth is present one texel away, absent entirely, or
        // accompanied by actual half-pixel motion at a reactive receiver.
        {{0, 0}, {0, 0}, {0, 0}, true, true, false, false, false, 1.0f, false, false, true},
        {{0, 0}, {0, 0}, {0, 0}, true, true, false, true, false, 1.0f, false, false, true},
        {{0, 0}, {0, 0}, {0.5f, 0}, true, true, false, false, false, 1.0f, false, false, true},
        // An invalid transparent candidate writes zero depth. A valid
        // adjacent sample cannot make the center a stationary receiver.
        {{0, 0}, {0, 0}, {0, 0}, true, true, false, false, false, 1.0f, false, false, true, true},
    }};

    // The probe is texel (3,1). Its current device depth 0.75 means 2 m.
    // The default prior footprint is (4.25,1.75) at 4 m. A positive answer
    // requires the camera transform, not the stationary or velocity-only path.
    enum class Change : uint8
    {
        None, LongHistory, NearDepth, FarDepth, WrongDepth, ZeroDepth, BadColor,
        BadAge, InfiniteAge, Mask, Coverage, Reset, SingularDepth, ZeroWeight
    };
    struct MotionCase
    {
        const char* name;
        uint32 expectedAge;
        Change change = Change::None;
        float32 x = 4.25f, y = 1.75f;
        float32 z = 0.5f, w = 2.0f;
        float32 velocityError = 0.0f;
    };
    constexpr MotionCase motionCases[]{
        {"WeightedMin", 4}, {"AgeCap", 8, Change::LongHistory},
        {"DepthInsideTolerance", 4, Change::NearDepth},
        {"DepthOutsideTolerance", 1, Change::FarDepth},
        {"CurrentDepthIsWrong", 1, Change::WrongDepth},
        {"ZeroDepth", 1, Change::ZeroDepth}, {"InvalidRGB", 1, Change::BadColor},
        {"InvalidAge", 1, Change::BadAge}, {"InfiniteAge", 1, Change::InfiniteAge},
        {"ReactiveNeighbor", 1, Change::Mask}, {"PartialCoverage", 1, Change::Coverage},
        {"NoHistory", 1, Change::Reset}, {"SingularDepth", 1, Change::SingularDepth},
        {"VelocityAtLimit", 4, Change::None, 4.25f, 1.75f, 0.5f, 2, 1},
        {"VelocityMismatch", 1, Change::None, 4.25f, 1.75f, 0.5f, 2, 1.125f},
        {"NearPlane", 4, Change::None, 4.25f, 1.75f, 0},
        {"FarPlane", 4, Change::None, 4.25f, 1.75f, 1},
        {"BeforeNear", 1, Change::None, 4.25f, 1.75f, -0.125f},
        {"BeyondFar", 1, Change::None, 4.25f, 1.75f, 1.125f},
        {"BehindCamera", 1, Change::None, 4.25f, 1.75f, 0.5f, -2},
        {"ZeroW", 1, Change::None, 4.25f, 1.75f, 0.5f, 0},
        {"FirstTexel", 8, Change::None, 0, 0},
        {"OutsideLeft", 1, Change::None, -0.125f, 1},
        {"OutsideTop", 1, Change::None, 3, -0.125f},
        {"OutsideBottom", 1, Change::None, 3, 3.125f},
        {"FourPixels", 8, Change::ZeroWeight, 7, 1},
        {"OverFourPixels", 1, Change::None, 7, 2},
    };
    uint32 motionAccepted = 0, motionRejected = 0, motionDepthChecks = 0;
    for (uint32 caseIndex = 0; caseIndex < cases.size() + std::size(motionCases); ++caseIndex)
    {
        SCOPED_TRACE(caseIndex);
        const auto* motion = caseIndex < cases.size() ? nullptr : &motionCases[caseIndex - cases.size()];
        SCOPED_TRACE(motion ? motion->name : "StableGrid");
        const Case test = motion ? Case{
            {-0.25f, 0.25f}, {0.25f, -0.25f},
            {3.0f - motion->x + motion->velocityError, 1.0f - motion->y},
            motion->change != Change::Reset, false, true, false, true} : cases[caseIndex];
        const Vec2 currentRaster(-test.current.x, test.current.y);
        const Vec2 previousRaster(-test.previous.x, test.previous.y);
        const Vec2 velocityPixels = test.motion + currentRaster - previousRaster;
        const std::array<RHIFormat, 6> formats{
            RHIFormat::RGBA32_FLOAT, RHIFormat::RGBA32_FLOAT,
            RHIFormat::R32_FLOAT, RHIFormat::R32_FLOAT,
            RHIFormat::RG32_FLOAT, RHIFormat::R32_FLOAT};
        const std::array<uint32, 6> channels{4, 4, 1, 1, 2, 1};
        std::array<RHITextureRef, 6> sources;
        std::array<RHITextureViewRef, 6> srvs;
        std::array<RHIBufferRef, 6> uploads;
        auto commands = device->CreateCommandContext(RHICommandQueueType::Graphics);
        ASSERT_TRUE(commands);
        commands->Begin();
        for (uint32 i = 0; i < sources.size(); ++i)
        {
            auto desc = RHITextureDesc::Texture2D(width, height, formats[i],
                RHITextureUsage::ShaderResource | RHITextureUsage::CopyDst);
            sources[i] = device->CreateTexture(desc);
            ASSERT_TRUE(sources[i]);
            RHITextureViewDesc view;
            view.type = RHITextureViewType::ShaderResource;
            view.format = formats[i];
            srvs[i] = device->CreateTextureView(sources[i].Get(), view);
            ASSERT_TRUE(srvs[i]);
            RHIBufferDesc upload;
            upload.size = pitch * height;
            upload.usage = RHIBufferUsage::CopySrc;
            upload.memoryType = RHIMemoryType::Upload;
            uploads[i] = device->CreateBuffer(upload);
            ASSERT_TRUE(uploads[i]);
            auto* bytes = static_cast<uint8*>(uploads[i]->Map());
            ASSERT_TRUE(bytes);
            std::memset(bytes, 0, pitch * height);
            for (uint32 y = 0; y < height; ++y)
            {
                auto* row = reinterpret_cast<float32*>(bytes + y * pitch);
                for (uint32 x = 0; x < width; ++x)
                {
                    auto* p = row + x * channels[i];
                    if (motion && i != 4)
                    {
                        const auto change = motion->change;
                        // Top right is the least-weighted history tap (1/16).
                        // A single invalid contributing tap invalidates the footprint.
                        const bool weak = x == 5 && y == 1;
                        const bool neighbor = x == 4 && y == 2;
                        if (i == 0)
                        {
                            p[0] = 0.125f; p[1] = 0.25f; p[2] = 0.5f;
                            p[3] = neighbor && change == Change::Coverage ? 0.0f : 1.0f;
                        }
                        else if (i == 1)
                        {
                            p[0] = p[1] = p[2] = 1.0f;
                            p[3] = 12.0f;
                            if (x == 4 && y == 1) p[0] = 2.0f;
                            if (neighbor) p[2] = 5.0f;
                            if (x == 5 && y == 2) p[0] = p[1] = p[2] = 9.0f;
                            if (weak)
                            {
                                p[1] = change == Change::BadColor ? 1.0e21f : 3.0f;
                                if (change != Change::LongHistory) p[3] = 3.0f;
                                if (change == Change::BadAge) p[3] = 0.5f;
                                if (change == Change::InfiniteAge) p[3] = std::numeric_limits<float32>::infinity();
                            }
                        }
                        else if (i == 2) p[0] = 0.75f;
                        else if (i == 3)
                        {
                            p[0] = 6.0f / (2.0f - motion->z);
                            if (weak && change == Change::NearDepth) p[0] += 0.03125f;
                            if (weak && change == Change::FarDepth) p[0] += 0.046875f;
                            if (weak && change == Change::WrongDepth) p[0] = 2.0f;
                            if (weak && change == Change::ZeroDepth) p[0] = 0.0f;
                            if (x == 7 && y == 2 && change == Change::ZeroWeight) p[0] = 0.0f;
                        }
                        else p[0] = neighbor && change == Change::Mask ? 1.0f : 0.0f;
                    }
                    else if (i < 2)
                    {
                        // Independent affine world-color reference. Raster
                        // samples move; a stable output pixel keeps this color.
                        const float32 sx = static_cast<float32>(x) -
                            (i == 0 ? currentRaster.x + test.motion.x : 0.0f);
                        const float32 sy = static_cast<float32>(y) -
                            (i == 0 ? currentRaster.y + test.motion.y : 0.0f);
                        p[0] = 0.10f + 0.02f * sx;
                        p[1] = 0.08f + 0.025f * sy;
                        p[2] = 0.20f;
                        // The alpha channel of the history counts its frames.
                        p[3] = i == 1 ? 255.0f : 1.0f;
                        if (i == 1 && test.reactive)
                            p[0] = p[1] = p[2] = 8.0f;
                        // Opaque history was authored at scale 1, current at 2.
                        // Candidate-domain y/z is deliberately a different ratio.
                        if (i == 1 && test.opaque)
                            for (uint32 c = 0; c < 3; ++c) p[c] *= 0.5f;
                        if (i == 1 && test.depthReject)
                            p[0] += 0.004f;
                        // A zero current stochastic sample must not erase
                        // valid bright history. Reset/reactive/depth mismatch
                        // must still reject that history completely.
                        if (test.gi) p[0] = p[1] = p[2] = i == 1 ? 2.0f : 0.0f;
                        if (test.gi && i == 1) p[3] = test.giHistoryCount;
                        if (test.hdrEdge)
                        {
                            p[0] = p[1] = x < 4 ? 0.125f : 8.0f;
                            p[2] = x < 3 ? 0.125f : (x == 3 ? 0.5f : 0.625f);
                        }
                        if (test.staticCoverage)
                            p[0] = p[1] = p[2] = i == 1 ? 0.625f : (x == 3 ? 0.25f : 0.75f);
                    }
                    else if (i == 4)
                    {
                        p[0] = 2.0f * velocityPixels.x / width;
                        p[1] = -2.0f * velocityPixels.y / height;
                    }
                    else if (test.staticCoverage)
                    {
                        p[0] = i == 5 ? 1.0f :
                            (i == 3 || (i == 2 && x == 4 && !test.depthReject) ? 8.0f : 2.0f);
                        if (i == 2 && x == 3 && test.invalidCenterDepth)
                            p[0] = 0.0f;
                    }
                    else
                        p[0] = i == 5 ? (test.reactive ? 1.0f : 0.0f) :
                            (test.opaque && i == 2 ? 0.75f :
                                (test.depthReject && i == 3 ? 8.0f : 2.0f));
                }
            }
            uploads[i]->Unmap();
            RHIBufferTextureCopyDesc copy;
            copy.bufferRowPitch = pitch;
            copy.textureRegion = {0, 0, width, height};
            commands->TextureBarrier(sources[i].Get(), RHIResourceState::Undefined,
                                     RHIResourceState::CopyDest);
            commands->CopyBufferToTexture(uploads[i].Get(), sources[i].Get(), copy);
            commands->TextureBarrier(sources[i].Get(), RHIResourceState::CopyDest,
                                     RHIResourceState::ShaderResource);
        }
        std::array<float32, 44> constants{
            float32(width), float32(height), 1.0f / width, 1.0f / height,
            0.88f, 0.97f, 1.0f, 1000.0f,
            0.01f, 1.0f, test.hdrEdge ? 0.25f : 0.0f, test.history ? 1.0f : 0.0f,
            test.current.x, test.current.y, test.previous.x, test.previous.y,
            test.opaque ? 1.0f : 0.0f, test.opaque ? 1.0f : 0.0f, test.gi ? 1.0f : 0.0f,
            test.staticCoverage ? 3.0f : (test.frozenGrid ? 1.0f : 0.0f),
            -1.0f, -0.5f, -1.0f, 0.0f};
        static_assert(sizeof(constants) == 176);
        if (motion)
        {
            // Column-major, as uploaded by TAA. At the probe, clip input
            // (-1/8, 1/4, 3/4, 1) contributes (3/8, 3/8, 9/16, 1/2)
            // from columns 0..2. Set the last column for the requested NDC.
            // Previous raster offset is (-1/4, -1/4) pixels.
            constants[19] = 2.0f;
            const float32 nx = 2.0f * (motion->x + 0.25f) / width - 1.0f;
            const float32 ny = 1.0f - 2.0f * (motion->y + 0.25f) / height;
            const std::array<float32, 20> projection{
                0.5f, -0.5f, 0.5f, -0.5f,
                0.25f, 0.5f, -0.5f, 0.25f,
                0.5f, 0.25f, 1.0f, 0.5f,
                nx * motion->w - 0.375f, ny * motion->w - 0.375f,
                motion->z * motion->w - 0.5625f, motion->w - 0.5f,
                motion->change == Change::SingularDepth ? -0.5f : -2.0f, -6.0f, -1.0f, 0.0f};
            std::copy(projection.begin(), projection.end(), constants.begin() + 24);
        }
        RHIBufferDesc cbDesc;
        cbDesc.size = 256; cbDesc.usage = RHIBufferUsage::Constant;
        cbDesc.memoryType = RHIMemoryType::Upload;
        auto cb = device->CreateBuffer(cbDesc);
        ASSERT_TRUE(cb);
        void* mapped = cb->Map();
        ASSERT_TRUE(mapped);
        std::memset(mapped, 0, 256);
        std::memcpy(mapped, constants.data(), sizeof(constants));
        cb->Unmap();

        const uint32 one = std::bit_cast<uint32>(1.0f);
        const std::array<uint32, 12> exposureWords{
            test.opaque ? std::bit_cast<uint32>(2.0f) : one, one,
            test.opaque ? std::bit_cast<uint32>(0.25f) : one,
            0, 0, 1, 0, 0, 1, 0, 0, 1};
        RHIBufferDesc exposureDesc;
        exposureDesc.size = sizeof(exposureWords);
        exposureDesc.stride = sizeof(exposureWords);
        exposureDesc.usage = RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource;
        exposureDesc.memoryType = RHIMemoryType::Upload;
        auto exposure = device->CreateBuffer(exposureDesc);
        ASSERT_TRUE(exposure);
        mapped = exposure->Map();
        ASSERT_TRUE(mapped);
        std::memcpy(mapped, exposureWords.data(), sizeof(exposureWords));
        exposure->Unmap();
        auto sampler = device->CreateSampler(RHISamplerDesc::LinearClamp());
        ASSERT_TRUE(sampler);
        RHIDescriptorSetDesc setDesc;
        setDesc.SetLayout(layout).BindBuffer(0, cb.Get(), 0, 256);
        for (uint32 i = 0; i < srvs.size(); ++i)
            setDesc.BindTexture(i + 1, srvs[i].Get());
        setDesc.BindSampler(7, sampler.Get()).BindBuffer(8, exposure.Get());
        auto set = device->CreateDescriptorSet(setDesc);
        ASSERT_TRUE(set);

        std::array<RHITextureRef, 3> targets;
        std::array<RHITextureViewRef, 3> rtvs;
        const std::array<RHIFormat, 3> targetFormats{
            RHIFormat::RGBA32_FLOAT, RHIFormat::RGBA16_FLOAT, RHIFormat::R32_FLOAT};
        RHIRenderPassDesc pass;
        for (uint32 i = 0; i < targets.size(); ++i)
        {
            auto desc = RHITextureDesc::RenderTarget(width, height, targetFormats[i]);
            desc.usage = desc.usage | RHITextureUsage::CopySrc;
            targets[i] = device->CreateTexture(desc);
            ASSERT_TRUE(targets[i]);
            RHITextureViewDesc view;
            view.type = RHITextureViewType::RenderTarget; view.format = targetFormats[i];
            rtvs[i] = device->CreateTextureView(targets[i].Get(), view);
            ASSERT_TRUE(rtvs[i]);
            commands->TextureBarrier(targets[i].Get(), RHIResourceState::Undefined,
                                     RHIResourceState::RenderTarget);
            pass.AddColorAttachment(rtvs[i].Get(), RHILoadOp::DontCare, RHIStoreOp::Store);
        }
        pass.SetRenderArea(0, 0, width, height);
        commands->BeginRenderPass(pass);
        commands->SetPipeline(pipeline);
        commands->SetDescriptorSet(0, set.Get());
        RHIViewport viewport;
        viewport.width = width; viewport.height = height;
        viewport.minDepth = 0.0f; viewport.maxDepth = 1.0f;
        commands->SetViewport(viewport);
        RHIRect scissor;
        scissor.width = width; scissor.height = height;
        commands->SetScissor(scissor);
        commands->Draw(3, 1, 0, 0);
        commands->EndRenderPass();
        RHIBufferDesc readDesc;
        readDesc.size = pitch * height; readDesc.usage = RHIBufferUsage::CopyDst;
        readDesc.memoryType = RHIMemoryType::Readback;
        auto readback = device->CreateBuffer(readDesc);
        ASSERT_TRUE(readback);
        auto historyReadback = device->CreateBuffer(readDesc);
        ASSERT_TRUE(historyReadback);
        commands->TextureBarrier(targets[0].Get(), RHIResourceState::RenderTarget,
                                 RHIResourceState::CopySource);
        RHIBufferTextureCopyDesc copy;
        copy.bufferRowPitch = pitch; copy.textureRegion = {0, 0, width, height};
        commands->CopyTextureToBuffer(targets[0].Get(), readback.Get(), copy);
        commands->TextureBarrier(targets[1].Get(), RHIResourceState::RenderTarget,
                                 RHIResourceState::CopySource);
        commands->CopyTextureToBuffer(targets[1].Get(), historyReadback.Get(), copy);
        RHIBufferRef depthReadback;
        if (motion)
        {
            depthReadback = device->CreateBuffer(readDesc);
            ASSERT_TRUE(depthReadback);
            commands->TextureBarrier(targets[2].Get(), RHIResourceState::RenderTarget,
                                     RHIResourceState::CopySource);
            commands->CopyTextureToBuffer(targets[2].Get(), depthReadback.Get(), copy);
        }
        commands->End();
        auto fence = device->CreateFence(0);
        ASSERT_TRUE(fence);
        const auto submitted = device->SubmitCommandContext(commands.Get(), fence.Get());
        ASSERT_NE(submitted, 0u);
        device->WaitForFence(fence.Get(), submitted);
        ASSERT_GE(fence->GetCompletedValue(), submitted);
        const auto* bytes = static_cast<const uint8*>(readback->Map());
        ASSERT_TRUE(bytes);
        if (motion)
        {
            // Prior RGB at (4.25,1.75) has weights (3,1,9,3)/16. At
            // either accepted edge the only contributing texel is white.
            // Producer exposure x/y doubles radiance; y/z would quadruple it.
            const bool weighted = motion->x == 4.25f && motion->y == 1.75f;
            const Vec3 prior = weighted ? Vec3(2.6875f, 2.625f, 4.75f) : Vec3(1.0f);
            const Vec3 current(0.125f, 0.25f, 0.5f);
            const float32 age = static_cast<float32>(motion->expectedAge);
            const Vec3 expected = (current + prior * (2.0f * (age - 1.0f))) / age;
            const auto* resolved = reinterpret_cast<const float32*>(bytes + pitch) + 3 * 4;
            for (uint32 c = 0; c < 3; ++c) EXPECT_NEAR(resolved[c], expected[c], 0.00002f);
            readback->Unmap();

            const auto* historyBytes = static_cast<const uint8*>(historyReadback->Map());
            ASSERT_TRUE(historyBytes);
            const auto* candidate = reinterpret_cast<const uint16*>(historyBytes + pitch) + 3 * 4;
            // Sharpening is disabled. Every expected channel in these motion
            // cases is exactly representable in the RGBA16F history target.
            for (uint32 c = 0; c < 3; ++c)
                EXPECT_EQ(candidate[c], static_cast<uint16>(glm::packHalf2x16(Vec2(expected[c], 0.0f))));
            const uint16 ageBits = motion->expectedAge == 1 ? 0x3c00u :
                                   motion->expectedAge == 4 ? 0x4400u : 0x4800u;
            EXPECT_EQ(candidate[3], ageBits);
            if (candidate[3] == 0x3c00u) ++motionRejected;
            else if (candidate[3] == 0x4400u || candidate[3] == 0x4800u) ++motionAccepted;
            historyReadback->Unmap();

            const auto* depthBytes = static_cast<const uint8*>(depthReadback->Map());
            ASSERT_TRUE(depthBytes);
            EXPECT_FLOAT_EQ(reinterpret_cast<const float32*>(depthBytes + pitch)[3], 2.0f);
            depthReadback->Unmap();
            ++motionDepthChecks;
            continue;
        }
        for (uint32 y = 1; y + 1 < height; ++y)
        {
            const auto* row = reinterpret_cast<const float32*>(bytes + y * pitch);
            // The opaque moving case reprojects by 1.125 texels. Keep the
            // affine-reference ROI inside both images (not the clamp border).
            for (uint32 x = 2; x + 2 < width; ++x)
            {
                const Vec2 gridOffset(0.0f); // Both history domains are stable-grid.
                if (test.staticCoverage)
                {
                    if (x == 3)
                    {
                        const float expected = test.depthReject || test.motion.x != 0.0f ||
                            test.invalidCenterDepth ? 0.25f : 0.578125f;
                        for (uint32 c = 0; c < 3; ++c)
                            EXPECT_NEAR(row[x * 4 + c], expected, 0.00002f);
                    }
                    continue;
                }
                if (test.hdrEdge)
                {
                    // High-contrast extrema cannot overshoot. A smaller
                    // non-extremal detail still receives one sharpening step.
                    EXPECT_NEAR(row[x * 4], x < 4 ? 0.125f : 8.0f, 0.00002f);
                    EXPECT_NEAR(row[x * 4 + 1], x < 4 ? 0.125f : 8.0f, 0.00002f);
                    if (x == 3) EXPECT_NEAR(row[x * 4 + 2], 0.515625f, 0.00002f);
                    continue;
                }
                if (test.gi)
                {
                    const bool accepted = test.history && !test.reactive && !test.depthReject &&
                        (test.frozenGrid || (test.motion.x == 0.0f && test.motion.y == 0.0f));
                    const float32 expected = accepted ?
                        2.0f * (1.0f - 1.0f / std::min(test.giHistoryCount + 1.0f,256.0f)) : 0.0f;
                    for (uint32 c = 0; c < 3; ++c) EXPECT_NEAR(row[x * 4 + c], expected, 0.00002f);
                    continue;
                }
                EXPECT_NEAR(row[x * 4], 0.10f + 0.02f * (x - test.motion.x - gridOffset.x), 0.00002f);
                EXPECT_NEAR(row[x * 4 + 1], 0.08f + 0.025f * (y - test.motion.y - gridOffset.y), 0.00002f);
                EXPECT_NEAR(row[x * 4 + 2], 0.20f, 0.00002f);
            }
        }
        readback->Unmap();
        if (test.hdrEdge)
        {
            const auto* historyBytes = static_cast<const uint8*>(historyReadback->Map());
            ASSERT_TRUE(historyBytes);
            for (uint32 y = 1; y + 1 < height; ++y)
            {
                const auto* row = reinterpret_cast<const uint16*>(historyBytes + y * pitch);
                EXPECT_EQ(row[3 * 4], 0x3000u);     // 0.125
                EXPECT_EQ(row[4 * 4], 0x4800u);     // 8.0
                EXPECT_EQ(row[3 * 4 + 2], 0x3800u); // 0.5 prior to display sharpening
            }
            historyReadback->Unmap();
        }
        if(test.gi)
        {
            const auto* historyBytes=static_cast<const uint8*>(historyReadback->Map());
            ASSERT_TRUE(historyBytes);
            const bool accepted=test.history && !test.reactive && !test.depthReject &&
                (test.frozenGrid || (test.motion.x==0.0f && test.motion.y==0.0f));
            // Exact fp16 representations for the tested 1/2/32/256 counts.
            const uint16 expectedCount = !accepted ? 0x3c00u :
                test.giHistoryCount==1 ? 0x4000u : test.giHistoryCount==256 ? 0x5c00u : 0x5000u;
            for(uint32 y=1;y+1<height;++y) for(uint32 x=2;x+2<width;++x)
                EXPECT_EQ(reinterpret_cast<const uint16*>(historyBytes+y*pitch)[x*4+3],expectedCount);
            historyReadback->Unmap();
        }
    }
    EXPECT_EQ(motionAccepted + motionRejected, std::size(motionCases));
    ::testing::Test::RecordProperty("Adapter", device->GetCapabilities().adapterName);
    ::testing::Test::RecordProperty("Driver", device->GetCapabilities().driverVersion);
    ::testing::Test::RecordProperty("StableGridCases", std::to_string(cases.size()));
    ::testing::Test::RecordProperty("MotionGICases", std::to_string(std::size(motionCases)));
    ::testing::Test::RecordProperty("MotionGIAccepted", std::to_string(motionAccepted));
    ::testing::Test::RecordProperty("MotionGIRejected", std::to_string(motionRejected));
    ::testing::Test::RecordProperty("MotionGIConstantBytes", 176);
    ::testing::Test::RecordProperty("MotionGIDepthChecks", std::to_string(motionDepthChecks));
    const auto diagnostics = device->GetNativeValidationDiagnostics();
    EXPECT_TRUE(diagnostics.available && diagnostics.readComplete);
    EXPECT_EQ(diagnostics.warningCount, 0u);
    EXPECT_EQ(diagnostics.errorCount, 0u);
    EXPECT_EQ(diagnostics.corruptionCount, 0u);
}
}
