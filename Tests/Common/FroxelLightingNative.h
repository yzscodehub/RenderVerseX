#pragma once

#include "Common/GpuTestUtils.h"
#include "Core/MathTypes.h"
#include "EngineDevelopmentComposition/EngineDevelopmentComposition.h"
#include "Render/Lighting/ClusteredLighting.h"
#include "Render/Lighting/LightManager.h"
#include "Render/PipelineCache.h"
#include "RenderContracts/TemporalJitter.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <numbers>
#include <string>
#include <utility>
#include <vector>

namespace RVX::Test
{
namespace FroxelReference
{
    constexpr uint32 RVX_GRID = 3;
    constexpr uint32 RVX_SLICES = 4;
    constexpr uint32 RVX_PITCH = 256;
    constexpr uint32 RVX_SLICE_BYTES = 1024; // Includes padding to the next 512-byte placement.
    constexpr uint32 RVX_VOLUME_BYTES = RVX_SLICES * RVX_SLICE_BYTES;
    constexpr uint32 RVX_SCREEN = 24;
    constexpr uint32 RVX_SCREEN_BYTES = RVX_PITCH * RVX_SCREEN;
    static_assert(RVX_PITCH >= RVX_SCREEN * 8);
    constexpr uint32 RVX_SHADOW_SIZE = 4;
    constexpr double RVX_FOUR_PI = 4.0 * std::numbers::pi;
    using Visibility = std::array<double, RVX_SLICES>;

    // Inverse perspective: near = 1, far = 256, forward = +Z. The middle
    // column of the grid has centres 2, 8, 32, 128 and edges 1, 4, 16, 64, 256.
    inline Mat4 InverseProjection(bool reverse)
    {
        Mat4 m(0.f);
        m[0][0] = m[1][1] = m[3][2] = 1.f;
        m[2][3] = reverse ? 255.f / 256.f : -255.f / 256.f;
        m[3][3] = reverse ? 1.f / 256.f : 1.f;
        return m;
    }

    inline Mat4 ShadowProjection(float32 depth = .5f)
    {
        Mat4 m(1.f);
        m[0][0] = m[1][1] = 1.f / 512.f;
        m[2][2] = 1.f / 4096.f;
        m[3][2] = depth;
        return m;
    }

    // Mirror the shader ABI independently so the same binary fixture also
    // exercises the original shader, which only reads the first 176 bytes.
    struct alignas(16) Constants
    {
        Mat4 inverse = InverseProjection(false);
        Vec4 cameraNear{0, 0, 0, 1};
        Vec4 forwardFar{0, 0, 1, 256};
        Vec4 outputSize{24, 24, 1.f / 24.f, 1.f / 24.f};
        Vec4 grid{3, 3, 4, 8};
        Vec4 scattering{.01f, 0, 256, 0};
        Vec4 heightTemporal{0, 0, 1, 0};
        Vec4 flags{0, 0, 0, 0};
        std::array<Mat4, 4> projections{ShadowProjection(), ShadowProjection(), ShadowProjection(), ShadowProjection()};
        Vec4 splits{3, 12, 48, 144};
        Vec4 params{4, 0, 0, 0};
    };
    static_assert(sizeof(Constants) == 464 && offsetof(Constants, flags) == 160 &&
                  offsetof(Constants, projections) == 176 && offsetof(Constants, splits) == 432 &&
                  offsetof(Constants, params) == 448);

    struct ClusterConstants
    {
        Vec4 size{1, 1, 1, 1};
        Vec4 screen{24, 24, 1, 256};
        Mat4 inverse = InverseProjection(false);
    };
    static_assert(sizeof(ClusterConstants) == 96 && sizeof(LightConstants) == 2176);
    static_assert(sizeof(GPUClusterConstants) == 96 && sizeof(GPUCluster) == 16);

    struct ClusterProbe
    {
        bool enabled = false;
        // One bit per CPU-authored cluster, X fastest. Occupied cells
        // reference one real point light; empty cells have zero list length.
        uint64 occupied = 0;
        float32 cameraFar = 65536.f;
        bool unavailable = false;
        uint32 pointIndex = 0;
    };

    // Exposure.hlsli is a StructuredBuffer element, not a constant-buffer range.
    // x is the producer scale. y and z deliberately disagree with it and
    // with one another. Nonce words are integers, including NaN bit patterns.
    struct alignas(16) Exposure
    {
        std::array<float32, 4> values{1.f, .5f, 3.f, 0.f};
        std::array<uint32, 4> targetAndNonce{0u, 0x7fc12345u, 0xffc54321u, 0u};
        std::array<uint32, 4> meta{0x1234u, 0x5678u, 0u, 1u};
    };
    static_assert(sizeof(Exposure) == 48 && offsetof(Exposure, targetAndNonce) == 16 &&
                  offsetof(Exposure, meta) == 32);

    struct Case
    {
        explicit Case(const char* label) : name(label)
        {
            lights.mainLight.direction = Vec3(0, 0, -1);
            lights.mainLight.intensity = static_cast<float32>(RVX_FOUR_PI);
            lights.mainLight.color = Vec3(1, .5f, .25f);
            lights.mainLight.shadowMapIndex = -1;
            lights.mainLight.lightSpaceMatrix = ShadowProjection();
            lights.localShadowPageCount = 8;
            lights.localShadowInvResolution = .25f;
            lights.localShadowViewProjections.fill(ShadowProjection());
            point.position = spot.position = Vec3(0, 0, 6);
            point.color = Vec3(0, 1, 0);
            spot.color = Vec3(0, 0, 1);
            point.intensity = spot.intensity = 256.f;
            point.range = spot.range = 16.f;
            spot.direction = Vec3(0, 0, -1);
        }

        const char* name;
        Constants constants{};
        LightConstants lights{};
        GPUPointLight point{};
        GPUSpotLight spot{};
        Visibility sun{1, 1, 1, 1};
        Visibility local{1, 1, 1, 1};
        bool oblique = false;
        uint32 csmLayers = 4;
        ClusterProbe probe{};
        Exposure exposure{};
        bool compose = false;
        bool validExposure = true;
    };

    struct Image
    {
        RHITextureRef texture;
        RHITextureViewRef srv;
        RHITextureViewRef uav;
        RHIBufferRef upload;
    };

    inline void CreateImage(IRHIDevice& device, Image& image, const RHITextureDesc& desc)
    {
        image.texture = device.CreateTexture(desc);
        ASSERT_TRUE(image.texture);
        RHITextureViewDesc view;
        view.format = desc.format;
        view.dimension = desc.dimension;
        view.subresourceRange = RHISubresourceRange::All();
        if (desc.format == RHIFormat::D32_FLOAT)
            view.subresourceRange.aspect = RHITextureAspect::Depth;
        if (HasFlag(desc.usage, RHITextureUsage::ShaderResource))
        {
            view.type = RHITextureViewType::ShaderResource;
            image.srv = device.CreateTextureView(image.texture.Get(), view);
            ASSERT_TRUE(image.srv);
        }
        if (HasFlag(desc.usage, RHITextureUsage::UnorderedAccess))
        {
            view.type = RHITextureViewType::UnorderedAccess;
            image.uav = device.CreateTextureView(image.texture.Get(), view);
            ASSERT_TRUE(image.uav);
        }
    }

    // Arrays are uploaded through real D32 subresources. At the centre UV the
    // point address is (2,2). Three high neighbours make filtering distinguishable.
    inline void UploadDepth(IRHIDevice& device, RHICommandContext& cmd, Image& image, uint32 layers)
    {
        auto desc = RHITextureDesc::DepthStencil(RVX_SHADOW_SIZE, RVX_SHADOW_SIZE, RHIFormat::D32_FLOAT);
        desc.arraySize = layers;
        desc.usage = desc.usage | RHITextureUsage::CopyDst;
        ASSERT_NO_FATAL_FAILURE(CreateImage(device, image, desc));
        RHIBufferDesc buffer;
        buffer.memoryType = RHIMemoryType::Upload;
        buffer.usage = RHIBufferUsage::CopySrc;
        buffer.size = layers * RVX_SLICE_BYTES;
        image.upload = device.CreateBuffer(buffer);
        ASSERT_TRUE(image.upload);
        auto* bytes = static_cast<uint8*>(image.upload->Map());
        ASSERT_NE(bytes, nullptr);
        std::memset(bytes, 0, static_cast<size_t>(buffer.size));
        for (uint32 layer = 0; layer < layers; ++layer)
        for (uint32 y = 0; y < RVX_SHADOW_SIZE; ++y)
        for (uint32 x = 0; x < RVX_SHADOW_SIZE; ++x)
        {
            float32 value = layer % 2u ? .75f : .25f;
            if (layer == 0 && (x == 1 || y == 1))
                value = .9375f;
            const auto offset = layer * RVX_SLICE_BYTES + y * RVX_PITCH + x * sizeof(value);
            std::memcpy(bytes + offset, &value, sizeof(value));
        }
        ASSERT_TRUE(image.upload->CommitMappedWrite());
        cmd.TextureBarrier(image.texture.Get(), RHIResourceState::Undefined, RHIResourceState::CopyDest);
        for (uint32 layer = 0; layer < layers; ++layer)
        {
            RHIBufferTextureCopyDesc copy;
            copy.bufferOffset = layer * RVX_SLICE_BYTES;
            copy.bufferRowPitch = RVX_PITCH;
            copy.bufferImageHeight = RVX_SHADOW_SIZE;
            copy.textureSubresource = image.texture->GetSubresourceIndex(0, layer);
            copy.textureRegion = {0, 0, RVX_SHADOW_SIZE, RVX_SHADOW_SIZE};
            cmd.CopyBufferToTexture(image.upload.Get(), image.texture.Get(), copy);
        }
        cmd.TextureBarrier(image.texture.Get(), RHIResourceState::CopyDest, RHIResourceState::ShaderResource);
    }

