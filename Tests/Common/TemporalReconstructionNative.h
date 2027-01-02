#pragma once

#include "Common/GpuTestUtils.h"
#include "Core/MathTypes.h"
#include "EngineDevelopmentComposition/EngineDevelopmentComposition.h"
#include "Render/PipelineCache.h"
#include "Render/Pipelines/PostProcessPipelines.h"
#include "RenderContracts/TemporalJitter.h"
#include "ShaderCompiler/ShaderCompiler.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <initializer_list>
#include <iterator>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace RVX::Test::ReconstructionProbe
{
    inline constexpr uint32 W = 2560, H = 1440, LowW = 1920, LowH = 1080;
    inline constexpr uint32 Frames = 16, Cut = 12, Release = 4;
    inline constexpr uint32 X = 1152, Y = 656, Width = 256, Height = 128, Pixels = Width * Height;
    inline constexpr uint32 PlaneBytes = Pixels * 8;
    static_assert(Width * 4 % 256 == 0 && PlaneBytes % 512 == 0);

    enum Arm : uint32 { Product, Native, Spatial, Unmasked, Masked, Sharpened, Count };
    inline constexpr std::array<const char*, Count> Names{
        "Product", "Native", "Spatial", "Unmasked", "Masked", "Sharpened"};
    inline constexpr RHIFormat HDR = RHIFormat::RGBA16_FLOAT;
    inline constexpr RHIFormat Depth = RHIFormat::R32_FLOAT;
    inline constexpr RHIClearColor RVX_HISTORY_CLEAR{0.0f, 0.0f, 0.0f, 1.0f};

    struct Target
    {
        RHITextureRef image;
        RHITextureViewRef srv, rtv;
        RHIResourceState state = RHIResourceState::Undefined;

        bool Create(IRHIDevice& device, RHIFormat format, uint32 width = W, uint32 height = H,
                    bool clearOnFirstUse = false)
        {
            auto desc = RHITextureDesc::RenderTarget(width, height, format);
            desc.usage = desc.usage | RHITextureUsage::CopySrc;
            if (clearOnFirstUse)
                desc.SetOptimizedClearColor(RVX_HISTORY_CLEAR);
            image = device.CreateTexture(desc);
            if (!image || image->GetWidth() != width || image->GetHeight() != height ||
                image->GetFormat() != format)
                return false;
            RHITextureViewDesc view;
            view.format = format;
            view.type = RHITextureViewType::ShaderResource;
            srv = device.CreateTextureView(image.Get(), view);
            view.type = RHITextureViewType::RenderTarget;
            rtv = device.CreateTextureView(image.Get(), view);
            return srv && rtv;
        }

        void Transition(RHICommandContext& cmd, RHIResourceState next)
        {
            if (state != next)
                cmd.TextureBarrier(image.Get(), state, next);
            state = next;
        }

        void Read(RHICommandContext& cmd, RHIBuffer* buffer, uint32 plane, uint32 bytes)
        {
            Transition(cmd, RHIResourceState::CopySource);
            RHIBufferTextureCopyDesc copy;
            copy.bufferOffset = uint64{plane} * PlaneBytes;
            copy.bufferRowPitch = Width * bytes;
            copy.textureRegion = {X, Y, Width, Height};
            cmd.CopyTextureToBuffer(image.Get(), buffer, copy);
        }
    };

    struct Inputs
    {
        Target color, depth, velocity, reactive;
        uint32 width = 0, height = 0;

        bool Create(IRHIDevice& device, uint32 w, uint32 h)
        {
            width = w;
            height = h;
            return color.Create(device, HDR, w, h) && depth.Create(device, Depth, w, h) &&
                velocity.Create(device, RHIFormat::RG16_FLOAT, w, h) &&
                reactive.Create(device, RHIFormat::R8_UNORM, w, h);
        }
    };

    struct History { Target color, depth; };

    struct Sample
    {
        uint16 r, g, b, a;
        bool operator==(const Sample&) const = default;
    };
    static_assert(sizeof(Sample) == 8);

    inline float32 Half(uint16 bits)
    {
        return glm::unpackHalf2x16(static_cast<uint32>(bits)).x;
    }

    struct Stream
    {
        std::array<History, 2> history;
        RHIBufferRef readback;
        std::vector<Sample> output, candidate, decision;
        std::vector<float32> depth;
        uint32 previous = 0;
        uint32 commits = 0;
        uint64 lastSerial = 0;

        [[nodiscard]] bool CanPromote(uint32 frame, uint64 serial, uint64 completed) const noexcept
        {
            return frame == commits && serial > lastSerial && completed >= serial;
        }

        bool Create(IRHIDevice& device)
        {
            for (auto& layer : history)
            {
                const bool bootstrap = &layer == &history[previous];
                if (!layer.color.Create(device, HDR, W, H, bootstrap) ||
                    !layer.depth.Create(device, Depth, W, H, bootstrap))
                    return false;
            }
            RHIBufferDesc desc;
            desc.usage = RHIBufferUsage::CopyDst;
            desc.memoryType = RHIMemoryType::Readback;
            desc.size = 4u * PlaneBytes;
            readback = device.CreateBuffer(desc);
            output.resize(Pixels);
            candidate.resize(Pixels);
            depth.resize(Pixels);
            decision.resize(Pixels);
            return readback && history[0].color.image != history[1].color.image &&
                history[0].depth.image != history[1].depth.image;
        }
    };

    inline RHIBufferRef Upload(IRHIDevice& device, const void* src, uint32 bytes, bool constants)
    {
        RHIBufferDesc desc;
        desc.memoryType = RHIMemoryType::Upload;
        desc.size = constants ? 256u : bytes;
        desc.stride = constants ? 0u : bytes;
        desc.usage = constants ? RHIBufferUsage::Constant :
            RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource;
        auto buffer = device.CreateBuffer(desc);
        if (!buffer || bytes > desc.size)
            return {};
        auto write = buffer->MapWriteRange(0, desc.size);
        if (!write.IsValid())
            return {};
        std::memset(write.GetData(), 0, static_cast<size_t>(desc.size));
        std::memcpy(write.GetData(), src, bytes);
        if (!buffer->CommitMappedWriteRange(std::move(write)).IsPublished())
            return {};
        return buffer;
    }

    inline RHIShaderRef CompilePixel(IRHIDevice& device, IShaderCompiler& compiler,
                                     const std::filesystem::path& taa, const char* entry)
    {
        // Reuse the live TAA binding ABI and neighborhood code. The unmodified
        // production control is loaded separately through PipelineCache.
        std::ifstream base(taa, std::ios::binary);
        std::ifstream extra(std::filesystem::path(__FILE__).parent_path() /
                            "TemporalReconstruction.hlsl", std::ios::binary);
        if (!base || !extra)
            return {};
        std::string source{std::istreambuf_iterator<char>(base), {}};
        source += "\n";
        source.append(std::istreambuf_iterator<char>(extra), std::istreambuf_iterator<char>());
        const auto name = taa.string();
        ShaderCompileOptions options;
        options.targetBackend = device.GetBackendType();
        options.sourcePath = name.c_str();
        options.sourceCode = source.c_str();
        options.stage = RHIShaderStage::Pixel;
        options.entryPoint = entry;
        options.targetProfile = "ps_6_0";
        options.defines.push_back({"RVX_FULLSCREEN_UV_Y_MATCHES_CLIP_Y",
                                  device.GetBackendType() == RHIBackendType::Vulkan ? "1" : "0"});
        const auto result = compiler.Compile(options);
        if (!result.success)
        {
            ADD_FAILURE() << entry << ": " << result.errorMessage;
            return {};
        }
        RHIShaderDesc desc;
        desc.stage = RHIShaderStage::Pixel;
        desc.bytecode = result.bytecode.data();
        desc.bytecodeSize = result.bytecode.size();
        desc.entryPoint = entry;
        desc.debugName = entry;
        return device.CreateShader(desc);
    }

    inline RHIPipelineRef Pipeline(IRHIDevice& device, RHIPipelineLayout* layout, RHIShader* vertex,
                                   RHIShader* pixel, std::array<RHIFormat, 4> targets)
    {
        RHIGraphicsPipelineDesc desc;
        desc.pipelineLayout = layout;
        desc.vertexShader = vertex;
        desc.pixelShader = pixel;
        desc.rasterizerState = RHIRasterizerState::NoCull();
        desc.depthStencilState = RHIDepthStencilState::Disabled();
        desc.depthStencilFormat = RHIFormat::Unknown;
        desc.blendState = RHIBlendState::Default();
        desc.primitiveTopology = RHIPrimitiveTopology::TriangleList;
        desc.numRenderTargets = 4;
        for (uint32 i = 0; i < 4; ++i)
            desc.renderTargetFormats[i] = targets[i];
        return device.CreateGraphicsPipeline(desc);
    }

    inline void Draw(RHICommandContext& cmd, RHIPipeline* pipeline, RHIDescriptorSet* set,
                     uint32 width, uint32 height, std::initializer_list<Target*> outputs)
    {
        RHIRenderPassDesc pass;
        for (auto* target : outputs)
        {
            target->Transition(cmd, RHIResourceState::RenderTarget);
            pass.AddColorAttachment(target->rtv.Get(), pipeline ? RHILoadOp::DontCare : RHILoadOp::Clear,
                                    RHIStoreOp::Store, RVX_HISTORY_CLEAR);
        }
        pass.SetRenderArea(0, 0, width, height);
        cmd.BeginRenderPass(pass);
        if (pipeline)
        {
            cmd.SetPipeline(pipeline);
            cmd.SetDescriptorSet(0, set);
            RHIViewport viewport;
            viewport.width = static_cast<float32>(width);
            viewport.height = static_cast<float32>(height);
            viewport.minDepth = 0;
            viewport.maxDepth = 1;
            cmd.SetViewport(viewport);
            cmd.SetScissor({0, 0, width, height});
            cmd.Draw(3, 1, 0, 0);
        }
        cmd.EndRenderPass();
    }

    inline float32 Left(uint32 frame)
    {
        if (frame >= Cut)
            return 20.0f;
        return 56.0f + 8.0f * static_cast<float32>(std::clamp(frame, 3u, 7u) - 3u);
    }

    inline float32 PreExposure(uint32 frame)
    {
        return frame >= 6 && frame < Cut ? 0.5f : 1.0f;
    }

    inline std::array<float32, 44> Constants(const Inputs& input, uint32 frame)
    {
        const RenderOutputExtent extent{input.width, input.height};
        const auto phase = frame >= Cut ? frame - Cut : frame;
        const auto now = MakeRenderTemporalJitterForPhase(phase % RVX_RENDER_TEMPORAL_JITTER_PHASE_COUNT, extent);
        const auto prior = MakeRenderTemporalJitterForPhase((phase ? phase-1 : 0) %
                                                            RVX_RENDER_TEMPORAL_JITTER_PHASE_COUNT, extent);
        const auto w = static_cast<float32>(input.width), h = static_cast<float32>(input.height);
        return {w, h, 1.0f/w, 1.0f/h, 0.88f, 0.97f, 1.0f, 1000.0f,
                0.01f, 1.0f, 0.25f, phase ? 1.0f : 0.0f,
                now.pixelOffset.x, now.pixelOffset.y, prior.pixelOffset.x, prior.pixelOffset.y,
                0, 0, 0, 0, float32(W), float32(H), 1.0f/W, 1.0f/H};
    }

    struct Measures
    {
        uint64 accepted = 0, depthRejected = 0, reactiveRejected = 0, outside = 0, reset = 0;
        uint64 handoff = 0, exposed = 0, moving = 0, pane = 0, following = 0;
        double weight = 0, error = 0, gradient = 0;
        std::array<double, Frames> residual{};

        // Require two consecutive observations within 1% of a unit scene
        // contrast. A cut cannot qualify as recovery of a preceding event.
        int Recovery() const
        {
            for (uint32 i = Release; i + 1 < Cut; ++i)
                if (residual[i] <= 0.01 && residual[i+1] <= 0.01)
                    return static_cast<int>(i - Release);
            return -1;
        }
    };

    inline void Collect(Stream& stream, Measures& stats, uint32 frame, Arm arm, uint64 serial)
    {
        ASSERT_EQ(stream.commits, frame);
        ASSERT_GT(serial, stream.lastSerial);
        const auto* bytes = static_cast<const uint8*>(stream.readback->Map());
        ASSERT_NE(bytes, nullptr);
        std::memcpy(stream.output.data(), bytes, PlaneBytes);
        if (arm != Product)
            std::memcpy(stream.decision.data(), bytes + 3u * PlaneBytes, PlaneBytes);

        // The prior candidate remains in CPU memory only for comparison. The
        // resolver sampled the actual prior MRT, never a CPU-generated copy.
        uint32 badHandoffs = 0;
        if (arm != Product && arm != Spatial && frame && frame != Cut)
        {
            for (uint32 i = 0; i < Pixels; ++i)
            {
                const auto d = stream.decision[i];
                if (d.b != stream.candidate[i].r || Half(d.a) != stream.depth[i])
                    ++badHandoffs;
            }
            stats.handoff += Pixels;
        }
        std::memcpy(stream.candidate.data(), bytes + PlaneBytes, PlaneBytes);
        std::memcpy(stream.depth.data(), bytes + 2u * PlaneBytes, Pixels * sizeof(float32));
        stream.readback->Unmap();
        ASSERT_EQ(badHandoffs, 0u);
        stream.previous ^= 1u;
        stream.lastSerial = serial;
        ++stream.commits;

        const bool reset = !frame || frame == Cut || arm == Spatial;
        uint32 invalid = 0;
        const auto left = static_cast<uint32>(Left(frame));
        for (uint32 y = 0; y < Height; ++y)
        for (uint32 x = 0; x < Width; ++x)
        {
            const uint32 i = y * Width + x;
            const auto color = stream.output[i];
            const auto history = stream.candidate[i];
            const auto finite = [](Sample p)
            {
                return (p.r & 0x7c00u) != 0x7c00u && (p.g & 0x7c00u) != 0x7c00u &&
                       (p.b & 0x7c00u) != 0x7c00u && (p.a & 0x7c00u) != 0x7c00u;
            };
            if (!finite(color) || !finite(history) || (stream.depth[i] != 2 && stream.depth[i] != 12))
                ++invalid;
            // Pixels beside the moving blocker follow it, so they store its depth.
            stats.following += !reset && y >= 30 && y < 58 && x + 1 == left && stream.depth[i] == 2;
            // The background that the blocker has just left starts a new history.
            if (!reset && frame >= 4 && frame <= 7 && y >= 30 && y < 58 && x >= left - 6 && x < left - 2 &&
                Half(history.a) != 1)
                ++invalid;
            if (arm == Product)
                continue;
            const auto d = stream.decision[i];
            const float32 weight = Half(d.r), reason = Half(d.g);
            if (!finite(d) || weight < 0 || weight > 1 || (reason == 0) != (weight > 0))
                ++invalid;
            if (reset)
            {
                if (reason != 1 || weight != 0 || Half(d.b) != -1 || Half(d.a) != -1)
                    ++invalid;
                ++stats.reset;
                continue;
            }
            stats.weight += weight;
            if (reason == 0) ++stats.accepted;
            else if (reason == 2) ++stats.outside;
            else if (reason == 3) ++stats.depthRejected;
            else if (reason == 4) ++stats.reactiveRejected;
            else ++invalid;

            // Interior strips deliberately exclude raster and filter edges.
            if (frame >= 4 && frame <= 7 && y >= 30 && y < 58)
            {
                if (x >= left-6 && x < left-2)
                {
                    ++stats.exposed;
                    if (reason != 3 || stream.depth[i] != 12 || Half(d.a) != 2)
                        ++invalid;
                }
                if (x >= left+42 && x < left+46)
                {
                    ++stats.moving;
                    // The foreground moved eight output pixels. Its old
                    // depth at the SAME pixel was background, but the motion
                    // vector must reach the previously drawn foreground.
                    if (reason != 0 || stream.depth[i] != 2 || Half(d.a) != 12 ||
                        std::abs(weight - std::min(0.88f, 1.0f - 1.0f / (frame + 1))) > 0.001f)
                        ++invalid;
                }
            }
            if ((frame == Release || frame == Release+1) && x >= 120 && x < 216 && y >= 86 && y < 110)
            {
                ++stats.pane;
                if (reason != (arm == Unmasked ? 0.0f : 4.0f))
                    ++invalid;
            }
        }
        ASSERT_EQ(invalid, 0u);
        const float32 base = frame < Cut ? 0.25f : 0.75f;
        EXPECT_NEAR(Half(stream.candidate[8*Width + 8].r), base * PreExposure(frame), 0.001f);
    }

    struct Comparison
    {
        double nativePeak = 0, nativeHistoryPeak = 0;
        uint64 differentSharp = 0, lowGridDifferences = 0;
    };

    inline void Compare(const std::array<Stream, Count>& streams, std::array<Measures, Count>& stats,
                        Comparison& comparison, uint32 frame)
    {
        const auto& base = streams[Product];
        const auto& spatial = streams[Spatial];
        const auto& masked = streams[Masked];
        const auto& sharpened = streams[Sharpened];
        for (uint32 i = 0; i < Count; ++i)
            ASSERT_EQ(streams[i].commits, frame + 1u);
        ASSERT_TRUE(base.depth == streams[Native].depth);
        ASSERT_TRUE(masked.candidate == sharpened.candidate);
        ASSERT_TRUE(masked.depth == sharpened.depth);
        ASSERT_TRUE(masked.decision == sharpened.decision);
        ASSERT_TRUE(spatial.depth == masked.depth && masked.depth == streams[Unmasked].depth);
        if (frame == 0 || frame == Cut)
        {
            ASSERT_TRUE(masked.candidate == spatial.candidate);
            ASSERT_TRUE(masked.candidate == streams[Unmasked].candidate);
        }

        const auto delta = [](Sample a, Sample b)
        {
            return std::max({std::abs(Half(a.r)-Half(b.r)), std::abs(Half(a.g)-Half(b.g)),
                             std::abs(Half(a.b)-Half(b.b)), std::abs(Half(a.a)-Half(b.a))});
        };
        const double scale = PreExposure(frame);
        for (uint32 y = 0; y < Height; ++y)
        for (uint32 x = 0; x < Width; ++x)
        {
            const uint32 i = y*Width+x;
            comparison.nativePeak = std::max(comparison.nativePeak,
                double(delta(base.output[i], streams[Native].output[i])));
            comparison.nativeHistoryPeak = std::max(comparison.nativeHistoryPeak,
                double(delta(base.candidate[i], streams[Native].candidate[i])));
            comparison.differentSharp += masked.output[i] != sharpened.output[i];
            if (frame == 0 && x >= 144 && x < 220 && y >= 22 && y < 60)
                comparison.lowGridDifferences += spatial.candidate[i] != base.candidate[i];
            for (uint32 arm = 0; arm < Count; ++arm)
            {
                const auto& stream = streams[arm];
                auto& m = stats[arm];
                const double red = Half(stream.output[i].r);
                m.error += std::abs(red - Half(base.output[i].r)) / scale;
                if (x >= 144 && x < 220 && y >= 22 && y < 60)
                    m.gradient += std::abs(red - Half(stream.output[i-1].r)) / scale;
                if (frame >= Release && frame < Cut && x >= 120 && x < 216 && y >= 86 && y < 110)
                    m.residual[frame] += std::abs(Half(stream.candidate[i].r) -
                        Half(spatial.candidate[i].r)) / (scale * 96.0 * 24.0);
            }
        }
    }

    inline std::string Number(double value)
    {
        std::ostringstream out;
        out << std::setprecision(10) << value;
        return out.str();
    }

    inline void Report(const std::array<Measures, Count>& stats, const Comparison& comparison)
    {
        using Test = ::testing::Test;
        Test::RecordProperty("NativeExtent", "2560x1440");
        Test::RecordProperty("LowExtent", "1920x1080");
        Test::RecordProperty("HistoryExtent", "2560x1440");
        Test::RecordProperty("ReadbackRect", "1152,656,256,128");
        Test::RecordProperty("Frames", Frames);
        Test::RecordProperty("CutFrameZeroBased", Cut);
        Test::RecordProperty("ReleaseFrameZeroBased", Release);
        Test::RecordProperty("NativeMaxAbs", Number(comparison.nativePeak));
        Test::RecordProperty("NativeHistoryMaxAbs", Number(comparison.nativeHistoryPeak));
        Test::RecordProperty("SharpChangedPixels", std::to_string(comparison.differentSharp));
        Test::RecordProperty("LowGridDifferentAtReset", std::to_string(comparison.lowGridDifferences));
        EXPECT_GT(comparison.differentSharp, 0u);
        EXPECT_GT(comparison.lowGridDifferences, 0u);
        EXPECT_LE(comparison.nativePeak, 0.005);
        EXPECT_LE(comparison.nativeHistoryPeak, 0.005);
        for (uint32 arm = 0; arm < Count; ++arm)
        {
            SCOPED_TRACE(Names[arm]);
            const auto& m = stats[arm];
            const std::string key(Names[arm]);
            Test::RecordProperty(key+"RedMAEToNative", Number(m.error / (Frames*Pixels)));
            Test::RecordProperty(key+"FineEdgeRedGradient", Number(m.gradient / (Frames*76*38)));
            EXPECT_GT(m.gradient, 0.0);
            if (arm == Product)
                continue; // No decision target on the unmodified product PS.
            Test::RecordProperty(key+"ResetPixels", std::to_string(m.reset));
            if (arm == Spatial)
            {
                EXPECT_EQ(m.reset, uint64{Frames}*Pixels);
                continue;
            }
            const uint64 prior = uint64{Frames-2}*Pixels;
            EXPECT_EQ(m.reset, 2ull*Pixels);
            EXPECT_EQ(m.handoff, prior);
            EXPECT_EQ(m.accepted + m.depthRejected + m.reactiveRejected + m.outside, prior);
            EXPECT_EQ(m.exposed, 4u*4*28);
            EXPECT_EQ(m.moving, m.exposed);
            EXPECT_EQ(m.pane, 2u*96*24);
            Test::RecordProperty(key+"HandoffPixels", std::to_string(m.handoff));
            Test::RecordProperty(key+"DepthRejected", std::to_string(m.depthRejected));
            Test::RecordProperty(key+"ReactiveRejected", std::to_string(m.reactiveRejected));
            Test::RecordProperty(key+"OutOfBounds", std::to_string(m.outside));
            Test::RecordProperty(key+"RejectFraction", Number(1.0 - double(m.accepted)/prior));
            Test::RecordProperty(key+"MeanWeight", Number(m.weight/prior));
            Test::RecordProperty(key+"DisocclusionChecks", std::to_string(m.exposed));
            Test::RecordProperty(key+"MotionChecks", std::to_string(m.moving));
            if (arm == Native)
                continue; // Compare the pane only among identical 1080p inputs.
            std::string series;
            for (uint32 t = Release; t < Cut; ++t)
                series += (series.empty() ? "" : ",") + Number(m.residual[t]);
            Test::RecordProperty(key+"PaneRedMAEToSpatial", series);
            Test::RecordProperty(key+"RecoveryFrames", m.Recovery());
        }
        EXPECT_GT(stats[Product].following, 0u);
        EXPECT_EQ(stats[Unmasked].reactiveRejected, 0u);
        EXPECT_GT(stats[Unmasked].residual[Release], 0.02);
        EXPECT_EQ(stats[Masked].Recovery(), 0);
        EXPECT_EQ(stats[Masked].residual[Release], 0.0);
        EXPECT_EQ(stats[Masked].residual[Release+1], 0.0);
        EXPECT_EQ(stats[Masked].residual, stats[Sharpened].residual);
    }

    inline void Run(RHIBackendType backend)
    {
        auto device = CreateNativeValidationDevice(backend, RHIDeviceDesc{});
        RVX_GTEST_REQUIRE_GPU_DEVICE(device, backend);
        ASSERT_EQ(device->GetBackendType(), backend);
        const auto root = std::filesystem::path(__FILE__).parent_path().parent_path().parent_path() /
                          "Source/Runtime/Render/Shaders";
        auto provider = CreateDevelopmentShaderProgramProviderFactory(root)();
        ASSERT_TRUE(provider);
        PipelineCache cache(*provider);
        ASSERT_TRUE(cache.Initialize(device.get(), root.string())) << cache.GetLastError();
        auto* effects = cache.GetPostProcessPipelines();
        ASSERT_TRUE(effects);
        const auto product = effects->Acquire(PostProcessEffect::TAA, HDR);
        ASSERT_TRUE(product.IsComplete()) << cache.GetLastError();
        auto compiler = CreateShaderCompiler();
        ASSERT_TRUE(compiler);
        const auto path = root / "PostProcess/TAA.hlsl";
        auto generatePS = CompilePixel(*device, *compiler, path, "PSGenerate");
        auto reconstructPS = CompilePixel(*device, *compiler, path, "PSReconstruct");
        ASSERT_TRUE(generatePS && reconstructPS);
        RHIDescriptorSetLayoutDesc generatorBindings;
        generatorBindings.AddBinding(0, RHIBindingType::UniformBuffer, RHIShaderStage::Pixel);
        auto generatorSet = device->CreateDescriptorSetLayout(generatorBindings);
        ASSERT_TRUE(generatorSet);
        RHIPipelineLayoutDesc layoutDesc;
        layoutDesc.setLayouts = {generatorSet.Get()};
        auto generatorLayout = device->CreatePipelineLayout(layoutDesc);
        ASSERT_TRUE(generatorLayout);
        auto generate = Pipeline(*device, generatorLayout.Get(), product.vertexShader.Get(), generatePS.Get(),
                                 {HDR, Depth, RHIFormat::RG16_FLOAT, RHIFormat::R8_UNORM});
        auto reconstruct = Pipeline(*device, product.layout.Get(), product.vertexShader.Get(), reconstructPS.Get(),
                                    {HDR, HDR, Depth, HDR});
        auto sampler = device->CreateSampler(RHISamplerDesc::LinearClamp());
        auto fence = device->CreateFence(0);
        ASSERT_TRUE(generate && reconstruct && sampler && fence);

        Inputs high, low;
        ASSERT_TRUE(high.Create(*device, W, H));
        ASSERT_TRUE(low.Create(*device, LowW, LowH));
        Target output, diagnostic;
        ASSERT_TRUE(output.Create(*device, HDR));
        ASSERT_TRUE(diagnostic.Create(*device, HDR));
        std::array<Stream, Count> streams;
        for (auto& stream : streams)
            ASSERT_TRUE(stream.Create(*device));
        std::array<Measures, Count> stats{};
        Comparison comparison;
        uint64 previousSerial = 0;
        for (uint32 frame = 0; frame < Frames; ++frame)
        {
            SCOPED_TRACE(frame);
            const bool reset = frame == 0 || frame == Cut;
            const float32 p = PreExposure(frame);
            const float32 oldP = reset ? 1.0f : PreExposure(frame - 1);
            // y/z are the paired production scales. x/y must not be used
            // here: this is presentation, not reflection or GI history.
            const std::array<uint32, 12> words{
                std::bit_cast<uint32>(0.75f), std::bit_cast<uint32>(p), std::bit_cast<uint32>(oldP),
                0, 0, frame+1, 0, 0, 1, 0, 0, 1};
            auto exposure = Upload(*device, words.data(), sizeof(words), false);
            ASSERT_TRUE(exposure);
            std::array<RHIBufferRef, Count + 2> constants;
            std::array<RHIDescriptorSetRef, Count + 2> sets;
            auto commands = device->CreateCommandContext(RHICommandQueueType::Graphics);
            ASSERT_TRUE(commands);
            auto& cmd = *commands;
            cmd.Begin();
            // Produce each source once on the device. Every arm at a given
            // input extent samples the very same immutable source images.
            for (uint32 which = 0; which < 2; ++which)
            {
                Inputs& input = which ? low : high;
                auto data = Constants(input, frame);
                static_assert(sizeof(data) == 176);
                data[16] = Left(frame);
                data[17] = reset ? data[16] : Left(frame - 1);
                data[18] = static_cast<float32>(frame);
                data[19] = p;
                constants[which] = Upload(*device, data.data(), sizeof(data), true);
                ASSERT_TRUE(constants[which]);
                RHIDescriptorSetDesc set;
                set.SetLayout(generatorSet.Get()).BindBuffer(0, constants[which].Get(), 0, 256);
                sets[which] = device->CreateDescriptorSet(set);
                ASSERT_TRUE(sets[which] && sets[which]->IsReadyForBinding(generatorSet.Get()));
                Draw(cmd, generate.Get(), sets[which].Get(), input.width, input.height,
                     {&input.color, &input.depth, &input.velocity, &input.reactive});
                for (auto* src : {&input.color, &input.depth, &input.velocity, &input.reactive})
                    src->Transition(cmd, RHIResourceState::ShaderResource);
            }

            for (uint32 arm = 0; arm < Count; ++arm)
            {
                SCOPED_TRACE(Names[arm]);
                const Inputs& input = arm <= Native ? high : low;
                auto& stream = streams[arm];
                ASSERT_EQ(stream.commits, frame);
                ASSERT_EQ(stream.lastSerial, previousSerial);
                auto& prior = stream.history[stream.previous];
                auto& next = stream.history[stream.previous ^ 1u];
                // Initialize the bound but disabled history pair exactly once.
                // A cut deliberately leaves the previous scene in the old MRT.
                if (!frame)
                    Draw(cmd, nullptr, nullptr, W, H, {&prior.color, &prior.depth});
                prior.color.Transition(cmd, RHIResourceState::ShaderResource);
                prior.depth.Transition(cmd, RHIResourceState::ShaderResource);

                auto data = Constants(input, frame);
                if (arm == Product)
                {
                    // Native presentation does not use a clip-to-clip transform.
                    data[20] = data[21] = data[22] = data[23] = 0;
                    data[24] = data[29] = data[34] = data[39] = 1;
                }
                if (arm == Spatial || arm == Unmasked)
                    data[9] = 0.0f;
                if (arm == Spatial || arm == Unmasked || arm == Masked)
                    data[10] = 0.0f;
                if (arm == Spatial)
                    data[11] = 0.0f;
                const uint32 index = arm + 2;
                constants[index] = Upload(*device, data.data(), sizeof(data), true);
                ASSERT_TRUE(constants[index]);
                RHIDescriptorSetDesc set;
                set.SetLayout(product.setLayout.Get()).BindBuffer(0, constants[index].Get(), 0, 256)
                    .BindTexture(1, input.color.srv.Get()).BindTexture(2, prior.color.srv.Get())
                    .BindTexture(3, input.depth.srv.Get()).BindTexture(4, prior.depth.srv.Get())
                    .BindTexture(5, input.velocity.srv.Get()).BindTexture(6, input.reactive.srv.Get())
                    .BindSampler(7, sampler.Get()).BindBuffer(8, exposure.Get());
                sets[index] = device->CreateDescriptorSet(set);
                ASSERT_TRUE(sets[index] && sets[index]->IsReadyForBinding(product.setLayout.Get()));
                if (arm == Product)
                    Draw(cmd, product.pipeline.Get(), sets[index].Get(), W, H,
                         {&output, &next.color, &next.depth});
                else
                    Draw(cmd, reconstruct.Get(), sets[index].Get(), W, H,
                         {&output, &next.color, &next.depth, &diagnostic});
                auto* dst = stream.readback.Get();
                output.Read(cmd, dst, 0, 8);
                next.color.Read(cmd, dst, 1, 8);
                next.depth.Read(cmd, dst, 2, 4);
                if (arm != Product)
                    diagnostic.Read(cmd, dst, 3, 8);
            }
            cmd.End();
            const uint64 serial = device->SubmitCommandContext(commands.Get(), fence.Get());
            ASSERT_GT(serial, previousSerial);
            device->WaitForFence(fence.Get(), serial);
            ASSERT_GE(fence->GetCompletedValue(), serial);
            ASSERT_EQ(device->QueryRuntimeStatus(), RHIDeviceRuntimeStatus::Ready);
            // Offscreen fixture: successful submission plus completed readback
            // is the handoff boundary. It does not attest swap-chain Present.
            for (uint32 arm = 0; arm < Count; ++arm)
            {
                SCOPED_TRACE(Names[arm]);
                const auto completed = fence->GetCompletedValue();
                ASSERT_TRUE(streams[arm].CanPromote(frame, serial, completed));
                EXPECT_FALSE(streams[arm].CanPromote(frame + 1, serial, completed));
                EXPECT_FALSE(streams[arm].CanPromote(frame, serial, serial-1));
                ASSERT_NO_FATAL_FAILURE(Collect(streams[arm], stats[arm], frame, static_cast<Arm>(arm), serial));
                EXPECT_FALSE(streams[arm].CanPromote(frame + 1, serial, completed));
            }
            ASSERT_NO_FATAL_FAILURE(Compare(streams, stats, comparison, frame));
            previousSerial = serial;
        }
        Report(stats, comparison);
        ::testing::Test::RecordProperty("Adapter", device->GetCapabilities().adapterName);
        ::testing::Test::RecordProperty("Driver", device->GetCapabilities().driverVersion);
        ::testing::Test::RecordProperty("FinalSubmission", std::to_string(previousSerial));
        ::testing::Test::RecordProperty("GeneratedInputDraws", std::to_string(Frames * 2));
        ::testing::Test::RecordProperty("ResolveDraws", std::to_string(Frames * Count));
        const auto diagnostics = device->GetNativeValidationDiagnostics();
        EXPECT_TRUE(diagnostics.available && diagnostics.enabled && diagnostics.readComplete);
        EXPECT_EQ(diagnostics.warningCount, 0u);
        EXPECT_EQ(diagnostics.errorCount, 0u);
        EXPECT_EQ(diagnostics.corruptionCount, 0u);
    }
}

namespace RVX::Test
{
    inline void RunTemporalReconstructionReference(RHIBackendType backend)
    {
        ReconstructionProbe::Run(backend);
    }
}
