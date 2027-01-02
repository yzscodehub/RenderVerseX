#pragma once

#include "Common/GpuTestUtils.h"
#include "EngineDevelopmentComposition/EngineDevelopmentComposition.h"
#include "Render/PipelineCache.h"
#include "Render/Pipelines/ToneBloomPipelines.h"
#include "Render/PostProcess/ToneMappingTypes.h"
#include "RenderContracts/RenderExposure.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <iomanip>
#include <iterator>
#include <limits>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace RVX::Test::PhysicalExposureNative
{
    inline std::string Decimal(double value)
    {
        std::ostringstream out;
        out << std::setprecision(12) << value;
        return out.str();
    }

    inline void CheckCamera()
    {
        // Known stops, equivalent exposures, a fractional stop and both limits.
        struct Example { float32 aperture, seconds, iso; double ev; };
        constexpr Example examples[] = {
            {1, 1, 100, 0}, {2, 1, 100, 2}, {2, 0.5f, 100, 3},
            {2, 0.5f, 200, 2}, {2, 0.125f, 800, 2}, {4, 0.5f, 800, 2},
            {16, 1.0f / 125.0f, 100, 14.965784284662087},
            {1, 4096, 100, -12}, {16, 1.0f / 65536.0f, 100, 24}};
        double maxError = 0;
        for (const auto& example : examples)
        {
            float32 ev = -99;
            ASSERT_TRUE(TryCalculatePhysicalCameraEV100(
                example.aperture, example.seconds, example.iso, ev));
            EXPECT_NEAR(ev, example.ev, 1.0e-6);
            maxError = std::max(maxError, std::abs(double(ev) - example.ev));
        }

        uint32 rejected = 0;
        const auto reject = [&](float32 aperture, float32 seconds, float32 iso)
        {
            float32 unchanged = 7.25f;
            EXPECT_FALSE(TryCalculatePhysicalCameraEV100(aperture, seconds, iso, unchanged));
            EXPECT_EQ(unchanged, 7.25f);
            ++rejected;
        };
        const float32 inf = std::numeric_limits<float32>::infinity();
        for (float32 bad : {0.0f, -0.0f, -1.0f, inf, -inf, std::numeric_limits<float32>::quiet_NaN()})
        {
            reject(bad, 1, 100);
            reject(1, bad, 100);
            reject(1, 1, bad);
        }
        reject(1, std::nextafter(4096.0f, inf), 100);
        reject(16, std::nextafter(1.0f / 65536.0f, 0.0f), 100);
        reject(std::numeric_limits<float32>::max(), 1, 100);
        reject(1, 1, std::numeric_limits<float32>::min());

        RenderExposureSettings settings;
        ASSERT_EQ(settings.mode, RenderExposureMode::ManualEV100);
        ASSERT_TRUE(TryCalculatePhysicalCameraEV100(2, 0.125f, 800, settings.manualEV100));
        const auto first = ResolveRenderExposureState(settings, 0.18f, 1.0f / 60.0f);
        ASSERT_EQ(first.code, RenderExposureResolveCode::ResolvedWithoutHistory);
        EXPECT_FLOAT_EQ(first.state.GetPreExposure(), 1.0f);
        EXPECT_NEAR(first.state.GetExposureScale(), 5.0 / 24.0, 1.0e-7);
        ASSERT_TRUE(TryCalculatePhysicalCameraEV100(4, 0.5f, 800, settings.manualEV100));
        const auto same = ResolveRenderExposureState(settings, 0.18f, 1.0f / 60.0f, &first.state);
        ASSERT_TRUE(same.UsedHistory());
        EXPECT_EQ(same.state.GetPreExposure(), first.state.GetExposureScale());
        settings.exposureCompensationEV = 1;
        const auto changed = ResolveRenderExposureState(settings, 0.18f, 1.0f / 60.0f, &same.state);
        ASSERT_EQ(changed.code, RenderExposureResolveCode::ResolvedWithoutHistory);
        EXPECT_FLOAT_EQ(changed.state.GetPreExposure(), 1.0f);
        EXPECT_NEAR(changed.state.GetExposureScale(), 5.0 / 12.0, 1.0e-7);

        ::testing::Test::RecordProperty("CameraCases", std::to_string(std::size(examples)));
        ::testing::Test::RecordProperty("RejectedCameraInputs", std::to_string(rejected));
        ::testing::Test::RecordProperty("MaxEV100Error", Decimal(maxError));
        ::testing::Test::RecordProperty("EV2Scale", Decimal(first.state.GetExposureScale()));
        ::testing::Test::RecordProperty("EV2PlusOneStop", Decimal(changed.state.GetExposureScale()));
    }

    // Exact binary16 input codes paired with their scene-channel values.
    // Two asymmetric rows catch flipped UVs and channel permutations.
    struct Patch { uint16 bits; double value; };
    inline constexpr std::array<Patch, 16> Patches{{
        {0x0000, 0}, {0x1400, 1.0 / 1024}, {0x2000, 1.0 / 128}, {0x2800, 1.0 / 32},
        {0x3000, 0.125}, {0x31c3, 1475.0 / 8192}, {0x3400, 0.25}, {0x3800, 0.5},
        {0x3c00, 1}, {0x4000, 2}, {0x4400, 4}, {0x454d, 5.30078125},
        {0x4800, 8}, {0x4c00, 16}, {0x5000, 32}, {0x5400, 64}
    }};
    inline constexpr uint32 Width = 16, Height = 2, Pitch = 256;

    inline Patch Input(uint32 x, uint32 y, uint32 channel)
    {
        return Patches[(x + y * 7 + channel * 5) % Width];
    }

    // Independent double precision references. The current operator named
    // SRGB uses a power gamma on UNORM. Neutral can exceed one before storage.
    inline double Reference(ToneMappingOperator op, double x)
    {
        if (op == ToneMappingOperator::ACES)
            return std::clamp((251.0 * x * x + 3.0 * x) /
                              (243.0 * x * x + 59.0 * x + 14.0), 0.0, 1.0);
        // Subtract the black offset algebraically before normalizing at 5.3.
        const auto neutral = [](double t)
        {
            return t * ((0.2 - 0.2 / 15.0) * t + (0.24 * 0.29 - 0.29 / 15.0)) /
                   (0.2 * t * t + 0.29 * t + 0.272 * 0.3);
        };
        return neutral(x) / neutral(5.3);
    }

    struct ToneConstants
    {
        float32 gamma = 2.2f, whitePoint = 11.2f;
        uint32 op = 0, outputSpace = 0;
        float32 extent[4] = {float32(Width), float32(Height), 1.0f / Width, 1.0f / Height};
        float32 padding[4]{};
    };
    static_assert(sizeof(ToneConstants) == 48);

    enum class Fault : uint8 { None, InvalidFlag, ZeroProducer, InvalidMode, BadTarget, BadPrior };
    struct ExposureCase
    {
        const char* name;
        float32 adapted, producer;
        double expectedRatio;
        Fault fault = Fault::None;
    };

    inline RHIBufferRef Upload(IRHIDevice& device, RHIBufferUsage usage, const void* data,
                               uint64 bytes, uint32 stride = 0)
    {
        RHIBufferDesc desc;
        desc.memoryType = RHIMemoryType::Upload;
        desc.usage = usage;
        desc.stride = stride;
        desc.size = usage == RHIBufferUsage::Constant ? 256u : bytes;
        auto buffer = device.CreateBuffer(desc);
        if (!buffer || desc.size < bytes)
            return {};
        auto range = buffer->MapWriteRange(0, desc.size);
        if (!range.IsValid())
            return {};
        std::memset(range.GetData(), 0, static_cast<size_t>(desc.size));
        std::memcpy(range.GetData(), data, static_cast<size_t>(bytes));
        if (!buffer->CommitMappedWriteRange(std::move(range)).IsPublished())
            return {};
        return buffer;
    }

    // A tiled binary16 chart with asymmetric edges, isolated primaries and
    // complete +/-16 footprints at both extremes of the exposure correction.
    inline constexpr uint32 ChartSize = 64;
    inline constexpr uint32 ChartPitch = 1024;
    using RGB = std::array<double, 3>;

    inline Patch ChartInput(uint32 x, uint32 y, uint32 c)
    {
        if (x <= 16 && y <= 16)
            return Patches[1];  // 2^-10, below the +1.5 EV limit at E/P=5/3.
        if (x >= 47 && y >= 47)
            return Patches[13]; // 16, above the -1.5 EV limit.
        if (x >= 48 && y < 16)
            return Patches[(x + y) % 3 == c ? 7 : 0];
        if (x < 8 && y >= 56)
            return Patches[0];  // Exercise the logarithm floor.
        if (x == 31 && y == 32)
            return Patches[5];
        // Vary exact taps and their immediate neighbours independently.
        return Patches[3 + (3*x + 5*y + x/7 + 2*(y/11) + 2*c) % 7];
    }

    inline RGB ExposedChart(uint32 x, uint32 y, bool balance)
    {
        // Compose both transforms in double once, independently of the
        // shader's row-wise float dot products and order of operations.
        static constexpr auto adaptation = []
        {
            constexpr double toLMS[3][3] = {
                {0.42265804, 0.49135664, 0.02736450},
                {0.05569080, 0.96155621, 0.02318937},
                {0.02137924, 0.08764392, 0.98074343}};
            constexpr double toRGB[3][3] = {
                {2.53844797, -1.29348257, -0.04024325},
                {-0.14600037, 1.11662241, -0.02232852},
                {-0.04228838, -0.07159007, 1.02250731}};
            constexpr double gains[3] = {0.94489346, 1.01960327, 1.33122123};
            std::array<RGB, 3> result{};
            for (size_t row = 0; row < 3; ++row)
                for (size_t col = 0; col < 3; ++col)
                    for (size_t i = 0; i < 3; ++i)
                        result[row][col] += toRGB[row][i] * gains[i] * toLMS[i][col];
            return result;
        }();
        RGB rgb{};
        for (uint32 c = 0; c < 3; ++c)
            rgb[c] = ChartInput(x, y, c).value * (5.0 / 3.0);
        if (!balance)
            return rgb;
        RGB adapted{};
        for (size_t row = 0; row < 3; ++row)
        {
            for (size_t col = 0; col < 3; ++col)
                adapted[row] += adaptation[row][col] * rgb[col];
            adapted[row] = std::max(0.0, adapted[row]);
        }
        return adapted;
    }

    inline double Meter(const RGB& rgb)
    {
        const double y = (2126*rgb[0] + 7152*rgb[1] + 722*rgb[2]) / 10000;
        return std::max(1.0e-6, y);
    }

    inline RGB LocalReference(uint32 x, uint32 y, bool balance, double strength, double& stops)
    {
        RGB rgb = ExposedChart(x, y, balance);
        stops = 0;
        if (strength == 0)
            return rgb;
        const double center = Meter(rgb);
        double sum = 0, total = 0;
        constexpr double kernel[] = {1, 2, 1};
        for (int j = 0; j < 3; ++j)
            for (int i = 0; i < 3; ++i)
            {
                const auto tap = [](uint32 n, int k)
                {
                    const int pixel = static_cast<int>(n) + (k-1)*16;
                    return static_cast<uint32>(std::clamp(pixel, 0, static_cast<int>(ChartSize)-1));
                };
                const double luma = Meter(ExposedChart(tap(x, i), tap(y, j), balance));
                // exp2(-abs(log2(a)-log2(b))) = min(a,b) / max(a,b).
                const double weight = kernel[i]*kernel[j]*std::min(center, luma)/std::max(center, luma);
                sum += weight * std::log2(luma / 0.18);
                total += weight;
            }
        stops = strength * std::clamp(-sum / (4 * total), -1.5, 1.5);
        for (auto& channel : rgb)
            channel *= std::exp2(stops);
        return rgb;
    }

    inline void CheckToneMapping(RHIBackendType backend)
    {
        RHIDeviceDesc desc;
        desc.enableDebugLayer = true;
        auto device = CreateNativeValidationDevice(backend, desc);
        RVX_GTEST_REQUIRE_GPU_DEVICE(device, backend);
        ASSERT_EQ(device->GetBackendType(), backend);
        const auto root = std::filesystem::path(__FILE__).parent_path().parent_path().parent_path() /
                          "Source/Runtime/Render/Shaders";
        auto provider = CreateDevelopmentShaderProgramProviderFactory(root)();
        ASSERT_TRUE(provider);
        PipelineCache cache(*provider);
        ASSERT_TRUE(cache.Initialize(device.get(), root.string())) << cache.GetLastError();
        auto* programs = cache.GetToneBloomPipelines();
        ASSERT_TRUE(programs && programs->IsReady());
        const auto linear = programs->Acquire(ToneBloomEffect::ToneMapping, RHIFormat::RGBA32_FLOAT);
        const auto display = programs->Acquire(ToneBloomEffect::ToneMapping, RHIFormat::RGBA8_UNORM);
        ASSERT_TRUE(linear.IsComplete() && display.IsComplete());
        ASSERT_EQ(linear.pixelShader.Get(), display.pixelShader.Get());
        ASSERT_EQ(linear.vertexShader.Get(), display.vertexShader.Get());

        std::array<uint16, Pitch * Height / sizeof(uint16)> image{};
        for (uint32 y = 0; y < Height; ++y)
            for (uint32 x = 0; x < Width; ++x)
            {
                const size_t start = y * Pitch / sizeof(uint16) + x * 4u;
                for (uint32 c = 0; c < 3; ++c)
                    image[start + c] = Input(x, y, c).bits;
                image[start + 3] = 0x3800; // Output alpha must be one, regardless of input.
            }
        auto upload = Upload(*device, RHIBufferUsage::CopySrc, image.data(), sizeof(image));
        ASSERT_TRUE(upload);
        auto source = device->CreateTexture(RHITextureDesc::Texture2D(
            Width, Height, RHIFormat::RGBA16_FLOAT, RHITextureUsage::CopyDst | RHITextureUsage::ShaderResource));
        ASSERT_TRUE(source);
        RHITextureViewDesc srvDesc;
        srvDesc.type = RHITextureViewType::ShaderResource;
        srvDesc.format = RHIFormat::RGBA16_FLOAT;
        auto srv = device->CreateTextureView(source.Get(), srvDesc);
        auto sampler = device->CreateSampler(RHISamplerDesc::LinearClamp());
        auto fence = device->CreateFence(0);
        ASSERT_TRUE(srv && sampler && fence);

        // Only the tone mapper is under test here. Feed an explicit 48-byte
        // candidate, including non-unit E, P and a distinct older scale.
        float32 cameraEV = 0;
        ASSERT_TRUE(TryCalculatePhysicalCameraEV100(2, 0.125f, 800, cameraEV));
        const ExposureCase cases[] = {
            {"First", cameraEV, 1, 5.0 / 24.0},
            {"Steady", cameraEV, 5.0f / 24.0f, 1},
            {"DarkerProducer", cameraEV, 0.125f, 5.0 / 3.0},
            {"BrighterProducer", cameraEV, 2, 5.0 / 48.0},
            {"ChangedExposure", 1, 1, 5.0 / 12.0},
            {"InvalidFlag", cameraEV, 2, 1, Fault::InvalidFlag},
            {"ZeroProducer", cameraEV, 0, 1, Fault::ZeroProducer},
            {"InvalidMode", cameraEV, 2, 1, Fault::InvalidMode},
            {"BadTarget", cameraEV, 2, 1, Fault::BadTarget},
            {"BadPrior", cameraEV, 2, 1, Fault::BadPrior}
        };
        std::array<double, std::size(cases)> acesMiddle{};
        bool uploaded = false;
        // Both fixtures use the same production pipeline, bindings and fence.
        const auto drawChart = [&](ToneConstants values, const RHIBufferRef& exposure,
                                   bool encoded, uint32 width, uint32 height, uint32 pitch,
                                   auto& pixels)
        {
            ASSERT_EQ(pixels.size(), static_cast<size_t>(pitch) * height);
            const auto& binding = encoded ? display : linear;
            values.extent[0] = static_cast<float32>(width);
            values.extent[1] = static_cast<float32>(height);
            values.extent[2] = 1.0f / values.extent[0];
            values.extent[3] = 1.0f / values.extent[1];
            auto constants = Upload(*device, RHIBufferUsage::Constant, &values, sizeof(values));
            ASSERT_TRUE(constants);
            RHIDescriptorSetDesc setDesc;
            setDesc.SetLayout(binding.setLayout.Get()).BindBuffer(0, constants.Get(), 0, 256)
                .BindTexture(1, srv.Get()).BindSampler(2, sampler.Get())
                .BindTexture(3, srv.Get()).BindBuffer(4, exposure.Get());
            auto set = device->CreateDescriptorSet(setDesc);
            ASSERT_TRUE(set && set->IsReadyForBinding(binding.setLayout.Get()));
            const auto format = encoded ? RHIFormat::RGBA8_UNORM : RHIFormat::RGBA32_FLOAT;
            auto targetDesc = RHITextureDesc::RenderTarget(width, height, format);
            targetDesc.usage = targetDesc.usage | RHITextureUsage::CopySrc;
            auto target = device->CreateTexture(targetDesc);
            ASSERT_TRUE(target);
            RHITextureViewDesc rtvDesc;
            rtvDesc.type = RHITextureViewType::RenderTarget;
            rtvDesc.format = format;
            auto rtv = device->CreateTextureView(target.Get(), rtvDesc);
            ASSERT_TRUE(rtv);
            RHIBufferDesc readDesc;
            readDesc.size = pitch * height;
            readDesc.usage = RHIBufferUsage::CopyDst;
            readDesc.memoryType = RHIMemoryType::Readback;
            auto readback = device->CreateBuffer(readDesc);
            auto commands = device->CreateCommandContext(RHICommandQueueType::Graphics);
            ASSERT_TRUE(readback && commands);
            commands->Begin();
            RHIBufferTextureCopyDesc copy;
            copy.bufferRowPitch = pitch;
            copy.textureRegion = {0, 0, width, height};
            if (!uploaded)
            {
                commands->TextureBarrier(source.Get(), RHIResourceState::Undefined, RHIResourceState::CopyDest);
                commands->CopyBufferToTexture(upload.Get(), source.Get(), copy);
                commands->TextureBarrier(source.Get(), RHIResourceState::CopyDest, RHIResourceState::ShaderResource);
                uploaded = true;
            }
            commands->TextureBarrier(target.Get(), RHIResourceState::Undefined, RHIResourceState::RenderTarget);
            RHIRenderPassDesc pass;
            pass.AddColorAttachment(rtv.Get(), RHILoadOp::DontCare, RHIStoreOp::Store);
            pass.SetRenderArea(0, 0, width, height);
            commands->BeginRenderPass(pass);
            commands->SetPipeline(binding.pipeline.Get());
            commands->SetDescriptorSet(0, set.Get());
            RHIViewport viewport;
            viewport.width = static_cast<float32>(width);
            viewport.height = static_cast<float32>(height);
            viewport.minDepth = 0.0f;
            viewport.maxDepth = 1.0f;
            commands->SetViewport(viewport);
            RHIRect scissor;
            scissor.width = width;
            scissor.height = height;
            commands->SetScissor(scissor);
            commands->Draw(3, 1, 0, 0);
            commands->EndRenderPass();
            commands->TextureBarrier(target.Get(), RHIResourceState::RenderTarget, RHIResourceState::CopySource);
            commands->CopyTextureToBuffer(target.Get(), readback.Get(), copy);
            commands->End();
            const uint64 serial = device->SubmitCommandContext(commands.Get(), fence.Get());
            ASSERT_NE(serial, 0u);
            device->WaitForFence(fence.Get(), serial);
            ASSERT_GE(fence->GetCompletedValue(), serial);
            const void* mapped = readback->Map();
            ASSERT_NE(mapped, nullptr);
            std::memcpy(pixels.data(), mapped, pixels.size());
            readback->Unmap();
        };
        uint32 draws = 0, invalidDraws = 0, linearChecks = 0, displayChecks = 0;
        std::array<double, 2> linearError{}, gray{}, highlight{};
        std::array<int, 2> displayError{}, grayCode{};
        constexpr ToneMappingOperator operators[] = {ToneMappingOperator::ACES, ToneMappingOperator::Neutral};
        for (uint32 op = 0; op < std::size(operators); ++op)
        {
            SCOPED_TRACE(op == 0 ? "ACESFilmic" : "Neutral");
            for (const auto& item : cases)
            {
                SCOPED_TRACE(item.name);
                RenderExposureSettings settings;
                settings.manualEV100 = item.adapted;
                float32 scale = 0;
                ASSERT_TRUE(TryCalculateRenderExposureScale(item.adapted, 0, scale));
                const uint64 hash = CalculateRenderExposureSettingsHash(settings);
                const std::array<uint32, 12> words{
                    std::bit_cast<uint32>(scale), std::bit_cast<uint32>(item.producer),
                    std::bit_cast<uint32>(item.fault == Fault::BadPrior ? -1.0f : 0.375f),
                    std::bit_cast<uint32>(item.adapted),
                    std::bit_cast<uint32>(item.fault == Fault::BadTarget ? 25.0f : item.adapted),
                    draws + 1u, 0, 0, static_cast<uint32>(hash), static_cast<uint32>(hash >> 32u),
                    item.fault == Fault::InvalidMode ? 2u : 0u, item.fault == Fault::InvalidFlag ? 0u : 1u};
                static_assert(sizeof(words) == 48);
                auto exposure = Upload(*device, RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource,
                                       words.data(), sizeof(words), sizeof(words));
                ASSERT_TRUE(exposure);

                for (bool encoded : {false, true})
                {
                    SCOPED_TRACE(encoded ? "GammaUNORM" : "LinearFloat");
                    ToneConstants values;
                    values.op = static_cast<uint32>(operators[op]);
                    values.outputSpace = static_cast<uint32>(encoded ? ToneMappingOutputColorSpace::SRGB :
                                                                    ToneMappingOutputColorSpace::Linear);
                    std::array<uint8, Pitch * Height> pixels{};
                    ASSERT_NO_FATAL_FAILURE(drawChart(values, exposure, encoded, Width, Height, Pitch, pixels));
                    ++draws;
                    if (item.fault != Fault::None)
                        ++invalidDraws;

                    for (uint32 y = 0; y < Height; ++y)
                        for (uint32 x = 0; x < Width; ++x)
                            for (uint32 c = 0; c < 4; ++c)
                            {
                                const uint32 index = 4 * x + c;
                                const double expected = c == 3 ? 1.0 :
                                    Reference(operators[op], Input(x, y, c).value * item.expectedRatio);
                                if (encoded)
                                {
                                    const int code = static_cast<int>(std::lround(
                                        255.0 * std::pow(std::clamp(expected, 0.0, 1.0), 1.0 / 2.2)));
                                    const int observed = pixels[y * Pitch + index];
                                    const int error = std::abs(observed - code);
                                    displayError[op] = std::max(displayError[op], error);
                                    EXPECT_LE(error, c == 3 ? 0 : 1) << x << ',' << y << ',' << c;
                                    if (&item == &cases[1] && !y && !c && x == 5)
                                        grayCode[op] = observed;
                                    ++displayChecks;
                                }
                                else
                                {
                                    float32 observed = 0;
                                    std::memcpy(&observed, pixels.data() + y * Pitch + index * sizeof(float32),
                                                sizeof(observed));
                                    ASSERT_TRUE(std::isfinite(observed)) << x << ',' << y << ',' << c;
                                    linearError[op] = std::max(linearError[op], std::abs(observed - expected));
                                    EXPECT_NEAR(observed, expected, c == 3 ? 0.0 : 2.0e-6) << x << ',' << y << ',' << c;
                                    if (!op && !y && !c && x == 5)
                                        acesMiddle[static_cast<size_t>(&item - cases)] = observed;
                                    if (&item == &cases[1] && !y && !c)
                                    {
                                        if (x == 5) gray[op] = observed;
                                        if (x == Width - 1) highlight[op] = observed;
                                    }
                                    ++linearChecks;
                                }
                            }
                }
            }
        }
        EXPECT_EQ(draws, 40u);
        EXPECT_EQ(invalidDraws, 20u);
        EXPECT_EQ(linearChecks, 2560u);
        EXPECT_EQ(displayChecks, 2560u);
        // Distinguish E/P from E alone and from a second gamma conversion.
        EXPECT_LT(acesMiddle[3], acesMiddle[0]);
        EXPECT_LT(acesMiddle[0], acesMiddle[4]);
        EXPECT_LT(acesMiddle[4], acesMiddle[1]);
        EXPECT_LT(acesMiddle[1], acesMiddle[2]);
        for (size_t i = 0; i < acesMiddle.size(); ++i)
        {
            if (cases[i].fault != Fault::None)
                EXPECT_NEAR(acesMiddle[i], acesMiddle[1], 2.0e-6);
            ::testing::Test::RecordProperty(std::string("ACESFitGray") + cases[i].name, Decimal(acesMiddle[i]));
        }
        EXPECT_EQ(highlight[0], 1.0);
        EXPECT_GT(highlight[1], 1.0);
        EXPECT_NE(grayCode[0], grayCode[1]);
        ::testing::Test::RecordProperty("Adapter", device->GetCapabilities().adapterName);
        ::testing::Test::RecordProperty("Driver", device->GetCapabilities().driverVersion);
        ::testing::Test::RecordProperty("ExposureStateBytes", 48);
        ::testing::Test::RecordProperty("ToneConstantsBytes", 48);
        ::testing::Test::RecordProperty("Draws", std::to_string(draws));
        ::testing::Test::RecordProperty("InvalidStateDraws", std::to_string(invalidDraws));
        ::testing::Test::RecordProperty("LinearChecks", std::to_string(linearChecks));
        ::testing::Test::RecordProperty("DisplayChecks", std::to_string(displayChecks));
        for (uint32 op = 0; op < std::size(operators); ++op)
        {
            const std::string prefix = op == 0 ? "ACESFit" : "Neutral";
            ::testing::Test::RecordProperty(prefix + "MaxLinearError", Decimal(linearError[op]));
            ::testing::Test::RecordProperty(prefix + "MaxDisplayCodeError", std::to_string(displayError[op]));
            ::testing::Test::RecordProperty(prefix + "GrayLinear", Decimal(gray[op]));
            ::testing::Test::RecordProperty(prefix + "GrayCode", std::to_string(grayCode[op]));
            ::testing::Test::RecordProperty(prefix + "HighlightLinear", Decimal(highlight[op]));
        }

        // Keep the original 40 draws and their XML counters independent.
        // This chart also exercises E/P before the local luminance measurement.
        std::vector<uint16> chart(ChartPitch * ChartSize / sizeof(uint16), 0);
        for (uint32 y = 0; y < ChartSize; ++y)
            for (uint32 x = 0; x < ChartSize; ++x)
            {
                const size_t start = y * ChartPitch / sizeof(uint16) + 4*x;
                for (uint32 c = 0; c < 3; ++c)
                    chart[start+c] = ChartInput(x, y, c).bits;
                chart[start+3] = 0x3800;
            }
        upload = Upload(*device, RHIBufferUsage::CopySrc, chart.data(), chart.size()*sizeof(uint16));
        source = device->CreateTexture(RHITextureDesc::Texture2D(
            ChartSize, ChartSize, RHIFormat::RGBA16_FLOAT, RHITextureUsage::CopyDst | RHITextureUsage::ShaderResource));
        ASSERT_TRUE(upload && source);
        srv = device->CreateTextureView(source.Get(), srvDesc);
        ASSERT_TRUE(srv);
        uploaded = false;

        RenderExposureSettings chartSettings;
        chartSettings.manualEV100 = 2.0f;
        const auto configHash = CalculateRenderExposureSettingsHash(chartSettings);
        const std::array<uint32, 12> candidate{
            std::bit_cast<uint32>(5.0f/24.0f), std::bit_cast<uint32>(0.125f),
            std::bit_cast<uint32>(0.375f), std::bit_cast<uint32>(2.0f),
            std::bit_cast<uint32>(2.0f), 41u, 0u, 0u,
            static_cast<uint32>(configHash), static_cast<uint32>(configHash >> 32u), 0u, 1u};
        auto chartExposure = Upload(*device, RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource,
                                    candidate.data(), sizeof(candidate), sizeof(candidate));
        ASSERT_TRUE(chartExposure);
        struct Study { const char* name; bool balance; float32 strength; };
        constexpr Study studies[] = {
            {"Zero", false, 0}, {"D50", true, 0},
            {"LocalHalf", false, 0.5f}, {"LocalFull", false, 1},
            {"BothHalf", true, 0.5f}, {"BothFull", true, 1}};
        std::array<double, std::size(studies)> dark{}, bright{}, grayBlue{};
        uint32 studyDraws = 0, linearChannels = 0, displayChannels = 0;
        std::vector<RGB> reference(ChartSize * ChartSize);
        std::vector<uint8> samples(ChartPitch * ChartSize);

        for (size_t arm = 0; arm < std::size(studies); ++arm)
        {
            const auto& study = studies[arm];
            SCOPED_TRACE(study.name);
            uint32 bottomLimit = 0, topLimit = 0, interior = 0;
            for (uint32 y = 0; y < ChartSize; ++y)
                for (uint32 x = 0; x < ChartSize; ++x)
                {
                    double stops = 0;
                    reference[y*ChartSize+x] = LocalReference(x, y, study.balance, study.strength, stops);
                    if (study.strength > 0)
                    {
                        if (stops == -1.5 * study.strength) ++bottomLimit;
                        else if (stops == 1.5 * study.strength) ++topLimit;
                        else ++interior;
                    }
                }
            if (study.strength > 0)
            {
                ASSERT_GT(bottomLimit, 0u);
                ASSERT_GT(topLimit, 0u);
                ASSERT_GT(interior, 0u);
            }

            double maxLinear = 0, maxEdgeLinear = 0;
            int maxCode = 0;
            for (const auto op : operators)
            {
                SCOPED_TRACE(op == ToneMappingOperator::ACES ? "ACESFilmic" : "Neutral");
                for (bool encoded : {false, true})
                {
                    ToneConstants values;
                    values.op = static_cast<uint32>(op);
                    values.outputSpace = static_cast<uint32>(encoded ? ToneMappingOutputColorSpace::SRGB :
                                                                     ToneMappingOutputColorSpace::Linear);
                    if (study.balance)
                    {
                        values.padding[0] = 0.94489346f;
                        values.padding[1] = 1.01960327f;
                        values.padding[2] = 1.33122123f;
                    }
                    values.padding[3] = study.strength;
                    ASSERT_NO_FATAL_FAILURE(drawChart(values, chartExposure, encoded,
                                                      ChartSize, ChartSize, ChartPitch, samples));
                    ++studyDraws;
                    for (uint32 y = 0; y < ChartSize; ++y)
                        for (uint32 x = 0; x < ChartSize; ++x)
                            for (uint32 c = 0; c < 4; ++c)
                            {
                                const auto i = 4*x+c;
                                const double expected = c == 3 ? 1.0 : Reference(op, reference[y*ChartSize+x][c]);
                                if (encoded)
                                {
                                    const int code = static_cast<int>(std::lround(
                                        255.0 * std::pow(std::clamp(expected, 0.0, 1.0), 1.0 / 2.2)));
                                    const int error = std::abs(static_cast<int>(samples[y*ChartPitch+i]) - code);
                                    maxCode = std::max(maxCode, error);
                                    ASSERT_LE(error, c == 3 ? 0 : 1) << x << ',' << y << ',' << c;
                                    ++displayChannels;
                                    continue;
                                }
                                float32 value = 0;
                                std::memcpy(&value, samples.data()+y*ChartPitch+i*sizeof(value), sizeof(value));
                                ASSERT_TRUE(std::isfinite(value)) << x << ',' << y << ',' << c;
                                const double error = std::abs(value - expected);
                                maxLinear = std::max(maxLinear, error);
                                if (x < 16 || x+16 >= ChartSize || y < 16 || y+16 >= ChartSize)
                                    maxEdgeLinear = std::max(maxEdgeLinear, error);
                                ASSERT_LE(error, c == 3 ? 0.0 : 8.0e-6) << x << ',' << y << ',' << c;
                                ++linearChannels;
                                if (op == ToneMappingOperator::Neutral && c == 2)
                                {
                                    if (x == 0 && y == 0) dark[arm] = value;
                                    if (x == ChartSize-1 && y == ChartSize-1) bright[arm] = value;
                                    if (x == 31 && y == 32) grayBlue[arm] = value;
                                }
                            }
                }
            }
            const auto label = std::string("Photo") + study.name;
            ::testing::Test::RecordProperty(label + "MaxLinearError", Decimal(maxLinear));
            ::testing::Test::RecordProperty(label + "MaxClampedEdgeError", Decimal(maxEdgeLinear));
            ::testing::Test::RecordProperty(label + "MaxCodeError", std::to_string(maxCode));
            ::testing::Test::RecordProperty(label + "DarkBlue", Decimal(dark[arm]));
            ::testing::Test::RecordProperty(label + "BrightBlue", Decimal(bright[arm]));
            ::testing::Test::RecordProperty(label + "GrayBlue", Decimal(grayBlue[arm]));
            ::testing::Test::RecordProperty(label + "ReferenceMinStopsCount", std::to_string(bottomLimit));
            ::testing::Test::RecordProperty(label + "ReferenceMaxStopsCount", std::to_string(topLimit));
        }

        EXPECT_GT(grayBlue[1], grayBlue[0]);
        for (size_t wb = 0; wb < 2; ++wb)
        {
            const size_t half = wb ? 4 : 2;
            EXPECT_LT(dark[wb], dark[half]);
            EXPECT_LT(dark[half], dark[half+1]);
            EXPECT_GT(bright[wb], bright[half]);
            EXPECT_GT(bright[half], bright[half+1]);
        }
        EXPECT_EQ(studyDraws, 24u);
        EXPECT_EQ(linearChannels, 196608u);
        EXPECT_EQ(displayChannels, 196608u);
        ::testing::Test::RecordProperty("PhotoDraws", std::to_string(studyDraws));
        ::testing::Test::RecordProperty("PhotoLinearChecks", std::to_string(linearChannels));
        ::testing::Test::RecordProperty("PhotoDisplayChecks", std::to_string(displayChannels));
        const auto diagnostics = device->GetNativeValidationDiagnostics();
        ::testing::Test::RecordProperty("NativeWarnings", std::to_string(diagnostics.warningCount));
        ::testing::Test::RecordProperty("NativeErrors", std::to_string(diagnostics.errorCount));
        ::testing::Test::RecordProperty("NativeCorruption", std::to_string(diagnostics.corruptionCount));
        EXPECT_TRUE(diagnostics.available && diagnostics.enabled && diagnostics.readComplete);
        EXPECT_EQ(diagnostics.warningCount, 0u);
        EXPECT_EQ(diagnostics.errorCount, 0u);
        EXPECT_EQ(diagnostics.corruptionCount, 0u);
    }
}