    template<typename T>
    inline void Upload(IRHIDevice& device, RHIBufferRef& buffer, const T& value, uint32 stride = 0)
    {
        RHIBufferDesc desc;
        desc.memoryType = RHIMemoryType::Upload;
        desc.size = stride ? sizeof(T) : ((sizeof(T) + 255u) & ~size_t{255});
        desc.stride = stride;
        desc.usage = stride ? RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource : RHIBufferUsage::Constant;
        buffer = device.CreateBuffer(desc);
        ASSERT_TRUE(buffer);
        auto* mapped = buffer->Map();
        ASSERT_NE(mapped, nullptr);
        std::memset(mapped, 0, static_cast<size_t>(desc.size));
        std::memcpy(mapped, &value, sizeof(T));
        ASSERT_TRUE(buffer->CommitMappedWrite());
    }

    inline Vec4 ScenePixel(uint32 x, uint32 y)
    {
        // Exactly representable HDR samples, including negative channels
        // and a nonconstant alpha independent of the eight depth stripes.
        const float32 alpha = .25f * static_cast<float32>(y % 5u);
        return Vec4(x % 2u ? 2.f : -.5f, y % 2u ? .25f : 1.5f,
                    (x + y) % 3u ? 4.f : -.25f, alpha);
    }

    inline void UploadScreen(IRHIDevice& device, RHICommandContext& cmd, Image& image, bool depth, bool reverse)
    {
        RHIBufferDesc desc;
        desc.size = RVX_SCREEN_BYTES;
        desc.memoryType = RHIMemoryType::Upload;
        desc.usage = RHIBufferUsage::CopySrc;
        image.upload = device.CreateBuffer(desc);
        ASSERT_TRUE(image.upload);
        auto* bytes = static_cast<uint8*>(image.upload->Map());
        ASSERT_NE(bytes, nullptr);
        std::memset(bytes, 0, RVX_SCREEN_BYTES);
        for (uint32 y = 0; y < RVX_SCREEN; ++y)
        for (uint32 x = 0; x < RVX_SCREEN; ++x)
        {
            auto* row = bytes + y * RVX_PITCH;
            if (depth)
            {
                constexpr float32 metres[]{1.f, 4.f, 8.f, 16.f, 32.f, 64.f, 128.f, 256.f};
                const float32 forward = (1.f - 1.f / metres[x % 8u]) * (256.f / 255.f);
                const float32 z = reverse ? 1.f - forward : forward;
                std::memcpy(row + x * sizeof(z), &z, sizeof(z));
            }
            else
            {
                const Vec4 color = ScenePixel(x, y);
                const std::array<uint32, 2> packed{glm::packHalf2x16(Vec2(color.r, color.g)),
                                                   glm::packHalf2x16(Vec2(color.b, color.a))};
                std::memcpy(row + x * sizeof(packed), packed.data(), sizeof(packed));
            }
        }
        ASSERT_TRUE(image.upload->CommitMappedWrite());
        RHIBufferTextureCopyDesc copy;
        copy.bufferRowPitch = RVX_PITCH;
        copy.bufferImageHeight = RVX_SCREEN;
        copy.textureRegion = {0, 0, RVX_SCREEN, RVX_SCREEN};
        cmd.TextureBarrier(image.texture.Get(), RHIResourceState::Undefined, RHIResourceState::CopyDest);
        cmd.CopyBufferToTexture(image.upload.Get(), image.texture.Get(), copy);
        cmd.TextureBarrier(image.texture.Get(), RHIResourceState::CopyDest, RHIResourceState::ShaderResource);
    }

    struct Readback
    {
        std::array<uint8, 2 * RVX_VOLUME_BYTES + RVX_SCREEN_BYTES> raw{};

        Vec4 At(uint32 stage, uint32 x, uint32 y, uint32 slice) const
        {
            const size_t offset = stage * RVX_VOLUME_BYTES + slice * RVX_SLICE_BYTES + y * RVX_PITCH + x * 8;
            uint32 rg = 0, ba = 0;
            std::memcpy(&rg, raw.data()+offset, sizeof(rg));
            std::memcpy(&ba, raw.data()+offset+4, sizeof(ba));
            return Vec4(glm::unpackHalf2x16(rg), glm::unpackHalf2x16(ba));
        }

        Vec4 Composite(uint32 x, uint32 y) const { return At(2, x, y, 0); }
    };

    inline void Dispatch(IRHIDevice& device, RHIDescriptorSetLayout* layout, RHIPipeline* inject,
                         RHIPipeline* integrate, RHIPipeline* composite, const Case& test, Readback& result,
                         const ClusteredLighting* uploadedClusters = nullptr)
    {
        auto commands = device.CreateCommandContext(RHICommandQueueType::Graphics);
        auto fence = device.CreateFence(0);
        ASSERT_TRUE(commands && fence);
        RHIBufferDesc staging;
        staging.size = test.compose ? result.raw.size() : 2u * RVX_VOLUME_BYTES;
        staging.memoryType = RHIMemoryType::Readback;
        staging.usage = RHIBufferUsage::CopyDst;
        auto readback = device.CreateBuffer(staging);
        auto sampler = device.CreateSampler(RHISamplerDesc::LinearClamp());
        ASSERT_TRUE(readback && sampler);

        // The three production entries share all seventeen bindings. Unused SRVs
        // and the separate HDR UAV still have valid objects and states.
        Image depth, csm, atlas, emptyVolume, hdrInput, hdrOutput, injected, integrated;
        auto volume = RHITextureDesc::Texture2D(RVX_GRID, RVX_GRID, RHIFormat::RGBA16_FLOAT,
            RHITextureUsage::ShaderResource | RHITextureUsage::UnorderedAccess | RHITextureUsage::CopySrc);
        volume.depth = RVX_SLICES;
        volume.dimension = RHITextureDimension::Texture3D;
        ASSERT_NO_FATAL_FAILURE(CreateImage(device, injected, volume));
        ASSERT_NO_FATAL_FAILURE(CreateImage(device, integrated, volume));
        volume.usage = RHITextureUsage::ShaderResource;
        ASSERT_NO_FATAL_FAILURE(CreateImage(device, emptyVolume, volume));
        auto hdr = RHITextureDesc::Texture2D(RVX_SCREEN, RVX_SCREEN, RHIFormat::RGBA16_FLOAT,
            RHITextureUsage::ShaderResource | RHITextureUsage::CopyDst);
        ASSERT_NO_FATAL_FAILURE(CreateImage(device, hdrInput, hdr));
        hdr.usage = RHITextureUsage::UnorderedAccess | RHITextureUsage::CopySrc;
        ASSERT_NO_FATAL_FAILURE(CreateImage(device, hdrOutput, hdr));
        RHIBufferRef constants, lights, point, spot, grid, clusters, indices, exposure;
        const uint32 points = test.lights.numPointLights;
        const uint32 spots = test.lights.numSpotLights;
        const std::array<uint32, 4> cluster{0, points + spots, points, spots};
        const std::array<uint32, 2> list{points ? 0u : 1u << 16u, 1u << 16u};
        ASSERT_NO_FATAL_FAILURE(Upload(device, constants, test.constants));
        ASSERT_NO_FATAL_FAILURE(Upload(device, lights, test.lights));
        ASSERT_NO_FATAL_FAILURE(Upload(device, exposure, test.exposure, sizeof(Exposure)));
        if (test.probe.pointIndex == 1)
        {
            // Index zero is a red decoy in range. Ignoring the list or
            // fetching at an incorrect structured stride cannot match green.
            std::array<GPUPointLight, 2> pair{test.point, test.point};
            pair[0].color = Vec3(1, 0, 0);
            ASSERT_NO_FATAL_FAILURE(Upload(device, point, pair, sizeof(GPUPointLight)));
        }
        else
        {
            ASSERT_NO_FATAL_FAILURE(Upload(device, point, test.point, sizeof(GPUPointLight)));
        }
        ASSERT_NO_FATAL_FAILURE(Upload(device, spot, test.spot, sizeof(GPUSpotLight)));
        if (uploadedClusters != nullptr)
        {
            ASSERT_NE(uploadedClusters->GetCurrentUploadIdentity(), 0u);
            ASSERT_FALSE(test.probe.enabled);
            grid = RHIBufferRef(uploadedClusters->GetClusterConstantsBuffer());
            clusters = RHIBufferRef(uploadedClusters->GetClusterBuffer());
            indices = RHIBufferRef(uploadedClusters->GetLightIndexBuffer());
            ASSERT_TRUE(grid && clusters && indices);
        }
        else if (test.probe.enabled)
        {
            ASSERT_EQ(points, test.probe.pointIndex + 1u);
            ASSERT_EQ(spots, 0u);
            GPUClusterConstants params{};
            params.clusterSize = test.probe.unavailable ? Vec4(0.f) : Vec4(4, 4, 4, 64);
            params.screenParams = Vec4(24, 24, 1, test.probe.cameraFar);
            params.invProj = test.constants.inverse;
            std::array<GPUCluster, 64> cells{};
            std::array<uint32, 64> packedIndices{};
            uint32 next = 0;
            for (uint32 cell = 0; cell < cells.size(); ++cell)
            {
                cells[cell].offset = next;
                if ((test.probe.occupied & (uint64{1} << cell)) == 0)
                    continue;
                cells[cell].count = cells[cell].pointCount = 1;
                packedIndices[next++] = test.probe.pointIndex;
            }
            ASSERT_NO_FATAL_FAILURE(Upload(device, grid, params));
            ASSERT_NO_FATAL_FAILURE(Upload(device, clusters, cells, sizeof(GPUCluster)));
            ASSERT_NO_FATAL_FAILURE(Upload(device, indices, packedIndices, sizeof(uint32)));
        }
        else
        {
            ASSERT_NO_FATAL_FAILURE(Upload(device, grid, ClusterConstants{}));
            ASSERT_NO_FATAL_FAILURE(Upload(device, clusters, cluster, sizeof(cluster)));
            ASSERT_NO_FATAL_FAILURE(Upload(device, indices, list, sizeof(uint32)));
        }

        std::array<RHIDescriptorSetRef, 3> sets;
        commands->Begin();
        if (test.compose)
        {
            auto z = RHITextureDesc::DepthStencil(RVX_SCREEN, RVX_SCREEN, RHIFormat::D32_FLOAT);
            z.usage = z.usage | RHITextureUsage::CopyDst;
            ASSERT_NO_FATAL_FAILURE(CreateImage(device, depth, z));
            ASSERT_NO_FATAL_FAILURE(UploadScreen(device, *commands.Get(), depth, true, test.constants.flags.z > .5f));
            ASSERT_NO_FATAL_FAILURE(UploadScreen(device, *commands.Get(), hdrInput, false, false));
        }
        else
        {
            ASSERT_NO_FATAL_FAILURE(UploadDepth(device, *commands.Get(), depth, 1));
            commands->TextureBarrier(hdrInput.texture.Get(), RHIResourceState::Undefined, RHIResourceState::ShaderResource);
        }
        ASSERT_NO_FATAL_FAILURE(UploadDepth(device, *commands.Get(), csm, test.csmLayers));
        ASSERT_NO_FATAL_FAILURE(UploadDepth(device, *commands.Get(), atlas, 8));
        commands->TextureBarrier(emptyVolume.texture.Get(), RHIResourceState::Undefined, RHIResourceState::ShaderResource);
        commands->TextureBarrier(hdrOutput.texture.Get(), RHIResourceState::Undefined, RHIResourceState::UnorderedAccess);
        const uint32 passes = test.compose ? 3u : 2u;
        for (uint32 pass = 0; pass < passes; ++pass)
        {
            auto& output = pass == 1 ? integrated : injected;
            auto& input = pass == 2 ? integrated : (pass == 1 ? injected : emptyVolume);
            RHIDescriptorSetDesc desc;
            desc.SetLayout(layout).BindBuffer(0, constants.Get(), 0, sizeof(Constants))
                .BindTexture(1, depth.srv.Get()).BindTexture(2, csm.srv.Get()).BindTexture(3, atlas.srv.Get())
                .BindBuffer(4, lights.Get(), 0, sizeof(LightConstants)).BindBuffer(5, point.Get()).BindBuffer(6, spot.Get())
                .BindBuffer(7, grid.Get(), 0, sizeof(ClusterConstants)).BindBuffer(8, clusters.Get()).BindBuffer(9, indices.Get())
                .BindTexture(10, input.srv.Get()).BindTexture(11, emptyVolume.srv.Get())
                .BindTexture(12, output.uav.Get()).BindTexture(13, hdrOutput.uav.Get())
                .BindTexture(14, hdrInput.srv.Get()).BindSampler(15, sampler.Get())
                .BindBuffer(16, exposure.Get(), 0, sizeof(Exposure));
            sets[pass] = device.CreateDescriptorSet(desc);
            ASSERT_TRUE(sets[pass] && sets[pass]->IsReadyForBinding(layout));
            if (pass == 2)
            {
                commands->TextureBarrier(integrated.texture.Get(), RHIResourceState::CopySource, RHIResourceState::ShaderResource);
                commands->TextureBarrier(injected.texture.Get(), RHIResourceState::ShaderResource, RHIResourceState::UnorderedAccess);
                commands->SetPipeline(composite);
                commands->SetDescriptorSet(0, sets[pass].Get());
                commands->Dispatch((RVX_SCREEN + 7u) / 8u, (RVX_SCREEN + 7u) / 8u, 1);
                commands->TextureBarrier(hdrOutput.texture.Get(), RHIResourceState::UnorderedAccess, RHIResourceState::CopySource);
                RHIBufferTextureCopyDesc copy;
                copy.bufferOffset = 2u * RVX_VOLUME_BYTES;
                copy.bufferRowPitch = RVX_PITCH;
                copy.bufferImageHeight = RVX_SCREEN;
                copy.textureRegion = {0, 0, RVX_SCREEN, RVX_SCREEN};
                commands->CopyTextureToBuffer(hdrOutput.texture.Get(), readback.Get(), copy);
                continue;
            }
            commands->TextureBarrier(output.texture.Get(), RHIResourceState::Undefined, RHIResourceState::UnorderedAccess);
            commands->SetPipeline(pass ? integrate : inject);
            commands->SetDescriptorSet(0, sets[pass].Get());
            commands->Dispatch(1, 1, 1);
            commands->TextureBarrier(output.texture.Get(), RHIResourceState::UnorderedAccess, RHIResourceState::CopySource);
            for (uint32 z = 0; z < RVX_SLICES; ++z)
            {
                RHIBufferTextureCopyDesc copy;
                copy.bufferOffset = pass * RVX_VOLUME_BYTES + z * RVX_SLICE_BYTES;
                copy.bufferRowPitch = RVX_PITCH;
                copy.bufferImageHeight = RVX_GRID;
                copy.textureDepthSlice = z;
                copy.textureRegion = {0, 0, RVX_GRID, RVX_GRID};
                commands->CopyTextureToBuffer(output.texture.Get(), readback.Get(), copy);
            }
            if (!pass)
                commands->TextureBarrier(output.texture.Get(), RHIResourceState::CopySource, RHIResourceState::ShaderResource);
        }
        commands->End();
        const uint64 value = device.SubmitCommandContext(commands.Get(), fence.Get());
        ASSERT_NE(value, 0u);
        device.WaitForFence(fence.Get(), value);
        ASSERT_GE(fence->GetCompletedValue(), value);
        ASSERT_EQ(device.QueryRuntimeStatus(), RHIDeviceRuntimeStatus::Ready);
        const void* mapped = readback->Map();
        ASSERT_NE(mapped, nullptr);
        std::memcpy(result.raw.data(), mapped, static_cast<size_t>(staging.size));
        readback->Unmap();
    }

    // Independent double-precision radiometry. The masks below are the
    // analytical answers for the hand-constructed D32 planes; no HLSL
    // projection, page selection or prefix-scan code is copied here.
    inline double Phase(double cosine, double g)
    {
        g = std::clamp(g, -.95, .95);
        return (1. - g*g) / (RVX_FOUR_PI * std::pow(1. + g*g - 2.*g*cosine, 1.5));
    }

    inline double LocalSource(const Vec3& light, double intensity, double range, double z, double g, bool spot)
    {
        const double dz = light.z - z;
        const double r2 = light.x*light.x + light.y*light.y + dz*dz;
        if (r2 <= 1.e-6 || r2 >= range*range)
            return 0.;
        const double cosine = dz/std::sqrt(r2);
        // Spot controls are coaxial and point along -Z.
        if (spot && cosine < 0.)
            return 0.;
        const double window = 1. - r2/(range*range);
        return intensity * window*window * Phase(cosine, g) / r2;
    }

    struct Measurements
    {
        double maxInjectionError = 0;
        double maxIntegrationError = 0;
        double maxCompositeError = 0;
        uint32 testedComponents = 0;
        uint32 compositeCases = 0;
        uint32 compositePixels = 0;
        uint32 reverseDepthPixels = 0;
        uint32 nonUnitProducerPixels = 0;
        uint32 invalidPixels = 0;
        uint32 alphaMismatches = 0;
        uint32 compositeMismatches = 0;
    };

    // Reconstruct the trilinear sample in double precision from the actual
    // intermediate half-floats. CompareRay separately checks the physical
    // medium, so an error in depth selection cannot cancel an exposure error.
    inline std::array<double, 4> SampleVolume(const Readback& data, uint32 x, uint32 y)
    {
        // The four integrated texels end at 4, 16, 64 and 256 metres.
        // Their geometric means are exactly halfway in logarithmic depth.
        // Near-plane depth clamps to the first texel.
        constexpr double slices[]{0., 0., .5, 1., 1.5, 2., 2.5, 3.};
        const double sx = std::clamp((x + .5) / 8. - .5, 0., 2.);
        const double sy = std::clamp((y + .5) / 8. - .5, 0., 2.);
        const double sz = slices[x % 8u];
        const auto ix = static_cast<uint32>(sx);
        const auto iy = static_cast<uint32>(sy);
        const auto iz = static_cast<uint32>(sz);
        std::array<double, 4> result{};
        for (uint32 dz = 0; dz < 2; ++dz)
        for (uint32 dy = 0; dy < 2; ++dy)
        for (uint32 dx = 0; dx < 2; ++dx)
        {
            const double weight = (dx ? sx-ix : 1.-(sx-ix)) *
                                  (dy ? sy-iy : 1.-(sy-iy)) *
                                  (dz ? sz-iz : 1.-(sz-iz));
            if (!weight)
                continue;
            const Vec4 texel = data.At(1, ix+dx, iy+dy, iz+dz);
            for (int channel = 0; channel < 4; ++channel)
                result[channel] += weight * texel[channel];
        }
        return result;
    }

    inline void CompareComposite(const Case& test, const Readback& data, Measurements& measured)
    {
        ++measured.compositeCases;
        const double scale = test.exposure.values[0];
        uint32 badChannels = 0;
        uint32 badAlpha = 0;
        std::string firstMismatch;
        std::string stripe;
        for (uint32 y = 0; y < RVX_SCREEN; ++y)
        for (uint32 x = 0; x < RVX_SCREEN; ++x)
        {
            const Vec4 actual = data.Composite(x, y);
            const Vec4 scene = ScenePixel(x, y);
            const auto volume = SampleVolume(data, x, y);
            const double transmission = std::clamp(volume[3], 0., 1.);
            const float32 alpha = test.validExposure ? scene.a : 1.f;
            ++measured.compositePixels;
            if (test.constants.flags.z > .5f)
                ++measured.reverseDepthPixels;
            if (test.validExposure && scale != 1.)
                ++measured.nonUnitProducerPixels;
            if (!test.validExposure)
                ++measured.invalidPixels;
            if (actual.a != alpha)
                ++badAlpha;
            for (int c = 0; c < 3; ++c)
            {
                const double expected = test.validExposure
                    ? (std::max)(0.f, scene[c]) * transmission + (std::max)(0., volume[c]) * scale
                    : 0.;
                const double error = std::abs(actual[c] - expected);
                // Filtered texture arithmetic and the final FP16 store can
                // round. The defensive invalid-state output must be exact.
                const double tolerance = test.validExposure ? 2.e-4 + .002 * std::abs(expected) : 0.;
                if (!std::isfinite(error) || error > tolerance)
                {
                    if (firstMismatch.empty())
                        firstMismatch = std::to_string(x) + "," + std::to_string(y) + " channel " +
                            std::to_string(c) + " expected " + std::to_string(expected) +
                            " measured " + std::to_string(actual[c]);
                    ++badChannels;
                }
                measured.maxCompositeError = (std::max)(measured.maxCompositeError, error);
            }
            if (y == 11 && x >= 8 && x < 16)
            {
                if (!stripe.empty())
                    stripe += " ";
                stripe += std::to_string(actual.r) + "," + std::to_string(actual.g) + "," +
                          std::to_string(actual.b) + "," + std::to_string(actual.a);
            }
        }
        measured.alphaMismatches += badAlpha;
        measured.compositeMismatches += badChannels;
        EXPECT_EQ(badChannels, 0u) << firstMismatch;
        EXPECT_EQ(badAlpha, 0u) << "scene alpha or invalid-state sentinel changed";
        const std::string key = std::string("Froxel") + test.name;
        ::testing::Test::RecordProperty(key + "HDR", stripe);
        ::testing::Test::RecordProperty(key + "Scale", std::to_string(scale));
    }

    inline bool HasClusterLight(const ClusterProbe& probe, double depth)
    {
        if (!probe.enabled || probe.unavailable || depth <= 1. || depth >= probe.cameraFar)
            return true; // The unclustered path evaluates the full light list.

        // Independent physical interval lookup. No proportional slice remap
        // or shader logarithm. The central 8-pixel tile spans [8,16) on each
        // axis. Its centre pixel coordinate 12 belongs to [12,18), cell 2.
        constexpr std::array<double, 3> xyCuts{6., 12., 18.};
        const uint32 xy = static_cast<uint32>(std::upper_bound(xyCuts.begin(), xyCuts.end(), 12.) - xyCuts.begin());
        // The two camera ranges have successive split ratios 16 and 2.
        const std::array<double, 3> zCuts = probe.cameraFar == 65536.f
            ? std::array<double, 3>{16., 256., 4096.} : std::array<double, 3>{2., 4., 8.};
        const uint32 z = static_cast<uint32>(std::upper_bound(zCuts.begin(), zCuts.end(), depth) - zCuts.begin());
        const uint32 cell = xy + 4u*xy + 16u*z;
        return (probe.occupied & (uint64{1} << cell)) != 0;
    }

    inline void CompareRay(const Case& test, const Readback& data, uint32 x, Measurements& measured)
    {
        const double horizontal = (2.*x + 1.)/RVX_GRID - 1.;
        const double length = std::sqrt(1. + horizontal*horizontal);
        const double density = test.constants.scattering.x;
        const double g = test.constants.scattering.y;
        const auto& main = test.lights.mainLight;
        const double cosine = -(horizontal*main.direction.x + main.direction.z)/length;
        const double sun = main.intensity * Phase(cosine, g);
        std::array<double, 3> integral{};
        double transmittance = 1.;
        for (uint32 i = 0; i < RVX_SLICES; ++i)
        {
            SCOPED_TRACE("x=" + std::to_string(x) + " slice=" + std::to_string(i));
            const double nearDepth = static_cast<double>(1u << (2*i));
            const double centre = 2.*nearDepth;
            const double step = std::exp(-density * length * 3.*nearDepth);
            const double point = test.lights.numPointLights && HasClusterLight(test.probe, centre)
                ? LocalSource(test.point.position, test.point.intensity, test.point.range, centre, g, false) : 0.;
            const double spot = test.lights.numSpotLights
                ? LocalSource(test.spot.position, test.spot.intensity, test.spot.range, centre, g, true) : 0.;
            const Vec4 injected = data.At(0, x, 1, i);
            const Vec4 integrated = data.At(1, x, 1, i);
            std::array<double, 4> local{0., 0., 0., step};
            std::array<double, 4> accumulated{0., 0., 0., transmittance*step};
            for (int c = 0; c < 3; ++c)
            {
                const double incoming = test.sun[i]*sun*main.color[c] +
                    test.local[i]*(point*test.point.color[c] + spot*test.spot.color[c]);
                local[c] = incoming * (1.-step);
                integral[c] += transmittance * local[c];
                accumulated[c] = integral[c];
            }
            transmittance *= step;
            for (int c = 0; c < 4; ++c)
            {
                // RGBA16F is stored after each stage. Four rounded
                // transmittances feed integration. Shadow zero stays tight.
                EXPECT_NEAR(injected[c], local[c], 2.e-5 + .002*std::abs(local[c])) << "injection component " << c;
                EXPECT_NEAR(integrated[c], accumulated[c], 6.e-5 + .005*std::abs(accumulated[c]))
                    << "integration component " << c;
                measured.maxInjectionError = (std::max)(measured.maxInjectionError, std::abs(injected[c]-local[c]));
                measured.maxIntegrationError = (std::max)(measured.maxIntegrationError,
                                                          std::abs(integrated[c]-accumulated[c]));
                measured.testedComponents += 2;
            }
        }
    }

    inline std::vector<Case> Cases()
    {
        std::vector<Case> tests;
        Case medium("Uniform");
        medium.oblique = true;
        tests.push_back(medium);
        medium.name = "Vacuum";
        medium.constants.scattering.x = 0;
        tests.push_back(medium);
        medium.name = "ForwardPhase";
        medium.constants.scattering.x = .01f;
        medium.constants.scattering.y = .5f;
        tests.push_back(medium);
        medium.name = "BackwardPhase";
        medium.lights.mainLight.direction.z = 1;
        tests.push_back(medium);
        medium.name = "ReverseZ";
        medium.constants.flags.z = 1;
        medium.constants.inverse = InverseProjection(true);
        medium.constants.scattering.y = -.5f;
        tests.push_back(medium);

        Case sun("CSMNegativeIndex");
        sun.constants.flags.x = 1;
        // D32 layers alternate 1/4, 3/4, 1/4, 3/4. Receiver depth is
        // between 1/2 and 17/32. The surface-light index remains -1.
        sun.sun = {0, 1, 0, 1};
        tests.push_back(sun);
        auto c = sun;
        c.name = "CSMPositiveIndex";
        c.lights.mainLight.shadowMapIndex = 0;
        tests.push_back(c);
        c.name = "FlagDisabled";
        c.constants.flags.x = 0;
        c.sun = {1, 1, 1, 1};
        tests.push_back(c);

        c = sun;
        c.name = "CascadeMatrices";
        for (uint32 i = 0; i < RVX_SLICES; ++i)
            c.constants.projections[i] = ShadowProjection(i % 2 ? .875f : .125f);
        c.sun = {1, 0, 1, 0};
        tests.push_back(c);
        c.name = "PastLastSplit";
        c.constants.splits.w = 100;
        c.sun[3] = 1;
        tests.push_back(c);

        c = sun;
        c.name = "ForwardDistance";
        c.constants.splits.x = 2.25f;
        c.oblique = true; // x=2: forward depth 2, radial distance > 2.25.
        tests.push_back(c);
        c = sun;
        c.name = "SplitEquality";
        c.constants.splits.x = 2;
        tests.push_back(c);
        c.name = "BlendQuarter";
        c.constants.splits.x = 5;
        c.constants.params = Vec4(2, 0, 1, 0);
        c.sun = {.15625, 1, 1, 1}; // smoothstep(1,5,2)
        tests.push_back(c);

        c = sun;
        c.constants.params.x = 1;
        c.sun = {0, 1, 1, 1};
        c.name = "SingleDepthTexel";
        c.lights.mainLight.shadowMapIndex = 0;
        tests.push_back(c);
        c.name = "ClosedUpperUV";
        c.constants.projections[0][3][0] = 1;
        c.constants.projections[0][3][1] = -1;
        tests.push_back(c);
        // A zero returned by an out-of-bounds load would pass the dark
        // control above. The same last texel must also admit this receiver.
        c.name = "ClosedUpperUVLit";
        c.constants.projections[0][3][2] = .125f;
        c.sun[0] = 1;
        tests.push_back(c);
        c.name = "OutsideUV";
        c.constants.projections[0][3][2] = .5f;
        c.constants.projections[0][3][0] = 1.125f;
        c.sun[0] = 1;
        tests.push_back(c);
        c.name = "BehindLight";
        c.constants.projections[0] = ShadowProjection(-.5f);
        c.constants.projections[0][3][3] = -1;
        tests.push_back(c);
        c.name = "OutsideDepth";
        c.constants.projections[0] = ShadowProjection(1.25f);
        tests.push_back(c);
        c.name = "DepthBiasEquality";
        c.constants.projections[0] = ShadowProjection(.28125f - 2.f / 4096.f);
        c.constants.params.y = .03125f;
        tests.push_back(c);
        c.name = "BiasRemoved";
        c.constants.params.y = 0;
        c.sun[0] = 0;
        tests.push_back(c);

        c = sun;
        c.name = "NoCascades";
        c.constants.params.x = 0;
        c.sun = {1, 1, 1, 1};
        tests.push_back(c);
        c.name = "InvalidCount";
        c.constants.params.x = 5;
        tests.push_back(c);
        c.name = "UnorderedSplits";
        c.constants.params.x = 4;
        c.constants.splits.z = c.constants.splits.y;
        tests.push_back(c);
        c = sun;
        c.name = "ShortCSMArray";
        c.csmLayers = 2;
        c.sun = {1, 1, 1, 1};
        tests.push_back(c);
        c = sun;
        c.name = "ReverseZForwardCSM";
        c.constants.flags.z = 1;
        c.constants.inverse = InverseProjection(true);
        tests.push_back(c);

        Case point("PointFaces");
        point.lights.mainLight.intensity = 0;
        point.lights.numPointLights = 1;
        point.point.shadowMapIndex = 1;
        point.constants.flags.y = 1;
        // At z=2 and z=8 the light at z=6 selects -Z (page 6,
        // occluded) and +Z (page 5, visible). Page 1 alone would be lit.
        point.local = {0, 1, 1, 1};
        tests.push_back(point);
        c = point;
        c.name = "PointNegativeY";
        c.point.position = Vec3(0, 4, 2);
        tests.push_back(c);
        c.name = "PointTieXBeforeZ";
        c.point.position = Vec3(4, 0, -2);
        tests.push_back(c);
        c = point;
        c.name = "PointFaceMatrix";
        c.lights.localShadowViewProjections[6] = ShadowProjection(.125f);
        c.local[0] = 1;
        tests.push_back(c);
        c = point;
        c.name = "PointNoShadow";
        c.point.shadowMapIndex = -1;
        c.local[0] = 1;
        c.constants.scattering.y = .5f;
        tests.push_back(c);
        c.name = "PointDisabled";
        c.point.shadowMapIndex = 1;
        c.constants.flags.y = 0;
        tests.push_back(c);
        c.name = "PointIncomplete";
        c.constants.flags.y = 1;
        c.point.shadowMapIndex = 3;
        tests.push_back(c);
        c.name = "PointPhysicalBounds";
        c.lights.localShadowPageCount = 9;
        c.point.shadowMapIndex = 1;
        tests.push_back(c);
        c.name = "CoincidentPoint";
        c.point.shadowMapIndex = -1;
        c.point.position.z = 2;
        c.point.range = 6; // The second sample lies exactly at the far edge.
        tests.push_back(c);

        Case spot("SpotOccluded");
        spot.lights.mainLight.intensity = 0;
        spot.lights.numSpotLights = 1;
        spot.spot.shadowMapIndex = 0;
        spot.constants.flags.y = 1;
        spot.local = {0, 1, 1, 1};
        tests.push_back(spot);
        spot.name = "SpotBias";
        spot.lights.localShadowDepthBias = .3f;
        spot.local[0] = 1;
        tests.push_back(spot);
        spot.name = "SpotNoShadow";
        spot.spot.shadowMapIndex = -1;
        spot.constants.scattering.y = .5f;
        tests.push_back(spot);
        Case combined("CombinedLights");
        combined.lights.mainLight.color = Vec3(1, 0, 0);
        combined.lights.numPointLights = combined.lights.numSpotLights = 1;
        combined.constants.scattering.y = .25f;
        // Two packed cluster entries exercise independent green/blue phase
        // terms alongside the red directional source in a single dispatch.
        combined.point.position = Vec3(0, 0, 1);
        tests.push_back(combined);

        // The fog grid remains 3x3x4, ending at 256 m. The point light
        // covers only the 32 m centre on the central ray. Its correct 4x4x4
        // cluster is (2,2,1) = 26; edge-based and proportional indexing
        // gives (1,1,2) = 37. Supply complementary masks per axis so
        // fixing only XY or only Z cannot accidentally satisfy the suite.
        const auto probe = [&](const char* label, uint64 occupied, float32 cameraFar = 65536.f,
                               bool unavailable = false)
        {
            Case sample(label);
            sample.probe = {true, occupied, cameraFar, unavailable};
            sample.constants.inverse[2][3] = 1.f / cameraFar - 1.f;
            sample.lights.mainLight.intensity = 0;
            sample.lights.numPointLights = 1;
            sample.point.position = Vec3(0, 0, 36);
            sample.point.range = 12.f;
            tests.push_back(sample);
        };
        // Repeated X columns, repeated Y rows, and contiguous Z slabs.
        probe("ClusterXLight", 0x4444444444444444ull);
        probe("ClusterXDark",  0x2222222222222222ull);
        probe("ClusterYLight", 0x0f000f000f000f00ull);
        probe("ClusterYDark",  0x00f000f000f000f0ull);
        probe("ClusterZLight", 0x00000000ffff0000ull);
        probe("ClusterZDark",  0x0000ffff00000000ull);
        probe("ClusterXYZLight", uint64{1} << 26u);
        probe("ClusterXYZDark",  uint64{1} << 37u);
        // A valid empty cell suppresses the light. An unavailable grid or
        // a receiver beyond the camera frustum must use the linear fallback.
        probe("ClusterEmpty", 0);
        probe("ClusterUnavailable", 0, 65536.f, true);
        probe("ClusterPastCamera", 0, 16.f);
        probe("ClusterIndexOne", uint64{1} << 26u);
        tests.back().probe.pointIndex = 1;
        tests.back().lights.numPointLights = 2;

        const auto compose = [&](const char* label, float32 scale) -> Case&
        {
            auto& sample = tests.emplace_back(label);
            sample.compose = true;
            sample.oblique = true;
            sample.exposure.values[0] = scale;
            const float32 ev = -std::log2(1.2f * scale);
            sample.exposure.values[3] = ev;
            sample.exposure.targetAndNonce[0] = std::bit_cast<uint32>(ev);
            return sample;
        };
        compose("ProducerUnit", 1.f);
        compose("ProducerBright", 2.5f);
        auto& alternative = compose("ProducerOtherHistory", 2.5f);
        alternative.exposure.values[1] = 4.f;
        alternative.exposure.values[2] = .125f;
        auto& dim = compose("ProducerReverseZ", .25f);
        dim.constants.inverse = InverseProjection(true);
        dim.constants.flags.z = 1;
        compose("ProducerVacuum", 4.f).constants.scattering.x = 0;
        compose("ProducerTransmission", 4.f).lights.mainLight.intensity = 0;
        // Each control corrupts a single validated field while the others
        // remain plausible. No unit-exposure substitution is allowed.
        const auto invalid = [&](const char* label) -> Exposure&
        {
            auto& sample = compose(label, 2.5f);
            sample.validExposure = false;
            return sample.exposure;
        };
        invalid("InvalidProducer").values[0] = 0;
        invalid("InvalidHistory").values[2] = 0;
        invalid("InvalidMode").meta[2] = 2;
        invalid("InvalidFlag").meta[3] = 0;
        invalid("InvalidTarget").targetAndNonce[0] = std::bit_cast<uint32>(32.f);
        return tests;
    }
}

inline void RunFroxelGeneratedClusterCoordinateReference(
    IRHIDevice& device, RHIDescriptorSetLayout* layout, RHIPipeline* inject,
    RHIPipeline* integrate, RHIPipeline* composite)
{
    using namespace FroxelReference;

    ClusteringConfig grid;
    grid.clusterCountX = grid.clusterCountY = grid.clusterCountZ = 4;
    grid.nearPlane = 1.f;
    grid.farPlane = 256.f;
    grid.maxLightsPerCluster = 1;
    ClusteredLighting clusters;
    ASSERT_TRUE(clusters.Initialize(&device, grid)) << clusters.GetLastError();

    // Reflect only the view-space Z axis of the native fixture projection.
    // The production CPU cluster builder uses a right-handed -Z camera.
    Mat4 rightHanded(1.f);
    rightHanded[2][2] = -1.f;
    ClusteredLightingView view;
    view.inverseProjectionMatrix = rightHanded * InverseProjection(false);
    view.projectionMatrix = inverse(view.inverseProjectionMatrix);
    view.nearPlane = grid.nearPlane;
    view.farPlane = grid.farPlane;
    view.screenWidth = view.screenHeight = RVX_SCREEN;

    for (const bool top : {true, false})
    {
        Case test(top ? "CPUClusterTop" : "CPUClusterBottom");
        SCOPED_TRACE(test.name);
        test.constants.inverse = view.inverseProjectionMatrix;
        test.constants.forwardFar.z = -1.f;
        test.lights.mainLight.intensity = 0.f;

        // At z=-32 the two froxel centers are (0,+/-64/3,-32).
        // Place the point one metre behind just one center. At this depth
        // the correct and mirrored clusters have disjoint Y bounds even
        // after AABB expansion through the entire logarithmic Z slice.
        LightManager lights;
        const float32 y = top ? 64.f / 3.f : -64.f / 3.f;
        lights.AddPointLight(Vec3(0.f, y, -33.f), Vec3(0.f, 1.f, 0.f), 256.f, 4.f);
        ASSERT_EQ(lights.GetPointLights().size(), 1u);
        test.point = lights.GetPointLights().front();
        test.lights.numPointLights = 1;

        ASSERT_TRUE(clusters.BeginFrame(view)) << clusters.GetLastError();
        ASSERT_TRUE(clusters.AssignLights(lights)) << clusters.GetLastError();
        ASSERT_TRUE(clusters.UploadFrameData()) << clusters.GetLastError();
        ClusteredLighting::UploadedData uploaded;
        ASSERT_TRUE(clusters.TryGetUploadedData(uploaded));
        ASSERT_EQ(uploaded.clusters.size(), 64u);
        // CPU row zero covers the top screen quarter. Its center v=0.125
        // projects to NDC Y=+0.75. The top froxel center v=1/6 is in this
        // quarter, and the bottom froxel center v=5/6 is in row three.
        const uint32 correct = top ? 34u : 46u;
        const uint32 mirrored = top ? 46u : 34u;
        const auto& litCell = uploaded.clusters[correct];
        const auto& otherCell = uploaded.clusters[mirrored];
        ASSERT_EQ(litCell.count, 1u);
        ASSERT_EQ(litCell.pointCount, 1u);
        ASSERT_LT(litCell.offset, uploaded.indices.size());
        ASSERT_EQ(uploaded.indices[litCell.offset].lightType, 0u);
        ASSERT_EQ(uploaded.indices[litCell.offset].lightIndex, 0u);
        ASSERT_EQ(otherCell.count, 0u);

        Readback data;
        ASSERT_NO_FATAL_FAILURE(
            Dispatch(device, layout, inject, integrate, composite, test, data, &clusters));
        const uint32 litRow = top ? 0u : 2u;
        const uint32 darkRow = top ? 2u : 0u;
        const Vec4 lit = data.At(0, 1, litRow, 2);
        const Vec4 dark = data.At(0, 1, darkRow, 2);
        const Vec4 middle = data.At(0, 1, 1, 2);
        const Vec4 accumulated = data.At(1, 1, litRow, 2);

        // Independent calculation. In this fixture the ray extends sqrt(13)/3
        // metres per metre of forward depth. At one metre, spherical point
        // falloff is (1 - (1/4)^2)^2 and the isotropic phase is 1/(4*pi).
        const double ray = std::sqrt(13.) / 3.;
        const double radiance = 256. * (15. / 16.) * (15. / 16.) / RVX_FOUR_PI;
        const double injected = radiance * (1. - std::exp(-.01 * ray * 48.));
        const double integrated = injected * std::exp(-.01 * ray * 15.);
        EXPECT_NEAR(lit.g, injected, .02);
        EXPECT_NEAR(accumulated.g, integrated, .03);
        EXPECT_EQ(lit.r, 0.f);
        EXPECT_EQ(lit.b, 0.f);
        EXPECT_EQ(dark.g, 0.f);
        // The middle sample lies outside either point light's radius.
        // The conservative CPU AABB may still include it in its light list.
        EXPECT_EQ(middle.g, 0.f);
        EXPECT_NEAR(dark.a, std::exp(-.01 * ray * 48.), .001);

        const std::string key = std::string("Froxel") + test.name;
        ::testing::Test::RecordProperty(key + "Cell", std::to_string(correct));
        ::testing::Test::RecordProperty(key + "Lit32m", std::to_string(lit.g));
        ::testing::Test::RecordProperty(key + "Mirrored32m", std::to_string(dark.g));
        ::testing::Test::RecordProperty(key + "Middle32m", std::to_string(middle.g));
    }
    ::testing::Test::RecordProperty("FroxelGeneratedClusterCoordinateCases", 2);
}

inline void RunFroxelTranslatedCameraReference(
    IRHIDevice& device, RHIDescriptorSetLayout* layout, RHIPipeline* inject,
    RHIPipeline* integrate, RHIPipeline* composite, bool reverseZ)
{
    using namespace FroxelReference;

    // Keep the fog grid at 256 m. Only the camera projection has a 65536 m
    // far plane, so the third slice still samples 32 m and spans 16..64 m.
    const auto inverseAtFar = [reverseZ](float32 distance)
    {
        Mat4 m = InverseProjection(reverseZ);
        m[2][3] = reverseZ ? 1.f - 1.f / distance : 1.f / distance - 1.f;
        m[3][3] = reverseZ ? 1.f / distance : 1.f;
        return m;
    };
    Mat4 inverseProjection = inverseAtFar(65536.f);
    const std::string prefix = reverseZ ? "FroxelReverse" : "Froxel";
    const double expected = LocalSource(Vec3(0, 0, 33), 256., 2., 32., 0., false) *
        (1. - std::exp(-.01 * 48.));
    float32 origin = 0.f;
    for (const float32 x : {0.f, 128.f})
    {
        Case test(x == 0.f ? "Far65536Origin" : "Far65536Translated");
        SCOPED_TRACE(prefix + test.name);
        test.constants.flags.z = reverseZ ? 1.f : 0.f;
        test.constants.inverse = translate(Mat4(1.f), Vec3(x, 0, 0)) * inverseProjection;
        test.constants.cameraNear.x = x;
        test.lights.mainLight.intensity = 0.f;
        test.lights.numPointLights = 1;
        test.point.position = Vec3(x, 0, 33);
        test.point.range = 2.f;
        test.probe = {true, 0, 65536.f, true}; // Isolate reconstruction with the linear light loop.
        Readback data;
        ASSERT_NO_FATAL_FAILURE(Dispatch(device, layout, inject, integrate, composite, test, data));
        const Vec4 center = data.At(0, 1, 1, 2);
        ::testing::Test::RecordProperty(prefix + test.name + "Green32m",
                                       std::to_string(center.g));
        EXPECT_NEAR(center.g, expected, .02);
        EXPECT_NEAR(data.At(1, 1, 1, 2).g, expected * std::exp(-.01 * 15.), .03);
        EXPECT_EQ(center.r, 0.f);
        EXPECT_EQ(center.b, 0.f);
        if (x == 0.f)
            origin = center.g;
        else
            EXPECT_EQ(center.g, origin);
    }
    // Exercise a production-generated light list as well. The 4096 m
    // projection remains inside ClusteredLighting's finite-w contract.
    ClusteringConfig grid;
    grid.clusterCountX = grid.clusterCountY = grid.clusterCountZ = 4;
    grid.nearPlane = 1.f;
    grid.farPlane = 4096.f;
    grid.maxLightsPerCluster = 1;
    ClusteredLighting clusters;
    ASSERT_TRUE(clusters.Initialize(&device, grid)) << clusters.GetLastError();
    Mat4 reflectZ(1.f);
    reflectZ[2][2] = -1.f;
    inverseProjection = inverseAtFar(grid.farPlane);
    ClusteredLightingView view;
    view.inverseProjectionMatrix = reflectZ * inverseProjection;
    view.projectionMatrix = inverse(view.inverseProjectionMatrix);
    view.reverseZ = reverseZ;
    view.nearPlane = grid.nearPlane;
    view.farPlane = grid.farPlane;
    view.screenWidth = view.screenHeight = RVX_SCREEN;
    for (const float32 x : {0.f, 128.f})
    {
        Case test(x == 0.f ? "Far4096Origin" : "Far4096Translated");
        SCOPED_TRACE(prefix + test.name);
        test.constants.flags.z = reverseZ ? 1.f : 0.f;
        view.viewMatrix = translate(Mat4(1.f), Vec3(-x, 0, 0));
        test.constants.inverse = translate(Mat4(1.f), Vec3(x, 0, 0)) * view.inverseProjectionMatrix;
        test.constants.forwardFar.z = -1.f;
        test.constants.cameraNear.x = x;
        test.lights.mainLight.intensity = 0.f;
        test.lights.numPointLights = 1;
        LightManager lights;
        lights.AddPointLight(Vec3(x, 0, -33.f), Vec3(0, 1, 0), 256.f, 2.f);
        ASSERT_EQ(lights.GetPointLights().size(), 1u);
        test.point = lights.GetPointLights().front();
        ASSERT_TRUE(clusters.BeginFrame(view)) << clusters.GetLastError();
        ASSERT_TRUE(clusters.AssignLights(lights)) << clusters.GetLastError();
        ASSERT_TRUE(clusters.UploadFrameData()) << clusters.GetLastError();
        ClusteredLighting::UploadedData uploaded;
        ASSERT_TRUE(clusters.TryGetUploadedData(uploaded));
        ASSERT_EQ(uploaded.clusters.size(), 64u);
        // Screen center (2,2), z slice [8,64) at 32 m.
        const auto& cell = uploaded.clusters[26];
        ASSERT_EQ(cell.count, 1u);
        ASSERT_EQ(cell.pointCount, 1u);
        ASSERT_LT(cell.offset, uploaded.indices.size());
        ASSERT_EQ(uploaded.indices[cell.offset].lightIndex, 0u);
        Readback data;
        ASSERT_NO_FATAL_FAILURE(Dispatch(device, layout, inject, integrate, composite, test, data, &clusters));
        const Vec4 center = data.At(0, 1, 1, 2);
        const std::string key = prefix + test.name;
        ::testing::Test::RecordProperty(key + "Cell26Count", std::to_string(cell.count));
        ::testing::Test::RecordProperty(key + "Green32m", std::to_string(center.g));
        EXPECT_NEAR(center.g, expected, .02);
        EXPECT_EQ(center.g, origin);
        EXPECT_NEAR(data.At(1, 1, 1, 2).g, expected * std::exp(-.01 * 15.), .03);
    }

}

inline void RunFroxelJitteredClusterReference(
    IRHIDevice& device, RHIDescriptorSetLayout* layout, RHIPipeline* inject,
    RHIPipeline* integrate, RHIPipeline* composite)
{
    using namespace FroxelReference;

    ClusteringConfig grid;
    grid.clusterCountX = grid.clusterCountY = grid.clusterCountZ = 4;
    grid.nearPlane = 1.f;
    grid.farPlane = 256.f;
    grid.maxLightsPerCluster = 1;
    ClusteredLighting clusters;
    ASSERT_TRUE(clusters.Initialize(&device, grid)) << clusters.GetLastError();
    Mat4 rightHanded(1.f);
    rightHanded[2][2] = -1.f;
    ClusteredLightingView view;
    view.inverseProjectionMatrix = rightHanded * InverseProjection(false);
    view.projectionMatrix = inverse(view.inverseProjectionMatrix);
    view.nearPlane = grid.nearPlane;
    view.farPlane = grid.farPlane;
    view.screenWidth = view.screenHeight = RVX_SCREEN;

    // The center is always in screen cell (2,2), depth slice 2. Solve for
    // the world point independently of the shader and matrix inversion:
    // clip.xy = world.xy - 32 * 2 * pixelOffset / 24 = 0 at z = -32.
    constexpr uint32 cell = 2 + 2 * 4 + 2 * 16;
    for (const uint32 phase : {3u, 4u})
    {
        Case test(phase == 3 ? "JitterPhase3" : "JitterPhase4");
        SCOPED_TRACE(test.name);
        const std::string key = std::string("Froxel") + test.name;
        const auto jitter = MakeRenderTemporalJitterForPhase(phase, {RVX_SCREEN, RVX_SCREEN});
        ASSERT_TRUE(IsValidRenderTemporalJitter(jitter));
        test.constants.inverse = inverse(ApplyRenderTemporalJitter(view.projectionMatrix, jitter));
        test.constants.forwardFar.z = -1.f;
        test.lights.mainLight.intensity = 0.f;
        test.lights.numPointLights = 1;
        // Halton samples 4 and 5 move the center beyond the unexpanded
        // cell's left edge (x < 0) and upper edge (y > 0), respectively.
        const Vec2 pixel = phase == 3 ? Vec2(-3.f / 8.f, -1.f / 18.f) : Vec2(1.f / 8.f, 5.f / 18.f);
        const Vec2 xy = pixel * (64.f / RVX_SCREEN);
        EXPECT_GT(phase == 3 ? -xy.x : xy.y, .5f);
        LightManager lights;
        lights.AddPointLight(Vec3(xy, -32.25f), Vec3(0, 1, 0), 16.f, .5f);
        ASSERT_EQ(lights.GetPointLights().size(), 1u);
        test.point = lights.GetPointLights().front();

        // The light is 0.25 m away at half range. Check the linear route
        // analytically before using it as the reference for the GPU list.
        const double ray = std::sqrt(1. + (xy.x * xy.x + xy.y * xy.y) / (32. * 32.));
        const double injected = (16. * .75 * .75 / (.25 * .25 * RVX_FOUR_PI)) *
            (1. - std::exp(-.01 * ray * 48.));
        test.probe = {true, 0, 256.f, true};
        Readback linear;
        ASSERT_NO_FATAL_FAILURE(Dispatch(device, layout, inject, integrate, composite, test, linear));
        const float32 reference = linear.At(0, 1, 1, 2).g;
        ::testing::Test::RecordProperty(key + "Cell", std::to_string(cell));
        ::testing::Test::RecordProperty(key + "Linear32m", std::to_string(reference));
        EXPECT_NEAR(reference, injected, .02);
        EXPECT_NEAR(linear.At(1, 1, 1, 2).g, injected * std::exp(-.01 * ray * 15.), .03);

        // Keep the CPU projection unjittered in both runs. Only the bounds
        // policy changes. Reusing the builder also tests bounds invalidation.
        test.probe = {};
        for (const bool cover : {false, true})
        {
            const std::string mode = key + (cover ? "Covered" : "Narrow");
            SCOPED_TRACE(mode);
            view.coverTemporalJitter = cover;
            ASSERT_TRUE(clusters.BeginFrame(view)) << clusters.GetLastError();
            ASSERT_TRUE(clusters.AssignLights(lights)) << clusters.GetLastError();
            ASSERT_TRUE(clusters.UploadFrameData()) << clusters.GetLastError();
            ClusteredLighting::UploadedData uploaded;
            ASSERT_TRUE(clusters.TryGetUploadedData(uploaded));
            ASSERT_EQ(uploaded.clusters.size(), 64u);
            const auto& entry = uploaded.clusters[cell];
            ::testing::Test::RecordProperty(mode + "Count", std::to_string(entry.count));
            EXPECT_EQ(entry.count, cover ? 1u : 0u);
            EXPECT_EQ(entry.pointCount, entry.count);
            EXPECT_EQ(entry.spotCount, 0u);
            if (entry.count)
            {
                ASSERT_LT(entry.offset, uploaded.indices.size());
                EXPECT_EQ(uploaded.indices[entry.offset].lightType, 0u);
                EXPECT_EQ(uploaded.indices[entry.offset].lightIndex, 0u);
            }
            Readback data;
            ASSERT_NO_FATAL_FAILURE(Dispatch(device, layout, inject, integrate, composite, test, data, &clusters));
            const Vec4 center = data.At(0, 1, 1, 2);
            ::testing::Test::RecordProperty(mode + "32m", std::to_string(center.g));
            EXPECT_EQ(center.g, cover ? reference : 0.f);
            EXPECT_EQ(center.r, 0.f);
            EXPECT_EQ(center.b, 0.f);
            EXPECT_EQ(data.At(1, 1, 1, 2).g, cover ? linear.At(1, 1, 1, 2).g : 0.f);
            if (!cover)
                continue;
            float32 sideMax = 0.f;
            for (uint32 y = 0; y < RVX_GRID; ++y)
                for (uint32 x = 0; x < RVX_GRID; ++x)
                {
                    if (x == 1 && y == 1)
                        continue;
                    const Vec4 side = data.At(0, x, y, 2);
                    EXPECT_EQ(side.r, 0.f);
                    EXPECT_EQ(side.g, 0.f);
                    EXPECT_EQ(side.b, 0.f);
                    EXPECT_EQ(linear.At(0, x, y, 2).g, 0.f);
                    sideMax = (std::max)(sideMax, std::abs(side.g));
                }
            ::testing::Test::RecordProperty(key + "SideMax32m", std::to_string(sideMax));
        }
    }
}

inline void RunFroxelLightingReference(RHIBackendType backend)
{
    using namespace FroxelReference;
    RHIDeviceDesc desc;
    auto device = CreateNativeValidationDevice(backend, desc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, backend);
    ASSERT_EQ(device->GetBackendType(), backend);
    ASSERT_TRUE(device->GetCapabilities().supportsComputePipeline);
    const auto root = std::filesystem::path(__FILE__).parent_path().parent_path().parent_path() /
        "Source/Runtime/Render/Shaders";
    auto provider = CreateDevelopmentShaderProgramProviderFactory(root)();
    ASSERT_TRUE(provider);
    PipelineCache cache(*provider);
    ASSERT_TRUE(cache.Initialize(device.get(), root.string())) << cache.GetLastError();
    auto* injection = cache.GetFroxelVolumetricInjectionPipeline();
    auto* integration = cache.GetFroxelVolumetricIntegrationPipeline();
    auto* composite = cache.GetFroxelVolumetricCompositePipeline();
    auto* layout = cache.GetFroxelVolumetricSetLayout();
    ASSERT_TRUE(injection && integration && composite && layout) << cache.GetLastError();
    ::testing::Test::RecordProperty("Adapter", device->GetCapabilities().adapterName);
    ::testing::Test::RecordProperty("Driver", device->GetCapabilities().driverVersion);
    ::testing::Test::RecordProperty("FroxelConstantBytes", static_cast<int>(sizeof(Constants)));
    const auto tests = Cases();
    Measurements measured;
    uint32 clusterCases = 0;
    for (const auto& test : tests)
    {
        SCOPED_TRACE(test.name);
        Readback data;
        ASSERT_NO_FATAL_FAILURE(Dispatch(*device, layout, injection, integration, composite, test, data));
        CompareRay(test, data, 1, measured);
        if (test.oblique)
            CompareRay(test, data, 2, measured);
        if (test.compose)
            CompareComposite(test, data, measured);
        if (test.probe.enabled)
        {
            ++clusterCases;
            const auto green = data.At(0, 1, 1, 2).g;
            const bool lit = HasClusterLight(test.probe, 32.);
            // Check nontrivial signal and exact absence independently from
            // the numerical injected and integrated reference above.
            if (lit)
                EXPECT_GT(green, .1f);
            else
                EXPECT_EQ(green, 0.f);
            ::testing::Test::RecordProperty(std::string("Froxel") + test.name + "Green32m", std::to_string(green));
            if (test.probe.pointIndex == 1)
            {
                const auto red = data.At(0, 1, 1, 2).r;
                EXPECT_EQ(red, 0.f);
                ::testing::Test::RecordProperty("FroxelClusterIndexOneRed32m", std::to_string(red));
            }
        }
        // Each channel tuple comes from the mapped native RGBA16F texture.
        // Keep failed-control observations in the same XML as passing samples.
        std::string values;
        for (uint32 z = 0; z < RVX_SLICES; ++z)
        {
            const Vec4 v = data.At(0, 1, 1, z);
            const Vec4 t = data.At(1, 1, 1, z);
            if (z)
                values += " ";
            values += std::to_string(v.r) + "," + std::to_string(v.g) + "," + std::to_string(v.b) + "," +
                      std::to_string(v.a) + "/" + std::to_string(t.r) + "," + std::to_string(t.g) + "," +
                      std::to_string(t.b) + "," + std::to_string(t.a);
        }
        ::testing::Test::RecordProperty(std::string("Froxel") + test.name, values);
    }
    ::testing::Test::RecordProperty("FroxelCases", std::to_string(tests.size()));
    ::testing::Test::RecordProperty("FroxelClusterCases", std::to_string(clusterCases));
    EXPECT_EQ(clusterCases, 12u);
    EXPECT_EQ(tests.size(), 62u);
    ASSERT_NO_FATAL_FAILURE(RunFroxelGeneratedClusterCoordinateReference(
        *device, layout, injection, integration, composite));
    for (const bool reverseZ : {false, true})
    {
        ASSERT_NO_FATAL_FAILURE(RunFroxelTranslatedCameraReference(
            *device, layout, injection, integration, composite, reverseZ));
    }
    ASSERT_NO_FATAL_FAILURE(RunFroxelJitteredClusterReference(
        *device, layout, injection, integration, composite));
    EXPECT_EQ(measured.compositeCases, 11u);
    EXPECT_EQ(measured.compositePixels, 11u * RVX_SCREEN * RVX_SCREEN);
    EXPECT_EQ(measured.invalidPixels, 5u * RVX_SCREEN * RVX_SCREEN);
    EXPECT_EQ(measured.nonUnitProducerPixels, 5u * RVX_SCREEN * RVX_SCREEN);
    EXPECT_EQ(measured.reverseDepthPixels, RVX_SCREEN * RVX_SCREEN);
    ::testing::Test::RecordProperty("FroxelExposureBytes", static_cast<int>(sizeof(Exposure)));
    ::testing::Test::RecordProperty("FroxelCompositeCases", std::to_string(measured.compositeCases));
    ::testing::Test::RecordProperty("FroxelCompositePixels", std::to_string(measured.compositePixels));
    ::testing::Test::RecordProperty("FroxelNonUnitProducerPixels", std::to_string(measured.nonUnitProducerPixels));
    ::testing::Test::RecordProperty("FroxelReverseDepthPixels", std::to_string(measured.reverseDepthPixels));
    ::testing::Test::RecordProperty("FroxelInvalidStatePixels", std::to_string(measured.invalidPixels));
    ::testing::Test::RecordProperty("FroxelAlphaMismatches", std::to_string(measured.alphaMismatches));
    ::testing::Test::RecordProperty("FroxelCompositeRGBMismatches", std::to_string(measured.compositeMismatches));
    ::testing::Test::RecordProperty("FroxelMaxCompositeError", std::to_string(measured.maxCompositeError));
    ::testing::Test::RecordProperty("FroxelTestedComponents", std::to_string(measured.testedComponents));
    ::testing::Test::RecordProperty("FroxelMaxInjectionError", std::to_string(measured.maxInjectionError));
    ::testing::Test::RecordProperty("FroxelMaxIntegrationError", std::to_string(measured.maxIntegrationError));
    const auto diagnostics = device->GetNativeValidationDiagnostics();
    EXPECT_TRUE(diagnostics.available && diagnostics.enabled && diagnostics.readComplete);
    EXPECT_EQ(diagnostics.warningCount, 0u);
    EXPECT_EQ(diagnostics.errorCount, 0u);
    EXPECT_EQ(diagnostics.corruptionCount, 0u);
}
}
