#include "Common/DeterministicShaderProgramProvider.h"
#include "Common/RenderGraphValidationAccess.h"
#include "Core/Log.h"
#include "Render/Features/RenderFeatureGraphBuilder.h"
#include "Render/GPUDriven/GPUCulling.h"
#include "Render/Lighting/ClusteredLighting.h"
#include "Render/Lighting/LightManager.h"
#include "Render/Lighting/LocalShadowAtlas.h"
#include "Render/Material/MaterialGPUData.h"
#include "Render/Passes/DeferredLightingPass.h"
#include "Render/Passes/RenderPassRecordContext.h"
#include "Render/PipelineCache.h"
#include "Render/Pipelines/DeferredLightingPipelines.h"
#include "Render/Pipelines/PipelineStateStore.h"
#include "Render/Pipelines/PostProcessPipelines.h"
#include "Render/Pipelines/RasterPipelines.h"
#include "Render/Pipelines/RayTracingPipelines.h"
#include "Render/Pipelines/RenderShaderProgramLoader.h"
#include "Render/Pipelines/ToneBloomPipelines.h"
#include "Render/PostProcess/Exposure.h"
#include "Render/RayTracing/SceneGIRequirements.h"
#include "Render/Renderer/RenderScene.h"
#include "Render/Renderer/SceneRendererTypes.h"
#include "Render/Renderer/ViewData.h"
#include "RenderContracts/RenderMaterial.h"
#include "Renderer/LightingFrameOwner.h"
#include "Resources/RenderRetirementQueue.h"
#include "Resources/RenderSubmissionTracker.h"
#include "RHI/RHI.h"
#include "ShaderContracts/ShaderArtifact.h"
#include "Tools/ShaderProgramCatalog.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <limits>
#include <memory>
#include <set>
#include <sstream>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace RVX
{
    class SceneRendererTestAccess final
    {
    public:
        static void SetLightingPlan(LightingFrameOwner& owner, LightingFramePlan plan)
        {
            owner.ClearLightingPlan();
            owner.m_lightingFramePlan =
                std::make_shared<const LightingFramePlan>(std::move(plan));
        }
    };
}

namespace
{
    namespace fs = std::filesystem;

    static_assert(static_cast<RVX::uint8>(RVX::MaterialBlendMode::Opaque) == 0u);
    static_assert(static_cast<RVX::uint8>(RVX::MaterialBlendMode::Masked) == 1u);
    static_assert(static_cast<RVX::uint8>(RVX::MaterialBlendMode::AlphaBlend) == 2u);
    static_assert(static_cast<RVX::uint8>(RVX::MaterialBlendMode::Premultiplied) == 3u);
    static_assert(static_cast<RVX::uint8>(RVX::MaterialBlendMode::Additive) == 4u);

    class PipelineCacheValidationFixture : public ::testing::Test
    {
    protected:
        static void SetUpTestSuite()
        {
            RVX::Log::Initialize();
        }

        static void TearDownTestSuite()
        {
            RVX::Log::Shutdown();
        }
    };

    fs::path FindShaderDirectory()
    {
        fs::path cursor = fs::current_path();
        for (uint32_t i = 0; i < 8; ++i)
        {
            fs::path candidate =
                cursor / "Source" / "Runtime" / "Render" / "Shaders";
            if (fs::exists(candidate / "DefaultLit.hlsl"))
            {
                return candidate;
            }

            if (!cursor.has_parent_path() || cursor == cursor.parent_path())
            {
                break;
            }
            cursor = cursor.parent_path();
        }

        return {};
    }

    class TempDirectory
    {
    public:
        explicit TempDirectory(const char* prefix)
        {
            const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
            m_path = fs::temp_directory_path() / (std::string(prefix) + "_" + std::to_string(ticks));
            fs::create_directories(m_path);
        }

        ~TempDirectory()
        {
            std::error_code ec;
            fs::remove_all(m_path, ec);
        }

        const fs::path& Path() const { return m_path; }

    private:
        fs::path m_path;
    };

    class PipelineCacheForValidation final : public RVX::PipelineCache
    {
    public:
        PipelineCacheForValidation()
            : RVX::PipelineCache(
                  RVX::Tests::GetDeterministicShaderProgramProvider())
        {
        }

        explicit PipelineCacheForValidation(
            RVX::IShaderProgramProvider& provider)
            : RVX::PipelineCache(provider)
        {
        }
    };

    class FakeBuffer final : public RVX::RHIBuffer
    {
    public:
        explicit FakeBuffer(const RVX::RHIBufferDesc& desc,
                            int* destructionCount = nullptr)
            : m_desc(desc)
            , m_storage(static_cast<size_t>(desc.size))
            , m_destructionCount(destructionCount)
        {
        }

        ~FakeBuffer() override
        {
            if (m_destructionCount != nullptr)
            {
                ++*m_destructionCount;
            }
        }

        RVX::uint64 GetSize() const override { return m_desc.size; }
        RVX::RHIBufferUsage GetUsage() const override { return m_desc.usage; }
        RVX::RHIMemoryType GetMemoryType() const override { return m_desc.memoryType; }
        RVX::uint32 GetStride() const override { return m_desc.stride; }
        void* Map() override { return m_storage.data(); }
        void Unmap() override {}
        bool CommitMappedWrite() override
        {
            Unmap();
            return !rejectCommit;
        }
        bool rejectCommit = false;
        const std::vector<RVX::uint8>& GetStorage() const { return m_storage; }

    private:
        RVX::RHIBufferDesc m_desc;
        std::vector<RVX::uint8> m_storage;
        int* m_destructionCount = nullptr;
    };

    class FakeTexture final : public RVX::RHITexture
    {
    public:
        explicit FakeTexture(const RVX::RHITextureDesc& desc)
            : m_desc(desc)
        {
        }

        RVX::uint32 GetWidth() const override { return m_desc.width; }
        RVX::uint32 GetHeight() const override { return m_desc.height; }
        RVX::uint32 GetDepth() const override { return m_desc.depth; }
        RVX::uint32 GetMipLevels() const override { return m_desc.mipLevels; }
        RVX::uint32 GetArraySize() const override { return m_desc.arraySize; }
        RVX::RHIFormat GetFormat() const override { return m_desc.format; }
        RVX::RHITextureUsage GetUsage() const override { return m_desc.usage; }
        RVX::RHITextureDimension GetDimension() const override { return m_desc.dimension; }
        RVX::RHISampleCount GetSampleCount() const override { return m_desc.sampleCount; }

    private:
        RVX::RHITextureDesc m_desc;
    };

    class FakeTextureView final : public RVX::RHITextureView
    {
    public:
        FakeTextureView(RVX::RHITexture* texture,
                        const RVX::RHITextureViewDesc& desc,
                        int* destructionCount = nullptr)
            : RVX::RHITextureView(RVX::RHITextureRef(texture))
            , m_desc(desc)
            , m_destructionCount(destructionCount)
        {
            if (m_desc.format == RVX::RHIFormat::Unknown && texture)
            {
                m_desc.format = texture->GetFormat();
            }
        }

        ~FakeTextureView() override
        {
            if (m_destructionCount)
            {
                ++*m_destructionCount;
            }
        }

        RVX::RHIFormat GetFormat() const override { return m_desc.format; }
        const RVX::RHISubresourceRange& GetSubresourceRange() const override { return m_desc.subresourceRange; }

    private:
        RVX::RHITextureViewDesc m_desc;
        int* m_destructionCount = nullptr;
    };

    class FakeSampler final : public RVX::RHISampler
    {
    };

    class FakeFence final : public RVX::RHIFence
    {
    public:
        explicit FakeFence(RVX::uint64 initialValue)
            : m_completedValue(initialValue)
        {
        }

        RVX::uint64 GetCompletedValue() const override { return m_completedValue; }
        void Signal(RVX::uint64 value) override { m_signaledValue = value; }
        void SignalOnQueue(RVX::uint64 value, RVX::RHICommandQueueType) override
        {
            Signal(value);
        }
        void Wait(RVX::uint64 value, RVX::uint64 = UINT64_MAX) override
        {
            m_completedValue = value;
        }
        void Complete(RVX::uint64 value) { m_completedValue = value; }

    private:
        RVX::uint64 m_completedValue = 0;
        RVX::uint64 m_signaledValue = 0;
    };

    class FakeShader final : public RVX::RHIShader
    {
    public:
        explicit FakeShader(const RVX::RHIShaderDesc& desc)
            : RHIShader(desc)
            , m_stage(desc.stage)
        {
            if (desc.bytecode && desc.bytecodeSize > 0)
            {
                const auto* bytes = static_cast<const RVX::uint8*>(desc.bytecode);
                m_bytecode.assign(bytes, bytes + desc.bytecodeSize);
            }
        }

        RVX::RHIShaderStage GetStage() const override { return m_stage; }
        const std::vector<RVX::uint8>& GetBytecode() const override { return m_bytecode; }

    private:
        RVX::RHIShaderStage m_stage = RVX::RHIShaderStage::None;
        std::vector<RVX::uint8> m_bytecode;
    };

    class FakeDescriptorSetLayout final : public RVX::RHIDescriptorSetLayout
    {
    public:
        explicit FakeDescriptorSetLayout(const RVX::RHIDescriptorSetLayoutDesc& desc)
            : m_entries(desc.entries)
        {
        }

        const std::vector<RVX::RHIBindingLayoutEntry>& GetEntries() const override { return m_entries; }

    private:
        std::vector<RVX::RHIBindingLayoutEntry> m_entries;
    };

    class FakePipelineLayout final : public RVX::RHIPipelineLayout
    {
    public:
        explicit FakePipelineLayout(
            const RVX::RHIPipelineLayoutDesc& desc)
            : RHIPipelineLayout(desc)
        {
        }
    };

    class GPUSceneDepthPermutationRejectingProvider final
        : public RVX::Tests::DeterministicShaderProgramProvider
    {
    public:
        RVX::ShaderProgramResult Load(
            RVX::IRHIDevice& device,
            const RVX::ShaderProgramRequest& request) override
        {
            const bool gpuScenePermutation =
                request.entryPoint == "VSMainGPUScene" &&
                std::any_of(request.defines.begin(), request.defines.end(),
                    [](const RVX::ShaderMacro& define)
                    {
                        return define.name == "RVX_GPU_SCENE_RASTER" &&
                               define.value == "1";
                    });
            const bool depthOnlyShader =
                request.logicalAssetId.find("DepthOnly.hlsl") !=
                std::string::npos;
            if (gpuScenePermutation && depthOnlyShader)
            {
                RVX::ShaderProgramResult rejected;
                rejected.status = RVX::ShaderProgramStatus::CompileFailed;
                rejected.diagnostic =
                    "GPU-scene DepthOnly permutation rejected by test provider";
                return rejected;
            }
            return DeterministicShaderProgramProvider::Load(device, request);
        }
    };

    RVX::IShaderProgramProvider& GetGPUSceneDepthRejectingProvider()
    {
        static GPUSceneDepthPermutationRejectingProvider provider;
        return provider;
    }

    class MissingShaderProgramProvider final
        : public RVX::IShaderProgramProvider
    {
    public:
        RVX::ShaderProgramResult Load(
            RVX::IRHIDevice&,
            const RVX::ShaderProgramRequest& request) override
        {
            RVX::ShaderProgramResult result;
            result.status = RVX::ShaderProgramStatus::NotFound;
            result.diagnostic =
                "Shader program not found: " + request.logicalAssetId;
            return result;
        }
    };

    class RecordingShaderProgramProvider final
        : public RVX::Tests::DeterministicShaderProgramProvider
    {
    public:
        RVX::ShaderProgramResult Load(
            RVX::IRHIDevice& device,
            const RVX::ShaderProgramRequest& request) override
        {
            requests.push_back(request);
            if (request.logicalAssetId == rejectedAsset &&
                (rejectedEntryPoint.empty() || request.entryPoint == rejectedEntryPoint))
            {
                RVX::ShaderProgramResult result;
                result.status = RVX::ShaderProgramStatus::NotFound;
                result.diagnostic = "Shader program not found: " + request.logicalAssetId;
                return result;
            }
            return DeterministicShaderProgramProvider::Load(device, request);
        }

        std::string rejectedAsset;
        std::string rejectedEntryPoint;
        std::vector<RVX::ShaderProgramRequest> requests;
    };

    class SceneGIProgramProvider final : public RVX::Tests::DeterministicShaderProgramProvider
    {
    public:
        enum class Fault : RVX::uint8
        {
            None, MissingProgram, MissingSlot, WrongType, ShortArray, Duplicate, Extra,
            WrongEntry, MissingReflection, ChangedReflection, MissingGBuffer, WrongLUT,
            WrongFrameCount, LUTOnlyOnHit, ExtraFrame, InvalidClosestHit,
            MissingRayGenPrevious, MissingRayGenCurrent, MissingHitPrevious, MissingHitCurrent,
            WrongPreviousType, WrongCurrentType, CacheOnClosestHit, CacheOnAnyHit, CacheOnMiss,
            PlanOnlyOnHit, MissingPreviousGuide, MissingNextGuide, WrongGuideRead, WrongGuideWrite, ExtraGuides
        };

        Fault fault = Fault::None;
        std::vector<RVX::ShaderProgramRequest> requests;

        RVX::ShaderProgramResult Load(RVX::IRHIDevice& device,
                                      const RVX::ShaderProgramRequest& request) override
        {
            using namespace RVX;
            const bool screen = request.logicalAssetId == "RayTracing/ScreenDiffuseGI.hlsl";
            const bool surface = request.logicalAssetId == "RayTracing/SurfaceDiffuseGI.hlsl";
            const bool radiance = request.logicalAssetId == "RayTracing/RadianceDiffuseGI.hlsl";
            const bool adaptivePlan = request.logicalAssetId == "RayTracing/SceneGIAdaptivePlan8.hlsl";
            const bool plan = adaptivePlan || request.logicalAssetId == "RayTracing/SceneGIProbePlan8.hlsl";
            const bool gather = request.logicalAssetId == "RayTracing/SceneGIProbeGather8.hlsl";
            if (!screen && !surface && !radiance && !plan && !gather &&
                request.logicalAssetId != "RayTracing/AdaptiveDiffuseGI.hlsl" &&
                request.logicalAssetId != "RayTracing/SceneDiffuseGI.hlsl" &&
                request.logicalAssetId != "RayTracing/GatherDiffuseGI.hlsl")
                return DeterministicShaderProgramProvider::Load(device, request);
            requests.push_back(request);
            ShaderProgramResult result;
            if (fault == Fault::MissingProgram && (plan || gather || request.stage == RHIShaderStage::AnyHit))
            {
                result.status = ShaderProgramStatus::NotFound;
                result.diagnostic = "missing Scene GI program";
                return result;
            }
            using Type = RHIBindingType;
            auto& reflection = result.reflection;
            reflection.valid = true;
            const auto add = [&](uint32 set, uint32 binding, Type type, uint32 count = 1)
            {
                reflection.resources.push_back({"SceneGI", set, binding, type, count});
            };
            if (plan || gather)
            {
                for (uint32 binding = 0; binding < 5; ++binding)
                    add(0, binding, Type::SampledTexture);
                add(0, 5, plan != (fault == Fault::WrongType) ? Type::ShaderResourceBuffer : Type::SampledTexture);
                add(0, 6, Type::UniformBuffer);
                add(0, 7, Type::StorageTexture, fault == Fault::WrongFrameCount ? 2u : 1u);
                if (fault != Fault::MissingSlot)
                    add(0, 8, Type::StorageBuffer);
                if (adaptivePlan || fault == Fault::ExtraGuides)
                {
                    if (fault != Fault::MissingPreviousGuide)
                        add(0, 9, fault == Fault::WrongGuideRead ? Type::ShaderResourceBuffer : Type::SampledTexture);
                    if (fault != Fault::MissingNextGuide)
                        add(0, 10, fault == Fault::WrongGuideWrite ? Type::StorageBuffer : Type::StorageTexture);
                }
                if (fault == Fault::Duplicate)
                    add(0, 5, Type::SampledTexture);
                if (fault == Fault::Extra)
                    add(1, 0, Type::SampledTexture);
            }
            else if (request.stage == RHIShaderStage::RayGeneration)
            {
                add(0, 0, Type::AccelerationStructure);
                add(0, 1, Type::StorageTexture);
                for (uint32 binding : {2u, 3u, 4u, 11u, 12u, 13u})
                    if (binding != 12u || fault != Fault::PlanOnlyOnHit)
                        add(0, binding, Type::SampledTexture);
                add(0, 5, Type::Sampler);
                for (uint32 binding : {6u, 14u})
                    add(0, binding, Type::UniformBuffer);
                for (uint32 binding : {7u, 15u, 16u})
                    add(0, binding, Type::ShaderResourceBuffer);
                add(0, 10, Type::StorageBuffer);
                if (screen)
                {
                    add(0, 18, Type::SampledTexture);
                    if (fault != Fault::MissingGBuffer)
                        add(0, 19, Type::SampledTexture);
                    add(0, 20, Type::SampledTexture, fault == Fault::WrongFrameCount ? 2u : 1u);
                    if (fault != Fault::LUTOnlyOnHit)
                        add(0, 21, fault == Fault::WrongLUT ? Type::StorageBuffer : Type::ShaderResourceBuffer);
                }
                if (fault == Fault::ExtraFrame)
                    add(0, 18, Type::SampledTexture);
            }
            else if (request.stage != RHIShaderStage::Miss)
            {
                add(0, 8, Type::ShaderResourceBuffer);
                add(0, 9, Type::ShaderResourceBuffer);
                add(0, 10, Type::StorageBuffer);
                if (fault != Fault::MissingSlot)
                    add(0, 17, Type::ShaderResourceBuffer);
                add(1, 0, Type::SampledTexture, fault == Fault::ShortArray ? 639u : 640u);
                for (uint32 binding : {0u, 640u, 1280u, 1920u})
                    add(2, binding, fault == Fault::WrongType ? Type::StorageBuffer : Type::ShaderResourceBuffer, 640);
                if (fault == Fault::Duplicate)
                    add(0, 9, Type::ShaderResourceBuffer);
                if (fault == Fault::Extra)
                    add(3, 0, Type::SampledTexture);
                if (fault == Fault::LUTOnlyOnHit)
                    add(0, 21, Type::ShaderResourceBuffer);
                if (fault == Fault::InvalidClosestHit && request.stage == RHIShaderStage::ClosestHit)
                    add(0, 21, Type::SampledTexture);
                if (fault == Fault::PlanOnlyOnHit && request.stage == RHIShaderStage::ClosestHit)
                    add(0, 12, Type::SampledTexture);
            }
            const bool rayGen = request.stage == RHIShaderStage::RayGeneration;
            const bool wrongStage = (fault == Fault::CacheOnClosestHit && request.stage == RHIShaderStage::ClosestHit) ||
                                    (fault == Fault::CacheOnAnyHit && request.stage == RHIShaderStage::AnyHit) ||
                                    (fault == Fault::CacheOnMiss && request.stage == RHIShaderStage::Miss);
            if ((surface && (rayGen || request.stage == RHIShaderStage::ClosestHit)) ||
                (radiance && (rayGen || wrongStage)))
            {
                if (fault != (rayGen ? Fault::MissingRayGenPrevious : Fault::MissingHitPrevious))
                    add(0, 18, fault == Fault::WrongPreviousType ? Type::SampledTexture : Type::ShaderResourceBuffer);
                if (fault != (rayGen ? Fault::MissingRayGenCurrent : Fault::MissingHitCurrent))
                    add(0, 19, fault == Fault::WrongCurrentType ? Type::ShaderResourceBuffer : Type::StorageBuffer,
                        fault == Fault::WrongFrameCount ? 2u : 1u);
            }
            if (request.backend == RHIBackendType::DX12)
                std::reverse(reflection.resources.begin(), reflection.resources.end());
            const auto iface = BuildRHIShaderInterface(request.stage, reflection);
            result.contentHash = 1;
            RHIShaderDesc desc;
            desc.stage = request.stage;
            desc.bytecode = &result.contentHash;
            desc.bytecodeSize = sizeof(result.contentHash);
            desc.entryPoint = fault == Fault::WrongEntry ? "Wrong" : request.entryPoint.c_str();
            desc.shaderInterface = fault == Fault::MissingReflection ? nullptr : &iface;
            result.shader = device.CreateShader(desc);
            result.status = result.shader ? ShaderProgramStatus::Success : ShaderProgramStatus::DeviceCreationFailed;
            if (fault == Fault::ChangedReflection && (plan || gather || request.stage == RHIShaderStage::RayGeneration))
                reflection.resources.pop_back();
            return result;
        }
    };

    class GPUSceneDepthPermutationRejectingPipelineCache final : public RVX::PipelineCache
    {
    public:
        GPUSceneDepthPermutationRejectingPipelineCache()
            : RVX::PipelineCache(GetGPUSceneDepthRejectingProvider())
        {
        }
    };

    class FakePipeline final : public RVX::RHIPipeline
    {
    public:
        explicit FakePipeline(bool compute = false)
            : m_compute(compute)
        {
        }

        explicit FakePipeline(const RVX::RHIRayTracingPipelineDesc& desc)
        {
            for (const auto& group : desc.shaderGroups)
            {
                m_rayGroups.push_back(group.generalShader ? group.generalShader->GetStage() : RVX::RHIShaderStage::None);
            }
        }

        bool IsCompute() const override { return m_compute; }
        bool IsRayTracing() const override { return !m_rayGroups.empty(); }
        RVX::uint32 GetRayTracingShaderGroupCount() const override
        {
            return static_cast<RVX::uint32>(m_rayGroups.size());
        }
        RVX::RHIShaderStage GetRayTracingShaderGroupStage(RVX::uint32 groupIndex) const override
        {
            return groupIndex < m_rayGroups.size() ? m_rayGroups[groupIndex] : RVX::RHIShaderStage::None;
        }
        bool IsRayTracingHitGroup(RVX::uint32 groupIndex) const override
        {
            return groupIndex < m_rayGroups.size() && m_rayGroups[groupIndex] == RVX::RHIShaderStage::None;
        }

    private:
        bool m_compute = false;
        std::vector<RVX::RHIShaderStage> m_rayGroups;
    };

    class FakeShaderTable final : public RVX::RHIShaderTable
    {
    public:
        explicit FakeShaderTable(const RVX::RHIShaderTableDesc& desc)
            : m_desc(desc)
        {
        }

        RVX::uint32 GetRayGenerationRecordCount() const override
        {
            return static_cast<RVX::uint32>(m_desc.rayGenerationRecords.size());
        }
        RVX::uint32 GetMissRecordCount() const override
        {
            return static_cast<RVX::uint32>(m_desc.missRecords.size());
        }
        RVX::uint32 GetHitGroupRecordCount() const override
        {
            return static_cast<RVX::uint32>(m_desc.hitGroupRecords.size());
        }
        RVX::uint32 GetCallableRecordCount() const override
        {
            return static_cast<RVX::uint32>(m_desc.callableRecords.size());
        }
        RVX::RHIPipeline* GetRayTracingPipeline() const override { return m_desc.GetRayTracingPipeline(); }

    private:
        RVX::RHIShaderTableDesc m_desc;
    };

    class FakeDescriptorSet final : public RVX::RHIDescriptorSet
    {
    public:
        explicit FakeDescriptorSet(const RVX::RHIDescriptorSetDesc& desc)
            : RHIDescriptorSet(desc)
            , m_bindings(desc.bindings)
        {
        }

        bool Update(const std::vector<RVX::RHIDescriptorBinding>& bindings) override
        {
            m_bindings = bindings;
            return true;
        }

        const std::vector<RVX::RHIDescriptorBinding>& GetBindings() const { return m_bindings; }

    private:
        std::vector<RVX::RHIDescriptorBinding> m_bindings;
    };

    class FakeStagingBuffer final : public RVX::RHIStagingBuffer
    {
    public:
        explicit FakeStagingBuffer(const RVX::RHIStagingBufferDesc& desc)
            : m_desc(desc)
        {
            RVX::RHIBufferDesc bufferDesc;
            bufferDesc.size = desc.size;
            bufferDesc.usage = RVX::RHIBufferUsage::CopySrc;
            bufferDesc.memoryType = RVX::RHIMemoryType::Upload;
            bufferDesc.debugName = desc.debugName;
            m_buffer = RVX::MakeRef<FakeBuffer>(bufferDesc);
        }

        void* Map(RVX::uint64 offset = 0,
                  RVX::uint64 size = RVX::RVX_WHOLE_SIZE) override
        {
            if (offset > m_desc.size ||
                (size != RVX::RVX_WHOLE_SIZE && size > m_desc.size - offset))
            {
                return nullptr;
            }

            auto* const mapped = static_cast<RVX::uint8*>(m_buffer->Map());
            return mapped != nullptr ? mapped + offset : nullptr;
        }

        void Unmap() override { m_buffer->Unmap(); }
        RVX::uint64 GetSize() const override { return m_desc.size; }
        RVX::RHIBuffer* GetBuffer() const override { return m_buffer.Get(); }

    private:
        RVX::RHIStagingBufferDesc m_desc;
        RVX::RHIBufferRef m_buffer;
    };

    class FakeDevice final : public RVX::IRHIDevice
    {
    public:
        explicit FakeDevice(RVX::RHIBackendType backend = RVX::RHIBackendType::DX12)
            : m_backend(backend)
        {
        }

        RVX::RHIBufferRef CreateBuffer(const RVX::RHIBufferDesc& desc) override
        {
            if (failBufferCreation)
                return {};
            int* destructionCount = nullptr;
            if (trackDeferredLightingConstantDestruction && desc.debugName &&
                std::string_view(desc.debugName) ==
                    "DeferredLightingFrameConstants")
            {
                destructionCount = &deferredLightingConstantDestructionCount;
            }
            auto buffer = RVX::MakeRef<FakeBuffer>(desc, destructionCount);
            buffer->rejectCommit = desc.debugName && rejectCommitName == desc.debugName;
            capturedBufferDescs.push_back(desc);
            capturedBuffers.push_back(buffer.Get());
            return buffer;
        }

        RVX::RHITextureRef CreateTexture(const RVX::RHITextureDesc& desc) override
        {
            capturedTextureDescs.push_back(desc);
            return RVX::MakeRef<FakeTexture>(desc);
        }

        RVX::RHITextureViewRef CreateTextureView(RVX::RHITexture* texture, const RVX::RHITextureViewDesc& desc) override
        {
            capturedTextureViewDescs.push_back(desc);
            int* destructionCount = trackNextTextureViewDestruction
                ? &trackedTextureViewDestructionCount : nullptr;
            trackNextTextureViewDestruction = false;
            return RVX::MakeRef<FakeTextureView>(
                texture, desc, destructionCount);
        }

        RVX::RHISamplerRef CreateSampler(const RVX::RHISamplerDesc& desc) override
        {
            capturedSamplerDescs.push_back(desc);
            return RVX::MakeRef<FakeSampler>();
        }

        RVX::RHIShaderRef CreateShader(const RVX::RHIShaderDesc& desc) override
        {
            ++shaderCreateCount;
            if (failShaderCreation || shaderCreateCount == failShaderCreationAtIndex)
                return {};
            return RVX::MakeRef<FakeShader>(desc);
        }

        RVX::RHIHeapRef CreateHeap(const RVX::RHIHeapDesc&) override { return {}; }
        RVX::RHITextureRef CreatePlacedTexture(RVX::RHIHeap*, RVX::uint64, const RVX::RHITextureDesc&) override { return {}; }
        RVX::RHIBufferRef CreatePlacedBuffer(RVX::RHIHeap*, RVX::uint64, const RVX::RHIBufferDesc&) override { return {}; }
        MemoryRequirements GetTextureMemoryRequirements(const RVX::RHITextureDesc&) override { return {}; }
        MemoryRequirements GetBufferMemoryRequirements(const RVX::RHIBufferDesc&) override { return {}; }

        RVX::RHIDescriptorSetLayoutRef CreateDescriptorSetLayout(const RVX::RHIDescriptorSetLayoutDesc& desc) override
        {
            capturedSetLayouts.push_back(desc);
            if (!failSceneLayout.empty() && desc.debugName && failSceneLayout == desc.debugName)
                return {};
            if (failDeferredLightingSetLayoutCreation && desc.debugName &&
                std::string_view(desc.debugName) == "DeferredLightingSetLayout")
            {
                return {};
            }
            if (rejectGPUSceneRasterObjectSetLayout && desc.debugName &&
                std::string(desc.debugName) == "GPUSceneRasterObjectSetLayout")
            {
                return {};
            }
            return RVX::MakeRef<FakeDescriptorSetLayout>(desc);
        }

        RVX::RHIPipelineLayoutRef CreatePipelineLayout(const RVX::RHIPipelineLayoutDesc& desc) override
        {
            capturedPipelineLayoutSetCount = static_cast<RVX::uint32>(desc.setLayouts.size());
            capturedPipelineLayoutSetCounts.push_back(capturedPipelineLayoutSetCount);
            capturedPipelineLayoutDescs.push_back(desc);
            if (failPipelineLayoutCreation)
                return {};
            return RVX::MakeRef<FakePipelineLayout>(desc);
        }

        RVX::RHIPipelineRef CreateGraphicsPipeline(const RVX::RHIGraphicsPipelineDesc& desc) override
        {
            capturedGraphicsPipelines.push_back(desc);
            if (failPipelineCreation ||
                (desc.debugName != nullptr &&
                 !failGraphicsPipelineDebugName.empty() &&
                 std::string_view(desc.debugName) ==
                     failGraphicsPipelineDebugName))
                return {};
            return RVX::MakeRef<FakePipeline>();
        }

        RVX::RHIPipelineRef CreateComputePipeline(
            const RVX::RHIComputePipelineDesc& desc) override
        {
            capturedComputePipelines.push_back(desc);
            if (failComputePipelineCreation)
            {
                return {};
            }
            return RVX::MakeRef<FakePipeline>(true);
        }

        RVX::RHIPipelineRef CreateRayTracingPipeline(const RVX::RHIRayTracingPipelineDesc& desc) override
        {
            ++rayTracingPipelineCreateCount;
            if (desc.debugName && (std::string_view(desc.debugName) == "SceneDiffuseGIPipeline" ||
                                   std::string_view(desc.debugName) == "SurfaceDiffuseGIPipeline" ||
                                   std::string_view(desc.debugName) == "RadianceDiffuseGIPipeline" ||
                                   std::string_view(desc.debugName) == "AdaptiveDiffuseGIPipeline" ||
                                   std::string_view(desc.debugName) == "GatherDiffuseGIPipeline" ||
                                   std::string_view(desc.debugName) == "ScreenDiffuseGIPipeline"))
            {
                scenePayloadSize = desc.maxPayloadSize;
                sceneAttributeSize = desc.maxAttributeSize;
                sceneRecursionDepth = desc.maxRecursionDepth;
                if (failScenePipeline)
                    return {};
            }
            if (!m_capabilities.supportsRaytracingPipeline || !RVX::ValidateRHIRayTracingPipelineDesc(desc))
                return {};
            return RVX::MakeRef<FakePipeline>(desc);
        }

        RVX::RHIShaderTableRef CreateShaderTable(const RVX::RHIShaderTableDesc& desc) override
        {
            ++shaderTableCreateCount;
            if (failShaderTableCreation || !RVX::ValidateRHIShaderTableDesc(desc))
                return {};
            if (wrongShaderTableOwner)
            {
                auto copy = desc;
                copy.rayTracingPipelineOwner = RVX::MakeRef<FakePipeline>();
                return RVX::MakeRef<FakeShaderTable>(copy);
            }
            return RVX::MakeRef<FakeShaderTable>(desc);
        }

        RVX::RHIDescriptorSetRef CreateDescriptorSet(const RVX::RHIDescriptorSetDesc& desc) override
        {
            capturedDescriptorSetDescs.push_back(desc);
            if (failDescriptorSetCreation)
            {
                return {};
            }
            auto descriptorSet = RVX::MakeRef<FakeDescriptorSet>(desc);
            capturedDescriptorSets.push_back(descriptorSet.Get());
            return descriptorSet;
        }
        RVX::RHIQueryPoolRef CreateQueryPool(const RVX::RHIQueryPoolDesc&) override { return {}; }
        RVX::RHICommandContextRef CreateCommandContext(RVX::RHICommandQueueType) override;
        RVX::uint64 SubmitCommandContext(RVX::RHICommandContext*, RVX::RHIFence* fence) override
        {
            if (!fence || !submissionValue)
                return 0;
            fence->Signal(submissionValue);
            return submissionValue;
        }
        RVX::uint64 SubmitCommandContexts(std::span<RVX::RHICommandContext* const>, RVX::RHIFence*) override { return 0; }
        RVX::RHISwapChainRef CreateSwapChain(const RVX::RHISwapChainDesc&) override { return {}; }
        RVX::RHIFenceRef CreateFence(RVX::uint64 initialValue) override
        {
            auto fence = RVX::MakeRef<FakeFence>(initialValue);
            trackedFences.push_back(fence);
            return fence;
        }
        void WaitForFence(RVX::RHIFence*, RVX::uint64) override {}
        void WaitIdle() override {}
        void BeginFrame() override {}
        void EndFrame() override {}
        RVX::uint32 GetCurrentFrameIndex() const override { return 0; }
        RVX::RHIStagingBufferRef CreateStagingBuffer(
            const RVX::RHIStagingBufferDesc& desc) override
        {
            return RVX::MakeRef<FakeStagingBuffer>(desc);
        }
        RVX::RHIRingBufferRef CreateRingBuffer(const RVX::RHIRingBufferDesc&) override { return {}; }
        RVX::RHIMemoryStats GetMemoryStats() const override { return {}; }
        void BeginResourceGroup(const char*) override {}
        void EndResourceGroup() override {}
        const RVX::RHICapabilities& GetCapabilities() const override { return m_capabilities; }
        RVX::RHIBackendType GetBackendType() const override { return m_backend; }

        void EnableRayTracing()
        {
            m_capabilities.supportsRaytracing = true;
            m_capabilities.supportsRaytracingPipeline = true;
        }

        RVX::RHICapabilities& EnableSceneGI()
        {
            EnableRayTracing();
            auto& caps = m_capabilities;
            caps.backendType = m_backend;
            caps.supportsDescriptorSets = true;
            caps.maxDescriptorSets = 3;
            caps.dx12.resourceBindingTier = 2;
            caps.dx12.maxResourceDescriptors = 3215;
            caps.dx12.maxSamplers = 1;
            caps.dx12.maxUnorderedAccessViews = 2;
            caps.dx12.maxUniformBuffers = 2;
            caps.vulkan.supportsDescriptorIndexing = true;
            caps.vulkan.sampledImageNonUniformIndexing = true;
            caps.vulkan.storageBufferNonUniformIndexing = true;
            caps.vulkan.maxSampledImages = 646;
            caps.vulkan.maxStorageBuffers = 2567;
            caps.vulkan.maxStorageImages = 1;
            caps.vulkan.maxUniformBuffers = 2;
            caps.vulkan.maxSamplers = 1;
            caps.vulkan.maxAccelerationStructures = 1;
            caps.vulkan.maxStageResources = 3218;
            return caps;
        }

        RVX::RHICapabilities& EnableScreenSceneGI()
        {
            auto& caps = EnableSceneGI();
            caps.dx12.maxResourceDescriptors = 3219;
            caps.vulkan.maxSampledImages = 649;
            caps.vulkan.maxStorageBuffers = 2568;
            caps.vulkan.maxStageResources = 3222;
            return caps;
        }

        RVX::RHICapabilities& EnableSurfaceSceneGI()
        {
            auto& caps = EnableSceneGI();
            caps.supportsComputePipeline = true;
            caps.dx12.maxResourceDescriptors = 3217;
            caps.dx12.maxUnorderedAccessViews = 3;
            caps.vulkan.maxStorageBuffers = 2569;
            caps.vulkan.maxStageResources = 3220;
            return caps;
        }

        void EnableNativeTimelineCompletion()
        {
            m_capabilities.backendType = RVX::RHIBackendType::DX12;
            m_capabilities.supportsComputePipeline = true;
            m_capabilities.supportsDescriptorSets = true;
            m_capabilities.supportsDynamicDescriptorOffsets = true;
            m_capabilities.maxDescriptorSets = 8;
            m_capabilities.supportsExplicitResourceBarriers = true;
            m_capabilities.supportsDefaultQueueFenceSignal = true;
            m_capabilities.supportsExplicitQueueFenceSignal = true;
            m_capabilities.supportsAsyncCompute = true;
            m_capabilities.queueTopology.completionMode =
                RVX::RHIQueueCompletionMode::NativeTimeline;
            m_capabilities.queueTopology.logicalQueueDomains = {
                RVX::GPUQueueDomain::Graphics,
                RVX::GPUQueueDomain::Compute,
                RVX::GPUQueueDomain::Copy};
            m_capabilities.queueTopology.activeDomainCount = 3;
        }

        void SetConstantRangeAlignment(RVX::uint64 alignment)
        {
            m_capabilities.constantBufferRangeAlignment = alignment;
        }

        void SetSupportsExplicitResourceBarriers(bool enabled)
        {
            m_capabilities.supportsExplicitResourceBarriers = enabled;
        }

        void CompleteTrackedFences(RVX::uint64 value)
        {
            for (const RVX::RHIFenceRef& fence : trackedFences)
            {
                static_cast<FakeFence*>(fence.Get())->Complete(value);
            }
        }

        bool failBufferCreation = false;
        RVX::uint64 submissionValue = 0;
        std::string rejectCommitName;
        bool failShaderCreation = false;
        RVX::uint32 failShaderCreationAtIndex = std::numeric_limits<RVX::uint32>::max();
        bool failPipelineLayoutCreation = false;
        bool failPipelineCreation = false;
        bool failComputePipelineCreation = false;
        bool failShaderTableCreation = false;
        bool wrongShaderTableOwner = false;
        bool failScenePipeline = false;
        std::string failSceneLayout;
        RVX::uint32 scenePayloadSize = 0;
        RVX::uint32 sceneAttributeSize = 0;
        RVX::uint32 sceneRecursionDepth = 0;
        bool failDescriptorSetCreation = false;
        bool failDeferredLightingSetLayoutCreation = false;
        bool rejectGPUSceneRasterObjectSetLayout = false;
        std::string failGraphicsPipelineDebugName;
        RVX::uint32 shaderCreateCount = 0;
        RVX::uint32 rayTracingPipelineCreateCount = 0;
        RVX::uint32 shaderTableCreateCount = 0;
        RVX::uint32 capturedPipelineLayoutSetCount = 0;
        bool trackNextTextureViewDestruction = false;
        int trackedTextureViewDestructionCount = 0;
        bool trackDeferredLightingConstantDestruction = false;
        int deferredLightingConstantDestructionCount = 0;
        std::vector<RVX::uint32> capturedPipelineLayoutSetCounts;
        std::vector<RVX::RHIPipelineLayoutDesc> capturedPipelineLayoutDescs;
        std::vector<RVX::RHIBufferDesc> capturedBufferDescs;
        std::vector<FakeBuffer*> capturedBuffers;
        std::vector<RVX::RHITextureDesc> capturedTextureDescs;
        std::vector<RVX::RHITextureViewDesc> capturedTextureViewDescs;
        std::vector<RVX::RHISamplerDesc> capturedSamplerDescs;
        std::vector<RVX::RHIDescriptorSetDesc> capturedDescriptorSetDescs;
        std::vector<FakeDescriptorSet*> capturedDescriptorSets;
        std::vector<RVX::RHIDescriptorSetLayoutDesc> capturedSetLayouts;
        std::vector<RVX::RHIGraphicsPipelineDesc> capturedGraphicsPipelines;
        std::vector<RVX::RHIComputePipelineDesc> capturedComputePipelines;
        std::vector<RVX::RHIFenceRef> trackedFences;

    private:
        RVX::RHIBackendType m_backend = RVX::RHIBackendType::DX12;
        RVX::RHICapabilities m_capabilities;
    };

    class DeferredLightingRecordingCommandContext final
        : public RVX::RHICommandContext
    {
    public:
        RVX::RHICommandQueueType GetQueueType() const override { return queueType; }
        RVX::RHICommandQueueType queueType = RVX::RHICommandContext::GetQueueType();

        struct DispatchRecord
        {
            RVX::uint32 groupCountX = 0;
            RVX::uint32 groupCountY = 0;
            RVX::uint32 groupCountZ = 0;
        };

        void Begin() override {}
        void End() override {}
        void Reset() override {}
        void BeginEvent(const char*, RVX::uint32 = 0) override {}
        void EndEvent() override {}
        void SetMarker(const char*, RVX::uint32 = 0) override {}
        void BufferBarrier(const RVX::RHIBufferBarrier&) override {}
        void TextureBarrier(const RVX::RHITextureBarrier&) override {}
        void Barriers(std::span<const RVX::RHIBufferBarrier>,
                      std::span<const RVX::RHITextureBarrier>) override {}
        void BeginBarrier(const RVX::RHIBufferBarrier&) override {}
        void BeginBarrier(const RVX::RHITextureBarrier&) override {}
        void EndBarrier(const RVX::RHIBufferBarrier&) override {}
        void EndBarrier(const RVX::RHITextureBarrier&) override {}
        void BeginRenderPass(const RVX::RHIRenderPassDesc&) override {}
        void EndRenderPass() override {}
        void SetPipeline(RVX::RHIPipeline* pipeline) override
        {
            boundPipelines.push_back(pipeline);
        }
        void SetVertexBuffer(RVX::uint32, RVX::RHIBuffer*, RVX::uint64 = 0) override {}
        void SetVertexBuffers(RVX::uint32,
                              std::span<RVX::RHIBuffer* const>,
                              std::span<const RVX::uint64> = {}) override {}
        void SetIndexBuffer(RVX::RHIBuffer*, RVX::RHIFormat, RVX::uint64 = 0) override {}
        void SetDescriptorSet(RVX::uint32 slot,
                              RVX::RHIDescriptorSet* descriptorSet,
                              std::span<const RVX::uint32> = {}) override
        {
            boundDescriptorSetSlots.push_back(slot);
            boundDescriptorSets.push_back(descriptorSet);
        }
        void SetPushConstants(const void*, RVX::uint32, RVX::uint32 = 0) override {}
        void SetViewport(const RVX::RHIViewport&) override {}
        void SetViewports(std::span<const RVX::RHIViewport>) override {}
        void SetScissor(const RVX::RHIRect&) override {}
        void SetScissors(std::span<const RVX::RHIRect>) override {}
        void Draw(RVX::uint32, RVX::uint32 = 1, RVX::uint32 = 0, RVX::uint32 = 0) override {}
        void DrawIndexed(RVX::uint32,
                         RVX::uint32 = 1,
                         RVX::uint32 = 0,
                         RVX::int32 = 0,
                         RVX::uint32 = 0) override {}
        void DrawIndirect(RVX::RHIBuffer*, RVX::uint64, RVX::uint32, RVX::uint32) override {}
        void DrawIndexedIndirect(RVX::RHIBuffer*, RVX::uint64, RVX::uint32, RVX::uint32) override {}
        void Dispatch(RVX::uint32 groupCountX,
                      RVX::uint32 groupCountY,
                      RVX::uint32 groupCountZ) override
        {
            dispatches.push_back({groupCountX, groupCountY, groupCountZ});
        }
        void DispatchIndirect(RVX::RHIBuffer*, RVX::uint64) override {}
        void CopyBuffer(RVX::RHIBuffer*, RVX::RHIBuffer*, RVX::uint64, RVX::uint64, RVX::uint64) override {}
        void CopyTexture(RVX::RHITexture*, RVX::RHITexture*, const RVX::RHITextureCopyDesc& = {}) override {}
        void CopyBufferToTexture(RVX::RHIBuffer*, RVX::RHITexture*, const RVX::RHIBufferTextureCopyDesc&) override {}
        void CopyTextureToBuffer(RVX::RHITexture*, RVX::RHIBuffer*, const RVX::RHIBufferTextureCopyDesc&) override {}
        void BeginQuery(RVX::RHIQueryPool*, RVX::uint32) override {}
        void EndQuery(RVX::RHIQueryPool*, RVX::uint32) override {}
        void WriteTimestamp(RVX::RHIQueryPool*, RVX::uint32) override {}
        void ResolveQueries(RVX::RHIQueryPool*, RVX::uint32, RVX::uint32,
                            RVX::RHIBuffer*, RVX::uint64) override {}
        void ResetQueries(RVX::RHIQueryPool*, RVX::uint32, RVX::uint32) override {}
        void SetStencilReference(RVX::uint32) override {}
        void SetBlendConstants(const float[4]) override {}
        void SetDepthBias(float, float, float = 0.0f) override {}
        void SetDepthBounds(float, float) override {}
        void SetStencilReferenceSeparate(RVX::uint32, RVX::uint32) override {}
        void SetLineWidth(float) override {}
        void SignalFence(RVX::RHIFence*, RVX::uint64) override {}
        void WaitFence(RVX::RHIFence*, RVX::uint64) override {}

        std::vector<RVX::RHIPipeline*> boundPipelines;
        std::vector<RVX::uint32> boundDescriptorSetSlots;
        std::vector<RVX::RHIDescriptorSet*> boundDescriptorSets;
        std::vector<DispatchRecord> dispatches;
    };

    RVX::RHICommandContextRef FakeDevice::CreateCommandContext(
        RVX::RHICommandQueueType)
    {
        return RVX::MakeRef<DeferredLightingRecordingCommandContext>();
    }

    const RVX::RHIGraphicsPipelineDesc* FindCapturedGraphicsPipeline(
        const FakeDevice& device,
        std::string_view debugName)
    {
        const auto it = std::find_if(
            device.capturedGraphicsPipelines.begin(),
            device.capturedGraphicsPipelines.end(),
            [debugName](const RVX::RHIGraphicsPipelineDesc& desc)
            {
                return desc.debugName != nullptr &&
                       std::string_view(desc.debugName) == debugName;
            });
        return it != device.capturedGraphicsPipelines.end() ? &*it : nullptr;
    }

    void ExpectGPUSceneRasterUnavailablePreservesBaseCache(
        RVX::PipelineCache& cache,
        std::string_view expectedReason)
    {
        EXPECT_TRUE(cache.IsInitialized());
        EXPECT_TRUE(cache.GetLastError().empty());
        EXPECT_FALSE(cache.IsGPUSceneRasterReady());
        EXPECT_NE(cache.GetGPUSceneRasterUnavailableReason().find(expectedReason),
                  std::string::npos);
        EXPECT_EQ(nullptr, cache.GetGPUSceneRasterLayout());
        EXPECT_EQ(nullptr, cache.GetGPUSceneRasterObjectSetLayout());
        EXPECT_EQ(nullptr, cache.GetGPUScenePipelineForVariant(
                               RVX::MaterialPipelineVariant::Opaque,
                               RVX::RHIFormat::RGBA8_UNORM));
        EXPECT_EQ(nullptr, cache.GetGPUSceneDepthOnlyPipeline());

        RVX::GPUSceneRasterResourceSnapshot emptyResources;
        RVX::ObjectConstants objectConstants{};
        RVX::GPUSceneRasterBindingSnapshot binding;
        EXPECT_FALSE(cache.CreateGPUSceneRasterBindingSnapshot(
            emptyResources, objectConstants, binding));
        EXPECT_FALSE(binding.IsReadyForBinding());
        EXPECT_TRUE(cache.GetLastError().empty());

        ASSERT_NE(nullptr, cache.GetDefaultLayout());
        ASSERT_NE(nullptr, cache.GetObjectSetLayout());
        ASSERT_NE(nullptr, cache.GetObjectDescriptorSet());
        EXPECT_EQ(4u, cache.GetObjectSetLayout()->GetEntries().size());
        EXPECT_EQ(4u, cache.GetObjectDescriptorSet()->GetDescriptorSnapshot().size());
        EXPECT_NE(nullptr, cache.GetOpaquePipeline());
        EXPECT_NE(nullptr, cache.GetDepthOnlyPipeline());
        EXPECT_NE(nullptr, cache.GetGPUDrivenPipelineForVariant(
                               RVX::MaterialPipelineVariant::Opaque,
                               RVX::RHIFormat::RGBA8_UNORM));
        EXPECT_TRUE(cache.GetLastError().empty());
    }

    const RVX::RHIBindingLayoutEntry* FindBinding(
        const RVX::RHIDescriptorSetLayoutDesc& desc,
        RVX::uint32 binding)
    {
        auto it = std::find_if(desc.entries.begin(), desc.entries.end(),
            [binding](const RVX::RHIBindingLayoutEntry& entry)
            {
                return entry.binding == binding;
            });
        return it == desc.entries.end() ? nullptr : &(*it);
    }

    const RVX::RHIDescriptorBinding* FindDescriptorBinding(
        const RVX::RHIDescriptorSetDesc& desc,
        RVX::uint32 binding)
    {
        auto it = std::find_if(desc.bindings.begin(), desc.bindings.end(),
            [binding](const RVX::RHIDescriptorBinding& entry)
            {
                return entry.binding == binding;
            });
        return it == desc.bindings.end() ? nullptr : &(*it);
    }

    const RVX::RHIDescriptorBinding* FindDescriptorBinding(
        const std::vector<RVX::RHIDescriptorBinding>& bindings,
        RVX::uint32 binding)
    {
        auto it = std::find_if(bindings.begin(), bindings.end(),
            [binding](const RVX::RHIDescriptorBinding& entry)
            {
                return entry.binding == binding;
            });
        return it == bindings.end() ? nullptr : &(*it);
    }

    bool HasShaderFixtures()
    {
        auto shaderDir = FindShaderDirectory();
        return !shaderDir.empty();
    }

    bool CreateStandardLitMaterialTableFixture(
        FakeDevice& device,
        RVX::RHIBufferRef& outBuffer,
        std::string& outError)
    {
        outBuffer = {};
        outError.clear();

        RVX::RHIBufferDesc desc;
        desc.size = sizeof(RVX::MaterialGPUConstants);
        desc.stride = sizeof(RVX::MaterialGPUConstants);
        desc.usage = RVX::RHIBufferUsage::Structured |
            RVX::RHIBufferUsage::ShaderResource;
        desc.memoryType = RVX::RHIMemoryType::Upload;
        desc.debugName = "DeferredLightingValidationMaterialTable";
        outBuffer = device.CreateBuffer(desc);
        if (!outBuffer)
        {
            outError = "Could not create the material-table fixture buffer";
            return false;
        }

        RVX::MaterialGPUConstants constants{};
        constants.shadingModel = static_cast<RVX::uint32>(
            RVX::MaterialGPUShadingModel::StandardLit);
        constants.materialTableIndex = 0u;
        void* const mapped = outBuffer->Map();
        if (mapped == nullptr)
        {
            outBuffer = {};
            outError = "Could not map the material-table fixture buffer";
            return false;
        }
        std::memcpy(mapped, &constants, sizeof(constants));
        outBuffer->Unmap();
        return true;
    }

    RVX::PostProcessMaterialTableMetadata MakeMaterialTableMetadata(
        RVX::uint32 width,
        RVX::uint32 height)
    {
        return {
            RVX::PostProcessMaterialTableMetadata::SchemaVersion,
            static_cast<RVX::uint32>(sizeof(RVX::MaterialGPUConstants)),
            1u,
            0u,
            0x5354414E44415244ULL,
            {width, height},
            RVX::RHISampleCount::Count1};
    }

    class DeferredLightingGraphInputs final
    {
    public:
        DeferredLightingGraphInputs(FakeDevice& device,
                                   RVX::PipelineCache& pipelineCache,
                                   RVX::uint32 width,
                                   RVX::uint32 height)
        {
            RVX::RenderGraphValidationAccess::SetDevice(graph, &device);

            const auto createTexture =
                [&device, width, height](RVX::RHIFormat format,
                                         RVX::RHITextureUsage usage,
                                         const char* debugName)
            {
                RVX::RHITextureDesc desc =
                    RVX::RHITextureDesc::Texture2D(width, height, format, usage);
                desc.debugName = debugName;
                return device.CreateTexture(desc);
            };

            gBuffer0 = createTexture(
                RVX::RHIFormat::RGBA8_UNORM_SRGB,
                RVX::RHITextureUsage::ShaderResource,
                "DeferredLightingValidationGBuffer0");
            gBuffer1 = createTexture(
                RVX::RHIFormat::RGBA8_UNORM,
                RVX::RHITextureUsage::ShaderResource,
                "DeferredLightingValidationGBuffer1");
            gBuffer2 = createTexture(
                RVX::RHIFormat::RGBA16_FLOAT,
                RVX::RHITextureUsage::ShaderResource,
                "DeferredLightingValidationGBuffer2");
            gBuffer3 = createTexture(
                RVX::RHIFormat::R32_UINT,
                RVX::RHITextureUsage::ShaderResource,
                "DeferredLightingValidationGBuffer3");
            deviceDepth = createTexture(
                RVX::RHIFormat::D32_FLOAT,
                RVX::RHITextureUsage::DepthStencil |
                    RVX::RHITextureUsage::ShaderResource,
                "DeferredLightingValidationDepth");
            hdrSceneColor = createTexture(
                RVX::RHIFormat::RGBA16_FLOAT,
                RVX::RHITextureUsage::ShaderResource |
                    RVX::RHITextureUsage::UnorderedAccess,
                "DeferredLightingValidationHDR");
            baseIndirectSpecular = createTexture(
                RVX::RHIFormat::RGBA16_FLOAT,
                RVX::RHITextureUsage::ShaderResource |
                    RVX::RHITextureUsage::UnorderedAccess,
                "DeferredLightingValidationBaseIndirectSpecular");
            specularResponse = createTexture(
                RVX::RHIFormat::RGBA16_FLOAT,
                RVX::RHITextureUsage::ShaderResource |
                    RVX::RHITextureUsage::UnorderedAccess,
                "DeferredLightingValidationSpecularResponse");
            reflectionGuide = createTexture(
                RVX::RHIFormat::RGBA16_FLOAT,
                RVX::RHITextureUsage::ShaderResource |
                    RVX::RHITextureUsage::UnorderedAccess,
                "DeferredLightingValidationReflectionGuide");
            ambientOcclusion = createTexture(
                RVX::RHIFormat::R8_UNORM,
                RVX::RHITextureUsage::ShaderResource |
                    RVX::RHITextureUsage::RenderTarget,
                "DeferredLightingValidationAmbientOcclusion");

            inputs.gBuffer0 = graph.ImportTexture(
                gBuffer0, RVX::RHIResourceState::ShaderResource);
            inputs.gBuffer1 = graph.ImportTexture(
                gBuffer1, RVX::RHIResourceState::ShaderResource);
            inputs.gBuffer2 = graph.ImportTexture(
                gBuffer2, RVX::RHIResourceState::ShaderResource);
            inputs.gBuffer3 = graph.ImportTexture(
                gBuffer3, RVX::RHIResourceState::ShaderResource);
            inputs.deviceDepth = graph.ImportTexture(
                deviceDepth, RVX::RHIResourceState::ShaderResource);
            inputs.hdrSceneColor = graph.ImportTexture(
                hdrSceneColor, RVX::RHIResourceState::Common);
            inputs.baseIndirectSpecular = graph.ImportTexture(
                baseIndirectSpecular, RVX::RHIResourceState::Common);
            inputs.specularResponse = graph.ImportTexture(
                specularResponse, RVX::RHIResourceState::Common);
            inputs.reflectionGuide = graph.ImportTexture(
                reflectionGuide, RVX::RHIResourceState::Common);
            inputs.ambientOcclusion.identity = {
                .graph = &graph,
                .graphIdentity = graph.GetGraphIdentity(),
                .graphRecordingGeneration = graph.GetRecordingGeneration(),
                .frameSequence = 1u,
                .viewOrdinal = 0u,
                .recordEpoch = 1u};
            inputs.ambientOcclusion.filteredOcclusion = graph.ImportTexture(
                ambientOcclusion, RVX::RHIResourceState::ShaderResource);
            inputs.ambientOcclusion.extent = {width, height};
            inputs.ambientOcclusion.format = RVX::RHIFormat::R8_UNORM;
            inputs.ambientOcclusion.sampleCount = RVX::RHISampleCount::Count1;
            inputs.ambientOcclusion.settingsHash = 0x4754414F53455431ULL;
            inputs.ambientOcclusion.fieldContentHash = 0x4754414F4649454CULL;
            inputs.ambientOcclusion.requested = true;
            materialTableCreated = CreateStandardLitMaterialTableFixture(
                device, materialTable, materialTableError);
            if (materialTableCreated)
            {
                inputs.materialTable = graph.ImportBuffer(
                    materialTable, RVX::RHIResourceState::ShaderResource);
                inputs.materialTableMetadata =
                    MakeMaterialTableMetadata(width, height);
            }

            const auto createBuffer = [&device](RVX::uint64 size,
                                                RVX::RHIBufferUsage usage,
                                                const char* debugName)
            {
                RVX::RHIBufferDesc desc;
                desc.size = size;
                desc.usage = usage;
                desc.memoryType = RVX::RHIMemoryType::Upload;
                desc.debugName = debugName;
                return device.CreateBuffer(desc);
            };

            // Deferred HDR lighting consumes the same prior-presented state as
            // every other HDR producer. Keep this fixture at the public ABI,
            // rather than relying on PipelineCache's bootstrap fallback.
            RVX::RenderExposureSettings exposureSettings{};
            const RVX::uint64 exposureConfigurationHash =
                RVX::CalculateRenderExposureSettingsHash(exposureSettings);
            RVX::RHIBufferDesc exposureStateDesc;
            exposureStateDesc.size = RVX::RVX_EXPOSURE_STATE_STRIDE;
            exposureStateDesc.stride = RVX::RVX_EXPOSURE_STATE_STRIDE;
            exposureStateDesc.usage = RVX::RHIBufferUsage::Structured |
                RVX::RHIBufferUsage::ShaderResource;
            exposureStateDesc.memoryType = RVX::RHIMemoryType::Upload;
            exposureStateDesc.debugName =
                "DeferredLightingValidationExposureState";
            exposureState = device.CreateBuffer(exposureStateDesc);
            if (exposureState)
            {
                struct alignas(16) ExposureStateFixture
                {
                    float exposureValues[4] = {1.0f, 1.0f, 1.0f, 0.0f};
                    RVX::uint32 targetAndNonce[4] = {};
                    RVX::uint32 stateMeta[4] = {0u, 0u, 0u, 1u};
                };
                static_assert(sizeof(ExposureStateFixture) ==
                    RVX::RVX_EXPOSURE_STATE_STRIDE);

                ExposureStateFixture state;
                state.stateMeta[0] = static_cast<RVX::uint32>(
                    exposureConfigurationHash & 0xffffffffULL);
                state.stateMeta[1] = static_cast<RVX::uint32>(
                    exposureConfigurationHash >> 32U);
                state.stateMeta[2] = static_cast<RVX::uint32>(
                    exposureSettings.mode);
                if (void* const mapped = exposureState->Map())
                {
                    std::memcpy(mapped, &state, sizeof(state));
                    exposureState->Unmap();
                }
                inputs.exposureState = graph.ImportBuffer(
                    exposureState, RVX::RHIResourceState::ShaderResource);
                view.exposureState = inputs.exposureState;
                view.exposureStateSchemaVersion = 1u;
                view.exposureStateStride = RVX::RVX_EXPOSURE_STATE_STRIDE;
                view.exposureStateMode = exposureSettings.mode;
                view.exposureStateConfigurationHash =
                    exposureConfigurationHash;
            }
            lightConstants = createBuffer(
                (sizeof(RVX::LightConstants) + 255u) & ~RVX::uint64{255u},
                RVX::RHIBufferUsage::Constant,
                "DeferredLightingValidationLightConstants");
            pointLights = createBuffer(
                16, RVX::RHIBufferUsage::Structured |
                        RVX::RHIBufferUsage::ShaderResource,
                "DeferredLightingValidationPointLights");
            spotLights = createBuffer(
                16, RVX::RHIBufferUsage::Structured |
                        RVX::RHIBufferUsage::ShaderResource,
                "DeferredLightingValidationSpotLights");
            clusterConstants = createBuffer(
                256, RVX::RHIBufferUsage::Constant,
                "DeferredLightingValidationClusterConstants");
            clusterData = createBuffer(
                16, RVX::RHIBufferUsage::Structured |
                        RVX::RHIBufferUsage::ShaderResource,
                "DeferredLightingValidationClusterData");
            clusterLightIndices = createBuffer(
                4, RVX::RHIBufferUsage::Structured |
                       RVX::RHIBufferUsage::ShaderResource,
                "DeferredLightingValidationClusterLightIndices");
            if (lightConstants && pointLights && spotLights && clusterConstants &&
                clusterData && clusterLightIndices)
            {
                constexpr RVX::uint64 kLightingPlanIdentity = 0xD3F3u;
                inputs.expectedLightingPlanIdentity = kLightingPlanIdentity;
                inputs.lighting.lightingPlanIdentity = kLightingPlanIdentity;
                const RVX::FrameLightResources sourceResources{
                    lightConstants.Get(), pointLights.Get(), spotLights.Get(),
                    clusterConstants.Get(), clusterData.Get(),
                    clusterLightIndices.Get()};
                if (!pipelineCache.FreezeFrameLightResources(
                        sourceResources, inputs.lighting.frozenLightResources))
                {
                    return;
                }
                inputs.lighting.lightConstants = graph.ImportBuffer(
                    inputs.lighting.frozenLightResources.lightConstantsBuffer,
                    RVX::RHIResourceState::ConstantBuffer);
                inputs.lighting.pointLights = graph.ImportBuffer(
                    inputs.lighting.frozenLightResources.pointLightsBuffer,
                    RVX::RHIResourceState::ShaderResource);
                inputs.lighting.spotLights = graph.ImportBuffer(
                    inputs.lighting.frozenLightResources.spotLightsBuffer,
                    RVX::RHIResourceState::ShaderResource);
                inputs.lighting.clusterConstants = graph.ImportBuffer(
                    inputs.lighting.frozenLightResources.clusterConstantsBuffer,
                    RVX::RHIResourceState::ConstantBuffer);
                inputs.lighting.clusterData = graph.ImportBuffer(
                    inputs.lighting.frozenLightResources.clusterBuffer,
                    RVX::RHIResourceState::ShaderResource);
                inputs.lighting.clusterLightIndices = graph.ImportBuffer(
                    inputs.lighting.frozenLightResources.clusterLightIndexBuffer,
                    RVX::RHIResourceState::ShaderResource);
            }
        }

        [[nodiscard]] RVX::RenderFeatureGraphBuilder CreateFeatureBuilder()
        {
            return {graph,
                    {graph.GetGraphIdentity(), graph.GetRecordingGeneration(),
                     inputs.ambientOcclusion.identity.frameSequence,
                     inputs.ambientOcclusion.identity.viewOrdinal,
                     inputs.ambientOcclusion.identity.recordEpoch}};
        }

        RVX::RenderGraph graph;
        RVX::DeferredLightingInputs inputs{};
        RVX::ViewData view{};
        RVX::RHIBufferRef materialTable;
        RVX::RHIBufferRef exposureState;
        RVX::RHIBufferRef lightConstants;
        RVX::RHIBufferRef pointLights;
        RVX::RHIBufferRef spotLights;
        RVX::RHIBufferRef clusterConstants;
        RVX::RHIBufferRef clusterData;
        RVX::RHIBufferRef clusterLightIndices;
        std::string materialTableError;
        bool materialTableCreated = false;

        bool EnableCSMAndTextureIBL(
        FakeDevice& device,
        bool useRestrictedIBLViews = false)
    {
            RVX::RHITextureDesc shadowDesc = RVX::RHITextureDesc::DepthStencil(
                32, 32, RVX::RHIFormat::D32_FLOAT);
            shadowDesc.arraySize = RVX::RVX_MAX_DIRECTIONAL_SHADOW_CASCADES;
            shadowDesc.debugName = "DeferredLightingValidationCSM";
            directionalShadow = device.CreateTexture(shadowDesc);
            RVX::RHITextureViewDesc directionalShadowViewDesc;
            directionalShadowViewDesc.format = RVX::RHIFormat::D32_FLOAT;
            directionalShadowViewDesc.dimension =
                RVX::RHITextureDimension::Texture2D;
            directionalShadowViewDesc.subresourceRange =
                RVX::RHISubresourceRange::All();
            directionalShadowViewDesc.subresourceRange.aspect =
                RVX::RHITextureAspect::Depth;
            directionalShadowViewDesc.type =
                RVX::RHITextureViewType::ShaderResource;

            RVX::RHITextureDesc cubeDesc = RVX::RHITextureDesc::Texture2D(
                4, 4, RVX::RHIFormat::RGBA16_FLOAT,
                RVX::RHITextureUsage::ShaderResource);
            cubeDesc.dimension = RVX::RHITextureDimension::TextureCube;
            cubeDesc.mipLevels = useRestrictedIBLViews ? 2U : 1U;
            cubeDesc.debugName = "DeferredLightingValidationIrradiance";
            irradiance = device.CreateTexture(cubeDesc);
            cubeDesc.debugName = "DeferredLightingValidationPrefilteredEnvironment";
            prefilteredEnvironment = device.CreateTexture(cubeDesc);
            RVX::RHITextureDesc lutDesc = RVX::RHITextureDesc::Texture2D(
                4, 4, RVX::RHIFormat::RGBA16_FLOAT,
                RVX::RHITextureUsage::ShaderResource);
            lutDesc.mipLevels = useRestrictedIBLViews ? 2U : 1U;
            lutDesc.debugName = "DeferredLightingValidationBRDFLUT";
            brdfLUT = device.CreateTexture(lutDesc);
            RVX::RHITextureViewDesc cubeViewDesc;
            cubeViewDesc.dimension = RVX::RHITextureDimension::TextureCube;
            cubeViewDesc.type = RVX::RHITextureViewType::ShaderResource;
            cubeViewDesc.format = RVX::RHIFormat::RGBA16_FLOAT;
            cubeViewDesc.subresourceRange = RVX::RHISubresourceRange::All();
            cubeViewDesc.subresourceRange.aspect = RVX::RHITextureAspect::Color;
            RVX::RHITextureViewDesc lutViewDesc;
            lutViewDesc.dimension = RVX::RHITextureDimension::Texture2D;
            lutViewDesc.type = RVX::RHITextureViewType::ShaderResource;
            lutViewDesc.format = RVX::RHIFormat::RGBA16_FLOAT;
            lutViewDesc.subresourceRange = RVX::RHISubresourceRange::All();
            lutViewDesc.subresourceRange.aspect = RVX::RHITextureAspect::Color;
            if (useRestrictedIBLViews)
            {
                cubeViewDesc.subresourceRange = {
                    .baseMipLevel = 1,
                    .mipLevelCount = 1,
                    .baseArrayLayer = 0,
                    .arrayLayerCount = RVX::RVX_ALL_LAYERS,
                    .aspect = RVX::RHITextureAspect::Color};
                lutViewDesc.subresourceRange = {
                    .baseMipLevel = 1,
                    .mipLevelCount = 1,
                    .baseArrayLayer = 0,
                    .arrayLayerCount = 1,
                    .aspect = RVX::RHITextureAspect::Color};
            }
            if (!directionalShadow || !irradiance || !prefilteredEnvironment || !brdfLUT)
            {
                return false;
            }

            inputs.lighting.directionalShadowEnabled = true;
            inputs.lighting.directionalShadowMap = graph.ImportTexture(
                directionalShadow, RVX::RHIResourceState::ShaderResource);
            inputs.lighting.textureIBLEnabled = true;
            inputs.lighting.irradiance = graph.ImportTexture(
                irradiance, RVX::RHIResourceState::ShaderResource);
            inputs.lighting.prefilteredEnvironment = graph.ImportTexture(
                prefilteredEnvironment, RVX::RHIResourceState::ShaderResource);
            inputs.lighting.brdfLUT = graph.ImportTexture(
                brdfLUT, RVX::RHIResourceState::ShaderResource);
            if (!directionalShadow || !irradiance || !prefilteredEnvironment ||
                !brdfLUT)
            {
                return false;
            }
            directionalShadowView = device.CreateTextureView(
                directionalShadow.Get(), directionalShadowViewDesc);
            irradianceView =
                device.CreateTextureView(irradiance.Get(), cubeViewDesc);
            prefilteredEnvironmentView =
                device.CreateTextureView(prefilteredEnvironment.Get(), cubeViewDesc);
            brdfLUTView =
                device.CreateTextureView(brdfLUT.Get(), lutViewDesc);
            if (!directionalShadowView || !irradianceView ||
                !prefilteredEnvironmentView || !brdfLUTView)
            {
                return false;
            }
            inputs.lighting.expectedIrradianceView = irradianceView;
            inputs.lighting.expectedPrefilteredEnvironmentView =
                prefilteredEnvironmentView;
            inputs.lighting.expectedBRDFLUTView = brdfLUTView;
            return true;
        }

        [[nodiscard]] RVX::RHITexture* GetAmbientOcclusionTexture() const
        {
            return ambientOcclusion.Get();
        }

        bool EnableLocalShadowAtlas(FakeDevice& device,
                                    RVX::PipelineCache& pipelineCache)
        {
            RVX::LightConstants constants;
            constants.localShadowPageCount = 8u;
            constants.localShadowInvResolution = 1.0f / 32.0f;
            void* const mappedConstants = lightConstants->Map();
            if (mappedConstants == nullptr)
            {
                return false;
            }
            std::memcpy(mappedConstants, &constants, sizeof(constants));
            lightConstants->Unmap();

            const RVX::FrameLightResources sourceResources{
                lightConstants.Get(), pointLights.Get(), spotLights.Get(),
                clusterConstants.Get(), clusterData.Get(),
                clusterLightIndices.Get()};
            RVX::FrozenFrameLightResources frozen;
            if (!pipelineCache.FreezeFrameLightResources(
                    sourceResources, frozen))
            {
                return false;
            }
            inputs.lighting.frozenLightResources = std::move(frozen);
            inputs.lighting.lightConstants = graph.ImportBuffer(
                inputs.lighting.frozenLightResources.lightConstantsBuffer,
                RVX::RHIResourceState::ConstantBuffer);
            inputs.lighting.pointLights = graph.ImportBuffer(
                inputs.lighting.frozenLightResources.pointLightsBuffer,
                RVX::RHIResourceState::ShaderResource);
            inputs.lighting.spotLights = graph.ImportBuffer(
                inputs.lighting.frozenLightResources.spotLightsBuffer,
                RVX::RHIResourceState::ShaderResource);
            inputs.lighting.clusterConstants = graph.ImportBuffer(
                inputs.lighting.frozenLightResources.clusterConstantsBuffer,
                RVX::RHIResourceState::ConstantBuffer);
            inputs.lighting.clusterData = graph.ImportBuffer(
                inputs.lighting.frozenLightResources.clusterBuffer,
                RVX::RHIResourceState::ShaderResource);
            inputs.lighting.clusterLightIndices = graph.ImportBuffer(
                inputs.lighting.frozenLightResources.clusterLightIndexBuffer,
                RVX::RHIResourceState::ShaderResource);

            RVX::RHITextureDesc atlasDesc = RVX::RHITextureDesc::DepthStencil(
                32, 32, RVX::RHIFormat::D32_FLOAT);
            atlasDesc.arraySize = 8;
            atlasDesc.debugName = "DeferredLightingValidationLocalShadowAtlas";
            localShadowAtlas = device.CreateTexture(atlasDesc);
            if (!localShadowAtlas)
            {
                return false;
            }
            inputs.lighting.localShadowEnabled = true;
            inputs.lighting.localShadowAtlas = graph.ImportTexture(
                localShadowAtlas, RVX::RHIResourceState::ShaderResource);
            inputs.lighting.localShadowPlanIdentity = 0x51A0u;
            inputs.lighting.localShadowAtlasPlanIdentity = 0xA71A5u;
            inputs.lighting.localShadowAtlasGeneration = 1u;
            inputs.lighting.localShadowPageCount = 8u;
            inputs.lighting.localShadowPageResolution = 32u;
            inputs.lighting.localShadowPageCapacity = 8u;
            return inputs.lighting.localShadowAtlas.IsValid();
        }

        [[nodiscard]] RVX::RHITexture* GetLocalShadowAtlasTexture() const
        {
            return localShadowAtlas.Get();
        }

    private:
        RVX::RHITextureRef gBuffer0;
        RVX::RHITextureRef gBuffer1;
        RVX::RHITextureRef gBuffer2;
        RVX::RHITextureRef gBuffer3;
        RVX::RHITextureRef deviceDepth;
        RVX::RHITextureRef hdrSceneColor;
        RVX::RHITextureRef baseIndirectSpecular;
        RVX::RHITextureRef specularResponse;
        RVX::RHITextureRef reflectionGuide;
        RVX::RHITextureRef ambientOcclusion;
        RVX::RHITextureRef directionalShadow;
        RVX::RHITextureViewRef directionalShadowView;
        RVX::RHITextureRef irradiance;
        RVX::RHITextureRef prefilteredEnvironment;
        RVX::RHITextureRef brdfLUT;
        RVX::RHITextureRef localShadowAtlas;
        RVX::RHITextureViewRef irradianceView;
        RVX::RHITextureViewRef prefilteredEnvironmentView;
        RVX::RHITextureViewRef brdfLUTView;
    };

    void WriteTextFile(const fs::path& path, const std::string& contents)
    {
        fs::create_directories(path.parent_path());
        std::ofstream file(path, std::ios::trunc);
        file << contents;
    }

    std::string ReadTextFile(const fs::path& path)
    {
        std::ifstream file(path);
        std::ostringstream contents;
        contents << file.rdbuf();
        return contents.str();
    }

    ::testing::AssertionResult SourceContainsInOrder(
        std::string_view source, std::initializer_list<std::string_view> fragments)
    {
        size_t next = 0;
        for (const std::string_view fragment : fragments)
        {
            const size_t found = source.find(fragment, next);
            if (found == std::string_view::npos)
            {
                return ::testing::AssertionFailure()
                    << "Expected source fragment after offset " << next << ": " << fragment;
            }
            next = found + fragment.size();
        }
        return ::testing::AssertionSuccess();
    }

    bool TryParseDecimalToken(std::string token, uint32_t& outValue)
    {
        while (!token.empty() && (token.back() == ';' || token.back() == 'u' || token.back() == 'U'))
        {
            token.pop_back();
        }

        if (token.empty())
        {
            return false;
        }

        uint64_t parsedValue = 0;
        for (char ch : token)
        {
            if (ch < '0' || ch > '9')
            {
                return false;
            }

            parsedValue = parsedValue * 10u + static_cast<uint64_t>(ch - '0');
            if (parsedValue > std::numeric_limits<uint32_t>::max())
            {
                return false;
            }
        }

        outValue = static_cast<uint32_t>(parsedValue);
        return true;
    }

    bool TryReadTokenAfterMarker(const std::string& source, const std::string& marker, std::string& outToken)
    {
        const size_t markerOffset = source.find(marker);
        if (markerOffset == std::string::npos)
        {
            return false;
        }

        size_t tokenBegin = markerOffset + marker.size();
        while (tokenBegin < source.size() && (source[tokenBegin] == ' ' || source[tokenBegin] == '\t'))
        {
            ++tokenBegin;
        }

        size_t tokenEnd = tokenBegin;
        while (tokenEnd < source.size() &&
               source[tokenEnd] != ' ' &&
               source[tokenEnd] != '\t' &&
               source[tokenEnd] != '\r' &&
               source[tokenEnd] != '\n')
        {
            ++tokenEnd;
        }

        if (tokenEnd == tokenBegin)
        {
            return false;
        }

        outToken = source.substr(tokenBegin, tokenEnd - tokenBegin);
        return true;
    }

    bool TryReadCppBindingConstant(const std::string& source, const char* name, uint32_t& outValue)
    {
        std::string token;
        if (!TryReadTokenAfterMarker(source, std::string("constexpr uint32 ") + name + " = ", token))
        {
            return false;
        }

        return TryParseDecimalToken(token, outValue);
    }

    bool TryReadHLSLRegisterDefine(const std::string& source, const char* name, uint32_t& outValue)
    {
        std::string token;
        if (!TryReadTokenAfterMarker(source, std::string("#define ") + name + " ", token))
        {
            return false;
        }

        if (token.size() < 2u || (token[0] != 't' && token[0] != 'u' && token[0] != 'b'))
        {
            return false;
        }

        return TryParseDecimalToken(token.substr(1), outValue);
    }

    bool TryReadHLSLUintDefine(const std::string& source, const char* name, uint32_t& outValue)
    {
        std::string token;
        if (!TryReadTokenAfterMarker(source, std::string("#define ") + name + " ", token))
        {
            return false;
        }

        return TryParseDecimalToken(token, outValue);
    }

    std::string TrimExpression(std::string expression)
    {
        size_t begin = 0;
        while (begin < expression.size() && (expression[begin] == ' ' || expression[begin] == '\t'))
        {
            ++begin;
        }

        size_t end = expression.size();
        while (end > begin &&
               (expression[end - 1u] == ' ' ||
                expression[end - 1u] == '\t' ||
                expression[end - 1u] == ',' ||
                expression[end - 1u] == ';'))
        {
            --end;
        }

        return expression.substr(begin, end - begin);
    }

    bool TryReadExpressionAfterMarker(const std::string& source,
                                      const std::string& marker,
                                      std::string& outExpression)
    {
        const size_t markerOffset = source.find(marker);
        if (markerOffset == std::string::npos)
        {
            return false;
        }

        size_t expressionBegin = markerOffset + marker.size();
        while (expressionBegin < source.size() &&
               (source[expressionBegin] == ' ' || source[expressionBegin] == '\t'))
        {
            ++expressionBegin;
        }

        size_t expressionEnd = expressionBegin;
        while (expressionEnd < source.size() &&
               source[expressionEnd] != ',' &&
               source[expressionEnd] != ';' &&
               source[expressionEnd] != '\r' &&
               source[expressionEnd] != '\n')
        {
            ++expressionEnd;
        }

        outExpression = TrimExpression(source.substr(expressionBegin, expressionEnd - expressionBegin));
        return !outExpression.empty();
    }

    bool TryParseUintLiteral(std::string token, uint32_t& outValue)
    {
        token = TrimExpression(token);
        while (!token.empty() && (token.back() == 'u' || token.back() == 'U'))
        {
            token.pop_back();
        }

        if (token.empty())
        {
            return false;
        }

        if (token.size() > 2u && token[0] == '0' && (token[1] == 'x' || token[1] == 'X'))
        {
            uint64_t parsedValue = 0;
            bool hasDigit = false;
            for (size_t index = 2u; index < token.size(); ++index)
            {
                const char ch = token[index];
                uint32_t digit = 0;
                if (ch >= '0' && ch <= '9')
                {
                    digit = static_cast<uint32_t>(ch - '0');
                }
                else if (ch >= 'a' && ch <= 'f')
                {
                    digit = static_cast<uint32_t>(ch - 'a') + 10u;
                }
                else if (ch >= 'A' && ch <= 'F')
                {
                    digit = static_cast<uint32_t>(ch - 'A') + 10u;
                }
                else
                {
                    return false;
                }

                hasDigit = true;
                parsedValue = parsedValue * 16u + digit;
                if (parsedValue > std::numeric_limits<uint32_t>::max())
                {
                    return false;
                }
            }

            if (!hasDigit)
            {
                return false;
            }

            outValue = static_cast<uint32_t>(parsedValue);
            return true;
        }

        return TryParseDecimalToken(token, outValue);
    }

    bool TryEvaluateUintExpression(const std::string& expression, uint32_t& outValue)
    {
        const size_t shiftOffset = expression.find("<<");
        if (shiftOffset == std::string::npos)
        {
            return TryParseUintLiteral(expression, outValue);
        }

        uint32_t left = 0;
        uint32_t shift = 0;
        if (!TryParseUintLiteral(expression.substr(0, shiftOffset), left) ||
            !TryParseUintLiteral(expression.substr(shiftOffset + 2u), shift) ||
            shift >= 32u)
        {
            return false;
        }

        const uint64_t shifted = static_cast<uint64_t>(left) << shift;
        if (shifted > std::numeric_limits<uint32_t>::max())
        {
            return false;
        }

        outValue = static_cast<uint32_t>(shifted);
        return true;
    }

    bool TryReadCppEnumValue(const std::string& source,
                             const char* enumName,
                             const char* valueName,
                             uint32_t& outValue)
    {
        const size_t enumOffset = source.find(std::string("enum class ") + enumName);
        if (enumOffset == std::string::npos)
        {
            return false;
        }

        const size_t bodyBegin = source.find('{', enumOffset);
        if (bodyBegin == std::string::npos)
        {
            return false;
        }

        const size_t bodyEnd = source.find("};", bodyBegin);
        if (bodyEnd == std::string::npos)
        {
            return false;
        }

        const std::string enumBody = source.substr(bodyBegin, bodyEnd - bodyBegin);
        std::string expression;
        if (!TryReadExpressionAfterMarker(enumBody, std::string(valueName) + " = ", expression))
        {
            return false;
        }

        return TryEvaluateUintExpression(expression, outValue);
    }
    bool TryReadCppConstUintExpression(const std::string& source, const char* name, uint32_t& outValue)
    {
        std::string expression;
        if (!TryReadExpressionAfterMarker(source, std::string("constexpr uint32 ") + name + " = ", expression))
        {
            return false;
        }

        return TryEvaluateUintExpression(expression, outValue);
    }

    bool TryReadHLSLStaticUintExpression(const std::string& source, const char* name, uint32_t& outValue)
    {
        std::string expression;
        if (!TryReadExpressionAfterMarker(source, std::string("static const uint ") + name + " = ", expression))
        {
            return false;
        }

        return TryEvaluateUintExpression(expression, outValue);
    }

    fs::path CopyShaderDirectoryToTemp(const fs::path& destinationRoot)
    {
        const fs::path source = FindShaderDirectory();
        EXPECT_FALSE(source.empty());
        const fs::path destination = destinationRoot / "Shaders";
        fs::create_directories(destination);
        fs::copy(source,
                 destination,
                 fs::copy_options::recursive | fs::copy_options::overwrite_existing);
        return destination;
    }

    void ReplaceManifestFieldValue(const fs::path& manifestPath,
                                   const std::string& key,
                                   const std::string& replacementValue)
    {
        std::string manifest = ReadTextFile(manifestPath);
        const std::string prefix = key + "=";
        const size_t fieldOffset = manifest.find(prefix);
        ASSERT_NE(fieldOffset, std::string::npos);

        const size_t valueOffset = fieldOffset + prefix.size();
        const size_t lineEnd = manifest.find('\n', valueOffset);
        ASSERT_NE(lineEnd, std::string::npos);

        manifest.replace(valueOffset, lineEnd - valueOffset, replacementValue);
        WriteTextFile(manifestPath, manifest);
    }

    void RemoveManifestField(const fs::path& manifestPath,
                             const std::string& key)
    {
        std::string manifest = ReadTextFile(manifestPath);
        const std::string prefix = key + "=";
        const size_t fieldOffset = manifest.find(prefix);
        ASSERT_NE(fieldOffset, std::string::npos);
        ASSERT_TRUE(fieldOffset == 0 || manifest[fieldOffset - 1] == '\n');

        const size_t lineEnd = manifest.find('\n', fieldOffset);
        ASSERT_NE(lineEnd, std::string::npos);
        manifest.erase(fieldOffset, lineEnd - fieldOffset + 1);
        WriteTextFile(manifestPath, manifest);
    }

    RVX::PipelineCacheConfig ConfigWithManifest(const fs::path& manifestDirectory)
    {
        RVX::PipelineCacheConfig config;
        config.manifestDirectory = manifestDirectory;
        return config;
    }

    const FakeBuffer* FindCapturedBuffer(const FakeDevice& device, const char* debugName)
    {
        for (size_t i = 0; i < device.capturedBufferDescs.size(); ++i)
        {
            const char* capturedName = device.capturedBufferDescs[i].debugName;
            if (capturedName && std::strcmp(capturedName, debugName) == 0)
            {
                return device.capturedBuffers[i];
            }
        }
        return nullptr;
    }

    /** Every update of the view constants writes into a new buffer. */
    const FakeBuffer* FindLatestViewConstantBuffer(const FakeDevice& device)
    {
        for (size_t i = device.capturedBufferDescs.size(); i-- > 0;)
        {
            const char* capturedName = device.capturedBufferDescs[i].debugName;
            if (capturedName && std::strcmp(capturedName, "ViewConstantBuffer") == 0)
            {
                return device.capturedBuffers[i];
            }
        }
        return nullptr;
    }

    struct LightingBindingTestResources
    {
        RVX::RHIBufferRef lightConstants;
        RVX::RHIBufferRef pointLights;
        RVX::RHIBufferRef spotLights;
        RVX::RHIBufferRef clusterConstants;
        RVX::RHIBufferRef clusterData;
        RVX::RHIBufferRef clusterLightIndices;
        RVX::RHITextureRef directionalShadowTexture;
        RVX::RHITextureViewRef directionalShadowView;
        RVX::RHITextureRef irradianceTexture;
        RVX::RHITextureViewRef irradianceView;
        RVX::RHITextureRef prefilteredTexture;
        RVX::RHITextureViewRef prefilteredView;
        RVX::RHITextureRef brdfLUTTexture;
        RVX::RHITextureViewRef brdfLUTView;
        RVX::RHITextureRef rayTracedShadowTexture;
        RVX::RHITextureViewRef rayTracedShadowView;

        bool Create(FakeDevice& device, const char* debugPrefix)
        {
            RVX::RHIBufferDesc lightConstantsDesc;
            lightConstantsDesc.size =
                (sizeof(RVX::LightConstants) + 255u) & ~RVX::uint64{255u};
            lightConstantsDesc.usage = RVX::RHIBufferUsage::Constant;
            lightConstantsDesc.memoryType = RVX::RHIMemoryType::Upload;
            lightConstantsDesc.debugName = debugPrefix;
            lightConstants = device.CreateBuffer(lightConstantsDesc);

            RVX::RHIBufferDesc pointLightsDesc;
            pointLightsDesc.size = sizeof(RVX::GPUPointLight);
            pointLightsDesc.usage = RVX::RHIBufferUsage::Structured |
                RVX::RHIBufferUsage::ShaderResource;
            pointLightsDesc.memoryType = RVX::RHIMemoryType::Upload;
            pointLightsDesc.stride = sizeof(RVX::GPUPointLight);
            pointLightsDesc.debugName = debugPrefix;
            pointLights = device.CreateBuffer(pointLightsDesc);

            RVX::RHIBufferDesc spotLightsDesc;
            spotLightsDesc.size = sizeof(RVX::GPUSpotLight);
            spotLightsDesc.usage = RVX::RHIBufferUsage::Structured |
                RVX::RHIBufferUsage::ShaderResource;
            spotLightsDesc.memoryType = RVX::RHIMemoryType::Upload;
            spotLightsDesc.stride = sizeof(RVX::GPUSpotLight);
            spotLightsDesc.debugName = debugPrefix;
            spotLights = device.CreateBuffer(spotLightsDesc);

            RVX::RHIBufferDesc clusterConstantsDesc;
            clusterConstantsDesc.size = 256;
            clusterConstantsDesc.usage = RVX::RHIBufferUsage::Constant;
            clusterConstantsDesc.memoryType = RVX::RHIMemoryType::Upload;
            clusterConstantsDesc.debugName = debugPrefix;
            clusterConstants = device.CreateBuffer(clusterConstantsDesc);

            RVX::RHIBufferDesc clusterDataDesc;
            clusterDataDesc.size = sizeof(RVX::GPUCluster);
            clusterDataDesc.usage = RVX::RHIBufferUsage::Structured |
                RVX::RHIBufferUsage::ShaderResource;
            clusterDataDesc.memoryType = RVX::RHIMemoryType::Upload;
            clusterDataDesc.stride = sizeof(RVX::GPUCluster);
            clusterDataDesc.debugName = debugPrefix;
            clusterData = device.CreateBuffer(clusterDataDesc);

            RVX::RHIBufferDesc clusterLightIndexDesc;
            clusterLightIndexDesc.size = sizeof(RVX::LightIndex);
            clusterLightIndexDesc.usage = RVX::RHIBufferUsage::Structured |
                RVX::RHIBufferUsage::ShaderResource;
            clusterLightIndexDesc.memoryType = RVX::RHIMemoryType::Upload;
            clusterLightIndexDesc.stride = sizeof(RVX::LightIndex);
            clusterLightIndexDesc.debugName = debugPrefix;
            clusterLightIndices = device.CreateBuffer(clusterLightIndexDesc);

            RVX::RHITextureDesc shadowDesc = RVX::RHITextureDesc::DepthStencil(
                32, 32, RVX::RHIFormat::D32_FLOAT);
            shadowDesc.arraySize = RVX::RVX_MAX_DIRECTIONAL_SHADOW_CASCADES;
            shadowDesc.debugName = debugPrefix;
            directionalShadowTexture = device.CreateTexture(shadowDesc);
            RVX::RHITextureViewDesc shadowViewDesc;
            shadowViewDesc.format = RVX::RHIFormat::D32_FLOAT;
            shadowViewDesc.dimension = RVX::RHITextureDimension::Texture2D;
            shadowViewDesc.subresourceRange = RVX::RHISubresourceRange::All();
            shadowViewDesc.subresourceRange.aspect = RVX::RHITextureAspect::Depth;
            shadowViewDesc.type = RVX::RHITextureViewType::ShaderResource;
            if (directionalShadowTexture)
            {
                directionalShadowView = device.CreateTextureView(
                    directionalShadowTexture.Get(), shadowViewDesc);
            }

            RVX::RHITextureDesc cubeDesc = RVX::RHITextureDesc::Texture2D(
                4, 4, RVX::RHIFormat::RGBA16_FLOAT);
            cubeDesc.dimension = RVX::RHITextureDimension::TextureCube;
            cubeDesc.debugName = debugPrefix;
            irradianceTexture = device.CreateTexture(cubeDesc);
            prefilteredTexture = device.CreateTexture(cubeDesc);
            RVX::RHITextureViewDesc cubeViewDesc;
            cubeViewDesc.dimension = RVX::RHITextureDimension::TextureCube;
            cubeViewDesc.type = RVX::RHITextureViewType::ShaderResource;
            if (irradianceTexture)
            {
                irradianceView = device.CreateTextureView(
                    irradianceTexture.Get(), cubeViewDesc);
            }
            if (prefilteredTexture)
            {
                prefilteredView = device.CreateTextureView(
                    prefilteredTexture.Get(), cubeViewDesc);
            }

            RVX::RHITextureDesc lutDesc = RVX::RHITextureDesc::Texture2D(
                4, 4, RVX::RHIFormat::RGBA16_FLOAT);
            lutDesc.debugName = debugPrefix;
            brdfLUTTexture = device.CreateTexture(lutDesc);
            RVX::RHITextureViewDesc lutViewDesc;
            lutViewDesc.dimension = RVX::RHITextureDimension::Texture2D;
            lutViewDesc.type = RVX::RHITextureViewType::ShaderResource;
            if (brdfLUTTexture)
            {
                brdfLUTView = device.CreateTextureView(brdfLUTTexture.Get(), lutViewDesc);
            }

            RVX::RHITextureDesc rayTracedShadowDesc = RVX::RHITextureDesc::Texture2D(
                32, 32, RVX::RHIFormat::R32_FLOAT);
            rayTracedShadowDesc.debugName = debugPrefix;
            rayTracedShadowTexture = device.CreateTexture(rayTracedShadowDesc);
            RVX::RHITextureViewDesc rayTracedShadowViewDesc;
            rayTracedShadowViewDesc.dimension = RVX::RHITextureDimension::Texture2D;
            rayTracedShadowViewDesc.type = RVX::RHITextureViewType::ShaderResource;
            if (rayTracedShadowTexture)
            {
                rayTracedShadowView = device.CreateTextureView(
                    rayTracedShadowTexture.Get(), rayTracedShadowViewDesc);
            }

            return lightConstants && pointLights && spotLights && clusterConstants &&
                clusterData && clusterLightIndices && directionalShadowTexture &&
                directionalShadowView && irradianceTexture && irradianceView &&
                prefilteredTexture && prefilteredView && brdfLUTTexture && brdfLUTView;
        }

        RVX::FrameLightResources GetSourceResources() const noexcept
        {
            return RVX::FrameLightResources{
                lightConstants.Get(), pointLights.Get(), spotLights.Get(),
                clusterConstants.Get(), clusterData.Get(),
                clusterLightIndices.Get()};
        }

        RVX::LightingBindingSnapshotRequest MakeRequest(
            RVX::PipelineCache& cache,
            RVX::uint64 lightingPlanIdentity) const
        {
            RVX::LightingBindingSnapshotRequest request;
            request.lightingPlanIdentity = lightingPlanIdentity;
            static_cast<void>(cache.FreezeFrameLightResources(
                GetSourceResources(), request.frozenLightResources));
            request.directionalShadow.enabled = true;
            request.directionalShadow.shadowMapView = directionalShadowView.Get();
            request.rayTracedShadow.enabled = false;
            request.environmentIBL.enabled = true;
            request.environmentIBL.irradianceView = irradianceView.Get();
            request.environmentIBL.prefilteredEnvironmentView = prefilteredView.Get();
            request.environmentIBL.brdfLUTView = brdfLUTView.Get();
            return request;
        }

        void ReleaseExternalOwners()
        {
            lightConstants.Reset();
            pointLights.Reset();
            spotLights.Reset();
            clusterConstants.Reset();
            clusterData.Reset();
            clusterLightIndices.Reset();
            directionalShadowView.Reset();
            directionalShadowTexture.Reset();
            irradianceView.Reset();
            irradianceTexture.Reset();
            prefilteredView.Reset();
            prefilteredTexture.Reset();
            brdfLUTView.Reset();
            brdfLUTTexture.Reset();
            rayTracedShadowView.Reset();
            rayTracedShadowTexture.Reset();
        }
    };

    RVX::ViewData MakeLightingBindingSnapshotView()
    {
        RVX::ViewData view;
        view.directionalShadowEnabled = 1;
        view.directionalShadowCascadeCount = 1;
        view.textureIBLEnabled = 1;
        return view;
    }
}

TEST_F(PipelineCacheValidationFixture, PipelineStateStoreInvalidatesOnlySelectedStates)
{
    RVX::PipelineStateStore store;
    const RVX::RHIPipelineRef graphics = RVX::MakeRef<FakePipeline>();
    const RVX::RHIPipelineRef compute = RVX::MakeRef<FakePipeline>(true);
    EXPECT_EQ(store.Find(101), nullptr);
    store.Store(101, graphics);
    store.Store(202, compute);
    ASSERT_NE(store.Find(101), nullptr);
    EXPECT_EQ(store.Find(101)->Get(), graphics.Get());

    store.RemoveMatching([](const RVX::RHIPipelineRef& pipeline)
    {
        return pipeline && pipeline->IsCompute();
    });
    EXPECT_EQ(store.Find(202), nullptr);
    ASSERT_NE(store.Find(101), nullptr);
    EXPECT_EQ(store.Find(101)->Get(), graphics.Get());
}

TEST_F(PipelineCacheValidationFixture, PipelineStateStoreReplacementPreservesCapturedState)
{
    RVX::PipelineStateStore store;
    RVX::RHIPipelineRef original = RVX::MakeRef<FakePipeline>();
    store.Store(303, original);
    const RVX::RHIPipelineRef recorded = *store.Find(303);
    original.Reset();
    store.Store(303, RVX::MakeRef<FakePipeline>(true));
    ASSERT_NE(store.Find(303), nullptr);
    EXPECT_TRUE((*store.Find(303))->IsCompute());
    store.Clear();
    EXPECT_EQ(store.Find(303), nullptr);
    ASSERT_TRUE(recorded);
    EXPECT_FALSE(recorded->IsCompute());
}

TEST_F(PipelineCacheValidationFixture, AdaptiveDiffuseGIRequiresAnIndependentPlannerUAVBudget)
{
    using namespace RVX;
    for (auto backend : {RHIBackendType::DX12, RHIBackendType::Vulkan})
    {
        SCOPED_TRACE(static_cast<int>(backend));
        FakeDevice device(backend);
        auto& caps = device.EnableSceneGI();
        SceneGIProgramProvider provider;
        RenderShaderProgramLoader loader(provider, "Shaders");
        PipelineStateStore store;
        auto pipelines = CreateRayTracingPipelines();
        pipelines->Configure(device, loader, store, "Shaders", RHIFormat::RGBA16_FLOAT, {}, {});
        pipelines->SetReady();
        const auto reject = [&]
        {
            EXPECT_FALSE(SupportsAdaptiveSceneGI(caps));
            EXPECT_FALSE(pipelines->GetAdaptiveDiffuseGIPipeline());
            EXPECT_FALSE(pipelines->GetSceneGIAdaptivePlan8Pipeline());
            EXPECT_TRUE(provider.requests.empty());
            EXPECT_TRUE(device.capturedSetLayouts.empty());
        };
        caps.supportsComputePipeline = true;
        ASSERT_TRUE(SupportsSceneGIProbe8(caps));
        reject();
        if (backend == RHIBackendType::DX12)
            caps.dx12.maxUnorderedAccessViews = 3;
        else
            caps.vulkan.maxStorageImages = 2;
        caps.supportsComputePipeline = false;
        reject();
        caps.supportsComputePipeline = true;
        caps.supportsRaytracingPipeline = false;
        reject();
        caps.supportsRaytracingPipeline = true;
        caps.maxDescriptorSets = 2;
        reject();
        caps.maxDescriptorSets = 3;
        ASSERT_TRUE(SupportsAdaptiveSceneGI(caps));
        EXPECT_FALSE(SupportsSurfaceSceneGI(caps));
        EXPECT_FALSE(SupportsRadianceSceneGI(caps));
        ASSERT_TRUE(pipelines->GetSceneGIAdaptivePlan8Pipeline());
        EXPECT_FALSE(pipelines->GetAdaptiveDiffuseGIShaderTable());
        EXPECT_FALSE(pipelines->GetSceneGIProbePlan8SetLayout());
        ASSERT_TRUE(pipelines->GetAdaptiveDiffuseGIPipeline());
        EXPECT_FALSE(pipelines->GetGatherDiffuseGIShaderTable());
        EXPECT_EQ(provider.requests.size(), 5u);
    }
}

TEST_F(PipelineCacheValidationFixture, AdaptiveDiffuseGIKeepsDistinctPlanTraceAndSubmissionDependencies)
{
    using namespace RVX;
    using Kind = RayTracingPipelineKind;
    using Type = RHIBindingType;
    for (auto backend : {RHIBackendType::DX12, RHIBackendType::Vulkan})
    {
        SCOPED_TRACE(static_cast<int>(backend));
        FakeDevice device(backend);
        auto& caps = device.EnableSceneGI();
        caps.supportsComputePipeline = true;
        caps.dx12.maxUnorderedAccessViews = 3;
        caps.vulkan.maxStorageImages = 2;
        SceneGIProgramProvider provider;
        RenderShaderProgramLoader loader(provider, "Shaders");
        PipelineStateStore store;
        auto pipelines = CreateRayTracingPipelines();
        const auto configure = [&]
        {
            pipelines->Configure(device, loader, store, "Shaders", RHIFormat::RGBA16_FLOAT, {}, {});
            pipelines->SetReady();
        };
        configure();
        RHIPipelineRef trace(pipelines->GetAdaptiveDiffuseGIPipeline());
        ASSERT_TRUE(trace);
        EXPECT_EQ(device.scenePayloadSize, 128u);
        EXPECT_EQ(device.sceneAttributeSize, 8u);
        EXPECT_EQ(device.sceneRecursionDepth, 1u);
        ASSERT_TRUE(pipelines->GetAdaptiveDiffuseGIShaderTable());
        EXPECT_EQ(pipelines->GetAdaptiveDiffuseGIShaderTable()->GetRayTracingPipeline(), trace.Get());
        EXPECT_FALSE(pipelines->GetSceneGIAdaptivePlan8SetLayout());
        RHIPipelineRef plan(pipelines->GetSceneGIAdaptivePlan8Pipeline());
        ASSERT_TRUE(plan);
        EXPECT_TRUE(plan->IsCompute());
        ASSERT_EQ(provider.requests.size(), 5u);
        EXPECT_EQ(provider.requests[4].logicalAssetId, "RayTracing/SceneGIAdaptivePlan8.hlsl");
        EXPECT_EQ(provider.requests[4].entryPoint, "CSMain");
        EXPECT_EQ(provider.requests[4].stage, RHIShaderStage::Compute);
        EXPECT_EQ(provider.requests[4].backend, backend);
        const auto traceDeps = pipelines->GetDependencies(Kind::AdaptiveDiffuseGI);
        const auto planDeps = pipelines->GetDependencies(Kind::SceneGIAdaptivePlan8);
        ASSERT_TRUE(traceDeps.layout);
        ASSERT_EQ(traceDeps.layout->GetDescriptorSetLayouts().size(), 3u);
        ASSERT_TRUE(planDeps.layout);
        ASSERT_EQ(planDeps.layout->GetDescriptorSetLayouts().size(), 1u);
        ASSERT_EQ(device.capturedComputePipelines.size(), 1u);
        ASSERT_TRUE(planDeps.shaders[0]);
        EXPECT_EQ(planDeps.shaders[0].Get(), device.capturedComputePipelines[0].computeShader);
        EXPECT_EQ(planDeps.layout.Get(), device.capturedComputePipelines[0].pipelineLayout);
        auto* set = pipelines->GetSceneGIAdaptivePlan8SetLayout();
        ASSERT_TRUE(set);
        EXPECT_EQ(set, planDeps.setLayouts[0].Get());
        EXPECT_EQ(set, planDeps.layout->GetDescriptorSetLayouts()[0]);
        const std::array expected{
            Type::SampledTexture, Type::SampledTexture, Type::SampledTexture, Type::SampledTexture,
            Type::SampledTexture, Type::ShaderResourceBuffer, Type::UniformBuffer, Type::StorageTexture,
            Type::StorageBuffer, Type::SampledTexture, Type::StorageTexture};
        const auto& bindings = set->GetEntries();
        ASSERT_EQ(bindings.size(), expected.size());
        for (size_t i = 0; i < expected.size(); ++i)
        {
            EXPECT_EQ(bindings[i].binding, i);
            EXPECT_EQ(bindings[i].type, expected[i]);
            EXPECT_EQ(bindings[i].count, 1u);
            EXPECT_EQ(bindings[i].visibility, RHIShaderStage::Compute);
        }

        auto* gather = pipelines->GetGatherDiffuseGIPipeline();
        auto* basePlan = pipelines->GetSceneGIProbePlan8Pipeline();
        ASSERT_TRUE(gather);
        ASSERT_TRUE(basePlan);
        EXPECT_NE(trace.Get(), gather);
        EXPECT_NE(plan.Get(), basePlan);
        EXPECT_NE(pipelines->GetAdaptiveDiffuseGIShaderTable(), pipelines->GetGatherDiffuseGIShaderTable());
        ASSERT_TRUE(pipelines->GetSceneGIProbePlan8SetLayout());
        EXPECT_NE(pipelines->GetSceneGIProbePlan8SetLayout(), set);
        EXPECT_EQ(pipelines->GetSceneGIProbePlan8SetLayout()->GetEntries().size(), 9u);
        const auto original = pipelines->GetDependencies(Kind::GatherDiffuseGI);
        EXPECT_NE(original.layout.Get(), traceDeps.layout.Get());
        for (size_t i = 0; i < traceDeps.shaders.size(); ++i)
        {
            ASSERT_TRUE(traceDeps.shaders[i]);
            ASSERT_TRUE(original.shaders[i]);
            EXPECT_NE(traceDeps.shaders[i].Get(), original.shaders[i].Get());
            EXPECT_EQ(provider.requests[i].logicalAssetId, "RayTracing/AdaptiveDiffuseGI.hlsl");
            EXPECT_EQ(provider.requests[i].backend, backend);
            EXPECT_EQ(traceDeps.shaders[i]->GetEntryPoint(), original.shaders[i]->GetEntryPoint());
            EXPECT_EQ(traceDeps.shaders[i]->GetStage(), original.shaders[i]->GetStage());
        }
        EXPECT_FALSE(pipelines->GetAdaptiveDiffuseGISetLayout(3));
        for (uint32 i = 0; i < 3; ++i)
        {
            auto* layout = pipelines->GetAdaptiveDiffuseGISetLayout(i);
            ASSERT_TRUE(layout);
            ASSERT_TRUE(original.setLayouts[i]);
            EXPECT_NE(layout, original.setLayouts[i].Get());
            EXPECT_EQ(layout, traceDeps.setLayouts[i].Get());
            EXPECT_EQ(layout, traceDeps.layout->GetDescriptorSetLayouts()[i]);
            const auto& actual = layout->GetEntries();
            const auto& base = original.setLayouts[i]->GetEntries();
            ASSERT_EQ(actual.size(), i == 0 ? 18u : i == 1 ? 1u : 4u);
            ASSERT_EQ(actual.size(), base.size());
            for (size_t j = 0; j < actual.size(); ++j)
            {
                EXPECT_EQ(actual[j].binding, base[j].binding);
                EXPECT_EQ(actual[j].type, base[j].type);
                EXPECT_EQ(actual[j].count, base[j].count);
                EXPECT_EQ(actual[j].visibility, RHIShaderStage::AllRayTracing);
            }
        }
        EXPECT_EQ(pipelines->GetAdaptiveDiffuseGIPipeline(), trace.Get());
        EXPECT_EQ(pipelines->GetSceneGIAdaptivePlan8Pipeline(), plan.Get());
        EXPECT_EQ(device.rayTracingPipelineCreateCount, 2u);
        EXPECT_EQ(device.shaderTableCreateCount, 2u);
        EXPECT_EQ(device.capturedComputePipelines.size(), 2u);
        EXPECT_EQ(provider.requests.size(), 10u);
        pipelines->Reset();
        EXPECT_FALSE(pipelines->GetAdaptiveDiffuseGIShaderTable());
        EXPECT_FALSE(pipelines->GetSceneGIAdaptivePlan8SetLayout());
        EXPECT_FALSE(pipelines->GetDependencies(Kind::AdaptiveDiffuseGI).layout);
        EXPECT_FALSE(pipelines->GetDependencies(Kind::SceneGIAdaptivePlan8).layout);
        for (uint32 i = 0; i < 3; ++i)
            EXPECT_FALSE(pipelines->GetAdaptiveDiffuseGISetLayout(i));
        configure();
        ASSERT_TRUE(pipelines->GetAdaptiveDiffuseGIPipeline());
        ASSERT_TRUE(pipelines->GetSceneGIAdaptivePlan8Pipeline());
        EXPECT_NE(trace.Get(), pipelines->GetAdaptiveDiffuseGIPipeline());
        EXPECT_NE(plan.Get(), pipelines->GetSceneGIAdaptivePlan8Pipeline());
        EXPECT_NE(traceDeps.setLayouts[0].Get(), pipelines->GetAdaptiveDiffuseGISetLayout(0));
        EXPECT_NE(planDeps.setLayouts[0].Get(), pipelines->GetSceneGIAdaptivePlan8SetLayout());
        EXPECT_EQ(provider.requests.size(), 15u);
    }
}

TEST_F(PipelineCacheValidationFixture, AdaptiveDiffuseGIRejectsMixedLayoutsAndRetriesWithoutPartialState)
{
    using namespace RVX;
    using Kind = RayTracingPipelineKind;
    using Fault = SceneGIProgramProvider::Fault;
    for (auto backend : {RHIBackendType::DX12, RHIBackendType::Vulkan})
    {
        SCOPED_TRACE(static_cast<int>(backend));
        FakeDevice device(backend);
        auto& caps = device.EnableSceneGI();
        caps.supportsComputePipeline = true;
        caps.dx12.maxUnorderedAccessViews = 3;
        caps.vulkan.maxStorageImages = 2;
        SceneGIProgramProvider provider;
        RenderShaderProgramLoader loader(provider, "Shaders");
        PipelineStateStore store;
        std::string error;
        auto pipelines = CreateRayTracingPipelines();
        pipelines->Configure(device, loader, store, "Shaders", RHIFormat::RGBA16_FLOAT,
                             [&](std::string message) { error = std::move(message); }, {});
        pipelines->SetReady();
        auto* gather = pipelines->GetGatherDiffuseGIPipeline();
        ASSERT_TRUE(gather);
        provider.fault = Fault::ExtraGuides;
        EXPECT_FALSE(pipelines->GetSceneGIProbePlan8Pipeline());
        EXPECT_FALSE(pipelines->GetSceneGIProbePlan8SetLayout());
        provider.fault = Fault::None;
        auto* oldPlan = pipelines->GetSceneGIProbePlan8Pipeline();
        ASSERT_TRUE(oldPlan);
        const auto reject = [&](Kind kind, Fault fault, std::string_view reason)
        {
            provider.fault = fault;
            error.clear();
            if (kind == Kind::AdaptiveDiffuseGI)
            {
                EXPECT_FALSE(pipelines->GetAdaptiveDiffuseGIPipeline());
                EXPECT_FALSE(pipelines->GetAdaptiveDiffuseGIShaderTable());
                for (uint32 i = 0; i < 3; ++i)
                    EXPECT_FALSE(pipelines->GetAdaptiveDiffuseGISetLayout(i));
            }
            else
            {
                EXPECT_FALSE(pipelines->GetSceneGIAdaptivePlan8Pipeline());
                EXPECT_FALSE(pipelines->GetSceneGIAdaptivePlan8SetLayout());
            }
            EXPECT_NE(error.find(reason), std::string::npos) << error;
            const auto deps = pipelines->GetDependencies(kind);
            EXPECT_FALSE(deps.layout);
            for (const auto& shader : deps.shaders)
                EXPECT_FALSE(shader);
            for (const auto& set : deps.setLayouts)
                EXPECT_FALSE(set);
            EXPECT_EQ(pipelines->GetGatherDiffuseGIPipeline(), gather);
            EXPECT_EQ(pipelines->GetSceneGIProbePlan8Pipeline(), oldPlan);
        };
        const auto layoutCount = device.capturedSetLayouts.size();
        constexpr auto trace = Kind::AdaptiveDiffuseGI;
        constexpr auto plan = Kind::SceneGIAdaptivePlan8;
        reject(trace, Fault::PlanOnlyOnHit, "DiffuseGIRayGen missing set 0 binding 12");
        reject(trace, Fault::ExtraFrame, "unexpected set 0 binding 18");
        reject(trace, Fault::MissingProgram, "DiffuseGIAnyHit");
        reject(trace, Fault::ShortArray, "set 1 binding 0 count mismatch");
        reject(trace, Fault::ChangedReflection, "provider reflection");
        reject(plan, Fault::MissingProgram, "CSMain");
        reject(plan, Fault::MissingPreviousGuide, "missing set 0 binding 9");
        reject(plan, Fault::MissingNextGuide, "missing set 0 binding 10");
        reject(plan, Fault::WrongGuideRead, "set 0 binding 9 type mismatch");
        reject(plan, Fault::WrongGuideWrite, "set 0 binding 10 type mismatch");
        reject(plan, Fault::WrongType, "set 0 binding 5 type mismatch");
        reject(plan, Fault::Extra, "unexpected set 1 binding 0");
        reject(plan, Fault::ChangedReflection, "provider reflection");
        EXPECT_EQ(device.capturedSetLayouts.size(), layoutCount);
        device.failSceneLayout = "AdaptiveGIFrameLayout";
        reject(trace, Fault::None, "failed to create set 0");
        device.failSceneLayout = "SceneGIAdaptivePlan8SetLayout";
        reject(plan, Fault::None, "compute layout");
        device.failSceneLayout.clear();
        device.failPipelineLayoutCreation = true;
        reject(trace, Fault::None, "pipeline layout");
        reject(plan, Fault::None, "compute layout");
        device.failPipelineLayoutCreation = false;
        device.wrongShaderTableOwner = true;
        reject(trace, Fault::None, "pipeline or matching shader table");
        device.wrongShaderTableOwner = false;
        ASSERT_TRUE(pipelines->GetAdaptiveDiffuseGIPipeline());
        device.failComputePipelineCreation = true;
        reject(plan, Fault::None, "compute layout");
        device.failComputePipelineCreation = false;
        ASSERT_TRUE(pipelines->GetSceneGIAdaptivePlan8Pipeline());
        EXPECT_EQ(pipelines->GetGatherDiffuseGIPipeline(), gather);
        EXPECT_EQ(pipelines->GetSceneGIProbePlan8Pipeline(), oldPlan);
    }
}

TEST_F(PipelineCacheValidationFixture, SurfaceDiffuseGIRequiresOnlyTheTwoExtraBuffersAndGatherCompute)
{
    using namespace RVX;
    for (auto backend : {RHIBackendType::DX12, RHIBackendType::Vulkan})
    {
        SCOPED_TRACE(static_cast<int>(backend));
        FakeDevice device(backend);
        auto& caps = device.EnableSurfaceSceneGI();
        SceneGIProgramProvider provider;
        RenderShaderProgramLoader loader(provider, "Shaders");
        PipelineStateStore store;
        auto pipelines = CreateRayTracingPipelines();
        pipelines->Configure(device, loader, store, "Shaders", RHIFormat::RGBA16_FLOAT, {}, {});
        pipelines->SetReady();
        const auto reject = [&]
        {
            EXPECT_FALSE(SupportsSurfaceSceneGI(caps));
            EXPECT_FALSE(pipelines->GetSurfaceDiffuseGIPipeline());
            EXPECT_FALSE(SupportsRadianceSceneGI(caps));
            EXPECT_FALSE(pipelines->GetRadianceDiffuseGIPipeline());
            EXPECT_TRUE(provider.requests.empty());
            EXPECT_TRUE(device.capturedSetLayouts.empty());
        };
        caps.supportsComputePipeline = false;
        reject();
        caps.supportsComputePipeline = true;
        caps.supportsRaytracingPipeline = false;
        reject();
        caps.supportsRaytracingPipeline = true;
        const auto checkLimit = [&](uint32& limit)
        {
            --limit;
            EXPECT_TRUE(SupportsSceneGIProbe8(caps));
            reject();
            ++limit;
        };
        if (backend == RHIBackendType::DX12)
        {
            checkLimit(caps.dx12.maxResourceDescriptors);
            checkLimit(caps.dx12.maxUnorderedAccessViews);
        }
        else
        {
            checkLimit(caps.vulkan.maxStorageBuffers);
            checkLimit(caps.vulkan.maxStageResources);
        }
        EXPECT_FALSE(SupportsScreenSceneGI(caps));
        ASSERT_TRUE(SupportsSurfaceSceneGI(caps));
        ASSERT_TRUE(SupportsRadianceSceneGI(caps));
        ASSERT_TRUE(pipelines->GetSurfaceDiffuseGIPipeline());
        EXPECT_EQ(provider.requests.size(), 4u);
        EXPECT_FALSE(pipelines->GetRadianceDiffuseGIShaderTable());
        EXPECT_FALSE(pipelines->GetSceneDiffuseGIShaderTable());
        EXPECT_FALSE(pipelines->GetScreenDiffuseGIShaderTable());
        EXPECT_FALSE(pipelines->GetGatherDiffuseGIShaderTable());
        EXPECT_TRUE(device.capturedComputePipelines.empty());
    }
}

TEST_F(PipelineCacheValidationFixture, RadianceDiffuseGIUsesIndependentCacheProgramsAndOnlyRayGenTables)
{
    using namespace RVX;
    using Kind = RayTracingPipelineKind;
    for (auto backend : {RHIBackendType::DX12, RHIBackendType::Vulkan})
    {
        SCOPED_TRACE(static_cast<int>(backend));
        FakeDevice device(backend);
        device.EnableSurfaceSceneGI();
        SceneGIProgramProvider provider;
        RenderShaderProgramLoader loader(provider, "Shaders");
        PipelineStateStore store;
        auto pipelines = CreateRayTracingPipelines();
        const auto configure = [&]
        {
            pipelines->Configure(device, loader, store, "Shaders", RHIFormat::RGBA16_FLOAT, {}, {});
            pipelines->SetReady();
        };
        configure();
        RHIPipelineRef radiance(pipelines->GetRadianceDiffuseGIPipeline());
        ASSERT_TRUE(radiance);
        EXPECT_EQ(device.scenePayloadSize, 128u);
        EXPECT_EQ(device.sceneAttributeSize, 8u);
        EXPECT_EQ(device.sceneRecursionDepth, 1u);
        ASSERT_TRUE(pipelines->GetRadianceDiffuseGIShaderTable());
        EXPECT_EQ(pipelines->GetRadianceDiffuseGIShaderTable()->GetRayTracingPipeline(), radiance.Get());
        EXPECT_FALSE(pipelines->GetSurfaceDiffuseGIShaderTable());
        EXPECT_FALSE(pipelines->GetGatherDiffuseGIShaderTable());
        EXPECT_TRUE(device.capturedComputePipelines.empty());
        const auto deps = pipelines->GetDependencies(Kind::RadianceDiffuseGI);
        ASSERT_TRUE(deps.layout);
        ASSERT_EQ(deps.layout->GetDescriptorSetLayouts().size(), 3u);
        ASSERT_EQ(provider.requests.size(), 4u);
        auto* surface = pipelines->GetSurfaceDiffuseGIPipeline();
        ASSERT_TRUE(surface);
        EXPECT_NE(surface, radiance.Get());
        EXPECT_EQ(pipelines->GetRadianceDiffuseGIPipeline(), radiance.Get());
        EXPECT_EQ(pipelines->GetSurfaceDiffuseGIPipeline(), surface);
        EXPECT_NE(pipelines->GetRadianceDiffuseGIShaderTable(), pipelines->GetSurfaceDiffuseGIShaderTable());
        EXPECT_EQ(provider.requests.size(), 8u);
        EXPECT_EQ(device.rayTracingPipelineCreateCount, 2u);
        EXPECT_EQ(device.shaderTableCreateCount, 2u);
        const auto other = pipelines->GetDependencies(Kind::SurfaceDiffuseGI);
        EXPECT_NE(deps.layout.Get(), other.layout.Get());
        for (size_t i = 0; i < deps.shaders.size(); ++i)
        {
            ASSERT_TRUE(deps.shaders[i]);
            ASSERT_TRUE(other.shaders[i]);
            EXPECT_EQ(provider.requests[i].logicalAssetId, "RayTracing/RadianceDiffuseGI.hlsl");
            EXPECT_EQ(provider.requests[i].backend, backend);
            EXPECT_NE(deps.shaders[i].Get(), other.shaders[i].Get());
            EXPECT_EQ(deps.shaders[i]->GetEntryPoint(), other.shaders[i]->GetEntryPoint());
            EXPECT_EQ(deps.shaders[i]->GetStage(), other.shaders[i]->GetStage());
            const auto& bindings = deps.shaders[i]->GetInterface().bindings;
            EXPECT_EQ(std::count_if(bindings.begin(), bindings.end(), [](const auto& row)
                { return row.set == 0u && (row.binding == 18u || row.binding == 19u); }),
                deps.shaders[i]->GetStage() == RHIShaderStage::RayGeneration ? 2 : 0);
        }
        EXPECT_FALSE(pipelines->GetRadianceDiffuseGISetLayout(3));
        for (uint32 set = 0; set < 3; ++set)
        {
            auto* layout = pipelines->GetRadianceDiffuseGISetLayout(set);
            ASSERT_TRUE(layout);
            ASSERT_TRUE(other.setLayouts[set]);
            EXPECT_NE(layout, other.setLayouts[set].Get());
            EXPECT_EQ(layout, deps.setLayouts[set].Get());
            EXPECT_EQ(layout, deps.layout->GetDescriptorSetLayouts()[set]);
            const auto& actual = layout->GetEntries();
            const auto& expected = other.setLayouts[set]->GetEntries();
            ASSERT_EQ(actual.size(), set == 0 ? 20u : set == 1 ? 1u : 4u);
            ASSERT_EQ(actual.size(), expected.size());
            for (size_t i = 0; i < actual.size(); ++i)
            {
                EXPECT_EQ(actual[i].binding, expected[i].binding);
                EXPECT_EQ(actual[i].type, expected[i].type);
                EXPECT_EQ(actual[i].count, expected[i].count);
                EXPECT_EQ(actual[i].visibility, expected[i].visibility);
            }
        }
        pipelines->Reset();
        EXPECT_FALSE(pipelines->GetRadianceDiffuseGIShaderTable());
        EXPECT_FALSE(pipelines->GetDependencies(Kind::RadianceDiffuseGI).layout);
        for (uint32 set = 0; set < 3; ++set)
            EXPECT_FALSE(pipelines->GetRadianceDiffuseGISetLayout(set));
        configure();
        auto* replacement = pipelines->GetRadianceDiffuseGIPipeline();
        ASSERT_TRUE(replacement);
        EXPECT_NE(replacement, radiance.Get());
        EXPECT_NE(pipelines->GetRadianceDiffuseGISetLayout(0), deps.setLayouts[0].Get());
        EXPECT_EQ(provider.requests.size(), 12u);
    }
}

TEST_F(PipelineCacheValidationFixture, SurfaceDiffuseGIExtendsGatherWithAnIndependentTraceAndReusesCompute)
{
    using namespace RVX;
    using Kind = RayTracingPipelineKind;
    for (auto backend : {RHIBackendType::DX12, RHIBackendType::Vulkan})
    {
        SCOPED_TRACE(static_cast<int>(backend));
        FakeDevice device(backend);
        device.EnableSurfaceSceneGI();
        SceneGIProgramProvider provider;
        RenderShaderProgramLoader loader(provider, "Shaders");
        PipelineStateStore store;
        auto pipelines = CreateRayTracingPipelines();
        const auto configure = [&]
        {
            pipelines->Configure(device, loader, store, "Shaders", RHIFormat::RGBA16_FLOAT, {}, {});
            pipelines->SetReady();
        };
        configure();
        auto* plan = pipelines->GetSceneGIProbePlan8Pipeline();
        auto* resolve = pipelines->GetSceneGIProbeGather8Pipeline();
        ASSERT_TRUE(plan);
        ASSERT_TRUE(resolve);
        RHIPipelineRef surface(pipelines->GetSurfaceDiffuseGIPipeline());
        ASSERT_TRUE(surface);
        EXPECT_EQ(device.scenePayloadSize, 128u);
        EXPECT_EQ(device.sceneAttributeSize, 8u);
        EXPECT_EQ(device.sceneRecursionDepth, 1u);
        ASSERT_TRUE(pipelines->GetSurfaceDiffuseGIShaderTable());
        EXPECT_EQ(pipelines->GetSurfaceDiffuseGIShaderTable()->GetRayTracingPipeline(), surface.Get());
        auto* gather = pipelines->GetGatherDiffuseGIPipeline();
        ASSERT_TRUE(gather);
        EXPECT_NE(surface.Get(), gather);
        EXPECT_NE(pipelines->GetSurfaceDiffuseGIShaderTable(), pipelines->GetGatherDiffuseGIShaderTable());
        EXPECT_EQ(pipelines->GetSurfaceDiffuseGIPipeline(), surface.Get());
        EXPECT_EQ(pipelines->GetSceneGIProbePlan8Pipeline(), plan);
        EXPECT_EQ(pipelines->GetSceneGIProbeGather8Pipeline(), resolve);
        EXPECT_EQ(device.rayTracingPipelineCreateCount, 2u);
        EXPECT_EQ(device.shaderTableCreateCount, 2u);
        EXPECT_EQ(device.capturedComputePipelines.size(), 2u);
        ASSERT_EQ(provider.requests.size(), 10u);
        const auto deps = pipelines->GetDependencies(Kind::SurfaceDiffuseGI);
        const auto original = pipelines->GetDependencies(Kind::GatherDiffuseGI);
        ASSERT_TRUE(deps.layout);
        EXPECT_NE(deps.layout.Get(), original.layout.Get());
        ASSERT_EQ(deps.layout->GetDescriptorSetLayouts().size(), 3u);
        for (size_t i = 0; i < deps.shaders.size(); ++i)
        {
            ASSERT_TRUE(deps.shaders[i]);
            ASSERT_TRUE(original.shaders[i]);
            EXPECT_NE(deps.shaders[i].Get(), original.shaders[i].Get());
            EXPECT_EQ(provider.requests[2 + i].logicalAssetId, "RayTracing/SurfaceDiffuseGI.hlsl");
            EXPECT_EQ(provider.requests[2 + i].backend, backend);
            EXPECT_EQ(deps.shaders[i]->GetStage(), original.shaders[i]->GetStage());
            EXPECT_EQ(deps.shaders[i]->GetEntryPoint(), original.shaders[i]->GetEntryPoint());
        }
        EXPECT_FALSE(pipelines->GetSurfaceDiffuseGISetLayout(3));
        for (uint32 set = 0; set < 3; ++set)
        {
            auto* layout = pipelines->GetSurfaceDiffuseGISetLayout(set);
            ASSERT_TRUE(layout);
            ASSERT_TRUE(original.setLayouts[set]);
            EXPECT_NE(layout, original.setLayouts[set].Get());
            EXPECT_EQ(layout, deps.setLayouts[set].Get());
            EXPECT_EQ(layout, deps.layout->GetDescriptorSetLayouts()[set]);
            const auto& base = original.setLayouts[set]->GetEntries();
            const auto& actual = layout->GetEntries();
            ASSERT_EQ(actual.size(), set == 0 ? 20u : set == 1 ? 1u : 4u);
            ASSERT_EQ(actual.size(), base.size() + (set == 0 ? 2u : 0u));
            for (size_t i = 0; i < actual.size(); ++i)
            {
                EXPECT_EQ(actual[i].visibility, RHIShaderStage::AllRayTracing);
                if (i < base.size())
                {
                    EXPECT_EQ(actual[i].binding, base[i].binding);
                    EXPECT_EQ(actual[i].type, base[i].type);
                    EXPECT_EQ(actual[i].count, base[i].count);
                }
                else
                {
                    EXPECT_EQ(actual[i].binding, i);
                    EXPECT_EQ(actual[i].type, i == 18 ? RHIBindingType::ShaderResourceBuffer :
                                                        RHIBindingType::StorageBuffer);
                    EXPECT_EQ(actual[i].count, 1u);
                }
            }
        }
        pipelines->Reset();
        EXPECT_FALSE(pipelines->GetSurfaceDiffuseGIShaderTable());
        EXPECT_FALSE(pipelines->GetDependencies(Kind::SurfaceDiffuseGI).layout);
        for (uint32 set = 0; set < 3; ++set)
            EXPECT_FALSE(pipelines->GetSurfaceDiffuseGISetLayout(set));
        configure();
        auto* replacement = pipelines->GetSurfaceDiffuseGIPipeline();
        ASSERT_TRUE(replacement);
        EXPECT_NE(surface.Get(), replacement);
        EXPECT_NE(pipelines->GetSurfaceDiffuseGISetLayout(0), deps.setLayouts[0].Get());
        EXPECT_EQ(provider.requests.size(), 14u);
    }
}

TEST_F(PipelineCacheValidationFixture, RadianceDiffuseGIRejectsMixedStagesWithoutPublishingPartialState)
{
    using namespace RVX;
    using Fault = SceneGIProgramProvider::Fault;
    for (auto backend : {RHIBackendType::DX12, RHIBackendType::Vulkan})
    {
        SCOPED_TRACE(static_cast<int>(backend));
        FakeDevice device(backend);
        device.EnableSurfaceSceneGI();
        SceneGIProgramProvider provider;
        RenderShaderProgramLoader loader(provider, "Shaders");
        PipelineStateStore store;
        std::string error;
        auto pipelines = CreateRayTracingPipelines();
        pipelines->Configure(device, loader, store, "Shaders", RHIFormat::RGBA16_FLOAT,
                             [&](std::string message) { error = std::move(message); }, {});
        pipelines->SetReady();
        auto* surface = pipelines->GetSurfaceDiffuseGIPipeline();
        ASSERT_TRUE(surface);
        const auto reject = [&](Fault fault, std::string_view reason)
        {
            provider.fault = fault;
            error.clear();
            EXPECT_FALSE(pipelines->GetRadianceDiffuseGIPipeline());
            EXPECT_TRUE(error.starts_with("RadianceDiffuseGI: ")) << error;
            EXPECT_NE(error.find(reason), std::string::npos) << error;
            EXPECT_FALSE(pipelines->GetRadianceDiffuseGIShaderTable());
            const auto deps = pipelines->GetDependencies(RayTracingPipelineKind::RadianceDiffuseGI);
            EXPECT_FALSE(deps.layout);
            for (const auto& shader : deps.shaders)
                EXPECT_FALSE(shader);
            for (uint32 set = 0; set < 3; ++set)
            {
                EXPECT_FALSE(deps.setLayouts[set]);
                EXPECT_FALSE(pipelines->GetRadianceDiffuseGISetLayout(set));
            }
            EXPECT_EQ(pipelines->GetSurfaceDiffuseGIPipeline(), surface);
        };
        const auto layoutCount = device.capturedSetLayouts.size();
        reject(Fault::MissingRayGenPrevious, "DiffuseGIRayGen missing set 0 binding 18");
        reject(Fault::MissingRayGenCurrent, "DiffuseGIRayGen missing set 0 binding 19");
        reject(Fault::WrongPreviousType, "set 0 binding 18 type mismatch");
        reject(Fault::WrongCurrentType, "set 0 binding 19 type mismatch");
        reject(Fault::WrongFrameCount, "set 0 binding 19 count mismatch");
        reject(Fault::CacheOnMiss, "DiffuseGIMiss unexpected set 0 binding");
        reject(Fault::CacheOnAnyHit, "DiffuseGIAnyHit unexpected set 0 binding");
        reject(Fault::CacheOnClosestHit, "DiffuseGIClosestHit unexpected set 0 binding");
        reject(Fault::MissingProgram, "DiffuseGIAnyHit");
        reject(Fault::ChangedReflection, "provider reflection");
        EXPECT_EQ(device.capturedSetLayouts.size(), layoutCount);
        device.failSceneLayout = "RadianceGIFrameLayout";
        reject(Fault::None, "failed to create set 0");
        device.failSceneLayout.clear();
        device.failScenePipeline = true;
        reject(Fault::None, "pipeline or matching shader table");
        device.failScenePipeline = false;
        device.wrongShaderTableOwner = true;
        reject(Fault::None, "pipeline or matching shader table");
        device.wrongShaderTableOwner = false;
        ASSERT_TRUE(pipelines->GetRadianceDiffuseGIPipeline());
        EXPECT_EQ(pipelines->GetSurfaceDiffuseGIPipeline(), surface);
    }
}

TEST_F(PipelineCacheValidationFixture, SurfaceDiffuseGIRequiresBothTablesInRayGenerationAndClosestHit)
{
    using namespace RVX;
    using Fault = SceneGIProgramProvider::Fault;
    for (auto backend : {RHIBackendType::DX12, RHIBackendType::Vulkan})
    {
        SCOPED_TRACE(static_cast<int>(backend));
        FakeDevice device(backend);
        device.EnableSurfaceSceneGI();
        SceneGIProgramProvider provider;
        RenderShaderProgramLoader loader(provider, "Shaders");
        PipelineStateStore store;
        std::string error;
        auto pipelines = CreateRayTracingPipelines();
        pipelines->Configure(device, loader, store, "Shaders", RHIFormat::RGBA16_FLOAT,
                             [&](std::string message) { error = std::move(message); }, {});
        pipelines->SetReady();
        auto* gather = pipelines->GetGatherDiffuseGIPipeline();
        ASSERT_TRUE(gather);
        const auto reject = [&](Fault fault, std::string_view reason)
        {
            provider.fault = fault;
            error.clear();
            EXPECT_FALSE(pipelines->GetSurfaceDiffuseGIPipeline());
            EXPECT_NE(error.find(reason), std::string::npos) << error;
            EXPECT_FALSE(pipelines->GetSurfaceDiffuseGIShaderTable());
            const auto deps = pipelines->GetDependencies(RayTracingPipelineKind::SurfaceDiffuseGI);
            EXPECT_FALSE(deps.layout);
            for (const auto& shader : deps.shaders)
                EXPECT_FALSE(shader);
            for (uint32 set = 0; set < 3; ++set)
            {
                EXPECT_FALSE(deps.setLayouts[set]);
                EXPECT_FALSE(pipelines->GetSurfaceDiffuseGISetLayout(set));
            }
            EXPECT_EQ(pipelines->GetGatherDiffuseGIPipeline(), gather);
        };
        const auto layoutCount = device.capturedSetLayouts.size();
        reject(Fault::MissingRayGenPrevious, "DiffuseGIRayGen missing set 0 binding 18");
        reject(Fault::MissingRayGenCurrent, "DiffuseGIRayGen missing set 0 binding 19");
        reject(Fault::MissingHitPrevious, "DiffuseGIClosestHit missing set 0 binding 18");
        reject(Fault::MissingHitCurrent, "DiffuseGIClosestHit missing set 0 binding 19");
        reject(Fault::WrongPreviousType, "set 0 binding 18 type mismatch");
        reject(Fault::WrongCurrentType, "set 0 binding 19 type mismatch");
        reject(Fault::WrongFrameCount, "set 0 binding 19 count mismatch");
        reject(Fault::InvalidClosestHit, "unexpected set 0 binding 21");
        reject(Fault::MissingProgram, "DiffuseGIAnyHit");
        reject(Fault::ChangedReflection, "provider reflection");
        EXPECT_EQ(device.capturedSetLayouts.size(), layoutCount);
        device.failSceneLayout = "SurfaceGIFrameLayout";
        reject(Fault::None, "failed to create set 0");
        device.failSceneLayout.clear();
        device.wrongShaderTableOwner = true;
        reject(Fault::None, "pipeline or matching shader table");
        device.wrongShaderTableOwner = false;
        ASSERT_TRUE(pipelines->GetSurfaceDiffuseGIPipeline());
        EXPECT_EQ(pipelines->GetGatherDiffuseGIPipeline(), gather);
    }
}

TEST_F(PipelineCacheValidationFixture, GatherDiffuseGIUsesBaseTablesAndIndependentTraceState)
{
    using namespace RVX;
    using Kind = RayTracingPipelineKind;
    for (const auto backend : {RHIBackendType::DX12, RHIBackendType::Vulkan})
    {
        SCOPED_TRACE(static_cast<int>(backend));
        FakeDevice device(backend);
        auto& caps = device.EnableSceneGI();
        SceneGIProgramProvider provider;
        RenderShaderProgramLoader loader(provider, "Shaders");
        PipelineStateStore store;
        auto pipelines = CreateRayTracingPipelines();
        const auto configure = [&]
        {
            pipelines->Configure(device, loader, store, "Shaders", RHIFormat::RGBA16_FLOAT, {}, {});
            pipelines->SetReady();
        };
        configure();
        caps.maxDescriptorSets = 2;
        EXPECT_FALSE(pipelines->GetGatherDiffuseGIPipeline());
        EXPECT_TRUE(provider.requests.empty());
        caps.maxDescriptorSets = 3;
        ASSERT_TRUE(SupportsSceneGI(caps));
        ASSERT_FALSE(SupportsScreenSceneGI(caps));
        RHIPipelineRef gather(pipelines->GetGatherDiffuseGIPipeline());
        ASSERT_TRUE(gather);
        EXPECT_EQ(device.scenePayloadSize, 128u);
        EXPECT_EQ(device.sceneAttributeSize, 8u);
        EXPECT_EQ(device.sceneRecursionDepth, 1u);
        ASSERT_TRUE(pipelines->GetGatherDiffuseGIShaderTable());
        EXPECT_EQ(pipelines->GetGatherDiffuseGIShaderTable()->GetRayTracingPipeline(), gather.Get());
        EXPECT_FALSE(pipelines->GetSceneDiffuseGIShaderTable());
        EXPECT_FALSE(pipelines->GetScreenDiffuseGIShaderTable());
        EXPECT_TRUE(device.capturedComputePipelines.empty());
        const auto deps = pipelines->GetDependencies(Kind::GatherDiffuseGI);
        ASSERT_TRUE(deps.layout);
        ASSERT_EQ(deps.layout->GetDescriptorSetLayouts().size(), 3u);
        constexpr std::array<const char*, 4> entries{
            "DiffuseGIRayGen", "DiffuseGIMiss", "DiffuseGIAnyHit", "DiffuseGIClosestHit"};
        ASSERT_EQ(provider.requests.size(), entries.size());
        for (size_t i = 0; i < entries.size(); ++i)
        {
            ASSERT_TRUE(deps.shaders[i]);
            EXPECT_EQ(provider.requests[i].logicalAssetId, "RayTracing/GatherDiffuseGI.hlsl");
            EXPECT_EQ(provider.requests[i].backend, backend);
            EXPECT_EQ(deps.shaders[i]->GetEntryPoint(), entries[i]);
            EXPECT_EQ(deps.shaders[i]->GetStage(), provider.requests[i].stage);
        }

        device.EnableScreenSceneGI();
        auto* scene = pipelines->GetSceneDiffuseGIPipeline();
        auto* screen = pipelines->GetScreenDiffuseGIPipeline();
        ASSERT_TRUE(scene);
        ASSERT_TRUE(screen);
        EXPECT_NE(gather.Get(), scene);
        EXPECT_NE(gather.Get(), screen);
        EXPECT_NE(pipelines->GetGatherDiffuseGIShaderTable(), pipelines->GetSceneDiffuseGIShaderTable());
        EXPECT_NE(pipelines->GetGatherDiffuseGIShaderTable(), pipelines->GetScreenDiffuseGIShaderTable());
        EXPECT_EQ(pipelines->GetGatherDiffuseGIPipeline(), gather.Get());
        EXPECT_EQ(device.rayTracingPipelineCreateCount, 3u);
        EXPECT_EQ(device.shaderTableCreateCount, 3u);
        EXPECT_EQ(provider.requests.size(), 12u);
        EXPECT_FALSE(pipelines->GetGatherDiffuseGISetLayout(3));
        for (uint32 set = 0; set < 3; ++set)
        {
            auto* layout = pipelines->GetGatherDiffuseGISetLayout(set);
            ASSERT_TRUE(layout);
            EXPECT_EQ(layout, deps.setLayouts[set].Get());
            EXPECT_EQ(layout, deps.layout->GetDescriptorSetLayouts()[set]);
            auto* original = pipelines->GetSceneDiffuseGISetLayout(set);
            ASSERT_TRUE(original);
            EXPECT_NE(layout, original);
            const auto& base = original->GetEntries();
            const auto& actual = layout->GetEntries();
            ASSERT_EQ(base.size(), set == 0 ? 18u : set == 1 ? 1u : 4u);
            ASSERT_EQ(actual.size(), base.size());
            for (size_t i = 0; i < actual.size(); ++i)
            {
                EXPECT_EQ(actual[i].binding, base[i].binding);
                EXPECT_EQ(actual[i].type, base[i].type);
                EXPECT_EQ(actual[i].count, base[i].count);
                EXPECT_EQ(actual[i].visibility, RHIShaderStage::AllRayTracing);
            }
        }
        pipelines->Reset();
        EXPECT_FALSE(pipelines->GetGatherDiffuseGIShaderTable());
        EXPECT_FALSE(pipelines->GetDependencies(Kind::GatherDiffuseGI).layout);
        for (uint32 set = 0; set < 3; ++set)
            EXPECT_FALSE(pipelines->GetGatherDiffuseGISetLayout(set));
        configure();
        auto* replacement = pipelines->GetGatherDiffuseGIPipeline();
        ASSERT_TRUE(replacement);
        EXPECT_NE(replacement, gather.Get());
        EXPECT_NE(pipelines->GetGatherDiffuseGISetLayout(0), deps.setLayouts[0].Get());
        EXPECT_EQ(provider.requests.size(), 16u);
    }
}

TEST_F(PipelineCacheValidationFixture, SceneGIProbe8ValidatesBothComputeLayoutsAndRetainsDependencies)
{
    using namespace RVX;
    using Kind = RayTracingPipelineKind;
    using Type = RHIBindingType;
    for (const auto backend : {RHIBackendType::DX12, RHIBackendType::Vulkan})
    {
        SCOPED_TRACE(static_cast<int>(backend));
        FakeDevice device(backend);
        auto& caps = device.EnableSceneGI();
        SceneGIProgramProvider provider;
        RenderShaderProgramLoader loader(provider, "Shaders");
        PipelineStateStore store;
        auto pipelines = CreateRayTracingPipelines();
        const auto configure = [&]
        {
            pipelines->Configure(device, loader, store, "Shaders", RHIFormat::RGBA16_FLOAT, {}, {});
            pipelines->SetReady();
        };
        configure();
        caps.supportsComputePipeline = false;
        EXPECT_FALSE(pipelines->GetSceneGIProbePlan8Pipeline());
        EXPECT_FALSE(pipelines->GetSceneGIProbeGather8Pipeline());
        caps.supportsComputePipeline = true;
        caps.supportsRaytracingPipeline = false;
        EXPECT_FALSE(pipelines->GetSceneGIProbePlan8Pipeline());
        EXPECT_FALSE(pipelines->GetSceneGIProbeGather8Pipeline());
        EXPECT_TRUE(provider.requests.empty());
        caps.supportsRaytracingPipeline = true;
        RHIPipelineRef plan(pipelines->GetSceneGIProbePlan8Pipeline());
        ASSERT_TRUE(plan);
        EXPECT_FALSE(pipelines->GetSceneGIProbeGather8SetLayout());
        EXPECT_EQ(provider.requests.size(), 1u);
        RHIPipelineRef gather(pipelines->GetSceneGIProbeGather8Pipeline());
        ASSERT_TRUE(gather);
        EXPECT_NE(plan.Get(), gather.Get());
        EXPECT_EQ(pipelines->GetSceneGIProbePlan8Pipeline(), plan.Get());
        EXPECT_EQ(pipelines->GetSceneGIProbeGather8Pipeline(), gather.Get());
        EXPECT_EQ(device.rayTracingPipelineCreateCount, 0u);
        ASSERT_EQ(provider.requests.size(), 2u);
        ASSERT_EQ(device.capturedComputePipelines.size(), 2u);
        EXPECT_EQ(provider.requests[0].logicalAssetId, "RayTracing/SceneGIProbePlan8.hlsl");
        EXPECT_EQ(provider.requests[1].logicalAssetId, "RayTracing/SceneGIProbeGather8.hlsl");
        const std::array deps{pipelines->GetDependencies(Kind::SceneGIProbePlan8),
                              pipelines->GetDependencies(Kind::SceneGIProbeGather8)};
        EXPECT_NE(deps[0].layout.Get(), deps[1].layout.Get());
        EXPECT_NE(deps[0].shaders[0].Get(), deps[1].shaders[0].Get());
        for (size_t i = 0; i < deps.size(); ++i)
        {
            const auto& request = provider.requests[i];
            EXPECT_EQ(request.backend, backend);
            EXPECT_EQ(request.stage, RHIShaderStage::Compute);
            EXPECT_EQ(request.entryPoint, "CSMain");
            ASSERT_TRUE(deps[i].shaders[0]);
            ASSERT_TRUE(deps[i].layout);
            EXPECT_EQ(deps[i].shaders[0].Get(), device.capturedComputePipelines[i].computeShader);
            EXPECT_EQ(deps[i].layout.Get(), device.capturedComputePipelines[i].pipelineLayout);
            ASSERT_EQ(deps[i].layout->GetDescriptorSetLayouts().size(), 1u);
            auto* set = i == 0 ? pipelines->GetSceneGIProbePlan8SetLayout() :
                                 pipelines->GetSceneGIProbeGather8SetLayout();
            ASSERT_TRUE(set);
            EXPECT_EQ(set, deps[i].setLayouts[0].Get());
            EXPECT_EQ(set, deps[i].layout->GetDescriptorSetLayouts()[0]);
            const std::array expected{
                Type::SampledTexture, Type::SampledTexture, Type::SampledTexture,
                Type::SampledTexture, Type::SampledTexture,
                i == 0 ? Type::ShaderResourceBuffer : Type::SampledTexture,
                Type::UniformBuffer, Type::StorageTexture, Type::StorageBuffer};
            const auto& bindings = set->GetEntries();
            ASSERT_EQ(bindings.size(), expected.size());
            for (size_t j = 0; j < expected.size(); ++j)
            {
                EXPECT_EQ(bindings[j].binding, j);
                EXPECT_EQ(bindings[j].visibility, RHIShaderStage::Compute);
                EXPECT_EQ(bindings[j].type, expected[j]);
                EXPECT_EQ(bindings[j].count, 1u);
            }
        }
        pipelines->Reset();
        EXPECT_FALSE(pipelines->GetSceneGIProbePlan8SetLayout());
        EXPECT_FALSE(pipelines->GetSceneGIProbeGather8SetLayout());
        EXPECT_FALSE(pipelines->GetDependencies(Kind::SceneGIProbePlan8).layout);
        EXPECT_FALSE(pipelines->GetDependencies(Kind::SceneGIProbeGather8).layout);
        configure();
        ASSERT_TRUE(pipelines->GetSceneGIProbePlan8Pipeline());
        ASSERT_TRUE(pipelines->GetSceneGIProbeGather8Pipeline());
        EXPECT_NE(pipelines->GetSceneGIProbePlan8Pipeline(), plan.Get());
        EXPECT_NE(pipelines->GetSceneGIProbeGather8Pipeline(), gather.Get());
        EXPECT_NE(pipelines->GetSceneGIProbePlan8SetLayout(), deps[0].setLayouts[0].Get());
        EXPECT_NE(pipelines->GetSceneGIProbeGather8SetLayout(), deps[1].setLayouts[0].Get());
        EXPECT_EQ(provider.requests.size(), 4u);
    }
}

TEST_F(PipelineCacheValidationFixture, GatherDiffuseGIRejectsMixedProgramsAndRetriesEachFailedStage)
{
    using namespace RVX;
    using Kind = RayTracingPipelineKind;
    using Fault = SceneGIProgramProvider::Fault;
    FakeDevice device;
    device.EnableScreenSceneGI().supportsComputePipeline = true;
    SceneGIProgramProvider provider;
    RenderShaderProgramLoader loader(provider, "Shaders");
    PipelineStateStore store;
    std::string error;
    auto pipelines = CreateRayTracingPipelines();
    pipelines->Configure(device, loader, store, "Shaders", RHIFormat::RGBA16_FLOAT,
                         [&](std::string message) { error = std::move(message); }, {});
    pipelines->SetReady();
    auto* scene = pipelines->GetSceneDiffuseGIPipeline();
    auto* screen = pipelines->GetScreenDiffuseGIPipeline();
    ASSERT_TRUE(scene);
    ASSERT_TRUE(screen);
    const auto empty = [&](Kind kind)
    {
        const auto deps = pipelines->GetDependencies(kind);
        EXPECT_FALSE(deps.layout);
        for (const auto& shader : deps.shaders)
            EXPECT_FALSE(shader);
        for (const auto& layout : deps.setLayouts)
            EXPECT_FALSE(layout);
        EXPECT_EQ(pipelines->GetSceneDiffuseGIPipeline(), scene);
        EXPECT_EQ(pipelines->GetScreenDiffuseGIPipeline(), screen);
    };
    const auto rejectTrace = [&](Fault fault)
    {
        provider.fault = fault;
        error.clear();
        EXPECT_FALSE(pipelines->GetGatherDiffuseGIPipeline());
        EXPECT_TRUE(error.starts_with("GatherDiffuseGI: ")) << error;
        EXPECT_FALSE(pipelines->GetGatherDiffuseGIShaderTable());
        for (uint32 set = 0; set < 3; ++set)
            EXPECT_FALSE(pipelines->GetGatherDiffuseGISetLayout(set));
        empty(Kind::GatherDiffuseGI);
    };
    for (auto fault : {Fault::MissingProgram, Fault::ExtraFrame, Fault::ShortArray, Fault::MissingSlot})
        rejectTrace(fault);
    device.wrongShaderTableOwner = true;
    rejectTrace(Fault::None);
    device.wrongShaderTableOwner = false;
    auto* trace = pipelines->GetGatherDiffuseGIPipeline();
    ASSERT_TRUE(trace);

    for (bool plan : {true, false})
    {
        const auto get = [&]
        {
            return plan ? pipelines->GetSceneGIProbePlan8Pipeline() : pipelines->GetSceneGIProbeGather8Pipeline();
        };
        const auto reject = [&](Fault fault)
        {
            provider.fault = fault;
            error.clear();
            EXPECT_FALSE(get());
            EXPECT_TRUE(error.starts_with(plan ? "SceneGIProbePlan8: " : "SceneGIProbeGather8: ")) << error;
            if (fault == Fault::WrongType)
                EXPECT_NE(error.find("binding 5 type mismatch"), std::string::npos) << error;
            EXPECT_FALSE(plan ? pipelines->GetSceneGIProbePlan8SetLayout() : pipelines->GetSceneGIProbeGather8SetLayout());
            empty(plan ? Kind::SceneGIProbePlan8 : Kind::SceneGIProbeGather8);
            EXPECT_EQ(pipelines->GetGatherDiffuseGIPipeline(), trace);
        };
        const auto layoutCount = device.capturedSetLayouts.size();
        for (auto fault : {Fault::MissingProgram, Fault::MissingSlot, Fault::WrongType, Fault::Duplicate,
                           Fault::Extra, Fault::WrongFrameCount, Fault::WrongEntry, Fault::MissingReflection,
                           Fault::ChangedReflection})
            reject(fault);
        EXPECT_EQ(device.capturedSetLayouts.size(), layoutCount);
        device.failSceneLayout = plan ? "SceneGIProbePlan8SetLayout" : "SceneGIProbeGather8SetLayout";
        reject(Fault::None);
        device.failSceneLayout.clear();
        device.failPipelineLayoutCreation = true;
        reject(Fault::None);
        device.failPipelineLayoutCreation = false;
        device.failComputePipelineCreation = true;
        reject(Fault::None);
        device.failComputePipelineCreation = false;
        ASSERT_TRUE(get());
    }
}

TEST_F(PipelineCacheValidationFixture, ScreenDiffuseGIRequiresAdditionalFrameCapacityBeforeLoad)
{
    using namespace RVX;
    for (const auto backend : {RHIBackendType::DX12, RHIBackendType::Vulkan})
    {
        SCOPED_TRACE(static_cast<int>(backend));
        FakeDevice device(backend);
        auto& caps = device.EnableSceneGI();
        SceneGIProgramProvider provider;
        RenderShaderProgramLoader loader(provider, "Shaders");
        PipelineStateStore store;
        auto pipelines = CreateRayTracingPipelines();
        pipelines->Configure(device, loader, store, "Shaders", RHIFormat::RGBA16_FLOAT, {}, {});
        pipelines->SetReady();
        const auto insufficient = [&]
        {
            EXPECT_TRUE(SupportsSceneGI(caps));
            EXPECT_FALSE(SupportsScreenSceneGI(caps));
            EXPECT_FALSE(pipelines->GetScreenDiffuseGIPipeline());
            EXPECT_TRUE(provider.requests.empty());
            EXPECT_TRUE(device.capturedSetLayouts.empty());
        };
        insufficient();
        device.EnableScreenSceneGI();
        const auto checkLimit = [&](uint32& limit)
        {
            --limit;
            insufficient();
            ++limit;
        };
        if (backend == RHIBackendType::DX12)
            checkLimit(caps.dx12.maxResourceDescriptors);
        else
        {
            checkLimit(caps.vulkan.maxSampledImages);
            checkLimit(caps.vulkan.maxStorageBuffers);
            checkLimit(caps.vulkan.maxStageResources);
        }
        caps.supportsRaytracingPipeline = false;
        EXPECT_FALSE(pipelines->GetScreenDiffuseGIPipeline());
        caps.supportsRaytracingPipeline = true;
        EXPECT_TRUE(provider.requests.empty());
        ASSERT_TRUE(SupportsScreenSceneGI(caps));
        ASSERT_TRUE(pipelines->GetScreenDiffuseGIPipeline());
        EXPECT_EQ(provider.requests.size(), 4u);
        EXPECT_FALSE(pipelines->GetSceneDiffuseGIShaderTable());
        EXPECT_FALSE(pipelines->GetDependencies(RayTracingPipelineKind::SceneDiffuseGI).layout);
    }
}

TEST_F(PipelineCacheValidationFixture, ScreenDiffuseGIKeepsIndependentThreeSetProgramsAcrossReset)
{
    using namespace RVX;
    for (const auto backend : {RHIBackendType::DX12, RHIBackendType::Vulkan})
    {
        SCOPED_TRACE(static_cast<int>(backend));
        FakeDevice device(backend);
        device.EnableScreenSceneGI();
        SceneGIProgramProvider provider;
        RenderShaderProgramLoader loader(provider, "Shaders");
        PipelineStateStore store;
        auto pipelines = CreateRayTracingPipelines();
        const auto configure = [&]
        {
            pipelines->Configure(device, loader, store, "Shaders", RHIFormat::RGBA16_FLOAT, {}, {});
            pipelines->SetReady();
        };
        configure();
        ASSERT_FALSE(pipelines->GetScreenDiffuseGIShaderTable());
        RHIPipelineRef screen(pipelines->GetScreenDiffuseGIPipeline());
        ASSERT_TRUE(screen);
        EXPECT_EQ(device.scenePayloadSize, 128u);
        EXPECT_EQ(device.sceneAttributeSize, 8u);
        EXPECT_EQ(device.sceneRecursionDepth, 1u);
        const auto deps = pipelines->GetDependencies(RayTracingPipelineKind::ScreenDiffuseGI);
        ASSERT_TRUE(deps.layout);
        ASSERT_EQ(deps.layout->GetDescriptorSetLayouts().size(), 3u);
        ASSERT_TRUE(pipelines->GetScreenDiffuseGIShaderTable());
        EXPECT_EQ(pipelines->GetScreenDiffuseGIShaderTable()->GetRayTracingPipeline(), screen.Get());
        ASSERT_EQ(provider.requests.size(), 4u);
        constexpr std::array<const char*, 4> entries{
            "DiffuseGIRayGen", "DiffuseGIMiss", "DiffuseGIAnyHit", "DiffuseGIClosestHit"};
        for (size_t i = 0; i < entries.size(); ++i)
        {
            ASSERT_TRUE(deps.shaders[i]);
            EXPECT_EQ(provider.requests[i].logicalAssetId, "RayTracing/ScreenDiffuseGI.hlsl");
            EXPECT_EQ(provider.requests[i].backend, backend);
            EXPECT_EQ(deps.shaders[i]->GetEntryPoint(), entries[i]);
            EXPECT_EQ(deps.shaders[i]->GetStage(), provider.requests[i].stage);
        }
        auto* scene = pipelines->GetSceneDiffuseGIPipeline();
        ASSERT_TRUE(scene);
        EXPECT_NE(screen.Get(), scene);
        EXPECT_EQ(pipelines->GetScreenDiffuseGIPipeline(), screen.Get());
        EXPECT_EQ(pipelines->GetSceneDiffuseGIPipeline(), scene);
        EXPECT_EQ(device.rayTracingPipelineCreateCount, 2u);
        EXPECT_EQ(device.shaderTableCreateCount, 2u);
        EXPECT_EQ(provider.requests.size(), 8u);
        EXPECT_FALSE(pipelines->GetScreenDiffuseGISetLayout(3));
        for (uint32 set = 0; set < 3; ++set)
        {
            auto* layout = pipelines->GetScreenDiffuseGISetLayout(set);
            ASSERT_TRUE(layout);
            EXPECT_EQ(layout, deps.setLayouts[set].Get());
            EXPECT_EQ(layout, deps.layout->GetDescriptorSetLayouts()[set]);
            auto* original = pipelines->GetSceneDiffuseGISetLayout(set);
            ASSERT_TRUE(original);
            const auto& base = original->GetEntries();
            const auto& extended = layout->GetEntries();
            ASSERT_EQ(base.size(), set == 0 ? 18u : set == 1 ? 1u : 4u);
            ASSERT_EQ(extended.size(), base.size() + (set == 0 ? 4u : 0u));
            for (size_t i = 0; i < extended.size(); ++i)
            {
                EXPECT_EQ(extended[i].visibility, RHIShaderStage::AllRayTracing);
                if (i < base.size())
                {
                    EXPECT_EQ(extended[i].binding, base[i].binding);
                    EXPECT_EQ(extended[i].type, base[i].type);
                    EXPECT_EQ(extended[i].count, base[i].count);
                }
                else
                {
                    EXPECT_EQ(extended[i].binding, i);
                    EXPECT_EQ(extended[i].type, i == 21 ? RHIBindingType::ShaderResourceBuffer :
                                                         RHIBindingType::SampledTexture);
                    EXPECT_EQ(extended[i].count, 1u);
                }
            }
        }
        pipelines->Reset();
        EXPECT_FALSE(pipelines->GetScreenDiffuseGIShaderTable());
        EXPECT_FALSE(pipelines->GetDependencies(RayTracingPipelineKind::ScreenDiffuseGI).layout);
        for (uint32 set = 0; set < 3; ++set)
            EXPECT_FALSE(pipelines->GetScreenDiffuseGISetLayout(set));
        configure();
        auto* replacement = pipelines->GetScreenDiffuseGIPipeline();
        ASSERT_TRUE(replacement);
        EXPECT_NE(replacement, screen.Get());
        EXPECT_NE(pipelines->GetScreenDiffuseGISetLayout(0), deps.setLayouts[0].Get());
        EXPECT_EQ(provider.requests.size(), 12u);
    }
}

TEST_F(PipelineCacheValidationFixture, ScreenDiffuseGIRejectsMixedInterfacesWithoutPoisoningSceneGI)
{
    using namespace RVX;
    using Fault = SceneGIProgramProvider::Fault;
    FakeDevice device;
    device.EnableScreenSceneGI();
    SceneGIProgramProvider provider;
    RenderShaderProgramLoader loader(provider, "Shaders");
    PipelineStateStore store;
    auto pipelines = CreateRayTracingPipelines();
    std::string error;
    pipelines->Configure(device, loader, store, "Shaders", RHIFormat::RGBA16_FLOAT,
                         [&](std::string message) { error = std::move(message); }, {});
    pipelines->SetReady();
    provider.fault = Fault::ExtraFrame;
    EXPECT_FALSE(pipelines->GetSceneDiffuseGIPipeline());
    EXPECT_NE(error.find("unexpected set 0 binding 18"), std::string::npos) << error;
    provider.fault = Fault::None;
    auto* scene = pipelines->GetSceneDiffuseGIPipeline();
    ASSERT_TRUE(scene);
    const auto reject = [&](Fault fault, std::string_view diagnostic)
    {
        provider.fault = fault;
        error.clear();
        EXPECT_FALSE(pipelines->GetScreenDiffuseGIPipeline());
        EXPECT_NE(error.find(diagnostic), std::string::npos) << error;
        EXPECT_FALSE(pipelines->GetScreenDiffuseGIShaderTable());
        const auto deps = pipelines->GetDependencies(RayTracingPipelineKind::ScreenDiffuseGI);
        EXPECT_FALSE(deps.layout);
        for (const auto& shader : deps.shaders) EXPECT_FALSE(shader);
        for (uint32 set = 0; set < 3; ++set)
        {
            EXPECT_FALSE(deps.setLayouts[set]);
            EXPECT_FALSE(pipelines->GetScreenDiffuseGISetLayout(set));
        }
        EXPECT_EQ(pipelines->GetSceneDiffuseGIPipeline(), scene);
    };
    reject(Fault::MissingGBuffer, "missing set 0 binding 19");
    reject(Fault::WrongFrameCount, "set 0 binding 20 count mismatch");
    reject(Fault::WrongLUT, "set 0 binding 21 type mismatch");
    reject(Fault::LUTOnlyOnHit, "missing set 0 binding 21");
    reject(Fault::InvalidClosestHit, "DiffuseGIClosestHit set 0 binding 21 type mismatch");
    reject(Fault::ChangedReflection, "provider reflection");
    reject(Fault::MissingProgram, "DiffuseGIAnyHit");
    EXPECT_EQ(device.capturedSetLayouts.size(), 3u);
    device.failSceneLayout = "ScreenGIFrameLayout";
    reject(Fault::None, "failed to create set 0");
    device.failSceneLayout.clear();
    device.wrongShaderTableOwner = true;
    reject(Fault::None, "pipeline or matching shader table");
    device.wrongShaderTableOwner = false;
    EXPECT_TRUE(pipelines->GetScreenDiffuseGIPipeline());
    EXPECT_EQ(pipelines->GetSceneDiffuseGIPipeline(), scene);
}

TEST_F(PipelineCacheValidationFixture, SceneDiffuseGIRequiresTheCompleteDeviceContractBeforeLoad)
{
    using namespace RVX;
    for (const auto backend : {RHIBackendType::DX12, RHIBackendType::Vulkan})
    {
        SCOPED_TRACE(static_cast<int>(backend));
        FakeDevice device(backend);
        auto& caps = device.EnableSceneGI();
        SceneGIProgramProvider provider;
        RenderShaderProgramLoader loader(provider, "Shaders");
        PipelineStateStore store;
        auto pipelines = CreateRayTracingPipelines();
        pipelines->Configure(device, loader, store, "Shaders", RHIFormat::RGBA16_FLOAT, {}, {});
        EXPECT_FALSE(pipelines->GetSceneDiffuseGIPipeline());
        pipelines->SetReady();
        caps.supportsRaytracingPipeline = false;
        EXPECT_FALSE(pipelines->GetSceneDiffuseGIPipeline());
        caps.supportsRaytracingPipeline = true;
        caps.maxDescriptorSets = 2;
        EXPECT_FALSE(pipelines->GetSceneDiffuseGIPipeline());
        caps.maxDescriptorSets = 3;
        if (backend == RHIBackendType::DX12)
        {
            caps.dx12.resourceBindingTier = 1;
            EXPECT_FALSE(pipelines->GetSceneDiffuseGIPipeline());
            caps.dx12.resourceBindingTier = 2;
            --caps.dx12.maxResourceDescriptors;
            EXPECT_FALSE(pipelines->GetSceneDiffuseGIPipeline());
        }
        else
        {
            caps.vulkan.storageBufferNonUniformIndexing = false;
            EXPECT_FALSE(pipelines->GetSceneDiffuseGIPipeline());
            caps.vulkan.storageBufferNonUniformIndexing = true;
            --caps.vulkan.maxStorageBuffers;
            EXPECT_FALSE(pipelines->GetSceneDiffuseGIPipeline());
            ++caps.vulkan.maxStorageBuffers;
            --caps.vulkan.maxStageResources;
            EXPECT_FALSE(pipelines->GetSceneDiffuseGIPipeline());
        }
        EXPECT_TRUE(provider.requests.empty());
        EXPECT_TRUE(device.capturedSetLayouts.empty());
        EXPECT_EQ(device.rayTracingPipelineCreateCount, 0u);
        EXPECT_FALSE(pipelines->GetSceneDiffuseGIShaderTable());
        EXPECT_TRUE(pipelines->GetDiffuseGIPipeline());
        EXPECT_TRUE(pipelines->GetLayeredDiffuseGIPipeline());
        EXPECT_TRUE(provider.requests.empty());
    }
}

TEST_F(PipelineCacheValidationFixture, SceneDiffuseGICachesOnlyTheMatchingProgramAndThreeLayouts)
{
    using namespace RVX;
    for (const auto backend : {RHIBackendType::DX12, RHIBackendType::Vulkan})
    {
        SCOPED_TRACE(static_cast<int>(backend));
        FakeDevice device(backend);
        ASSERT_TRUE(SupportsSceneGI(device.EnableSceneGI()));
        SceneGIProgramProvider provider;
        RenderShaderProgramLoader loader(provider, "Shaders");
        PipelineStateStore store;
        auto pipelines = CreateRayTracingPipelines();
        std::string error;
        std::vector<RayTracingLookupOutcome> events;
        const auto configure = [&]
        {
            pipelines->Configure(device, loader, store, "Shaders", RHIFormat::RGBA16_FLOAT,
                [&](std::string message) { error = std::move(message); },
                [&](const RayTracingLookupEvent& event) { events.push_back(event.outcome); });
            pipelines->SetReady();
        };
        configure();
        EXPECT_FALSE(pipelines->GetSceneDiffuseGIShaderTable());
        EXPECT_FALSE(pipelines->GetSceneDiffuseGISetLayout(0));
        RHIPipelineRef scene(pipelines->GetSceneDiffuseGIPipeline());
        ASSERT_TRUE(scene) << error;
        EXPECT_EQ(pipelines->GetSceneDiffuseGIPipeline(), scene.Get());
        EXPECT_EQ(events, (std::vector<RayTracingLookupOutcome>{
            RayTracingLookupOutcome::Created, RayTracingLookupOutcome::Hit}));
        EXPECT_FALSE(pipelines->GetDiffuseGISetLayout());
        EXPECT_FALSE(pipelines->GetLayeredDiffuseGISetLayout());
        EXPECT_EQ(device.scenePayloadSize, 128u);
        EXPECT_EQ(device.sceneAttributeSize, 8u);
        EXPECT_EQ(device.sceneRecursionDepth, 1u);
        EXPECT_EQ(device.rayTracingPipelineCreateCount, 1u);
        EXPECT_EQ(device.shaderTableCreateCount, 1u);
        ASSERT_TRUE(pipelines->GetSceneDiffuseGIShaderTable());
        EXPECT_EQ(pipelines->GetSceneDiffuseGIShaderTable()->GetRayTracingPipeline(), scene.Get());
        const auto deps = pipelines->GetDependencies(RayTracingPipelineKind::SceneDiffuseGI);
        ASSERT_TRUE(deps.layout);
        ASSERT_EQ(deps.layout->GetDescriptorSetLayouts().size(), 3u);
        using Type = RHIBindingType;
        constexpr std::array<Type,18> dynamicTypes{
            Type::AccelerationStructure, Type::StorageTexture, Type::SampledTexture, Type::SampledTexture,
            Type::SampledTexture, Type::Sampler, Type::UniformBuffer, Type::ShaderResourceBuffer,
            Type::ShaderResourceBuffer, Type::ShaderResourceBuffer, Type::StorageBuffer, Type::SampledTexture,
            Type::SampledTexture, Type::SampledTexture, Type::UniformBuffer, Type::ShaderResourceBuffer,
            Type::ShaderResourceBuffer, Type::ShaderResourceBuffer};
        for (uint32 set = 0; set < 3; ++set)
        {
            auto* layout = pipelines->GetSceneDiffuseGISetLayout(set);
            ASSERT_TRUE(layout);
            EXPECT_EQ(deps.setLayouts[set].Get(), layout);
            EXPECT_EQ(deps.layout->GetDescriptorSetLayouts()[set], layout);
            const auto& entries = layout->GetEntries();
            ASSERT_EQ(entries.size(), set == 0 ? 18u : set == 1 ? 1u : 4u);
            for (uint32 i = 0; i < entries.size(); ++i)
            {
                EXPECT_EQ(entries[i].binding, set == 0 ? i : i * 640u);
                EXPECT_EQ(entries[i].count, set == 0 ? 1u : 640u);
                EXPECT_EQ(entries[i].type, set == 0 ? dynamicTypes[i] :
                          set == 1 ? Type::SampledTexture : Type::ShaderResourceBuffer);
                EXPECT_EQ(entries[i].visibility, RHIShaderStage::AllRayTracing);
            }
        }
        EXPECT_FALSE(pipelines->GetSceneDiffuseGISetLayout(3));
        ASSERT_EQ(provider.requests.size(), 4u);
        constexpr std::array<const char*, 4> names{
            "DiffuseGIRayGen", "DiffuseGIMiss", "DiffuseGIAnyHit", "DiffuseGIClosestHit"};
        for (size_t i = 0; i < names.size(); ++i)
        {
            ASSERT_TRUE(deps.shaders[i]);
            EXPECT_EQ(provider.requests[i].backend, backend);
            EXPECT_EQ(provider.requests[i].logicalAssetId, "RayTracing/SceneDiffuseGI.hlsl");
            EXPECT_EQ(deps.shaders[i]->GetEntryPoint(), names[i]);
            EXPECT_EQ(deps.shaders[i]->GetStage(), provider.requests[i].stage);
        }
        ASSERT_NE(pipelines->GetDiffuseGIPipeline(), nullptr);
        ASSERT_NE(pipelines->GetLayeredDiffuseGIPipeline(), nullptr);
        EXPECT_NE(pipelines->GetDiffuseGISetLayout(), deps.setLayouts[0].Get());
        EXPECT_NE(pipelines->GetLayeredDiffuseGISetLayout(), deps.setLayouts[0].Get());
        EXPECT_EQ(pipelines->GetSceneDiffuseGIPipeline(), scene.Get());
        pipelines->Reset();
        EXPECT_FALSE(pipelines->GetSceneDiffuseGIShaderTable());
        EXPECT_FALSE(pipelines->GetDependencies(RayTracingPipelineKind::SceneDiffuseGI).layout);
        for (uint32 set = 0; set < 3; ++set)
            EXPECT_FALSE(pipelines->GetSceneDiffuseGISetLayout(set));
        configure();
        auto* replacement = pipelines->GetSceneDiffuseGIPipeline();
        ASSERT_TRUE(replacement);
        EXPECT_NE(replacement, scene.Get());
        EXPECT_EQ(provider.requests.size(), 8u);
        EXPECT_NE(pipelines->GetSceneDiffuseGISetLayout(2), deps.setLayouts[2].Get());
    }
}

TEST_F(PipelineCacheValidationFixture, SceneDiffuseGIFailuresPublishNoPartialOrFallbackState)
{
    using namespace RVX;
    using Fault = SceneGIProgramProvider::Fault;
    FakeDevice device;
    device.EnableSceneGI();
    SceneGIProgramProvider provider;
    RenderShaderProgramLoader loader(provider, "Shaders");
    PipelineStateStore store;
    auto pipelines = CreateRayTracingPipelines();
    std::string error;
    pipelines->Configure(device, loader, store, "Shaders", RHIFormat::RGBA16_FLOAT,
                         [&](std::string message) { error = std::move(message); }, {});
    pipelines->SetReady();
    auto* legacy = pipelines->GetDiffuseGIPipeline();
    ASSERT_TRUE(legacy);
    const auto reject = [&](std::string_view diagnostic)
    {
        error.clear();
        EXPECT_FALSE(pipelines->GetSceneDiffuseGIPipeline());
        EXPECT_NE(error.find(diagnostic), std::string::npos) << error;
        EXPECT_FALSE(pipelines->GetSceneDiffuseGIShaderTable());
        const auto deps = pipelines->GetDependencies(RayTracingPipelineKind::SceneDiffuseGI);
        EXPECT_FALSE(deps.layout);
        for (const auto& shader : deps.shaders)
            EXPECT_FALSE(shader);
        for (uint32 set = 0; set < 3; ++set)
        {
            EXPECT_FALSE(deps.setLayouts[set]);
            EXPECT_FALSE(pipelines->GetSceneDiffuseGISetLayout(set));
        }
        EXPECT_EQ(pipelines->GetDiffuseGIPipeline(), legacy);
    };
    provider.fault = Fault::MissingProgram;
    reject("DiffuseGIAnyHit");
    provider.fault = Fault::MissingSlot;
    reject("missing set 0 binding 17");
    provider.fault = Fault::ShortArray;
    reject("set 1 binding 0 count mismatch");
    provider.fault = Fault::WrongType;
    reject("set 2 binding 0 type mismatch");
    provider.fault = Fault::Duplicate;
    reject("duplicate set 0 binding 9");
    provider.fault = Fault::Extra;
    reject("unexpected set 3 binding 0");
    provider.fault = Fault::WrongEntry;
    reject("entry point");
    provider.fault = Fault::MissingReflection;
    reject("shader interface");
    provider.fault = Fault::ChangedReflection;
    reject("provider reflection");
    EXPECT_EQ(device.capturedSetLayouts.size(), 1u);
    provider.fault = Fault::None;
    device.failSceneLayout = "SceneGIGeometryLayout";
    reject("failed to create set 2");
    device.failSceneLayout.clear();
    device.failPipelineLayoutCreation = true;
    reject("pipeline layout");
    device.failPipelineLayoutCreation = false;
    device.failScenePipeline = true;
    reject("pipeline or matching shader table");
    device.failScenePipeline = false;
    device.failShaderTableCreation = true;
    reject("pipeline or matching shader table");
    device.failShaderTableCreation = false;
    device.wrongShaderTableOwner = true;
    reject("pipeline or matching shader table");
    device.wrongShaderTableOwner = false;
    EXPECT_TRUE(pipelines->GetSceneDiffuseGIPipeline());
    EXPECT_EQ(pipelines->GetDiffuseGIPipeline(), legacy);
}

TEST_F(PipelineCacheValidationFixture, SceneDiffuseGIGraphRetainsEveryLayoutAndShaderAcrossReset)
{
    using namespace RVX;
    FakeDevice device;
    device.EnableSceneGI();
    SceneGIProgramProvider provider;
    RenderShaderProgramLoader loader(provider, "Shaders");
    PipelineStateStore store;
    auto pipelines = CreateRayTracingPipelines();
    pipelines->Configure(device, loader, store, "Shaders", RHIFormat::RGBA16_FLOAT, {}, {});
    pipelines->SetReady();
    ASSERT_TRUE(pipelines->GetSceneDiffuseGIPipeline());
    const auto deps = pipelines->GetDependencies(RayTracingPipelineKind::SceneDiffuseGI);
    pipelines->Reset();
    const auto checkRefs = [&](uint32 expected)
    {
        EXPECT_EQ(deps.layout->GetRefCount(), expected);
        for (const auto& layout : deps.setLayouts)
            EXPECT_EQ(layout->GetRefCount(), expected);
        for (const auto& shader : deps.shaders)
            EXPECT_EQ(shader->GetRefCount(), expected);
    };
    checkRefs(1);
    RenderGraph graph;
    RenderGraphValidationAccess::SetDevice(graph, &device);
    struct Data { RGTextureHandle target; };
    const auto target = graph.CreateTexture(RHITextureDesc::RenderTarget(16, 16, RHIFormat::RGBA8_UNORM));
    graph.AddPass<Data>("SceneGIOwners", RenderGraphPassType::Graphics,
        [&](RenderGraphBuilder& builder, Data& data)
        {
            data.target = builder.Write(target, RHIResourceState::RenderTarget);
            EXPECT_TRUE(deps.RetainForSubmission(builder));
        },
        [&](const Data&, RenderGraphPassContext& context)
        {
            EXPECT_TRUE(deps.RetainForSubmission(context));
        });
    graph.SetExportState(target, RHIResourceState::ShaderResource);
    checkRefs(2);
    RenderGraphValidationAccess::Compile(graph);
    ASSERT_TRUE(graph.GetCompileStats().compileValid);
    DeferredLightingRecordingCommandContext commands;
    RenderGraphValidationAccess::Execute(graph, commands);
    auto execution = RenderGraphValidationAccess::TakeExecution(graph);
    ASSERT_TRUE(execution);
    RenderGraphValidationAccess::Reset(graph);
    checkRefs(3);
    EXPECT_TRUE(execution.AbortUnsubmitted());
    checkRefs(1);
}

TEST_F(PipelineCacheValidationFixture, LayeredDiffuseGIPipelinesKeepSeparateBindingsAndDependencies)
{
    using namespace RVX;
    FakeDevice device;
    device.EnableRayTracing();
    RecordingShaderProgramProvider provider;
    RenderShaderProgramLoader loader(provider, "Shaders");
    PipelineStateStore store;
    auto pipelines = CreateRayTracingPipelines();
    const auto configure = [&]
    {
        pipelines->Configure(device, loader, store, "Shaders", RHIFormat::RGBA16_FLOAT, {}, {});
    };
    configure();
    EXPECT_EQ(pipelines->GetLayeredDiffuseGIPipeline(), nullptr);
    EXPECT_EQ(pipelines->GetLayeredDiffuseGICompositePipeline(), nullptr);
    EXPECT_TRUE(provider.requests.empty());
    pipelines->SetReady();

    auto* layeredTrace = pipelines->GetLayeredDiffuseGIPipeline();
    auto* layeredComposite = pipelines->GetLayeredDiffuseGICompositePipeline();
    ASSERT_NE(layeredTrace, nullptr);
    ASSERT_NE(layeredComposite, nullptr);
    EXPECT_EQ(pipelines->GetDiffuseGISetLayout(), nullptr);
    EXPECT_EQ(pipelines->GetDiffuseGICompositeSetLayout(), nullptr);

    auto* singleTrace = pipelines->GetDiffuseGIPipeline();
    auto* singleComposite = pipelines->GetDiffuseGICompositePipeline();
    ASSERT_NE(singleTrace, nullptr);
    ASSERT_NE(singleComposite, nullptr);
    EXPECT_NE(singleTrace, layeredTrace);
    EXPECT_NE(singleComposite, layeredComposite);
    ASSERT_NE(pipelines->GetLayeredDiffuseGIShaderTable(), nullptr);
    ASSERT_NE(pipelines->GetDiffuseGIShaderTable(), nullptr);
    EXPECT_EQ(pipelines->GetLayeredDiffuseGIShaderTable()->GetRayTracingPipeline(), layeredTrace);
    EXPECT_EQ(pipelines->GetDiffuseGIShaderTable()->GetRayTracingPipeline(), singleTrace);
    EXPECT_NE(pipelines->GetLayeredDiffuseGIShaderTable(), pipelines->GetDiffuseGIShaderTable());

    const auto compareLayouts = [](RHIDescriptorSetLayout* single, RHIDescriptorSetLayout* layered,
                                   uint32 slot, RHIBindingType type, RHIShaderStage visibility)
    {
        ASSERT_NE(single, nullptr);
        ASSERT_NE(layered, nullptr);
        EXPECT_NE(single, layered);
        const auto& baseline = single->GetEntries();
        const auto& extension = layered->GetEntries();
        ASSERT_EQ(extension.size(), baseline.size() + 1);
        for (size_t i = 0; i < baseline.size(); ++i)
        {
            EXPECT_EQ(extension[i].binding, baseline[i].binding);
            EXPECT_EQ(extension[i].type, baseline[i].type);
            EXPECT_EQ(extension[i].visibility, baseline[i].visibility);
            EXPECT_EQ(extension[i].count, baseline[i].count);
        }
        EXPECT_EQ(extension.back().binding, slot);
        EXPECT_EQ(extension.back().type, type);
        EXPECT_EQ(extension.back().visibility, visibility);
        EXPECT_EQ(extension.back().count, 1u);
    };
    compareLayouts(pipelines->GetDiffuseGISetLayout(), pipelines->GetLayeredDiffuseGISetLayout(),
                   782, RHIBindingType::StorageTexture, RHIShaderStage::AllRayTracing);
    compareLayouts(pipelines->GetDiffuseGICompositeSetLayout(), pipelines->GetLayeredDiffuseGICompositeSetLayout(),
                   9, RHIBindingType::SampledTexture, RHIShaderStage::Compute);

    const auto layeredTraceDeps = pipelines->GetDependencies(RayTracingPipelineKind::LayeredDiffuseGI);
    const auto layeredCompositeDeps = pipelines->GetDependencies(RayTracingPipelineKind::LayeredDiffuseGIComposite);
    const auto singleTraceDeps = pipelines->GetDependencies(RayTracingPipelineKind::DiffuseGI);
    const auto singleCompositeDeps = pipelines->GetDependencies(RayTracingPipelineKind::DiffuseGIComposite);
    ASSERT_TRUE(layeredTraceDeps.layout && singleTraceDeps.layout);
    ASSERT_TRUE(layeredCompositeDeps.layout && singleCompositeDeps.layout);
    EXPECT_NE(layeredTraceDeps.layout.Get(), singleTraceDeps.layout.Get());
    EXPECT_NE(layeredCompositeDeps.layout.Get(), singleCompositeDeps.layout.Get());
    ASSERT_EQ(layeredTraceDeps.layout->GetDescriptorSetLayouts().size(), 1u);
    ASSERT_EQ(layeredCompositeDeps.layout->GetDescriptorSetLayouts().size(), 1u);
    EXPECT_EQ(layeredTraceDeps.layout->GetDescriptorSetLayouts()[0], pipelines->GetLayeredDiffuseGISetLayout());
    EXPECT_EQ(layeredCompositeDeps.layout->GetDescriptorSetLayouts()[0], pipelines->GetLayeredDiffuseGICompositeSetLayout());

    constexpr std::array stages{RHIShaderStage::RayGeneration, RHIShaderStage::Miss,
                                RHIShaderStage::AnyHit, RHIShaderStage::ClosestHit};
    constexpr std::array<const char*, 4> entries{
        "DiffuseGIRayGen", "DiffuseGIMiss", "DiffuseGIAnyHit", "DiffuseGIClosestHit"};
    ASSERT_EQ(provider.requests.size(), 10u);
    for (size_t i = 0; i < stages.size(); ++i)
    {
        ASSERT_TRUE(layeredTraceDeps.shaders[i] && singleTraceDeps.shaders[i]);
        EXPECT_NE(layeredTraceDeps.shaders[i].Get(), singleTraceDeps.shaders[i].Get());
        EXPECT_EQ(layeredTraceDeps.shaders[i]->GetStage(), stages[i]);
        EXPECT_EQ(provider.requests[i].logicalAssetId, "RayTracing/LayeredDiffuseGI.hlsl");
        EXPECT_EQ(provider.requests[i].entryPoint, entries[i]);
        EXPECT_EQ(provider.requests[i + 5].logicalAssetId, "RayTracing/RayTracedDiffuseGI.hlsl");
    }
    ASSERT_TRUE(layeredCompositeDeps.shaders[0] && singleCompositeDeps.shaders[0]);
    EXPECT_NE(layeredCompositeDeps.shaders[0].Get(), singleCompositeDeps.shaders[0].Get());
    EXPECT_EQ(layeredCompositeDeps.shaders[0]->GetStage(), RHIShaderStage::Compute);
    EXPECT_EQ(provider.requests[4].logicalAssetId, "RayTracing/LayeredDiffuseGIComposite.hlsl");
    EXPECT_EQ(provider.requests[4].entryPoint, "CSMain");
    EXPECT_EQ(provider.requests[9].logicalAssetId, "RayTracing/DiffuseGIComposite.hlsl");
    EXPECT_EQ(pipelines->GetLayeredDiffuseGIPipeline(), layeredTrace);
    EXPECT_EQ(pipelines->GetLayeredDiffuseGICompositePipeline(), layeredComposite);
    EXPECT_EQ(pipelines->GetDiffuseGIPipeline(), singleTrace);
    EXPECT_EQ(pipelines->GetDiffuseGICompositePipeline(), singleComposite);
    EXPECT_EQ(provider.requests.size(), 10u);

    const RHIPipelineRef retainedLayeredTrace(layeredTrace);
    const RHIPipelineRef retainedLayeredComposite(layeredComposite);
    configure();
    EXPECT_EQ(pipelines->GetLayeredDiffuseGISetLayout(), nullptr);
    EXPECT_EQ(pipelines->GetLayeredDiffuseGIShaderTable(), nullptr);
    EXPECT_EQ(pipelines->GetLayeredDiffuseGICompositeSetLayout(), nullptr);
    EXPECT_EQ(pipelines->GetDependencies(RayTracingPipelineKind::LayeredDiffuseGI).layout.Get(), nullptr);
    EXPECT_EQ(pipelines->GetDependencies(RayTracingPipelineKind::LayeredDiffuseGIComposite).shaders[0].Get(), nullptr);
    EXPECT_EQ(pipelines->GetLayeredDiffuseGIPipeline(), nullptr);
    pipelines->SetReady();
    EXPECT_NE(pipelines->GetLayeredDiffuseGIPipeline(), nullptr);
    EXPECT_NE(pipelines->GetLayeredDiffuseGICompositePipeline(), nullptr);
    EXPECT_NE(pipelines->GetLayeredDiffuseGIPipeline(), retainedLayeredTrace.Get());
    EXPECT_NE(pipelines->GetLayeredDiffuseGICompositePipeline(), retainedLayeredComposite.Get());
    EXPECT_NE(pipelines->GetDependencies(RayTracingPipelineKind::LayeredDiffuseGI).layout.Get(),
              layeredTraceDeps.layout.Get());
    EXPECT_EQ(provider.requests.size(), 15u);
}

TEST_F(PipelineCacheValidationFixture, MissingLayeredDiffuseGIProgramsDoNotPublishFallbackOrPartialState)
{
    using namespace RVX;
    FakeDevice device;
    device.EnableRayTracing();
    RecordingShaderProgramProvider provider;
    RenderShaderProgramLoader loader(provider, "Shaders");
    PipelineStateStore store;
    auto pipelines = CreateRayTracingPipelines();
    std::string error;
    pipelines->Configure(device, loader, store, "Shaders", RHIFormat::RGBA16_FLOAT,
                         [&](std::string message) { error = std::move(message); }, {});
    pipelines->SetReady();
    auto* singleTrace = pipelines->GetDiffuseGIPipeline();
    auto* singleComposite = pipelines->GetDiffuseGICompositePipeline();
    ASSERT_NE(singleTrace, nullptr);
    ASSERT_NE(singleComposite, nullptr);

    provider.rejectedAsset = "RayTracing/LayeredDiffuseGI.hlsl";
    provider.rejectedEntryPoint = "DiffuseGIAnyHit";
    EXPECT_EQ(pipelines->GetLayeredDiffuseGIPipeline(), nullptr);
    EXPECT_NE(error.find(provider.rejectedAsset), std::string::npos);
    EXPECT_EQ(pipelines->GetLayeredDiffuseGISetLayout(), nullptr);
    EXPECT_EQ(pipelines->GetLayeredDiffuseGIShaderTable(), nullptr);
    EXPECT_EQ(pipelines->GetDependencies(RayTracingPipelineKind::LayeredDiffuseGI).shaders[0].Get(), nullptr);
    EXPECT_EQ(device.rayTracingPipelineCreateCount, 1u);

    provider.rejectedAsset = "RayTracing/LayeredDiffuseGIComposite.hlsl";
    provider.rejectedEntryPoint.clear();
    EXPECT_EQ(pipelines->GetLayeredDiffuseGICompositePipeline(), nullptr);
    EXPECT_NE(error.find(provider.rejectedAsset), std::string::npos);
    EXPECT_EQ(pipelines->GetLayeredDiffuseGICompositeSetLayout(), nullptr);
    EXPECT_EQ(pipelines->GetDependencies(RayTracingPipelineKind::LayeredDiffuseGIComposite).layout.Get(), nullptr);
    EXPECT_EQ(device.capturedComputePipelines.size(), 1u);

    provider.rejectedAsset.clear();
    device.failShaderTableCreation = true;
    EXPECT_EQ(pipelines->GetLayeredDiffuseGIPipeline(), nullptr);
    EXPECT_EQ(pipelines->GetLayeredDiffuseGISetLayout(), nullptr);
    EXPECT_EQ(pipelines->GetLayeredDiffuseGIShaderTable(), nullptr);
    EXPECT_EQ(pipelines->GetDependencies(RayTracingPipelineKind::LayeredDiffuseGI).layout.Get(), nullptr);
    device.failShaderTableCreation = false;
    EXPECT_NE(pipelines->GetLayeredDiffuseGIPipeline(), nullptr);
    EXPECT_NE(pipelines->GetLayeredDiffuseGICompositePipeline(), nullptr);
    EXPECT_EQ(pipelines->GetDiffuseGIPipeline(), singleTrace);
    EXPECT_EQ(pipelines->GetDiffuseGICompositePipeline(), singleComposite);
    EXPECT_EQ(device.rayTracingPipelineCreateCount, 3u);
    EXPECT_EQ(device.shaderTableCreateCount, 3u);
    EXPECT_EQ(device.capturedComputePipelines.size(), 2u);
}

TEST_F(PipelineCacheValidationFixture, NullDeviceFailsWithVisibleError)
{
    PipelineCacheForValidation cache;
    EXPECT_FALSE(cache.Initialize(nullptr, ""));
    EXPECT_NE(cache.GetLastError().find("Invalid device"), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, MissingRasterOwnerFailsWithoutExposingPipelines)
{
    FakeDevice device;
    RVX::PipelineCache cache(
        RVX::Tests::GetDeterministicShaderProgramProvider(),
        RVX::CreateToneBloomPipelines(),
        RVX::CreateDeferredLightingPipelines(),
        RVX::CreateRayTracingPipelines(),
        nullptr,
        RVX::CreatePostProcessPipelines());

    constexpr auto opaque = RVX::MaterialPipelineVariant::Opaque;
    constexpr auto target = RVX::RHIFormat::BGRA8_UNORM;
    constexpr auto rigid = RVX::DefaultLitDirectVertexInputMode::Rigid;
    const auto expectNoPipeline = [&]
    {
        EXPECT_FALSE(cache.IsInitialized());
        EXPECT_EQ(cache.GetPipelineForVariant(opaque), nullptr);
        EXPECT_EQ(cache.GetPipelineForVariant(opaque, target, rigid), nullptr);
        EXPECT_EQ(cache.GetDepthOnlyPipeline(), nullptr);
        EXPECT_EQ(cache.GetDepthOnlyPipeline(rigid), nullptr);
        EXPECT_EQ(cache.GetForwardSurfaceDataPipelineForVariant(opaque, target, rigid), nullptr);
        EXPECT_EQ(cache.GetGBufferPipelineForVariant(opaque, rigid), nullptr);
        EXPECT_EQ(cache.GetTransparentTemporalRasterPipeline(rigid, RVX::MaterialCullMode::Back, false, false), nullptr);
    };

    expectNoPipeline();
    ASSERT_FALSE(cache.Initialize(&device, ""));
    EXPECT_NE(cache.GetLastError().find("Raster pipeline family was not injected"),
              std::string::npos);
    expectNoPipeline();
    cache.Shutdown();
    expectNoPipeline();
}

TEST_F(PipelineCacheValidationFixture, MissingInjectedProviderFailsWithVisibleError)
{
    FakeDevice device;
    RVX::PipelineCache cache;

    EXPECT_FALSE(cache.Initialize(&device, ""));
    EXPECT_NE(
        cache.GetLastError().find("provider was not injected"),
        std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, MissingShaderProgramFailsWithVisibleError)
{
    FakeDevice device;
    MissingShaderProgramProvider provider;
    RVX::PipelineCache cache(provider);

    EXPECT_FALSE(cache.Initialize(&device, ""));
    EXPECT_NE(
        cache.GetLastError().find("Shader program not found"),
        std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, FailedShaderCreationFailsWithVisibleError)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    device.failShaderCreation = true;

    PipelineCacheForValidation cache;
    EXPECT_FALSE(cache.Initialize(&device, FindShaderDirectory().string()));
    EXPECT_NE(cache.GetLastError().find("vertex shader"), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, MissingToneMappingShaderFailsWithVisibleError)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const fs::path sourceDir = FindShaderDirectory();
    TempDirectory temp("rvx_pipeline_missing_tonemapping_shader");
    fs::copy_file(sourceDir / "DefaultLit.hlsl", temp.Path() / "DefaultLit.hlsl");
    fs::copy_file(sourceDir / "DepthOnly.hlsl", temp.Path() / "DepthOnly.hlsl");
    fs::copy(sourceDir / "Include", temp.Path() / "Include", fs::copy_options::recursive);
    fs::create_directories(temp.Path() / "PostProcess");

    FakeDevice device;
    RVX::Tests::DeterministicShaderProgramProvider provider(temp.Path());
    PipelineCacheForValidation cache(provider);

    EXPECT_FALSE(cache.Initialize(&device, temp.Path().string()));
    EXPECT_NE(cache.GetLastError().find("not found"), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, MissingBloomShaderFailsWithVisibleError)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const fs::path sourceDir = FindShaderDirectory();
    TempDirectory temp("rvx_pipeline_missing_bloom_shader");
    fs::copy_file(sourceDir / "DefaultLit.hlsl", temp.Path() / "DefaultLit.hlsl");
    fs::copy_file(sourceDir / "DepthOnly.hlsl", temp.Path() / "DepthOnly.hlsl");
    fs::copy(sourceDir / "Include", temp.Path() / "Include", fs::copy_options::recursive);
    fs::create_directories(temp.Path() / "PostProcess");
    fs::copy_file(sourceDir / "PostProcess" / "ToneMapping.hlsl",
                  temp.Path() / "PostProcess" / "ToneMapping.hlsl");

    FakeDevice device;
    RVX::Tests::DeterministicShaderProgramProvider provider(temp.Path());
    PipelineCacheForValidation cache(provider);

    EXPECT_FALSE(cache.Initialize(&device, temp.Path().string()));
    EXPECT_NE(cache.GetLastError().find("not found"), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, MissingGTAOShaderFailsWithVisibleError)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const fs::path sourceDir = FindShaderDirectory();
    TempDirectory temp("rvx_pipeline_missing_gtao_shader");
    fs::copy_file(sourceDir / "DefaultLit.hlsl", temp.Path() / "DefaultLit.hlsl");
    fs::copy_file(sourceDir / "DepthOnly.hlsl", temp.Path() / "DepthOnly.hlsl");
    fs::copy(sourceDir / "Include", temp.Path() / "Include", fs::copy_options::recursive);
    fs::create_directories(temp.Path() / "PostProcess");
    fs::copy_file(sourceDir / "PostProcess" / "ToneMapping.hlsl",
                  temp.Path() / "PostProcess" / "ToneMapping.hlsl");
    fs::copy_file(sourceDir / "PostProcess" / "Bloom.hlsl",
                  temp.Path() / "PostProcess" / "Bloom.hlsl");

    FakeDevice device;
    RVX::Tests::DeterministicShaderProgramProvider provider(temp.Path());
    PipelineCacheForValidation cache(provider);

    EXPECT_FALSE(cache.Initialize(&device, temp.Path().string()));
    EXPECT_NE(cache.GetLastError().find("not found"), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, MissingCameraVelocityShaderFailsWithVisibleError)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    TempDirectory temp("rvx_pipeline_missing_camera_velocity_shader");
    const fs::path shaderDir = CopyShaderDirectoryToTemp(temp.Path());
    fs::remove(shaderDir / "PostProcess" / "CameraVelocity.hlsl");

    FakeDevice device;
    RVX::Tests::DeterministicShaderProgramProvider provider(shaderDir);
    PipelineCacheForValidation cache(provider);

    EXPECT_FALSE(cache.Initialize(&device, shaderDir.string()));
    EXPECT_NE(cache.GetLastError().find("not found"), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, MissingObjectVelocityShaderFailsWithVisibleError)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    TempDirectory temp("rvx_pipeline_missing_object_velocity_shader");
    const fs::path shaderDir = CopyShaderDirectoryToTemp(temp.Path());
    fs::remove(shaderDir / "ObjectVelocity.hlsl");

    FakeDevice device;
    RVX::Tests::DeterministicShaderProgramProvider provider(shaderDir);
    PipelineCacheForValidation cache(provider);

    EXPECT_FALSE(cache.Initialize(&device, shaderDir.string()));
    EXPECT_NE(cache.GetLastError().find("not found"), std::string::npos);
}
TEST_F(PipelineCacheValidationFixture, MissingFXAAShaderFailsWithVisibleError)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const fs::path sourceDir = FindShaderDirectory();
    TempDirectory temp("rvx_pipeline_missing_fxaa_shader");
    fs::copy_file(sourceDir / "DefaultLit.hlsl", temp.Path() / "DefaultLit.hlsl");
    fs::copy_file(sourceDir / "DepthOnly.hlsl", temp.Path() / "DepthOnly.hlsl");
    fs::copy(sourceDir / "Include", temp.Path() / "Include", fs::copy_options::recursive);
    fs::create_directories(temp.Path() / "PostProcess");
    fs::copy_file(sourceDir / "PostProcess" / "ToneMapping.hlsl",
                  temp.Path() / "PostProcess" / "ToneMapping.hlsl");
    fs::copy_file(sourceDir / "PostProcess" / "Bloom.hlsl",
                  temp.Path() / "PostProcess" / "Bloom.hlsl");
    fs::copy_file(sourceDir / "PostProcess" / "CameraVelocity.hlsl",
                  temp.Path() / "PostProcess" / "CameraVelocity.hlsl");
    fs::copy_file(sourceDir / "ObjectVelocity.hlsl", temp.Path() / "ObjectVelocity.hlsl");
    fs::copy_file(sourceDir / "PostProcess" / "ColorGrading.hlsl",
                  temp.Path() / "PostProcess" / "ColorGrading.hlsl");
    fs::copy_file(sourceDir / "PostProcess" / "ChromaticAberration.hlsl",
                  temp.Path() / "PostProcess" / "ChromaticAberration.hlsl");
    fs::copy_file(sourceDir / "PostProcess" / "FilmGrain.hlsl",
                  temp.Path() / "PostProcess" / "FilmGrain.hlsl");

    FakeDevice device;
    RVX::Tests::DeterministicShaderProgramProvider provider(temp.Path());
    PipelineCacheForValidation cache(provider);

    EXPECT_FALSE(cache.Initialize(&device, temp.Path().string()));
    EXPECT_NE(cache.GetLastError().find("not found"), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture,
       MissingExposureComputeShaderFailsClosedWithVisibleError)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    TempDirectory temp("rvx_pipeline_missing_exposure_compute_shader");
    const fs::path shaderDir = CopyShaderDirectoryToTemp(temp.Path());
    fs::remove(shaderDir / "PostProcess" / "Exposure.hlsl");

    FakeDevice device;
    // Exposure programs are an optional compute family; enable the capability
    // so this test reaches the missing-file contract instead of correctly
    // omitting that family on a compatibility fake.
    device.EnableNativeTimelineCompletion();
    RVX::Tests::DeterministicShaderProgramProvider provider(shaderDir);
    PipelineCacheForValidation cache(provider);

    EXPECT_FALSE(cache.Initialize(&device, shaderDir.string()));
    EXPECT_NE(cache.GetLastError().find("exposure"), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, MissingTAAShaderFailsClosedWithVisibleError)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    TempDirectory temp("rvx_pipeline_missing_taa_shader");
    const fs::path shaderDir = CopyShaderDirectoryToTemp(temp.Path());
    fs::remove(shaderDir / "PostProcess" / "TAA.hlsl");

    FakeDevice device;
    RVX::Tests::DeterministicShaderProgramProvider provider(shaderDir);
    PipelineCacheForValidation cache(provider);

    EXPECT_FALSE(cache.Initialize(&device, shaderDir.string()));
    EXPECT_NE(cache.GetLastError().find("not found"), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, MissingFilmGrainShaderFailsWithVisibleError)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const fs::path sourceDir = FindShaderDirectory();
    TempDirectory temp("rvx_pipeline_missing_film_grain_shader");
    fs::copy_file(sourceDir / "DefaultLit.hlsl", temp.Path() / "DefaultLit.hlsl");
    fs::copy_file(sourceDir / "DepthOnly.hlsl", temp.Path() / "DepthOnly.hlsl");
    fs::copy(sourceDir / "Include", temp.Path() / "Include", fs::copy_options::recursive);
    fs::create_directories(temp.Path() / "PostProcess");
    fs::copy_file(sourceDir / "PostProcess" / "ToneMapping.hlsl",
                  temp.Path() / "PostProcess" / "ToneMapping.hlsl");
    fs::copy_file(sourceDir / "PostProcess" / "Bloom.hlsl",
                  temp.Path() / "PostProcess" / "Bloom.hlsl");
    fs::copy_file(sourceDir / "PostProcess" / "CameraVelocity.hlsl",
                  temp.Path() / "PostProcess" / "CameraVelocity.hlsl");
    fs::copy_file(sourceDir / "ObjectVelocity.hlsl", temp.Path() / "ObjectVelocity.hlsl");
    fs::copy_file(sourceDir / "PostProcess" / "ColorGrading.hlsl",
                  temp.Path() / "PostProcess" / "ColorGrading.hlsl");
    fs::copy_file(sourceDir / "PostProcess" / "ChromaticAberration.hlsl",
                  temp.Path() / "PostProcess" / "ChromaticAberration.hlsl");

    FakeDevice device;
    RVX::Tests::DeterministicShaderProgramProvider provider(temp.Path());
    PipelineCacheForValidation cache(provider);

    EXPECT_FALSE(cache.Initialize(&device, temp.Path().string()));
    EXPECT_NE(cache.GetLastError().find("not found"), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, MissingChromaticAberrationShaderFailsWithVisibleError)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const fs::path sourceDir = FindShaderDirectory();
    TempDirectory temp("rvx_pipeline_missing_chromatic_aberration_shader");
    fs::copy_file(sourceDir / "DefaultLit.hlsl", temp.Path() / "DefaultLit.hlsl");
    fs::copy_file(sourceDir / "DepthOnly.hlsl", temp.Path() / "DepthOnly.hlsl");
    fs::copy(sourceDir / "Include", temp.Path() / "Include", fs::copy_options::recursive);
    fs::create_directories(temp.Path() / "PostProcess");
    fs::copy_file(sourceDir / "PostProcess" / "ToneMapping.hlsl",
                  temp.Path() / "PostProcess" / "ToneMapping.hlsl");
    fs::copy_file(sourceDir / "PostProcess" / "Bloom.hlsl",
                  temp.Path() / "PostProcess" / "Bloom.hlsl");
    fs::copy_file(sourceDir / "PostProcess" / "CameraVelocity.hlsl",
                  temp.Path() / "PostProcess" / "CameraVelocity.hlsl");
    fs::copy_file(sourceDir / "ObjectVelocity.hlsl", temp.Path() / "ObjectVelocity.hlsl");
    fs::copy_file(sourceDir / "PostProcess" / "ColorGrading.hlsl",
                  temp.Path() / "PostProcess" / "ColorGrading.hlsl");

    FakeDevice device;
    RVX::Tests::DeterministicShaderProgramProvider provider(temp.Path());
    PipelineCacheForValidation cache(provider);

    EXPECT_FALSE(cache.Initialize(&device, temp.Path().string()));
    EXPECT_NE(cache.GetLastError().find("not found"), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, MissingColorGradingShaderFailsWithVisibleError)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const fs::path sourceDir = FindShaderDirectory();
    TempDirectory temp("rvx_pipeline_missing_colorgrading_shader");
    fs::copy_file(sourceDir / "DefaultLit.hlsl", temp.Path() / "DefaultLit.hlsl");
    fs::copy_file(sourceDir / "DepthOnly.hlsl", temp.Path() / "DepthOnly.hlsl");
    fs::copy(sourceDir / "Include", temp.Path() / "Include", fs::copy_options::recursive);
    fs::create_directories(temp.Path() / "PostProcess");
    fs::copy_file(sourceDir / "PostProcess" / "ToneMapping.hlsl",
                  temp.Path() / "PostProcess" / "ToneMapping.hlsl");
    fs::copy_file(sourceDir / "PostProcess" / "Bloom.hlsl",
                  temp.Path() / "PostProcess" / "Bloom.hlsl");
    fs::copy_file(sourceDir / "PostProcess" / "CameraVelocity.hlsl",
                  temp.Path() / "PostProcess" / "CameraVelocity.hlsl");
    fs::copy_file(sourceDir / "ObjectVelocity.hlsl", temp.Path() / "ObjectVelocity.hlsl");

    FakeDevice device;
    RVX::Tests::DeterministicShaderProgramProvider provider(temp.Path());
    PipelineCacheForValidation cache(provider);

    EXPECT_FALSE(cache.Initialize(&device, temp.Path().string()));
    EXPECT_NE(cache.GetLastError().find("not found"), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, MissingVignetteShaderFailsWithVisibleError)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const fs::path sourceDir = FindShaderDirectory();
    TempDirectory temp("rvx_pipeline_missing_vignette_shader");
    fs::copy_file(sourceDir / "DefaultLit.hlsl", temp.Path() / "DefaultLit.hlsl");
    fs::copy_file(sourceDir / "DepthOnly.hlsl", temp.Path() / "DepthOnly.hlsl");
    fs::copy(sourceDir / "Include", temp.Path() / "Include", fs::copy_options::recursive);
    fs::create_directories(temp.Path() / "PostProcess");
    fs::copy_file(sourceDir / "PostProcess" / "ToneMapping.hlsl",
                  temp.Path() / "PostProcess" / "ToneMapping.hlsl");
    fs::copy_file(sourceDir / "PostProcess" / "Bloom.hlsl",
                  temp.Path() / "PostProcess" / "Bloom.hlsl");
    fs::copy_file(sourceDir / "PostProcess" / "CameraVelocity.hlsl",
                  temp.Path() / "PostProcess" / "CameraVelocity.hlsl");
    fs::copy_file(sourceDir / "ObjectVelocity.hlsl", temp.Path() / "ObjectVelocity.hlsl");
    fs::copy_file(sourceDir / "PostProcess" / "ColorGrading.hlsl",
                  temp.Path() / "PostProcess" / "ColorGrading.hlsl");
    fs::copy_file(sourceDir / "PostProcess" / "ChromaticAberration.hlsl",
                  temp.Path() / "PostProcess" / "ChromaticAberration.hlsl");
    fs::copy_file(sourceDir / "PostProcess" / "FilmGrain.hlsl",
                  temp.Path() / "PostProcess" / "FilmGrain.hlsl");
    fs::copy_file(sourceDir / "PostProcess" / "FXAA.hlsl",
                  temp.Path() / "PostProcess" / "FXAA.hlsl");

    FakeDevice device;
    RVX::Tests::DeterministicShaderProgramProvider provider(temp.Path());
    PipelineCacheForValidation cache(provider);

    EXPECT_FALSE(cache.Initialize(&device, temp.Path().string()));
    EXPECT_NE(cache.GetLastError().find("not found"), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, MissingSkyboxShaderFailsWithVisibleError)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const fs::path sourceDir = FindShaderDirectory();
    TempDirectory temp("rvx_pipeline_missing_skybox_shader");
    fs::copy_file(sourceDir / "DefaultLit.hlsl", temp.Path() / "DefaultLit.hlsl");
    fs::copy_file(sourceDir / "DepthOnly.hlsl", temp.Path() / "DepthOnly.hlsl");
    fs::copy(sourceDir / "Include", temp.Path() / "Include", fs::copy_options::recursive);
    fs::create_directories(temp.Path() / "PostProcess");
    fs::copy_file(sourceDir / "PostProcess" / "ToneMapping.hlsl",
                  temp.Path() / "PostProcess" / "ToneMapping.hlsl");
    fs::copy_file(sourceDir / "PostProcess" / "Bloom.hlsl",
                  temp.Path() / "PostProcess" / "Bloom.hlsl");
    fs::copy_file(sourceDir / "PostProcess" / "CameraVelocity.hlsl",
                  temp.Path() / "PostProcess" / "CameraVelocity.hlsl");
    fs::copy_file(sourceDir / "ObjectVelocity.hlsl", temp.Path() / "ObjectVelocity.hlsl");
    fs::copy_file(sourceDir / "PostProcess" / "ColorGrading.hlsl",
                  temp.Path() / "PostProcess" / "ColorGrading.hlsl");
    fs::copy_file(sourceDir / "PostProcess" / "ChromaticAberration.hlsl",
                  temp.Path() / "PostProcess" / "ChromaticAberration.hlsl");
    fs::copy_file(sourceDir / "PostProcess" / "FilmGrain.hlsl",
                  temp.Path() / "PostProcess" / "FilmGrain.hlsl");
    fs::copy_file(sourceDir / "PostProcess" / "FXAA.hlsl",
                  temp.Path() / "PostProcess" / "FXAA.hlsl");
    fs::copy_file(sourceDir / "PostProcess" / "Vignette.hlsl",
                  temp.Path() / "PostProcess" / "Vignette.hlsl");
    fs::copy_file(sourceDir / "UI.hlsl", temp.Path() / "UI.hlsl");

    FakeDevice device;
    RVX::Tests::DeterministicShaderProgramProvider provider(temp.Path());
    PipelineCacheForValidation cache(provider);

    EXPECT_FALSE(cache.Initialize(&device, temp.Path().string()));
    EXPECT_NE(cache.GetLastError().find("not found"), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, MissingUIShaderFailsWithVisibleError)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const fs::path sourceDir = FindShaderDirectory();
    TempDirectory temp("rvx_pipeline_missing_ui_shader");
    fs::copy_file(sourceDir / "DefaultLit.hlsl", temp.Path() / "DefaultLit.hlsl");
    fs::copy_file(sourceDir / "DepthOnly.hlsl", temp.Path() / "DepthOnly.hlsl");
    fs::copy(sourceDir / "Include", temp.Path() / "Include", fs::copy_options::recursive);
    fs::create_directories(temp.Path() / "PostProcess");
    fs::copy_file(sourceDir / "PostProcess" / "ToneMapping.hlsl",
                  temp.Path() / "PostProcess" / "ToneMapping.hlsl");
    fs::copy_file(sourceDir / "PostProcess" / "Bloom.hlsl",
                  temp.Path() / "PostProcess" / "Bloom.hlsl");
    fs::copy_file(sourceDir / "PostProcess" / "CameraVelocity.hlsl",
                  temp.Path() / "PostProcess" / "CameraVelocity.hlsl");
    fs::copy_file(sourceDir / "ObjectVelocity.hlsl", temp.Path() / "ObjectVelocity.hlsl");
    fs::copy_file(sourceDir / "PostProcess" / "ColorGrading.hlsl",
                  temp.Path() / "PostProcess" / "ColorGrading.hlsl");
    fs::copy_file(sourceDir / "PostProcess" / "ChromaticAberration.hlsl",
                  temp.Path() / "PostProcess" / "ChromaticAberration.hlsl");
    fs::copy_file(sourceDir / "PostProcess" / "FilmGrain.hlsl",
                  temp.Path() / "PostProcess" / "FilmGrain.hlsl");
    fs::copy_file(sourceDir / "PostProcess" / "FXAA.hlsl",
                  temp.Path() / "PostProcess" / "FXAA.hlsl");
    fs::copy_file(sourceDir / "PostProcess" / "Vignette.hlsl",
                  temp.Path() / "PostProcess" / "Vignette.hlsl");

    FakeDevice device;
    RVX::Tests::DeterministicShaderProgramProvider provider(temp.Path());
    PipelineCacheForValidation cache(provider);

    EXPECT_FALSE(cache.Initialize(&device, temp.Path().string()));
    EXPECT_NE(cache.GetLastError().find("not found"), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, MissingRayTracedReflectionCompositeShaderFailsWithVisibleError)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    TempDirectory temp("rvx_pipeline_missing_rt_reflection_composite_shader");
    const fs::path shaderDir = CopyShaderDirectoryToTemp(temp.Path());
    fs::remove(shaderDir / "PostProcess" / "RayTracedReflectionComposite.hlsl");

    FakeDevice device;
    RVX::Tests::DeterministicShaderProgramProvider provider(shaderDir);
    PipelineCacheForValidation cache(provider);

    EXPECT_FALSE(cache.Initialize(&device, shaderDir.string()));
    EXPECT_NE(cache.GetLastError().find("not found"),
              std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, MissingRayTracedReflectionDenoiseShaderFailsWithVisibleError)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    TempDirectory temp("rvx_pipeline_missing_rt_reflection_denoise_shader");
    const fs::path shaderDir = CopyShaderDirectoryToTemp(temp.Path());
    fs::remove(shaderDir / "PostProcess" / "RayTracedReflectionDenoise.hlsl");

    FakeDevice device;
    RVX::Tests::DeterministicShaderProgramProvider provider(shaderDir);
    PipelineCacheForValidation cache(provider);

    EXPECT_FALSE(cache.Initialize(&device, shaderDir.string()));
    EXPECT_NE(cache.GetLastError().find("not found"),
              std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, GTAOPipelineFamilyUsesReflectedDescriptorLayout)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()))
        << cache.GetLastError();
    ASSERT_NE(cache.GetGTAOLayout(), nullptr);
    ASSERT_NE(cache.GetGTAOSetLayout(), nullptr);

    const auto layoutIt = std::find_if(
        device.capturedSetLayouts.begin(), device.capturedSetLayouts.end(),
        [](const RVX::RHIDescriptorSetLayoutDesc& desc)
        {
            return desc.debugName && std::string(desc.debugName) == "GTAOSetLayout";
        });
    ASSERT_NE(layoutIt, device.capturedSetLayouts.end());
    ASSERT_EQ(layoutIt->entries.size(), 8u);

    const RVX::RHIBindingLayoutEntry* const constants = FindBinding(*layoutIt, 0);
    ASSERT_NE(constants, nullptr);
    EXPECT_EQ(constants->type, RVX::RHIBindingType::UniformBuffer);
    EXPECT_TRUE(RVX::HasFlag(constants->visibility, RVX::RHIShaderStage::Pixel));

    for (RVX::uint32 binding = 1; binding <= 6; ++binding)
    {
        const RVX::RHIBindingLayoutEntry* const texture =
            FindBinding(*layoutIt, binding);
        ASSERT_NE(texture, nullptr);
        EXPECT_EQ(texture->type, RVX::RHIBindingType::SampledTexture);
        EXPECT_TRUE(RVX::HasFlag(texture->visibility, RVX::RHIShaderStage::Pixel));
    }

    const RVX::RHIBindingLayoutEntry* const sampler = FindBinding(*layoutIt, 7);
    ASSERT_NE(sampler, nullptr);
    EXPECT_EQ(sampler->type, RVX::RHIBindingType::Sampler);
    EXPECT_TRUE(RVX::HasFlag(sampler->visibility, RVX::RHIShaderStage::Pixel));
}

TEST_F(PipelineCacheValidationFixture,
       SSRPipelineFamilyUsesClosedProbeArrayDescriptorLayout)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()))
        << cache.GetLastError();
    ASSERT_NE(cache.GetSSRLayout(), nullptr);
    ASSERT_NE(cache.GetSSRSetLayout(), nullptr);

    const auto layoutIt = std::find_if(
        device.capturedSetLayouts.begin(), device.capturedSetLayouts.end(),
        [](const RVX::RHIDescriptorSetLayoutDesc& desc)
        {
            return desc.debugName && std::string(desc.debugName) == "SSRSetLayout";
        });
    ASSERT_NE(layoutIt, device.capturedSetLayouts.end());
    ASSERT_EQ(layoutIt->entries.size(), 12u);

    const RVX::RHIBindingLayoutEntry* const constants = FindBinding(*layoutIt, 0);
    ASSERT_NE(constants, nullptr);
    EXPECT_EQ(constants->type, RVX::RHIBindingType::UniformBuffer);
    EXPECT_EQ(constants->count, 1u);
    EXPECT_TRUE(RVX::HasFlag(constants->visibility, RVX::RHIShaderStage::Pixel));

    for (RVX::uint32 binding = 1; binding <= 6; ++binding)
    {
        const RVX::RHIBindingLayoutEntry* const texture =
            FindBinding(*layoutIt, binding);
        ASSERT_NE(texture, nullptr);
        EXPECT_EQ(texture->type, RVX::RHIBindingType::SampledTexture);
        EXPECT_EQ(texture->count, 1u);
        EXPECT_TRUE(RVX::HasFlag(texture->visibility, RVX::RHIShaderStage::Pixel));
    }

    const RVX::RHIBindingLayoutEntry* const localProbeArray =
        FindBinding(*layoutIt, 7);
    ASSERT_NE(localProbeArray, nullptr);
    EXPECT_EQ(localProbeArray->type, RVX::RHIBindingType::SampledTexture);
    EXPECT_EQ(localProbeArray->count, 8u);
    EXPECT_TRUE(RVX::HasFlag(localProbeArray->visibility,
                             RVX::RHIShaderStage::Pixel));

    const RVX::RHIBindingLayoutEntry* const baseIndirectSpecular =
        FindBinding(*layoutIt, 15);
    ASSERT_NE(baseIndirectSpecular, nullptr);
    EXPECT_EQ(baseIndirectSpecular->type, RVX::RHIBindingType::SampledTexture);
    EXPECT_EQ(baseIndirectSpecular->count, 1u);
    EXPECT_TRUE(RVX::HasFlag(baseIndirectSpecular->visibility,
                             RVX::RHIShaderStage::Pixel));

    const RVX::RHIBindingLayoutEntry* const exposureState =
        FindBinding(*layoutIt, 16);
    ASSERT_NE(exposureState, nullptr);
    EXPECT_EQ(exposureState->type,
              RVX::RHIBindingType::ShaderResourceBuffer);
    EXPECT_EQ(exposureState->count, 1u);
    EXPECT_TRUE(RVX::HasFlag(exposureState->visibility,
                             RVX::RHIShaderStage::Pixel));

    const RVX::RHIBindingLayoutEntry* const specularResponse =
        FindBinding(*layoutIt, 17);
    ASSERT_NE(specularResponse, nullptr);
    EXPECT_EQ(specularResponse->type, RVX::RHIBindingType::SampledTexture);
    EXPECT_EQ(specularResponse->count, 1u);
    EXPECT_TRUE(RVX::HasFlag(specularResponse->visibility,
                             RVX::RHIShaderStage::Pixel));

    const RVX::RHIBindingLayoutEntry* const sampler = FindBinding(*layoutIt, 19);
    ASSERT_NE(sampler, nullptr);
    EXPECT_EQ(sampler->type, RVX::RHIBindingType::Sampler);
    EXPECT_EQ(sampler->count, 1u);
    EXPECT_TRUE(RVX::HasFlag(sampler->visibility, RVX::RHIShaderStage::Pixel));
}

TEST_F(PipelineCacheValidationFixture,
       LegacySceneColorOcclusionContractsAreRemoved)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const fs::path renderDirectory = FindShaderDirectory().parent_path();
    const std::array<fs::path, 3> legacyContractSources = {{
        renderDirectory / "Include" / "Render" / "PipelineCache.h",
        renderDirectory / "Private" / "PipelineCache.cpp",
        FindShaderDirectory() / "Programs.rvxshadercatalog.json",
    }};
    for (const fs::path& sourcePath : legacyContractSources)
    {
        const std::string legacyName = std::string("S") + "SAO";
        EXPECT_EQ(ReadTextFile(sourcePath).find(legacyName), std::string::npos)
            << sourcePath.string();
    }
}

TEST_F(PipelineCacheValidationFixture, ReflectionBuildsDefaultLitLayouts)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    PipelineCacheForValidation cache;

    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();
    const auto findSetLayout = [&device](const char* debugName)
    {
        return std::find_if(device.capturedSetLayouts.begin(),
                            device.capturedSetLayouts.end(),
                            [debugName](const RVX::RHIDescriptorSetLayoutDesc& desc)
                            {
                                return desc.debugName && std::string(desc.debugName) == debugName;
                            });
    };
    const auto findPipelineLayout = [&device](const char* debugName)
    {
        return std::find_if(device.capturedPipelineLayoutDescs.begin(),
                            device.capturedPipelineLayoutDescs.end(),
                            [debugName](const RVX::RHIPipelineLayoutDesc& desc)
                            {
                                return desc.debugName && std::string(desc.debugName) == debugName;
                            });
    };

    const auto defaultPipelineLayout = findPipelineLayout("DefaultLitPipelineLayout");
    const auto postProcessPipelineLayout = findPipelineLayout("PostProcessPipelineLayout");
    const auto taaPipelineLayout = findPipelineLayout("TAAPipelineLayout");
    const auto uiPipelineLayout = findPipelineLayout("UIPipelineLayout");
    ASSERT_NE(defaultPipelineLayout, device.capturedPipelineLayoutDescs.end());
    ASSERT_NE(postProcessPipelineLayout, device.capturedPipelineLayoutDescs.end());
    ASSERT_NE(taaPipelineLayout, device.capturedPipelineLayoutDescs.end());
    ASSERT_NE(uiPipelineLayout, device.capturedPipelineLayoutDescs.end());
    EXPECT_EQ(defaultPipelineLayout->setLayouts.size(), 3u);
    EXPECT_EQ(postProcessPipelineLayout->setLayouts.size(), 1u);
    EXPECT_EQ(taaPipelineLayout->setLayouts.size(), 1u);
    EXPECT_EQ(uiPipelineLayout->setLayouts.size(), 1u);

    const auto frameLayoutIt = findSetLayout("DefaultFrameSetLayout");
    const auto objectLayoutIt = findSetLayout("DefaultObjectSetLayout");
    const auto materialLayoutIt = findSetLayout("DefaultMaterialSetLayout");
    const auto postProcessLayoutIt = findSetLayout("PostProcessSetLayout");
    const auto exposurePostProcessLayoutIt =
        findSetLayout("ExposurePostProcessSetLayout");
    const auto taaLayoutIt = findSetLayout("TAASetLayout");
    const auto uiLayoutIt = findSetLayout("UITextureSetLayout");
    const auto skyboxLayoutIt = findSetLayout("SkyboxSetLayout");
    ASSERT_NE(frameLayoutIt, device.capturedSetLayouts.end());
    ASSERT_NE(objectLayoutIt, device.capturedSetLayouts.end());
    ASSERT_NE(materialLayoutIt, device.capturedSetLayouts.end());
    ASSERT_NE(postProcessLayoutIt, device.capturedSetLayouts.end());
    ASSERT_NE(exposurePostProcessLayoutIt, device.capturedSetLayouts.end());
    ASSERT_NE(taaLayoutIt, device.capturedSetLayouts.end());
    ASSERT_NE(uiLayoutIt, device.capturedSetLayouts.end());
    ASSERT_NE(skyboxLayoutIt, device.capturedSetLayouts.end());

    const auto& frameLayout = *frameLayoutIt;
    const auto& objectLayout = *objectLayoutIt;
    const auto& materialLayout = *materialLayoutIt;
    const auto& postProcessLayout = *postProcessLayoutIt;
    const auto& exposurePostProcessLayout = *exposurePostProcessLayoutIt;
    const auto& taaLayout = *taaLayoutIt;
    const auto& uiLayout = *uiLayoutIt;
    const auto& skyboxLayout = *skyboxLayoutIt;

    const auto* frame = FindBinding(frameLayout, 0);
    ASSERT_NE(frame, nullptr);
    EXPECT_EQ(frame->type, RVX::RHIBindingType::UniformBuffer);
    EXPECT_TRUE(RVX::HasFlag(frame->visibility, RVX::RHIShaderStage::Vertex));
    EXPECT_TRUE(RVX::HasFlag(frame->visibility, RVX::RHIShaderStage::Pixel));
    const auto* frameShadowTexture = FindBinding(frameLayout, 1);
    ASSERT_NE(frameShadowTexture, nullptr);
    EXPECT_EQ(frameShadowTexture->type, RVX::RHIBindingType::SampledTexture);
    EXPECT_TRUE(RVX::HasFlag(frameShadowTexture->visibility, RVX::RHIShaderStage::Pixel));
    const auto* frameShadowSampler = FindBinding(frameLayout, 2);
    ASSERT_NE(frameShadowSampler, nullptr);
    EXPECT_EQ(frameShadowSampler->type, RVX::RHIBindingType::Sampler);
    EXPECT_TRUE(RVX::HasFlag(frameShadowSampler->visibility, RVX::RHIShaderStage::Pixel));
    const auto* frameLightConstants = FindBinding(frameLayout, 3);
    ASSERT_NE(frameLightConstants, nullptr);
    EXPECT_EQ(frameLightConstants->type, RVX::RHIBindingType::UniformBuffer);
    EXPECT_TRUE(RVX::HasFlag(frameLightConstants->visibility, RVX::RHIShaderStage::Pixel));
    const auto* framePointLights = FindBinding(frameLayout, 4);
    ASSERT_NE(framePointLights, nullptr);
    EXPECT_EQ(framePointLights->type, RVX::RHIBindingType::ShaderResourceBuffer);
    EXPECT_TRUE(RVX::HasFlag(framePointLights->visibility, RVX::RHIShaderStage::Pixel));
    const auto* frameSpotLights = FindBinding(frameLayout, 5);
    ASSERT_NE(frameSpotLights, nullptr);
    EXPECT_EQ(frameSpotLights->type, RVX::RHIBindingType::ShaderResourceBuffer);
    EXPECT_TRUE(RVX::HasFlag(frameSpotLights->visibility, RVX::RHIShaderStage::Pixel));
    const auto* frameRayTracedShadowMask = FindBinding(frameLayout, 6);
    ASSERT_NE(frameRayTracedShadowMask, nullptr);
    EXPECT_EQ(frameRayTracedShadowMask->type, RVX::RHIBindingType::SampledTexture);
    EXPECT_TRUE(RVX::HasFlag(frameRayTracedShadowMask->visibility, RVX::RHIShaderStage::Pixel));
    const auto* frameClusterConstants = FindBinding(frameLayout, 7);
    ASSERT_NE(frameClusterConstants, nullptr);
    EXPECT_EQ(frameClusterConstants->type, RVX::RHIBindingType::UniformBuffer);
    EXPECT_TRUE(RVX::HasFlag(frameClusterConstants->visibility, RVX::RHIShaderStage::Pixel));
    const auto* frameClusterData = FindBinding(frameLayout, 8);
    ASSERT_NE(frameClusterData, nullptr);
    EXPECT_EQ(frameClusterData->type, RVX::RHIBindingType::ShaderResourceBuffer);
    EXPECT_TRUE(RVX::HasFlag(frameClusterData->visibility, RVX::RHIShaderStage::Pixel));
    const auto* frameClusterLightIndices = FindBinding(frameLayout, 9);
    ASSERT_NE(frameClusterLightIndices, nullptr);
    EXPECT_EQ(frameClusterLightIndices->type, RVX::RHIBindingType::ShaderResourceBuffer);
    EXPECT_TRUE(RVX::HasFlag(frameClusterLightIndices->visibility, RVX::RHIShaderStage::Pixel));
    for (RVX::uint32 binding = 10; binding <= 12; ++binding)
    {
        const auto* iblTexture = FindBinding(frameLayout, binding);
        ASSERT_NE(iblTexture, nullptr);
        EXPECT_EQ(iblTexture->type, RVX::RHIBindingType::SampledTexture);
        EXPECT_TRUE(RVX::HasFlag(
            iblTexture->visibility, RVX::RHIShaderStage::Pixel));
    }
    const auto* iblSampler = FindBinding(frameLayout, 13);
    ASSERT_NE(iblSampler, nullptr);
    EXPECT_EQ(iblSampler->type, RVX::RHIBindingType::Sampler);
    EXPECT_TRUE(RVX::HasFlag(
        iblSampler->visibility, RVX::RHIShaderStage::Pixel));
    const auto* frameExposureState = FindBinding(
        frameLayout, RVX::PipelineCache::DefaultLitExposureStateBinding);
    ASSERT_NE(frameExposureState, nullptr);
    EXPECT_EQ(frameExposureState->type, RVX::RHIBindingType::ShaderResourceBuffer);
    EXPECT_TRUE(RVX::HasFlag(
        frameExposureState->visibility, RVX::RHIShaderStage::Pixel));
    const auto* frameAmbientOcclusion = FindBinding(
        frameLayout, RVX::PipelineCache::DefaultLitAmbientOcclusionBinding);
    ASSERT_NE(frameAmbientOcclusion, nullptr);
    EXPECT_EQ(frameAmbientOcclusion->type, RVX::RHIBindingType::SampledTexture);
    EXPECT_TRUE(RVX::HasFlag(
        frameAmbientOcclusion->visibility, RVX::RHIShaderStage::Pixel));
    const auto* frameOpaqueSceneColorPyramid = FindBinding(
        frameLayout,
        RVX::PipelineCache::DefaultLitOpaqueSceneColorPyramidBinding);
    ASSERT_NE(frameOpaqueSceneColorPyramid, nullptr);
    EXPECT_EQ(frameOpaqueSceneColorPyramid->type,
              RVX::RHIBindingType::SampledTexture);
    EXPECT_TRUE(RVX::HasFlag(
        frameOpaqueSceneColorPyramid->visibility, RVX::RHIShaderStage::Pixel));
    const auto* frameLocalShadowAtlas = FindBinding(
        frameLayout, RVX::PipelineCache::DefaultLitLocalShadowAtlasBinding);
    ASSERT_NE(frameLocalShadowAtlas, nullptr);
    EXPECT_EQ(frameLocalShadowAtlas->type,
              RVX::RHIBindingType::SampledTexture);
    EXPECT_TRUE(RVX::HasFlag(
        frameLocalShadowAtlas->visibility, RVX::RHIShaderStage::Pixel));

    ASSERT_FALSE(device.capturedDescriptorSetDescs.empty());
    const RVX::RHIDescriptorSetDesc& frameSetDesc = device.capturedDescriptorSetDescs.front();
    EXPECT_NE(FindDescriptorBinding(frameSetDesc, 0), nullptr);
    const auto* fallbackShadowTexture = FindDescriptorBinding(frameSetDesc, 1);
    ASSERT_NE(fallbackShadowTexture, nullptr);
    EXPECT_NE(fallbackShadowTexture->textureView, nullptr);
    ASSERT_NE(fallbackShadowTexture->textureView->GetTexture(), nullptr);
    EXPECT_EQ(fallbackShadowTexture->textureView->GetTexture()->GetArraySize(),
              RVX::RVX_MAX_DIRECTIONAL_SHADOW_CASCADES);
    EXPECT_EQ(fallbackShadowTexture->textureView->GetSubresourceRange().arrayLayerCount,
              RVX::RVX_ALL_LAYERS);
    const auto* fallbackLocalShadowAtlas = FindDescriptorBinding(
        frameSetDesc, RVX::PipelineCache::DefaultLitLocalShadowAtlasBinding);
    ASSERT_NE(fallbackLocalShadowAtlas, nullptr);
    EXPECT_NE(fallbackLocalShadowAtlas->textureView, nullptr);
    EXPECT_EQ(fallbackLocalShadowAtlas->textureView,
              fallbackShadowTexture->textureView);
    const auto* fallbackShadowSampler = FindDescriptorBinding(frameSetDesc, 2);
    ASSERT_NE(fallbackShadowSampler, nullptr);
    EXPECT_NE(fallbackShadowSampler->sampler, nullptr);
    const auto* fallbackLightConstants = FindDescriptorBinding(frameSetDesc, 3);
    ASSERT_NE(fallbackLightConstants, nullptr);
    ASSERT_NE(fallbackLightConstants->buffer, nullptr);
    EXPECT_TRUE(RVX::HasFlag(fallbackLightConstants->buffer->GetUsage(), RVX::RHIBufferUsage::Constant));
    const auto* fallbackPointLights = FindDescriptorBinding(frameSetDesc, 4);
    ASSERT_NE(fallbackPointLights, nullptr);
    ASSERT_NE(fallbackPointLights->buffer, nullptr);
    EXPECT_TRUE(RVX::HasFlag(fallbackPointLights->buffer->GetUsage(), RVX::RHIBufferUsage::Structured));
    EXPECT_TRUE(RVX::HasFlag(fallbackPointLights->buffer->GetUsage(), RVX::RHIBufferUsage::ShaderResource));
    EXPECT_EQ(fallbackPointLights->buffer->GetStride(), sizeof(RVX::GPUPointLight));
    const auto* fallbackSpotLights = FindDescriptorBinding(frameSetDesc, 5);
    ASSERT_NE(fallbackSpotLights, nullptr);
    ASSERT_NE(fallbackSpotLights->buffer, nullptr);
    EXPECT_TRUE(RVX::HasFlag(fallbackSpotLights->buffer->GetUsage(), RVX::RHIBufferUsage::Structured));
    EXPECT_TRUE(RVX::HasFlag(fallbackSpotLights->buffer->GetUsage(), RVX::RHIBufferUsage::ShaderResource));
    EXPECT_EQ(fallbackSpotLights->buffer->GetStride(), sizeof(RVX::GPUSpotLight));
    const auto* fallbackRayTracedShadowMask = FindDescriptorBinding(frameSetDesc, 6);
    ASSERT_NE(fallbackRayTracedShadowMask, nullptr);
    EXPECT_NE(fallbackRayTracedShadowMask->textureView, nullptr);
    ASSERT_NE(fallbackRayTracedShadowMask->textureView->GetTexture(), nullptr);
    EXPECT_EQ(fallbackRayTracedShadowMask->textureView->GetTexture()->GetFormat(),
              RVX::RHIFormat::R8_UNORM);
    const auto* fallbackClusterConstants = FindDescriptorBinding(frameSetDesc, 7);
    ASSERT_NE(fallbackClusterConstants, nullptr);
    ASSERT_NE(fallbackClusterConstants->buffer, nullptr);
    EXPECT_TRUE(RVX::HasFlag(fallbackClusterConstants->buffer->GetUsage(), RVX::RHIBufferUsage::Constant));
    const auto* fallbackClusterData = FindDescriptorBinding(frameSetDesc, 8);
    ASSERT_NE(fallbackClusterData, nullptr);
    ASSERT_NE(fallbackClusterData->buffer, nullptr);
    EXPECT_TRUE(RVX::HasFlag(fallbackClusterData->buffer->GetUsage(), RVX::RHIBufferUsage::Structured));
    EXPECT_TRUE(RVX::HasFlag(fallbackClusterData->buffer->GetUsage(), RVX::RHIBufferUsage::ShaderResource));
    EXPECT_EQ(fallbackClusterData->buffer->GetStride(), sizeof(RVX::GPUCluster));
    const auto* fallbackClusterLightIndices = FindDescriptorBinding(frameSetDesc, 9);
    ASSERT_NE(fallbackClusterLightIndices, nullptr);
    ASSERT_NE(fallbackClusterLightIndices->buffer, nullptr);
    EXPECT_TRUE(RVX::HasFlag(fallbackClusterLightIndices->buffer->GetUsage(), RVX::RHIBufferUsage::Structured));
    EXPECT_TRUE(RVX::HasFlag(fallbackClusterLightIndices->buffer->GetUsage(), RVX::RHIBufferUsage::ShaderResource));
    EXPECT_EQ(fallbackClusterLightIndices->buffer->GetStride(), sizeof(RVX::LightIndex));
    const auto* fallbackIrradiance = FindDescriptorBinding(frameSetDesc, 10);
    const auto* fallbackPrefiltered = FindDescriptorBinding(frameSetDesc, 11);
    const auto* fallbackBRDFLUT = FindDescriptorBinding(frameSetDesc, 12);
    const auto* fallbackIBLSampler = FindDescriptorBinding(frameSetDesc, 13);
    ASSERT_NE(fallbackIrradiance, nullptr);
    ASSERT_NE(fallbackPrefiltered, nullptr);
    ASSERT_NE(fallbackBRDFLUT, nullptr);
    ASSERT_NE(fallbackIBLSampler, nullptr);
    ASSERT_NE(fallbackIrradiance->textureView, nullptr);
    ASSERT_NE(fallbackPrefiltered->textureView, nullptr);
    ASSERT_NE(fallbackBRDFLUT->textureView, nullptr);
    ASSERT_NE(fallbackIBLSampler->sampler, nullptr);
    EXPECT_EQ(
        fallbackIrradiance->textureView->GetTexture()->GetDimension(),
        RVX::RHITextureDimension::TextureCube);
    EXPECT_EQ(
        fallbackPrefiltered->textureView,
        fallbackIrradiance->textureView);
    EXPECT_EQ(
        fallbackBRDFLUT->textureView->GetTexture()->GetDimension(),
        RVX::RHITextureDimension::Texture2D);
    const auto* fallbackExposureState = FindDescriptorBinding(
        frameSetDesc, RVX::PipelineCache::DefaultLitExposureStateBinding);
    ASSERT_NE(fallbackExposureState, nullptr);
    ASSERT_NE(fallbackExposureState->buffer, nullptr);
    EXPECT_EQ(fallbackExposureState->buffer->GetSize(),
              RVX::RVX_EXPOSURE_STATE_STRIDE);
    const auto* fallbackAmbientOcclusion = FindDescriptorBinding(
        frameSetDesc, RVX::PipelineCache::DefaultLitAmbientOcclusionBinding);
    ASSERT_NE(fallbackAmbientOcclusion, nullptr);
    ASSERT_NE(fallbackAmbientOcclusion->textureView, nullptr);
    EXPECT_EQ(fallbackAmbientOcclusion->textureView->GetFormat(),
              RVX::RHIFormat::R8_UNORM);
    EXPECT_EQ(fallbackAmbientOcclusion->textureView->GetTexture()->GetWidth(),
              1u);
    EXPECT_EQ(fallbackAmbientOcclusion->textureView->GetTexture()->GetHeight(),
              1u);
    const auto* fallbackOpaqueSceneColorPyramid = FindDescriptorBinding(
        frameSetDesc,
        RVX::PipelineCache::DefaultLitOpaqueSceneColorPyramidBinding);
    ASSERT_NE(fallbackOpaqueSceneColorPyramid, nullptr);
    ASSERT_NE(fallbackOpaqueSceneColorPyramid->textureView, nullptr);
    EXPECT_EQ(fallbackOpaqueSceneColorPyramid->textureView->GetFormat(),
              RVX::RHIFormat::RGBA8_UNORM);

    const auto* object = FindBinding(objectLayout, 0);
    ASSERT_NE(object, nullptr);
    EXPECT_EQ(object->type, RVX::RHIBindingType::DynamicUniformBuffer);
    EXPECT_TRUE(object->isDynamic);

    const auto* materialConstants = FindBinding(materialLayout, 0);
    ASSERT_NE(materialConstants, nullptr);
    EXPECT_EQ(materialConstants->type, RVX::RHIBindingType::DynamicUniformBuffer);
    EXPECT_TRUE(materialConstants->isDynamic);

    for (RVX::uint32 binding = 1;
         binding <= RVX::RVX_MATERIAL_GPU_TEXTURE_SLOT_COUNT;
         ++binding)
    {
        const auto* texture = FindBinding(materialLayout, binding);
        ASSERT_NE(texture, nullptr);
        EXPECT_EQ(texture->type, RVX::RHIBindingType::SampledTexture);
    }

    for (RVX::uint32 binding = 1 + RVX::RVX_MATERIAL_GPU_TEXTURE_SLOT_COUNT;
         binding <= RVX::RVX_MATERIAL_GPU_TEXTURE_SLOT_COUNT * 2;
         ++binding)
    {
        const auto* sampler = FindBinding(materialLayout, binding);
        ASSERT_NE(sampler, nullptr);
        EXPECT_EQ(sampler->type, RVX::RHIBindingType::Sampler);
    }
    const auto* materialParameterTable = FindBinding(
        materialLayout, 1 + RVX::RVX_MATERIAL_GPU_TEXTURE_SLOT_COUNT * 2);
    ASSERT_NE(materialParameterTable, nullptr);
    EXPECT_EQ(materialParameterTable->type,
              RVX::RHIBindingType::ShaderResourceBuffer);

    const auto* postProcessConstants = FindBinding(postProcessLayout, 0);
    ASSERT_NE(postProcessConstants, nullptr);
    EXPECT_EQ(postProcessConstants->type, RVX::RHIBindingType::UniformBuffer);
    EXPECT_TRUE(RVX::HasFlag(postProcessConstants->visibility, RVX::RHIShaderStage::Pixel));

    const auto* postProcessTexture = FindBinding(postProcessLayout, 1);
    ASSERT_NE(postProcessTexture, nullptr);
    EXPECT_EQ(postProcessTexture->type, RVX::RHIBindingType::SampledTexture);
    EXPECT_TRUE(RVX::HasFlag(postProcessTexture->visibility, RVX::RHIShaderStage::Pixel));

    const auto* postProcessSampler = FindBinding(postProcessLayout, 2);
    ASSERT_NE(postProcessSampler, nullptr);
    EXPECT_EQ(postProcessSampler->type, RVX::RHIBindingType::Sampler);
    EXPECT_TRUE(RVX::HasFlag(postProcessSampler->visibility, RVX::RHIShaderStage::Pixel));

    const auto* postProcessDepthTexture = FindBinding(postProcessLayout, 3);
    ASSERT_NE(postProcessDepthTexture, nullptr);
    EXPECT_EQ(postProcessDepthTexture->type, RVX::RHIBindingType::SampledTexture);
    EXPECT_TRUE(RVX::HasFlag(postProcessDepthTexture->visibility, RVX::RHIShaderStage::Pixel));

    EXPECT_NE(cache.GetPostProcessSetLayout(), nullptr);
    EXPECT_NE(cache.GetPostProcessLayout(), nullptr);

    ASSERT_EQ(exposurePostProcessLayout.entries.size(), static_cast<size_t>(5));
    const auto* exposureState = FindBinding(exposurePostProcessLayout, 4);
    ASSERT_NE(exposureState, nullptr);
    EXPECT_EQ(exposureState->type, RVX::RHIBindingType::ShaderResourceBuffer);
    EXPECT_TRUE(RVX::HasFlag(exposureState->visibility, RVX::RHIShaderStage::Pixel));
    EXPECT_NE(cache.GetExposurePostProcessSetLayout(), nullptr);
    EXPECT_NE(cache.GetExposurePostProcessLayout(), nullptr);

    ASSERT_EQ(taaLayout.entries.size(), static_cast<size_t>(9));
    const auto* taaConstants = FindBinding(taaLayout, 0);
    ASSERT_NE(taaConstants, nullptr);
    EXPECT_EQ(taaConstants->type, RVX::RHIBindingType::UniformBuffer);
    EXPECT_TRUE(RVX::HasFlag(taaConstants->visibility, RVX::RHIShaderStage::Pixel));
    for (RVX::uint32 binding = 1; binding <= 6; ++binding)
    {
        const auto* texture = FindBinding(taaLayout, binding);
        ASSERT_NE(texture, nullptr);
        EXPECT_EQ(texture->type, RVX::RHIBindingType::SampledTexture);
        EXPECT_TRUE(RVX::HasFlag(texture->visibility, RVX::RHIShaderStage::Pixel));
    }
    const auto* taaSampler = FindBinding(taaLayout, 7);
    ASSERT_NE(taaSampler, nullptr);
    EXPECT_EQ(taaSampler->type, RVX::RHIBindingType::Sampler);
    EXPECT_TRUE(RVX::HasFlag(taaSampler->visibility, RVX::RHIShaderStage::Pixel));
    const auto* taaExposureState = FindBinding(taaLayout, 8);
    ASSERT_NE(taaExposureState, nullptr);
    EXPECT_EQ(taaExposureState->type, RVX::RHIBindingType::ShaderResourceBuffer);
    EXPECT_TRUE(RVX::HasFlag(taaExposureState->visibility, RVX::RHIShaderStage::Pixel));
    EXPECT_NE(cache.GetTAASetLayout(), nullptr);
    EXPECT_NE(cache.GetTAALayout(), nullptr);
    EXPECT_NE(cache.GetTAAResolvePipeline(), nullptr);
    EXPECT_NE(cache.GetStats().taaResolvePipelineHash, 0u);
    const auto taaResolvePipelineIt = std::find_if(
        device.capturedGraphicsPipelines.begin(),
        device.capturedGraphicsPipelines.end(),
        [](const RVX::RHIGraphicsPipelineDesc& desc)
        {
            return desc.debugName != nullptr &&
                   std::string(desc.debugName) == "TAAResolvePipeline";
        });
    ASSERT_NE(taaResolvePipelineIt, device.capturedGraphicsPipelines.end());
    EXPECT_EQ(taaResolvePipelineIt->numRenderTargets, 3u);
    EXPECT_EQ(taaResolvePipelineIt->renderTargetFormats[1],
              RVX::RHIFormat::RGBA16_FLOAT);
    EXPECT_EQ(taaResolvePipelineIt->renderTargetFormats[2],
              RVX::RHIFormat::R32_FLOAT);

    ASSERT_EQ(uiLayout.entries.size(), static_cast<size_t>(2));
    const auto* uiTexture = FindBinding(uiLayout, 0);
    ASSERT_NE(uiTexture, nullptr);
    EXPECT_EQ(uiTexture->type, RVX::RHIBindingType::SampledTexture);
    EXPECT_TRUE(RVX::HasFlag(uiTexture->visibility, RVX::RHIShaderStage::Pixel));
    const auto* uiSampler = FindBinding(uiLayout, 1);
    ASSERT_NE(uiSampler, nullptr);
    EXPECT_EQ(uiSampler->type, RVX::RHIBindingType::Sampler);
    EXPECT_TRUE(RVX::HasFlag(uiSampler->visibility, RVX::RHIShaderStage::Pixel));
    EXPECT_NE(cache.GetUITextureSetLayout(), nullptr);
    EXPECT_NE(cache.GetUILayout(), nullptr);

    ASSERT_EQ(skyboxLayout.entries.size(), static_cast<size_t>(4));
    const auto* skyboxConstants = FindBinding(skyboxLayout, 0);
    ASSERT_NE(skyboxConstants, nullptr);
    EXPECT_EQ(skyboxConstants->type, RVX::RHIBindingType::UniformBuffer);
    EXPECT_TRUE(RVX::HasFlag(skyboxConstants->visibility, RVX::RHIShaderStage::Vertex));
    EXPECT_TRUE(RVX::HasFlag(skyboxConstants->visibility, RVX::RHIShaderStage::Pixel));
    const auto* skyboxTexture = FindBinding(skyboxLayout, 1);
    ASSERT_NE(skyboxTexture, nullptr);
    EXPECT_EQ(skyboxTexture->type, RVX::RHIBindingType::SampledTexture);
    EXPECT_TRUE(RVX::HasFlag(skyboxTexture->visibility, RVX::RHIShaderStage::Pixel));
    const auto* skyboxSampler = FindBinding(skyboxLayout, 2);
    ASSERT_NE(skyboxSampler, nullptr);
    EXPECT_EQ(skyboxSampler->type, RVX::RHIBindingType::Sampler);
    EXPECT_TRUE(RVX::HasFlag(skyboxSampler->visibility, RVX::RHIShaderStage::Pixel));
    const auto* skyboxExposureState = FindBinding(
        skyboxLayout, RVX::PipelineCache::SkyboxExposureStateBinding);
    ASSERT_NE(skyboxExposureState, nullptr);
    EXPECT_EQ(skyboxExposureState->type, RVX::RHIBindingType::ShaderResourceBuffer);
    EXPECT_TRUE(RVX::HasFlag(
        skyboxExposureState->visibility, RVX::RHIShaderStage::Pixel));
    EXPECT_NE(cache.GetSkyboxSetLayout(), nullptr);
    EXPECT_NE(cache.GetSkyboxLayout(), nullptr);
}

TEST_F(PipelineCacheValidationFixture,
       RuntimeProgramRequestsAreCoveredByTheCookCatalog)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    std::vector<RVX::Tools::ShaderProgramCatalogEntry> catalogEntries;
    std::string error;
    ASSERT_TRUE(RVX::Tools::LoadShaderProgramCatalog(
        fs::path(RVX_SOURCE_DIR) /
            "Source/Runtime/Render/Shaders/Programs.rvxshadercatalog.json",
        catalogEntries, error)) << error;

    std::set<std::string> cookedPrograms;
    for (const RVX::Tools::ShaderProgramCatalogEntry& entry : catalogEntries)
    {
        RVX::ShaderProgramRequest request;
        if (RVX::Tools::ResolveShaderProgramCatalogEntry(
                entry, RVX::RHIBackendType::DX12, request, error))
        {
            cookedPrograms.insert(
                RVX::BuildShaderArtifactRelativePath(request).generic_string());
        }
    }

    RecordingShaderProgramProvider provider;
    FakeDevice device(RVX::RHIBackendType::DX12);
    PipelineCacheForValidation cache(provider);
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()))
        << cache.GetLastError();
    ASSERT_GT(provider.requests.size(), 40u);
    for (const RVX::ShaderProgramRequest& request : provider.requests)
    {
        const std::string artifactPath =
            RVX::BuildShaderArtifactRelativePath(request).generic_string();
        EXPECT_TRUE(cookedPrograms.contains(artifactPath))
            << request.logicalAssetId << ':' << request.entryPoint
            << " -> " << artifactPath;
    }
}

TEST_F(PipelineCacheValidationFixture,
       DX11DefaultLitLayoutUsesCompactMaterialSamplersAndRetainsAllTextureSRVs)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device(RVX::RHIBackendType::DX11);
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()))
        << cache.GetLastError();

    const auto materialLayout = std::find_if(
        device.capturedSetLayouts.begin(), device.capturedSetLayouts.end(),
        [](const RVX::RHIDescriptorSetLayoutDesc& layout)
        {
            return layout.debugName != nullptr &&
                std::string_view(layout.debugName) == "DefaultMaterialSetLayout";
        });
    ASSERT_NE(materialLayout, device.capturedSetLayouts.end());
    for (RVX::uint32 binding = 1;
         binding <= RVX::RVX_MATERIAL_GPU_TEXTURE_SLOT_COUNT;
         ++binding)
    {
        const auto* entry = FindBinding(*materialLayout, binding);
        ASSERT_NE(entry, nullptr) << "missing V2 material texture binding " << binding;
        EXPECT_EQ(entry->type, RVX::RHIBindingType::SampledTexture);
    }
    for (RVX::uint32 binding = 14; binding <= 21; ++binding)
    {
        const auto* entry = FindBinding(*materialLayout, binding);
        ASSERT_NE(entry, nullptr) << "missing compact primary sampler " << binding;
        EXPECT_EQ(entry->type, RVX::RHIBindingType::Sampler);
    }
    for (RVX::uint32 binding = 22; binding <= 26; ++binding)
    {
        EXPECT_EQ(FindBinding(*materialLayout, binding), nullptr)
            << "DX11 must not bind an extension sampler independently";
    }
    const auto* table = FindBinding(*materialLayout, 27);
    ASSERT_NE(table, nullptr);
    EXPECT_EQ(table->type, RVX::RHIBindingType::ShaderResourceBuffer);
}

TEST_F(PipelineCacheValidationFixture,
       RelativeShaderRootProducesCanonicalCookedProgramIds)
{
    RecordingShaderProgramProvider provider;
    FakeDevice device(RVX::RHIBackendType::DX12);
    PipelineCacheForValidation cache(provider);
    ASSERT_TRUE(cache.Initialize(&device, ".")) << cache.GetLastError();
    ASSERT_FALSE(provider.requests.empty());
    EXPECT_EQ(provider.requests.front().logicalAssetId, "DefaultLit.hlsl");
    for (const RVX::ShaderProgramRequest& request : provider.requests)
    {
        EXPECT_FALSE(request.logicalAssetId.starts_with("./"))
            << request.logicalAssetId << ':' << request.entryPoint;
        EXPECT_FALSE(request.logicalAssetId.starts_with(".\\"))
            << request.logicalAssetId << ':' << request.entryPoint;
    }
}

TEST_F(PipelineCacheValidationFixture, DX11DefaultLitContractBuildsLocalLightBindings)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device(RVX::RHIBackendType::DX11);
    PipelineCacheForValidation cache;

    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();
    ASSERT_FALSE(device.capturedSetLayouts.empty());

    const auto& frameLayout = device.capturedSetLayouts[0];
    const auto* frameLightConstants = FindBinding(frameLayout, 3);
    ASSERT_NE(frameLightConstants, nullptr);
    EXPECT_EQ(frameLightConstants->type, RVX::RHIBindingType::UniformBuffer);
    const auto* framePointLights = FindBinding(frameLayout, 4);
    ASSERT_NE(framePointLights, nullptr);
    EXPECT_EQ(framePointLights->type, RVX::RHIBindingType::ShaderResourceBuffer);
    const auto* frameSpotLights = FindBinding(frameLayout, 5);
    ASSERT_NE(frameSpotLights, nullptr);
    EXPECT_EQ(frameSpotLights->type, RVX::RHIBindingType::ShaderResourceBuffer);
    const auto* frameRayTracedShadowMask = FindBinding(frameLayout, 6);
    ASSERT_NE(frameRayTracedShadowMask, nullptr);
    EXPECT_EQ(frameRayTracedShadowMask->type, RVX::RHIBindingType::SampledTexture);
    const auto* frameClusterConstants = FindBinding(frameLayout, 7);
    ASSERT_NE(frameClusterConstants, nullptr);
    EXPECT_EQ(frameClusterConstants->type, RVX::RHIBindingType::UniformBuffer);
    const auto* frameClusterData = FindBinding(frameLayout, 8);
    ASSERT_NE(frameClusterData, nullptr);
    EXPECT_EQ(frameClusterData->type, RVX::RHIBindingType::ShaderResourceBuffer);
    const auto* frameClusterLightIndices = FindBinding(frameLayout, 9);
    ASSERT_NE(frameClusterLightIndices, nullptr);
    EXPECT_EQ(frameClusterLightIndices->type, RVX::RHIBindingType::ShaderResourceBuffer);
    for (RVX::uint32 binding = 10; binding <= 12; ++binding)
    {
        const auto* frameIBLTexture = FindBinding(frameLayout, binding);
        ASSERT_NE(frameIBLTexture, nullptr);
        EXPECT_EQ(
            frameIBLTexture->type, RVX::RHIBindingType::SampledTexture);
    }
    const auto* frameIBLSampler = FindBinding(frameLayout, 13);
    ASSERT_NE(frameIBLSampler, nullptr);
    EXPECT_EQ(frameIBLSampler->type, RVX::RHIBindingType::Sampler);
}

TEST_F(PipelineCacheValidationFixture, ViewConstantsLayoutMatchesDefaultLitCBufferPacking)
{
    EXPECT_TRUE(std::is_standard_layout_v<RVX::ViewConstants>);
    EXPECT_EQ(sizeof(RVX::Mat4), 64u);
    EXPECT_EQ(sizeof(RVX::Vec3), 12u);
    EXPECT_EQ(sizeof(RVX::Vec4), 16u);
    EXPECT_EQ(offsetof(RVX::ViewConstants, viewProjection), 0u);
    EXPECT_EQ(offsetof(RVX::ViewConstants, cameraPosition), 64u);
    EXPECT_EQ(offsetof(RVX::ViewConstants, time), 76u);
    EXPECT_EQ(offsetof(RVX::ViewConstants, lightDirection), 80u);
    EXPECT_EQ(offsetof(RVX::ViewConstants, directionalLightIntensity), 92u);
    EXPECT_EQ(offsetof(RVX::ViewConstants, directionalLightColor), 96u);
    EXPECT_EQ(offsetof(RVX::ViewConstants, reverseZ), 108u);
    EXPECT_EQ(offsetof(RVX::ViewConstants, iblDiffuseAmbient), 112u);
    EXPECT_EQ(offsetof(RVX::ViewConstants, iblSpecularAmbient), 128u);
    EXPECT_EQ(offsetof(RVX::ViewConstants, iblTextureParams), 144u);
    EXPECT_EQ(offsetof(RVX::ViewConstants, cameraForwardAndShadowCascadeCount), 160u);
    EXPECT_EQ(offsetof(RVX::ViewConstants, directionalShadowViewProjections), 176u);
    EXPECT_EQ(offsetof(RVX::ViewConstants, directionalShadowParams), 432u);
    EXPECT_EQ(offsetof(RVX::ViewConstants, directionalShadowReceiverParams), 448u);
    EXPECT_EQ(offsetof(RVX::ViewConstants, directionalShadowCascadeSplits), 464u);
    EXPECT_EQ(offsetof(RVX::ViewConstants, directionalShadowCascadeFadeDistances), 480u);
    EXPECT_EQ(offsetof(RVX::ViewConstants, rayTracedShadowParams), 496u);
    EXPECT_EQ(offsetof(RVX::ViewConstants, opaqueSceneColorUVTransform), 512u);
    EXPECT_EQ(offsetof(RVX::ViewConstants, currentVegetationWind), 528u);
    EXPECT_EQ(offsetof(RVX::ViewConstants, previousVegetationWind), 544u);
    EXPECT_EQ(offsetof(RVX::ViewConstants, previousVegetationViewProjection), 560u);
    EXPECT_EQ(offsetof(RVX::ViewConstants, froxelDepthRange), 624u);
    EXPECT_EQ(sizeof(RVX::ViewConstants), 640u);

    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }
    const std::string shader = ReadTextFile(FindShaderDirectory() / "DefaultLit.hlsl");
    const auto cbufferStart = shader.find("cbuffer ViewConstants : register(b0, space0)");
    ASSERT_NE(cbufferStart, std::string::npos);
    const auto cbufferEnd = shader.find("};", cbufferStart);
    ASSERT_NE(cbufferEnd, std::string::npos);
    const std::string_view cbuffer = std::string_view(shader).substr(
        cbufferStart, cbufferEnd - cbufferStart);
    EXPECT_TRUE(SourceContainsInOrder(cbuffer, {
        "float4 OpaqueSceneColorUVTransform;",
        "float4 CurrentVegetationWind;",
        "float4 PreviousUnusedVegetationWind;",
        "float4x4 PreviousUnusedVegetationViewProjection;",
        "float4 FroxelDepthRange;",
    }));
}

TEST_F(PipelineCacheValidationFixture,
       ObjectConstantsAreDirectOnlyWhileGPUScenePreservesItsLegacyTail)
{
    EXPECT_TRUE(std::is_standard_layout_v<RVX::ObjectConstants>);
    EXPECT_EQ(offsetof(RVX::ObjectConstants, world), 0u);
    EXPECT_EQ(offsetof(RVX::ObjectConstants, normalMatrix), 64u);
    EXPECT_EQ(offsetof(RVX::ObjectConstants, previousWorldViewProjection), 128u);
    EXPECT_EQ(offsetof(RVX::ObjectConstants, objectVelocityParams), 192u);
    EXPECT_EQ(offsetof(RVX::ObjectConstants, skinningParams), 208u);
    EXPECT_EQ(sizeof(RVX::ObjectConstants), 224u);

    EXPECT_TRUE(std::is_standard_layout_v<RVX::GPUSceneLegacyObjectConstants>);
    EXPECT_EQ(offsetof(RVX::GPUSceneLegacyObjectConstants, world), 0u);
    EXPECT_EQ(offsetof(RVX::GPUSceneLegacyObjectConstants, normalMatrix), 64u);
    EXPECT_EQ(offsetof(RVX::GPUSceneLegacyObjectConstants, previousWorldViewProjection), 128u);
    EXPECT_EQ(offsetof(RVX::GPUSceneLegacyObjectConstants, objectVelocityParams), 192u);
    EXPECT_EQ(offsetof(RVX::GPUSceneLegacyObjectConstants, skinningParams), 208u);
    EXPECT_EQ(offsetof(RVX::GPUSceneLegacyObjectConstants, legacySkinningMatrices), 224u);
    EXPECT_EQ(sizeof(RVX::GPUSceneLegacyObjectConstants),
              224u + sizeof(RVX::Mat4) *
                  RVX::RVX_GPU_SCENE_LEGACY_SKINNING_MATRIX_CAPACITY);
    EXPECT_EQ(offsetof(RVX::GPUSceneRasterObjectConstants, legacyObjectConstants), 0u);
    EXPECT_EQ(offsetof(RVX::GPUSceneRasterObjectConstants, gpuSceneRasterCounts),
              sizeof(RVX::GPUSceneLegacyObjectConstants));
}

TEST_F(PipelineCacheValidationFixture, ObjectConstantBufferUsesAlignedObjectConstantsStride)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();

    constexpr RVX::uint64 kExpectedConstantBufferAlignment = 256;
    constexpr RVX::uint64 kExpectedDrawConstantSlots = 8192;
    const RVX::uint64 expectedStride =
        (sizeof(RVX::ObjectConstants) + kExpectedConstantBufferAlignment - 1u) &
        ~(kExpectedConstantBufferAlignment - 1u);
    EXPECT_EQ(expectedStride, kExpectedConstantBufferAlignment);

    const FakeBuffer* objectBuffer = FindCapturedBuffer(device, "ObjectConstantBuffer");
    ASSERT_NE(objectBuffer, nullptr);
    EXPECT_EQ(objectBuffer->GetSize(), expectedStride * kExpectedDrawConstantSlots);

    const auto objectDescIt = std::find_if(device.capturedDescriptorSetDescs.begin(),
                                           device.capturedDescriptorSetDescs.end(),
                                           [](const RVX::RHIDescriptorSetDesc& desc)
                                           {
                                               return desc.debugName &&
                                                      std::strcmp(desc.debugName, "DefaultObjectDescriptorSet") == 0;
                                           });
    ASSERT_NE(objectDescIt, device.capturedDescriptorSetDescs.end());
    const RVX::RHIDescriptorBinding* objectBinding = FindDescriptorBinding(*objectDescIt, 0);
    ASSERT_NE(objectBinding, nullptr);
    EXPECT_EQ(objectBinding->range, expectedStride);
    const RVX::RHIDescriptorBinding* currentPaletteBinding =
        FindDescriptorBinding(*objectDescIt, 2);
    const RVX::RHIDescriptorBinding* previousPaletteBinding =
        FindDescriptorBinding(*objectDescIt, 3);
    ASSERT_NE(currentPaletteBinding, nullptr);
    ASSERT_NE(previousPaletteBinding, nullptr);
    EXPECT_NE(currentPaletteBinding->buffer, nullptr);
    EXPECT_NE(previousPaletteBinding->buffer, nullptr);

    const FakeBuffer* const currentFallback = FindCapturedBuffer(
        device, "ObjectSkinningCurrentPaletteFallback");
    const FakeBuffer* const previousFallback = FindCapturedBuffer(
        device, "ObjectSkinningPreviousPaletteFallback");
    ASSERT_NE(currentFallback, nullptr);
    ASSERT_NE(previousFallback, nullptr);
    EXPECT_EQ(currentFallback->GetSize(), sizeof(RVX::Mat4));
    EXPECT_EQ(previousFallback->GetSize(), sizeof(RVX::Mat4));
    EXPECT_EQ(currentFallback->GetStride(), sizeof(RVX::Mat4));
    EXPECT_EQ(previousFallback->GetStride(), sizeof(RVX::Mat4));
    EXPECT_TRUE(RVX::HasFlag(currentFallback->GetUsage(), RVX::RHIBufferUsage::Structured));
    EXPECT_TRUE(RVX::HasFlag(currentFallback->GetUsage(), RVX::RHIBufferUsage::ShaderResource));
    EXPECT_EQ(currentPaletteBinding->buffer, currentFallback);
    EXPECT_EQ(previousPaletteBinding->buffer, previousFallback);

    const RVX::Mat4 identity = RVX::Mat4Identity();
    EXPECT_EQ(std::memcmp(currentFallback->GetStorage().data(),
                          &identity,
                          sizeof(identity)),
              0);
    EXPECT_EQ(std::memcmp(previousFallback->GetStorage().data(),
                          &identity,
                          sizeof(identity)),
              0);

    const RVX::SkinningPaletteSliceBinding invalidSkinnedFallback{
        .matrixCount = 1u,
        .previousValid = true};
    EXPECT_FALSE(cache.UpdateObjectConstants(
        RVX::Mat4Identity(),
        RVX::Mat4Identity(),
        RVX::Mat4Identity(),
        RVX::Mat4Identity(),
        true,
        true,
        {},
        invalidSkinnedFallback));
}

TEST_F(PipelineCacheValidationFixture,
       RasterDrawBindingSnapshotRejectsDynamicOffsetOverflowAndNormalizesZeroCapacity)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();

    RVX::ViewData view;
    RVX::RasterDrawBindingSnapshot overflowSnapshot;
    EXPECT_FALSE(cache.CreateRasterDrawBindingSnapshot(
        view, std::numeric_limits<RVX::uint32>::max(), overflowSnapshot));
    EXPECT_FALSE(overflowSnapshot.IsValid());

    RVX::RasterDrawBindingSnapshot zeroCapacitySnapshot;
    ASSERT_TRUE(cache.CreateRasterDrawBindingSnapshot(view, 0, zeroCapacitySnapshot));
    EXPECT_EQ(1u, zeroCapacitySnapshot.objectCapacity);
    EXPECT_TRUE(cache.UpdateRasterDrawBindingSnapshotObject(
        zeroCapacitySnapshot,
        RVX::Mat4Identity(),
        RVX::Mat4Identity(),
        RVX::Mat4Identity(),
        RVX::Mat4Identity(),
        false,
        true));
    EXPECT_FALSE(cache.UpdateRasterDrawBindingSnapshotObject(
        zeroCapacitySnapshot,
        RVX::Mat4Identity(),
        RVX::Mat4Identity(),
        RVX::Mat4Identity(),
        RVX::Mat4Identity(),
        false,
        true));
}

TEST_F(PipelineCacheValidationFixture,
       RasterDrawBindingSnapshotKeepsExplicitPaletteDescriptorRangesValid)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();

    RVX::RHIBufferDesc paletteDesc;
    paletteDesc.size = sizeof(RVX::Mat4) * 4u;
    paletteDesc.usage = RVX::RHIBufferUsage::Structured |
                        RVX::RHIBufferUsage::ShaderResource;
    paletteDesc.memoryType = RVX::RHIMemoryType::Upload;
    paletteDesc.stride = sizeof(RVX::Mat4);
    paletteDesc.debugName = "ValidationSnapshotCurrentPalette";
    RVX::RHIBufferRef currentPalette = device.CreateBuffer(paletteDesc);
    ASSERT_TRUE(currentPalette);
    paletteDesc.debugName = "ValidationSnapshotPreviousPalette";
    RVX::RHIBufferRef previousPalette = device.CreateBuffer(paletteDesc);
    ASSERT_TRUE(previousPalette);

    RVX::RasterDrawBindingSnapshot snapshot;
    ASSERT_TRUE(cache.CreateRasterDrawBindingSnapshot(
        RVX::ViewData{}, 1u, {currentPalette, previousPalette}, snapshot));
    ASSERT_TRUE(snapshot.IsValid());

    const auto& bindings = snapshot.objectDescriptorSet->GetDescriptorSnapshot();
    const RVX::RHIDescriptorBinding* const currentBinding =
        FindDescriptorBinding(bindings, 2u);
    const RVX::RHIDescriptorBinding* const previousBinding =
        FindDescriptorBinding(bindings, 3u);
    ASSERT_NE(currentBinding, nullptr);
    ASSERT_NE(previousBinding, nullptr);
    EXPECT_EQ(RVX::RVX_WHOLE_SIZE, currentBinding->range);
    EXPECT_EQ(RVX::RVX_WHOLE_SIZE, previousBinding->range);
}

TEST_F(PipelineCacheValidationFixture,
       RasterObjectBindingSnapshotIsSetOneOnlyAndIgnoresMutableFrameBindings)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();

    RVX::RasterObjectBindingSnapshot snapshot;
    ASSERT_TRUE(cache.CreateRasterObjectBindingSnapshot(1, snapshot));
    ASSERT_TRUE(snapshot.IsValid());
    ASSERT_EQ(1u, snapshot.objectCapacity);
    const RVX::RHIDescriptorSet* const descriptorBeforeMutation =
        snapshot.objectDescriptorSet.Get();
    const RVX::RHIBuffer* const bufferBeforeMutation =
        snapshot.objectConstantBuffer.Get();

    auto* upload = static_cast<FakeBuffer*>(snapshot.objectConstantBuffer.Get());
    upload->rejectCommit = true;
    EXPECT_FALSE(cache.UpdateRasterObjectBindingSnapshotObject(
        snapshot, RVX::Mat4Identity(), RVX::Mat4Identity(), RVX::Mat4Identity(),
        RVX::Mat4Identity(), false, true));
    EXPECT_EQ(0u, snapshot.objectCursor);
    upload->rejectCommit = false;
    ASSERT_TRUE(cache.UpdateRasterObjectBindingSnapshotObject(
        snapshot,
        RVX::Mat4Identity(),
        RVX::Mat4Identity(),
        RVX::Mat4Identity(),
        RVX::Mat4Identity(),
        false,
        true));
    EXPECT_TRUE(cache.UpdateFrameLightResources({}).lightResourcesBound);
    cache.UpdateViewConstants(RVX::ViewData{});

    EXPECT_EQ(descriptorBeforeMutation, snapshot.objectDescriptorSet.Get());
    EXPECT_EQ(bufferBeforeMutation, snapshot.objectConstantBuffer.Get());
    EXPECT_TRUE(snapshot.IsValid());

    const std::string source = ReadTextFile(
        FindShaderDirectory().parent_path() / "Private" / "PipelineCache.cpp");
    const size_t begin = source.find("bool PipelineCache::CreateRasterObjectBindingSnapshot(");
    const size_t end = source.find(
        "bool PipelineCache::CreateDirectionalShadowCascadeBindingSnapshot(", begin);
    ASSERT_NE(std::string::npos, begin);
    ASSERT_NE(std::string::npos, end);
    const std::string_view implementation(
        source.data() + begin, end - begin);
    EXPECT_EQ(std::string::npos, implementation.find("m_frameDescriptor"));
    EXPECT_EQ(std::string::npos, implementation.find("m_currentEnvironmentIBL"));
}

TEST_F(PipelineCacheValidationFixture,
       DirectionalShadowCascadeBindingsUseImmutableAlignedPageRanges)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()))
        << cache.GetLastError();

    std::vector<RVX::ViewData> cascadeViews(3);
    for (RVX::uint32 cascadeIndex = 0;
         cascadeIndex < static_cast<RVX::uint32>(cascadeViews.size());
         ++cascadeIndex)
    {
        cascadeViews[cascadeIndex].viewProjectionMatrix = RVX::Mat4Identity();
        cascadeViews[cascadeIndex].viewProjectionMatrix[0][0] =
            static_cast<float>(cascadeIndex + 2u);
        cascadeViews[cascadeIndex].cameraForward =
            RVX::Vec3(0.0f, 0.0f, -1.0f);
    }

    RVX::DirectionalShadowCascadeBindingSnapshot snapshot;
    ASSERT_TRUE(cache.CreateDirectionalShadowCascadeBindingSnapshot(
        cascadeViews, snapshot));
    ASSERT_TRUE(snapshot.IsValid());
    ASSERT_EQ(cascadeViews.size(), snapshot.frameDescriptorSets.size());

    const RVX::uint64 expectedStride =
        (sizeof(RVX::ViewConstants) + 255u) & ~static_cast<RVX::uint64>(255u);
    EXPECT_EQ(expectedStride, snapshot.viewConstantStride);
    EXPECT_EQ(expectedStride * cascadeViews.size(),
              snapshot.viewConstantPageBuffer->GetSize());

    const auto* const pageBuffer = static_cast<const FakeBuffer*>(
        snapshot.viewConstantPageBuffer.Get());
    ASSERT_NE(nullptr, pageBuffer);
    std::vector<RVX::ViewConstants> uploaded(cascadeViews.size());
    for (size_t cascadeIndex = 0; cascadeIndex < uploaded.size(); ++cascadeIndex)
    {
        std::memcpy(&uploaded[cascadeIndex],
                    pageBuffer->GetStorage().data() +
                        cascadeIndex * expectedStride,
                    sizeof(RVX::ViewConstants));
        EXPECT_FLOAT_EQ(static_cast<float>(cascadeIndex + 2u),
                        uploaded[cascadeIndex].viewProjection[0][0]);
    }
    EXPECT_NE(0, std::memcmp(&uploaded[0].viewProjection,
                             &uploaded[1].viewProjection,
                             sizeof(RVX::Mat4)));
    EXPECT_NE(0, std::memcmp(&uploaded[1].viewProjection,
                             &uploaded[2].viewProjection,
                             sizeof(RVX::Mat4)));

    std::vector<const RVX::RHIDescriptorSetDesc*> cascadeDescriptors;
    for (const RVX::RHIDescriptorSetDesc& desc :
         device.capturedDescriptorSetDescs)
    {
        if (desc.debugName != nullptr &&
            std::string(desc.debugName) ==
                "DirectionalShadowCascadeFrameDescriptorSet")
        {
            cascadeDescriptors.push_back(&desc);
        }
    }
    ASSERT_EQ(cascadeViews.size(), cascadeDescriptors.size());
    for (size_t cascadeIndex = 0;
         cascadeIndex < cascadeDescriptors.size(); ++cascadeIndex)
    {
        const RVX::RHIDescriptorBinding* const viewBinding =
            FindDescriptorBinding(*cascadeDescriptors[cascadeIndex], 0);
        ASSERT_NE(nullptr, viewBinding);
        EXPECT_EQ(snapshot.viewConstantPageBuffer.Get(), viewBinding->buffer);
        EXPECT_EQ(cascadeIndex * expectedStride, viewBinding->offset);
        EXPECT_EQ(expectedStride, viewBinding->range);
    }
}

TEST_F(PipelineCacheValidationFixture,
       DirectionalShadowCascadeBindingsFailClosedWhenPageAllocationFails)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()))
        << cache.GetLastError();

    std::vector<RVX::ViewData> cascadeViews(3);
    const size_t descriptorCountBefore =
        device.capturedDescriptorSetDescs.size();
    device.failBufferCreation = true;

    RVX::DirectionalShadowCascadeBindingSnapshot snapshot;
    EXPECT_FALSE(cache.CreateDirectionalShadowCascadeBindingSnapshot(
        cascadeViews, snapshot));
    EXPECT_FALSE(snapshot.IsValid());
    EXPECT_EQ(descriptorCountBefore,
              device.capturedDescriptorSetDescs.size());
}

TEST_F(PipelineCacheValidationFixture,
       RecordingConstantsRequireCompletionAndExclusiveOwnershipBeforeReuse)
{
    if (!HasShaderFixtures())
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";

    FakeDevice device;
    device.EnableNativeTimelineCompletion();
    RVX::RenderSubmissionTracker tracker;
    ASSERT_TRUE(tracker.Initialize(&device));
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();

    constexpr const char* name = "CameraVelocityRecordConstants";
    std::array<std::byte, 80> data;
    data.fill(std::byte{0x3a});
    EXPECT_FALSE(cache.CreateRecordingConstants(name, {}));
    auto standalone = cache.CreateRecordingConstants(name, data);
    ASSERT_TRUE(standalone);
    device.failBufferCreation = true;
    EXPECT_FALSE(cache.CreateRecordingConstants(name, data));
    device.failBufferCreation = false;
    device.rejectCommitName = name;
    EXPECT_FALSE(cache.CreateRecordingConstants(name, data));
    device.rejectCommitName.clear();

    cache.SetObjectConstantSubmissionTracker(&tracker);
    auto frozen = cache.CreateRecordingConstants(name, data);
    ASSERT_TRUE(frozen);
    ASSERT_EQ(256u, frozen->GetSize());
    EXPECT_EQ(RVX::RHIBufferUsage::Constant, frozen->GetUsage());
    EXPECT_EQ(RVX::RHIMemoryType::Upload, frozen->GetMemoryType());
    auto* const original = static_cast<FakeBuffer*>(frozen.Get());
    EXPECT_EQ(0x3a, original->GetStorage().at(79));
    DeferredLightingRecordingCommandContext commands;
    commands.queueType = RVX::RHICommandQueueType::Graphics;
    device.submissionValue = 1;
    RVX::GPUCompletionToken completion;
    ASSERT_TRUE(RVX::InsertGPUCompletionPoint(completion, tracker.Submit(&commands)));
    ASSERT_TRUE(cache.NotifyObjectConstantSubmission(completion));

    // No spare allocation is permitted. A completed page is still immutable
    // while another graph owns the frozen snapshot.
    device.failBufferCreation = true;
    device.CompleteTrackedFences(1);
    cache.BeginFrame();
    EXPECT_FALSE(cache.CreateRecordingConstants(name, data));
    frozen.Reset();
    EXPECT_FALSE(cache.CreateRecordingConstants("SkyboxRecordConstants", data));
    data.fill(std::byte{0x1c});
    auto reused = cache.CreateRecordingConstants(name, std::span(data).first(16));
    ASSERT_EQ(original, reused.Get());
    const auto& bytes = original->GetStorage();
    EXPECT_TRUE(std::all_of(bytes.begin(), bytes.begin() + 16, [](auto b) { return b == 0x1c; }));
    EXPECT_TRUE(std::all_of(bytes.begin() + 16, bytes.end(), [](auto b) { return b == 0; }));

    reused.Reset();
    device.submissionValue = 2;
    completion = {};
    ASSERT_TRUE(RVX::InsertGPUCompletionPoint(completion, tracker.Submit(&commands)));
    ASSERT_TRUE(cache.NotifyObjectConstantSubmission(completion));
    cache.BeginFrame();
    EXPECT_FALSE(cache.CreateRecordingConstants(name, data));
    device.CompleteTrackedFences(2);
    cache.BeginFrame();
    original->rejectCommit = true;
    EXPECT_FALSE(cache.CreateRecordingConstants(name, data));
    // A failed commit quarantines this page even if the frame continues.
    device.failBufferCreation = false;
    auto replacement = cache.CreateRecordingConstants(name, data);
    ASSERT_TRUE(replacement);
    EXPECT_NE(original, replacement.Get());
    cache.ReleaseUnsubmittedObjectConstants();
}

TEST_F(PipelineCacheValidationFixture,
       FrameDescriptorOwnersRetainDirectionalShadowAcrossCascadeRebuildAndRetirement)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    device.EnableNativeTimelineCompletion();

    RVX::RenderSubmissionTracker tracker;
    ASSERT_TRUE(tracker.Initialize(&device));
    RVX::RenderRetirementQueue retirement;
    ASSERT_TRUE(retirement.Initialize(&tracker));

    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()))
        << cache.GetLastError();

    RVX::RHITextureDesc textureDesc = RVX::RHITextureDesc::DepthStencil(
        32, 32, RVX::RHIFormat::D32_FLOAT);
    RVX::RHITextureRef shadowTexture = device.CreateTexture(textureDesc);
    ASSERT_TRUE(shadowTexture);

    RVX::RHITextureViewDesc viewDesc;
    viewDesc.format = shadowTexture->GetFormat();
    viewDesc.dimension = shadowTexture->GetDimension();
    viewDesc.type = RVX::RHITextureViewType::ShaderResource;
    viewDesc.subresourceRange = RVX::RHISubresourceRange::All();
    viewDesc.subresourceRange.aspect = RVX::RHITextureAspect::Depth;
    device.trackNextTextureViewDestruction = true;
    RVX::RHITextureViewRef shadowView =
        device.CreateTextureView(shadowTexture.Get(), viewDesc);
    ASSERT_TRUE(shadowView);
    RVX::RHITextureView* const publishedShadowView = shadowView.Get();

    RVX::DirectionalShadowFrameResources shadowResources;
    shadowResources.enabled = true;
    shadowResources.shadowMapView = publishedShadowView;
    ASSERT_TRUE(
        cache.UpdateDirectionalShadowFrameResources(shadowResources)
            .shadowSamplingEnabled);

    // The graph-published input is allowed to disappear immediately after the
    // cache has accepted it. Frame descriptor ownership must now be the sole
    // source-of-truth for the raw RHI descriptor binding.
    shadowView.Reset();
    EXPECT_EQ(0, device.trackedTextureViewDestructionCount);

    std::vector<RVX::ViewData> cascadeViews(2);
    for (RVX::ViewData& cascadeView : cascadeViews)
    {
        cascadeView.viewProjectionMatrix = RVX::Mat4Identity();
        cascadeView.cameraForward = RVX::Vec3(0.0f, 0.0f, -1.0f);
    }

    RVX::DirectionalShadowCascadeBindingSnapshot snapshot;
    ASSERT_TRUE(cache.CreateDirectionalShadowCascadeBindingSnapshot(
        cascadeViews, snapshot));
    ASSERT_EQ(cascadeViews.size(), snapshot.frameDescriptorSets.size());
    for (const RVX::RHIDescriptorSetRef& cascadeSet :
         snapshot.frameDescriptorSets)
    {
        const auto* const fakeCascadeSet =
            static_cast<const FakeDescriptorSet*>(cascadeSet.Get());
        RVX::RHIDescriptorSetDesc cascadeDescriptorDesc;
        cascadeDescriptorDesc.bindings = fakeCascadeSet->GetBindings();
        const RVX::RHIDescriptorBinding* const shadowBinding =
            FindDescriptorBinding(cascadeDescriptorDesc, 1);
        ASSERT_NE(nullptr, shadowBinding);
        EXPECT_EQ(publishedShadowView, shadowBinding->textureView);
    }

    // Rebuild the frame descriptor with fallback bindings. The old descriptor
    // and all of its strong source owners must move together into retirement.
    cache.ResetFrameResourceBindings();
    ASSERT_FALSE(cache.UpdateDirectionalShadowFrameResources({})
                     .shadowSamplingEnabled);
    snapshot = {};
    EXPECT_EQ(0, device.trackedTextureViewDestructionCount);

    RVX::GPUCompletionToken completion;
    ASSERT_TRUE(RVX::InsertGPUCompletionPoint(
        completion, {RVX::GPUQueueDomain::Graphics, 1}));
    cache.RetireOwnerSnapshots(completion, retirement);
    EXPECT_EQ(RVX::GPUCompletionStatus::Pending, retirement.Poll());
    EXPECT_EQ(0, device.trackedTextureViewDestructionCount);

    device.CompleteTrackedFences(1);
    EXPECT_EQ(RVX::GPUCompletionStatus::Completed, retirement.Poll());
    EXPECT_EQ(1, device.trackedTextureViewDestructionCount);

    cache.Shutdown();
    tracker.Shutdown();
}

TEST_F(PipelineCacheValidationFixture, UpdateObjectConstantsUploadsWorldAndNormalMatrices)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();

    RVX::Mat4 world = RVX::Mat4Identity();
    world[3][0] = 4.0f;
    world[3][1] = 5.0f;
    world[3][2] = 6.0f;

    RVX::Mat4 normalMatrix = RVX::Mat4Identity();
    normalMatrix[0][0] = 0.5f;
    normalMatrix[1][1] = 2.0f;
    normalMatrix[2][2] = 3.0f;

    RVX::Mat4 previousWorld = RVX::Mat4Identity();
    previousWorld[3][0] = 7.0f;
    previousWorld[3][1] = 8.0f;
    previousWorld[3][2] = 9.0f;

    cache.UpdateObjectConstants(world, normalMatrix, previousWorld, RVX::Mat4Identity(), true);

    const FakeBuffer* objectBuffer = FindCapturedBuffer(device, "ObjectConstantBuffer");
    ASSERT_NE(objectBuffer, nullptr);
    ASSERT_GE(objectBuffer->GetStorage().size(), sizeof(RVX::ObjectConstants));

    RVX::ObjectConstants uploaded{};
    std::memcpy(&uploaded, objectBuffer->GetStorage().data(), sizeof(uploaded));
    EXPECT_FLOAT_EQ(uploaded.world[3][0], 4.0f);
    EXPECT_FLOAT_EQ(uploaded.world[3][1], 5.0f);
    EXPECT_FLOAT_EQ(uploaded.world[3][2], 6.0f);
    EXPECT_FLOAT_EQ(uploaded.normalMatrix[0][0], 0.5f);
    EXPECT_FLOAT_EQ(uploaded.normalMatrix[1][1], 2.0f);
    EXPECT_FLOAT_EQ(uploaded.normalMatrix[2][2], 3.0f);
    EXPECT_FLOAT_EQ(uploaded.previousWorldViewProjection[3][0], 7.0f);
    EXPECT_FLOAT_EQ(uploaded.previousWorldViewProjection[3][1], 8.0f);
    EXPECT_FLOAT_EQ(uploaded.previousWorldViewProjection[3][2], 9.0f);
    EXPECT_FLOAT_EQ(uploaded.objectVelocityParams.x, 1.0f);
    EXPECT_FLOAT_EQ(uploaded.objectVelocityParams.y, 1.0f);
    EXPECT_FLOAT_EQ(uploaded.objectVelocityParams.z, 1.0f);
    EXPECT_FLOAT_EQ(uploaded.skinningParams.x, 0.0f);
    EXPECT_FLOAT_EQ(uploaded.skinningParams.y, 0.0f);

    cache.UpdateObjectConstants(world, normalMatrix, previousWorld, RVX::Mat4Identity(), true, false);
    const RVX::uint64 objectStride =
        (sizeof(RVX::ObjectConstants) + 255u) & ~static_cast<RVX::uint64>(255u);
    std::memcpy(&uploaded, objectBuffer->GetStorage().data() + objectStride, sizeof(uploaded));
    EXPECT_FLOAT_EQ(uploaded.objectVelocityParams.x, 1.0f);
    EXPECT_FLOAT_EQ(uploaded.objectVelocityParams.y, 0.0f);
    EXPECT_FLOAT_EQ(uploaded.objectVelocityParams.z, 1.0f);
}

TEST_F(PipelineCacheValidationFixture,
       ObjectVelocityConvertsVulkanRasterNdcBackToSemanticNdc)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device(RVX::RHIBackendType::Vulkan);
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()))
        << cache.GetLastError();

    ASSERT_TRUE(cache.UpdateObjectConstants(
        RVX::Mat4Identity(), RVX::Mat4Identity(), RVX::Mat4Identity(),
        RVX::Mat4Identity(), true));
    const FakeBuffer* const objectBuffer =
        FindCapturedBuffer(device, "ObjectConstantBuffer");
    ASSERT_NE(objectBuffer, nullptr);
    ASSERT_GE(objectBuffer->GetStorage().size(), sizeof(RVX::ObjectConstants));

    RVX::ObjectConstants uploaded{};
    std::memcpy(&uploaded, objectBuffer->GetStorage().data(), sizeof(uploaded));
    EXPECT_FLOAT_EQ(uploaded.objectVelocityParams.x, 1.0f);
    EXPECT_FLOAT_EQ(uploaded.objectVelocityParams.z, -1.0f);

    const std::string shader =
        ReadTextFile(FindShaderDirectory() / "ObjectVelocity.hlsl");
    EXPECT_NE(shader.find("output.NdcYScale = ObjectVelocityParams.z;"),
              std::string::npos);
    EXPECT_NE(shader.find("velocity.y *= ndcYScale;"),
              std::string::npos);
    EXPECT_EQ(shader.find("velocity.y *= ObjectVelocityParams.z;"),
              std::string::npos);
}

TEST_F(PipelineCacheValidationFixture,
       ObjectConstantsUseExactStructuredSkinningPaletteSliceWithoutFixedArrayTruncation)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();

    RVX::RHIBufferDesc paletteDesc;
    paletteDesc.size = sizeof(RVX::Mat4) * 2048u;
    paletteDesc.usage = RVX::RHIBufferUsage::Structured |
        RVX::RHIBufferUsage::ShaderResource;
    paletteDesc.memoryType = RVX::RHIMemoryType::Upload;
    paletteDesc.stride = sizeof(RVX::Mat4);
    paletteDesc.debugName = "ValidationCurrentSkinningPalette";
    RVX::RHIBufferRef currentPalette = device.CreateBuffer(paletteDesc);
    ASSERT_TRUE(currentPalette);
    paletteDesc.debugName = "ValidationPreviousSkinningPalette";
    RVX::RHIBufferRef previousPalette = device.CreateBuffer(paletteDesc);
    ASSERT_TRUE(previousPalette);

    const RVX::SkinningPaletteBufferBinding palettes{
        currentPalette, previousPalette};
    const RVX::SkinningPaletteSliceBinding slice{
        .currentOffset = 256u,
        .previousOffset = 1024u,
        .matrixCount = 512u,
        .previousValid = true};

    ASSERT_TRUE(cache.UpdateObjectConstants(RVX::Mat4Identity(),
                                            RVX::Mat4Identity(),
                                            RVX::Mat4Identity(),
                                            RVX::Mat4Identity(),
                                            true,
                                            palettes,
                                            slice));

    const FakeBuffer* objectBuffer = FindCapturedBuffer(device, "ObjectConstantBuffer");
    ASSERT_NE(objectBuffer, nullptr);
    ASSERT_GE(objectBuffer->GetStorage().size(), sizeof(RVX::ObjectConstants));

    RVX::ObjectConstants uploaded{};
    std::memcpy(&uploaded, objectBuffer->GetStorage().data(), sizeof(uploaded));
    EXPECT_FLOAT_EQ(uploaded.skinningParams.x, 1.0f);
    EXPECT_FLOAT_EQ(uploaded.skinningParams.y, 512.0f);
    EXPECT_FLOAT_EQ(uploaded.skinningParams.z, 256.0f);
    EXPECT_FLOAT_EQ(uploaded.skinningParams.w, 1024.0f);
    EXPECT_FLOAT_EQ(uploaded.objectVelocityParams.x, 1.0f);
    const auto& globalBindings =
        cache.GetObjectDescriptorSet()->GetDescriptorSnapshot();
    const RVX::RHIDescriptorBinding* globalCurrent =
        FindDescriptorBinding(globalBindings, 2);
    const RVX::RHIDescriptorBinding* globalPrevious =
        FindDescriptorBinding(globalBindings, 3);
    ASSERT_NE(globalCurrent, nullptr);
    ASSERT_NE(globalPrevious, nullptr);
    EXPECT_EQ(currentPalette.Get(), globalCurrent->buffer);
    EXPECT_EQ(previousPalette.Get(), globalPrevious->buffer);
    EXPECT_EQ(RVX::RVX_WHOLE_SIZE, globalCurrent->range);
    EXPECT_EQ(RVX::RVX_WHOLE_SIZE, globalPrevious->range);
}

TEST_F(PipelineCacheValidationFixture,
       ObjectConstantBindingRetainsExactPalettesAndInvalidPreviousDisablesHistory)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();

    RVX::RHIBufferDesc paletteDesc;
    paletteDesc.size = sizeof(RVX::Mat4) * 32u;
    paletteDesc.usage = RVX::RHIBufferUsage::Structured |
        RVX::RHIBufferUsage::ShaderResource;
    paletteDesc.memoryType = RVX::RHIMemoryType::Upload;
    paletteDesc.stride = sizeof(RVX::Mat4);
    paletteDesc.debugName = "ValidationExactCurrentPalette";
    RVX::RHIBufferRef currentPalette = device.CreateBuffer(paletteDesc);
    ASSERT_TRUE(currentPalette);
    paletteDesc.debugName = "ValidationExactPreviousPalette";
    RVX::RHIBufferRef previousPalette = device.CreateBuffer(paletteDesc);
    ASSERT_TRUE(previousPalette);

    RVX::ObjectConstantBinding binding;
    ASSERT_TRUE(cache.CreateObjectConstantBinding(
        RVX::Mat4Identity(),
        RVX::Mat4Identity(),
        RVX::Mat4Identity(),
        RVX::Mat4Identity(),
        true,
        true,
        {currentPalette, previousPalette},
        {.currentOffset = 2u, .previousOffset = 7u, .matrixCount = 16u, .previousValid = false},
        nullptr,
        binding));
    ASSERT_TRUE(binding.IsValid());
    EXPECT_EQ(currentPalette.Get(), binding.skinningPalettes.currentPaletteBuffer.Get());
    EXPECT_EQ(previousPalette.Get(), binding.skinningPalettes.previousPaletteBuffer.Get());

    const auto* descriptor = static_cast<const FakeDescriptorSet*>(binding.descriptorSet.Get());
    ASSERT_NE(descriptor, nullptr);
    const RVX::RHIDescriptorBinding* currentBinding =
        FindDescriptorBinding(descriptor->GetBindings(), 2);
    const RVX::RHIDescriptorBinding* previousBinding =
        FindDescriptorBinding(descriptor->GetBindings(), 3);
    ASSERT_NE(currentBinding, nullptr);
    ASSERT_NE(previousBinding, nullptr);
    EXPECT_EQ(currentPalette.Get(), currentBinding->buffer);
    EXPECT_EQ(previousPalette.Get(), previousBinding->buffer);

    const auto* constantPage = static_cast<const FakeBuffer*>(binding.constantBuffer.Get());
    ASSERT_NE(constantPage, nullptr);
    RVX::ObjectConstants constants{};
    std::memcpy(&constants,
                constantPage->GetStorage().data() + binding.dynamicOffsets[0],
                sizeof(constants));
    EXPECT_FLOAT_EQ(constants.skinningParams.y, 16.0f);
    EXPECT_FLOAT_EQ(constants.skinningParams.z, 2.0f);
    EXPECT_FLOAT_EQ(constants.skinningParams.w, 7.0f);
    EXPECT_FLOAT_EQ(constants.objectVelocityParams.x, 0.0f);
}

TEST_F(PipelineCacheValidationFixture, DrawPassesUploadRenderObjectNormalMatrix)
{
    const fs::path passesDir = FindShaderDirectory().parent_path() / "Private" / "Passes";

    const std::string objectVelocityPass = ReadTextFile(passesDir / "ObjectVelocityPass.cpp");

    EXPECT_NE(objectVelocityPass.find("UpdateRasterDrawBindingSnapshotObject("), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, UpdateViewConstantsKeepsTheCameraOfFramesInFlight)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();

    RVX::ViewData view;
    view.cameraPosition = RVX::Vec3(1.0f, 2.0f, 3.0f);
    cache.UpdateViewConstants(view);
    const FakeBuffer* const firstBuffer = FindLatestViewConstantBuffer(device);
    const RVX::RHIDescriptorSetRef firstSet = cache.GetFrameDescriptorSetSnapshot();
    ASSERT_NE(firstBuffer, nullptr);
    ASSERT_TRUE(firstSet);
    const std::vector<RVX::uint8> firstContent(firstBuffer->GetStorage().begin(), firstBuffer->GetStorage().end());

    // The GPU may not have read the first frame yet.
    view.cameraPosition = RVX::Vec3(7.0f, 8.0f, 9.0f);
    cache.UpdateViewConstants(view);
    const FakeBuffer* const secondBuffer = FindLatestViewConstantBuffer(device);
    EXPECT_NE(secondBuffer, firstBuffer);
    EXPECT_NE(cache.GetFrameDescriptorSetSnapshot().Get(), firstSet.Get());
    EXPECT_TRUE(std::equal(firstContent.begin(), firstContent.end(), firstBuffer->GetStorage().begin()));
    EXPECT_FALSE(std::equal(firstContent.begin(), firstContent.end(), secondBuffer->GetStorage().begin()));
}

TEST_F(PipelineCacheValidationFixture, UpdateViewConstantsUploadsDefaultIBLAmbientValues)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();

    RVX::ViewData view;
    view.cameraPosition = RVX::Vec3(1.0f, 2.0f, 3.0f);
    view.time = 4.0f;
    cache.UpdateViewConstants(view);

    const FakeBuffer* viewBuffer = FindLatestViewConstantBuffer(device);
    ASSERT_NE(viewBuffer, nullptr);
    ASSERT_GE(viewBuffer->GetStorage().size(), sizeof(RVX::ViewConstants));

    RVX::ViewConstants uploaded{};
    std::memcpy(&uploaded, viewBuffer->GetStorage().data(), sizeof(uploaded));
    EXPECT_NEAR(uploaded.lightDirection.x, 0.505076f, 0.00001f);
    EXPECT_NEAR(uploaded.lightDirection.y, -0.808122f, 0.00001f);
    EXPECT_NEAR(uploaded.lightDirection.z, 0.303046f, 0.00001f);
    EXPECT_FLOAT_EQ(uploaded.directionalLightIntensity, 4.0f);
    EXPECT_FLOAT_EQ(uploaded.iblDiffuseAmbient.x, 1.0f);
    EXPECT_FLOAT_EQ(uploaded.iblDiffuseAmbient.y, 1.0f);
    EXPECT_FLOAT_EQ(uploaded.iblDiffuseAmbient.z, 1.0f);
    EXPECT_FLOAT_EQ(uploaded.iblDiffuseAmbient.w, 0.12f);
    EXPECT_FLOAT_EQ(uploaded.iblSpecularAmbient.x, 1.0f);
    EXPECT_FLOAT_EQ(uploaded.iblSpecularAmbient.y, 1.0f);
    EXPECT_FLOAT_EQ(uploaded.iblSpecularAmbient.z, 1.0f);
    EXPECT_FLOAT_EQ(uploaded.iblSpecularAmbient.w, 0.04f);
    EXPECT_FLOAT_EQ(uploaded.iblTextureParams.x, 0.0f);
    EXPECT_FLOAT_EQ(uploaded.iblTextureParams.y, 1.0f);
    EXPECT_FLOAT_EQ(uploaded.iblTextureParams.z, 1.0f);
    EXPECT_FLOAT_EQ(uploaded.iblTextureParams.w, 0.08f);
    EXPECT_FLOAT_EQ(uploaded.cameraForwardAndShadowCascadeCount.x, 0.0f);
    EXPECT_FLOAT_EQ(uploaded.cameraForwardAndShadowCascadeCount.y, 0.0f);
    EXPECT_FLOAT_EQ(uploaded.cameraForwardAndShadowCascadeCount.z, -1.0f);
    EXPECT_FLOAT_EQ(uploaded.cameraForwardAndShadowCascadeCount.w, 0.0f);
    EXPECT_FLOAT_EQ(uploaded.directionalShadowViewProjections[0][0][0], 1.0f);
    EXPECT_FLOAT_EQ(uploaded.directionalShadowViewProjections[0][1][1], 1.0f);
    EXPECT_FLOAT_EQ(uploaded.directionalShadowViewProjections[0][2][2], 1.0f);
    EXPECT_FLOAT_EQ(uploaded.directionalShadowViewProjections[0][3][3], 1.0f);
    EXPECT_FLOAT_EQ(uploaded.directionalShadowParams.x, 0.0f);
    EXPECT_FLOAT_EQ(uploaded.directionalShadowParams.y, 0.005f);
    EXPECT_FLOAT_EQ(uploaded.directionalShadowParams.z, 1.0f);
    EXPECT_FLOAT_EQ(uploaded.directionalShadowParams.w, 0.0f);
    EXPECT_FLOAT_EQ(uploaded.rayTracedShadowParams.x, 0.0f);
    EXPECT_FLOAT_EQ(uploaded.rayTracedShadowParams.y, 1.0f);
    EXPECT_FLOAT_EQ(uploaded.rayTracedShadowParams.z, 0.0f);
}

TEST_F(PipelineCacheValidationFixture, UpdateViewConstantsUploadsCustomAndDisabledIBLAmbientValues)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();

    RVX::ViewData view;
    view.directionalLightDirection = RVX::Vec3(0.0f, -2.0f, 0.0f);
    view.directionalLightIntensity = 2.5f;
    view.directionalLightColor = RVX::Vec3(1.0f, 0.72f, 0.45f);
    view.iblDiffuseColor = RVX::Vec3(0.25f, 0.5f, 0.75f);
    view.iblDiffuseIntensity = 0.8f;
    view.iblSpecularColor = RVX::Vec3(0.1f, 0.2f, 0.3f);
    view.iblSpecularIntensity = 0.6f;
    view.iblAmbientEnabled = 2;
    view.textureIBLEnabled = 1;
    view.textureIBLPrefilteredMipLevels = 5;
    view.textureIBLIntensity = 1.7f;
    view.ambientFloorIntensity = 0.03f;
    cache.UpdateViewConstants(view);

    const FakeBuffer* viewBuffer = FindLatestViewConstantBuffer(device);
    ASSERT_NE(viewBuffer, nullptr);
    ASSERT_GE(viewBuffer->GetStorage().size(), sizeof(RVX::ViewConstants));

    RVX::ViewConstants uploaded{};
    std::memcpy(&uploaded, viewBuffer->GetStorage().data(), sizeof(uploaded));
    EXPECT_FLOAT_EQ(uploaded.lightDirection.x, 0.0f);
    EXPECT_FLOAT_EQ(uploaded.lightDirection.y, -1.0f);
    EXPECT_FLOAT_EQ(uploaded.lightDirection.z, 0.0f);
    EXPECT_FLOAT_EQ(uploaded.directionalLightIntensity, 2.5f);
    EXPECT_FLOAT_EQ(uploaded.directionalLightColor.x, 1.0f);
    EXPECT_FLOAT_EQ(uploaded.directionalLightColor.y, 0.72f);
    EXPECT_FLOAT_EQ(uploaded.directionalLightColor.z, 0.45f);
    EXPECT_FLOAT_EQ(uploaded.reverseZ, 0.0f);
    EXPECT_FLOAT_EQ(uploaded.iblDiffuseAmbient.x, 0.25f);
    EXPECT_FLOAT_EQ(uploaded.iblDiffuseAmbient.y, 0.5f);
    EXPECT_FLOAT_EQ(uploaded.iblDiffuseAmbient.z, 0.75f);
    EXPECT_FLOAT_EQ(uploaded.iblDiffuseAmbient.w, 0.8f);
    EXPECT_FLOAT_EQ(uploaded.iblSpecularAmbient.x, 0.1f);
    EXPECT_FLOAT_EQ(uploaded.iblSpecularAmbient.y, 0.2f);
    EXPECT_FLOAT_EQ(uploaded.iblSpecularAmbient.z, 0.3f);
    EXPECT_FLOAT_EQ(uploaded.iblSpecularAmbient.w, 0.6f);
    EXPECT_FLOAT_EQ(uploaded.iblTextureParams.x, 1.0f);
    EXPECT_FLOAT_EQ(uploaded.iblTextureParams.y, 5.0f);
    EXPECT_FLOAT_EQ(uploaded.iblTextureParams.z, 1.7f);
    EXPECT_FLOAT_EQ(uploaded.iblTextureParams.w, 0.03f);

    cache.SetReverseZ(true);
    cache.UpdateViewConstants(view);
    viewBuffer = FindLatestViewConstantBuffer(device);
    ASSERT_NE(viewBuffer, nullptr);
    std::memcpy(&uploaded, viewBuffer->GetStorage().data(), sizeof(uploaded));
    EXPECT_FLOAT_EQ(uploaded.reverseZ, 1.0f);
    cache.SetReverseZ(false);

    view.iblAmbientEnabled = 0;
    view.textureIBLEnabled = 0;
    cache.UpdateViewConstants(view);
    viewBuffer = FindLatestViewConstantBuffer(device);
    ASSERT_NE(viewBuffer, nullptr);
    std::memcpy(&uploaded, viewBuffer->GetStorage().data(), sizeof(uploaded));
    EXPECT_FLOAT_EQ(uploaded.iblDiffuseAmbient.x, 0.25f);
    EXPECT_FLOAT_EQ(uploaded.iblDiffuseAmbient.y, 0.5f);
    EXPECT_FLOAT_EQ(uploaded.iblDiffuseAmbient.z, 0.75f);
    EXPECT_FLOAT_EQ(uploaded.iblDiffuseAmbient.w, 0.0f);
    EXPECT_FLOAT_EQ(uploaded.iblSpecularAmbient.x, 0.1f);
    EXPECT_FLOAT_EQ(uploaded.iblSpecularAmbient.y, 0.2f);
    EXPECT_FLOAT_EQ(uploaded.iblSpecularAmbient.z, 0.3f);
    EXPECT_FLOAT_EQ(uploaded.iblSpecularAmbient.w, 0.0f);
    EXPECT_FLOAT_EQ(uploaded.iblTextureParams.x, 0.0f);
    EXPECT_FLOAT_EQ(uploaded.iblTextureParams.y, 5.0f);
    EXPECT_FLOAT_EQ(uploaded.iblTextureParams.z, 1.7f);
    EXPECT_FLOAT_EQ(uploaded.iblTextureParams.w, 0.03f);
}

TEST_F(PipelineCacheValidationFixture, UpdateViewConstantsUploadsZeroAmbientFloorForTextureIBLReadyViews)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();

    RVX::ViewData view;
    view.textureIBLEnabled = 1;
    view.textureIBLPrefilteredMipLevels = 4;
    view.textureIBLIntensity = 1.0f;
    view.ambientFloorIntensity = 0.0f;
    cache.UpdateViewConstants(view);

    const FakeBuffer* viewBuffer = FindLatestViewConstantBuffer(device);
    ASSERT_NE(viewBuffer, nullptr);

    RVX::ViewConstants uploaded{};
    std::memcpy(&uploaded, viewBuffer->GetStorage().data(), sizeof(uploaded));
    EXPECT_FLOAT_EQ(uploaded.iblTextureParams.x, 1.0f);
    EXPECT_FLOAT_EQ(uploaded.iblTextureParams.w, 0.0f);
}

TEST_F(PipelineCacheValidationFixture, UpdateViewConstantsSanitizesTextureIBLIntensity)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();

    RVX::ViewData view;
    view.textureIBLEnabled = 1;
    view.textureIBLIntensity = std::numeric_limits<float>::quiet_NaN();
    cache.UpdateViewConstants(view);

    const FakeBuffer* viewBuffer = FindLatestViewConstantBuffer(device);
    ASSERT_NE(viewBuffer, nullptr);

    RVX::ViewConstants uploaded{};
    std::memcpy(&uploaded, viewBuffer->GetStorage().data(), sizeof(uploaded));
    EXPECT_FLOAT_EQ(uploaded.iblTextureParams.z, 1.0f);

    view.textureIBLIntensity = -4.0f;
    cache.UpdateViewConstants(view);
    viewBuffer = FindLatestViewConstantBuffer(device);
    ASSERT_NE(viewBuffer, nullptr);
    std::memcpy(&uploaded, viewBuffer->GetStorage().data(), sizeof(uploaded));
    EXPECT_FLOAT_EQ(uploaded.iblTextureParams.z, 0.0f);
}

TEST_F(PipelineCacheValidationFixture, UpdateViewConstantsUploadsDirectionalShadowParamsAndBackendConvention)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    RVX::ViewData view;
    view.viewProjectionMatrix = RVX::Mat4Identity();
    view.viewProjectionMatrix[0][1] = 0.25f;
    view.viewProjectionMatrix[1][0] = 0.5f;
    view.viewProjectionMatrix[1][1] = 2.0f;
    view.viewProjectionMatrix[2][1] = -0.75f;
    view.viewProjectionMatrix[3][1] = 1.25f;
    view.directionalShadowEnabled = 1;
    view.cameraForward = RVX::Vec3(0.0f, 0.0f, -4.0f);
    view.directionalShadowCascadeCount = 3;
    view.directionalShadowCascadeSplits = RVX::Vec4(8.0f, 42.0f, 100.0f, 0.0f);
    view.directionalShadowCascadeFadeDistances = RVX::Vec4(0.5f, 2.5f, 0.0f, 0.0f);
    view.directionalShadowViewProjections[0] = RVX::Mat4Identity();
    view.directionalShadowViewProjections[0][1][1] = 2.0f;
    view.directionalShadowViewProjections[0][1][0] = 0.25f;
    view.directionalShadowViewProjections[0][1][2] = -0.5f;
    view.directionalShadowViewProjections[0][0][1] = 0.125f;
    view.directionalShadowViewProjections[0][2][1] = -0.375f;
    view.directionalShadowViewProjections[0][3][1] = 0.625f;
    view.directionalShadowViewProjections[0][3][2] = 0.75f;
    view.directionalShadowViewProjections[1] = RVX::Mat4Identity();
    view.directionalShadowViewProjections[1][0][0] = 3.0f;
    view.directionalShadowViewProjections[2] = RVX::Mat4Identity();
    view.directionalShadowViewProjections[2][2][2] = 4.0f;
    view.directionalShadowDepthBias = 0.0125f;
    view.directionalShadowStrength = 0.6f;
    view.directionalShadowInvMapSize = 1.0f / 512.0f;
    view.directionalShadowFilterRadiusTexels = 2.0f;
    view.directionalShadowNormalBias = 0.03125f;
    view.rayTracedShadowEnabled = 1;
    view.rayTracedShadowFilterRadiusPixels = 2.5f;
    view.rayTracedShadowMode = RVX::RayTracedShadowMode::ReplaceRaster;

    FakeDevice dxDevice(RVX::RHIBackendType::DX12);
    PipelineCacheForValidation dxCache;
    ASSERT_TRUE(dxCache.Initialize(&dxDevice, FindShaderDirectory().string())) << dxCache.GetLastError();
    dxCache.UpdateViewConstants(view);

    const FakeBuffer* dxViewBuffer = FindLatestViewConstantBuffer(dxDevice);
    ASSERT_NE(dxViewBuffer, nullptr);

    RVX::ViewConstants uploaded{};
    std::memcpy(&uploaded, dxViewBuffer->GetStorage().data(), sizeof(uploaded));
    EXPECT_FLOAT_EQ(uploaded.viewProjection[0][1], 0.25f);
    EXPECT_FLOAT_EQ(uploaded.viewProjection[1][0], 0.5f);
    EXPECT_FLOAT_EQ(uploaded.viewProjection[1][1], 2.0f);
    EXPECT_FLOAT_EQ(uploaded.viewProjection[2][1], -0.75f);
    EXPECT_FLOAT_EQ(uploaded.viewProjection[3][1], 1.25f);
    EXPECT_FLOAT_EQ(uploaded.cameraForwardAndShadowCascadeCount.x, 0.0f);
    EXPECT_FLOAT_EQ(uploaded.cameraForwardAndShadowCascadeCount.y, 0.0f);
    EXPECT_FLOAT_EQ(uploaded.cameraForwardAndShadowCascadeCount.z, -1.0f);
    EXPECT_FLOAT_EQ(uploaded.cameraForwardAndShadowCascadeCount.w, 3.0f);
    EXPECT_FLOAT_EQ(uploaded.directionalShadowViewProjections[0][1][0], 0.25f);
    EXPECT_FLOAT_EQ(uploaded.directionalShadowViewProjections[0][1][1], 2.0f);
    EXPECT_FLOAT_EQ(uploaded.directionalShadowViewProjections[0][1][2], -0.5f);
    EXPECT_FLOAT_EQ(uploaded.directionalShadowViewProjections[0][3][2], 0.75f);
    EXPECT_FLOAT_EQ(uploaded.directionalShadowViewProjections[1][0][0], 3.0f);
    EXPECT_FLOAT_EQ(uploaded.directionalShadowViewProjections[2][2][2], 4.0f);
    EXPECT_FLOAT_EQ(uploaded.directionalShadowParams.x, 1.0f);
    EXPECT_FLOAT_EQ(uploaded.directionalShadowParams.y, 0.0125f);
    EXPECT_FLOAT_EQ(uploaded.directionalShadowParams.z, 0.6f);
    EXPECT_FLOAT_EQ(uploaded.directionalShadowParams.w, 2.0f / 512.0f);
    EXPECT_FLOAT_EQ(uploaded.directionalShadowReceiverParams.x, 0.03125f);
    EXPECT_FLOAT_EQ(uploaded.directionalShadowReceiverParams.y, 0.0f);
    EXPECT_FLOAT_EQ(uploaded.directionalShadowReceiverParams.z, 0.0f);
    EXPECT_FLOAT_EQ(uploaded.directionalShadowReceiverParams.w, 0.0f);
    EXPECT_FLOAT_EQ(uploaded.directionalShadowCascadeSplits.x, 8.0f);
    EXPECT_FLOAT_EQ(uploaded.directionalShadowCascadeSplits.y, 42.0f);
    EXPECT_FLOAT_EQ(uploaded.directionalShadowCascadeSplits.z, 100.0f);
    EXPECT_FLOAT_EQ(uploaded.directionalShadowCascadeFadeDistances.x, 0.5f);
    EXPECT_FLOAT_EQ(uploaded.directionalShadowCascadeFadeDistances.y, 2.5f);
    EXPECT_FLOAT_EQ(uploaded.directionalShadowCascadeFadeDistances.z, 0.0f);
    EXPECT_FLOAT_EQ(uploaded.rayTracedShadowParams.x, 1.0f);
    EXPECT_FLOAT_EQ(uploaded.rayTracedShadowParams.y, 2.5f);
    EXPECT_FLOAT_EQ(uploaded.rayTracedShadowParams.z, 1.0f);

    RVX::ViewData cinematic = view;
    cinematic.directionalShadowLightAngularRadius = 0.009f;
    cinematic.specularAntialiasing = true;
    dxCache.UpdateViewConstants(cinematic);
    RVX::ViewConstants uploadedCinematic{};
    dxViewBuffer = FindLatestViewConstantBuffer(dxDevice);
    ASSERT_NE(dxViewBuffer, nullptr);
    std::memcpy(&uploadedCinematic, dxViewBuffer->GetStorage().data(), sizeof(uploadedCinematic));
    EXPECT_FLOAT_EQ(uploadedCinematic.directionalShadowReceiverParams.x, 0.03125f);
    EXPECT_FLOAT_EQ(uploadedCinematic.directionalShadowReceiverParams.y, 0.009f);
    EXPECT_FLOAT_EQ(uploadedCinematic.directionalShadowReceiverParams.z, 1.0f);
    EXPECT_FLOAT_EQ(uploadedCinematic.directionalShadowReceiverParams.w, 1.0f / 512.0f);

    FakeDevice vkDevice(RVX::RHIBackendType::Vulkan);
    PipelineCacheForValidation vkCache;
    ASSERT_TRUE(vkCache.Initialize(&vkDevice, FindShaderDirectory().string())) << vkCache.GetLastError();
    vkCache.UpdateViewConstants(view);

    const FakeBuffer* vkViewBuffer = FindLatestViewConstantBuffer(vkDevice);
    ASSERT_NE(vkViewBuffer, nullptr);
    std::memcpy(&uploaded, vkViewBuffer->GetStorage().data(), sizeof(uploaded));
    EXPECT_FLOAT_EQ(uploaded.viewProjection[0][1], -0.25f);
    EXPECT_FLOAT_EQ(uploaded.viewProjection[1][0], 0.5f);
    EXPECT_FLOAT_EQ(uploaded.viewProjection[1][1], -2.0f);
    EXPECT_FLOAT_EQ(uploaded.viewProjection[2][1], 0.75f);
    EXPECT_FLOAT_EQ(uploaded.viewProjection[3][1], -1.25f);
    EXPECT_FLOAT_EQ(uploaded.directionalShadowViewProjections[0][1][0], 0.25f);
    EXPECT_FLOAT_EQ(uploaded.directionalShadowViewProjections[0][1][1], 2.0f);
    EXPECT_FLOAT_EQ(uploaded.directionalShadowViewProjections[0][1][2], -0.5f);
    EXPECT_FLOAT_EQ(uploaded.directionalShadowViewProjections[0][0][1], 0.125f);
    EXPECT_FLOAT_EQ(uploaded.directionalShadowViewProjections[0][2][1], -0.375f);
    EXPECT_FLOAT_EQ(uploaded.directionalShadowViewProjections[0][3][1], 0.625f);
    EXPECT_FLOAT_EQ(uploaded.directionalShadowParams.x, 1.0f);
    EXPECT_FLOAT_EQ(uploaded.directionalShadowParams.w, 2.0f / 512.0f);
    EXPECT_FLOAT_EQ(uploaded.directionalShadowReceiverParams.x, 0.03125f);
    EXPECT_FLOAT_EQ(uploaded.cameraForwardAndShadowCascadeCount.w, 3.0f);
    EXPECT_FLOAT_EQ(uploaded.rayTracedShadowParams.z, 1.0f);

    FakeDevice reverseZDevice(RVX::RHIBackendType::DX12);
    PipelineCacheForValidation reverseZCache;
    RVX::PipelineCacheConfig config;
    config.reverseZ = true;
    reverseZCache.SetConfig(config);
    ASSERT_TRUE(reverseZCache.Initialize(&reverseZDevice, FindShaderDirectory().string()))
        << reverseZCache.GetLastError();
    reverseZCache.UpdateViewConstants(view);

    const FakeBuffer* reverseZViewBuffer = FindLatestViewConstantBuffer(reverseZDevice);
    ASSERT_NE(reverseZViewBuffer, nullptr);
    std::memcpy(&uploaded, reverseZViewBuffer->GetStorage().data(), sizeof(uploaded));
    EXPECT_FLOAT_EQ(uploaded.directionalShadowParams.x, 0.0f);
}

TEST_F(PipelineCacheValidationFixture, LocalShadowEvidenceChecksTheBoundPhysicalAtlas)
{
    FakeDevice device;
    auto desc = RVX::RHITextureDesc::DepthStencil(64, 64, RVX::RHIFormat::D32_FLOAT);
    desc.arraySize = 2;
    auto first = device.CreateTexture(desc);
    auto other = device.CreateTexture(desc);
    ASSERT_TRUE(first && other);
    RVX::RHITextureViewDesc view;
    view.format = desc.format;
    view.dimension = first->GetDimension();
    view.type = RVX::RHITextureViewType::ShaderResource;
    view.subresourceRange = RVX::RHISubresourceRange::All();
    view.subresourceRange.aspect = RVX::RHITextureAspect::Depth;
    auto declared = device.CreateTextureView(first.Get(), view);
    auto equivalent = device.CreateTextureView(first.Get(), view);
    auto unrelated = device.CreateTextureView(other.Get(), view);
    ASSERT_TRUE(declared && equivalent && unrelated);
    ASSERT_NE(first->GetResourceInstanceId(), other->GetResourceInstanceId());

    RVX::RenderLightingSurfaceExecutionEvidence evidence;
    evidence.route = RVX::RenderLightingSurfaceRoute::Transparent;
    evidence.lightingPlanIdentity = 3;
    evidence.frozenBufferMask = 0x3fu;
    evidence.workCount = 1;
    evidence.executed = true;
    RVX::LightingBindingSnapshot snapshot;
    snapshot.localShadowAtlasView = unrelated;
    EXPECT_TRUE(evidence.CaptureLocalShadowBinding({}, snapshot));
    EXPECT_TRUE(evidence.IsValid());
    EXPECT_EQ(0u, evidence.localShadowAtlasResourceInstanceId);
    EXPECT_FALSE(evidence.MatchesLocalShadowAtlas(0));

    RVX::LocalShadowFrameResources request;
    request.enabled = true;
    request.depthAtlasView = declared.Get();
    request.localShadowPlanIdentity = 11;
    request.atlasPlanIdentity = 12;
    request.atlasGeneration = 13;
    request.pageCount = request.pageCapacity = 2;
    request.pageResolution = 64;
    ASSERT_TRUE(request.IsValid());
    EXPECT_FALSE(evidence.CaptureLocalShadowBinding(request, snapshot));
    snapshot.localShadowEnabled = true;
    EXPECT_FALSE(evidence.CaptureLocalShadowBinding({}, snapshot));
    EXPECT_FALSE(evidence.CaptureLocalShadowBinding(request, snapshot));
    snapshot.localShadowAtlasView.Reset();
    EXPECT_FALSE(evidence.CaptureLocalShadowBinding(request, snapshot));
    snapshot.localShadowAtlasView = equivalent;
    ASSERT_TRUE(evidence.CaptureLocalShadowBinding(request, snapshot));
    EXPECT_TRUE(evidence.MatchesLocalShadowAtlas(first->GetResourceInstanceId().value));
    EXPECT_FALSE(evidence.MatchesLocalShadowAtlas(other->GetResourceInstanceId().value));
    evidence.executed = false;
    EXPECT_FALSE(evidence.MatchesLocalShadowAtlas(first->GetResourceInstanceId().value));
}

TEST_F(PipelineCacheValidationFixture, DirectionalShadowFrameResourcesReportFallbackReasons)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();

    RVX::DirectionalShadowFrameBindingResult result =
        cache.UpdateDirectionalShadowFrameResources({});
    EXPECT_FALSE(result.shadowSamplingEnabled);
    EXPECT_EQ(result.fallbackReason, RVX::DirectionalShadowFallbackReason::DisabledNoDirectionalLight);

    RVX::DirectionalShadowFrameResources resources;
    resources.enabled = true;
    result = cache.UpdateDirectionalShadowFrameResources(resources);
    EXPECT_FALSE(result.shadowSamplingEnabled);
    EXPECT_EQ(result.fallbackReason, RVX::DirectionalShadowFallbackReason::MissingShadowSRV);

    RVX::RHITextureDesc textureDesc = RVX::RHITextureDesc::DepthStencil(32, 32, RVX::RHIFormat::D32_FLOAT);
    textureDesc.arraySize = RVX::RVX_MAX_DIRECTIONAL_SHADOW_CASCADES;
    RVX::RHITextureRef texture = device.CreateTexture(textureDesc);
    ASSERT_NE(texture, nullptr);
    RVX::RHITextureViewDesc viewDesc;
    viewDesc.format = texture->GetFormat();
    viewDesc.dimension = texture->GetDimension();
    viewDesc.subresourceRange = RVX::RHISubresourceRange::All();
    viewDesc.subresourceRange.aspect = RVX::RHITextureAspect::Depth;
    viewDesc.type = RVX::RHITextureViewType::ShaderResource;
    RVX::RHITextureViewRef shadowView = device.CreateTextureView(texture.Get(), viewDesc);
    ASSERT_NE(shadowView, nullptr);

    resources.shadowMapView = shadowView.Get();
    result = cache.UpdateDirectionalShadowFrameResources(resources);
    EXPECT_TRUE(result.shadowSamplingEnabled);
    EXPECT_EQ(result.fallbackReason, RVX::DirectionalShadowFallbackReason::None);

    PipelineCacheForValidation reverseZCache;
    RVX::PipelineCacheConfig config;
    config.reverseZ = true;
    reverseZCache.SetConfig(config);
    ASSERT_TRUE(reverseZCache.Initialize(&device, FindShaderDirectory().string()))
        << reverseZCache.GetLastError();
    result = reverseZCache.UpdateDirectionalShadowFrameResources(resources);
    EXPECT_FALSE(result.shadowSamplingEnabled);
    EXPECT_EQ(result.fallbackReason, RVX::DirectionalShadowFallbackReason::ReverseZUnsupported);
}

TEST_F(PipelineCacheValidationFixture, EnvironmentIBLUsesFrameBindingsAndLinearClampSampler)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()))
        << cache.GetLastError();

    RVX::EnvironmentIBLFrameBindingResult result =
        cache.UpdateEnvironmentIBLFrameResources({});
    EXPECT_FALSE(result.textureIBLSamplingEnabled);
    EXPECT_EQ(result.fallbackReason, RVX::EnvironmentIBLFallbackReason::Disabled);

    RVX::EnvironmentIBLFrameResources resources;
    resources.enabled = true;
    result = cache.UpdateEnvironmentIBLFrameResources(resources);
    EXPECT_FALSE(result.textureIBLSamplingEnabled);
    EXPECT_EQ(
        result.fallbackReason,
        RVX::EnvironmentIBLFallbackReason::MissingIrradianceSRV);

    RVX::RHITextureDesc cubeDesc = RVX::RHITextureDesc::Texture2D(
        4, 4, RVX::RHIFormat::RGBA16_FLOAT);
    cubeDesc.dimension = RVX::RHITextureDimension::TextureCube;
    RVX::RHITextureRef irradianceTexture = device.CreateTexture(cubeDesc);
    RVX::RHITextureRef prefilteredTexture = device.CreateTexture(cubeDesc);
    RVX::RHITextureDesc lutDesc = RVX::RHITextureDesc::Texture2D(
        4, 4, RVX::RHIFormat::RGBA16_FLOAT);
    RVX::RHITextureRef brdfLUTTexture = device.CreateTexture(lutDesc);
    ASSERT_TRUE(irradianceTexture);
    ASSERT_TRUE(prefilteredTexture);
    ASSERT_TRUE(brdfLUTTexture);

    RVX::RHITextureViewDesc cubeViewDesc;
    cubeViewDesc.dimension = RVX::RHITextureDimension::TextureCube;
    cubeViewDesc.type = RVX::RHITextureViewType::ShaderResource;
    RVX::RHITextureViewRef irradianceView = device.CreateTextureView(
        irradianceTexture.Get(), cubeViewDesc);
    RVX::RHITextureViewRef prefilteredView = device.CreateTextureView(
        prefilteredTexture.Get(), cubeViewDesc);
    RVX::RHITextureViewDesc lutViewDesc;
    lutViewDesc.dimension = RVX::RHITextureDimension::Texture2D;
    lutViewDesc.type = RVX::RHITextureViewType::ShaderResource;
    RVX::RHITextureViewRef brdfLUTView = device.CreateTextureView(
        brdfLUTTexture.Get(), lutViewDesc);
    ASSERT_TRUE(irradianceView);
    ASSERT_TRUE(prefilteredView);
    ASSERT_TRUE(brdfLUTView);

    resources.irradianceView = irradianceView.Get();
    resources.prefilteredEnvironmentView = prefilteredView.Get();
    resources.brdfLUTView = brdfLUTView.Get();
    result = cache.UpdateEnvironmentIBLFrameResources(resources);
    EXPECT_TRUE(result.textureIBLSamplingEnabled);
    EXPECT_EQ(result.fallbackReason, RVX::EnvironmentIBLFallbackReason::None);

    const FakeDescriptorSet* frameSet =
        static_cast<const FakeDescriptorSet*>(cache.GetFrameDescriptorSet());
    ASSERT_NE(frameSet, nullptr);
    const RVX::RHIDescriptorSetDesc bindingsDesc{
        nullptr, frameSet->GetBindings(), nullptr};
    ASSERT_EQ(
        FindDescriptorBinding(bindingsDesc, 10)->textureView,
        irradianceView.Get());
    ASSERT_EQ(
        FindDescriptorBinding(bindingsDesc, 11)->textureView,
        prefilteredView.Get());
    ASSERT_EQ(
        FindDescriptorBinding(bindingsDesc, 12)->textureView,
        brdfLUTView.Get());
    ASSERT_NE(FindDescriptorBinding(bindingsDesc, 13)->sampler, nullptr);

    const auto samplerIt = std::find_if(
        device.capturedSamplerDescs.begin(),
        device.capturedSamplerDescs.end(),
        [](const RVX::RHISamplerDesc& desc)
        {
            return desc.debugName != nullptr &&
                std::string(desc.debugName) ==
                    "EnvironmentIBLLinearClampSampler";
        });
    ASSERT_NE(samplerIt, device.capturedSamplerDescs.end());
    EXPECT_EQ(samplerIt->minFilter, RVX::RHIFilterMode::Linear);
    EXPECT_EQ(samplerIt->magFilter, RVX::RHIFilterMode::Linear);
    EXPECT_EQ(samplerIt->mipFilter, RVX::RHIFilterMode::Linear);
    EXPECT_EQ(samplerIt->addressU, RVX::RHIAddressMode::ClampToEdge);
    EXPECT_EQ(samplerIt->addressV, RVX::RHIAddressMode::ClampToEdge);
    EXPECT_EQ(samplerIt->addressW, RVX::RHIAddressMode::ClampToEdge);
    EXPECT_FALSE(samplerIt->anisotropyEnable);
}

TEST_F(PipelineCacheValidationFixture, FrameLightResourcesUseFallbacksAndSurviveShadowUpdates)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();

    RVX::FrameLightBindingResult fallbackResult = cache.UpdateFrameLightResources({});
    EXPECT_TRUE(fallbackResult.lightResourcesBound);
    EXPECT_EQ(fallbackResult.fallbackReason, RVX::FrameLightFallbackReason::MissingLightConstants);

    FakeDescriptorSet* frameSet =
        static_cast<FakeDescriptorSet*>(cache.GetFrameDescriptorSet());
    ASSERT_NE(frameSet, nullptr);
    const auto& fallbackBindings = frameSet->GetBindings();
    EXPECT_NE(FindDescriptorBinding({nullptr, fallbackBindings, nullptr}, 0), nullptr);
    EXPECT_NE(FindDescriptorBinding({nullptr, fallbackBindings, nullptr}, 1), nullptr);
    EXPECT_NE(FindDescriptorBinding({nullptr, fallbackBindings, nullptr}, 2), nullptr);
    EXPECT_NE(FindDescriptorBinding({nullptr, fallbackBindings, nullptr}, 3), nullptr);
    EXPECT_NE(FindDescriptorBinding({nullptr, fallbackBindings, nullptr}, 4), nullptr);
    EXPECT_NE(FindDescriptorBinding({nullptr, fallbackBindings, nullptr}, 5), nullptr);
    EXPECT_NE(FindDescriptorBinding({nullptr, fallbackBindings, nullptr}, 7), nullptr);
    EXPECT_NE(FindDescriptorBinding({nullptr, fallbackBindings, nullptr}, 8), nullptr);
    EXPECT_NE(FindDescriptorBinding({nullptr, fallbackBindings, nullptr}, 9), nullptr);

    RVX::RHIBufferDesc lightConstantsDesc;
    lightConstantsDesc.size =
        (sizeof(RVX::LightConstants) + 255u) & ~RVX::uint64{255u};
    lightConstantsDesc.usage = RVX::RHIBufferUsage::Constant;
    lightConstantsDesc.memoryType = RVX::RHIMemoryType::Upload;
    lightConstantsDesc.debugName = "TestLightConstantsBuffer";
    RVX::RHIBufferRef lightConstants = device.CreateBuffer(lightConstantsDesc);

    RVX::RHIBufferDesc pointLightsDesc;
    pointLightsDesc.size = sizeof(RVX::GPUPointLight);
    pointLightsDesc.usage = RVX::RHIBufferUsage::Structured | RVX::RHIBufferUsage::ShaderResource;
    pointLightsDesc.memoryType = RVX::RHIMemoryType::Upload;
    pointLightsDesc.stride = sizeof(RVX::GPUPointLight);
    pointLightsDesc.debugName = "TestPointLightsBuffer";
    RVX::RHIBufferRef pointLights = device.CreateBuffer(pointLightsDesc);

    RVX::RHIBufferDesc spotLightsDesc;
    spotLightsDesc.size = sizeof(RVX::GPUSpotLight);
    spotLightsDesc.usage = RVX::RHIBufferUsage::Structured | RVX::RHIBufferUsage::ShaderResource;
    spotLightsDesc.memoryType = RVX::RHIMemoryType::Upload;
    spotLightsDesc.stride = sizeof(RVX::GPUSpotLight);
    spotLightsDesc.debugName = "TestSpotLightsBuffer";
    RVX::RHIBufferRef spotLights = device.CreateBuffer(spotLightsDesc);

    RVX::RHIBufferDesc clusterConstantsDesc;
    clusterConstantsDesc.size = 256;
    clusterConstantsDesc.usage = RVX::RHIBufferUsage::Constant;
    clusterConstantsDesc.memoryType = RVX::RHIMemoryType::Upload;
    clusterConstantsDesc.debugName = "TestClusterConstantsBuffer";
    RVX::RHIBufferRef clusterConstants = device.CreateBuffer(clusterConstantsDesc);

    RVX::RHIBufferDesc clusterDataDesc;
    clusterDataDesc.size = sizeof(RVX::GPUCluster);
    clusterDataDesc.usage = RVX::RHIBufferUsage::Structured | RVX::RHIBufferUsage::ShaderResource;
    clusterDataDesc.memoryType = RVX::RHIMemoryType::Upload;
    clusterDataDesc.stride = sizeof(RVX::GPUCluster);
    clusterDataDesc.debugName = "TestClusterDataBuffer";
    RVX::RHIBufferRef clusterData = device.CreateBuffer(clusterDataDesc);

    RVX::RHIBufferDesc clusterLightIndexDesc;
    clusterLightIndexDesc.size = sizeof(RVX::LightIndex);
    clusterLightIndexDesc.usage = RVX::RHIBufferUsage::Structured | RVX::RHIBufferUsage::ShaderResource;
    clusterLightIndexDesc.memoryType = RVX::RHIMemoryType::Upload;
    clusterLightIndexDesc.stride = sizeof(RVX::LightIndex);
    clusterLightIndexDesc.debugName = "TestClusterLightIndexBuffer";
    RVX::RHIBufferRef clusterLightIndices = device.CreateBuffer(clusterLightIndexDesc);
    ASSERT_TRUE(lightConstants);
    ASSERT_TRUE(pointLights);
    ASSERT_TRUE(spotLights);
    ASSERT_TRUE(clusterConstants);
    ASSERT_TRUE(clusterData);
    ASSERT_TRUE(clusterLightIndices);

    RVX::FrameLightResources resources;
    resources.lightConstantsBuffer = lightConstants.Get();
    resources.pointLightsBuffer = pointLights.Get();
    resources.spotLightsBuffer = spotLights.Get();
    resources.clusterConstantsBuffer = clusterConstants.Get();
    resources.clusterBuffer = clusterData.Get();
    resources.clusterLightIndexBuffer = clusterLightIndices.Get();
    RVX::FrameLightBindingResult realResult = cache.UpdateFrameLightResources(resources);
    EXPECT_TRUE(realResult.lightResourcesBound);
    EXPECT_TRUE(realResult.clusteredLightResourcesBound);
    EXPECT_EQ(realResult.fallbackReason, RVX::FrameLightFallbackReason::None);
    EXPECT_EQ(realResult.clusteredFallbackReason, RVX::FrameClusteredLightFallbackReason::None);

    frameSet = static_cast<FakeDescriptorSet*>(cache.GetFrameDescriptorSet());
    ASSERT_NE(frameSet, nullptr);
    auto bindingsDesc = RVX::RHIDescriptorSetDesc{nullptr, frameSet->GetBindings(), nullptr};
    ASSERT_EQ(FindDescriptorBinding(bindingsDesc, 3)->buffer, lightConstants.Get());
    ASSERT_EQ(FindDescriptorBinding(bindingsDesc, 4)->buffer, pointLights.Get());
    ASSERT_EQ(FindDescriptorBinding(bindingsDesc, 5)->buffer, spotLights.Get());
    ASSERT_EQ(FindDescriptorBinding(bindingsDesc, 7)->buffer, clusterConstants.Get());
    ASSERT_EQ(FindDescriptorBinding(bindingsDesc, 8)->buffer, clusterData.Get());
    ASSERT_EQ(FindDescriptorBinding(bindingsDesc, 9)->buffer, clusterLightIndices.Get());

    RVX::DirectionalShadowFrameBindingResult shadowFallback = cache.UpdateDirectionalShadowFrameResources({});
    EXPECT_FALSE(shadowFallback.shadowSamplingEnabled);
    EXPECT_EQ(shadowFallback.fallbackReason, RVX::DirectionalShadowFallbackReason::DisabledNoDirectionalLight);

    frameSet = static_cast<FakeDescriptorSet*>(cache.GetFrameDescriptorSet());
    ASSERT_NE(frameSet, nullptr);
    bindingsDesc = RVX::RHIDescriptorSetDesc{nullptr, frameSet->GetBindings(), nullptr};
    ASSERT_EQ(FindDescriptorBinding(bindingsDesc, 3)->buffer, lightConstants.Get());
    ASSERT_EQ(FindDescriptorBinding(bindingsDesc, 4)->buffer, pointLights.Get());
    ASSERT_EQ(FindDescriptorBinding(bindingsDesc, 5)->buffer, spotLights.Get());
    ASSERT_EQ(FindDescriptorBinding(bindingsDesc, 7)->buffer, clusterConstants.Get());
    ASSERT_EQ(FindDescriptorBinding(bindingsDesc, 8)->buffer, clusterData.Get());
    ASSERT_EQ(FindDescriptorBinding(bindingsDesc, 9)->buffer, clusterLightIndices.Get());
}

TEST_F(PipelineCacheValidationFixture,
       LightingBindingSnapshotOwnsExplicitResourcesAndMatchesItsPlanIdentity)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();

    LightingBindingTestResources resources;
    ASSERT_TRUE(resources.Create(device, "LightingBindingSnapshotOwned"));

    constexpr RVX::uint64 kLightingPlanIdentity = 0x1A11CEu;
    const RVX::LightingBindingSnapshotRequest request =
        resources.MakeRequest(cache, kLightingPlanIdentity);
    ASSERT_TRUE(request.frozenLightResources.IsComplete());
    RVX::LightingBindingSnapshot snapshot;
    ASSERT_TRUE(cache.CreateLightingBindingSnapshot(
        MakeLightingBindingSnapshotView(),
        request,
        snapshot)) << cache.GetLastError();

    ASSERT_TRUE(snapshot.IsValid());
    EXPECT_TRUE(snapshot.MatchesLightingPlan(kLightingPlanIdentity));
    EXPECT_FALSE(snapshot.MatchesLightingPlan(kLightingPlanIdentity + 1u));
    EXPECT_FALSE(snapshot.MatchesLightingPlan(0));
    EXPECT_NE(snapshot.frameDescriptorSet.Get(), cache.GetFrameDescriptorSet());

    const FakeDescriptorSet* descriptorSet =
        static_cast<const FakeDescriptorSet*>(snapshot.frameDescriptorSet.Get());
    ASSERT_NE(descriptorSet, nullptr);
    const RVX::RHIDescriptorSetDesc descriptorSetDesc{
        nullptr, descriptorSet->GetBindings(), nullptr};
    const auto* viewBinding = FindDescriptorBinding(descriptorSetDesc, 0);
    ASSERT_NE(nullptr, viewBinding);
    EXPECT_EQ(snapshot.viewConstantBuffer.Get(), viewBinding->buffer);
    EXPECT_EQ(0u, snapshot.viewConstantOffset);
    EXPECT_EQ(snapshot.viewConstantOffset, viewBinding->offset);
    EXPECT_EQ(snapshot.viewConstantSize, viewBinding->range);
    EXPECT_EQ(snapshot.viewConstantBuffer->GetSize(), snapshot.viewConstantSize);
    ASSERT_EQ(FindDescriptorBinding(descriptorSetDesc, 3)->buffer,
              request.frozenLightResources.lightConstantsBuffer.Get());
    ASSERT_EQ(FindDescriptorBinding(descriptorSetDesc, 4)->buffer,
              request.frozenLightResources.pointLightsBuffer.Get());
    ASSERT_EQ(FindDescriptorBinding(descriptorSetDesc, 5)->buffer,
              request.frozenLightResources.spotLightsBuffer.Get());
    ASSERT_EQ(FindDescriptorBinding(descriptorSetDesc, 7)->buffer,
              request.frozenLightResources.clusterConstantsBuffer.Get());
    ASSERT_EQ(FindDescriptorBinding(descriptorSetDesc, 8)->buffer,
              request.frozenLightResources.clusterBuffer.Get());
    ASSERT_EQ(FindDescriptorBinding(descriptorSetDesc, 9)->buffer,
              request.frozenLightResources.clusterLightIndexBuffer.Get());
    ASSERT_EQ(FindDescriptorBinding(descriptorSetDesc, 1)->textureView,
              resources.directionalShadowView.Get());
    ASSERT_EQ(FindDescriptorBinding(descriptorSetDesc, 10)->textureView,
              resources.irradianceView.Get());
    ASSERT_EQ(FindDescriptorBinding(descriptorSetDesc, 11)->textureView,
              resources.prefilteredView.Get());
    ASSERT_EQ(FindDescriptorBinding(descriptorSetDesc, 12)->textureView,
              resources.brdfLUTView.Get());
    const RVX::RHIDescriptorBinding* const fallbackAmbientOcclusion =
        FindDescriptorBinding(
            descriptorSetDesc,
            RVX::PipelineCache::DefaultLitAmbientOcclusionBinding);
    ASSERT_NE(fallbackAmbientOcclusion, nullptr);
    ASSERT_NE(fallbackAmbientOcclusion->textureView, nullptr);
    EXPECT_EQ(fallbackAmbientOcclusion->textureView->GetFormat(),
              RVX::RHIFormat::R8_UNORM);
    EXPECT_NE(snapshot.ambientOcclusionFieldHash, 0u);
    const RVX::RHIDescriptorBinding* const fallbackVolumetricLighting =
        FindDescriptorBinding(
            descriptorSetDesc,
            RVX::PipelineCache::DefaultLitFroxelVolumetricLightingBinding);
    ASSERT_NE(fallbackVolumetricLighting, nullptr);
    ASSERT_NE(fallbackVolumetricLighting->textureView, nullptr);
    ASSERT_NE(fallbackVolumetricLighting->textureView->GetTexture(), nullptr);
    EXPECT_EQ(fallbackVolumetricLighting->textureView->GetFormat(),
              RVX::RHIFormat::RGBA16_FLOAT);
    EXPECT_EQ(fallbackVolumetricLighting->textureView->GetTexture()->GetDimension(),
              RVX::RHITextureDimension::Texture3D);
    EXPECT_EQ(snapshot.froxelVolumetricLightingPlanIdentity, 0u);

    RVX::RHIBuffer* const sourceLightConstants = resources.lightConstants.Get();
    RVX::RHIBuffer* const frozenLightConstants =
        request.frozenLightResources.lightConstantsBuffer.Get();
    RVX::RHITextureView* const directionalShadowView =
        resources.directionalShadowView.Get();
    RVX::RHITextureView* const irradianceView = resources.irradianceView.Get();
    resources.ReleaseExternalOwners();

    EXPECT_NE(frozenLightConstants, sourceLightConstants);
    EXPECT_EQ(snapshot.lightConstantsBuffer.Get(), frozenLightConstants);
    EXPECT_EQ(snapshot.directionalShadowView.Get(), directionalShadowView);
    EXPECT_EQ(snapshot.environmentIBLIrradianceView.Get(), irradianceView);
    EXPECT_EQ(FindDescriptorBinding(descriptorSetDesc, 3)->buffer, frozenLightConstants);
    EXPECT_EQ(FindDescriptorBinding(descriptorSetDesc, 1)->textureView, directionalShadowView);
    EXPECT_EQ(FindDescriptorBinding(descriptorSetDesc, 10)->textureView, irradianceView);
}

TEST_F(PipelineCacheValidationFixture,
       LightingBindingSnapshotOwnsExactOpaqueSceneColorPyramidAndRejectsPartialClaims)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()))
        << cache.GetLastError();

    LightingBindingTestResources resources;
    ASSERT_TRUE(resources.Create(device, "LightingBindingSnapshotPyramid"));

    RVX::RHITextureDesc pyramidDesc = RVX::RHITextureDesc::Texture2D(
        16, 8, RVX::RHIFormat::RGBA16_FLOAT,
        RVX::RHITextureUsage::ShaderResource);
    pyramidDesc.mipLevels = 5;
    pyramidDesc.debugName = "LightingBindingSnapshotOpaqueSceneColorPyramid";
    RVX::RHITextureRef pyramidTexture = device.CreateTexture(pyramidDesc);
    ASSERT_NE(pyramidTexture, nullptr);

    RVX::RHITextureViewDesc pyramidViewDesc;
    pyramidViewDesc.format = RVX::RHIFormat::RGBA16_FLOAT;
    pyramidViewDesc.dimension = RVX::RHITextureDimension::Texture2D;
    pyramidViewDesc.subresourceRange = RVX::RHISubresourceRange::All();
    pyramidViewDesc.type = RVX::RHITextureViewType::ShaderResource;
    pyramidViewDesc.debugName = "LightingBindingSnapshotOpaqueSceneColorPyramidSRV";
    RVX::RHITextureViewRef pyramidView =
        device.CreateTextureView(pyramidTexture.Get(), pyramidViewDesc);
    ASSERT_NE(pyramidView, nullptr);

    constexpr RVX::uint64 kLightingPlanIdentity = 0xC010A11u;
    RVX::LightingBindingSnapshotRequest request =
        resources.MakeRequest(cache, kLightingPlanIdentity);
    request.opaqueSceneColorPyramidView = pyramidView;
    request.opaqueSceneColorPyramidSampler =
        cache.GetEnvironmentIBLSamplerRef();
    request.opaqueSceneColorPyramidSourceExtent = {32, 16};
    request.opaqueSceneColorPyramidBaseExtent = {16, 8};
    request.opaqueSceneColorPyramidMipCount = 5;

    auto depthDesc = RVX::RHITextureDesc::Texture2D(
        16, 8, RVX::RHIFormat::R32_FLOAT,
        RVX::RHITextureUsage::ShaderResource);
    depthDesc.mipLevels = 5;
    depthDesc.debugName = "LightingBindingSnapshotTransmissionDepthPyramid";
    auto depthTexture = device.CreateTexture(depthDesc);
    ASSERT_NE(depthTexture, nullptr);
    RVX::RHITextureViewDesc depthViewDesc;
    depthViewDesc.format = RVX::RHIFormat::R32_FLOAT;
    depthViewDesc.dimension = RVX::RHITextureDimension::Texture2D;
    depthViewDesc.type = RVX::RHITextureViewType::ShaderResource;
    depthViewDesc.subresourceRange = RVX::RHISubresourceRange::All();
    depthViewDesc.subresourceRange.aspect = RVX::RHITextureAspect::Color;
    auto depthView = device.CreateTextureView(depthTexture.Get(), depthViewDesc);
    ASSERT_NE(depthView, nullptr);
    request.transmissionDepthPyramidView = depthView;

    RVX::LightingBindingSnapshot snapshot;
    ASSERT_TRUE(cache.CreateLightingBindingSnapshot(
        MakeLightingBindingSnapshotView(), request, snapshot))
        << cache.GetLastError();
    ASSERT_TRUE(snapshot.IsValid());
    EXPECT_EQ(snapshot.opaqueSceneColorPyramidView.Get(), pyramidView.Get());
    EXPECT_EQ(snapshot.opaqueSceneColorPyramidSampler.Get(),
              request.opaqueSceneColorPyramidSampler.Get());
    EXPECT_EQ(snapshot.opaqueSceneColorPyramidSourceExtent.width, 32u);
    EXPECT_EQ(snapshot.opaqueSceneColorPyramidSourceExtent.height, 16u);
    EXPECT_EQ(snapshot.opaqueSceneColorPyramidBaseExtent.width, 16u);
    EXPECT_EQ(snapshot.opaqueSceneColorPyramidBaseExtent.height, 8u);
    EXPECT_EQ(snapshot.opaqueSceneColorPyramidMipCount, 5u);
    EXPECT_EQ(snapshot.transmissionDepthPyramidView.Get(), depthView.Get());

    const FakeDescriptorSet* const descriptorSet =
        static_cast<const FakeDescriptorSet*>(snapshot.frameDescriptorSet.Get());
    ASSERT_NE(descriptorSet, nullptr);
    const RVX::RHIDescriptorSetDesc descriptorSetDesc{
        nullptr, descriptorSet->GetBindings(), nullptr};
    const RVX::RHIDescriptorBinding* const pyramidBinding =
        FindDescriptorBinding(
            descriptorSetDesc,
            RVX::PipelineCache::DefaultLitOpaqueSceneColorPyramidBinding);
    ASSERT_NE(pyramidBinding, nullptr);
    EXPECT_EQ(pyramidBinding->textureView, pyramidView.Get());
    const auto* depthBinding = FindDescriptorBinding(descriptorSetDesc,
        RVX::PipelineCache::DefaultLitTransmissionDepthPyramidBinding);
    ASSERT_NE(depthBinding, nullptr);
    EXPECT_EQ(depthBinding->textureView, depthView.Get());

    auto d32Desc = RVX::RHITextureDesc::DepthStencil(
        16, 8, RVX::RHIFormat::D32_FLOAT);
    d32Desc.usage = d32Desc.usage | RVX::RHITextureUsage::ShaderResource;
    auto d32Texture = device.CreateTexture(d32Desc);
    ASSERT_NE(d32Texture, nullptr);
    RVX::RHITextureViewDesc d32ViewDesc;
    d32ViewDesc.format = RVX::RHIFormat::D32_FLOAT;
    d32ViewDesc.dimension = RVX::RHITextureDimension::Texture2D;
    d32ViewDesc.type = RVX::RHITextureViewType::ShaderResource;
    d32ViewDesc.subresourceRange = RVX::RHISubresourceRange::All();
    d32ViewDesc.subresourceRange.aspect = RVX::RHITextureAspect::Depth;
    auto d32View = device.CreateTextureView(d32Texture.Get(), d32ViewDesc);
    ASSERT_NE(d32View, nullptr);
    request.transmissionDepthPyramidView = d32View;
    EXPECT_FALSE(cache.CreateLightingBindingSnapshot(MakeLightingBindingSnapshotView(), request, snapshot));
    EXPECT_NE(cache.GetLastError().find("R32 TransmissionDepthPyramid"),
              std::string::npos);
    EXPECT_EQ(snapshot.transmissionDepthPyramidView.Get(), depthView.Get());

    RVX::RHITextureViewDesc partialDepthViewDesc = depthViewDesc;
    partialDepthViewDesc.subresourceRange = RVX::RHISubresourceRange::Mip(0);
    partialDepthViewDesc.subresourceRange.aspect = RVX::RHITextureAspect::Color;
    auto partialDepthView =
        device.CreateTextureView(depthTexture.Get(), partialDepthViewDesc);
    ASSERT_NE(partialDepthView, nullptr);
    request.transmissionDepthPyramidView = partialDepthView;
    EXPECT_FALSE(cache.CreateLightingBindingSnapshot(MakeLightingBindingSnapshotView(), request, snapshot));
    EXPECT_NE(cache.GetLastError().find("all-mip"), std::string::npos);

    auto wrongExtentDesc = RVX::RHITextureDesc::Texture2D(
        15, 8, RVX::RHIFormat::R32_FLOAT,
        RVX::RHITextureUsage::ShaderResource);
    wrongExtentDesc.mipLevels = 5;
    auto wrongExtentTexture = device.CreateTexture(wrongExtentDesc);
    ASSERT_NE(wrongExtentTexture, nullptr);
    auto wrongExtentView =
        device.CreateTextureView(wrongExtentTexture.Get(), depthViewDesc);
    ASSERT_NE(wrongExtentView, nullptr);
    request.transmissionDepthPyramidView = wrongExtentView;
    EXPECT_FALSE(cache.CreateLightingBindingSnapshot(MakeLightingBindingSnapshotView(), request, snapshot));
    EXPECT_NE(cache.GetLastError().find("TransmissionDepthPyramid"),
              std::string::npos);

    request.transmissionDepthPyramidView = depthView;
    request.opaqueSceneColorPyramidSourceExtent = {0, 16};
    EXPECT_FALSE(cache.CreateLightingBindingSnapshot(MakeLightingBindingSnapshotView(), request, snapshot));
    request.opaqueSceneColorPyramidSourceExtent = {32, 16};

    const RVX::RHIDescriptorSet* const publishedDescriptorSet =
        snapshot.frameDescriptorSet.Get();
    const size_t descriptorSetCount = device.capturedDescriptorSetDescs.size();

    request.opaqueSceneColorPyramidSampler.Reset();
    EXPECT_FALSE(cache.CreateLightingBindingSnapshot(
        MakeLightingBindingSnapshotView(), request, snapshot));
    EXPECT_NE(cache.GetLastError().find("view and sampler together"),
              std::string::npos);
    EXPECT_EQ(snapshot.frameDescriptorSet.Get(), publishedDescriptorSet);
    EXPECT_EQ(device.capturedDescriptorSetDescs.size(), descriptorSetCount);

    request.opaqueSceneColorPyramidSampler =
        cache.GetEnvironmentIBLSamplerRef();
    request.opaqueSceneColorPyramidView.Reset();
    EXPECT_FALSE(cache.CreateLightingBindingSnapshot(
        MakeLightingBindingSnapshotView(), request, snapshot));
    EXPECT_NE(cache.GetLastError().find("view and sampler together"),
              std::string::npos);
    EXPECT_EQ(snapshot.frameDescriptorSet.Get(), publishedDescriptorSet);
    EXPECT_EQ(device.capturedDescriptorSetDescs.size(), descriptorSetCount);

    request.opaqueSceneColorPyramidView = pyramidView;
    request.opaqueSceneColorPyramidMipCount = 4;
    EXPECT_FALSE(cache.CreateLightingBindingSnapshot(
        MakeLightingBindingSnapshotView(), request, snapshot));
    EXPECT_NE(cache.GetLastError().find("exact all-mip"),
              std::string::npos);
    EXPECT_EQ(snapshot.frameDescriptorSet.Get(), publishedDescriptorSet);
    EXPECT_EQ(device.capturedDescriptorSetDescs.size(), descriptorSetCount);
}

TEST_F(PipelineCacheValidationFixture,
       LightingBindingSnapshotOwnsExactFroxelVolumeAndRejectsUnqualifiedClaims)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()))
        << cache.GetLastError();

    LightingBindingTestResources resources;
    ASSERT_TRUE(resources.Create(device, "LightingBindingSnapshotFroxel"));

    RVX::RHITextureDesc froxelDesc;
    froxelDesc.width = 8;
    froxelDesc.height = 6;
    froxelDesc.depth = 4;
    froxelDesc.format = RVX::RHIFormat::RGBA16_FLOAT;
    froxelDesc.usage = RVX::RHITextureUsage::ShaderResource;
    froxelDesc.dimension = RVX::RHITextureDimension::Texture3D;
    froxelDesc.debugName = "LightingBindingSnapshotFroxelVolume";
    RVX::RHITextureRef froxelTexture = device.CreateTexture(froxelDesc);
    ASSERT_NE(froxelTexture, nullptr);

    RVX::RHITextureViewDesc froxelViewDesc;
    froxelViewDesc.format = RVX::RHIFormat::RGBA16_FLOAT;
    froxelViewDesc.dimension = RVX::RHITextureDimension::Texture3D;
    froxelViewDesc.subresourceRange = RVX::RHISubresourceRange::All();
    froxelViewDesc.type = RVX::RHITextureViewType::ShaderResource;
    froxelViewDesc.debugName = "LightingBindingSnapshotFroxelVolumeSRV";
    RVX::RHITextureViewRef froxelView =
        device.CreateTextureView(froxelTexture.Get(), froxelViewDesc);
    ASSERT_NE(froxelView, nullptr);

    constexpr RVX::uint64 kLightingPlanIdentity = 0xF10A7u;
    constexpr RVX::uint64 kFroxelPlanIdentity = 0xF00F123u;
    RVX::LightingBindingSnapshotRequest request =
        resources.MakeRequest(cache, kLightingPlanIdentity);
    request.froxelVolumetricLightingView = froxelView;
    request.froxelVolumetricLightingPlanIdentity = kFroxelPlanIdentity;

    RVX::LightingBindingSnapshot snapshot;
    ASSERT_TRUE(cache.CreateLightingBindingSnapshot(
        MakeLightingBindingSnapshotView(), request, snapshot))
        << cache.GetLastError();
    ASSERT_TRUE(snapshot.IsValid());
    EXPECT_EQ(snapshot.froxelVolumetricLightingView.Get(), froxelView.Get());
    EXPECT_EQ(snapshot.froxelVolumetricLightingPlanIdentity,
              kFroxelPlanIdentity);

    const FakeDescriptorSet* const descriptorSet =
        static_cast<const FakeDescriptorSet*>(snapshot.frameDescriptorSet.Get());
    ASSERT_NE(descriptorSet, nullptr);
    const RVX::RHIDescriptorSetDesc descriptorSetDesc{
        nullptr, descriptorSet->GetBindings(), nullptr};
    const RVX::RHIDescriptorBinding* const froxelBinding =
        FindDescriptorBinding(
            descriptorSetDesc,
            RVX::PipelineCache::DefaultLitFroxelVolumetricLightingBinding);
    ASSERT_NE(froxelBinding, nullptr);
    EXPECT_EQ(froxelBinding->textureView, froxelView.Get());

    request.froxelVolumetricLightingPlanIdentity = 0;
    EXPECT_FALSE(cache.CreateLightingBindingSnapshot(
        MakeLightingBindingSnapshotView(), request, snapshot));
    EXPECT_NE(cache.GetLastError().find("non-zero plan identity"),
              std::string::npos);

    request.froxelVolumetricLightingView.Reset();
    request.froxelVolumetricLightingPlanIdentity = kFroxelPlanIdentity;
    EXPECT_FALSE(cache.CreateLightingBindingSnapshot(
        MakeLightingBindingSnapshotView(), request, snapshot));
    EXPECT_NE(cache.GetLastError().find("without its Texture3D view"),
              std::string::npos);
}

TEST_F(PipelineCacheValidationFixture,
       LightingBindingSnapshotRequiresExactR8AmbientOcclusionField)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()))
        << cache.GetLastError();

    LightingBindingTestResources resources;
    ASSERT_TRUE(resources.Create(device, "LightingBindingSnapshotGTAO"));

    RVX::RHITextureDesc visibilityDesc = RVX::RHITextureDesc::Texture2D(
        8, 8, RVX::RHIFormat::R8_UNORM,
        RVX::RHITextureUsage::ShaderResource);
    visibilityDesc.debugName = "LightingBindingSnapshotGTAOVisibility";
    RVX::RHITextureRef visibilityTexture = device.CreateTexture(visibilityDesc);
    ASSERT_NE(visibilityTexture, nullptr);
    RVX::RHITextureViewDesc visibilityViewDesc;
    visibilityViewDesc.format = RVX::RHIFormat::R8_UNORM;
    visibilityViewDesc.dimension = RVX::RHITextureDimension::Texture2D;
    visibilityViewDesc.subresourceRange = RVX::RHISubresourceRange::All();
    visibilityViewDesc.type = RVX::RHITextureViewType::ShaderResource;
    visibilityViewDesc.debugName = "LightingBindingSnapshotGTAOVisibilitySRV";
    RVX::RHITextureViewRef visibilityView =
        device.CreateTextureView(visibilityTexture.Get(), visibilityViewDesc);
    ASSERT_NE(visibilityView, nullptr);

    RVX::LightingBindingSnapshotRequest request =
        resources.MakeRequest(cache, 0xA011u);
    request.ambientOcclusionView = visibilityView;
    request.ambientOcclusionFieldHash = 0xA0110CC1u;

    RVX::LightingBindingSnapshot snapshot;
    ASSERT_TRUE(cache.CreateLightingBindingSnapshot(
        MakeLightingBindingSnapshotView(), request, snapshot))
        << cache.GetLastError();
    ASSERT_TRUE(snapshot.IsValid());
    EXPECT_EQ(snapshot.ambientOcclusionView.Get(), visibilityView.Get());
    EXPECT_EQ(snapshot.ambientOcclusionFieldHash,
              request.ambientOcclusionFieldHash);
    const FakeDescriptorSet* const descriptorSet =
        static_cast<const FakeDescriptorSet*>(snapshot.frameDescriptorSet.Get());
    ASSERT_NE(descriptorSet, nullptr);
    const RVX::RHIDescriptorSetDesc descriptorDesc{
        nullptr, descriptorSet->GetBindings(), nullptr};
    const RVX::RHIDescriptorBinding* const ambientOcclusionBinding =
        FindDescriptorBinding(
            descriptorDesc,
            RVX::PipelineCache::DefaultLitAmbientOcclusionBinding);
    ASSERT_NE(ambientOcclusionBinding, nullptr);
    EXPECT_EQ(ambientOcclusionBinding->textureView, visibilityView.Get());

    request.ambientOcclusionFieldHash = 0;
    EXPECT_FALSE(cache.CreateLightingBindingSnapshot(
        MakeLightingBindingSnapshotView(), request, snapshot));
    EXPECT_NE(cache.GetLastError().find("non-zero field hash"),
              std::string::npos);

    RVX::RHITextureDesc wrongFormatDesc = RVX::RHITextureDesc::Texture2D(
        8, 8, RVX::RHIFormat::RGBA8_UNORM,
        RVX::RHITextureUsage::ShaderResource);
    RVX::RHITextureRef wrongFormatTexture = device.CreateTexture(wrongFormatDesc);
    ASSERT_NE(wrongFormatTexture, nullptr);
    RVX::RHITextureViewDesc wrongFormatViewDesc;
    wrongFormatViewDesc.format = RVX::RHIFormat::RGBA8_UNORM;
    wrongFormatViewDesc.dimension = RVX::RHITextureDimension::Texture2D;
    wrongFormatViewDesc.subresourceRange = RVX::RHISubresourceRange::All();
    wrongFormatViewDesc.type = RVX::RHITextureViewType::ShaderResource;
    RVX::RHITextureViewRef wrongFormatView =
        device.CreateTextureView(wrongFormatTexture.Get(), wrongFormatViewDesc);
    ASSERT_NE(wrongFormatView, nullptr);
    request.ambientOcclusionView = wrongFormatView;
    request.ambientOcclusionFieldHash = 0xBADF00Du;
    EXPECT_FALSE(cache.CreateLightingBindingSnapshot(
        MakeLightingBindingSnapshotView(), request, snapshot));
    EXPECT_NE(cache.GetLastError().find("exact R8 GTAO visibility"),
              std::string::npos);
}

TEST_F(PipelineCacheValidationFixture,
       LightingBindingSnapshotRejectsInvalidIdentityAndIncompleteReadiness)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();

    LightingBindingTestResources resources;
    ASSERT_TRUE(resources.Create(device, "LightingBindingSnapshotRejected"));
    const RVX::ViewData view = MakeLightingBindingSnapshotView();
    RVX::LightingBindingSnapshot snapshot;
    const size_t descriptorSetsBeforeFailure = device.capturedDescriptorSetDescs.size();

    RVX::LightingBindingSnapshotRequest request = resources.MakeRequest(cache, 0);
    EXPECT_FALSE(cache.CreateLightingBindingSnapshot(view, request, snapshot));
    EXPECT_FALSE(snapshot.IsValid());
    EXPECT_NE(cache.GetLastError().find("non-zero"), std::string::npos);
    EXPECT_EQ(device.capturedDescriptorSetDescs.size(), descriptorSetsBeforeFailure);

    constexpr RVX::uint64 kPublishedLightingPlanIdentity = 0x1A11CEu;
    ASSERT_TRUE(cache.CreateLightingBindingSnapshot(
        view,
        resources.MakeRequest(cache, kPublishedLightingPlanIdentity),
        snapshot)) << cache.GetLastError();
    const RVX::RHIDescriptorSet* const publishedDescriptorSet =
        snapshot.frameDescriptorSet.Get();
    const size_t descriptorSetsAfterPublication =
        device.capturedDescriptorSetDescs.size();

    request = resources.MakeRequest(cache, 0x1A11CEu);
    request.frozenLightResources.clusterBuffer.Reset();
    EXPECT_FALSE(cache.CreateLightingBindingSnapshot(view, request, snapshot));
    EXPECT_TRUE(snapshot.IsValid());
    EXPECT_TRUE(snapshot.MatchesLightingPlan(kPublishedLightingPlanIdentity));
    EXPECT_EQ(snapshot.frameDescriptorSet.Get(), publishedDescriptorSet);
    EXPECT_NE(cache.GetLastError().find("complete frozen local and clustered-light"), std::string::npos);
    EXPECT_EQ(device.capturedDescriptorSetDescs.size(), descriptorSetsAfterPublication);

    request = resources.MakeRequest(cache, 0x1A11CEu);
    request.directionalShadow.enabled = false;
    EXPECT_FALSE(cache.CreateLightingBindingSnapshot(view, request, snapshot));
    EXPECT_TRUE(snapshot.IsValid());
    EXPECT_TRUE(snapshot.MatchesLightingPlan(kPublishedLightingPlanIdentity));
    EXPECT_EQ(snapshot.frameDescriptorSet.Get(), publishedDescriptorSet);
    EXPECT_NE(cache.GetLastError().find("directional-shadow readiness"), std::string::npos);
    EXPECT_EQ(device.capturedDescriptorSetDescs.size(), descriptorSetsAfterPublication);

    request = resources.MakeRequest(cache, 0x1A11CEu);
    request.environmentIBL.brdfLUTView = nullptr;
    EXPECT_FALSE(cache.CreateLightingBindingSnapshot(view, request, snapshot));
    EXPECT_TRUE(snapshot.IsValid());
    EXPECT_TRUE(snapshot.MatchesLightingPlan(kPublishedLightingPlanIdentity));
    EXPECT_EQ(snapshot.frameDescriptorSet.Get(), publishedDescriptorSet);
    EXPECT_NE(cache.GetLastError().find("complete texture-IBL views"), std::string::npos);
    EXPECT_EQ(device.capturedDescriptorSetDescs.size(), descriptorSetsAfterPublication);
}

TEST_F(PipelineCacheValidationFixture,
       LightingBindingSnapshotOwnsRequestedRayTracedShadowAndRejectsReadinessMismatch)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();

    LightingBindingTestResources resources;
    ASSERT_TRUE(resources.Create(device, "LightingBindingSnapshotRT"));

    RVX::ViewData view = MakeLightingBindingSnapshotView();
    view.rayTracedShadowEnabled = 1;
    RVX::LightingBindingSnapshotRequest request = resources.MakeRequest(cache, 0xA57u);
    request.rayTracedShadow.enabled = true;
    request.rayTracedShadow.shadowMaskView = resources.rayTracedShadowView.Get();

    RVX::LightingBindingSnapshot snapshot;
    ASSERT_TRUE(cache.CreateLightingBindingSnapshot(view, request, snapshot)) << cache.GetLastError();
    ASSERT_TRUE(snapshot.IsValid());
    EXPECT_TRUE(snapshot.rayTracedShadowEnabled);
    EXPECT_EQ(snapshot.rayTracedShadowMaskView.Get(), resources.rayTracedShadowView.Get());

    const FakeDescriptorSet* descriptorSet =
        static_cast<const FakeDescriptorSet*>(snapshot.frameDescriptorSet.Get());
    ASSERT_NE(descriptorSet, nullptr);
    const RVX::RHIDescriptorSetDesc descriptorSetDesc{
        nullptr, descriptorSet->GetBindings(), nullptr};
    ASSERT_EQ(FindDescriptorBinding(descriptorSetDesc, 6)->textureView,
              resources.rayTracedShadowView.Get());

    RVX::RHITextureView* const rayTracedShadowView = resources.rayTracedShadowView.Get();
    resources.rayTracedShadowView.Reset();
    resources.rayTracedShadowTexture.Reset();
    EXPECT_EQ(snapshot.rayTracedShadowMaskView.Get(), rayTracedShadowView);

    request.rayTracedShadow.enabled = false;
    EXPECT_FALSE(cache.CreateLightingBindingSnapshot(view, request, snapshot));
    EXPECT_TRUE(snapshot.IsValid());
    EXPECT_TRUE(snapshot.rayTracedShadowEnabled);
    EXPECT_NE(cache.GetLastError().find("ray-traced-shadow readiness"), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture,
       LightingFrameOwnerRejectsFailedUploadAndRecoversWithFreshGraphResources)
{
    using namespace RVX;
    FakeDevice device;
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();
    cache.SetReverseZ(false);
    LightManager lights;
    ClusteredLighting clusters;
    ClusteringConfig config;
    config.clusterCountX = config.clusterCountY = config.clusterCountZ = 2;
    ASSERT_TRUE(clusters.Initialize(&device, config)) << clusters.GetLastError();
    LightingFrameOwner owner;
    const LightingFrameRuntime runtime{&lights, &clusters, &cache};
    SceneLocalLightingStats local;
    SceneClusteredLightingStats clustered;
    ViewData view{};
    view.viewMatrix = Mat4(1.0f);
    view.nearPlane = 0.1f;
    view.farPlane = 20.0f;
    view.viewportWidth = 640;
    view.viewportHeight = 480;
    view.projectionMatrix = perspective(radians(60.0f), 4.0f / 3.0f, view.nearPlane, view.farPlane);
    view.inverseProjectionMatrix = inverse(view.projectionMatrix);
    view.textureIBLEnabled = 0;
    const RHITextureViewRef unused;
    const LightingEnvironmentViews environment{unused, unused, unused};
    std::string diagnostic;
    RenderGraph graph;
    for (uint64 sequence = 1; sequence <= 2; ++sequence)
    {
        LightingFramePlanRequest request;
        request.frameIdentity = {sequence, sequence + 10, 1, 1};
        request.viewIdentity = {1, sequence + 100};
        request.sceneLightStateHash = sequence + 1000;
        request.lightingConfigurationRevision = 1;
        request.qualityRevision = 1;
        request.pointLightCapacity = LightManager::MaxPointLights;
        request.spotLightCapacity = LightManager::MaxSpotLights;
        request.lightCandidates.push_back({
            .lightId = 3,
            .type = RenderLightType::Point,
            .position = {1.0f, 0.0f, -3.0f},
            .normalizedIntensity = 2.0f,
            .range = 5.0f,
        });
        auto result = LightingFramePlanBuilder{}.Build(request);
        ASSERT_TRUE(result.Succeeded()) << result.diagnostic;
        SceneRendererTestAccess::SetLightingPlan(owner, std::move(result.plan));
        ASSERT_TRUE(owner.PrepareLocalShadows(diagnostic)) << diagnostic;
        // The first attempt has no device. The next frame must upload everything.
        if (sequence == 2)
        {
            lights.Initialize(&device);
        }
        owner.UploadLighting(runtime, view, local, clustered, diagnostic);
        EXPECT_EQ(local.frameCount, sequence);
        EXPECT_EQ(clustered.frameCount, sequence);
        if (sequence == 1)
        {
            EXPECT_NE(diagnostic.find("LightManager GPU light upload failed"), std::string::npos);
            EXPECT_EQ(clustered.fallbackReason, diagnostic);
            EXPECT_FALSE(owner.GetLightingPlan());
            EXPECT_FALSE(clustered.frameBegun);
            EXPECT_FALSE(clustered.lightsAssigned);
            EXPECT_FALSE(clustered.gpuBuffersUploaded);
            EXPECT_FALSE(owner.FreezeLighting(runtime, graph, view, environment, diagnostic));
            EXPECT_FALSE(diagnostic.empty());
        }
    }
    ASSERT_TRUE(diagnostic.empty()) << diagnostic;
    ASSERT_TRUE(owner.GetLightingPlan());
    EXPECT_EQ(local.pointLightCount, 1u);
    EXPECT_TRUE(clustered.frameBegun);
    EXPECT_TRUE(clustered.lightsAssigned);
    ASSERT_TRUE(clustered.gpuBuffersUploaded);
    device.rejectCommitName = "FrozenFrameSpotLights";
    EXPECT_FALSE(owner.FreezeLighting(runtime, graph, view, environment, diagnostic));
    EXPECT_NE(diagnostic.find("LightingFramePlan freeze failed"), std::string::npos);
    device.rejectCommitName.clear();
    const auto snapshot = owner.FreezeLighting(runtime, graph, view, environment, diagnostic);
    ASSERT_TRUE(snapshot) << diagnostic;
    EXPECT_TRUE(diagnostic.empty());
    EXPECT_TRUE(snapshot->IsComplete());
    EXPECT_EQ(snapshot->lightingPlanIdentity, owner.GetLightingPlan()->GetIdentityHash());
    EXPECT_TRUE(snapshot->HasCurrentGraphResources(
        {&graph, graph.GetGraphIdentity(), graph.GetRecordingGeneration(), 2, 0, 1}));
    RenderGraph nextGraph;
    EXPECT_FALSE(snapshot->HasCurrentGraphResources(
        {&nextGraph, nextGraph.GetGraphIdentity(), nextGraph.GetRecordingGeneration(), 2, 0, 2}));
    const auto issued = clusters.GetCurrentUploadIdentity();
    ASSERT_NE(issued, 0u);
    ClusteredLighting other;
    ASSERT_TRUE(other.Initialize(&device, config));
    ClusteredLightingView alternate;
    alternate.viewMatrix = view.viewMatrix;
    alternate.projectionMatrix = view.projectionMatrix;
    alternate.inverseProjectionMatrix = view.inverseProjectionMatrix;
    alternate.nearPlane = view.nearPlane;
    alternate.farPlane = view.farPlane;
    alternate.screenWidth = view.viewportWidth;
    alternate.screenHeight = view.viewportHeight;
    ASSERT_TRUE(other.BeginFrame(alternate));
    ASSERT_TRUE(other.AssignLights(lights));
    ASSERT_TRUE(other.UploadFrameData());
    ASSERT_NE(other.GetCurrentUploadIdentity(), issued);
    const LightingFrameRuntime foreign{&lights, &other, &cache};
    EXPECT_FALSE(owner.FreezeLighting(foreign, nextGraph, view, environment, diagnostic));
    ASSERT_TRUE(clusters.UploadFrameData());
    EXPECT_NE(clusters.GetCurrentUploadIdentity(), issued);
    EXPECT_FALSE(owner.FreezeLighting(runtime, nextGraph, view, environment, diagnostic));
    owner.UploadLighting(runtime, view, local, clustered, diagnostic);
    ASSERT_TRUE(owner.FreezeLighting(runtime, nextGraph, view, environment, diagnostic)) << diagnostic;
    ASSERT_TRUE(owner.PrepareLocalShadows(diagnostic));
    EXPECT_FALSE(owner.FreezeLighting(runtime, nextGraph, view, environment, diagnostic));
}

TEST_F(PipelineCacheValidationFixture,
       FrozenClusterUploadUsesOnlyAssignedIndicesAndOwnsIndependentBytes)
{
    using namespace RVX;
    FakeDevice device;
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();
    LightingBindingTestResources resources;
    ASSERT_TRUE(resources.Create(device, "ClusterFreeze"));
    ClusteringConfig config;
    config.clusterCountX = config.clusterCountY = config.clusterCountZ = 2;
    ClusteredLighting clusters;
    ASSERT_TRUE(clusters.Initialize(&device, config)) << clusters.GetLastError();
    auto source = resources.GetSourceResources();
    source.clusterBuffer = clusters.GetClusterBuffer();
    source.clusterConstantsBuffer = clusters.GetClusterConstantsBuffer();
    source.clusterLightIndexBuffer = clusters.GetLightIndexBuffer();
    FrozenFrameLightResources frozen;
    EXPECT_FALSE(cache.FreezeFrameLightResources(source, frozen, &clusters));

    ClusteredLightingView view;
    view.viewMatrix = Mat4(1.0f);
    view.nearPlane = 0.1f;
    view.farPlane = 20.0f;
    view.screenWidth = 640;
    view.screenHeight = 480;
    view.projectionMatrix = perspective(radians(60.0f), 4.0f / 3.0f, view.nearPlane, view.farPlane);
    view.inverseProjectionMatrix = inverse(view.projectionMatrix);
    LightManager lights;
    lights.AddPointLight(Vec3(0.0f, 0.0f, -2.0f), Vec3(1.0f), 1.0f, 100.0f);
    ASSERT_TRUE(clusters.BeginFrame(view));
    ASSERT_TRUE(clusters.AssignLights(lights));
    ASSERT_TRUE(clusters.UploadFrameData());
    ClusteredLighting::UploadedData uploaded;
    ASSERT_TRUE(clusters.TryGetUploadedData(uploaded));
    ASSERT_FALSE(uploaded.indices.empty());
    ASSERT_TRUE(cache.FreezeFrameLightResources(source, frozen, &clusters)) << cache.GetLastError();
    ASSERT_NE(frozen.clusterLightIndexBuffer.Get(), source.clusterLightIndexBuffer);
    ASSERT_EQ(frozen.clusterLightIndexBuffer->GetSize(), uploaded.indices.size_bytes());
    EXPECT_LT(frozen.clusterLightIndexBuffer->GetSize(), source.clusterLightIndexBuffer->GetSize());
    const auto& frozenIndices = static_cast<const FakeBuffer*>(frozen.clusterLightIndexBuffer.Get())->GetStorage();
    EXPECT_EQ(std::memcmp(frozenIndices.data(), uploaded.indices.data(), frozenIndices.size()), 0);
    const auto frozenClusters = frozen.clusterBuffer;
    const auto& content = static_cast<const FakeBuffer*>(frozenClusters.Get())->GetStorage();
    ASSERT_EQ(content.size(), uploaded.clusters.size_bytes());
    EXPECT_EQ(std::memcmp(content.data(), uploaded.clusters.data(), content.size()), 0);
    const auto original = content;

    ASSERT_TRUE(clusters.BeginFrame(view));
    EXPECT_FALSE(clusters.TryGetUploadedData(uploaded));
    EXPECT_FALSE(cache.FreezeFrameLightResources(source, frozen, &clusters));
    EXPECT_EQ(frozen.clusterBuffer.Get(), frozenClusters.Get());
    LightManager empty;
    ASSERT_TRUE(clusters.AssignLights(empty));
    ASSERT_TRUE(clusters.UploadFrameData());
    auto wrong = source;
    wrong.clusterBuffer = resources.GetSourceResources().clusterBuffer;
    EXPECT_FALSE(cache.FreezeFrameLightResources(wrong, frozen, &clusters));
    for (const char* name : {"FrozenFrameSpotLights", "FrozenFrameClusterLightIndices"})
    {
        device.rejectCommitName = name;
        EXPECT_FALSE(cache.FreezeFrameLightResources(source, frozen, &clusters));
        EXPECT_EQ(frozen.clusterBuffer.Get(), frozenClusters.Get());
    }
    device.rejectCommitName.clear();
    ASSERT_TRUE(cache.FreezeFrameLightResources(source, frozen, &clusters)) << cache.GetLastError();
    EXPECT_EQ(content, original);
    EXPECT_EQ(frozen.clusterLightIndexBuffer->GetSize(), sizeof(LightIndex));
    const auto& sentinel = static_cast<const FakeBuffer*>(frozen.clusterLightIndexBuffer.Get())->GetStorage();
    EXPECT_TRUE(std::all_of(sentinel.begin(), sentinel.end(), [](uint8 byte) { return byte == 0; }));
}

TEST_F(PipelineCacheValidationFixture, FrozenClusterPagesPreserveIndicesAndClearPadding)
{
    using namespace RVX;
    FakeDevice device;
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();
    LightingBindingTestResources resources;
    ASSERT_TRUE(resources.Create(device, "ClusterPage"));
    ClusteringConfig config;
    config.clusterCountX = 16;
    config.clusterCountY = 9;
    config.clusterCountZ = 13;
    ClusteredLighting clusters;
    ASSERT_TRUE(clusters.Initialize(&device, config));
    ClusteredLightingView view;
    view.viewMatrix = Mat4(1.0f);
    view.nearPlane = 0.1f;
    view.farPlane = 20.0f;
    view.screenWidth = 640;
    view.screenHeight = 480;
    view.projectionMatrix = perspective(radians(60.0f), 4.0f / 3.0f, view.nearPlane, view.farPlane);
    view.inverseProjectionMatrix = inverse(view.projectionMatrix);
    LightManager lights;
    for (uint32 i = 0; i < 2; ++i)
        lights.AddPointLight(Vec3(0.0f, 0.0f, -2.0f), Vec3(1.0f), 1.0f, 100.0f);
    ASSERT_TRUE(clusters.BeginFrame(view));
    ASSERT_TRUE(clusters.AssignLights(lights));
    ASSERT_TRUE(clusters.UploadFrameData());
    ClusteredLighting::UploadedData uploaded;
    ASSERT_TRUE(clusters.TryGetUploadedData(uploaded));
    auto source = resources.GetSourceResources();
    source.clusterBuffer = clusters.GetClusterBuffer();
    source.clusterConstantsBuffer = clusters.GetClusterConstantsBuffer();
    source.clusterLightIndexBuffer = clusters.GetLightIndexBuffer();
    FrozenFrameLightResources frozen;
    ASSERT_TRUE(cache.FreezeFrameLightResources(source, frozen, &clusters));
    const auto& bytes = static_cast<const FakeBuffer*>(frozen.clusterLightIndexBuffer.Get())->GetStorage();
    const auto assigned = uploaded.indices.size_bytes();
    ASSERT_GT(assigned, 4096u);
    ASSERT_GT(bytes.size(), assigned);
    ASSERT_LT(bytes.size() - assigned, 4096u);
    EXPECT_EQ(bytes.size() % 4096u, 0u);
    EXPECT_LE(bytes.size(), source.clusterLightIndexBuffer->GetSize());
    EXPECT_EQ(std::memcmp(bytes.data(), uploaded.indices.data(), assigned), 0);
    EXPECT_TRUE(std::all_of(bytes.begin() + assigned, bytes.end(), [](uint8 value) { return value == 0; }));
}

TEST_F(PipelineCacheValidationFixture,
       FrozenFrameLightResourcesRejectNonUploadSourceWithoutPublishingPartialOutput)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();

    LightingBindingTestResources resources;
    ASSERT_TRUE(resources.Create(device, "FrozenFrameLightResources"));
    RVX::FrozenFrameLightResources frozen;
    ASSERT_TRUE(cache.FreezeFrameLightResources(
        resources.GetSourceResources(), frozen)) << cache.GetLastError();
    ASSERT_TRUE(frozen.IsComplete());
    RVX::RHIBuffer* const publishedPointLights = frozen.pointLightsBuffer.Get();

    RVX::RHIBufferDesc defaultMemoryDesc;
    defaultMemoryDesc.size = sizeof(RVX::GPUPointLight);
    defaultMemoryDesc.usage = RVX::RHIBufferUsage::Structured |
        RVX::RHIBufferUsage::ShaderResource;
    defaultMemoryDesc.memoryType = RVX::RHIMemoryType::Default;
    defaultMemoryDesc.stride = sizeof(RVX::GPUPointLight);
    defaultMemoryDesc.debugName = "FrozenFrameLightResourcesDefaultMemory";
    RVX::RHIBufferRef nonUploadPointLights = device.CreateBuffer(defaultMemoryDesc);
    ASSERT_TRUE(nonUploadPointLights);

    RVX::FrameLightResources invalidSource = resources.GetSourceResources();
    invalidSource.pointLightsBuffer = nonUploadPointLights.Get();
    EXPECT_FALSE(cache.FreezeFrameLightResources(invalidSource, frozen));
    EXPECT_TRUE(frozen.IsComplete());
    EXPECT_EQ(publishedPointLights, frozen.pointLightsBuffer.Get());
    EXPECT_NE(cache.GetLastError().find("upload"), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture,
       LightingBindingSnapshotIsNotPollutedByLaterMutableFrameUpdates)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();

    LightingBindingTestResources firstResources;
    ASSERT_TRUE(firstResources.Create(device, "LightingBindingSnapshotFirst"));
    constexpr RVX::uint64 kFirstLightingPlanIdentity = 0xF1A57u;
    const RVX::ViewData firstView = MakeLightingBindingSnapshotView();
    const RVX::LightingBindingSnapshotRequest firstRequest =
        firstResources.MakeRequest(cache, kFirstLightingPlanIdentity);
    ASSERT_TRUE(firstRequest.frozenLightResources.IsComplete());
    RVX::LightingBindingSnapshot firstSnapshot;
    ASSERT_TRUE(cache.CreateLightingBindingSnapshot(
        firstView,
        firstRequest,
        firstSnapshot)) << cache.GetLastError();
    const FakeBuffer* firstViewConstants =
        static_cast<const FakeBuffer*>(firstSnapshot.viewConstantBuffer.Get());
    ASSERT_NE(firstViewConstants, nullptr);
    const std::vector<RVX::uint8> firstViewConstantsBefore =
        firstViewConstants->GetStorage();

    RVX::RHIBuffer* const firstSourceLightConstants =
        firstResources.lightConstants.Get();
    RVX::RHIBuffer* const firstFrozenLightConstants =
        firstRequest.frozenLightResources.lightConstantsBuffer.Get();
    const FakeBuffer* const firstFrozenLightBuffer =
        static_cast<const FakeBuffer*>(firstFrozenLightConstants);
    ASSERT_NE(firstFrozenLightBuffer, nullptr);
    const std::vector<RVX::uint8> firstFrozenLightBytesBefore =
        firstFrozenLightBuffer->GetStorage();
    void* const mutableSourceBytes = firstSourceLightConstants->Map();
    ASSERT_NE(mutableSourceBytes, nullptr);
    std::memset(
        mutableSourceBytes, 0xA5,
        static_cast<size_t>(firstSourceLightConstants->GetSize()));
    firstSourceLightConstants->Unmap();
    RVX::RHITextureView* const firstShadowView = firstResources.directionalShadowView.Get();
    RVX::RHITextureView* const firstIrradianceView = firstResources.irradianceView.Get();

    LightingBindingTestResources laterResources;
    ASSERT_TRUE(laterResources.Create(device, "LightingBindingSnapshotLater"));
    const RVX::LightingBindingSnapshotRequest laterRequest =
        laterResources.MakeRequest(cache, 0x1A73Eu);
    ASSERT_TRUE(cache.UpdateFrameLightResources(laterResources.GetSourceResources()).lightResourcesBound);
    ASSERT_TRUE(
        cache.UpdateDirectionalShadowFrameResources(laterRequest.directionalShadow)
            .shadowSamplingEnabled);
    ASSERT_TRUE(
        cache.UpdateEnvironmentIBLFrameResources(laterRequest.environmentIBL)
            .textureIBLSamplingEnabled);
    RVX::ViewData laterView = firstView;
    laterView.directionalLightIntensity = 42.0f;
    cache.UpdateViewConstants(laterView);

    EXPECT_TRUE(firstSnapshot.IsValid());
    EXPECT_TRUE(firstSnapshot.MatchesLightingPlan(kFirstLightingPlanIdentity));
    EXPECT_NE(firstFrozenLightConstants, firstSourceLightConstants);
    EXPECT_EQ(firstSnapshot.lightConstantsBuffer.Get(), firstFrozenLightConstants);
    EXPECT_EQ(firstSnapshot.directionalShadowView.Get(), firstShadowView);
    EXPECT_EQ(firstSnapshot.environmentIBLIrradianceView.Get(), firstIrradianceView);
    EXPECT_EQ(firstViewConstants->GetStorage(), firstViewConstantsBefore);
    EXPECT_EQ(firstFrozenLightBuffer->GetStorage(), firstFrozenLightBytesBefore);

    const FakeDescriptorSet* firstDescriptorSet =
        static_cast<const FakeDescriptorSet*>(firstSnapshot.frameDescriptorSet.Get());
    ASSERT_NE(firstDescriptorSet, nullptr);
    const RVX::RHIDescriptorSetDesc firstDescriptorSetDesc{
        nullptr, firstDescriptorSet->GetBindings(), nullptr};
    EXPECT_EQ(FindDescriptorBinding(firstDescriptorSetDesc, 3)->buffer,
              firstFrozenLightConstants);
    EXPECT_EQ(FindDescriptorBinding(firstDescriptorSetDesc, 1)->textureView, firstShadowView);
    EXPECT_EQ(FindDescriptorBinding(firstDescriptorSetDesc, 10)->textureView, firstIrradianceView);

    const FakeDescriptorSet* currentFrameDescriptorSet =
        static_cast<const FakeDescriptorSet*>(cache.GetFrameDescriptorSet());
    ASSERT_NE(currentFrameDescriptorSet, nullptr);
    const RVX::RHIDescriptorSetDesc currentFrameDescriptorSetDesc{
        nullptr, currentFrameDescriptorSet->GetBindings(), nullptr};
    EXPECT_EQ(
        FindDescriptorBinding(currentFrameDescriptorSetDesc, 3)->buffer,
        laterResources.lightConstants.Get());
    EXPECT_EQ(
        FindDescriptorBinding(currentFrameDescriptorSetDesc, 1)->textureView,
        laterResources.directionalShadowView.Get());
    EXPECT_EQ(
        FindDescriptorBinding(currentFrameDescriptorSetDesc, 10)->textureView,
        laterResources.irradianceView.Get());
}

TEST_F(PipelineCacheValidationFixture, UpdateViewConstantsSanitizesInvalidLightingControls)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();

    RVX::ViewData view;
    view.directionalLightDirection = RVX::Vec3(0.0f, 0.0f, 0.0f);
    view.cameraForward = RVX::Vec3(0.0f, 0.0f, 0.0f);
    view.directionalLightIntensity = -3.0f;
    view.directionalLightColor = RVX::Vec3(0.25f, -1.0f, 2.0f);
    view.ambientFloorIntensity = -1.0f;
    cache.UpdateViewConstants(view);

    const FakeBuffer* viewBuffer = FindLatestViewConstantBuffer(device);
    ASSERT_NE(viewBuffer, nullptr);

    RVX::ViewConstants uploaded{};
    std::memcpy(&uploaded, viewBuffer->GetStorage().data(), sizeof(uploaded));
    EXPECT_NEAR(uploaded.lightDirection.x, 0.505076f, 0.00001f);
    EXPECT_NEAR(uploaded.lightDirection.y, -0.808122f, 0.00001f);
    EXPECT_NEAR(uploaded.lightDirection.z, 0.303046f, 0.00001f);
    EXPECT_FLOAT_EQ(uploaded.directionalLightIntensity, 0.0f);
    EXPECT_FLOAT_EQ(uploaded.directionalLightColor.x, 0.25f);
    EXPECT_FLOAT_EQ(uploaded.directionalLightColor.y, 0.0f);
    EXPECT_FLOAT_EQ(uploaded.directionalLightColor.z, 2.0f);
    EXPECT_FLOAT_EQ(uploaded.cameraForwardAndShadowCascadeCount.x, 0.0f);
    EXPECT_FLOAT_EQ(uploaded.cameraForwardAndShadowCascadeCount.y, 0.0f);
    EXPECT_FLOAT_EQ(uploaded.cameraForwardAndShadowCascadeCount.z, -1.0f);
    EXPECT_FLOAT_EQ(uploaded.iblTextureParams.w, 0.0f);

    view.directionalShadowEnabled = 1;
    view.directionalShadowDepthBias = -0.25f;
    view.directionalShadowStrength = 5.0f;
    view.directionalShadowInvMapSize = 1.0f / 256.0f;
    view.directionalShadowFilterRadiusTexels = -2.0f;
    view.directionalShadowNormalBias = -3.0f;
    view.rayTracedShadowEnabled = 1;
    view.rayTracedShadowFilterRadiusPixels = 8.0f;
    view.rayTracedShadowMode = RVX::RayTracedShadowMode::ReplaceRaster;
    view.directionalShadowCascadeFadeDistances = RVX::Vec4(-1.0f, -2.0f, -3.0f, -4.0f);
    cache.UpdateViewConstants(view);
    viewBuffer = FindLatestViewConstantBuffer(device);
    ASSERT_NE(viewBuffer, nullptr);
    std::memcpy(&uploaded, viewBuffer->GetStorage().data(), sizeof(uploaded));
    EXPECT_FLOAT_EQ(uploaded.directionalShadowParams.x, 1.0f);
    EXPECT_FLOAT_EQ(uploaded.directionalShadowParams.y, 0.0f);
    EXPECT_FLOAT_EQ(uploaded.directionalShadowParams.z, 1.0f);
    EXPECT_FLOAT_EQ(uploaded.directionalShadowParams.w, 0.0f);
    EXPECT_FLOAT_EQ(uploaded.directionalShadowReceiverParams.x, 0.0f);
    EXPECT_FLOAT_EQ(uploaded.directionalShadowCascadeFadeDistances.x, 0.0f);
    EXPECT_FLOAT_EQ(uploaded.directionalShadowCascadeFadeDistances.y, 0.0f);
    EXPECT_FLOAT_EQ(uploaded.rayTracedShadowParams.x, 1.0f);
    EXPECT_FLOAT_EQ(uploaded.rayTracedShadowParams.y, 3.0f);
    EXPECT_FLOAT_EQ(uploaded.rayTracedShadowParams.z, 1.0f);

    view.directionalLightDirection = RVX::Vec3(std::numeric_limits<float>::quiet_NaN(), 0.0f, 0.0f);
    view.cameraForward = RVX::Vec3(std::numeric_limits<float>::quiet_NaN(), 0.0f, 0.0f);
    view.directionalLightIntensity = std::numeric_limits<float>::infinity();
    view.directionalLightColor = RVX::Vec3(0.5f, std::numeric_limits<float>::quiet_NaN(), 0.75f);
    view.ambientFloorIntensity = std::numeric_limits<float>::quiet_NaN();
    view.directionalShadowDepthBias = std::numeric_limits<float>::quiet_NaN();
    view.directionalShadowStrength = std::numeric_limits<float>::quiet_NaN();
    view.directionalShadowInvMapSize = std::numeric_limits<float>::quiet_NaN();
    view.directionalShadowFilterRadiusTexels = std::numeric_limits<float>::infinity();
    view.directionalShadowNormalBias = std::numeric_limits<float>::quiet_NaN();
    view.rayTracedShadowFilterRadiusPixels = std::numeric_limits<float>::quiet_NaN();
    view.rayTracedShadowMode = RVX::RayTracedShadowMode::ComplementRaster;
    view.directionalShadowCascadeFadeDistances = RVX::Vec4(
        std::numeric_limits<float>::quiet_NaN(),
        std::numeric_limits<float>::infinity(),
        -1.0f,
        3.0f);
    cache.UpdateViewConstants(view);
    viewBuffer = FindLatestViewConstantBuffer(device);
    ASSERT_NE(viewBuffer, nullptr);
    std::memcpy(&uploaded, viewBuffer->GetStorage().data(), sizeof(uploaded));
    EXPECT_NEAR(uploaded.lightDirection.x, 0.505076f, 0.00001f);
    EXPECT_NEAR(uploaded.lightDirection.y, -0.808122f, 0.00001f);
    EXPECT_NEAR(uploaded.lightDirection.z, 0.303046f, 0.00001f);
    EXPECT_FLOAT_EQ(uploaded.directionalLightIntensity, 4.0f);
    EXPECT_FLOAT_EQ(uploaded.directionalLightColor.x, 1.0f);
    EXPECT_FLOAT_EQ(uploaded.directionalLightColor.y, 1.0f);
    EXPECT_FLOAT_EQ(uploaded.directionalLightColor.z, 1.0f);
    EXPECT_FLOAT_EQ(uploaded.cameraForwardAndShadowCascadeCount.x, 0.0f);
    EXPECT_FLOAT_EQ(uploaded.cameraForwardAndShadowCascadeCount.y, 0.0f);
    EXPECT_FLOAT_EQ(uploaded.cameraForwardAndShadowCascadeCount.z, -1.0f);
    EXPECT_FLOAT_EQ(uploaded.iblTextureParams.w, 0.08f);
    EXPECT_FLOAT_EQ(uploaded.directionalShadowParams.y, 0.005f);
    EXPECT_FLOAT_EQ(uploaded.directionalShadowParams.z, 1.0f);
    EXPECT_FLOAT_EQ(uploaded.directionalShadowParams.w, 0.0f);
    EXPECT_FLOAT_EQ(uploaded.directionalShadowReceiverParams.x, 0.02f);
    EXPECT_FLOAT_EQ(uploaded.directionalShadowCascadeFadeDistances.x, 0.0f);
    EXPECT_FLOAT_EQ(uploaded.directionalShadowCascadeFadeDistances.y, 0.0f);
    EXPECT_FLOAT_EQ(uploaded.directionalShadowCascadeFadeDistances.z, 0.0f);
    EXPECT_FLOAT_EQ(uploaded.directionalShadowCascadeFadeDistances.w, 3.0f);
    EXPECT_FLOAT_EQ(uploaded.rayTracedShadowParams.y, 1.0f);
    EXPECT_FLOAT_EQ(uploaded.rayTracedShadowParams.z, 0.0f);
}

TEST_F(PipelineCacheValidationFixture, LightManagerTracksRequestedLocalShadowsSeparatelyFromBuffers)
{
    RVX::RenderScene scene;

    RVX::RenderLight point;
    point.type = RVX::RenderLight::Type::Point;
    point.intensityUnit = RVX::RenderLightIntensityUnit::Candela;
    point.canonicalIntensityUnit = RVX::RenderLightIntensityUnit::Candela;
    point.castsShadow = true;
    ASSERT_TRUE(scene.AddLight(point));

    RVX::RenderLight spot;
    spot.type = RVX::RenderLight::Type::Spot;
    spot.intensityUnit = RVX::RenderLightIntensityUnit::Candela;
    spot.canonicalIntensityUnit = RVX::RenderLightIntensityUnit::Candela;
    spot.castsShadow = true;
    ASSERT_TRUE(scene.AddLight(spot));

    RVX::RenderLight unshadowedPoint;
    unshadowedPoint.type = RVX::RenderLight::Type::Point;
    unshadowedPoint.intensityUnit = RVX::RenderLightIntensityUnit::Candela;
    unshadowedPoint.canonicalIntensityUnit = RVX::RenderLightIntensityUnit::Candela;
    unshadowedPoint.castsShadow = false;
    ASSERT_TRUE(scene.AddLight(unshadowedPoint));

    RVX::LightManager lights;
    lights.CollectLights(scene);

    EXPECT_EQ(lights.GetPointLightCount(), 2u);
    EXPECT_EQ(lights.GetSpotLightCount(), 1u);
    EXPECT_EQ(lights.GetPointShadowRequestCount(), 1u);
    EXPECT_EQ(lights.GetSpotShadowRequestCount(), 1u);
    EXPECT_EQ(lights.GetLocalShadowRequestCount(), 2u);

    lights.Clear();
    EXPECT_EQ(lights.GetLocalShadowRequestCount(), 0u);
}

TEST_F(PipelineCacheValidationFixture,
       LightManagerReportsSameFrameLocalLightAdmissionAndOverflow)
{
    RVX::LightManager lights;
    for (RVX::uint32 i = 0; i < RVX::LightManager::MaxPointLights + 2; ++i)
    {
        lights.AddPointLight({}, {}, 1.0f, 10.0f);
    }
    for (RVX::uint32 i = 0; i < RVX::LightManager::MaxSpotLights + 3; ++i)
    {
        lights.AddSpotLight({}, {0.0f, -1.0f, 0.0f}, {},
                            1.0f, 10.0f, 0.1f, 0.2f);
    }

    EXPECT_EQ(RVX::LightManager::MaxPointLights + 2,
              lights.GetPointLightRequestedCount());
    EXPECT_EQ(RVX::LightManager::MaxPointLights,
              lights.GetPointLightAdmittedCount());
    EXPECT_EQ(RVX::LightManager::MaxPointLights,
              lights.GetPointLightCapacity());
    EXPECT_EQ(2u, lights.GetPointLightOverflowCount());
    EXPECT_EQ(RVX::LightManager::MaxSpotLights + 3,
              lights.GetSpotLightRequestedCount());
    EXPECT_EQ(RVX::LightManager::MaxSpotLights,
              lights.GetSpotLightAdmittedCount());
    EXPECT_EQ(RVX::LightManager::MaxSpotLights,
              lights.GetSpotLightCapacity());
    EXPECT_EQ(3u, lights.GetSpotLightOverflowCount());

    lights.Clear();
    EXPECT_EQ(0u, lights.GetPointLightRequestedCount());
    EXPECT_EQ(0u, lights.GetPointLightAdmittedCount());
    EXPECT_EQ(0u, lights.GetPointLightOverflowCount());
    EXPECT_EQ(0u, lights.GetSpotLightRequestedCount());
    EXPECT_EQ(0u, lights.GetSpotLightAdmittedCount());
    EXPECT_EQ(0u, lights.GetSpotLightOverflowCount());
}

TEST_F(PipelineCacheValidationFixture, RayTracingResourceBindingsMatchBetweenCppAndHlsl)
{
    const fs::path shaderDir = FindShaderDirectory();
    ASSERT_FALSE(shaderDir.empty()) << "Source/Runtime/Render/Shaders directory not found";

    const fs::path renderRoot = shaderDir.parent_path();
    const std::string cppBindings =
        ReadTextFile(renderRoot / "Include" / "Render" / "RayTracing" / "RayTracingResourceBindings.h");
    const std::string hlslBindings = ReadTextFile(shaderDir / "RayTracing" / "RayTracingResourceBindings.hlsli");

    EXPECT_NE(cppBindings.find("namespace RayTracingResourceBindings"), std::string::npos);
    EXPECT_NE(hlslBindings.find("RVX_RAY_TRACING_RESOURCE_BINDINGS_HLSLI"), std::string::npos);

    struct BindingExpectation
    {
        const char* cppName;
        const char* hlslName;
    };

    const BindingExpectation bindingExpectations[] = {
        {"RVX_RT_SHADOW_TLAS_BINDING", "RVX_RT_SHADOW_TLAS_REGISTER"},
        {"RVX_RT_SHADOW_OUTPUT_MASK_BINDING", "RVX_RT_SHADOW_OUTPUT_MASK_REGISTER"},
        {"RVX_RT_SHADOW_SCENE_DEPTH_BINDING", "RVX_RT_SHADOW_SCENE_DEPTH_REGISTER"},
        {"RVX_RT_SHADOW_CONSTANTS_BINDING", "RVX_RT_SHADOW_CONSTANTS_REGISTER"},
        {"RVX_RT_SHADOW_PREVIOUS_MASK_BINDING", "RVX_RT_SHADOW_PREVIOUS_MASK_REGISTER"},
        {"RVX_RT_SHADOW_PREVIOUS_DEPTH_BINDING", "RVX_RT_SHADOW_PREVIOUS_DEPTH_REGISTER"},
        {"RVX_RT_SHADOW_OUTPUT_DEPTH_BINDING", "RVX_RT_SHADOW_OUTPUT_DEPTH_REGISTER"},
        {"RVX_RT_SHADOW_PREVIOUS_NORMAL_BINDING", "RVX_RT_SHADOW_PREVIOUS_NORMAL_REGISTER"},
        {"RVX_RT_SHADOW_OUTPUT_NORMAL_BINDING", "RVX_RT_SHADOW_OUTPUT_NORMAL_REGISTER"},
        {"RVX_RT_SHADOW_ALPHA_METADATA_BINDING", "RVX_RT_SHADOW_ALPHA_METADATA_REGISTER"},
        {"RVX_RT_SHADOW_ALPHA_TEXTURES_BINDING", "RVX_RT_SHADOW_ALPHA_TEXTURES_REGISTER"},
        {"RVX_RT_SHADOW_ALPHA_INDEX_BUFFERS_BINDING", "RVX_RT_SHADOW_ALPHA_INDEX_BUFFERS_REGISTER"},
        {"RVX_RT_SHADOW_ALPHA_UV_BUFFERS_BINDING", "RVX_RT_SHADOW_ALPHA_UV_BUFFERS_REGISTER"},
        {"RVX_RT_SHADOW_MATERIAL_METADATA_BINDING", "RVX_RT_SHADOW_MATERIAL_METADATA_REGISTER"},
        {"RVX_RT_SHADOW_MATERIAL_TEXTURES_BINDING", "RVX_RT_SHADOW_MATERIAL_TEXTURES_REGISTER"},
        {"RVX_RT_SHADOW_SCENE_VELOCITY_BINDING", "RVX_RT_SHADOW_SCENE_VELOCITY_REGISTER"},
        {"RVX_RT_REFLECTION_TLAS_BINDING", "RVX_RT_REFLECTION_TLAS_REGISTER"},
        {"RVX_RT_REFLECTION_OUTPUT_BINDING", "RVX_RT_REFLECTION_OUTPUT_REGISTER"},
        {"RVX_RT_REFLECTION_SCENE_COLOR_BINDING", "RVX_RT_REFLECTION_SCENE_COLOR_REGISTER"},
        {"RVX_RT_REFLECTION_SCENE_DEPTH_BINDING", "RVX_RT_REFLECTION_SCENE_DEPTH_REGISTER"},
        {"RVX_RT_REFLECTION_CONSTANTS_BINDING", "RVX_RT_REFLECTION_CONSTANTS_REGISTER"},
        {"RVX_RT_REFLECTION_MATERIAL_METADATA_BINDING", "RVX_RT_REFLECTION_MATERIAL_METADATA_REGISTER"},
        {"RVX_RT_REFLECTION_MATERIAL_TEXTURES_BINDING", "RVX_RT_REFLECTION_MATERIAL_TEXTURES_REGISTER"},
        {"RVX_RT_REFLECTION_PREVIOUS_HISTORY_BINDING", "RVX_RT_REFLECTION_PREVIOUS_HISTORY_REGISTER"},
        {"RVX_RT_REFLECTION_PREVIOUS_DEPTH_BINDING", "RVX_RT_REFLECTION_PREVIOUS_DEPTH_REGISTER"},
        {"RVX_RT_REFLECTION_OUTPUT_DEPTH_BINDING", "RVX_RT_REFLECTION_OUTPUT_DEPTH_REGISTER"},
        {"RVX_RT_REFLECTION_PREVIOUS_NORMAL_BINDING", "RVX_RT_REFLECTION_PREVIOUS_NORMAL_REGISTER"},
        {"RVX_RT_REFLECTION_OUTPUT_NORMAL_BINDING", "RVX_RT_REFLECTION_OUTPUT_NORMAL_REGISTER"},
        {"RVX_RT_REFLECTION_GEOMETRY_METADATA_BINDING", "RVX_RT_REFLECTION_GEOMETRY_METADATA_REGISTER"},
        {"RVX_RT_REFLECTION_INDEX_BUFFERS_BINDING", "RVX_RT_REFLECTION_INDEX_BUFFERS_REGISTER"},
        {"RVX_RT_REFLECTION_UV_BUFFERS_BINDING", "RVX_RT_REFLECTION_UV_BUFFERS_REGISTER"},
        {"RVX_RT_REFLECTION_NORMAL_BUFFERS_BINDING", "RVX_RT_REFLECTION_NORMAL_BUFFERS_REGISTER"},
        {"RVX_RT_REFLECTION_TANGENT_BUFFERS_BINDING", "RVX_RT_REFLECTION_TANGENT_BUFFERS_REGISTER"},
        {"RVX_RT_REFLECTION_SCENE_VELOCITY_BINDING", "RVX_RT_REFLECTION_SCENE_VELOCITY_REGISTER"},
        {"RVX_RT_REFLECTION_EXPOSURE_STATE_BINDING", "RVX_RT_REFLECTION_EXPOSURE_STATE_REGISTER"},
    };

    for (const BindingExpectation& expectation : bindingExpectations)
    {
        uint32_t cppBinding = 0;
        uint32_t hlslBinding = 0;
        ASSERT_TRUE(TryReadCppBindingConstant(cppBindings, expectation.cppName, cppBinding)) << expectation.cppName;
        ASSERT_TRUE(TryReadHLSLRegisterDefine(hlslBindings, expectation.hlslName, hlslBinding)) << expectation.hlslName;
        EXPECT_EQ(cppBinding, hlslBinding) << expectation.cppName << " vs " << expectation.hlslName;
    }

    const char* capacityExpectations[] = {
        "RVX_RT_SHADOW_MAX_MATERIAL_TEXTURES",      "RVX_RT_SHADOW_MAX_ALPHA_TEXTURES",
        "RVX_RT_SHADOW_MAX_ALPHA_GEOMETRY_BUFFERS", "RVX_RT_REFLECTION_MAX_MATERIAL_TEXTURES",
        "RVX_RT_REFLECTION_MAX_GEOMETRY_BUFFERS",
    };

    for (const char* capacityName : capacityExpectations)
    {
        uint32_t cppCapacity = 0;
        uint32_t hlslCapacity = 0;
        ASSERT_TRUE(TryReadCppBindingConstant(cppBindings, capacityName, cppCapacity)) << capacityName;
        ASSERT_TRUE(TryReadHLSLUintDefine(hlslBindings, capacityName, hlslCapacity)) << capacityName;
        EXPECT_EQ(cppCapacity, hlslCapacity) << capacityName;
    }
}

TEST_F(PipelineCacheValidationFixture, RayTracingSceneMetadataConstantsMatchBetweenCppAndHlsl)
{
    const fs::path shaderDir = FindShaderDirectory();
    ASSERT_FALSE(shaderDir.empty()) << "Source/Runtime/Render/Shaders directory not found";

    const fs::path renderRoot = shaderDir.parent_path();
    const std::string sceneHeader =
        ReadTextFile(renderRoot / "Include" / "Render" / "RayTracing" / "RayTracingScene.h");
    const std::string sceneManagerHeader =
        ReadTextFile(renderRoot / "Include" / "Render" / "RayTracing" / "RayTracingSceneManager.h");
    const std::string sceneSource = ReadTextFile(renderRoot / "Private" / "RayTracing" / "RayTracingScene.cpp");
    const std::string hlslMetadata = ReadTextFile(shaderDir / "RayTracing" / "RayTracingSceneMetadata.hlsli");

    enum class CppConstantSource
    {
        SceneHeader,
        SceneManagerHeader,
        SceneSource
    };

    struct MetadataConstantExpectation
    {
        const char* cppName;
        const char* hlslName;
        CppConstantSource cppSource;
        bool cppEnumValue;
    };

    const MetadataConstantExpectation expectations[] = {
        {"AlphaTest", "RT_MATERIAL_ALPHA_TEST", CppConstantSource::SceneHeader, true},
        {"Transparent", "RT_MATERIAL_TRANSPARENT", CppConstantSource::SceneHeader, true},
        {"DoubleSided", "RT_MATERIAL_DOUBLE_SIDED", CppConstantSource::SceneHeader, true},
        {"HasBaseColorTexture", "RT_MATERIAL_HAS_BASE_COLOR_TEXTURE", CppConstantSource::SceneHeader, true},
        {"HasMetallicRoughnessTexture", "RT_MATERIAL_HAS_METALLIC_ROUGHNESS_TEXTURE", CppConstantSource::SceneHeader,
         true},
        {"HasNormalTexture", "RT_MATERIAL_HAS_NORMAL_TEXTURE", CppConstantSource::SceneHeader, true},
        {"HasEmissiveTexture", "RT_MATERIAL_HAS_EMISSIVE_TEXTURE", CppConstantSource::SceneHeader, true},
        {"Unlit", "RT_MATERIAL_UNLIT", CppConstantSource::SceneHeader, true},
        {"ShadowCaster", "RT_MATERIAL_SHADOW_CASTER", CppConstantSource::SceneHeader, true},
        {"AlphaTestEnabled", "RT_ALPHA_TEST_ENABLED", CppConstantSource::SceneManagerHeader, true},
        {"HasBaseColorTexture", "RT_ALPHA_HAS_BASE_COLOR_TEXTURE", CppConstantSource::SceneManagerHeader, true},
        {"HasResolvedBaseColorTexture", "RT_ALPHA_HAS_RESOLVED_BASE_COLOR_TEXTURE",
         CppConstantSource::SceneManagerHeader, true},
        {"HasUVBuffer", "RT_ALPHA_HAS_UV_BUFFER", CppConstantSource::SceneManagerHeader, true},
        {"HasIndexBuffer", "RT_ALPHA_HAS_INDEX_BUFFER", CppConstantSource::SceneManagerHeader, true},
        {"IndexFormatUInt32", "RT_ALPHA_INDEX_FORMAT_UINT32", CppConstantSource::SceneManagerHeader, true},
        {"IndexFormatUInt16", "RT_ALPHA_INDEX_FORMAT_UINT16", CppConstantSource::SceneManagerHeader, true},
        {"HasNormalBuffer", "RT_ALPHA_HAS_NORMAL_BUFFER", CppConstantSource::SceneManagerHeader, true},
        {"HasTangentBuffer", "RT_ALPHA_HAS_TANGENT_BUFFER", CppConstantSource::SceneManagerHeader, true},
        {"RVX_RT_ALPHA_WRAP_S_CLAMP", "RT_ALPHA_WRAP_S_CLAMP", CppConstantSource::SceneSource, false},
        {"RVX_RT_ALPHA_WRAP_T_CLAMP", "RT_ALPHA_WRAP_T_CLAMP", CppConstantSource::SceneSource, false},
        {"RVX_RT_ALPHA_MAG_NEAREST", "RT_ALPHA_MAG_NEAREST", CppConstantSource::SceneSource, false},
        {"RVX_RT_ALPHA_WRAP_S_MIRROR", "RT_ALPHA_WRAP_S_MIRROR", CppConstantSource::SceneSource, false},
        {"RVX_RT_ALPHA_WRAP_T_MIRROR", "RT_ALPHA_WRAP_T_MIRROR", CppConstantSource::SceneSource, false},
    };

    for (const MetadataConstantExpectation& expectation : expectations)
    {
        const std::string& cppSource = expectation.cppSource == CppConstantSource::SceneHeader
            ? sceneHeader
            : (expectation.cppSource == CppConstantSource::SceneManagerHeader ? sceneManagerHeader : sceneSource);
        const char* cppEnumName = expectation.cppSource == CppConstantSource::SceneHeader
            ? "RayTracingMaterialMetadataFlags"
            : "RayTracingInstanceAlphaMetadataFlags";
        uint32_t cppValue = 0;
        uint32_t hlslValue = 0;
        ASSERT_TRUE(expectation.cppEnumValue
                        ? TryReadCppEnumValue(cppSource, cppEnumName, expectation.cppName, cppValue)
                        : TryReadCppConstUintExpression(cppSource, expectation.cppName, cppValue))
            << expectation.cppName;
        ASSERT_TRUE(TryReadHLSLStaticUintExpression(hlslMetadata, expectation.hlslName, hlslValue))
            << expectation.hlslName;
        EXPECT_EQ(cppValue, hlslValue) << expectation.cppName << " vs " << expectation.hlslName;
    }

    uint32_t hlslInvalidIndex = 0;
    ASSERT_TRUE(TryReadHLSLStaticUintExpression(hlslMetadata, "RT_INVALID_INDEX", hlslInvalidIndex));
    EXPECT_EQ(hlslInvalidIndex, std::numeric_limits<uint32_t>::max());
}

TEST_F(PipelineCacheValidationFixture, PipelineStateHashesAreStableAndVariantAware)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice firstDevice;
    PipelineCacheForValidation firstCache;
    ASSERT_TRUE(firstCache.Initialize(&firstDevice, FindShaderDirectory().string())) << firstCache.GetLastError();

    FakeDevice secondDevice;
    PipelineCacheForValidation secondCache;
    ASSERT_TRUE(secondCache.Initialize(&secondDevice, FindShaderDirectory().string())) << secondCache.GetLastError();

    EXPECT_EQ(firstCache.GetPipelineStateHashForVariant(RVX::MaterialPipelineVariant::Opaque),
              secondCache.GetPipelineStateHashForVariant(RVX::MaterialPipelineVariant::Opaque));
    EXPECT_NE(firstCache.GetPipelineStateHashForVariant(RVX::MaterialPipelineVariant::Opaque), 0u);
    EXPECT_NE(firstCache.GetPipelineStateHashForVariant(RVX::MaterialPipelineVariant::Opaque),
              firstCache.GetPipelineStateHashForVariant(RVX::MaterialPipelineVariant::Transparent));
    EXPECT_NE(firstCache.GetStats().toneMappingPipelineHash, 0u);
    EXPECT_NE(firstCache.GetStats().bloomPipelineHash, 0u);
    EXPECT_NE(firstCache.GetStats().gtaoSurfacePipelineHash, 0u);
    EXPECT_NE(firstCache.GetStats().gtaoHorizonPipelineHash, 0u);
    EXPECT_NE(firstCache.GetStats().gtaoBilateralHorizontalPipelineHash, 0u);
    EXPECT_NE(firstCache.GetStats().gtaoBilateralVerticalPipelineHash, 0u);
    EXPECT_NE(firstCache.GetStats().gtaoTemporalPipelineHash, 0u);
    EXPECT_NE(firstCache.GetStats().ssrHiZBasePipelineHash, 0u);
    EXPECT_NE(firstCache.GetStats().ssrHiZReducePipelineHash, 0u);
    EXPECT_NE(firstCache.GetStats().ssrTracePipelineHash, 0u);
    EXPECT_NE(firstCache.GetStats().ssrResolvePipelineHash, 0u);
    EXPECT_NE(firstCache.GetStats().screenSpaceOutlinePipelineHash, 0u);
    EXPECT_NE(firstCache.GetStats().screenSpaceOutlineVerifierPipelineHash, 0u);
    EXPECT_NE(firstCache.GetStats().colorGradingPipelineHash, 0u);
    EXPECT_NE(firstCache.GetStats().chromaticAberrationPipelineHash, 0u);
    EXPECT_NE(firstCache.GetStats().vignettePipelineHash, 0u);
    EXPECT_NE(firstCache.GetStats().filmGrainPipelineHash, 0u);
    EXPECT_NE(firstCache.GetStats().fxaaPipelineHash, 0u);
    EXPECT_NE(firstCache.GetStats().taaResolvePipelineHash, 0u);
    EXPECT_NE(firstCache.GetStats().skyboxPipelineHash, 0u);
    EXPECT_NE(firstCache.GetStats().uiPipelineHash, 0u);
    EXPECT_NE(firstCache.GetStats().toneMappingPipelineHash, firstCache.GetStats().bloomPipelineHash);
    EXPECT_NE(firstCache.GetStats().gtaoSurfacePipelineHash, firstCache.GetStats().bloomPipelineHash);
    EXPECT_NE(firstCache.GetStats().gtaoSurfacePipelineHash, firstCache.GetStats().gtaoHorizonPipelineHash);
    EXPECT_NE(firstCache.GetStats().ssrHiZBasePipelineHash,
              firstCache.GetStats().ssrHiZReducePipelineHash);
    EXPECT_NE(firstCache.GetStats().ssrTracePipelineHash,
              firstCache.GetStats().ssrResolvePipelineHash);
    EXPECT_NE(firstCache.GetStats().screenSpaceOutlinePipelineHash,
              firstCache.GetStats().bloomPipelineHash);
    EXPECT_NE(firstCache.GetStats().screenSpaceOutlineVerifierPipelineHash,
              firstCache.GetStats().screenSpaceOutlinePipelineHash);
    EXPECT_NE(firstCache.GetStats().colorGradingPipelineHash, firstCache.GetStats().bloomPipelineHash);
    EXPECT_NE(firstCache.GetStats().chromaticAberrationPipelineHash, firstCache.GetStats().bloomPipelineHash);
    EXPECT_NE(firstCache.GetStats().vignettePipelineHash, firstCache.GetStats().bloomPipelineHash);
    EXPECT_NE(firstCache.GetStats().filmGrainPipelineHash, firstCache.GetStats().bloomPipelineHash);
    EXPECT_NE(firstCache.GetStats().fxaaPipelineHash, firstCache.GetStats().bloomPipelineHash);
    EXPECT_NE(firstCache.GetStats().skyboxPipelineHash, firstCache.GetStats().toneMappingPipelineHash);
    EXPECT_NE(firstCache.GetStats().uiPipelineHash, firstCache.GetStats().bloomPipelineHash);
    // GTAO is a five-stage family (surface, horizon, two bilateral passes,
    // temporal resolve), GFX14 adds visible and qualification outline
    // pipelines, and GFX19 adds the four-stage SSR family.
    EXPECT_EQ(firstCache.GetStats().pipelineCreateCount, 29u);
    EXPECT_EQ(firstCache.GetStats().pipelineCacheMissCount, 29u);
}

TEST_F(PipelineCacheValidationFixture,
       WeightedBlendedOITPipelinesUseExactFormatsBlendsAndCacheKeys)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    RecordingShaderProgramProvider provider;
    FakeDevice device;
    PipelineCacheForValidation cache(provider);
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()))
        << cache.GetLastError();

    const auto hasProgramRequest = [&provider](
                                       std::string_view asset,
                                       std::string_view entry,
                                       RVX::RHIShaderStage stage)
    {
        return std::any_of(
            provider.requests.begin(), provider.requests.end(),
            [asset, entry, stage](const RVX::ShaderProgramRequest& request)
            {
                return request.logicalAssetId == asset &&
                       request.entryPoint == entry && request.stage == stage;
            });
    };
    EXPECT_TRUE(hasProgramRequest(
        "DefaultLit.hlsl", "PSWeightedBlendedOIT",
        RVX::RHIShaderStage::Pixel));
    EXPECT_TRUE(hasProgramRequest(
        "Translucency/WeightedBlendedOITComposite.hlsl", "VSMain",
        RVX::RHIShaderStage::Vertex));
    EXPECT_TRUE(hasProgramRequest(
        "Translucency/WeightedBlendedOITComposite.hlsl", "PSMain",
        RVX::RHIShaderStage::Pixel));

    const size_t initialPipelineCount =
        device.capturedGraphicsPipelines.size();
    RVX::RHIPipeline* accumulation =
        cache.GetWeightedBlendedOITAccumulationPipeline(
            RVX::DefaultLitDirectVertexInputMode::Skinned,
            RVX::MaterialCullMode::Back,
            false);
    ASSERT_NE(accumulation, nullptr) << cache.GetLastError();
    ASSERT_EQ(initialPipelineCount + 1u,
              device.capturedGraphicsPipelines.size());
    const RVX::RHIGraphicsPipelineDesc accumulationDesc =
        device.capturedGraphicsPipelines.back();
    const RVX::uint64 accumulationHash =
        cache.GetStats().weightedBlendedOITAccumulationPipelineHash;
    EXPECT_NE(accumulationHash, 0u);
    EXPECT_STREQ(accumulationDesc.debugName,
                 "WeightedBlendedOITAccumulationPipeline");
    EXPECT_EQ(accumulationDesc.numRenderTargets, 2u);
    EXPECT_EQ(accumulationDesc.renderTargetFormats[0],
              RVX::RHIFormat::RGBA16_FLOAT);
    EXPECT_EQ(accumulationDesc.renderTargetFormats[1],
              RVX::RHIFormat::R16_FLOAT);
    EXPECT_EQ(accumulationDesc.depthStencilFormat,
              RVX::RHIFormat::D32_FLOAT);
    EXPECT_TRUE(accumulationDesc.depthStencilState.depthTestEnable);
    EXPECT_FALSE(accumulationDesc.depthStencilState.depthWriteEnable);
    EXPECT_TRUE(accumulationDesc.blendState.independentBlendEnable);

    const RVX::RHIRenderTargetBlendState& accumulationBlend =
        accumulationDesc.blendState.renderTargets[0];
    EXPECT_TRUE(accumulationBlend.blendEnable);
    EXPECT_EQ(accumulationBlend.srcColorBlend, RVX::RHIBlendFactor::One);
    EXPECT_EQ(accumulationBlend.dstColorBlend, RVX::RHIBlendFactor::One);
    EXPECT_EQ(accumulationBlend.colorBlendOp, RVX::RHIBlendOp::Add);
    EXPECT_EQ(accumulationBlend.srcAlphaBlend, RVX::RHIBlendFactor::One);
    EXPECT_EQ(accumulationBlend.dstAlphaBlend, RVX::RHIBlendFactor::One);
    EXPECT_EQ(accumulationBlend.alphaBlendOp, RVX::RHIBlendOp::Add);
    EXPECT_EQ(accumulationBlend.colorWriteMask, 0xFu);

    const RVX::RHIRenderTargetBlendState& revealageBlend =
        accumulationDesc.blendState.renderTargets[1];
    EXPECT_TRUE(revealageBlend.blendEnable);
    EXPECT_EQ(revealageBlend.srcColorBlend, RVX::RHIBlendFactor::Zero);
    EXPECT_EQ(revealageBlend.dstColorBlend,
              RVX::RHIBlendFactor::InvSrcColor);
    EXPECT_EQ(revealageBlend.colorBlendOp, RVX::RHIBlendOp::Add);
    EXPECT_EQ(revealageBlend.srcAlphaBlend, RVX::RHIBlendFactor::Zero);
    EXPECT_EQ(revealageBlend.dstAlphaBlend, RVX::RHIBlendFactor::One);
    EXPECT_EQ(revealageBlend.alphaBlendOp, RVX::RHIBlendOp::Add);
    EXPECT_EQ(revealageBlend.colorWriteMask, 0x1u);

    const RVX::uint32 hitsBefore = cache.GetStats().pipelineCacheHitCount;
    EXPECT_EQ(cache.GetWeightedBlendedOITAccumulationPipeline(
                  RVX::DefaultLitDirectVertexInputMode::Skinned,
                  RVX::MaterialCullMode::Back,
                  false),
              accumulation);
    EXPECT_EQ(device.capturedGraphicsPipelines.size(),
              initialPipelineCount + 1u);
    EXPECT_EQ(cache.GetStats().pipelineCacheHitCount, hitsBefore + 1u);
    EXPECT_EQ(cache.GetStats().lastPipelineStateHash, accumulationHash);

    RVX::RHIPipeline* rigidAccumulation =
        cache.GetWeightedBlendedOITAccumulationPipeline(
            RVX::DefaultLitDirectVertexInputMode::Rigid,
            RVX::MaterialCullMode::Back,
            false);
    ASSERT_NE(rigidAccumulation, nullptr) << cache.GetLastError();
    EXPECT_NE(rigidAccumulation, accumulation);
    EXPECT_NE(cache.GetStats().lastPipelineStateHash, accumulationHash);

    RVX::RHIPipeline* composite =
        cache.GetWeightedBlendedOITCompositePipeline(
            RVX::RHIFormat::RGBA16_FLOAT);
    ASSERT_NE(composite, nullptr) << cache.GetLastError();
    const RVX::RHIGraphicsPipelineDesc& compositeDesc =
        device.capturedGraphicsPipelines.back();
    const RVX::uint64 compositeHash =
        cache.GetStats().weightedBlendedOITCompositePipelineHash;
    EXPECT_NE(compositeHash, 0u);
    EXPECT_NE(compositeHash, accumulationHash);
    EXPECT_STREQ(compositeDesc.debugName,
                 "WeightedBlendedOITCompositePipeline");
    EXPECT_EQ(compositeDesc.numRenderTargets, 2u);
    EXPECT_EQ(compositeDesc.renderTargetFormats[0],
              RVX::RHIFormat::RGBA16_FLOAT);
    EXPECT_EQ(compositeDesc.renderTargetFormats[1],
              RVX::RHIFormat::R8_UNORM);
    EXPECT_EQ(compositeDesc.depthStencilFormat, RVX::RHIFormat::Unknown);
    EXPECT_FALSE(compositeDesc.depthStencilState.depthTestEnable);
    EXPECT_FALSE(compositeDesc.depthStencilState.depthWriteEnable);
    EXPECT_TRUE(compositeDesc.blendState.independentBlendEnable);
    const RVX::RHIRenderTargetBlendState& sceneBlend =
        compositeDesc.blendState.renderTargets[0];
    EXPECT_TRUE(sceneBlend.blendEnable);
    EXPECT_EQ(sceneBlend.srcColorBlend, RVX::RHIBlendFactor::One);
    EXPECT_EQ(sceneBlend.dstColorBlend, RVX::RHIBlendFactor::InvSrcAlpha);
    EXPECT_EQ(sceneBlend.colorBlendOp, RVX::RHIBlendOp::Add);
    EXPECT_EQ(sceneBlend.srcAlphaBlend, RVX::RHIBlendFactor::Zero);
    EXPECT_EQ(sceneBlend.dstAlphaBlend, RVX::RHIBlendFactor::One);
    EXPECT_EQ(sceneBlend.alphaBlendOp, RVX::RHIBlendOp::Add);
    const RVX::RHIRenderTargetBlendState& reactiveBlend =
        compositeDesc.blendState.renderTargets[1];
    EXPECT_TRUE(reactiveBlend.blendEnable);
    EXPECT_EQ(reactiveBlend.srcColorBlend, RVX::RHIBlendFactor::One);
    EXPECT_EQ(reactiveBlend.dstColorBlend, RVX::RHIBlendFactor::One);
    EXPECT_EQ(reactiveBlend.colorBlendOp, RVX::RHIBlendOp::Max);
    EXPECT_EQ(reactiveBlend.srcAlphaBlend, RVX::RHIBlendFactor::One);
    EXPECT_EQ(reactiveBlend.dstAlphaBlend, RVX::RHIBlendFactor::One);
    EXPECT_EQ(reactiveBlend.alphaBlendOp, RVX::RHIBlendOp::Max);
    EXPECT_EQ(reactiveBlend.colorWriteMask, 0x1u);
    EXPECT_EQ(compositeDesc.rasterizerState.cullMode,
              RVX::RHICullMode::None);
    EXPECT_EQ(compositeDesc.pipelineLayout,
              cache.GetWeightedBlendedOITCompositeLayout());

    const RVX::RHIDescriptorSetLayout* compositeSetLayout =
        cache.GetWeightedBlendedOITCompositeSetLayout();
    ASSERT_NE(compositeSetLayout, nullptr);
    const auto& entries = compositeSetLayout->GetEntries();
    ASSERT_EQ(entries.size(), 2u);
    for (RVX::uint32 binding = 0; binding < entries.size(); ++binding)
    {
        EXPECT_EQ(entries[binding].binding, binding);
        EXPECT_EQ(entries[binding].type,
                  RVX::RHIBindingType::SampledTexture);
        EXPECT_TRUE(RVX::HasFlag(
            entries[binding].visibility, RVX::RHIShaderStage::Pixel));
    }

    const size_t stablePipelineCount =
        device.capturedGraphicsPipelines.size();
    EXPECT_EQ(cache.GetWeightedBlendedOITCompositePipeline(
                  RVX::RHIFormat::RGBA16_FLOAT),
              composite);
    EXPECT_EQ(device.capturedGraphicsPipelines.size(), stablePipelineCount);
    EXPECT_EQ(cache.GetStats().lastPipelineStateHash, compositeHash);

    EXPECT_EQ(cache.GetWeightedBlendedOITCompositePipeline(
                  RVX::RHIFormat::RGBA8_UNORM),
              nullptr);
    EXPECT_NE(cache.GetLastError().find("requires RGBA16_FLOAT"),
              std::string::npos);
    EXPECT_EQ(device.capturedGraphicsPipelines.size(), stablePipelineCount);
}

TEST_F(PipelineCacheValidationFixture, CameraVelocityPipelineIsLazyAndUsesRG16F)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()));

    const size_t initialPipelineCount = device.capturedGraphicsPipelines.size();
    EXPECT_EQ(cache.GetCameraVelocityPipeline(), nullptr);

    RVX::RHIPipeline* velocityPipeline = cache.GetCameraVelocityPipeline(RVX::RHIFormat::RG16_FLOAT);
    ASSERT_NE(velocityPipeline, nullptr);
    ASSERT_EQ(device.capturedGraphicsPipelines.size(), initialPipelineCount + 1u);

    const RVX::RHIGraphicsPipelineDesc& velocityDesc = device.capturedGraphicsPipelines.back();
    EXPECT_STREQ(velocityDesc.debugName, "CameraVelocityPipeline");
    EXPECT_EQ(velocityDesc.numRenderTargets, 1u);
    EXPECT_EQ(velocityDesc.renderTargetFormats[0], RVX::RHIFormat::RG16_FLOAT);
    EXPECT_EQ(velocityDesc.depthStencilFormat, RVX::RHIFormat::Unknown);
    EXPECT_FALSE(velocityDesc.depthStencilState.depthTestEnable);
    EXPECT_FALSE(velocityDesc.depthStencilState.depthWriteEnable);
    EXPECT_NE(velocityDesc.vertexShader, nullptr);
    EXPECT_NE(velocityDesc.pixelShader, nullptr);
    EXPECT_TRUE(velocityDesc.inputLayout.elements.empty());

    EXPECT_EQ(cache.GetCameraVelocityPipeline(RVX::RHIFormat::RG16_FLOAT), velocityPipeline);
    EXPECT_EQ(device.capturedGraphicsPipelines.size(), initialPipelineCount + 1u);
}

TEST_F(PipelineCacheValidationFixture, ObjectVelocityPipelineIsLazyAndUsesRG16FDepthRead)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()));

    const size_t initialPipelineCount = device.capturedGraphicsPipelines.size();
    EXPECT_EQ(cache.GetObjectVelocityPipeline(), nullptr);
    EXPECT_EQ(cache.GetMaskedObjectVelocityPipeline(), nullptr);

    RVX::RHIPipeline* velocityPipeline = cache.GetObjectVelocityPipeline(RVX::RHIFormat::RG16_FLOAT);
    ASSERT_NE(velocityPipeline, nullptr);
    ASSERT_EQ(device.capturedGraphicsPipelines.size(), initialPipelineCount + 1u);

    const RVX::RHIGraphicsPipelineDesc& velocityDesc = device.capturedGraphicsPipelines.back();
    EXPECT_STREQ(velocityDesc.debugName, "ObjectVelocityPipeline");
    EXPECT_EQ(velocityDesc.numRenderTargets, 1u);
    EXPECT_EQ(velocityDesc.renderTargetFormats[0], RVX::RHIFormat::RG16_FLOAT);
    EXPECT_EQ(velocityDesc.depthStencilFormat, RVX::PipelineCache::GetDefaultDepthStencilFormat());
    EXPECT_TRUE(velocityDesc.depthStencilState.depthTestEnable);
    EXPECT_FALSE(velocityDesc.depthStencilState.depthWriteEnable);
    EXPECT_EQ(velocityDesc.depthStencilState.depthCompareOp, RVX::RHICompareOp::LessEqual);
    EXPECT_NE(velocityDesc.vertexShader, nullptr);
    EXPECT_NE(velocityDesc.pixelShader, nullptr);
    ASSERT_EQ(velocityDesc.inputLayout.elements.size(), 3u);
    EXPECT_STREQ(velocityDesc.inputLayout.elements[0].semanticName, "POSITION");
    EXPECT_EQ(velocityDesc.inputLayout.elements[0].format, RVX::RHIFormat::RGB32_FLOAT);
    EXPECT_EQ(velocityDesc.inputLayout.elements[0].inputSlot, 0u);
    EXPECT_STREQ(velocityDesc.inputLayout.elements[1].semanticName, "BLENDINDICES");
    EXPECT_EQ(velocityDesc.inputLayout.elements[1].format, RVX::RHIFormat::RGBA32_UINT);
    EXPECT_EQ(velocityDesc.inputLayout.elements[1].inputSlot, 4u);
    EXPECT_STREQ(velocityDesc.inputLayout.elements[2].semanticName, "BLENDWEIGHT");
    EXPECT_EQ(velocityDesc.inputLayout.elements[2].format, RVX::RHIFormat::RGBA32_FLOAT);
    EXPECT_EQ(velocityDesc.inputLayout.elements[2].inputSlot, 5u);

    RVX::RHIPipeline* maskedVelocityPipeline =
        cache.GetMaskedObjectVelocityPipeline(RVX::RHIFormat::RG16_FLOAT);
    ASSERT_NE(maskedVelocityPipeline, nullptr);
    ASSERT_EQ(device.capturedGraphicsPipelines.size(), initialPipelineCount + 2u);

    const RVX::RHIGraphicsPipelineDesc& maskedVelocityDesc = device.capturedGraphicsPipelines.back();
    EXPECT_STREQ(maskedVelocityDesc.debugName, "MaskedObjectVelocityPipeline");
    EXPECT_EQ(maskedVelocityDesc.numRenderTargets, 1u);
    EXPECT_EQ(maskedVelocityDesc.renderTargetFormats[0], RVX::RHIFormat::RG16_FLOAT);
    EXPECT_EQ(maskedVelocityDesc.depthStencilFormat, RVX::PipelineCache::GetDefaultDepthStencilFormat());
    EXPECT_TRUE(maskedVelocityDesc.depthStencilState.depthTestEnable);
    EXPECT_FALSE(maskedVelocityDesc.depthStencilState.depthWriteEnable);
    EXPECT_EQ(maskedVelocityDesc.depthStencilState.depthCompareOp, RVX::RHICompareOp::LessEqual);
    EXPECT_NE(maskedVelocityDesc.vertexShader, nullptr);
    EXPECT_NE(maskedVelocityDesc.pixelShader, nullptr);
    ASSERT_EQ(maskedVelocityDesc.inputLayout.elements.size(), 5u);

    EXPECT_STREQ(maskedVelocityDesc.inputLayout.elements[0].semanticName, "POSITION");
    EXPECT_EQ(maskedVelocityDesc.inputLayout.elements[0].semanticIndex, 0u);
    EXPECT_EQ(maskedVelocityDesc.inputLayout.elements[0].format, RVX::RHIFormat::RGB32_FLOAT);
    EXPECT_EQ(maskedVelocityDesc.inputLayout.elements[0].inputSlot, 0u);
    EXPECT_EQ(maskedVelocityDesc.inputLayout.elements[0].location, 0u);
    EXPECT_STREQ(maskedVelocityDesc.inputLayout.elements[1].semanticName, "TEXCOORD");
    EXPECT_EQ(maskedVelocityDesc.inputLayout.elements[1].semanticIndex, 0u);
    EXPECT_EQ(maskedVelocityDesc.inputLayout.elements[1].format, RVX::RHIFormat::RG32_FLOAT);
    EXPECT_EQ(maskedVelocityDesc.inputLayout.elements[1].inputSlot, 2u);
    EXPECT_EQ(maskedVelocityDesc.inputLayout.elements[1].location, 1u);
    EXPECT_STREQ(maskedVelocityDesc.inputLayout.elements[2].semanticName, "TEXCOORD");
    EXPECT_EQ(maskedVelocityDesc.inputLayout.elements[2].semanticIndex, 1u);
    EXPECT_EQ(maskedVelocityDesc.inputLayout.elements[2].inputSlot, 7u);
    EXPECT_EQ(maskedVelocityDesc.inputLayout.elements[2].location, 2u);
    EXPECT_STREQ(maskedVelocityDesc.inputLayout.elements[3].semanticName, "BLENDINDICES");
    EXPECT_EQ(maskedVelocityDesc.inputLayout.elements[3].inputSlot, 4u);
    EXPECT_EQ(maskedVelocityDesc.inputLayout.elements[3].location, 3u);
    EXPECT_STREQ(maskedVelocityDesc.inputLayout.elements[4].semanticName, "BLENDWEIGHT");
    EXPECT_EQ(maskedVelocityDesc.inputLayout.elements[4].inputSlot, 5u);
    EXPECT_EQ(maskedVelocityDesc.inputLayout.elements[4].location, 4u);

    EXPECT_EQ(cache.GetObjectVelocityPipeline(RVX::RHIFormat::RG16_FLOAT), velocityPipeline);
    EXPECT_EQ(cache.GetMaskedObjectVelocityPipeline(RVX::RHIFormat::RG16_FLOAT), maskedVelocityPipeline);
    EXPECT_EQ(device.capturedGraphicsPipelines.size(), initialPipelineCount + 2u);
}
TEST_F(PipelineCacheValidationFixture, RenderTargetFormatChangesPipelineHash)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice firstDevice;
    PipelineCacheForValidation firstCache;
    ASSERT_TRUE(firstCache.Initialize(&firstDevice, FindShaderDirectory().string())) << firstCache.GetLastError();

    FakeDevice secondDevice;
    PipelineCacheForValidation secondCache;
    secondCache.SetRenderTargetFormat(RVX::RHIFormat::RGBA16_FLOAT);
    ASSERT_TRUE(secondCache.Initialize(&secondDevice, FindShaderDirectory().string())) << secondCache.GetLastError();

    EXPECT_NE(firstCache.GetPipelineStateHashForVariant(RVX::MaterialPipelineVariant::Opaque),
              secondCache.GetPipelineStateHashForVariant(RVX::MaterialPipelineVariant::Opaque));
    const std::array<std::pair<std::string_view, RVX::RHIFormat>, 14>
        globalFormatPipelines = {{
            {"DefaultOpaquePipeline", RVX::RHIFormat::RGBA16_FLOAT},
            {"SkyboxPipeline", RVX::RHIFormat::RGBA16_FLOAT},
            {"ToneMappingPipeline", RVX::RHIFormat::RGBA16_FLOAT},
            {"BloomPipeline", RVX::RHIFormat::RGBA16_FLOAT},
            {"RayTracedReflectionCompositePipeline", RVX::RHIFormat::RGBA16_FLOAT},
            {"RayTracedReflectionDenoisePipeline", RVX::RHIFormat::RGBA16_FLOAT},
            {"VignettePipeline", RVX::RHIFormat::RGBA16_FLOAT},
            {"FilmGrainPipeline", RVX::RHIFormat::RGBA16_FLOAT},
            {"FXAAPipeline", RVX::RHIFormat::RGBA16_FLOAT},
            {"ColorGradingPipeline", RVX::RHIFormat::RGBA16_FLOAT},
            {"ChromaticAberrationPipeline", RVX::RHIFormat::RGBA16_FLOAT},
            {"UIPipeline", RVX::RHIFormat::RGBA16_FLOAT},
            {"GTAOSurfacePipeline", RVX::RHIFormat::R32_FLOAT},
            {"GTAOTemporalPipeline", RVX::RHIFormat::R8_UNORM},
        }};
    for (const auto& [debugName, format] : globalFormatPipelines)
    {
        SCOPED_TRACE(std::string(debugName));
        const RVX::RHIGraphicsPipelineDesc* const pipeline =
            FindCapturedGraphicsPipeline(secondDevice, debugName);
        ASSERT_NE(pipeline, nullptr);
        EXPECT_EQ(pipeline->renderTargetFormats[0], format);
    }
}

TEST_F(PipelineCacheValidationFixture, SplitRenderTargetFormatsRouteSceneBloomAndToneMapping)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    PipelineCacheForValidation cache;
    cache.SetRenderTargetFormats(RVX::RHIFormat::RGBA16_FLOAT,
                                 RVX::RHIFormat::RGBA16_FLOAT,
                                 RVX::RHIFormat::BGRA8_UNORM);
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();

    EXPECT_EQ(cache.GetConfig().renderTargetFormat, RVX::RHIFormat::RGBA16_FLOAT);
    EXPECT_EQ(cache.GetConfig().postProcessIntermediateFormat, RVX::RHIFormat::RGBA16_FLOAT);
    EXPECT_EQ(cache.GetConfig().toneMappingOutputFormat, RVX::RHIFormat::BGRA8_UNORM);
    EXPECT_EQ(cache.GetSceneRenderTargetFormat(), RVX::RHIFormat::RGBA16_FLOAT);
    EXPECT_EQ(cache.GetPostProcessIntermediateFormat(), RVX::RHIFormat::RGBA16_FLOAT);
    EXPECT_EQ(cache.GetToneMappingOutputFormat(), RVX::RHIFormat::BGRA8_UNORM);

    const std::array<std::pair<std::string_view, RVX::RHIFormat>, 18>
        splitFormatPipelines = {{
            {"DefaultOpaquePipeline", RVX::RHIFormat::RGBA16_FLOAT},
            {"DefaultMaskedPipeline", RVX::RHIFormat::RGBA16_FLOAT},
            {"DefaultTransparentPipeline", RVX::RHIFormat::RGBA16_FLOAT},
            {"SkyboxPipeline", RVX::RHIFormat::RGBA16_FLOAT},
            {"ToneMappingPipeline", RVX::RHIFormat::BGRA8_UNORM},
            {"BloomPipeline", RVX::RHIFormat::RGBA16_FLOAT},
            {"RayTracedReflectionCompositePipeline", RVX::RHIFormat::RGBA16_FLOAT},
            {"RayTracedReflectionDenoisePipeline", RVX::RHIFormat::RGBA16_FLOAT},
            {"GTAOSurfacePipeline", RVX::RHIFormat::R32_FLOAT},
            {"GTAOHorizonPipeline", RVX::RHIFormat::R8_UNORM},
            {"GTAOBilateralHorizontalPipeline", RVX::RHIFormat::R8_UNORM},
            {"GTAOBilateralVerticalPipeline", RVX::RHIFormat::R8_UNORM},
            {"GTAOTemporalPipeline", RVX::RHIFormat::R8_UNORM},
            {"VignettePipeline", RVX::RHIFormat::BGRA8_UNORM},
            {"FilmGrainPipeline", RVX::RHIFormat::BGRA8_UNORM},
            {"FXAAPipeline", RVX::RHIFormat::BGRA8_UNORM},
            {"ColorGradingPipeline", RVX::RHIFormat::BGRA8_UNORM},
            {"ChromaticAberrationPipeline", RVX::RHIFormat::BGRA8_UNORM},
        }};
    for (const auto& [debugName, format] : splitFormatPipelines)
    {
        SCOPED_TRACE(std::string(debugName));
        const RVX::RHIGraphicsPipelineDesc* const pipeline =
            FindCapturedGraphicsPipeline(device, debugName);
        ASSERT_NE(pipeline, nullptr);
        EXPECT_EQ(pipeline->renderTargetFormats[0], format);
    }
    const RVX::RHIGraphicsPipelineDesc* const uiPipeline =
        FindCapturedGraphicsPipeline(device, "UIPipeline");
    ASSERT_NE(uiPipeline, nullptr);
    EXPECT_EQ(uiPipeline->renderTargetFormats[0], RVX::RHIFormat::BGRA8_UNORM);

    EXPECT_NE(cache.GetPipelineStateHashForVariant(RVX::MaterialPipelineVariant::Opaque), 0u);
    EXPECT_NE(cache.GetStats().skyboxPipelineHash, 0u);
    EXPECT_NE(cache.GetStats().toneMappingPipelineHash, 0u);
    EXPECT_NE(cache.GetStats().bloomPipelineHash, 0u);
    EXPECT_NE(cache.GetStats().gtaoSurfacePipelineHash, 0u);
    EXPECT_NE(cache.GetStats().gtaoHorizonPipelineHash, 0u);
    EXPECT_NE(cache.GetStats().gtaoBilateralHorizontalPipelineHash, 0u);
    EXPECT_NE(cache.GetStats().gtaoBilateralVerticalPipelineHash, 0u);
    EXPECT_NE(cache.GetStats().gtaoTemporalPipelineHash, 0u);
    EXPECT_NE(cache.GetStats().colorGradingPipelineHash, 0u);
    EXPECT_NE(cache.GetStats().chromaticAberrationPipelineHash, 0u);
    EXPECT_NE(cache.GetStats().vignettePipelineHash, 0u);
    EXPECT_NE(cache.GetStats().fxaaPipelineHash, 0u);
    EXPECT_NE(cache.GetStats().uiPipelineHash, 0u);
    EXPECT_NE(cache.GetStats().toneMappingPipelineHash, cache.GetStats().bloomPipelineHash);
    EXPECT_NE(cache.GetStats().gtaoSurfacePipelineHash, cache.GetStats().bloomPipelineHash);
    EXPECT_NE(cache.GetStats().gtaoSurfacePipelineHash, cache.GetStats().gtaoHorizonPipelineHash);
    EXPECT_NE(cache.GetStats().colorGradingPipelineHash, cache.GetStats().bloomPipelineHash);
    EXPECT_NE(cache.GetStats().chromaticAberrationPipelineHash, cache.GetStats().bloomPipelineHash);
    EXPECT_NE(cache.GetStats().vignettePipelineHash, cache.GetStats().bloomPipelineHash);
    EXPECT_NE(cache.GetStats().fxaaPipelineHash, cache.GetStats().bloomPipelineHash);
    EXPECT_NE(cache.GetStats().uiPipelineHash, cache.GetStats().bloomPipelineHash);
}

TEST_F(PipelineCacheValidationFixture,
       BloomAndOpaqueSceneColorPyramidUseDedicatedDescriptorLayouts)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    PipelineCacheForValidation cache;
    cache.SetRenderTargetFormats(RVX::RHIFormat::RGBA16_FLOAT,
                                 RVX::RHIFormat::RGBA16_FLOAT,
                                 RVX::RHIFormat::BGRA8_UNORM);
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();

    ASSERT_NE(cache.GetBloomPipeline(RVX::RHIFormat::RGBA16_FLOAT), nullptr);
    ASSERT_NE(cache.GetBloomSetLayout(), nullptr);
    ASSERT_NE(cache.GetBloomLayout(), nullptr);
    const auto bloomLayoutIt = std::find_if(
        device.capturedSetLayouts.begin(), device.capturedSetLayouts.end(),
        [](const RVX::RHIDescriptorSetLayoutDesc& desc)
        {
            return desc.debugName != nullptr &&
                   std::string(desc.debugName) == "BloomSetLayout";
        });
    ASSERT_NE(bloomLayoutIt, device.capturedSetLayouts.end());
    ASSERT_EQ(bloomLayoutIt->entries.size(), static_cast<size_t>(7));
    EXPECT_EQ(FindBinding(*bloomLayoutIt, 0)->type, RVX::RHIBindingType::UniformBuffer);
    EXPECT_EQ(FindBinding(*bloomLayoutIt, 1)->type, RVX::RHIBindingType::SampledTexture);
    EXPECT_EQ(FindBinding(*bloomLayoutIt, 2)->type, RVX::RHIBindingType::Sampler);
    EXPECT_EQ(FindBinding(*bloomLayoutIt, 3)->type, RVX::RHIBindingType::SampledTexture);
    EXPECT_EQ(FindBinding(*bloomLayoutIt, 4)->type, RVX::RHIBindingType::SampledTexture);
    EXPECT_EQ(FindBinding(*bloomLayoutIt, 5)->type, RVX::RHIBindingType::SampledTexture);
    EXPECT_EQ(FindBinding(*bloomLayoutIt, 6)->type,
              RVX::RHIBindingType::ShaderResourceBuffer);

    EXPECT_EQ(cache.GetOpaqueSceneColorPyramidPipeline(RVX::RHIFormat::R8_UNORM),
              nullptr);
    ASSERT_NE(cache.GetOpaqueSceneColorPyramidPipeline(
                  RVX::RHIFormat::RGBA16_FLOAT),
              nullptr);
    ASSERT_NE(cache.GetOpaqueSceneColorPyramidSetLayout(), nullptr);
    ASSERT_NE(cache.GetOpaqueSceneColorPyramidLayout(), nullptr);
    const auto pyramidLayoutIt = std::find_if(
        device.capturedSetLayouts.begin(), device.capturedSetLayouts.end(),
        [](const RVX::RHIDescriptorSetLayoutDesc& desc)
        {
            return desc.debugName != nullptr &&
                   std::string(desc.debugName) ==
                       "OpaqueSceneColorPyramidSetLayout";
        });
    ASSERT_NE(pyramidLayoutIt, device.capturedSetLayouts.end());
    ASSERT_EQ(pyramidLayoutIt->entries.size(), static_cast<size_t>(3));
    EXPECT_EQ(FindBinding(*pyramidLayoutIt, 0)->type,
              RVX::RHIBindingType::UniformBuffer);
    EXPECT_EQ(FindBinding(*pyramidLayoutIt, 1)->type,
              RVX::RHIBindingType::SampledTexture);
    EXPECT_EQ(FindBinding(*pyramidLayoutIt, 2)->type,
              RVX::RHIBindingType::Sampler);
}

TEST_F(PipelineCacheValidationFixture, OpaqueSceneColorPyramidRejectsExplicitUnknownFormat)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();

    RVX::RHIPipeline* const original = cache.GetOpaqueSceneColorPyramidPipeline();
    ASSERT_NE(original, nullptr);
    const size_t pipelineCount = device.capturedGraphicsPipelines.size();

    EXPECT_EQ(cache.GetOpaqueSceneColorPyramidPipeline(RVX::RHIFormat::Unknown), nullptr);
    EXPECT_NE(cache.GetLastError().find("Opaque scene-color pyramid requires RGBA16_FLOAT output"),
              std::string::npos);
    EXPECT_EQ(cache.GetOpaqueSceneColorPyramidPipeline(), original);
    EXPECT_EQ(device.capturedGraphicsPipelines.size(), pipelineCount);
}

TEST_F(PipelineCacheValidationFixture, RuntimeOutputFormatRequestsCreateMatchingPipelines)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    PipelineCacheForValidation cache;
    cache.SetRenderTargetFormats(RVX::RHIFormat::RGBA16_FLOAT,
                                 RVX::RHIFormat::RGBA16_FLOAT,
                                 RVX::RHIFormat::BGRA8_UNORM);
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();

    const size_t initialPipelineCount = device.capturedGraphicsPipelines.size();
    ASSERT_NE(cache.GetPipelineForVariant(RVX::MaterialPipelineVariant::Opaque, RVX::RHIFormat::RGBA8_UNORM), nullptr);
    ASSERT_NE(cache.GetSkyboxPipeline(RVX::RHIFormat::RGBA8_UNORM), nullptr);
    ASSERT_NE(cache.GetBloomPipeline(RVX::RHIFormat::RGBA8_UNORM), nullptr);
    ASSERT_NE(cache.GetVignettePipeline(RVX::RHIFormat::RGBA8_UNORM), nullptr);
    ASSERT_NE(cache.GetFilmGrainPipeline(RVX::RHIFormat::RGBA8_UNORM), nullptr);
    ASSERT_NE(cache.GetFXAAPipeline(RVX::RHIFormat::RGBA8_UNORM), nullptr);
    ASSERT_NE(cache.GetColorGradingPipeline(RVX::RHIFormat::RGBA8_UNORM), nullptr);
    ASSERT_NE(cache.GetChromaticAberrationPipeline(RVX::RHIFormat::RGBA8_UNORM), nullptr);
    ASSERT_NE(cache.GetUIPipeline(RVX::RHIFormat::RGBA8_UNORM), nullptr);

    ASSERT_GE(device.capturedGraphicsPipelines.size(), initialPipelineCount + 9u);
    EXPECT_EQ(device.capturedGraphicsPipelines[initialPipelineCount].renderTargetFormats[0],
              RVX::RHIFormat::RGBA8_UNORM);
    EXPECT_EQ(device.capturedGraphicsPipelines[initialPipelineCount + 1].renderTargetFormats[0],
              RVX::RHIFormat::RGBA8_UNORM);
    EXPECT_EQ(device.capturedGraphicsPipelines[initialPipelineCount + 2].renderTargetFormats[0],
              RVX::RHIFormat::RGBA8_UNORM);
    EXPECT_EQ(device.capturedGraphicsPipelines[initialPipelineCount + 3].renderTargetFormats[0],
              RVX::RHIFormat::RGBA8_UNORM);
    EXPECT_EQ(device.capturedGraphicsPipelines[initialPipelineCount + 4].renderTargetFormats[0],
              RVX::RHIFormat::RGBA8_UNORM);
    EXPECT_EQ(device.capturedGraphicsPipelines[initialPipelineCount + 5].renderTargetFormats[0],
              RVX::RHIFormat::RGBA8_UNORM);
    EXPECT_EQ(device.capturedGraphicsPipelines[initialPipelineCount + 6].renderTargetFormats[0],
              RVX::RHIFormat::RGBA8_UNORM);
    EXPECT_EQ(device.capturedGraphicsPipelines[initialPipelineCount + 7].renderTargetFormats[0],
              RVX::RHIFormat::RGBA8_UNORM);
    EXPECT_EQ(device.capturedGraphicsPipelines[initialPipelineCount + 8].renderTargetFormats[0],
              RVX::RHIFormat::RGBA8_UNORM);
}

TEST_F(PipelineCacheValidationFixture, RuntimeRenderTargetFormatSwitchRefreshesCurrentFormatPipelines)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    PipelineCacheForValidation cache;
    cache.SetRenderTargetFormats(RVX::RHIFormat::RGBA16_FLOAT,
                                 RVX::RHIFormat::RGBA16_FLOAT,
                                 RVX::RHIFormat::BGRA8_UNORM);
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();

    const size_t initialPipelineCount = device.capturedGraphicsPipelines.size();
    cache.SetRenderTargetFormats(RVX::RHIFormat::RGBA8_UNORM,
                                 RVX::RHIFormat::RGBA8_UNORM,
                                 RVX::RHIFormat::RGBA8_UNORM);

    ASSERT_NE(cache.GetPipelineForVariant(RVX::MaterialPipelineVariant::Opaque, RVX::RHIFormat::RGBA8_UNORM), nullptr);
    ASSERT_NE(cache.GetSkyboxPipeline(RVX::RHIFormat::RGBA8_UNORM), nullptr);
    ASSERT_NE(cache.GetBloomPipeline(RVX::RHIFormat::RGBA8_UNORM), nullptr);
    ASSERT_NE(cache.GetToneMappingPipeline(RVX::RHIFormat::RGBA8_UNORM), nullptr);
    ASSERT_NE(cache.GetVignettePipeline(RVX::RHIFormat::RGBA8_UNORM), nullptr);
    ASSERT_NE(cache.GetFilmGrainPipeline(RVX::RHIFormat::RGBA8_UNORM), nullptr);
    ASSERT_NE(cache.GetFXAAPipeline(RVX::RHIFormat::RGBA8_UNORM), nullptr);
    ASSERT_NE(cache.GetColorGradingPipeline(RVX::RHIFormat::RGBA8_UNORM), nullptr);
    ASSERT_NE(cache.GetChromaticAberrationPipeline(RVX::RHIFormat::RGBA8_UNORM), nullptr);
    ASSERT_NE(cache.GetUIPipeline(RVX::RHIFormat::RGBA8_UNORM), nullptr);

    ASSERT_GE(device.capturedGraphicsPipelines.size(), initialPipelineCount + 10u);
    for (size_t index = initialPipelineCount; index < device.capturedGraphicsPipelines.size(); ++index)
    {
        EXPECT_EQ(device.capturedGraphicsPipelines[index].renderTargetFormats[0],
                  RVX::RHIFormat::RGBA8_UNORM);
    }
}

TEST_F(PipelineCacheValidationFixture, DefaultDepthFormatIsD32AndForwardZ)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();

    EXPECT_EQ(cache.GetConfig().depthStencilFormat, RVX::RHIFormat::D32_FLOAT);
    EXPECT_EQ(RVX::PipelineCache::GetDefaultDepthStencilFormat(), RVX::RHIFormat::D32_FLOAT);
    EXPECT_EQ(cache.GetDepthClearValue(), 1.0f);

    ASSERT_GE(device.capturedGraphicsPipelines.size(), 29u);
    const auto& opaqueDesc = device.capturedGraphicsPipelines[0];
    const auto& transparentDesc = device.capturedGraphicsPipelines[2];
    const auto& depthOnlyDesc = device.capturedGraphicsPipelines[3];
    const auto& skyboxDesc = device.capturedGraphicsPipelines[4];
    const auto& toneMappingDesc = device.capturedGraphicsPipelines[5];
    const auto& bloomDesc = device.capturedGraphicsPipelines[6];
    const auto& reflectionCompositeDesc = device.capturedGraphicsPipelines[7];
    const auto& reflectionDenoiseDesc = device.capturedGraphicsPipelines[8];
    const auto& gtaoSurfaceDesc = device.capturedGraphicsPipelines[9];
    const auto& gtaoHorizonDesc = device.capturedGraphicsPipelines[10];
    const auto& gtaoBilateralHorizontalDesc = device.capturedGraphicsPipelines[11];
    const auto& gtaoBilateralVerticalDesc = device.capturedGraphicsPipelines[12];
    const auto& gtaoTemporalDesc = device.capturedGraphicsPipelines[13];
    const auto& opaqueSceneColorPyramidDesc =
        device.capturedGraphicsPipelines[14];
    const auto& ssrHiZBaseDesc = device.capturedGraphicsPipelines[15];
    const auto& ssrHiZReduceDesc = device.capturedGraphicsPipelines[16];
    const auto& ssrTraceDesc = device.capturedGraphicsPipelines[17];
    const auto& ssrResolveDesc = device.capturedGraphicsPipelines[18];
    const auto& screenSpaceOutlineDesc = device.capturedGraphicsPipelines[19];
    const auto& screenSpaceOutlineVerifierDesc =
        device.capturedGraphicsPipelines[20];
    const auto& vignetteDesc = device.capturedGraphicsPipelines[21];
    const auto& filmGrainDesc = device.capturedGraphicsPipelines[22];
    const auto& fxaaDesc = device.capturedGraphicsPipelines[23];
    const auto& colorGradingDesc = device.capturedGraphicsPipelines[24];
    const auto& chromaticAberrationDesc = device.capturedGraphicsPipelines[25];
    const auto& uiDesc = device.capturedGraphicsPipelines[26];
    const RVX::RHIGraphicsPipelineDesc* const maskedDepthOnlyDesc =
        FindCapturedGraphicsPipeline(device, "MaskedDepthOnlyPipeline");
    ASSERT_NE(maskedDepthOnlyDesc, nullptr);

    EXPECT_EQ(opaqueDesc.depthStencilFormat, RVX::RHIFormat::D32_FLOAT);
    EXPECT_EQ(opaqueDesc.depthStencilState.depthCompareOp, RVX::RHICompareOp::Less);
    EXPECT_TRUE(opaqueDesc.depthStencilState.depthWriteEnable);

    EXPECT_EQ(transparentDesc.depthStencilFormat, RVX::RHIFormat::D32_FLOAT);
    EXPECT_EQ(transparentDesc.depthStencilState.depthCompareOp, RVX::RHICompareOp::Less);
    EXPECT_FALSE(transparentDesc.depthStencilState.depthWriteEnable);

    ASSERT_NE(cache.GetDepthOnlyPipeline(), nullptr);
    EXPECT_EQ(depthOnlyDesc.numRenderTargets, 0u);
    EXPECT_EQ(depthOnlyDesc.renderTargetFormats[0], RVX::RHIFormat::Unknown);
    EXPECT_EQ(depthOnlyDesc.depthStencilFormat, RVX::RHIFormat::D32_FLOAT);
    EXPECT_EQ(depthOnlyDesc.depthStencilState.depthCompareOp, RVX::RHICompareOp::Less);
    EXPECT_TRUE(depthOnlyDesc.depthStencilState.depthWriteEnable);
    EXPECT_EQ(depthOnlyDesc.pixelShader, nullptr);
    ASSERT_EQ(depthOnlyDesc.inputLayout.elements.size(), static_cast<size_t>(3));
    EXPECT_STREQ(depthOnlyDesc.inputLayout.elements[0].semanticName, "POSITION");
    EXPECT_EQ(depthOnlyDesc.inputLayout.elements[0].format, RVX::RHIFormat::RGB32_FLOAT);
    EXPECT_EQ(depthOnlyDesc.inputLayout.elements[0].inputSlot, 0u);
    EXPECT_STREQ(depthOnlyDesc.inputLayout.elements[1].semanticName, "BLENDINDICES");
    EXPECT_EQ(depthOnlyDesc.inputLayout.elements[1].format, RVX::RHIFormat::RGBA32_UINT);
    EXPECT_EQ(depthOnlyDesc.inputLayout.elements[1].inputSlot, 4u);
    EXPECT_STREQ(depthOnlyDesc.inputLayout.elements[2].semanticName, "BLENDWEIGHT");
    EXPECT_EQ(depthOnlyDesc.inputLayout.elements[2].format, RVX::RHIFormat::RGBA32_FLOAT);
    EXPECT_EQ(depthOnlyDesc.inputLayout.elements[2].inputSlot, 5u);

    ASSERT_NE(cache.GetMaskedDepthOnlyPipeline(), nullptr);
    EXPECT_STREQ(maskedDepthOnlyDesc->debugName, "MaskedDepthOnlyPipeline");
    EXPECT_EQ(maskedDepthOnlyDesc->numRenderTargets, 0u);
    EXPECT_EQ(maskedDepthOnlyDesc->depthStencilFormat,
              RVX::RHIFormat::D32_FLOAT);
    EXPECT_TRUE(maskedDepthOnlyDesc->depthStencilState.depthWriteEnable);
    EXPECT_NE(maskedDepthOnlyDesc->vertexShader, nullptr);
    EXPECT_NE(maskedDepthOnlyDesc->pixelShader, nullptr);
    ASSERT_EQ(maskedDepthOnlyDesc->inputLayout.elements.size(),
              static_cast<size_t>(5));
    EXPECT_STREQ(maskedDepthOnlyDesc->inputLayout.elements[0].semanticName,
                 "POSITION");
    EXPECT_EQ(maskedDepthOnlyDesc->inputLayout.elements[0].semanticIndex, 0u);
    EXPECT_EQ(maskedDepthOnlyDesc->inputLayout.elements[0].format,
              RVX::RHIFormat::RGB32_FLOAT);
    EXPECT_EQ(maskedDepthOnlyDesc->inputLayout.elements[0].inputSlot, 0u);
    EXPECT_EQ(maskedDepthOnlyDesc->inputLayout.elements[0].location, 0u);
    EXPECT_STREQ(maskedDepthOnlyDesc->inputLayout.elements[1].semanticName,
                 "TEXCOORD");
    EXPECT_EQ(maskedDepthOnlyDesc->inputLayout.elements[1].semanticIndex, 0u);
    EXPECT_EQ(maskedDepthOnlyDesc->inputLayout.elements[1].format,
              RVX::RHIFormat::RG32_FLOAT);
    EXPECT_EQ(maskedDepthOnlyDesc->inputLayout.elements[1].inputSlot, 2u);
    EXPECT_EQ(maskedDepthOnlyDesc->inputLayout.elements[1].location, 1u);
    EXPECT_STREQ(maskedDepthOnlyDesc->inputLayout.elements[2].semanticName,
                 "TEXCOORD");
    EXPECT_EQ(maskedDepthOnlyDesc->inputLayout.elements[2].semanticIndex, 1u);
    EXPECT_EQ(maskedDepthOnlyDesc->inputLayout.elements[2].inputSlot, 7u);
    EXPECT_EQ(maskedDepthOnlyDesc->inputLayout.elements[2].location, 2u);
    EXPECT_STREQ(maskedDepthOnlyDesc->inputLayout.elements[3].semanticName,
                 "BLENDINDICES");
    EXPECT_EQ(maskedDepthOnlyDesc->inputLayout.elements[3].inputSlot, 4u);
    EXPECT_EQ(maskedDepthOnlyDesc->inputLayout.elements[3].location, 3u);
    EXPECT_STREQ(maskedDepthOnlyDesc->inputLayout.elements[4].semanticName,
                 "BLENDWEIGHT");
    EXPECT_EQ(maskedDepthOnlyDesc->inputLayout.elements[4].semanticIndex, 0u);
    EXPECT_EQ(maskedDepthOnlyDesc->inputLayout.elements[4].format,
              RVX::RHIFormat::RGBA32_FLOAT);
    EXPECT_EQ(maskedDepthOnlyDesc->inputLayout.elements[4].inputSlot, 5u);
    EXPECT_EQ(maskedDepthOnlyDesc->inputLayout.elements[4].location, 4u);

    ASSERT_NE(cache.GetSkyboxPipeline(), nullptr);
    EXPECT_EQ(skyboxDesc.numRenderTargets, 1u);
    EXPECT_EQ(skyboxDesc.renderTargetFormats[0], RVX::RHIFormat::RGBA8_UNORM);
    EXPECT_EQ(skyboxDesc.depthStencilFormat, RVX::RHIFormat::D32_FLOAT);
    EXPECT_EQ(skyboxDesc.depthStencilState.depthCompareOp, RVX::RHICompareOp::LessEqual);
    EXPECT_TRUE(skyboxDesc.depthStencilState.depthTestEnable);
    EXPECT_FALSE(skyboxDesc.depthStencilState.depthWriteEnable);
    EXPECT_NE(skyboxDesc.vertexShader, nullptr);
    EXPECT_NE(skyboxDesc.pixelShader, nullptr);
    EXPECT_TRUE(skyboxDesc.inputLayout.elements.empty());

    ASSERT_NE(cache.GetToneMappingPipeline(), nullptr);
    EXPECT_EQ(toneMappingDesc.numRenderTargets, 1u);
    EXPECT_EQ(toneMappingDesc.renderTargetFormats[0], RVX::RHIFormat::RGBA8_UNORM);
    EXPECT_EQ(toneMappingDesc.depthStencilFormat, RVX::RHIFormat::Unknown);
    EXPECT_FALSE(toneMappingDesc.depthStencilState.depthTestEnable);
    EXPECT_FALSE(toneMappingDesc.depthStencilState.depthWriteEnable);
    EXPECT_NE(toneMappingDesc.vertexShader, nullptr);
    EXPECT_NE(toneMappingDesc.pixelShader, nullptr);
    EXPECT_TRUE(toneMappingDesc.inputLayout.elements.empty());

    ASSERT_NE(cache.GetBloomPipeline(), nullptr);
    EXPECT_EQ(bloomDesc.numRenderTargets, 1u);
    EXPECT_EQ(bloomDesc.renderTargetFormats[0], RVX::RHIFormat::RGBA8_UNORM);
    EXPECT_EQ(bloomDesc.depthStencilFormat, RVX::RHIFormat::Unknown);
    EXPECT_FALSE(bloomDesc.depthStencilState.depthTestEnable);
    EXPECT_FALSE(bloomDesc.depthStencilState.depthWriteEnable);
    EXPECT_NE(bloomDesc.vertexShader, nullptr);
    EXPECT_NE(bloomDesc.pixelShader, nullptr);
    EXPECT_TRUE(bloomDesc.inputLayout.elements.empty());

    ASSERT_NE(cache.GetRayTracedReflectionCompositePipeline(), nullptr);
    EXPECT_EQ(reflectionCompositeDesc.numRenderTargets, 1u);
    EXPECT_EQ(reflectionCompositeDesc.renderTargetFormats[0], RVX::RHIFormat::RGBA8_UNORM);
    EXPECT_EQ(reflectionCompositeDesc.depthStencilFormat, RVX::RHIFormat::Unknown);
    EXPECT_FALSE(reflectionCompositeDesc.depthStencilState.depthTestEnable);
    EXPECT_FALSE(reflectionCompositeDesc.depthStencilState.depthWriteEnable);
    EXPECT_NE(reflectionCompositeDesc.vertexShader, nullptr);
    EXPECT_NE(reflectionCompositeDesc.pixelShader, nullptr);
    EXPECT_TRUE(reflectionCompositeDesc.inputLayout.elements.empty());

    ASSERT_NE(cache.GetRayTracedReflectionDenoisePipeline(), nullptr);
    EXPECT_EQ(reflectionDenoiseDesc.numRenderTargets, 1u);
    EXPECT_EQ(reflectionDenoiseDesc.renderTargetFormats[0], RVX::RHIFormat::RGBA8_UNORM);
    EXPECT_EQ(reflectionDenoiseDesc.depthStencilFormat, RVX::RHIFormat::Unknown);
    EXPECT_FALSE(reflectionDenoiseDesc.depthStencilState.depthTestEnable);
    EXPECT_FALSE(reflectionDenoiseDesc.depthStencilState.depthWriteEnable);
    EXPECT_NE(reflectionDenoiseDesc.vertexShader, nullptr);
    EXPECT_NE(reflectionDenoiseDesc.pixelShader, nullptr);
    EXPECT_TRUE(reflectionDenoiseDesc.inputLayout.elements.empty());

    ASSERT_NE(cache.GetGTAOSurfacePipeline(), nullptr);
    EXPECT_EQ(gtaoSurfaceDesc.numRenderTargets, 1u);
    EXPECT_EQ(gtaoSurfaceDesc.renderTargetFormats[0], RVX::RHIFormat::R32_FLOAT);
    EXPECT_EQ(gtaoSurfaceDesc.depthStencilFormat, RVX::RHIFormat::Unknown);
    EXPECT_FALSE(gtaoSurfaceDesc.depthStencilState.depthTestEnable);
    EXPECT_FALSE(gtaoSurfaceDesc.depthStencilState.depthWriteEnable);
    EXPECT_NE(gtaoSurfaceDesc.vertexShader, nullptr);
    EXPECT_NE(gtaoSurfaceDesc.pixelShader, nullptr);
    EXPECT_TRUE(gtaoSurfaceDesc.inputLayout.elements.empty());

    const std::array<std::pair<RVX::RHIPipeline*, const RVX::RHIGraphicsPipelineDesc*>, 4>
        gtaoVisibilityPipelines = {{
            {cache.GetGTAOHorizonPipeline(), &gtaoHorizonDesc},
            {cache.GetGTAOBilateralHorizontalPipeline(), &gtaoBilateralHorizontalDesc},
            {cache.GetGTAOBilateralVerticalPipeline(), &gtaoBilateralVerticalDesc},
            {cache.GetGTAOTemporalPipeline(), &gtaoTemporalDesc},
        }};
    for (const auto& [pipeline, desc] : gtaoVisibilityPipelines)
    {
        ASSERT_NE(pipeline, nullptr);
        ASSERT_NE(desc, nullptr);
        EXPECT_EQ(desc->numRenderTargets, 1u);
        EXPECT_EQ(desc->renderTargetFormats[0], RVX::RHIFormat::R8_UNORM);
        EXPECT_EQ(desc->depthStencilFormat, RVX::RHIFormat::Unknown);
        EXPECT_FALSE(desc->depthStencilState.depthTestEnable);
        EXPECT_FALSE(desc->depthStencilState.depthWriteEnable);
        EXPECT_NE(desc->vertexShader, nullptr);
        EXPECT_NE(desc->pixelShader, nullptr);
        EXPECT_TRUE(desc->inputLayout.elements.empty());
    }

    ASSERT_NE(cache.GetOpaqueSceneColorPyramidPipeline(
                  RVX::RHIFormat::RGBA16_FLOAT),
              nullptr);
    EXPECT_STREQ(opaqueSceneColorPyramidDesc.debugName,
                 "OpaqueSceneColorPyramidPipeline");
    EXPECT_EQ(opaqueSceneColorPyramidDesc.numRenderTargets, 1u);
    EXPECT_EQ(opaqueSceneColorPyramidDesc.renderTargetFormats[0],
              RVX::RHIFormat::RGBA16_FLOAT);
    EXPECT_EQ(opaqueSceneColorPyramidDesc.depthStencilFormat,
              RVX::RHIFormat::Unknown);
    EXPECT_FALSE(opaqueSceneColorPyramidDesc.depthStencilState.depthTestEnable);
    EXPECT_FALSE(opaqueSceneColorPyramidDesc.depthStencilState.depthWriteEnable);
    EXPECT_NE(opaqueSceneColorPyramidDesc.vertexShader, nullptr);
    EXPECT_NE(opaqueSceneColorPyramidDesc.pixelShader, nullptr);
    EXPECT_TRUE(opaqueSceneColorPyramidDesc.inputLayout.elements.empty());

    const std::array<std::pair<RVX::RHIPipeline*, const RVX::RHIGraphicsPipelineDesc*>, 2>
        ssrHiZPipelines = {{
            {cache.GetSSRHiZBasePipeline(), &ssrHiZBaseDesc},
            {cache.GetSSRHiZReducePipeline(), &ssrHiZReduceDesc},
        }};
    for (const auto& [pipeline, desc] : ssrHiZPipelines)
    {
        ASSERT_NE(pipeline, nullptr);
        ASSERT_NE(desc, nullptr);
        EXPECT_EQ(desc->numRenderTargets, 1u);
        EXPECT_EQ(desc->renderTargetFormats[0], RVX::RHIFormat::R32_FLOAT);
        EXPECT_EQ(desc->depthStencilFormat, RVX::RHIFormat::Unknown);
        EXPECT_FALSE(desc->depthStencilState.depthTestEnable);
        EXPECT_FALSE(desc->depthStencilState.depthWriteEnable);
        EXPECT_NE(desc->vertexShader, nullptr);
        EXPECT_NE(desc->pixelShader, nullptr);
        EXPECT_TRUE(desc->inputLayout.elements.empty());
    }

    const std::array<std::pair<RVX::RHIPipeline*, const RVX::RHIGraphicsPipelineDesc*>, 2>
        ssrReflectionPipelines = {{
            {cache.GetSSRTracePipeline(), &ssrTraceDesc},
            {cache.GetSSRResolvePipeline(), &ssrResolveDesc},
        }};
    for (const auto& [pipeline, desc] : ssrReflectionPipelines)
    {
        ASSERT_NE(pipeline, nullptr);
        ASSERT_NE(desc, nullptr);
        EXPECT_EQ(desc->numRenderTargets, 2u);
        EXPECT_EQ(desc->renderTargetFormats[0], RVX::RHIFormat::RGBA16_FLOAT);
        EXPECT_EQ(desc->renderTargetFormats[1], RVX::RHIFormat::R8_UNORM);
        EXPECT_EQ(desc->depthStencilFormat, RVX::RHIFormat::Unknown);
        EXPECT_FALSE(desc->depthStencilState.depthTestEnable);
        EXPECT_FALSE(desc->depthStencilState.depthWriteEnable);
        EXPECT_NE(desc->vertexShader, nullptr);
        EXPECT_NE(desc->pixelShader, nullptr);
        EXPECT_TRUE(desc->inputLayout.elements.empty());
    }

    ASSERT_NE(cache.GetVignettePipeline(), nullptr);
    EXPECT_EQ(vignetteDesc.numRenderTargets, 1u);
    EXPECT_EQ(vignetteDesc.renderTargetFormats[0], RVX::RHIFormat::RGBA8_UNORM);
    EXPECT_EQ(vignetteDesc.depthStencilFormat, RVX::RHIFormat::Unknown);
    EXPECT_FALSE(vignetteDesc.depthStencilState.depthTestEnable);
    EXPECT_FALSE(vignetteDesc.depthStencilState.depthWriteEnable);
    EXPECT_NE(vignetteDesc.vertexShader, nullptr);
    EXPECT_NE(vignetteDesc.pixelShader, nullptr);
    EXPECT_TRUE(vignetteDesc.inputLayout.elements.empty());

    ASSERT_NE(cache.GetFilmGrainPipeline(), nullptr);
    EXPECT_EQ(filmGrainDesc.numRenderTargets, 1u);
    EXPECT_EQ(filmGrainDesc.renderTargetFormats[0], RVX::RHIFormat::RGBA8_UNORM);
    EXPECT_EQ(filmGrainDesc.depthStencilFormat, RVX::RHIFormat::Unknown);
    EXPECT_FALSE(filmGrainDesc.depthStencilState.depthTestEnable);
    EXPECT_FALSE(filmGrainDesc.depthStencilState.depthWriteEnable);
    EXPECT_NE(filmGrainDesc.vertexShader, nullptr);
    EXPECT_NE(filmGrainDesc.pixelShader, nullptr);
    EXPECT_TRUE(filmGrainDesc.inputLayout.elements.empty());

    ASSERT_NE(cache.GetFXAAPipeline(), nullptr);
    EXPECT_EQ(fxaaDesc.numRenderTargets, 1u);
    EXPECT_EQ(fxaaDesc.renderTargetFormats[0], RVX::RHIFormat::RGBA8_UNORM);
    EXPECT_EQ(fxaaDesc.depthStencilFormat, RVX::RHIFormat::Unknown);
    EXPECT_FALSE(fxaaDesc.depthStencilState.depthTestEnable);
    EXPECT_FALSE(fxaaDesc.depthStencilState.depthWriteEnable);
    EXPECT_NE(fxaaDesc.vertexShader, nullptr);
    EXPECT_NE(fxaaDesc.pixelShader, nullptr);
    EXPECT_TRUE(fxaaDesc.inputLayout.elements.empty());

    ASSERT_NE(cache.GetColorGradingPipeline(), nullptr);
    EXPECT_EQ(colorGradingDesc.numRenderTargets, 1u);
    EXPECT_EQ(colorGradingDesc.renderTargetFormats[0], RVX::RHIFormat::RGBA8_UNORM);
    EXPECT_EQ(colorGradingDesc.depthStencilFormat, RVX::RHIFormat::Unknown);
    EXPECT_FALSE(colorGradingDesc.depthStencilState.depthTestEnable);
    EXPECT_FALSE(colorGradingDesc.depthStencilState.depthWriteEnable);
    EXPECT_NE(colorGradingDesc.vertexShader, nullptr);
    EXPECT_NE(colorGradingDesc.pixelShader, nullptr);
    EXPECT_TRUE(colorGradingDesc.inputLayout.elements.empty());

    ASSERT_NE(cache.GetChromaticAberrationPipeline(), nullptr);
    EXPECT_EQ(chromaticAberrationDesc.numRenderTargets, 1u);
    EXPECT_EQ(chromaticAberrationDesc.renderTargetFormats[0], RVX::RHIFormat::RGBA8_UNORM);
    EXPECT_EQ(chromaticAberrationDesc.depthStencilFormat, RVX::RHIFormat::Unknown);
    EXPECT_FALSE(chromaticAberrationDesc.depthStencilState.depthTestEnable);
    EXPECT_FALSE(chromaticAberrationDesc.depthStencilState.depthWriteEnable);
    EXPECT_NE(chromaticAberrationDesc.vertexShader, nullptr);
    EXPECT_NE(chromaticAberrationDesc.pixelShader, nullptr);
    EXPECT_TRUE(chromaticAberrationDesc.inputLayout.elements.empty());

    ASSERT_NE(cache.GetScreenSpaceOutlinePipeline(
                  RVX::RHIFormat::RGBA16_FLOAT),
              nullptr);
    ASSERT_NE(cache.GetScreenSpaceOutlineLayout(), nullptr);
    ASSERT_NE(cache.GetScreenSpaceOutlineSetLayout(), nullptr);
    EXPECT_STREQ(screenSpaceOutlineDesc.debugName,
                 "ScreenSpaceOutlinePipeline");
    EXPECT_EQ(screenSpaceOutlineDesc.numRenderTargets, 1u);
    EXPECT_EQ(screenSpaceOutlineDesc.renderTargetFormats[0],
              RVX::RHIFormat::RGBA16_FLOAT);
    EXPECT_EQ(screenSpaceOutlineDesc.depthStencilFormat,
              RVX::RHIFormat::Unknown);
    EXPECT_FALSE(screenSpaceOutlineDesc.depthStencilState.depthTestEnable);
    EXPECT_FALSE(screenSpaceOutlineDesc.depthStencilState.depthWriteEnable);
    EXPECT_NE(screenSpaceOutlineDesc.vertexShader, nullptr);
    EXPECT_NE(screenSpaceOutlineDesc.pixelShader, nullptr);
    EXPECT_TRUE(screenSpaceOutlineDesc.inputLayout.elements.empty());

    ASSERT_NE(cache.GetScreenSpaceOutlineVerifierPipeline(
                  RVX::RHIFormat::R8_UNORM),
              nullptr);
    EXPECT_EQ(cache.GetScreenSpaceOutlineVerifierPipeline(
                  RVX::RHIFormat::RGBA16_FLOAT),
              nullptr);
    ASSERT_NE(cache.GetScreenSpaceOutlineVerifierLayout(), nullptr);
    ASSERT_NE(cache.GetScreenSpaceOutlineVerifierSetLayout(), nullptr);
    EXPECT_STREQ(screenSpaceOutlineVerifierDesc.debugName,
                 "ScreenSpaceOutlineVerifierPipeline");
    EXPECT_EQ(screenSpaceOutlineVerifierDesc.numRenderTargets, 1u);
    EXPECT_EQ(screenSpaceOutlineVerifierDesc.renderTargetFormats[0],
              RVX::RHIFormat::R8_UNORM);
    EXPECT_EQ(screenSpaceOutlineVerifierDesc.depthStencilFormat,
              RVX::RHIFormat::Unknown);
    EXPECT_FALSE(screenSpaceOutlineVerifierDesc.depthStencilState.depthTestEnable);
    EXPECT_FALSE(screenSpaceOutlineVerifierDesc.depthStencilState.depthWriteEnable);
    EXPECT_NE(screenSpaceOutlineVerifierDesc.vertexShader, nullptr);
    EXPECT_NE(screenSpaceOutlineVerifierDesc.pixelShader, nullptr);
    EXPECT_TRUE(screenSpaceOutlineVerifierDesc.inputLayout.elements.empty());

    const auto outlineVerifierSetLayoutIt = std::find_if(
        device.capturedSetLayouts.begin(), device.capturedSetLayouts.end(),
        [](const RVX::RHIDescriptorSetLayoutDesc& desc)
        {
            return desc.debugName && std::string(desc.debugName) ==
                "ScreenSpaceOutlineVerifierSetLayout";
        });
    ASSERT_NE(outlineVerifierSetLayoutIt, device.capturedSetLayouts.end());
    ASSERT_EQ(outlineVerifierSetLayoutIt->entries.size(), 6u);
    const std::array<RVX::RHIBindingType, 6> outlineVerifierBindingTypes = {{
        RVX::RHIBindingType::UniformBuffer,
        RVX::RHIBindingType::SampledTexture,
        RVX::RHIBindingType::SampledTexture,
        RVX::RHIBindingType::SampledTexture,
        RVX::RHIBindingType::ShaderResourceBuffer,
        RVX::RHIBindingType::Sampler,
    }};
    for (size_t binding = 0; binding < outlineVerifierBindingTypes.size(); ++binding)
    {
        EXPECT_EQ(outlineVerifierSetLayoutIt->entries[binding].binding,
                  static_cast<uint32_t>(binding));
        EXPECT_EQ(outlineVerifierSetLayoutIt->entries[binding].type,
                  outlineVerifierBindingTypes[binding]);
        EXPECT_TRUE(RVX::HasFlag(
            outlineVerifierSetLayoutIt->entries[binding].visibility,
            RVX::RHIShaderStage::Pixel));
    }

    ASSERT_NE(cache.GetUIPipeline(), nullptr);
    ASSERT_NE(cache.GetUILayout(), nullptr);
    ASSERT_NE(cache.GetUITextureSetLayout(), nullptr);
    EXPECT_STREQ(uiDesc.debugName, "UIPipeline");
    EXPECT_EQ(uiDesc.numRenderTargets, 1u);
    EXPECT_EQ(uiDesc.renderTargetFormats[0], RVX::RHIFormat::RGBA8_UNORM);
    EXPECT_EQ(uiDesc.depthStencilFormat, RVX::RHIFormat::Unknown);
    EXPECT_FALSE(uiDesc.depthStencilState.depthTestEnable);
    EXPECT_FALSE(uiDesc.depthStencilState.depthWriteEnable);
    EXPECT_NE(uiDesc.vertexShader, nullptr);
    EXPECT_NE(uiDesc.pixelShader, nullptr);
    EXPECT_TRUE(uiDesc.blendState.renderTargets[0].blendEnable);
    EXPECT_EQ(uiDesc.blendState.renderTargets[0].srcColorBlend, RVX::RHIBlendFactor::SrcAlpha);
    EXPECT_EQ(uiDesc.blendState.renderTargets[0].dstColorBlend, RVX::RHIBlendFactor::InvSrcAlpha);
    ASSERT_EQ(uiDesc.inputLayout.elements.size(), 3u);
    EXPECT_STREQ(uiDesc.inputLayout.elements[0].semanticName, "POSITION");
    EXPECT_EQ(uiDesc.inputLayout.elements[0].format, RVX::RHIFormat::RG32_FLOAT);
    EXPECT_EQ(uiDesc.inputLayout.elements[0].inputSlot, 0u);
    EXPECT_STREQ(uiDesc.inputLayout.elements[1].semanticName, "TEXCOORD");
    EXPECT_EQ(uiDesc.inputLayout.elements[1].format, RVX::RHIFormat::RG32_FLOAT);
    EXPECT_EQ(uiDesc.inputLayout.elements[1].inputSlot, 0u);
    EXPECT_STREQ(uiDesc.inputLayout.elements[2].semanticName, "COLOR");
    EXPECT_EQ(uiDesc.inputLayout.elements[2].format, RVX::RHIFormat::RGBA32_FLOAT);
    EXPECT_EQ(uiDesc.inputLayout.elements[2].inputSlot, 0u);

    auto uiSetLayoutIt = std::find_if(device.capturedSetLayouts.begin(),
                                      device.capturedSetLayouts.end(),
                                      [](const RVX::RHIDescriptorSetLayoutDesc& desc)
                                      {
                                          return desc.debugName &&
                                                 std::string(desc.debugName) == "UITextureSetLayout";
                                      });
    ASSERT_NE(uiSetLayoutIt, device.capturedSetLayouts.end());
    ASSERT_EQ(uiSetLayoutIt->entries.size(), 2u);
    EXPECT_EQ(uiSetLayoutIt->entries[0].binding, 0u);
    EXPECT_EQ(uiSetLayoutIt->entries[0].type, RVX::RHIBindingType::SampledTexture);
    EXPECT_TRUE(RVX::HasFlag(uiSetLayoutIt->entries[0].visibility, RVX::RHIShaderStage::Pixel));
    EXPECT_EQ(uiSetLayoutIt->entries[1].binding, 1u);
    EXPECT_EQ(uiSetLayoutIt->entries[1].type, RVX::RHIBindingType::Sampler);
    EXPECT_TRUE(RVX::HasFlag(uiSetLayoutIt->entries[1].visibility, RVX::RHIShaderStage::Pixel));

    auto uiPipelineLayoutIt = std::find_if(device.capturedPipelineLayoutDescs.begin(),
                                           device.capturedPipelineLayoutDescs.end(),
                                           [](const RVX::RHIPipelineLayoutDesc& desc)
                                           {
                                               return desc.debugName &&
                                                      std::string(desc.debugName) == "UIPipelineLayout";
                                           });
    ASSERT_NE(uiPipelineLayoutIt, device.capturedPipelineLayoutDescs.end());
    ASSERT_EQ(uiPipelineLayoutIt->setLayouts.size(), 1u);
    EXPECT_EQ(uiPipelineLayoutIt->setLayouts[0], cache.GetUITextureSetLayout());
    EXPECT_EQ(uiPipelineLayoutIt->pushConstantSize, 16u);
    EXPECT_TRUE(RVX::HasFlag(uiPipelineLayoutIt->pushConstantStages, RVX::RHIShaderStage::Vertex));
    EXPECT_TRUE(RVX::HasFlag(uiPipelineLayoutIt->pushConstantStages, RVX::RHIShaderStage::Pixel));
}

TEST_F(PipelineCacheValidationFixture,
       GPUSceneRasterUsesIndependentObjectSetAndPurposeSeparatedPipelines)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()))
        << cache.GetLastError();

    ASSERT_NE(cache.GetDefaultLayout(), nullptr);
    ASSERT_NE(cache.GetObjectSetLayout(), nullptr);
    ASSERT_TRUE(cache.IsGPUSceneRasterReady());
    ASSERT_NE(cache.GetGPUSceneRasterLayout(), nullptr);
    ASSERT_NE(cache.GetGPUSceneRasterObjectSetLayout(), nullptr);
    EXPECT_NE(cache.GetDefaultLayout(), cache.GetGPUSceneRasterLayout());
    EXPECT_NE(cache.GetObjectSetLayout(), cache.GetGPUSceneRasterObjectSetLayout());

    const auto gpuSceneLayoutIt = std::find_if(
        device.capturedSetLayouts.begin(), device.capturedSetLayouts.end(),
        [](const RVX::RHIDescriptorSetLayoutDesc& desc)
        {
            return desc.debugName &&
                   std::string(desc.debugName) == "GPUSceneRasterObjectSetLayout";
        });
    ASSERT_NE(gpuSceneLayoutIt, device.capturedSetLayouts.end());
    ASSERT_EQ(4u, gpuSceneLayoutIt->entries.size());
    const RVX::RHIBindingLayoutEntry* objectConstants = FindBinding(*gpuSceneLayoutIt, 0u);
    ASSERT_NE(objectConstants, nullptr);
    EXPECT_EQ(RVX::RHIBindingType::DynamicUniformBuffer, objectConstants->type);
    EXPECT_TRUE(objectConstants->isDynamic);
    EXPECT_TRUE(RVX::HasFlag(objectConstants->visibility, RVX::RHIShaderStage::Vertex));
    EXPECT_TRUE(RVX::HasFlag(objectConstants->visibility, RVX::RHIShaderStage::Pixel));
    for (RVX::uint32 binding = 1u; binding <= 3u; ++binding)
    {
        const RVX::RHIBindingLayoutEntry* entry = FindBinding(*gpuSceneLayoutIt, binding);
        ASSERT_NE(entry, nullptr);
        EXPECT_EQ(RVX::RHIBindingType::ShaderResourceBuffer, entry->type);
        EXPECT_EQ(RVX::RHIShaderStage::Vertex, entry->visibility);
        EXPECT_EQ(RVX::RHIResourceDataVolatility::StableWhileBound,
                  entry->resourceDataVolatility);
    }

    const auto& directObjectEntries = cache.GetObjectSetLayout()->GetEntries();
    ASSERT_EQ(4u, directObjectEntries.size());
    EXPECT_NE(nullptr, FindBinding(*gpuSceneLayoutIt, 2u));
    for (RVX::uint32 binding = 2u; binding <= 3u; ++binding)
    {
        const auto entry = std::find_if(
            directObjectEntries.begin(),
            directObjectEntries.end(),
            [binding](const RVX::RHIBindingLayoutEntry& candidate)
            {
                return candidate.binding == binding;
            });
        ASSERT_NE(entry, directObjectEntries.end());
        EXPECT_EQ(RVX::RHIBindingType::ShaderResourceBuffer, entry->type);
        EXPECT_EQ(RVX::RHIShaderStage::Vertex, entry->visibility);
    }

    const size_t preGPUScenePipelineCount = device.capturedGraphicsPipelines.size();
    RVX::RHIPipeline* opaque = cache.GetGPUScenePipelineForVariant(
        RVX::MaterialPipelineVariant::Opaque, RVX::RHIFormat::RGBA8_UNORM);
    ASSERT_NE(opaque, nullptr);
    const RVX::uint64 opaqueHash = cache.GetStats().lastPipelineStateHash;
    RVX::RHIPipeline* masked = cache.GetGPUScenePipelineForVariant(
        RVX::MaterialPipelineVariant::Masked, RVX::RHIFormat::RGBA8_UNORM);
    ASSERT_NE(masked, nullptr);
    const RVX::uint64 maskedHash = cache.GetStats().lastPipelineStateHash;
    RVX::RHIPipeline* depth = cache.GetGPUSceneDepthOnlyPipeline();
    ASSERT_NE(depth, nullptr);
    const RVX::uint64 depthHash = cache.GetStats().lastPipelineStateHash;
    EXPECT_EQ(nullptr, cache.GetGPUScenePipelineForVariant(
                           RVX::MaterialPipelineVariant::Transparent,
                           RVX::RHIFormat::RGBA8_UNORM));
    EXPECT_NE(opaqueHash, maskedHash);
    EXPECT_NE(opaqueHash, depthHash);
    EXPECT_NE(maskedHash, depthHash);
    ASSERT_EQ(preGPUScenePipelineCount + 3u, device.capturedGraphicsPipelines.size());

    const auto& opaqueDesc = device.capturedGraphicsPipelines[preGPUScenePipelineCount];
    const auto& maskedDesc = device.capturedGraphicsPipelines[preGPUScenePipelineCount + 1u];
    const auto& depthDesc = device.capturedGraphicsPipelines[preGPUScenePipelineCount + 2u];
    EXPECT_EQ(cache.GetGPUSceneRasterLayout(), opaqueDesc.pipelineLayout);
    EXPECT_EQ(cache.GetGPUSceneRasterLayout(), maskedDesc.pipelineLayout);
    EXPECT_EQ(cache.GetGPUSceneRasterLayout(), depthDesc.pipelineLayout);
    EXPECT_STREQ("GPUSceneOpaquePipeline", opaqueDesc.debugName);
    EXPECT_STREQ("GPUSceneMaskedPipeline", maskedDesc.debugName);
    EXPECT_STREQ("GPUSceneDepthOnlyPipeline", depthDesc.debugName);
    EXPECT_NE(nullptr, opaqueDesc.pixelShader);
    EXPECT_NE(nullptr, maskedDesc.pixelShader);
    EXPECT_EQ(nullptr, depthDesc.pixelShader);
    ASSERT_FALSE(opaqueDesc.inputLayout.elements.empty());
    const auto instanceElement = std::find_if(
        opaqueDesc.inputLayout.elements.begin(), opaqueDesc.inputLayout.elements.end(),
        [](const RVX::RHIInputElement& element)
        {
            return std::string(element.semanticName) == "INSTANCE_INDEX";
        });
    ASSERT_NE(instanceElement, opaqueDesc.inputLayout.elements.end());
    EXPECT_EQ(6u, instanceElement->inputSlot);
    EXPECT_TRUE(instanceElement->perInstance);
    EXPECT_EQ(1u, instanceElement->instanceDataStepRate);
}

TEST_F(PipelineCacheValidationFixture,
       GPUSceneRasterShaderPermutationFailureLeavesBaseCacheUsable)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    GPUSceneDepthPermutationRejectingPipelineCache cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()))
        << cache.GetLastError();
    ExpectGPUSceneRasterUnavailablePreservesBaseCache(cache, "DepthOnly");

    cache.Shutdown();
    EXPECT_TRUE(cache.GetGPUSceneRasterUnavailableReason().empty());
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()))
        << cache.GetLastError();
    ExpectGPUSceneRasterUnavailablePreservesBaseCache(cache, "DepthOnly");
}

TEST_F(PipelineCacheValidationFixture,
       GPUSceneRasterLayoutFailureLeavesBaseCacheUsableAndCanRetry)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    device.rejectGPUSceneRasterObjectSetLayout = true;
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()))
        << cache.GetLastError();
    ExpectGPUSceneRasterUnavailablePreservesBaseCache(
        cache, "object descriptor layout");

    cache.Shutdown();
    EXPECT_TRUE(cache.GetGPUSceneRasterUnavailableReason().empty());
    device.rejectGPUSceneRasterObjectSetLayout = false;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()))
        << cache.GetLastError();
    EXPECT_TRUE(cache.IsGPUSceneRasterReady());
    EXPECT_TRUE(cache.GetGPUSceneRasterUnavailableReason().empty());
    EXPECT_NE(nullptr, cache.GetGPUSceneRasterLayout());
    EXPECT_NE(nullptr, cache.GetGPUSceneRasterObjectSetLayout());
    EXPECT_NE(nullptr, cache.GetOpaquePipeline());
    EXPECT_NE(nullptr, cache.GetGPUDrivenPipelineForVariant(
                           RVX::MaterialPipelineVariant::Opaque,
                           RVX::RHIFormat::RGBA8_UNORM));
    EXPECT_TRUE(cache.GetLastError().empty());
}

TEST_F(PipelineCacheValidationFixture, ReverseZOptInChangesDepthCompareAndClearConvention)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    PipelineCacheForValidation cache;
    RVX::PipelineCacheConfig config;
    config.reverseZ = true;
    cache.SetConfig(config);

    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();
    EXPECT_EQ(cache.GetDepthClearValue(), 0.0f);
    EXPECT_EQ(RVX::PipelineCache::GetDepthClearValue(true), 0.0f);
    EXPECT_EQ(RVX::PipelineCache::GetDepthClearValue(false), 1.0f);

    ASSERT_GE(device.capturedGraphicsPipelines.size(), 11u);
    const auto& opaqueDesc = device.capturedGraphicsPipelines[0];
    const auto& transparentDesc = device.capturedGraphicsPipelines[2];
    const auto& depthOnlyDesc = device.capturedGraphicsPipelines[3];
    const auto& skyboxDesc = device.capturedGraphicsPipelines[4];

    EXPECT_EQ(opaqueDesc.depthStencilState.depthCompareOp, RVX::RHICompareOp::GreaterEqual);
    EXPECT_TRUE(opaqueDesc.depthStencilState.depthWriteEnable);

    EXPECT_EQ(transparentDesc.depthStencilState.depthCompareOp, RVX::RHICompareOp::GreaterEqual);
    EXPECT_FALSE(transparentDesc.depthStencilState.depthWriteEnable);

    EXPECT_EQ(depthOnlyDesc.depthStencilState.depthCompareOp, RVX::RHICompareOp::GreaterEqual);
    EXPECT_TRUE(depthOnlyDesc.depthStencilState.depthWriteEnable);

    EXPECT_EQ(skyboxDesc.depthStencilState.depthCompareOp, RVX::RHICompareOp::GreaterEqual);
    EXPECT_FALSE(skyboxDesc.depthStencilState.depthWriteEnable);
}

TEST_F(PipelineCacheValidationFixture,
       LocalShadowCasterPipelinesRemainForwardZWhenMainViewUsesReverseZ)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    PipelineCacheForValidation cache;
    RVX::PipelineCacheConfig config;
    config.reverseZ = true;
    config.depthStencilFormat = RVX::RHIFormat::D24_UNORM_S8_UINT;
    cache.SetConfig(config);
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()))
        << cache.GetLastError();

    // The camera stays reverse-Z. Directional and local shadow casters
    // use their own forward projections, with distinct depth comparisons.
    // This does not enable reverse-camera directional shadow sampling.
    EXPECT_FLOAT_EQ(0.0f, cache.GetDepthClearValue());
    EXPECT_FLOAT_EQ(1.0f, RVX::RVX_LOCAL_SHADOW_CLEAR_DEPTH);
    EXPECT_FLOAT_EQ(0.0f, RVX::RVX_LOCAL_SHADOW_NEAR_DEVICE_DEPTH);
    EXPECT_FLOAT_EQ(1.0f, RVX::RVX_LOCAL_SHADOW_FAR_DEVICE_DEPTH);
    EXPECT_EQ(RVX::RHICompareOp::LessEqual,
              RVX::RVX_LOCAL_SHADOW_DEPTH_COMPARE);

    RVX::ShadowDepthBiasState bias;
    const size_t initialPipelineCount =
        device.capturedGraphicsPipelines.size();
    RVX::RHIPipeline* const directional = cache.GetShadowDepthPipeline(
        bias,
        RVX::DefaultLitDirectVertexInputMode::Rigid,
        RVX::MaterialCullMode::Back);
    ASSERT_NE(nullptr, directional);
    ASSERT_EQ(initialPipelineCount + 1u,
              device.capturedGraphicsPipelines.size());
    const RVX::RHIGraphicsPipelineDesc directionalDesc =
        device.capturedGraphicsPipelines.back();
    const RVX::uint64 directionalHash =
        cache.GetStats().lastPipelineStateHash;
    EXPECT_STREQ("ShadowDepthPipeline", directionalDesc.debugName);
    EXPECT_EQ(RVX::RHIFormat::D24_UNORM_S8_UINT,
              directionalDesc.depthStencilFormat);
    EXPECT_EQ(RVX::RHICompareOp::Less,
              directionalDesc.depthStencilState.depthCompareOp);
    EXPECT_TRUE(directionalDesc.depthStencilState.depthWriteEnable);

    RVX::RHIPipeline* const rigidLocal = cache.GetLocalShadowDepthPipeline(
        bias,
        RVX::DefaultLitDirectVertexInputMode::Rigid,
        RVX::MaterialCullMode::Back);
    ASSERT_NE(nullptr, rigidLocal);
    ASSERT_EQ(initialPipelineCount + 2u,
              device.capturedGraphicsPipelines.size());
    const RVX::RHIGraphicsPipelineDesc& rigidLocalDesc =
        device.capturedGraphicsPipelines.back();
    EXPECT_NE(directional, rigidLocal);
    EXPECT_NE(directionalHash, cache.GetStats().lastPipelineStateHash);
    EXPECT_STREQ("LocalShadowDepthPipeline", rigidLocalDesc.debugName);
    EXPECT_EQ(RVX::RHIFormat::D32_FLOAT,
              rigidLocalDesc.depthStencilFormat);
    EXPECT_EQ(RVX::RHICompareOp::LessEqual,
              rigidLocalDesc.depthStencilState.depthCompareOp);
    EXPECT_TRUE(rigidLocalDesc.depthStencilState.depthWriteEnable);

    RVX::RHIPipeline* const maskedLocal =
        cache.GetMaskedLocalShadowDepthPipeline(
            bias,
            RVX::DefaultLitDirectVertexInputMode::Rigid,
            RVX::MaterialCullMode::Back);
    ASSERT_NE(nullptr, maskedLocal);
    ASSERT_EQ(initialPipelineCount + 3u,
              device.capturedGraphicsPipelines.size());
    const RVX::RHIGraphicsPipelineDesc& maskedLocalDesc =
        device.capturedGraphicsPipelines.back();
    EXPECT_STREQ("MaskedLocalShadowDepthPipeline",
                 maskedLocalDesc.debugName);
    EXPECT_EQ(RVX::RHIFormat::D32_FLOAT,
              maskedLocalDesc.depthStencilFormat);
    EXPECT_EQ(RVX::RHICompareOp::LessEqual,
              maskedLocalDesc.depthStencilState.depthCompareOp);
    EXPECT_TRUE(maskedLocalDesc.depthStencilState.depthWriteEnable);

    RVX::RHIPipeline* const instancedLocal =
        cache.GetInstancedLocalShadowDepthPipeline(
            bias, RVX::MaterialCullMode::Back);
    ASSERT_NE(nullptr, instancedLocal);
    ASSERT_EQ(initialPipelineCount + 4u,
              device.capturedGraphicsPipelines.size());
    const RVX::RHIGraphicsPipelineDesc& instancedLocalDesc =
        device.capturedGraphicsPipelines.back();
    EXPECT_STREQ("InstancedLocalShadowDepthPipeline",
                 instancedLocalDesc.debugName);
    EXPECT_EQ(RVX::RHIFormat::D32_FLOAT,
              instancedLocalDesc.depthStencilFormat);
    EXPECT_EQ(RVX::RHICompareOp::LessEqual,
              instancedLocalDesc.depthStencilState.depthCompareOp);
    EXPECT_TRUE(instancedLocalDesc.depthStencilState.depthWriteEnable);

    const auto checkDirectional = [&](RVX::RHIPipeline* pipeline, size_t expected)
    {
        ASSERT_NE(nullptr, pipeline);
        ASSERT_EQ(initialPipelineCount + expected, device.capturedGraphicsPipelines.size());
        const auto& desc = device.capturedGraphicsPipelines.back();
        EXPECT_EQ(RVX::RHIFormat::D24_UNORM_S8_UINT, desc.depthStencilFormat);
        EXPECT_EQ(RVX::RHICompareOp::Less, desc.depthStencilState.depthCompareOp);
        EXPECT_TRUE(desc.depthStencilState.depthWriteEnable);
    };
    checkDirectional(cache.GetMaskedShadowDepthPipeline(
        bias, RVX::DefaultLitDirectVertexInputMode::Rigid, RVX::MaterialCullMode::Back), 5u);
    checkDirectional(cache.GetInstancedShadowDepthPipeline(bias, RVX::MaterialCullMode::Back), 6u);
    EXPECT_FLOAT_EQ(0.0f, cache.GetDepthClearValue());

    const std::string receiverSource = ReadTextFile(
        FindShaderDirectory() / "Include" / "LocalShadow.hlsli");
    EXPECT_NE(receiverSource.find("forward-Z [0,1]"),
              std::string::npos);
    EXPECT_NE(receiverSource.find("compareDepth <= storedDepth"),
              std::string::npos);

    const fs::path renderRoot = FindShaderDirectory().parent_path();
    const std::string localPassSource = ReadTextFile(
        renderRoot / "Private" / "Passes" / "LocalShadowPass.cpp");
    EXPECT_NE(localPassSource.find("RVX_LOCAL_SHADOW_CLEAR_DEPTH"),
              std::string::npos);
    const std::string shadowPassSource = ReadTextFile(
        renderRoot / "Private" / "Passes" / "ShadowPass.cpp");
    EXPECT_NE(shadowPassSource.find("pipelines.Resolve(ShadowDepthPipelineUsage::LocalForwardZ"),
              std::string::npos);
    const std::string shadowSelections = ReadTextFile(
        renderRoot / "Private" / "Passes" / "ShadowPipelineBatch.h");
    EXPECT_NE(shadowSelections.find("GetLocalShadowDepthPipeline("),
              std::string::npos);
    EXPECT_NE(shadowSelections.find("GetMaskedLocalShadowDepthPipeline("),
              std::string::npos);
    EXPECT_NE(shadowSelections.find("GetInstancedLocalShadowDepthPipeline("),
              std::string::npos);
    EXPECT_NE(shadowPassSource.find(
                  "planned.Bind(ctx, planned.localShadowPipeline, frameSet, bound)"),
              std::string::npos);
    EXPECT_NE(shadowPassSource.find("ctx.SetPipeline(selectedPipeline)"),
              std::string::npos);
    EXPECT_NE(shadowPassSource.find("planned.Bind(ctx, planned.pipeline, frameSet, bound)"),
              std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, ShadowDepthBiasStateSanitizesUnsafeValues)
{
    RVX::ShadowDepthBiasState unsafe;
    unsafe.constantBias = -0.0f;
    unsafe.slopeScaledBias = std::numeric_limits<float>::infinity();
    unsafe.biasClamp = std::numeric_limits<float>::quiet_NaN();

    RVX::ShadowDepthBiasState sanitized = RVX::PipelineCache::SanitizeShadowDepthBiasState(unsafe);
    EXPECT_FLOAT_EQ(sanitized.constantBias, 0.0f);
    EXPECT_FLOAT_EQ(sanitized.slopeScaledBias, 0.0f);
    EXPECT_FLOAT_EQ(sanitized.biasClamp, 0.0f);

    unsafe.constantBias = 50000.0f;
    unsafe.slopeScaledBias = 64.0f;
    unsafe.biasClamp = 2.0f;

    sanitized = RVX::PipelineCache::SanitizeShadowDepthBiasState(unsafe);
    EXPECT_FLOAT_EQ(sanitized.constantBias, 10000.0f);
    EXPECT_FLOAT_EQ(sanitized.slopeScaledBias, 16.0f);
    EXPECT_FLOAT_EQ(sanitized.biasClamp, 0.0f);
}

TEST_F(PipelineCacheValidationFixture, ShadowDepthPipelineUsesPurposeKeyAndSanitizedCasterBias)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();

    const size_t initialPipelineCount = device.capturedGraphicsPipelines.size();
    ASSERT_NE(cache.GetDepthOnlyPipeline(), nullptr);
    ASSERT_GT(initialPipelineCount, 3u);
    const RVX::RHIGraphicsPipelineDesc& genericDepthDesc = device.capturedGraphicsPipelines[3];
    EXPECT_FLOAT_EQ(genericDepthDesc.rasterizerState.depthBias, 0.0f);
    EXPECT_FLOAT_EQ(genericDepthDesc.rasterizerState.slopeScaledDepthBias, 0.0f);
    EXPECT_FLOAT_EQ(genericDepthDesc.rasterizerState.depthBiasClamp, 0.0f);

    RVX::ShadowDepthBiasState zeroBias;
    ASSERT_NE(cache.GetShadowDepthPipeline(zeroBias), nullptr);
    const RVX::uint64 zeroShadowHash = cache.GetStats().lastPipelineStateHash;
    ASSERT_EQ(device.capturedGraphicsPipelines.size(), initialPipelineCount + 1u);

    const RVX::RHIGraphicsPipelineDesc& zeroShadowDesc = device.capturedGraphicsPipelines.back();
    EXPECT_STREQ(zeroShadowDesc.debugName, "ShadowDepthPipeline");
    EXPECT_FLOAT_EQ(zeroShadowDesc.rasterizerState.depthBias, 0.0f);
    EXPECT_FLOAT_EQ(zeroShadowDesc.rasterizerState.slopeScaledDepthBias, 0.0f);
    EXPECT_FLOAT_EQ(zeroShadowDesc.rasterizerState.depthBiasClamp, 0.0f);

    RVX::ShadowDepthBiasState configuredBias;
    configuredBias.constantBias = 50000.0f;
    configuredBias.slopeScaledBias = 2.5f;
    configuredBias.biasClamp = 2.0f;
    ASSERT_NE(cache.GetShadowDepthPipeline(configuredBias), nullptr);
    const RVX::uint64 configuredShadowHash = cache.GetStats().lastPipelineStateHash;
    ASSERT_EQ(device.capturedGraphicsPipelines.size(), initialPipelineCount + 2u);
    EXPECT_NE(configuredShadowHash, zeroShadowHash);

    const RVX::RHIGraphicsPipelineDesc& configuredShadowDesc = device.capturedGraphicsPipelines.back();
    EXPECT_STREQ(configuredShadowDesc.debugName, "ShadowDepthPipeline");
    EXPECT_FLOAT_EQ(configuredShadowDesc.rasterizerState.depthBias, 10000.0f);
    EXPECT_FLOAT_EQ(configuredShadowDesc.rasterizerState.slopeScaledDepthBias, 2.5f);
    EXPECT_FLOAT_EQ(configuredShadowDesc.rasterizerState.depthBiasClamp, 0.0f);

    ASSERT_NE(cache.GetShadowDepthPipeline(configuredBias), nullptr);
    EXPECT_EQ(device.capturedGraphicsPipelines.size(), initialPipelineCount + 2u);
    EXPECT_EQ(cache.GetStats().lastPipelineStateHash, configuredShadowHash);
}

TEST_F(PipelineCacheValidationFixture, ManifestMissingIsColdInitAndSavesMetadata)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    TempDirectory temp("rvx_pipeline_manifest_cold");
    FakeDevice device;
    PipelineCacheForValidation cache;
    cache.SetConfig(ConfigWithManifest(temp.Path()));

    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();
    EXPECT_FALSE(cache.GetStats().manifestLoaded);
    EXPECT_FALSE(cache.GetStats().manifestValid);
    EXPECT_FALSE(cache.GetStats().manifestInvalidated);
    EXPECT_TRUE(fs::exists(temp.Path() / RVX::PipelineCache::GetManifestFileName()));

    const std::string manifest = ReadTextFile(temp.Path() / RVX::PipelineCache::GetManifestFileName());
    EXPECT_NE(manifest.find("version=29"), std::string::npos);
    EXPECT_NE(manifest.find(
                  "weightedBlendedOITAccumulationPixelShaderHash="),
              std::string::npos);
    EXPECT_NE(manifest.find(
                  "weightedBlendedOITCompositeVertexShaderHash="),
              std::string::npos);
    EXPECT_NE(manifest.find(
                  "weightedBlendedOITCompositePixelShaderHash="),
              std::string::npos);
    EXPECT_NE(manifest.find("skyboxVertexShaderHash="), std::string::npos);
    EXPECT_NE(manifest.find("skyboxPixelShaderHash="), std::string::npos);
    EXPECT_NE(manifest.find("skyboxPipelineHash="), std::string::npos);
    EXPECT_NE(manifest.find("fxaaVertexShaderHash="), std::string::npos);
    EXPECT_NE(manifest.find("fxaaPixelShaderHash="), std::string::npos);
    EXPECT_NE(manifest.find("fxaaPipelineHash="), std::string::npos);
    EXPECT_NE(manifest.find("taaVertexShaderHash="), std::string::npos);
    EXPECT_NE(manifest.find("taaResolvePixelShaderHash="), std::string::npos);
    EXPECT_EQ(manifest.find("taaHistoryStore" "PixelShaderHash="),
              std::string::npos);
    EXPECT_NE(manifest.find("taaResolvePipelineHash="), std::string::npos);
    EXPECT_EQ(manifest.find("taaHistoryStore" "PipelineHash="),
              std::string::npos);
    EXPECT_NE(manifest.find("opaqueSceneColorPyramidVertexShaderHash="),
              std::string::npos);
    EXPECT_NE(manifest.find("opaqueSceneColorPyramidPixelShaderHash="),
              std::string::npos);
    EXPECT_NE(manifest.find("opaqueSceneColorPyramidPipelineHash="),
              std::string::npos);
    EXPECT_NE(manifest.find("gtaoSurfacePixelShaderHash="), std::string::npos);
    EXPECT_NE(manifest.find("gtaoHorizonPixelShaderHash="), std::string::npos);
    EXPECT_NE(manifest.find("gtaoBilateralHorizontalPixelShaderHash="), std::string::npos);
    EXPECT_NE(manifest.find("gtaoBilateralVerticalPixelShaderHash="), std::string::npos);
    EXPECT_NE(manifest.find("gtaoTemporalPixelShaderHash="), std::string::npos);
    EXPECT_NE(manifest.find("ssrHiZBasePixelShaderHash="), std::string::npos);
    EXPECT_NE(manifest.find("ssrHiZReducePixelShaderHash="), std::string::npos);
    EXPECT_NE(manifest.find("ssrTracePixelShaderHash="), std::string::npos);
    EXPECT_NE(manifest.find("ssrResolvePixelShaderHash="), std::string::npos);
    EXPECT_NE(manifest.find("screenSpaceOutlinePixelShaderHash="),
              std::string::npos);
    EXPECT_NE(manifest.find("screenSpaceOutlineVerifierPixelShaderHash="),
              std::string::npos);
    EXPECT_NE(manifest.find("gtaoSurfacePipelineHash="), std::string::npos);
    EXPECT_NE(manifest.find("gtaoHorizonPipelineHash="), std::string::npos);
    EXPECT_NE(manifest.find("gtaoBilateralHorizontalPipelineHash="), std::string::npos);
    EXPECT_NE(manifest.find("gtaoBilateralVerticalPipelineHash="), std::string::npos);
    EXPECT_NE(manifest.find("gtaoTemporalPipelineHash="), std::string::npos);
    EXPECT_NE(manifest.find("ssrHiZBasePipelineHash="), std::string::npos);
    EXPECT_NE(manifest.find("ssrHiZReducePipelineHash="), std::string::npos);
    EXPECT_NE(manifest.find("ssrTracePipelineHash="), std::string::npos);
    EXPECT_NE(manifest.find("ssrResolvePipelineHash="), std::string::npos);
    EXPECT_NE(manifest.find("screenSpaceOutlinePipelineHash="),
              std::string::npos);
    EXPECT_NE(manifest.find("screenSpaceOutlineVerifierPipelineHash="),
              std::string::npos);
    EXPECT_NE(manifest.find("colorGradingVertexShaderHash="), std::string::npos);
    EXPECT_NE(manifest.find("colorGradingPixelShaderHash="), std::string::npos);
    EXPECT_NE(manifest.find("colorGradingPipelineHash="), std::string::npos);
    EXPECT_NE(manifest.find("chromaticAberrationVertexShaderHash="), std::string::npos);
    EXPECT_NE(manifest.find("chromaticAberrationPixelShaderHash="), std::string::npos);
    EXPECT_NE(manifest.find("chromaticAberrationPipelineHash="), std::string::npos);
    EXPECT_NE(manifest.find("vignetteVertexShaderHash="), std::string::npos);
    EXPECT_NE(manifest.find("vignettePixelShaderHash="), std::string::npos);
    EXPECT_NE(manifest.find("vignettePipelineHash="), std::string::npos);
    EXPECT_NE(manifest.find("filmGrainVertexShaderHash="), std::string::npos);
    EXPECT_NE(manifest.find("filmGrainPixelShaderHash="), std::string::npos);
    EXPECT_NE(manifest.find("filmGrainPipelineHash="), std::string::npos);
    EXPECT_NE(manifest.find("uiVertexShaderHash="), std::string::npos);
    EXPECT_NE(manifest.find("uiPixelShaderHash="), std::string::npos);
    EXPECT_NE(manifest.find("uiPipelineHash="), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, ManifestReloadsAsValidForSameInputs)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    TempDirectory temp("rvx_pipeline_manifest_reload");

    {
        FakeDevice device;
        PipelineCacheForValidation cache;
        cache.SetConfig(ConfigWithManifest(temp.Path()));
        ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();
    }

    FakeDevice device;
    PipelineCacheForValidation cache;
    cache.SetConfig(ConfigWithManifest(temp.Path()));
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();

    EXPECT_TRUE(cache.GetStats().manifestLoaded);
    EXPECT_TRUE(cache.GetStats().manifestValid);
    EXPECT_FALSE(cache.GetStats().manifestInvalidated);
}

TEST_F(PipelineCacheValidationFixture, ManifestRequiresEverySSRHashField)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    constexpr std::array<const char*, 8> requiredSSRFields = {
        "ssrHiZBasePixelShaderHash",
        "ssrHiZReducePixelShaderHash",
        "ssrTracePixelShaderHash",
        "ssrResolvePixelShaderHash",
        "ssrHiZBasePipelineHash",
        "ssrHiZReducePipelineHash",
        "ssrTracePipelineHash",
        "ssrResolvePipelineHash"};
    TempDirectory temp("rvx_pipeline_manifest_ssr_required");

    for (size_t index = 0; index < requiredSSRFields.size(); ++index)
    {
        const fs::path manifestDirectory =
            temp.Path() / ("field_" + std::to_string(index));
        const fs::path manifestPath =
            manifestDirectory / RVX::PipelineCache::GetManifestFileName();
        {
            FakeDevice device;
            PipelineCacheForValidation cache;
            cache.SetConfig(ConfigWithManifest(manifestDirectory));
            ASSERT_TRUE(cache.Initialize(
                &device, FindShaderDirectory().string()))
                << cache.GetLastError();
        }

        RemoveManifestField(manifestPath, requiredSSRFields[index]);

        FakeDevice device;
        PipelineCacheForValidation cache;
        cache.SetConfig(ConfigWithManifest(manifestDirectory));
        ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()))
            << cache.GetLastError();
        EXPECT_TRUE(cache.GetStats().manifestLoaded)
            << requiredSSRFields[index];
        EXPECT_FALSE(cache.GetStats().manifestValid)
            << requiredSSRFields[index];
        EXPECT_TRUE(cache.GetStats().manifestInvalidated)
            << requiredSSRFields[index];
        EXPECT_NE(ReadTextFile(manifestPath).find(
                      std::string(requiredSSRFields[index]) + "="),
                  std::string::npos)
            << requiredSSRFields[index];
    }
}

TEST_F(PipelineCacheValidationFixture,
       ManifestInvalidatesWhenAnySSRShaderOrPipelineHashChanges)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    constexpr std::array<const char*, 8> ssrHashFields = {
        "ssrHiZBasePixelShaderHash",
        "ssrHiZReducePixelShaderHash",
        "ssrTracePixelShaderHash",
        "ssrResolvePixelShaderHash",
        "ssrHiZBasePipelineHash",
        "ssrHiZReducePipelineHash",
        "ssrTracePipelineHash",
        "ssrResolvePipelineHash"};
    TempDirectory temp("rvx_pipeline_manifest_ssr_stale");
    const fs::path manifestPath =
        temp.Path() / RVX::PipelineCache::GetManifestFileName();

    {
        FakeDevice device;
        PipelineCacheForValidation cache;
        cache.SetConfig(ConfigWithManifest(temp.Path()));
        ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()))
            << cache.GetLastError();
    }

    for (const char* field : ssrHashFields)
    {
        const std::string baseline = ReadTextFile(manifestPath);
        ASSERT_EQ(baseline.find(std::string(field) + "=0\n"),
                  std::string::npos)
            << field;
        ReplaceManifestFieldValue(manifestPath, field, "0");

        FakeDevice device;
        PipelineCacheForValidation cache;
        cache.SetConfig(ConfigWithManifest(temp.Path()));
        ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()))
            << cache.GetLastError();
        EXPECT_TRUE(cache.GetStats().manifestLoaded) << field;
        EXPECT_FALSE(cache.GetStats().manifestValid) << field;
        EXPECT_TRUE(cache.GetStats().manifestInvalidated) << field;
    }
}

TEST_F(PipelineCacheValidationFixture,
       ManifestV28IsInvalidatedAndRewrittenAsV29)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    TempDirectory temp("rvx_pipeline_manifest_v28_stale");
    const fs::path manifestPath =
        temp.Path() / RVX::PipelineCache::GetManifestFileName();
    {
        FakeDevice device;
        PipelineCacheForValidation cache;
        cache.SetConfig(ConfigWithManifest(temp.Path()));
        ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()))
            << cache.GetLastError();
    }

    ReplaceManifestFieldValue(manifestPath, "version", "28");

    FakeDevice device;
    PipelineCacheForValidation cache;
    cache.SetConfig(ConfigWithManifest(temp.Path()));
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()))
        << cache.GetLastError();
    EXPECT_TRUE(cache.GetStats().manifestLoaded);
    EXPECT_FALSE(cache.GetStats().manifestValid);
    EXPECT_TRUE(cache.GetStats().manifestInvalidated);
    EXPECT_NE(ReadTextFile(manifestPath).find("version=29\n"),
              std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, ManifestInvalidatesWhenConfigChanges)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    TempDirectory temp("rvx_pipeline_manifest_stale");

    {
        FakeDevice device;
        PipelineCacheForValidation cache;
        cache.SetConfig(ConfigWithManifest(temp.Path()));
        ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();
    }

    RVX::PipelineCacheConfig changedConfig = ConfigWithManifest(temp.Path());
    changedConfig.renderTargetFormat = RVX::RHIFormat::RGBA16_FLOAT;

    FakeDevice device;
    PipelineCacheForValidation cache;
    cache.SetConfig(changedConfig);
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();

    EXPECT_TRUE(cache.GetStats().manifestLoaded);
    EXPECT_FALSE(cache.GetStats().manifestValid);
    EXPECT_TRUE(cache.GetStats().manifestInvalidated);
}

TEST_F(PipelineCacheValidationFixture, ManifestInvalidatesWhenToneMappingOutputFormatChanges)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    TempDirectory temp("rvx_pipeline_manifest_tonemapping_format_stale");

    {
        FakeDevice device;
        PipelineCacheForValidation cache;
        cache.SetConfig(ConfigWithManifest(temp.Path()));
        ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();
    }

    RVX::PipelineCacheConfig changedConfig = ConfigWithManifest(temp.Path());
    changedConfig.toneMappingOutputFormat = RVX::RHIFormat::BGRA8_UNORM;

    FakeDevice device;
    PipelineCacheForValidation cache;
    cache.SetConfig(changedConfig);
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();

    EXPECT_TRUE(cache.GetStats().manifestLoaded);
    EXPECT_FALSE(cache.GetStats().manifestValid);
    EXPECT_TRUE(cache.GetStats().manifestInvalidated);
}

TEST_F(PipelineCacheValidationFixture, ManifestInvalidatesWhenToneMappingPipelineHashChanges)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    TempDirectory temp("rvx_pipeline_manifest_tonemapping_stale");
    const fs::path manifestPath = temp.Path() / RVX::PipelineCache::GetManifestFileName();
    RVX::uint64 firstToneMappingHash = 0;

    {
        FakeDevice device;
        PipelineCacheForValidation cache;
        cache.SetConfig(ConfigWithManifest(temp.Path()));
        ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();
        firstToneMappingHash = cache.GetStats().toneMappingPipelineHash;
        ASSERT_NE(firstToneMappingHash, 0u);
    }

    const RVX::uint64 staleToneMappingHash = firstToneMappingHash == 1u ? 2u : 1u;
    ReplaceManifestFieldValue(manifestPath, "toneMappingPipelineHash", std::to_string(staleToneMappingHash));

    FakeDevice device;
    PipelineCacheForValidation cache;
    cache.SetConfig(ConfigWithManifest(temp.Path()));
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();

    EXPECT_TRUE(cache.GetStats().manifestLoaded);
    EXPECT_FALSE(cache.GetStats().manifestValid);
    EXPECT_TRUE(cache.GetStats().manifestInvalidated);
}

TEST_F(PipelineCacheValidationFixture, ManifestInvalidatesWhenBloomPipelineHashChanges)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    TempDirectory temp("rvx_pipeline_manifest_bloom_stale");
    const fs::path manifestPath = temp.Path() / RVX::PipelineCache::GetManifestFileName();
    RVX::uint64 firstBloomHash = 0;

    {
        FakeDevice device;
        PipelineCacheForValidation cache;
        cache.SetConfig(ConfigWithManifest(temp.Path()));
        ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();
        firstBloomHash = cache.GetStats().bloomPipelineHash;
        ASSERT_NE(firstBloomHash, 0u);
    }

    const RVX::uint64 staleBloomHash = firstBloomHash == 1u ? 2u : 1u;
    ReplaceManifestFieldValue(manifestPath, "bloomPipelineHash", std::to_string(staleBloomHash));

    FakeDevice device;
    PipelineCacheForValidation cache;
    cache.SetConfig(ConfigWithManifest(temp.Path()));
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();

    EXPECT_TRUE(cache.GetStats().manifestLoaded);
    EXPECT_FALSE(cache.GetStats().manifestValid);
    EXPECT_TRUE(cache.GetStats().manifestInvalidated);
}

TEST_F(PipelineCacheValidationFixture, ManifestInvalidatesWhenGTAOTemporalPipelineHashChanges)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    TempDirectory temp("rvx_pipeline_manifest_gtao_stale");
    const fs::path manifestPath = temp.Path() / RVX::PipelineCache::GetManifestFileName();
    RVX::uint64 firstGTAOHash = 0;

    {
        FakeDevice device;
        PipelineCacheForValidation cache;
        cache.SetConfig(ConfigWithManifest(temp.Path()));
        ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();
        firstGTAOHash = cache.GetStats().gtaoTemporalPipelineHash;
        ASSERT_NE(firstGTAOHash, 0u);
    }

    const RVX::uint64 staleGTAOHash = firstGTAOHash == 1u ? 2u : 1u;
    ReplaceManifestFieldValue(manifestPath, "gtaoTemporalPipelineHash", std::to_string(staleGTAOHash));

    FakeDevice device;
    PipelineCacheForValidation cache;
    cache.SetConfig(ConfigWithManifest(temp.Path()));
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();

    EXPECT_TRUE(cache.GetStats().manifestLoaded);
    EXPECT_FALSE(cache.GetStats().manifestValid);
    EXPECT_TRUE(cache.GetStats().manifestInvalidated);
}

TEST_F(PipelineCacheValidationFixture, ManifestInvalidatesWhenColorGradingPipelineHashChanges)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    TempDirectory temp("rvx_pipeline_manifest_colorgrading_stale");
    const fs::path manifestPath = temp.Path() / RVX::PipelineCache::GetManifestFileName();
    RVX::uint64 firstColorGradingHash = 0;

    {
        FakeDevice device;
        PipelineCacheForValidation cache;
        cache.SetConfig(ConfigWithManifest(temp.Path()));
        ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();
        firstColorGradingHash = cache.GetStats().colorGradingPipelineHash;
        ASSERT_NE(firstColorGradingHash, 0u);
    }

    const RVX::uint64 staleColorGradingHash = firstColorGradingHash == 1u ? 2u : 1u;
    ReplaceManifestFieldValue(manifestPath, "colorGradingPipelineHash", std::to_string(staleColorGradingHash));

    FakeDevice device;
    PipelineCacheForValidation cache;
    cache.SetConfig(ConfigWithManifest(temp.Path()));
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();

    EXPECT_TRUE(cache.GetStats().manifestLoaded);
    EXPECT_FALSE(cache.GetStats().manifestValid);
    EXPECT_TRUE(cache.GetStats().manifestInvalidated);
}

TEST_F(PipelineCacheValidationFixture, ManifestInvalidatesWhenChromaticAberrationPipelineHashChanges)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    TempDirectory temp("rvx_pipeline_manifest_chromatic_aberration_stale");
    const fs::path manifestPath = temp.Path() / RVX::PipelineCache::GetManifestFileName();
    RVX::uint64 firstChromaticAberrationHash = 0;

    {
        FakeDevice device;
        PipelineCacheForValidation cache;
        cache.SetConfig(ConfigWithManifest(temp.Path()));
        ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();
        firstChromaticAberrationHash = cache.GetStats().chromaticAberrationPipelineHash;
        ASSERT_NE(firstChromaticAberrationHash, 0u);
    }

    const RVX::uint64 staleChromaticAberrationHash = firstChromaticAberrationHash == 1u ? 2u : 1u;
    ReplaceManifestFieldValue(manifestPath,
                              "chromaticAberrationPipelineHash",
                              std::to_string(staleChromaticAberrationHash));

    FakeDevice device;
    PipelineCacheForValidation cache;
    cache.SetConfig(ConfigWithManifest(temp.Path()));
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();

    EXPECT_TRUE(cache.GetStats().manifestLoaded);
    EXPECT_FALSE(cache.GetStats().manifestValid);
    EXPECT_TRUE(cache.GetStats().manifestInvalidated);
}

TEST_F(PipelineCacheValidationFixture, ManifestInvalidatesWhenVignettePipelineHashChanges)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    TempDirectory temp("rvx_pipeline_manifest_vignette_stale");
    const fs::path manifestPath = temp.Path() / RVX::PipelineCache::GetManifestFileName();
    RVX::uint64 firstVignetteHash = 0;

    {
        FakeDevice device;
        PipelineCacheForValidation cache;
        cache.SetConfig(ConfigWithManifest(temp.Path()));
        ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();
        firstVignetteHash = cache.GetStats().vignettePipelineHash;
        ASSERT_NE(firstVignetteHash, 0u);
    }

    const RVX::uint64 staleVignetteHash = firstVignetteHash == 1u ? 2u : 1u;
    ReplaceManifestFieldValue(manifestPath, "vignettePipelineHash", std::to_string(staleVignetteHash));

    FakeDevice device;
    PipelineCacheForValidation cache;
    cache.SetConfig(ConfigWithManifest(temp.Path()));
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();

    EXPECT_TRUE(cache.GetStats().manifestLoaded);
    EXPECT_FALSE(cache.GetStats().manifestValid);
    EXPECT_TRUE(cache.GetStats().manifestInvalidated);
}

TEST_F(PipelineCacheValidationFixture, ManifestInvalidatesWhenFXAAPipelineHashChanges)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    TempDirectory temp("rvx_pipeline_manifest_fxaa_stale");
    const fs::path manifestPath = temp.Path() / RVX::PipelineCache::GetManifestFileName();
    RVX::uint64 firstFXAAHash = 0;

    {
        FakeDevice device;
        PipelineCacheForValidation cache;
        cache.SetConfig(ConfigWithManifest(temp.Path()));
        ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();
        firstFXAAHash = cache.GetStats().fxaaPipelineHash;
        ASSERT_NE(firstFXAAHash, 0u);
    }

    const RVX::uint64 staleFXAAHash = firstFXAAHash == 1u ? 2u : 1u;
    ReplaceManifestFieldValue(manifestPath, "fxaaPipelineHash", std::to_string(staleFXAAHash));

    FakeDevice device;
    PipelineCacheForValidation cache;
    cache.SetConfig(ConfigWithManifest(temp.Path()));
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();

    EXPECT_TRUE(cache.GetStats().manifestLoaded);
    EXPECT_FALSE(cache.GetStats().manifestValid);
    EXPECT_TRUE(cache.GetStats().manifestInvalidated);
}

TEST_F(PipelineCacheValidationFixture, ManifestInvalidatesWhenUIPipelineHashChanges)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    TempDirectory temp("rvx_pipeline_manifest_ui_stale");
    const fs::path manifestPath = temp.Path() / RVX::PipelineCache::GetManifestFileName();
    RVX::uint64 firstUIHash = 0;

    {
        FakeDevice device;
        PipelineCacheForValidation cache;
        cache.SetConfig(ConfigWithManifest(temp.Path()));
        ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();
        firstUIHash = cache.GetStats().uiPipelineHash;
        ASSERT_NE(firstUIHash, 0u);
    }

    const RVX::uint64 staleUIHash = firstUIHash == 1u ? 2u : 1u;
    ReplaceManifestFieldValue(manifestPath, "uiPipelineHash", std::to_string(staleUIHash));

    FakeDevice device;
    PipelineCacheForValidation cache;
    cache.SetConfig(ConfigWithManifest(temp.Path()));
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();

    EXPECT_TRUE(cache.GetStats().manifestLoaded);
    EXPECT_FALSE(cache.GetStats().manifestValid);
    EXPECT_TRUE(cache.GetStats().manifestInvalidated);
}

TEST_F(PipelineCacheValidationFixture, ManifestInvalidatesWhenSkyboxPipelineHashChanges)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    TempDirectory temp("rvx_pipeline_manifest_skybox_stale");
    const fs::path manifestPath = temp.Path() / RVX::PipelineCache::GetManifestFileName();
    RVX::uint64 firstSkyboxHash = 0;

    {
        FakeDevice device;
        PipelineCacheForValidation cache;
        cache.SetConfig(ConfigWithManifest(temp.Path()));
        ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();
        firstSkyboxHash = cache.GetStats().skyboxPipelineHash;
        ASSERT_NE(firstSkyboxHash, 0u);
    }

    const RVX::uint64 staleSkyboxHash = firstSkyboxHash == 1u ? 2u : 1u;
    ReplaceManifestFieldValue(manifestPath, "skyboxPipelineHash", std::to_string(staleSkyboxHash));

    FakeDevice device;
    PipelineCacheForValidation cache;
    cache.SetConfig(ConfigWithManifest(temp.Path()));
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();

    EXPECT_TRUE(cache.GetStats().manifestLoaded);
    EXPECT_FALSE(cache.GetStats().manifestValid);
    EXPECT_TRUE(cache.GetStats().manifestInvalidated);
}

TEST_F(PipelineCacheValidationFixture, ManifestInvalidatesWhenSkyboxShaderChanges)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    TempDirectory temp("rvx_pipeline_manifest_skybox_shader");
    const fs::path shaderDir = CopyShaderDirectoryToTemp(temp.Path());
    const fs::path manifestDir = temp.Path() / "Manifest";
    RVX::Tests::DeterministicShaderProgramProvider provider(shaderDir);
    RVX::uint64 firstSkyboxHash = 0;

    {
        FakeDevice device;
        PipelineCacheForValidation cache(provider);
        cache.SetConfig(ConfigWithManifest(manifestDir));
        ASSERT_TRUE(cache.Initialize(&device, shaderDir.string()));
        firstSkyboxHash = cache.GetStats().skyboxPipelineHash;
        ASSERT_NE(firstSkyboxHash, 0u);
        EXPECT_FALSE(cache.GetStats().manifestInvalidated);
    }

    const fs::path skyboxShader = shaderDir / "Skybox.hlsl";
    std::string source = ReadTextFile(skyboxShader);
    source += "\n// PipelineCacheValidation skybox hash mutation\n";
    WriteTextFile(skyboxShader, source);

    FakeDevice device;
    PipelineCacheForValidation cache(provider);
    cache.SetConfig(ConfigWithManifest(manifestDir));
    ASSERT_TRUE(cache.Initialize(&device, shaderDir.string()));
    EXPECT_TRUE(cache.GetStats().manifestLoaded);
    EXPECT_TRUE(cache.GetStats().manifestInvalidated);
    EXPECT_NE(cache.GetStats().skyboxPipelineHash, 0u);
    EXPECT_NE(cache.GetStats().skyboxPipelineHash, firstSkyboxHash);
}

TEST_F(PipelineCacheValidationFixture, ManifestInvalidatesWhenFXAAShaderChanges)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    TempDirectory temp("rvx_pipeline_manifest_fxaa_shader");
    const fs::path shaderDir = CopyShaderDirectoryToTemp(temp.Path());
    const fs::path manifestDir = temp.Path() / "Manifest";
    RVX::Tests::DeterministicShaderProgramProvider provider(shaderDir);
    RVX::uint64 firstFXAAHash = 0;

    {
        FakeDevice device;
        PipelineCacheForValidation cache(provider);
        cache.SetConfig(ConfigWithManifest(manifestDir));
        ASSERT_TRUE(cache.Initialize(&device, shaderDir.string()));
        firstFXAAHash = cache.GetStats().fxaaPipelineHash;
        ASSERT_NE(firstFXAAHash, 0u);
        EXPECT_FALSE(cache.GetStats().manifestInvalidated);
    }

    const fs::path fxaaShader = shaderDir / "PostProcess" / "FXAA.hlsl";
    std::string source = ReadTextFile(fxaaShader);
    source += "\n// PipelineCacheValidation fxaa hash mutation\n";
    WriteTextFile(fxaaShader, source);

    FakeDevice device;
    PipelineCacheForValidation cache(provider);
    cache.SetConfig(ConfigWithManifest(manifestDir));
    ASSERT_TRUE(cache.Initialize(&device, shaderDir.string()));
    EXPECT_TRUE(cache.GetStats().manifestLoaded);
    EXPECT_TRUE(cache.GetStats().manifestInvalidated);
    EXPECT_NE(cache.GetStats().fxaaPipelineHash, 0u);
    EXPECT_NE(cache.GetStats().fxaaPipelineHash, firstFXAAHash);
}

TEST_F(PipelineCacheValidationFixture, ManifestInvalidatesWhenColorGradingShaderChanges)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    TempDirectory temp("rvx_pipeline_manifest_colorgrading_shader");
    const fs::path shaderDir = CopyShaderDirectoryToTemp(temp.Path());
    const fs::path manifestDir = temp.Path() / "Manifest";
    RVX::Tests::DeterministicShaderProgramProvider provider(shaderDir);
    RVX::uint64 firstColorGradingHash = 0;

    {
        FakeDevice device;
        PipelineCacheForValidation cache(provider);
        cache.SetConfig(ConfigWithManifest(manifestDir));
        ASSERT_TRUE(cache.Initialize(&device, shaderDir.string()));
        firstColorGradingHash = cache.GetStats().colorGradingPipelineHash;
        ASSERT_NE(firstColorGradingHash, 0u);
        EXPECT_FALSE(cache.GetStats().manifestInvalidated);
    }

    const fs::path colorGradingShader = shaderDir / "PostProcess" / "ColorGrading.hlsl";
    std::string source = ReadTextFile(colorGradingShader);
    source += "\n// PipelineCacheValidation color grading hash mutation\n";
    WriteTextFile(colorGradingShader, source);

    FakeDevice device;
    PipelineCacheForValidation cache(provider);
    cache.SetConfig(ConfigWithManifest(manifestDir));
    ASSERT_TRUE(cache.Initialize(&device, shaderDir.string()));
    EXPECT_TRUE(cache.GetStats().manifestLoaded);
    EXPECT_TRUE(cache.GetStats().manifestInvalidated);
    EXPECT_NE(cache.GetStats().colorGradingPipelineHash, 0u);
    EXPECT_NE(cache.GetStats().colorGradingPipelineHash, firstColorGradingHash);
}

TEST_F(PipelineCacheValidationFixture, ManifestInvalidatesWhenChromaticAberrationShaderChanges)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    TempDirectory temp("rvx_pipeline_manifest_chromatic_aberration_shader");
    const fs::path shaderDir = CopyShaderDirectoryToTemp(temp.Path());
    const fs::path manifestDir = temp.Path() / "Manifest";
    RVX::Tests::DeterministicShaderProgramProvider provider(shaderDir);
    RVX::uint64 firstChromaticAberrationHash = 0;

    {
        FakeDevice device;
        PipelineCacheForValidation cache(provider);
        cache.SetConfig(ConfigWithManifest(manifestDir));
        ASSERT_TRUE(cache.Initialize(&device, shaderDir.string()));
        firstChromaticAberrationHash = cache.GetStats().chromaticAberrationPipelineHash;
        ASSERT_NE(firstChromaticAberrationHash, 0u);
        EXPECT_FALSE(cache.GetStats().manifestInvalidated);
    }

    const fs::path shader = shaderDir / "PostProcess" / "ChromaticAberration.hlsl";
    std::string source = ReadTextFile(shader);
    source += "\n// PipelineCacheValidation chromatic aberration hash mutation\n";
    WriteTextFile(shader, source);

    FakeDevice device;
    PipelineCacheForValidation cache(provider);
    cache.SetConfig(ConfigWithManifest(manifestDir));
    ASSERT_TRUE(cache.Initialize(&device, shaderDir.string()));
    EXPECT_TRUE(cache.GetStats().manifestLoaded);
    EXPECT_TRUE(cache.GetStats().manifestInvalidated);
    EXPECT_NE(cache.GetStats().chromaticAberrationPipelineHash, 0u);
    EXPECT_NE(cache.GetStats().chromaticAberrationPipelineHash, firstChromaticAberrationHash);
}

TEST_F(PipelineCacheValidationFixture, ManifestInvalidatesWhenVignetteShaderChanges)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    TempDirectory temp("rvx_pipeline_manifest_vignette_shader");
    const fs::path shaderDir = CopyShaderDirectoryToTemp(temp.Path());
    const fs::path manifestDir = temp.Path() / "Manifest";
    RVX::Tests::DeterministicShaderProgramProvider provider(shaderDir);
    RVX::uint64 firstVignetteHash = 0;

    {
        FakeDevice device;
        PipelineCacheForValidation cache(provider);
        cache.SetConfig(ConfigWithManifest(manifestDir));
        ASSERT_TRUE(cache.Initialize(&device, shaderDir.string()));
        firstVignetteHash = cache.GetStats().vignettePipelineHash;
        ASSERT_NE(firstVignetteHash, 0u);
        EXPECT_FALSE(cache.GetStats().manifestInvalidated);
    }

    const fs::path vignetteShader = shaderDir / "PostProcess" / "Vignette.hlsl";
    std::string source = ReadTextFile(vignetteShader);
    source += "\n// PipelineCacheValidation vignette hash mutation\n";
    WriteTextFile(vignetteShader, source);

    FakeDevice device;
    PipelineCacheForValidation cache(provider);
    cache.SetConfig(ConfigWithManifest(manifestDir));
    ASSERT_TRUE(cache.Initialize(&device, shaderDir.string()));
    EXPECT_TRUE(cache.GetStats().manifestLoaded);
    EXPECT_TRUE(cache.GetStats().manifestInvalidated);
    EXPECT_NE(cache.GetStats().vignettePipelineHash, 0u);
    EXPECT_NE(cache.GetStats().vignettePipelineHash, firstVignetteHash);
}

TEST_F(PipelineCacheValidationFixture, ManifestInvalidatesWhenUIShaderChanges)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    TempDirectory temp("rvx_pipeline_manifest_ui_shader");
    const fs::path shaderDir = CopyShaderDirectoryToTemp(temp.Path());
    const fs::path manifestDir = temp.Path() / "Manifest";
    RVX::Tests::DeterministicShaderProgramProvider provider(shaderDir);
    RVX::uint64 firstUIHash = 0;

    {
        FakeDevice device;
        PipelineCacheForValidation cache(provider);
        cache.SetConfig(ConfigWithManifest(manifestDir));
        ASSERT_TRUE(cache.Initialize(&device, shaderDir.string()));
        firstUIHash = cache.GetStats().uiPipelineHash;
        ASSERT_NE(firstUIHash, 0u);
        EXPECT_FALSE(cache.GetStats().manifestInvalidated);
    }

    const fs::path uiShader = shaderDir / "UI.hlsl";
    std::string source = ReadTextFile(uiShader);
    source += "\n// PipelineCacheValidation ui hash mutation\n";
    WriteTextFile(uiShader, source);

    FakeDevice device;
    PipelineCacheForValidation cache(provider);
    cache.SetConfig(ConfigWithManifest(manifestDir));
    ASSERT_TRUE(cache.Initialize(&device, shaderDir.string()));
    EXPECT_TRUE(cache.GetStats().manifestLoaded);
    EXPECT_TRUE(cache.GetStats().manifestInvalidated);
    EXPECT_NE(cache.GetStats().uiPipelineHash, 0u);
    EXPECT_NE(cache.GetStats().uiPipelineHash, firstUIHash);
}

TEST_F(PipelineCacheValidationFixture, CorruptManifestInvalidatesWithoutFailingInitialization)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    TempDirectory temp("rvx_pipeline_manifest_corrupt");
    WriteTextFile(temp.Path() / RVX::PipelineCache::GetManifestFileName(), "not a manifest\n");

    FakeDevice device;
    PipelineCacheForValidation cache;
    cache.SetConfig(ConfigWithManifest(temp.Path()));

    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();
    EXPECT_TRUE(cache.GetStats().manifestLoaded);
    EXPECT_FALSE(cache.GetStats().manifestValid);
    EXPECT_TRUE(cache.GetStats().manifestInvalidated);
}

TEST_F(PipelineCacheValidationFixture, ManifestRejectsInvalidReverseZValue)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    TempDirectory temp("rvx_pipeline_manifest_reversez");
    const fs::path manifestPath = temp.Path() / RVX::PipelineCache::GetManifestFileName();

    {
        FakeDevice device;
        PipelineCacheForValidation cache;
        cache.SetConfig(ConfigWithManifest(temp.Path()));
        ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();
    }

    ReplaceManifestFieldValue(manifestPath, "reverseZ", "2");

    FakeDevice device;
    PipelineCacheForValidation cache;
    cache.SetConfig(ConfigWithManifest(temp.Path()));

    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();
    EXPECT_TRUE(cache.GetStats().manifestLoaded);
    EXPECT_FALSE(cache.GetStats().manifestValid);
    EXPECT_TRUE(cache.GetStats().manifestInvalidated);
}

TEST_F(PipelineCacheValidationFixture, ManifestWriteFailureDoesNotFailInitialization)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    TempDirectory temp("rvx_pipeline_manifest_write_failure");
    const fs::path fileInsteadOfDirectory = temp.Path() / "not_a_directory";
    WriteTextFile(fileInsteadOfDirectory, "manifest directory parent is a file");

    RVX::PipelineCacheConfig config;
    config.manifestDirectory = fileInsteadOfDirectory;

    FakeDevice device;
    PipelineCacheForValidation cache;
    cache.SetConfig(config);

    EXPECT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();
    EXPECT_FALSE(fs::exists(fileInsteadOfDirectory / RVX::PipelineCache::GetManifestFileName()));
}

TEST_F(PipelineCacheValidationFixture, BackendPipelineCreationFailureIsVisible)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    device.failPipelineCreation = true;
    PipelineCacheForValidation cache;

    EXPECT_FALSE(cache.Initialize(&device, FindShaderDirectory().string()));
    EXPECT_NE(cache.GetLastError().find("Backend failed to create pipeline"), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, ToneMappingPipelineCreationFailureIsVisible)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    device.failGraphicsPipelineDebugName = "ToneMappingPipeline";
    PipelineCacheForValidation cache;

    EXPECT_FALSE(cache.Initialize(&device, FindShaderDirectory().string()));
    EXPECT_NE(cache.GetLastError().find("ToneMapping pipeline"), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, SkyboxPipelineCreationFailureIsVisible)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    device.failGraphicsPipelineDebugName = "SkyboxPipeline";
    PipelineCacheForValidation cache;

    EXPECT_FALSE(cache.Initialize(&device, FindShaderDirectory().string()));
    EXPECT_NE(cache.GetLastError().find("Skybox pipeline"), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, BloomPipelineCreationFailureIsVisible)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    device.failGraphicsPipelineDebugName = "BloomPipeline";
    PipelineCacheForValidation cache;

    EXPECT_FALSE(cache.Initialize(&device, FindShaderDirectory().string()));
    EXPECT_NE(cache.GetLastError().find("Bloom pipeline"), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, RayTracedReflectionCompositePipelineCreationFailureIsVisible)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    device.failGraphicsPipelineDebugName = "RayTracedReflectionCompositePipeline";
    PipelineCacheForValidation cache;

    EXPECT_FALSE(cache.Initialize(&device, FindShaderDirectory().string()));
    EXPECT_NE(cache.GetLastError().find("RayTracedReflectionComposite pipeline"), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, RayTracedReflectionDenoisePipelineCreationFailureIsVisible)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    device.failGraphicsPipelineDebugName = "RayTracedReflectionDenoisePipeline";
    PipelineCacheForValidation cache;

    EXPECT_FALSE(cache.Initialize(&device, FindShaderDirectory().string()));
    EXPECT_NE(cache.GetLastError().find("RayTracedReflectionDenoise pipeline"), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, VignettePipelineCreationFailureIsVisible)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    device.failGraphicsPipelineDebugName = "VignettePipeline";
    PipelineCacheForValidation cache;

    EXPECT_FALSE(cache.Initialize(&device, FindShaderDirectory().string()));
    EXPECT_NE(cache.GetLastError().find("Vignette pipeline"), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, GTAOSurfacePipelineCreationFailureIsVisible)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    device.failGraphicsPipelineDebugName = "GTAOSurfacePipeline";
    PipelineCacheForValidation cache;

    EXPECT_FALSE(cache.Initialize(&device, FindShaderDirectory().string()));
    EXPECT_NE(cache.GetLastError().find("GTAO surface reconstruction pipeline"), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, FXAAPipelineCreationFailureIsVisible)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    device.failGraphicsPipelineDebugName = "FXAAPipeline";
    PipelineCacheForValidation cache;

    EXPECT_FALSE(cache.Initialize(&device, FindShaderDirectory().string()));
    EXPECT_NE(cache.GetLastError().find("FXAA pipeline"), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, FilmGrainPipelineCreationFailureIsVisible)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    device.failGraphicsPipelineDebugName = "FilmGrainPipeline";
    PipelineCacheForValidation cache;

    EXPECT_FALSE(cache.Initialize(&device, FindShaderDirectory().string()));
    EXPECT_NE(cache.GetLastError().find("FilmGrain pipeline"), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, ColorGradingPipelineCreationFailureIsVisible)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    device.failGraphicsPipelineDebugName = "ColorGradingPipeline";
    PipelineCacheForValidation cache;

    EXPECT_FALSE(cache.Initialize(&device, FindShaderDirectory().string()));
    EXPECT_NE(cache.GetLastError().find("ColorGrading pipeline"), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, ChromaticAberrationPipelineCreationFailureIsVisible)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    device.failGraphicsPipelineDebugName = "ChromaticAberrationPipeline";
    PipelineCacheForValidation cache;

    EXPECT_FALSE(cache.Initialize(&device, FindShaderDirectory().string()));
    EXPECT_NE(cache.GetLastError().find("ChromaticAberration pipeline"), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, UIPipelineCreationFailureIsVisible)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    device.failGraphicsPipelineDebugName = "UIPipeline";
    PipelineCacheForValidation cache;

    EXPECT_FALSE(cache.Initialize(&device, FindShaderDirectory().string()));
    EXPECT_NE(cache.GetLastError().find("UI pipeline"), std::string::npos);
}

namespace
{
    enum class TransportRoute : RVX::uint8 { Lit, Surface, Guarded };
    constexpr std::array<TransportRoute, 3> RVX_TRANSPORT_ROUTES{
        TransportRoute::Lit, TransportRoute::Surface, TransportRoute::Guarded};
    constexpr std::array<const char*, 3> RVX_TRANSPORT_ENTRIES{
        "PSMain", "PSForwardSurfaceData", "PSForwardTranslucencyGuarded"};

    RVX::RHIPipeline* RequestTransportRoute(
        RVX::PipelineCache& cache, TransportRoute route, bool enabled,
        RVX::DefaultLitDirectVertexInputMode input = RVX::DefaultLitDirectVertexInputMode::Rigid,
        RVX::MaterialPipelineVariant variant = RVX::MaterialPipelineVariant::Opaque)
    {
        constexpr auto target = RVX::RHIFormat::RGBA16_FLOAT;
        constexpr auto cull = RVX::MaterialCullMode::Back;
        if (route == TransportRoute::Surface)
            return cache.GetForwardSurfaceDataPipelineForVariant(variant, target, input, cull, false, enabled);
        if (route == TransportRoute::Guarded)
            return cache.GetTransparentMrtPipeline(target, input, cull, false,
                                                    RVX::MaterialBlendMode::AlphaBlend, enabled);
        return cache.GetPipelineForVariant(variant, target, input, cull, false, enabled);
    }

    // Simulate a provider reporting the same content and reflection for
    // both ABIs. A purpose key must still prevent sharing physical PSOs.
    class TransportIdentityProvider final : public RVX::Tests::DeterministicShaderProgramProvider
    {
    public:
        RVX::ShaderProgramResult Load(
            RVX::IRHIDevice& device, const RVX::ShaderProgramRequest& request) override
        {
            if (request.logicalAssetId != "DefaultLitTransport.hlsl")
                return DeterministicShaderProgramProvider::Load(device, request);
            auto legacy = request;
            legacy.logicalAssetId = "DefaultLit.hlsl";
            auto result = DeterministicShaderProgramProvider::Load(device, legacy);
            result.contentHash ^= revision;
            return result;
        }

        RVX::uint64 revision = 0;
    };
}

TEST_F(PipelineCacheValidationFixture, DirectMaterialTransportLoadsOnlyRequestedPixelProgramAndRetainsBindings)
{
    for (const auto backend : {RVX::RHIBackendType::DX12, RVX::RHIBackendType::Vulkan})
    {
        SCOPED_TRACE(static_cast<int>(backend));
        RecordingShaderProgramProvider provider;
        FakeDevice device(backend);
        PipelineCacheForValidation cache(provider);
        ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();
        const auto count = [&]()
        {
            return std::count_if(provider.requests.begin(), provider.requests.end(),
                [](const auto& request) { return request.logicalAssetId == "DefaultLitTransport.hlsl"; });
        };
        ASSERT_EQ(count(), 0);
        const auto primary = cache.GetPipelineStateHashForVariant(RVX::MaterialPipelineVariant::Opaque);
        std::array<RVX::RasterPipelineBinding, 3> retained;
        for (auto route : RVX_TRANSPORT_ROUTES)
        {
            const auto i = static_cast<size_t>(route);
            SCOPED_TRACE(RVX_TRANSPORT_ENTRIES[i]);
            auto* legacy = RequestTransportRoute(cache, route, false);
            ASSERT_NE(legacy, nullptr) << cache.GetLastError();
            const auto legacyHash = cache.GetStats().lastPipelineStateHash;
            const auto prior = cache.GetRasterPipelineBinding(legacy);
            ASSERT_TRUE(prior.vertexShader && prior.pixelShader && prior.layout);
            const auto before = device.capturedGraphicsPipelines.size();
            auto* selected = RequestTransportRoute(cache, route, true);
            ASSERT_NE(selected, nullptr) << cache.GetLastError();
            EXPECT_NE(selected, legacy);
            const auto transportHash = cache.GetStats().lastPipelineStateHash;
            EXPECT_NE(transportHash, legacyHash);
            ASSERT_EQ(count(), i + 1);
            const auto& request = provider.requests.back();
            EXPECT_EQ(request.logicalAssetId, "DefaultLitTransport.hlsl");
            EXPECT_EQ(request.entryPoint, RVX_TRANSPORT_ENTRIES[i]);
            EXPECT_EQ(request.backend, backend);
            EXPECT_EQ(request.stage, RVX::RHIShaderStage::Pixel);
            EXPECT_TRUE(request.defines.empty());
            ASSERT_EQ(device.capturedGraphicsPipelines.size(), before + 1);
            const auto& desc = device.capturedGraphicsPipelines.back();
            const auto binding = cache.GetRasterPipelineBinding(selected);
            EXPECT_EQ(binding.pipeline.Get(), selected);
            EXPECT_EQ(binding.layout.Get(), prior.layout.Get());
            EXPECT_EQ(binding.vertexShader.Get(), prior.vertexShader.Get());
            ASSERT_TRUE(binding.pixelShader);
            EXPECT_NE(binding.pixelShader.Get(), prior.pixelShader.Get());
            EXPECT_EQ(desc.pixelShader, binding.pixelShader.Get());
            EXPECT_EQ(desc.vertexShader, binding.vertexShader.Get());
            EXPECT_EQ(desc.pipelineLayout, binding.layout.Get());
            EXPECT_EQ(desc.numRenderTargets, route == TransportRoute::Guarded ? 2u :
                      route == TransportRoute::Surface ? 6u : 1u);
            ASSERT_EQ(binding.setLayouts.size(), prior.setLayouts.size());
            ASSERT_GE(binding.setLayouts.size(), 3u);
            for (size_t index = 0; index < binding.setLayouts.size(); ++index)
                EXPECT_EQ(binding.setLayouts[index].Get(), prior.setLayouts[index].Get());
            retained[i] = binding;
            EXPECT_EQ(RequestTransportRoute(cache, route, true), selected);
            EXPECT_EQ(cache.GetStats().lastPipelineStateHash, transportHash);
            EXPECT_EQ(RequestTransportRoute(cache, route, false), legacy);
            EXPECT_EQ(cache.GetStats().lastPipelineStateHash, legacyHash);
            EXPECT_EQ(device.capturedGraphicsPipelines.size(), before + 1);
            auto* skinned = RequestTransportRoute(cache, route, true,
                RVX::DefaultLitDirectVertexInputMode::Skinned, RVX::MaterialPipelineVariant::Masked);
            ASSERT_NE(skinned, nullptr) << cache.GetLastError();
            EXPECT_NE(skinned, selected);
            const auto other = cache.GetRasterPipelineBinding(skinned);
            EXPECT_EQ(other.pixelShader.Get(), binding.pixelShader.Get());
            EXPECT_NE(other.vertexShader.Get(), binding.vertexShader.Get());
            EXPECT_EQ(count(), i + 1);
        }
        EXPECT_EQ(cache.GetPipelineStateHashForVariant(RVX::MaterialPipelineVariant::Opaque), primary);
        cache.Shutdown();
        ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();
        ASSERT_EQ(count(), 3);
        for (auto route : RVX_TRANSPORT_ROUTES)
        {
            const auto& old = retained[static_cast<size_t>(route)];
            ASSERT_TRUE(old.pixelShader && old.vertexShader && old.pipeline && old.layout);
            EXPECT_EQ(old.pixelShader->GetStage(), RVX::RHIShaderStage::Pixel);
            auto* fresh = RequestTransportRoute(cache, route, true);
            ASSERT_NE(fresh, nullptr);
            EXPECT_NE(cache.GetRasterPipelineBinding(fresh).pixelShader.Get(), old.pixelShader.Get());
        }
        EXPECT_EQ(count(), 6);
    }
}

TEST_F(PipelineCacheValidationFixture, DirectMaterialTransportKeysSeparateAbiAndTrackPixelMetadata)
{
    TransportIdentityProvider provider;
    FakeDevice device;
    PipelineCacheForValidation cache(provider);
    std::array<RVX::uint64, 3> hashes{};
    for (RVX::uint64 revision : {0u, 1u})
    {
        provider.revision = revision;
        ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();
        for (auto route : RVX_TRANSPORT_ROUTES)
        {
            const auto i = static_cast<size_t>(route);
            SCOPED_TRACE(RVX_TRANSPORT_ENTRIES[i]);
            auto* original = RequestTransportRoute(cache, route, false);
            ASSERT_NE(original, nullptr);
            auto* selected = RequestTransportRoute(cache, route, true);
            ASSERT_NE(selected, nullptr);
            EXPECT_NE(selected, original);
            const auto hash = cache.GetStats().lastPipelineStateHash;
            EXPECT_NE(hash, 0u);
            if (revision)
                EXPECT_NE(hash, hashes[i]) << "Pixel metadata changes must invalidate the PSO";
            hashes[i] = hash;
        }
        cache.Shutdown();
    }
}

TEST_F(PipelineCacheValidationFixture, DirectMaterialTransportRejectsMissingProgramOrFailedCreationWithoutLegacyFallback)
{
    RecordingShaderProgramProvider provider;
    FakeDevice device;
    PipelineCacheForValidation cache(provider);
    provider.rejectedAsset = "DefaultLitTransport.hlsl";
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();
    for (auto route : RVX_TRANSPORT_ROUTES)
    {
        const auto* entry = RVX_TRANSPORT_ENTRIES[static_cast<size_t>(route)];
        SCOPED_TRACE(entry);
        auto* original = RequestTransportRoute(cache, route, false);
        ASSERT_NE(original, nullptr);
        provider.rejectedAsset = "DefaultLitTransport.hlsl";
        provider.rejectedEntryPoint = entry;
        const auto before = device.capturedGraphicsPipelines.size();
        EXPECT_EQ(RequestTransportRoute(cache, route, true), nullptr);
        EXPECT_NE(cache.GetLastError().find(entry), std::string::npos);
        EXPECT_EQ(device.capturedGraphicsPipelines.size(), before);
        EXPECT_EQ(RequestTransportRoute(cache, route, false), original);
        provider.rejectedAsset.clear();
        device.failShaderCreation = true;
        EXPECT_EQ(RequestTransportRoute(cache, route, true), nullptr);
        device.failShaderCreation = false;
        EXPECT_EQ(device.capturedGraphicsPipelines.size(), before);
        device.failPipelineCreation = true;
        EXPECT_EQ(RequestTransportRoute(cache, route, true), nullptr);
        device.failPipelineCreation = false;
        ASSERT_NE(RequestTransportRoute(cache, route, true), nullptr) << cache.GetLastError();
        EXPECT_EQ(RequestTransportRoute(cache, route, false), original);
    }
}

TEST_F(PipelineCacheValidationFixture, DirectMaterialTransportRejectsUnsupportedRoutesBeforeLoadingShaders)
{
    for (const auto backend : {RVX::RHIBackendType::DX11, RVX::RHIBackendType::OpenGL, RVX::RHIBackendType::Metal})
    {
        RecordingShaderProgramProvider provider;
        FakeDevice device(backend);
        PipelineCacheForValidation cache(provider);
        ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();
        const auto before = provider.requests.size();
        for (auto route : RVX_TRANSPORT_ROUTES)
        {
            EXPECT_EQ(RequestTransportRoute(cache, route, true), nullptr);
            EXPECT_NE(cache.GetLastError().find("DX12 or Vulkan"), std::string::npos);
        }
        EXPECT_EQ(provider.requests.size(), before);
    }
    RecordingShaderProgramProvider provider;
    FakeDevice device;
    PipelineCacheForValidation cache(provider);
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();
    const auto before = provider.requests.size();
    for (auto route : {TransportRoute::Lit, TransportRoute::Surface})
        for (const auto variant : {RVX::MaterialPipelineVariant::Transparent,
                                   static_cast<RVX::MaterialPipelineVariant>(255)})
            EXPECT_EQ(RequestTransportRoute(cache, route, true,
                RVX::DefaultLitDirectVertexInputMode::Rigid, variant), nullptr);
    EXPECT_EQ(provider.requests.size(), before);
}

TEST_F(PipelineCacheValidationFixture, DefaultLitDirectVertexInputModesUseDistinctShadersLayoutsAndFormatPipelines)
{
    EXPECT_EQ(static_cast<RVX::uint8>(
                  RVX::DefaultLitDirectVertexInputMode::Rigid),
              0u);
    EXPECT_EQ(static_cast<RVX::uint8>(
                  RVX::DefaultLitDirectVertexInputMode::Skinned),
              1u);

    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    PipelineCacheForValidation cache;
    cache.SetRenderTargetFormats(RVX::RHIFormat::RGBA16_FLOAT,
                                 RVX::RHIFormat::RGBA16_FLOAT,
                                 RVX::RHIFormat::BGRA8_UNORM);
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();

    const RVX::RHIPipeline* legacySkinned =
        cache.GetPipelineForVariant(RVX::MaterialPipelineVariant::Opaque,
                                    RVX::RHIFormat::RGBA16_FLOAT);
    const RVX::RHIPipeline* explicitSkinned =
        cache.GetPipelineForVariant(RVX::MaterialPipelineVariant::Opaque,
                                    RVX::RHIFormat::RGBA16_FLOAT,
                                    RVX::DefaultLitDirectVertexInputMode::Skinned);
    const RVX::RHIPipeline* rigidRGBA16 =
        cache.GetPipelineForVariant(RVX::MaterialPipelineVariant::Opaque,
                                    RVX::RHIFormat::RGBA16_FLOAT,
                                    RVX::DefaultLitDirectVertexInputMode::Rigid);
    const RVX::RHIPipeline* rigidRGBA8 =
        cache.GetPipelineForVariant(RVX::MaterialPipelineVariant::Opaque,
                                    RVX::RHIFormat::RGBA8_UNORM,
                                    RVX::DefaultLitDirectVertexInputMode::Rigid);
    const RVX::RHIPipeline* rigidDefaultFormat =
        cache.GetPipelineForVariant(RVX::MaterialPipelineVariant::Opaque,
                                    RVX::RHIFormat::Unknown,
                                    RVX::DefaultLitDirectVertexInputMode::Rigid);
    const RVX::RHIPipeline* invalidInputMode =
        cache.GetPipelineForVariant(
            RVX::MaterialPipelineVariant::Opaque,
            RVX::RHIFormat::RGBA16_FLOAT,
            static_cast<RVX::DefaultLitDirectVertexInputMode>(255));

    ASSERT_NE(legacySkinned, nullptr);
    ASSERT_EQ(legacySkinned, explicitSkinned);
    ASSERT_NE(rigidRGBA16, nullptr);
    ASSERT_NE(rigidRGBA8, nullptr);
    ASSERT_EQ(rigidDefaultFormat, rigidRGBA16);
    EXPECT_EQ(invalidInputMode, nullptr);
    EXPECT_NE(cache.GetLastError().find("vertex input mode"),
              std::string::npos);
    EXPECT_NE(rigidRGBA16, explicitSkinned);
    EXPECT_NE(rigidRGBA16, rigidRGBA8);

    const auto findPipeline = [&device](const char* debugName, RVX::RHIFormat format)
        -> const RVX::RHIGraphicsPipelineDesc*
    {
        const auto it = std::find_if(
            device.capturedGraphicsPipelines.begin(),
            device.capturedGraphicsPipelines.end(),
            [debugName, format](const RVX::RHIGraphicsPipelineDesc& desc)
            {
                return desc.debugName != nullptr &&
                    std::string(desc.debugName) == debugName &&
                    desc.renderTargetFormats[0] == format;
            });
        return it == device.capturedGraphicsPipelines.end() ? nullptr : &(*it);
    };

    const RVX::RHIGraphicsPipelineDesc* const skinnedDesc =
        findPipeline("DefaultOpaquePipeline", RVX::RHIFormat::RGBA16_FLOAT);
    const RVX::RHIGraphicsPipelineDesc* const rigidRGBA16Desc =
        findPipeline("DefaultOpaqueRigidPipeline", RVX::RHIFormat::RGBA16_FLOAT);
    const RVX::RHIGraphicsPipelineDesc* const rigidRGBA8Desc =
        findPipeline("DefaultOpaqueRigidPipeline", RVX::RHIFormat::RGBA8_UNORM);
    ASSERT_NE(skinnedDesc, nullptr);
    ASSERT_NE(rigidRGBA16Desc, nullptr);
    ASSERT_NE(rigidRGBA8Desc, nullptr);

    EXPECT_NE(skinnedDesc->vertexShader, rigidRGBA16Desc->vertexShader);
    ASSERT_EQ(skinnedDesc->inputLayout.elements.size(), 7u);
    ASSERT_EQ(rigidRGBA16Desc->inputLayout.elements.size(), 5u);
    EXPECT_STREQ(rigidRGBA16Desc->inputLayout.elements[0].semanticName, "POSITION");
    EXPECT_STREQ(rigidRGBA16Desc->inputLayout.elements[1].semanticName, "NORMAL");
    EXPECT_STREQ(rigidRGBA16Desc->inputLayout.elements[2].semanticName, "TEXCOORD");
    EXPECT_STREQ(rigidRGBA16Desc->inputLayout.elements[3].semanticName, "TANGENT");
    EXPECT_STREQ(rigidRGBA16Desc->inputLayout.elements[4].semanticName, "TEXCOORD");
    EXPECT_EQ(rigidRGBA16Desc->inputLayout.elements[4].semanticIndex, 1u);
    EXPECT_EQ(rigidRGBA16Desc->inputLayout.elements[4].inputSlot, 7u);
    EXPECT_STREQ(skinnedDesc->inputLayout.elements[4].semanticName, "BLENDINDICES");
    EXPECT_STREQ(skinnedDesc->inputLayout.elements[5].semanticName, "BLENDWEIGHT");
    EXPECT_STREQ(skinnedDesc->inputLayout.elements[6].semanticName, "TEXCOORD");
    EXPECT_EQ(skinnedDesc->inputLayout.elements[6].semanticIndex, 1u);
    EXPECT_EQ(skinnedDesc->inputLayout.elements[6].inputSlot, 7u);
    EXPECT_EQ(rigidRGBA16Desc->renderTargetFormats[0], RVX::RHIFormat::RGBA16_FLOAT);
    EXPECT_EQ(rigidRGBA8Desc->renderTargetFormats[0], RVX::RHIFormat::RGBA8_UNORM);

    const size_t pipelineCountAfterFirstRequests = device.capturedGraphicsPipelines.size();
    EXPECT_EQ(cache.GetPipelineForVariant(RVX::MaterialPipelineVariant::Opaque,
                                          RVX::RHIFormat::RGBA16_FLOAT,
                                          RVX::DefaultLitDirectVertexInputMode::Rigid),
              rigidRGBA16);
    EXPECT_EQ(device.capturedGraphicsPipelines.size(), pipelineCountAfterFirstRequests);

    const std::string shader = ReadTextFile(FindShaderDirectory() / "DefaultLit.hlsl");
    EXPECT_NE(shader.find("struct RigidDirectVSInput"), std::string::npos);
    EXPECT_NE(shader.find("PSInput VSMainRigid(RigidDirectVSInput input)"), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture,
       SurfaceCullVariantsAreDistinctAcrossDirectAndIndirectPipelines)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()))
        << cache.GetLastError();

    const auto expectNoCullVariant = [&device](
                                         RVX::RHIPipeline* back,
                                         RVX::RHIPipeline* noCull,
                                         size_t pipelineCountBefore)
    {
        ASSERT_NE(nullptr, back);
        ASSERT_NE(nullptr, noCull);
        EXPECT_NE(back, noCull);
        ASSERT_EQ(pipelineCountBefore + 1u,
                  device.capturedGraphicsPipelines.size());
        EXPECT_EQ(RVX::RHICullMode::None,
                  device.capturedGraphicsPipelines.back()
                      .rasterizerState.cullMode);
    };

    RVX::RHIPipeline* const directBack = cache.GetPipelineForVariant(
        RVX::MaterialPipelineVariant::Opaque,
        RVX::RHIFormat::RGBA8_UNORM,
        RVX::DefaultLitDirectVertexInputMode::Rigid,
        RVX::MaterialCullMode::Back);
    ASSERT_NE(nullptr, directBack);
    ASSERT_FALSE(device.capturedGraphicsPipelines.empty());
    EXPECT_EQ(RVX::RHIFrontFace::CounterClockwise,
              device.capturedGraphicsPipelines.back()
                  .rasterizerState.frontFace);
    size_t pipelineCount = device.capturedGraphicsPipelines.size();
    RVX::RHIPipeline* const directMirrored = cache.GetPipelineForVariant(
        RVX::MaterialPipelineVariant::Opaque,
        RVX::RHIFormat::RGBA8_UNORM,
        RVX::DefaultLitDirectVertexInputMode::Rigid,
        RVX::MaterialCullMode::Back,
        true);
    ASSERT_NE(nullptr, directBack);
    ASSERT_NE(nullptr, directMirrored);
    EXPECT_NE(directBack, directMirrored);
    ASSERT_EQ(pipelineCount + 1u, device.capturedGraphicsPipelines.size());
    EXPECT_EQ(RVX::RHICullMode::Back,
              device.capturedGraphicsPipelines.back().rasterizerState.cullMode);
    EXPECT_EQ(RVX::RHIFrontFace::Clockwise,
              device.capturedGraphicsPipelines.back().rasterizerState.frontFace);
    pipelineCount = device.capturedGraphicsPipelines.size();
    RVX::RHIPipeline* const directNoCull = cache.GetPipelineForVariant(
        RVX::MaterialPipelineVariant::Opaque,
        RVX::RHIFormat::RGBA8_UNORM,
        RVX::DefaultLitDirectVertexInputMode::Rigid,
        RVX::MaterialCullMode::NoCull);
    expectNoCullVariant(directBack, directNoCull, pipelineCount);
    EXPECT_EQ(directNoCull,
              cache.GetPipelineForVariant(
                  RVX::MaterialPipelineVariant::Opaque,
                  RVX::RHIFormat::RGBA8_UNORM,
                  RVX::DefaultLitDirectVertexInputMode::Rigid,
                  RVX::MaterialCullMode::NoCull));
    pipelineCount = device.capturedGraphicsPipelines.size();
    RVX::RHIPipeline* const directMirroredNoCull =
        cache.GetPipelineForVariant(
            RVX::MaterialPipelineVariant::Opaque,
            RVX::RHIFormat::RGBA8_UNORM,
            RVX::DefaultLitDirectVertexInputMode::Rigid,
            RVX::MaterialCullMode::NoCull,
            true);
    ASSERT_NE(nullptr, directMirroredNoCull);
    EXPECT_NE(directNoCull, directMirroredNoCull);
    ASSERT_EQ(pipelineCount + 1u, device.capturedGraphicsPipelines.size());
    EXPECT_EQ(RVX::RHIFrontFace::Clockwise,
              device.capturedGraphicsPipelines.back()
                  .rasterizerState.frontFace);

    RVX::RHIPipeline* const gpuBack = cache.GetGPUDrivenPipelineForVariant(
        RVX::MaterialPipelineVariant::Opaque,
        RVX::RHIFormat::RGBA8_UNORM,
        RVX::MaterialCullMode::Back);
    pipelineCount = device.capturedGraphicsPipelines.size();
    RVX::RHIPipeline* const gpuMirrored = cache.GetGPUDrivenPipelineForVariant(
        RVX::MaterialPipelineVariant::Opaque,
        RVX::RHIFormat::RGBA8_UNORM,
        RVX::MaterialCullMode::Back,
        true);
    ASSERT_NE(nullptr, gpuBack);
    ASSERT_NE(nullptr, gpuMirrored);
    EXPECT_NE(gpuBack, gpuMirrored);
    ASSERT_EQ(pipelineCount + 1u, device.capturedGraphicsPipelines.size());
    EXPECT_EQ(RVX::RHIFrontFace::Clockwise,
              device.capturedGraphicsPipelines.back().rasterizerState.frontFace);
    pipelineCount = device.capturedGraphicsPipelines.size();
    RVX::RHIPipeline* const gpuNoCull = cache.GetGPUDrivenPipelineForVariant(
        RVX::MaterialPipelineVariant::Opaque,
        RVX::RHIFormat::RGBA8_UNORM,
        RVX::MaterialCullMode::NoCull);
    expectNoCullVariant(gpuBack, gpuNoCull, pipelineCount);
    pipelineCount = device.capturedGraphicsPipelines.size();
    RVX::RHIPipeline* const gpuMirroredNoCull =
        cache.GetGPUDrivenPipelineForVariant(
            RVX::MaterialPipelineVariant::Opaque,
            RVX::RHIFormat::RGBA8_UNORM,
            RVX::MaterialCullMode::NoCull,
            true);
    ASSERT_NE(nullptr, gpuMirroredNoCull);
    EXPECT_NE(gpuNoCull, gpuMirroredNoCull);
    ASSERT_EQ(pipelineCount + 1u, device.capturedGraphicsPipelines.size());
    EXPECT_EQ(RVX::RHIFrontFace::Clockwise,
              device.capturedGraphicsPipelines.back()
                  .rasterizerState.frontFace);

    RVX::RHIPipeline* const gpuSceneBack =
        cache.GetGPUScenePipelineForVariant(
            RVX::MaterialPipelineVariant::Opaque,
            RVX::RHIFormat::RGBA8_UNORM,
            RVX::MaterialCullMode::Back);
    pipelineCount = device.capturedGraphicsPipelines.size();
    RVX::RHIPipeline* const gpuSceneMirrored =
        cache.GetGPUScenePipelineForVariant(
            RVX::MaterialPipelineVariant::Opaque,
            RVX::RHIFormat::RGBA8_UNORM,
            RVX::MaterialCullMode::Back,
            true);
    ASSERT_NE(nullptr, gpuSceneBack);
    ASSERT_NE(nullptr, gpuSceneMirrored);
    EXPECT_NE(gpuSceneBack, gpuSceneMirrored);
    ASSERT_EQ(pipelineCount + 1u, device.capturedGraphicsPipelines.size());
    EXPECT_EQ(RVX::RHIFrontFace::Clockwise,
              device.capturedGraphicsPipelines.back().rasterizerState.frontFace);
    pipelineCount = device.capturedGraphicsPipelines.size();
    RVX::RHIPipeline* const gpuSceneNoCull =
        cache.GetGPUScenePipelineForVariant(
            RVX::MaterialPipelineVariant::Opaque,
            RVX::RHIFormat::RGBA8_UNORM,
            RVX::MaterialCullMode::NoCull);
    expectNoCullVariant(gpuSceneBack, gpuSceneNoCull, pipelineCount);
    pipelineCount = device.capturedGraphicsPipelines.size();
    RVX::RHIPipeline* const gpuSceneMirroredNoCull =
        cache.GetGPUScenePipelineForVariant(
            RVX::MaterialPipelineVariant::Opaque,
            RVX::RHIFormat::RGBA8_UNORM,
            RVX::MaterialCullMode::NoCull,
            true);
    ASSERT_NE(nullptr, gpuSceneMirroredNoCull);
    EXPECT_NE(gpuSceneNoCull, gpuSceneMirroredNoCull);
    ASSERT_EQ(pipelineCount + 1u, device.capturedGraphicsPipelines.size());
    EXPECT_EQ(RVX::RHIFrontFace::Clockwise,
              device.capturedGraphicsPipelines.back()
                  .rasterizerState.frontFace);

    EXPECT_EQ(nullptr,
              cache.GetPipelineForVariant(
                  RVX::MaterialPipelineVariant::Opaque,
                  RVX::RHIFormat::RGBA8_UNORM,
                  RVX::DefaultLitDirectVertexInputMode::Rigid,
                  static_cast<RVX::MaterialCullMode>(255)));
    EXPECT_NE(cache.GetLastError().find("cull mode"), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture,
       OpenGLSurfaceWindingUsesItsBackendFrontFaceConvention)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device(RVX::RHIBackendType::OpenGL);
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()))
        << cache.GetLastError();

    RVX::RHIPipeline* const canonical = cache.GetPipelineForVariant(
        RVX::MaterialPipelineVariant::Opaque,
        RVX::RHIFormat::RGBA8_UNORM,
        RVX::DefaultLitDirectVertexInputMode::Rigid,
        RVX::MaterialCullMode::Back,
        false);
    ASSERT_NE(nullptr, canonical);
    ASSERT_FALSE(device.capturedGraphicsPipelines.empty());
    EXPECT_EQ(RVX::RHIFrontFace::CounterClockwise,
              device.capturedGraphicsPipelines.back()
                  .rasterizerState.frontFace);

    RVX::RHIPipeline* const mirrored = cache.GetPipelineForVariant(
        RVX::MaterialPipelineVariant::Opaque,
        RVX::RHIFormat::RGBA8_UNORM,
        RVX::DefaultLitDirectVertexInputMode::Rigid,
        RVX::MaterialCullMode::Back,
        true);
    ASSERT_NE(nullptr, mirrored);
    EXPECT_NE(canonical, mirrored);
    EXPECT_EQ(RVX::RHIFrontFace::Clockwise,
              device.capturedGraphicsPipelines.back()
                  .rasterizerState.frontFace);

    RVX::RHIPipeline* const noCull = cache.GetPipelineForVariant(
        RVX::MaterialPipelineVariant::Opaque,
        RVX::RHIFormat::RGBA8_UNORM,
        RVX::DefaultLitDirectVertexInputMode::Rigid,
        RVX::MaterialCullMode::NoCull,
        false);
    RVX::RHIPipeline* const mirroredNoCull = cache.GetPipelineForVariant(
        RVX::MaterialPipelineVariant::Opaque,
        RVX::RHIFormat::RGBA8_UNORM,
        RVX::DefaultLitDirectVertexInputMode::Rigid,
        RVX::MaterialCullMode::NoCull,
        true);
    ASSERT_NE(nullptr, noCull);
    ASSERT_NE(nullptr, mirroredNoCull);
    EXPECT_NE(noCull, mirroredNoCull);
    EXPECT_EQ(RVX::RHICullMode::None,
              device.capturedGraphicsPipelines.back()
                  .rasterizerState.cullMode);
    EXPECT_EQ(RVX::RHIFrontFace::Clockwise,
              device.capturedGraphicsPipelines.back()
                  .rasterizerState.frontFace);
}

TEST_F(PipelineCacheValidationFixture,
       GPUSceneCullVariantsAreRetiredBeforeTheirRasterSubstrateIsReinitialized)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()))
        << cache.GetLastError();

    const auto requestAllGPUSceneCullVariants = [&cache]()
    {
        return std::array<RVX::RHIPipeline*, 8>{
            cache.GetGPUScenePipelineForVariant(
                RVX::MaterialPipelineVariant::Opaque,
                RVX::RHIFormat::RGBA8_UNORM,
                RVX::MaterialCullMode::Back),
            cache.GetGPUScenePipelineForVariant(
                RVX::MaterialPipelineVariant::Opaque,
                RVX::RHIFormat::RGBA8_UNORM,
                RVX::MaterialCullMode::NoCull),
            cache.GetGPUScenePipelineForVariant(
                RVX::MaterialPipelineVariant::Masked,
                RVX::RHIFormat::RGBA8_UNORM,
                RVX::MaterialCullMode::Back),
            cache.GetGPUScenePipelineForVariant(
                RVX::MaterialPipelineVariant::Masked,
                RVX::RHIFormat::RGBA8_UNORM,
                RVX::MaterialCullMode::NoCull),
            cache.GetGPUSceneInstancedMaterialPipelineForVariant(
                RVX::MaterialPipelineVariant::Opaque,
                RVX::RHIFormat::RGBA8_UNORM,
                RVX::MaterialCullMode::Back),
            cache.GetGPUSceneInstancedMaterialPipelineForVariant(
                RVX::MaterialPipelineVariant::Opaque,
                RVX::RHIFormat::RGBA8_UNORM,
                RVX::MaterialCullMode::NoCull),
            cache.GetGPUSceneDepthOnlyPipeline(RVX::MaterialCullMode::Back),
            cache.GetGPUSceneDepthOnlyPipeline(RVX::MaterialCullMode::NoCull)};
    };

    const size_t firstRequestStart = device.capturedGraphicsPipelines.size();
    const auto firstPipelines = requestAllGPUSceneCullVariants();
    for (RVX::RHIPipeline* pipeline : firstPipelines)
    {
        ASSERT_NE(nullptr, pipeline);
    }
    ASSERT_EQ(firstRequestStart + firstPipelines.size(),
              device.capturedGraphicsPipelines.size());

    // This exercises ResetGPUSceneRasterState through the public lifecycle.
    // All lazy cull variants must leave the shared cache before its GPU-scene
    // layout and shader substrate are released.
    cache.Shutdown();
    EXPECT_FALSE(cache.IsGPUSceneRasterReady());

    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()))
        << cache.GetLastError();
    const size_t secondRequestStart = device.capturedGraphicsPipelines.size();
    const RVX::uint64 secondRequestCreateCount =
        cache.GetStats().pipelineCreateCount;
    const auto secondPipelines = requestAllGPUSceneCullVariants();
    for (RVX::RHIPipeline* pipeline : secondPipelines)
    {
        ASSERT_NE(nullptr, pipeline);
    }
    EXPECT_EQ(secondRequestStart + secondPipelines.size(),
              device.capturedGraphicsPipelines.size());
    EXPECT_EQ(secondRequestCreateCount + secondPipelines.size(),
              cache.GetStats().pipelineCreateCount);

    // The freshly built variants are cached only within the new substrate.
    const size_t stablePipelineCount = device.capturedGraphicsPipelines.size();
    EXPECT_EQ(secondPipelines, requestAllGPUSceneCullVariants());
    EXPECT_EQ(stablePipelineCount, device.capturedGraphicsPipelines.size());
}

TEST_F(PipelineCacheValidationFixture,
       MaskedShadowPipelineOwnsAlphaPixelStageUV1AndCullVariant)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()))
        << cache.GetLastError();

    RVX::ShadowDepthBiasState bias;
    RVX::RHIPipeline* const back = cache.GetMaskedShadowDepthPipeline(
        bias,
        RVX::DefaultLitDirectVertexInputMode::Rigid,
        RVX::MaterialCullMode::Back);
    const size_t pipelineCount = device.capturedGraphicsPipelines.size();
    RVX::RHIPipeline* const noCull = cache.GetMaskedShadowDepthPipeline(
        bias,
        RVX::DefaultLitDirectVertexInputMode::Rigid,
        RVX::MaterialCullMode::NoCull);
    ASSERT_NE(nullptr, back);
    ASSERT_NE(nullptr, noCull);
    EXPECT_NE(back, noCull);
    ASSERT_EQ(pipelineCount + 1u, device.capturedGraphicsPipelines.size());

    const RVX::RHIGraphicsPipelineDesc& desc =
        device.capturedGraphicsPipelines.back();
    EXPECT_STREQ("MaskedShadowDepthPipeline", desc.debugName);
    EXPECT_NE(nullptr, desc.pixelShader);
    EXPECT_EQ(RVX::RHICullMode::None, desc.rasterizerState.cullMode);
    ASSERT_EQ(3u, desc.inputLayout.elements.size());
    EXPECT_EQ(0u, desc.inputLayout.elements[0].inputSlot);
    EXPECT_EQ(2u, desc.inputLayout.elements[1].inputSlot);
    EXPECT_EQ(7u, desc.inputLayout.elements[2].inputSlot);
    EXPECT_STREQ("TEXCOORD", desc.inputLayout.elements[2].semanticName);
    EXPECT_EQ(1u, desc.inputLayout.elements[2].semanticIndex);
}

TEST_F(PipelineCacheValidationFixture,
       MaskedDepthOnlyPipelineCreationFailureIsVisible)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    device.failGraphicsPipelineDebugName = "MaskedDepthOnlyPipeline";
    PipelineCacheForValidation cache;

    EXPECT_FALSE(cache.Initialize(&device, FindShaderDirectory().string()));
    EXPECT_NE(cache.GetLastError().find("masked depth-only pipeline"),
              std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, TAAResolvePipelineCreationFailureIsVisible)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    device.failGraphicsPipelineDebugName = "TAAResolvePipeline";
    PipelineCacheForValidation cache;

    EXPECT_FALSE(cache.Initialize(&device, FindShaderDirectory().string()));
    EXPECT_NE(cache.GetLastError().find("TAA resolve pipeline"),
              std::string::npos);
}

TEST_F(PipelineCacheValidationFixture,
       RigidObjectBatchMatchesIndividualRecordsAndSharesEachPageDescriptor)
{
    if (!HasShaderFixtures())
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";

    for (const auto backend : {RVX::RHIBackendType::DX12, RVX::RHIBackendType::Vulkan})
    {
        FakeDevice device(backend);
        PipelineCacheForValidation cache;
        ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()))
            << cache.GetLastError();
        RVX::Mat4 previousView = RVX::Mat4Identity();
        previousView[1][1] = 3.0f;
        previousView[3][0] = 11.0f;
        std::array<RVX::ObjectConstantBinding, 4> individual;
        std::vector<RVX::RigidObjectConstantInput> inputs(8192);
        for (size_t i = 0; i < inputs.size(); ++i)
        {
            auto& input = inputs[i];
            input.worldMatrix[3][0] = static_cast<float>(i + 1);
            input.normalMatrix[0][1] = -2.5f;
            input.previousWorldMatrix[3][1] = static_cast<float>(i + 7);
            input.previousWorldViewProjectionValid = (i & 1u) != 0;
            input.receivesShadow = (i & 2u) != 0;
            if (i < individual.size())
            {
                ASSERT_TRUE(cache.CreateObjectConstantBinding(
                    input.worldMatrix, input.normalMatrix, input.previousWorldMatrix, previousView,
                    input.previousWorldViewProjectionValid, input.receivesShadow,
                    {}, {}, nullptr, individual[i]));
            }
        }
        const auto descriptorCount = device.capturedDescriptorSetDescs.size();
        std::vector<RVX::ObjectConstantBinding> batch;
        ASSERT_TRUE(cache.CreateRigidObjectConstantBindings(inputs, previousView, batch));
        ASSERT_EQ(batch.size(), inputs.size());
        EXPECT_EQ(device.capturedDescriptorSetDescs.size(), descriptorCount + 1);
        const auto bytes = [](const RVX::ObjectConstantBinding& binding)
        {
            return static_cast<const FakeBuffer*>(binding.constantBuffer.Get())->GetStorage().data() +
                   binding.dynamicOffsets[0];
        };
        const size_t secondPage = inputs.size() - individual.size();
        const auto stride = individual[1].dynamicOffsets[0];
        ASSERT_EQ(stride, 256u);
        ASSERT_NE(batch[secondPage].pageIdentity, individual.front().pageIdentity);
        EXPECT_NE(batch[secondPage].constantBuffer.Get(), individual.front().constantBuffer.Get());
        EXPECT_NE(batch[secondPage].descriptorSet.Get(), individual.front().descriptorSet.Get());
        for (size_t i = 0; i < batch.size(); ++i)
        {
            const auto& binding = batch[i];
            ASSERT_TRUE(binding.IsValid());
            const auto& page = i < secondPage ? individual.front() : batch[secondPage];
            EXPECT_EQ(binding.pageIdentity, page.pageIdentity);
            EXPECT_EQ(binding.constantBuffer.Get(), page.constantBuffer.Get());
            EXPECT_EQ(binding.descriptorSet.Get(), page.descriptorSet.Get());
            EXPECT_EQ(binding.dynamicOffsets[0],
                      (i < secondPage ? i + individual.size() : i - secondPage) * stride);
            EXPECT_EQ(binding.instanceBuffer.Get(), individual.front().instanceBuffer.Get());
            EXPECT_EQ(binding.skinningPalettes.currentPaletteBuffer.Get(),
                      individual.front().skinningPalettes.currentPaletteBuffer.Get());
            EXPECT_EQ(binding.skinningPalettes.previousPaletteBuffer.Get(),
                      individual.front().skinningPalettes.previousPaletteBuffer.Get());
            if (i < individual.size())
            {
                // The batch must match the scalar upload through the zero-filled tail.
                EXPECT_EQ(std::memcmp(bytes(individual[i]), bytes(binding), stride), 0);
            }
        }
        RVX::ObjectConstants last{};
        std::memcpy(&last, bytes(batch.back()), sizeof(last));
        EXPECT_FLOAT_EQ(last.world[3][0], 8192.0f);
        EXPECT_FLOAT_EQ(last.objectVelocityParams.x, 1.0f);
        EXPECT_FLOAT_EQ(last.objectVelocityParams.y, 1.0f);
        EXPECT_FLOAT_EQ(last.objectVelocityParams.z,
                        backend == RVX::RHIBackendType::Vulkan ? -1.0f : 1.0f);
        const auto* storage = batch.data();
        const auto retained = batch.back();
        previousView[3][0] = -17.0f;
        ASSERT_TRUE(cache.CreateRigidObjectConstantBindings(
            std::span(inputs).first(2), previousView, batch));
        ASSERT_EQ(batch.size(), 2u);
        EXPECT_EQ(batch.data(), storage);
        EXPECT_EQ(std::memcmp(&last, bytes(retained), sizeof(last)), 0);
        RVX::ObjectConstants moved{};
        std::memcpy(&moved, bytes(batch.back()), sizeof(moved));
        EXPECT_FLOAT_EQ(moved.previousWorldViewProjection[3][0], -17.0f);
        EXPECT_FLOAT_EQ(moved.world[3][0], 2.0f);

        cache.ReleaseUnsubmittedObjectConstants();
        ASSERT_TRUE(cache.CreateRigidObjectConstantBindings(
            std::span(inputs).first(1), previousView, batch));
        ASSERT_EQ(batch.size(), 1u);
        EXPECT_EQ(batch.front().dynamicOffsets[0], 0u);
        EXPECT_EQ(batch.front().descriptorSet.Get(), individual.front().descriptorSet.Get());
    }
}

TEST_F(PipelineCacheValidationFixture,
       RigidObjectBatchRebuildsEverySlotAcrossGrowthAndInvalidHistory)
{
    if (!HasShaderFixtures())
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";

    for (const auto backend : {RVX::RHIBackendType::DX12, RVX::RHIBackendType::Vulkan})
    {
        FakeDevice device(backend);
        PipelineCacheForValidation cache;
        ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()));
        std::vector<RVX::RigidObjectConstantInput> rows;
        std::vector<RVX::ObjectConstantBinding> batch;
        const auto bytes = [](const RVX::ObjectConstantBinding& binding)
        {
            return static_cast<const FakeBuffer*>(binding.constantBuffer.Get())->GetStorage().data() +
                   binding.dynamicOffsets[0];
        };

        // Include a batch larger than one page. A failed call between two
        // smaller ones must not leave a partially written, reusable CPU row.
        RVX::Mat4 previous = RVX::Mat4Identity();
        bool alternate = false;
        for (size_t count : {3u, 3u, 64u, 7u, 8193u, 2u, 2u})
        {
            SCOPED_TRACE(count);
            rows.resize(count);
            alternate = !alternate;
            previous[3][1] -= 0.75f;
            for (size_t i = 0; i < count; ++i)
            {
                rows[i].worldMatrix[3][0] = static_cast<float>(count + i);
                rows[i].previousWorldMatrix[3][1] = -static_cast<float>(i);
                rows[i].receivesShadow = alternate != (i % 2u == 0);
                rows[i].previousWorldViewProjectionValid = alternate != (i % 3u == 0);
            }
            if (count == 7u)
            {
                rows.back().worldMatrix[3][0] = std::numeric_limits<float>::infinity();
                EXPECT_FALSE(cache.CreateRigidObjectConstantBindings(rows, previous, batch));
                EXPECT_TRUE(batch.empty());
                rows.back().worldMatrix[3][0] = 13.0f;
            }
            ASSERT_TRUE(cache.CreateRigidObjectConstantBindings(rows, previous, batch));
            ASSERT_EQ(batch.size(), count);
            for (const size_t index : {size_t{0}, count / 2, count - 1})
            {
                const auto& in = rows[index];
                RVX::ObjectConstantBinding single;
                ASSERT_TRUE(cache.CreateObjectConstantBinding(
                    in.worldMatrix, in.normalMatrix, in.previousWorldMatrix, previous,
                    in.previousWorldViewProjectionValid, in.receivesShadow,
                    {}, {}, nullptr, single));
                ASSERT_TRUE(batch[index].IsValid());
                EXPECT_EQ(std::memcmp(bytes(single), bytes(batch[index]), 256u), 0);
            }
        }
    }
}

TEST_F(PipelineCacheValidationFixture,
       RigidObjectBatchValidatesEveryMatrixLaneBeforePublishing)
{
    if (!HasShaderFixtures())
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";

    FakeDevice device;
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()))
        << cache.GetLastError();

    using Limits = std::numeric_limits<float>;
    std::vector<RVX::RigidObjectConstantInput> rows(3);
    std::vector<RVX::ObjectConstantBinding> bindings;
    for (const float value : {Limits::infinity(), -Limits::infinity(), Limits::quiet_NaN(),
                              -Limits::quiet_NaN(),
                              Limits::has_signaling_NaN ? Limits::signaling_NaN() : Limits::infinity(),
                              Limits::max(), Limits::lowest(),
                              Limits::min(), Limits::denorm_min(), -Limits::denorm_min(), -0.0f})
    {
        const bool finite = std::isfinite(value);
        for (int column = 0; column != 4; ++column)
        {
            for (int lane = 0; lane != 4; ++lane)
            {
                RVX::Mat4 previousView = RVX::Mat4Identity();
                auto& middle = rows[1];
                // Even unused history must be finite. Rejecting the middle
                // row must not publish the already validated first row.
                middle.previousWorldViewProjectionValid = false;
                for (auto* matrix : {&middle.worldMatrix, &middle.normalMatrix,
                                     &middle.previousWorldMatrix, &previousView})
                {
                    auto& element = (*matrix)[column][lane];
                    const float saved = element;
                    element = value;
                    ASSERT_EQ(cache.CreateRigidObjectConstantBindings(rows, previousView, bindings), finite)
                        << column << ", " << lane << ", value " << value;
                    ASSERT_EQ(bindings.size(), finite ? rows.size() : 0u);
                    element = saved;
                    bindings.clear();
                    cache.ReleaseUnsubmittedObjectConstants();
                }
            }
        }
    }

    // OR-ing columns before comparing exponents would mistake this pair
    // of finite values for a non-finite one.
    rows[1].worldMatrix[0][0] = 0x1p+127f;
    rows[1].worldMatrix[1][0] = Limits::min();
    rows[1].previousWorldViewProjectionValid = true;
    rows[1].previousWorldMatrix[0][0] = Limits::min();
    RVX::Mat4 previousView = RVX::Mat4Identity();
    previousView[0][0] = 0.5f;
    ASSERT_TRUE(cache.CreateRigidObjectConstantBindings(rows, previousView, bindings));
    ASSERT_EQ(bindings.size(), rows.size());

    RVX::ObjectConstantBinding single;
    const auto& row = rows[1];
    ASSERT_TRUE(cache.CreateObjectConstantBinding(
        row.worldMatrix, row.normalMatrix, row.previousWorldMatrix, previousView,
        true, row.receivesShadow, {}, {}, nullptr, single));
    const auto bytes = [](const RVX::ObjectConstantBinding& binding)
    {
        return static_cast<const FakeBuffer*>(binding.constantBuffer.Get())->GetStorage().data() +
               binding.dynamicOffsets[0];
    };
    EXPECT_EQ(std::memcmp(bytes(single), bytes(bindings[1]), sizeof(RVX::ObjectConstants)), 0);
}

TEST_F(PipelineCacheValidationFixture,
       RigidObjectBatchRejectsInvalidInputsAndNeverPublishesPartialBindings)
{
    if (!HasShaderFixtures())
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";

    FakeDevice device;
    PipelineCacheForValidation cache;
    const auto identity = RVX::Mat4Identity();
    std::vector<RVX::RigidObjectConstantInput> inputs(2);
    std::vector<RVX::ObjectConstantBinding> batch(1);
    EXPECT_FALSE(cache.CreateRigidObjectConstantBindings(inputs, identity, batch));
    EXPECT_TRUE(batch.empty());
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()))
        << cache.GetLastError();
    batch.resize(1);
    EXPECT_FALSE(cache.CreateRigidObjectConstantBindings({}, identity, batch));
    EXPECT_TRUE(batch.empty());
    inputs.back().normalMatrix[1][1] = std::numeric_limits<float>::quiet_NaN();
    EXPECT_FALSE(cache.CreateRigidObjectConstantBindings(inputs, identity, batch));
    EXPECT_TRUE(batch.empty());
    inputs.back() = {};
    inputs.back().previousWorldViewProjectionValid = true;
    inputs.back().previousWorldMatrix[0][0] = std::numeric_limits<float>::max();
    RVX::Mat4 overflow = identity;
    overflow[0][0] = 2.0f;
    EXPECT_FALSE(cache.CreateRigidObjectConstantBindings(inputs, overflow, batch));
    EXPECT_TRUE(batch.empty());
    inputs.back() = {};

    device.failBufferCreation = true;
    EXPECT_FALSE(cache.CreateRigidObjectConstantBindings(inputs, identity, batch));
    EXPECT_TRUE(batch.empty());
    device.failBufferCreation = false;
    device.rejectCommitName = "ObjectConstantUpload";
    EXPECT_FALSE(cache.CreateRigidObjectConstantBindings(inputs, identity, batch));
    EXPECT_TRUE(batch.empty());
    device.rejectCommitName.clear();
    ASSERT_TRUE(cache.CreateRigidObjectConstantBindings(inputs, identity, batch));
    ASSERT_EQ(batch.size(), 2u);
    const auto first = batch.front();
    ASSERT_EQ(first.dynamicOffsets[0], 0u);

    // The first page already has a cached descriptor. Fail only when the
    // batch crosses onto a new page, after earlier ranges have committed.
    device.failDescriptorSetCreation = true;
    inputs.resize(8192);
    EXPECT_FALSE(cache.CreateRigidObjectConstantBindings(inputs, identity, batch));
    EXPECT_TRUE(batch.empty());
    device.failDescriptorSetCreation = false;
    inputs.resize(1);
    ASSERT_TRUE(cache.CreateRigidObjectConstantBindings(inputs, identity, batch));
    ASSERT_EQ(batch.size(), 1u);
    EXPECT_NE(batch.front().pageIdentity, first.pageIdentity);
    EXPECT_GT(batch.front().dynamicOffsets[0], 0u);
    cache.ReleaseUnsubmittedObjectConstants();
    ASSERT_TRUE(cache.CreateRigidObjectConstantBindings(inputs, identity, batch));
    ASSERT_EQ(batch.size(), 1u);
    EXPECT_EQ(batch.front().pageIdentity, first.pageIdentity);
    EXPECT_EQ(batch.front().dynamicOffsets[0], 0u);
}

TEST_F(PipelineCacheValidationFixture,
       PagedObjectConstantsPreserveSlot8191AndStartSlot8192AtZero)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()))
        << cache.GetLastError();

    RVX::ObjectConstantBinding first;
    RVX::ObjectConstantBinding finalFirstPage;
    RVX::ObjectConstantBinding firstSecondPage;
    for (RVX::uint32 index = 0; index != 8193; ++index)
    {
        RVX::Mat4 world = RVX::Mat4Identity();
        world[3][0] = static_cast<float>(index);
        RVX::ObjectConstantBinding binding;
        ASSERT_TRUE(cache.CreateObjectConstantBinding(
            world,
            RVX::Mat4Identity(),
            RVX::Mat4Identity(),
            RVX::Mat4Identity(),
            false,
            true,
            {},
            {},
            nullptr,
            binding));
        if (index == 0)
        {
            first = binding;
        }
        else if (index == 8191)
        {
            finalFirstPage = binding;
        }
        else if (index == 8192)
        {
            firstSecondPage = binding;
        }
    }

    ASSERT_TRUE(first.IsValid());
    ASSERT_TRUE(finalFirstPage.IsValid());
    ASSERT_TRUE(firstSecondPage.IsValid());
    EXPECT_EQ(first.pageIdentity, finalFirstPage.pageIdentity);
    EXPECT_NE(first.pageIdentity, firstSecondPage.pageIdentity);
    EXPECT_EQ(0u, first.dynamicOffsets[0]);
    EXPECT_EQ(0u, firstSecondPage.dynamicOffsets[0]);
    EXPECT_GT(finalFirstPage.dynamicOffsets[0], first.dynamicOffsets[0]);
    EXPECT_NE(first.constantBuffer.Get(), firstSecondPage.constantBuffer.Get());
    const auto* firstPage = static_cast<const FakeBuffer*>(finalFirstPage.constantBuffer.Get());
    ASSERT_NE(nullptr, firstPage);
    RVX::ObjectConstants retainedConstants{};
    std::memcpy(&retainedConstants,
                firstPage->GetStorage().data() + finalFirstPage.dynamicOffsets[0],
                sizeof(retainedConstants));
    EXPECT_FLOAT_EQ(8191.0f, retainedConstants.world[3][0]);
}

TEST_F(PipelineCacheValidationFixture,
       RejectedObjectConstantRecordingReleasesItsPageWithoutOverwrite)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()))
        << cache.GetLastError();

    RVX::ObjectConstantBinding rejected;
    ASSERT_TRUE(cache.CreateObjectConstantBinding(
        RVX::Mat4Identity(), RVX::Mat4Identity(), RVX::Mat4Identity(),
        RVX::Mat4Identity(), false, true, {}, {}, nullptr, rejected));
    cache.ReleaseUnsubmittedObjectConstants();

    RVX::ObjectConstantBinding retry;
    ASSERT_TRUE(cache.CreateObjectConstantBinding(
        RVX::Mat4Identity(), RVX::Mat4Identity(), RVX::Mat4Identity(),
        RVX::Mat4Identity(), false, true, {}, {}, nullptr, retry));
    EXPECT_EQ(rejected.pageIdentity, retry.pageIdentity);
    EXPECT_EQ(0u, retry.dynamicOffsets[0]);
    EXPECT_FALSE(cache.NotifyObjectConstantSubmission(RVX::GPUCompletionToken{}));
}

TEST_F(PipelineCacheValidationFixture,
       ExternalObjectConstantDescriptorsAreFreshAndRetainTheirInstanceBuffer)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()))
        << cache.GetLastError();

    const auto countPagedObjectDescriptors = [&device]()
    {
        return static_cast<size_t>(std::count_if(
            device.capturedDescriptorSetDescs.begin(),
            device.capturedDescriptorSetDescs.end(),
            [](const RVX::RHIDescriptorSetDesc& desc)
            {
                return desc.debugName != nullptr &&
                       std::string_view(desc.debugName) ==
                           "PagedObjectConstantDescriptorSet";
            }));
    };
    const auto createBinding = [&cache](RVX::RHIBuffer* instanceBuffer,
                                        RVX::ObjectConstantBinding& outBinding)
    {
        return cache.CreateObjectConstantBinding(
            RVX::Mat4Identity(),
            RVX::Mat4Identity(),
            RVX::Mat4Identity(),
            RVX::Mat4Identity(),
            false,
            true,
            {},
            {},
            instanceBuffer,
            outBinding);
    };

    RVX::RHIBufferDesc instanceDesc;
    instanceDesc.size = 256;
    instanceDesc.usage = RVX::RHIBufferUsage::Structured |
                         RVX::RHIBufferUsage::ShaderResource;
    instanceDesc.memoryType = RVX::RHIMemoryType::Upload;
    instanceDesc.stride = 16;
    instanceDesc.debugName = "ValidationExternalInstance";
    RVX::RHIBufferRef external = device.CreateBuffer(instanceDesc);
    ASSERT_TRUE(external);

    RVX::ObjectConstantBinding first;
    const RVX::uint32 initialReferenceCount = external->GetRefCount();
    ASSERT_TRUE(createBinding(external.Get(), first));
    ASSERT_TRUE(first.IsValid());
    EXPECT_TRUE(first.requiresInstanceBuffer);
    EXPECT_EQ(external.Get(), first.instanceBuffer.Get());
    EXPECT_EQ(initialReferenceCount + 1u, external->GetRefCount());
    const size_t descriptorsAfterFirst = countPagedObjectDescriptors();

    RVX::ObjectConstantBinding second;
    ASSERT_TRUE(createBinding(external.Get(), second));
    EXPECT_EQ(first.pageIdentity, second.pageIdentity);
    EXPECT_NE(first.descriptorSet.Get(), second.descriptorSet.Get());
    EXPECT_EQ(descriptorsAfterFirst + 1u, countPagedObjectDescriptors());

    RVX::RHIBuffer* const firstExternal = external.Get();
    external.Reset();
    EXPECT_EQ(firstExternal, first.instanceBuffer.Get());
    EXPECT_EQ(firstExternal, second.instanceBuffer.Get());

    const RVX::uint64 reusedPageIdentity = first.pageIdentity;
    first = {};
    second = {};
    cache.ReleaseUnsubmittedObjectConstants();

    RVX::RHIBufferRef replacement = device.CreateBuffer(instanceDesc);
    ASSERT_TRUE(replacement);
    const size_t descriptorsBeforeReplacement = countPagedObjectDescriptors();
    RVX::ObjectConstantBinding replacementBinding;
    ASSERT_TRUE(createBinding(replacement.Get(), replacementBinding));
    EXPECT_EQ(reusedPageIdentity, replacementBinding.pageIdentity);
    EXPECT_EQ(descriptorsBeforeReplacement + 1u, countPagedObjectDescriptors());
    EXPECT_EQ(replacement.Get(), replacementBinding.instanceBuffer.Get());
}

TEST_F(PipelineCacheValidationFixture,
       FallbackObjectConstantDescriptorsRemainCachedAcrossPageReuse)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device;
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()))
        << cache.GetLastError();

    const auto countPagedObjectDescriptors = [&device]()
    {
        return static_cast<size_t>(std::count_if(
            device.capturedDescriptorSetDescs.begin(),
            device.capturedDescriptorSetDescs.end(),
            [](const RVX::RHIDescriptorSetDesc& desc)
            {
                return desc.debugName != nullptr &&
                       std::string_view(desc.debugName) ==
                           "PagedObjectConstantDescriptorSet";
            }));
    };
    const auto createFallbackBinding = [&cache](RVX::ObjectConstantBinding& outBinding)
    {
        return cache.CreateObjectConstantBinding(
            RVX::Mat4Identity(),
            RVX::Mat4Identity(),
            RVX::Mat4Identity(),
            RVX::Mat4Identity(),
            false,
            true,
            {},
            {},
            nullptr,
            outBinding);
    };

    RVX::ObjectConstantBinding first;
    ASSERT_TRUE(createFallbackBinding(first));
    ASSERT_TRUE(first.IsValid());
    ASSERT_TRUE(first.instanceBuffer);
    const size_t descriptorsAfterFirst = countPagedObjectDescriptors();

    RVX::ObjectConstantBinding second;
    ASSERT_TRUE(createFallbackBinding(second));
    EXPECT_EQ(first.pageIdentity, second.pageIdentity);
    EXPECT_EQ(first.descriptorSet.Get(), second.descriptorSet.Get());
    EXPECT_EQ(descriptorsAfterFirst, countPagedObjectDescriptors());

    const RVX::uint64 reusedPageIdentity = first.pageIdentity;
    RVX::RHIDescriptorSet* const cachedDescriptor = first.descriptorSet.Get();
    first = {};
    second = {};
    cache.ReleaseUnsubmittedObjectConstants();

    RVX::ObjectConstantBinding reused;
    ASSERT_TRUE(createFallbackBinding(reused));
    EXPECT_EQ(reusedPageIdentity, reused.pageIdentity);
    EXPECT_EQ(cachedDescriptor, reused.descriptorSet.Get());
    EXPECT_EQ(descriptorsAfterFirst, countPagedObjectDescriptors());
}

TEST_F(PipelineCacheValidationFixture,
       ForwardSurfaceDataPipelineFamilyUsesSixTargetSelectedLobeReflectionABI)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    RecordingShaderProgramProvider provider;
    FakeDevice device(RVX::RHIBackendType::DX12);
    PipelineCacheForValidation cache(provider);
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()))
        << cache.GetLastError();
    ASSERT_TRUE(cache.IsForwardSurfaceDataPipelineFamilyReady());

    const auto surfaceDataPixelRequest = std::find_if(
        provider.requests.begin(), provider.requests.end(),
        [](const RVX::ShaderProgramRequest& request)
        {
            return request.logicalAssetId == "DefaultLit.hlsl" &&
                   request.stage == RVX::RHIShaderStage::Pixel &&
                   request.entryPoint == "PSForwardSurfaceData";
        });
    ASSERT_NE(provider.requests.end(), surfaceDataPixelRequest);

    const size_t pipelineStart = device.capturedGraphicsPipelines.size();
    ASSERT_NE(nullptr, cache.GetForwardSurfaceDataPipelineForVariant(
                           RVX::MaterialPipelineVariant::Opaque,
                           RVX::RHIFormat::RGBA16_FLOAT,
                           RVX::DefaultLitDirectVertexInputMode::Rigid));
    ASSERT_EQ(pipelineStart + 1u, device.capturedGraphicsPipelines.size());

    const RVX::RHIGraphicsPipelineDesc& pipeline =
        device.capturedGraphicsPipelines.back();
    ASSERT_EQ(6u, pipeline.numRenderTargets);
    const std::array<RVX::RHIFormat, 6> expectedFormats = {
        RVX::RHIFormat::RGBA16_FLOAT,
        RVX::RHIFormat::RGBA8_UNORM,
        RVX::RHIFormat::R32_UINT,
        RVX::RHIFormat::RGBA16_FLOAT,
        RVX::RHIFormat::RGBA16_FLOAT,
        RVX::RHIFormat::RGBA16_FLOAT};
    for (size_t target = 0; target < expectedFormats.size(); ++target)
    {
        EXPECT_EQ(expectedFormats[target], pipeline.renderTargetFormats[target])
            << "target=" << target;
    }
    EXPECT_EQ(RVX::RHIFormat::D32_FLOAT, pipeline.depthStencilFormat);
}

TEST_F(PipelineCacheValidationFixture,
       DeferredGBufferPipelineFamilyUsesCanonicalMRTABIAndCookedPixelEntry)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    RecordingShaderProgramProvider provider;
    FakeDevice device(RVX::RHIBackendType::DX12);
    PipelineCacheForValidation cache(provider);
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()))
        << cache.GetLastError();
    ASSERT_TRUE(cache.IsGBufferPipelineFamilyReady());

    const auto gBufferPixelRequest = std::find_if(
        provider.requests.begin(), provider.requests.end(),
        [](const RVX::ShaderProgramRequest& request)
        {
            return request.stage == RVX::RHIShaderStage::Pixel &&
                   request.entryPoint == "PSGBuffer";
        });
    ASSERT_NE(provider.requests.end(), gBufferPixelRequest);
    EXPECT_EQ("DefaultLit.hlsl", gBufferPixelRequest->logicalAssetId);

    const size_t pipelineStart = device.capturedGraphicsPipelines.size();
    RVX::RHIPipeline* const rigid = cache.GetGBufferPipelineForVariant(
        RVX::MaterialPipelineVariant::Opaque,
        RVX::DefaultLitDirectVertexInputMode::Rigid);
    RVX::RHIPipeline* const skinned = cache.GetGBufferPipelineForVariant(
        RVX::MaterialPipelineVariant::Masked,
        RVX::DefaultLitDirectVertexInputMode::Skinned);
    RVX::RHIPipeline* const gpuDriven =
        cache.GetGPUDrivenGBufferPipelineForVariant(
            RVX::MaterialPipelineVariant::Opaque);
    RVX::RHIPipeline* const instanced =
        cache.GetInstancedMaterialGBufferPipelineForVariant(
            RVX::MaterialPipelineVariant::Opaque);
    RVX::RHIPipeline* const gpuScene =
        cache.GetGPUSceneGBufferPipelineForVariant(
            RVX::MaterialPipelineVariant::Opaque);
    RVX::RHIPipeline* const gpuSceneInstanced =
        cache.GetGPUSceneInstancedMaterialGBufferPipelineForVariant(
            RVX::MaterialPipelineVariant::Opaque);

    ASSERT_NE(nullptr, rigid);
    ASSERT_NE(nullptr, skinned);
    ASSERT_NE(nullptr, gpuDriven);
    ASSERT_NE(nullptr, instanced);
    ASSERT_NE(nullptr, gpuScene);
    ASSERT_NE(nullptr, gpuSceneInstanced);
    ASSERT_EQ(pipelineStart + 6u, device.capturedGraphicsPipelines.size());

    const std::array<RVX::RHIFormat, 4> expectedFormats = {
        RVX::RHIFormat::RGBA8_UNORM_SRGB,
        RVX::RHIFormat::RGBA8_UNORM,
        RVX::RHIFormat::RGBA16_FLOAT,
        RVX::RHIFormat::R32_UINT};
    for (size_t index = pipelineStart;
         index < device.capturedGraphicsPipelines.size(); ++index)
    {
        const RVX::RHIGraphicsPipelineDesc& desc =
            device.capturedGraphicsPipelines[index];
        EXPECT_EQ(4u, desc.numRenderTargets) << desc.debugName;
        EXPECT_EQ(RVX::RHIFormat::D32_FLOAT, desc.depthStencilFormat)
            << desc.debugName;
        EXPECT_NE(nullptr, desc.pixelShader) << desc.debugName;
        for (size_t targetIndex = 0; targetIndex < expectedFormats.size();
             ++targetIndex)
        {
            EXPECT_EQ(expectedFormats[targetIndex],
                      desc.renderTargetFormats[targetIndex])
                << desc.debugName << " target=" << targetIndex;
        }
    }

    const size_t pipelineCountBeforeCacheHit =
        device.capturedGraphicsPipelines.size();
    EXPECT_EQ(rigid,
              cache.GetGBufferPipelineForVariant(
                  RVX::MaterialPipelineVariant::Opaque,
                  RVX::DefaultLitDirectVertexInputMode::Rigid));
    EXPECT_EQ(pipelineCountBeforeCacheHit,
              device.capturedGraphicsPipelines.size());

    const size_t pipelineCountBeforeRejectedRequests =
        device.capturedGraphicsPipelines.size();
    EXPECT_EQ(nullptr, cache.GetGBufferPipelineForVariant(
                           RVX::MaterialPipelineVariant::Transparent,
                           RVX::DefaultLitDirectVertexInputMode::Rigid));
    EXPECT_EQ(nullptr, cache.GetGPUDrivenGBufferPipelineForVariant(
                           RVX::MaterialPipelineVariant::Transparent));
    EXPECT_EQ(nullptr, cache.GetInstancedMaterialGBufferPipelineForVariant(
                           RVX::MaterialPipelineVariant::Transparent));
    EXPECT_EQ(nullptr, cache.GetGPUSceneGBufferPipelineForVariant(
                           RVX::MaterialPipelineVariant::Transparent));
    EXPECT_EQ(nullptr,
              cache.GetGPUSceneInstancedMaterialGBufferPipelineForVariant(
                  RVX::MaterialPipelineVariant::Transparent));
    EXPECT_EQ(nullptr, cache.GetGBufferPipelineForVariant(
                           static_cast<RVX::MaterialPipelineVariant>(255),
                           RVX::DefaultLitDirectVertexInputMode::Rigid));
    EXPECT_EQ(pipelineCountBeforeRejectedRequests,
              device.capturedGraphicsPipelines.size());
}

TEST_F(PipelineCacheValidationFixture,
       CompatibilityBackendsDoNotLoadOrCreateDeferredGBufferPipelines)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const std::array<RVX::RHIBackendType, 2> compatibilityBackends = {
        RVX::RHIBackendType::DX11, RVX::RHIBackendType::OpenGL};
    for (const RVX::RHIBackendType backend : compatibilityBackends)
    {
        RecordingShaderProgramProvider provider;
        FakeDevice device(backend);
        PipelineCacheForValidation cache(provider);
        ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()))
            << cache.GetLastError();
        EXPECT_FALSE(cache.IsGBufferPipelineFamilyReady());
        EXPECT_EQ(provider.requests.end(), std::find_if(
                                              provider.requests.begin(),
                                              provider.requests.end(),
                                              [](const RVX::ShaderProgramRequest& request)
                                              {
                                                  return request.stage ==
                                                             RVX::RHIShaderStage::Pixel &&
                                                         request.entryPoint == "PSGBuffer";
                                              }));

        const size_t pipelineCount = device.capturedGraphicsPipelines.size();
        EXPECT_EQ(nullptr, cache.GetGBufferPipelineForVariant(
                               RVX::MaterialPipelineVariant::Opaque,
                               RVX::DefaultLitDirectVertexInputMode::Rigid));
        EXPECT_EQ(nullptr, cache.GetGPUDrivenGBufferPipelineForVariant(
                               RVX::MaterialPipelineVariant::Opaque));
        EXPECT_EQ(nullptr, cache.GetInstancedMaterialGBufferPipelineForVariant(
                               RVX::MaterialPipelineVariant::Opaque));
        EXPECT_EQ(nullptr, cache.GetGPUSceneGBufferPipelineForVariant(
                               RVX::MaterialPipelineVariant::Opaque));
        EXPECT_EQ(nullptr,
                  cache.GetGPUSceneInstancedMaterialGBufferPipelineForVariant(
                      RVX::MaterialPipelineVariant::Opaque));
        EXPECT_EQ(pipelineCount, device.capturedGraphicsPipelines.size());
    }
}

TEST_F(PipelineCacheValidationFixture,
       ProductionDeferredBackendsLoadDeferredLightingShaderAndLazilyCreateComputePipeline)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const std::array<RVX::RHIBackendType, 3> productionBackends = {
        RVX::RHIBackendType::DX12,
        RVX::RHIBackendType::Vulkan,
        RVX::RHIBackendType::Metal};
    for (const RVX::RHIBackendType backend : productionBackends)
    {
        RecordingShaderProgramProvider provider;
        FakeDevice device(backend);
        device.EnableNativeTimelineCompletion();
        // The lightweight Vulkan fake has no native command context.  Its
        // fallback-resource bootstrap may only use the no-barrier route;
        // concrete Vulkan native coverage belongs to the backend test suite.
        if (backend == RVX::RHIBackendType::Vulkan)
        {
            device.SetSupportsExplicitResourceBarriers(false);
        }
        PipelineCacheForValidation cache(provider);
        ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()))
            << cache.GetLastError();

        const auto deferredShader = std::find_if(
            provider.requests.begin(), provider.requests.end(),
            [](const RVX::ShaderProgramRequest& request)
            {
                return request.logicalAssetId == "DeferredLighting.hlsl" &&
                       request.stage == RVX::RHIShaderStage::Compute &&
                       request.entryPoint == "CSMain";
            });
        ASSERT_NE(provider.requests.end(), deferredShader)
            << static_cast<int>(backend);
        EXPECT_FALSE(cache.IsDeferredLightingPipelineReady());
        EXPECT_EQ(nullptr, cache.GetDeferredLightingSetLayout());
        EXPECT_TRUE(device.capturedComputePipelines.empty());

        const size_t layoutsBefore = device.capturedSetLayouts.size();
        RVX::RHIPipeline* const pipeline = cache.GetDeferredLightingPipeline();
        ASSERT_NE(nullptr, pipeline) << cache.GetLastError();
        EXPECT_TRUE(pipeline->IsCompute());
        ASSERT_TRUE(cache.IsDeferredLightingPipelineReady());
        ASSERT_NE(nullptr, cache.GetDeferredLightingSetLayout());
        ASSERT_EQ(1u, device.capturedComputePipelines.size());
        ASSERT_EQ(layoutsBefore + 1u, device.capturedSetLayouts.size());

        const RVX::RHIDescriptorSetLayoutDesc& setLayout =
            device.capturedSetLayouts.back();
        ASSERT_STREQ("DeferredLightingSetLayout", setLayout.debugName);
        ASSERT_EQ(28u, setLayout.entries.size());
        EXPECT_EQ(nullptr, FindBinding(setLayout, 27));
        EXPECT_EQ(nullptr, FindBinding(setLayout, 28));
        const auto* local = FindBinding(setLayout, 29);
        ASSERT_NE(nullptr, local);
        EXPECT_EQ(RVX::RHIBindingType::SampledTexture, local->type);
        EXPECT_EQ(RVX::RHIShaderStage::Compute, local->visibility);
        EXPECT_EQ(1u, local->count);
        EXPECT_FALSE(local->isDynamic);
        for (RVX::uint32 binding = 0; binding < 27; ++binding)
        {
            const RVX::RHIBindingLayoutEntry* entry =
                FindBinding(setLayout, binding);
            ASSERT_NE(nullptr, entry) << binding;
            EXPECT_EQ(1u, entry->count) << binding;
            EXPECT_EQ(RVX::RHIShaderStage::Compute, entry->visibility)
                << binding;
            const RVX::RHIBindingType expectedType =
                (binding == 0 || binding == 10 || binding == 13 || binding == 20)
                    ? RVX::RHIBindingType::UniformBuffer
                    : ((binding == 6 || binding == 24 || binding == 25 || binding == 26)
                           ? RVX::RHIBindingType::StorageTexture
                                    : ((binding == 7 || binding == 11 ||
                                        binding == 12 || binding == 14 ||
                                        binding == 15 || binding == 21)
                                           ? RVX::RHIBindingType::ShaderResourceBuffer
                                           : ((binding == 9 || binding == 19)
                                                  ? RVX::RHIBindingType::Sampler
                                                  : RVX::RHIBindingType::SampledTexture)));
            EXPECT_EQ(expectedType, entry->type) << binding;
        }

        const RVX::RHIComputePipelineDesc& computePipeline =
            device.capturedComputePipelines.front();
        EXPECT_STREQ("DeferredLightingComputePipeline", computePipeline.debugName);
        EXPECT_NE(nullptr, computePipeline.computeShader);
        EXPECT_NE(nullptr, computePipeline.pipelineLayout);
        EXPECT_EQ(cache.GetDeferredLightingSetLayout(),
                  computePipeline.pipelineLayout->GetDescriptorSetLayouts().front());

        EXPECT_EQ(pipeline, cache.GetDeferredLightingPipeline());
        EXPECT_EQ(1u, device.capturedComputePipelines.size());

        const auto baseEntries = setLayout.entries;
        const auto diffuse = cache.GetDeferredLightingPipelines()->Acquire(
            RVX::DeferredLightingVariant::DiffuseSurface);
        ASSERT_TRUE(diffuse.IsComplete()) << cache.GetLastError();
        const auto& diffuseLayout = device.capturedSetLayouts.back();
        ASSERT_STREQ("DeferredDiffuseSurfaceSetLayout", diffuseLayout.debugName);
        ASSERT_EQ(30u, diffuseLayout.entries.size());
        for (const auto& base : baseEntries)
        {
            const auto* shared = FindBinding(diffuseLayout, base.binding);
            ASSERT_NE(nullptr, shared) << base.binding;
            EXPECT_EQ(base.type, shared->type);
            EXPECT_EQ(base.visibility, shared->visibility);
            EXPECT_EQ(base.count, shared->count);
            EXPECT_EQ(base.isDynamic, shared->isDynamic);
        }
        for (RVX::uint32 binding : {27u, 28u})
        {
            const auto* output = FindBinding(diffuseLayout, binding);
            ASSERT_NE(nullptr, output);
            EXPECT_EQ(RVX::RHIBindingType::StorageTexture, output->type);
            EXPECT_EQ(RVX::RHIShaderStage::Compute, output->visibility);
            EXPECT_EQ(1u, output->count);
            EXPECT_FALSE(output->isDynamic);
        }
    }
}

TEST_F(PipelineCacheValidationFixture,
       CompatibilityBackendsDoNotLoadOrCreateDeferredLightingResources)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const std::array<RVX::RHIBackendType, 2> compatibilityBackends = {
        RVX::RHIBackendType::DX11, RVX::RHIBackendType::OpenGL};
    for (const RVX::RHIBackendType backend : compatibilityBackends)
    {
        RecordingShaderProgramProvider provider;
        FakeDevice device(backend);
        device.EnableNativeTimelineCompletion();
        PipelineCacheForValidation cache(provider);
        ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()))
            << cache.GetLastError();

        EXPECT_EQ(provider.requests.end(), std::find_if(
                                              provider.requests.begin(),
                                              provider.requests.end(),
                                              [](const RVX::ShaderProgramRequest& request)
                                              {
                                                  return request.logicalAssetId ==
                                                             "DeferredLighting.hlsl" ||
                                                         request.entryPoint == "CSMain";
                                              }));
        const size_t setLayoutCount = device.capturedSetLayouts.size();
        EXPECT_EQ(nullptr, cache.GetDeferredLightingSetLayout());
        EXPECT_EQ(nullptr, cache.GetDeferredLightingPipeline());
        EXPECT_FALSE(cache.IsDeferredLightingPipelineReady());
        EXPECT_EQ(setLayoutCount, device.capturedSetLayouts.size());
        EXPECT_TRUE(device.capturedComputePipelines.empty());
    }
}

TEST_F(PipelineCacheValidationFixture,
       DeferredMaterialParameterTableUsesTheCanonicalStructuredSrvAbi)
{
    FakeDevice device(RVX::RHIBackendType::DX12);
    RVX::RHIBufferRef materialTable;
    std::string error;
    ASSERT_TRUE(CreateStandardLitMaterialTableFixture(
        device, materialTable, error)) << error;
    ASSERT_TRUE(static_cast<bool>(materialTable));

    EXPECT_EQ(sizeof(RVX::MaterialGPUConstants), materialTable->GetSize());
    EXPECT_EQ(sizeof(RVX::MaterialGPUConstants), materialTable->GetStride());
    EXPECT_EQ(RVX::RHIMemoryType::Upload, materialTable->GetMemoryType());
    EXPECT_TRUE(HasFlag(materialTable->GetUsage(),
                        RVX::RHIBufferUsage::Structured));
    EXPECT_TRUE(HasFlag(materialTable->GetUsage(),
                        RVX::RHIBufferUsage::ShaderResource));

    const auto* const fakeTable = static_cast<const FakeBuffer*>(materialTable.Get());
    ASSERT_EQ(sizeof(RVX::MaterialGPUConstants),
              fakeTable->GetStorage().size());
    RVX::MaterialGPUConstants row{};
    std::memcpy(&row, fakeTable->GetStorage().data(), sizeof(row));
    EXPECT_EQ(static_cast<RVX::uint32>(
                  RVX::MaterialGPUShadingModel::StandardLit),
              row.shadingModel);
    EXPECT_EQ(0u, row.materialTableIndex);
    EXPECT_FLOAT_EQ(4.0f, row.toonBands);
    EXPECT_FLOAT_EQ(0.0f, row.toonOutlineWidth);
}

TEST_F(PipelineCacheValidationFixture,
       DeferredLightingGraphDispatchesCanonicalBindingsAndRetainsFrameConstants)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device(RVX::RHIBackendType::DX12);
    device.EnableNativeTimelineCompletion();
    device.trackDeferredLightingConstantDestruction = true;
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()))
        << cache.GetLastError();

    constexpr RVX::uint32 width = 17;
    constexpr RVX::uint32 height = 9;
    {
        DeferredLightingGraphInputs graphInputs(device, cache, width, height);
        ASSERT_TRUE(graphInputs.EnableLocalShadowAtlas(device, cache));
        const RVX::ViewData& view = graphInputs.view;
        ASSERT_TRUE(static_cast<bool>(graphInputs.exposureState));
        EXPECT_EQ(RVX::RVX_EXPOSURE_STATE_STRIDE,
                  graphInputs.exposureState->GetSize());
        EXPECT_EQ(RVX::RVX_EXPOSURE_STATE_STRIDE,
                  graphInputs.exposureState->GetStride());
        EXPECT_TRUE(HasFlag(graphInputs.exposureState->GetUsage(),
                            RVX::RHIBufferUsage::Structured));
        EXPECT_TRUE(HasFlag(graphInputs.exposureState->GetUsage(),
                            RVX::RHIBufferUsage::ShaderResource));
        EXPECT_EQ(graphInputs.inputs.exposureState.index,
                  view.exposureState.index);
        EXPECT_EQ(graphInputs.inputs.exposureState.hasRange,
                  view.exposureState.hasRange);
        EXPECT_EQ(graphInputs.inputs.exposureState.rangeOffset,
                  view.exposureState.rangeOffset);
        EXPECT_EQ(graphInputs.inputs.exposureState.rangeSize,
                  view.exposureState.rangeSize);
        EXPECT_EQ(graphInputs.inputs.exposureState.graphIdentity,
                  view.exposureState.graphIdentity);
        EXPECT_EQ(graphInputs.inputs.exposureState.recordingGeneration,
                  view.exposureState.recordingGeneration);
        EXPECT_EQ(1u, view.exposureStateSchemaVersion);
        EXPECT_EQ(RVX::RVX_EXPOSURE_STATE_STRIDE,
                  view.exposureStateStride);
        EXPECT_EQ(RVX::RenderExposureMode::ManualEV100,
                  view.exposureStateMode);
        EXPECT_NE(0u, view.exposureStateConfigurationHash);
        auto featureBuilder = graphInputs.CreateFeatureBuilder();
        RVX::DeferredLightingPass deferredLighting;
        deferredLighting.SetPipelineCache(&cache);
        ASSERT_TRUE(deferredLighting.AddToGraph(
            featureBuilder, view, graphInputs.inputs))
            << deferredLighting.GetUnsupportedReason();

        RVX::RenderGraphValidationAccess::Compile(graphInputs.graph);
        ASSERT_TRUE(graphInputs.graph.GetCompileStats().compileValid);
        DeferredLightingRecordingCommandContext commands;
        RVX::RenderGraphValidationAccess::Execute(graphInputs.graph, commands);

        ASSERT_EQ(1u, commands.boundPipelines.size());
        ASSERT_EQ(cache.GetDeferredLightingPipeline(), commands.boundPipelines.front());
        ASSERT_EQ(1u, commands.boundDescriptorSets.size());
        ASSERT_EQ(1u, commands.boundDescriptorSetSlots.size());
        EXPECT_EQ(0u, commands.boundDescriptorSetSlots.front());
        ASSERT_EQ(1u, commands.dispatches.size());
        EXPECT_EQ(3u, commands.dispatches.front().groupCountX);
        EXPECT_EQ(2u, commands.dispatches.front().groupCountY);
        EXPECT_EQ(1u, commands.dispatches.front().groupCountZ);

        const auto descriptor = std::find_if(
            device.capturedDescriptorSetDescs.begin(),
            device.capturedDescriptorSetDescs.end(),
            [](const RVX::RHIDescriptorSetDesc& desc)
            {
                return desc.debugName != nullptr &&
                       std::string_view(desc.debugName) ==
                           "DeferredLightingDescriptorSet";
            });
        ASSERT_NE(device.capturedDescriptorSetDescs.end(), descriptor);
        ASSERT_EQ(cache.GetDeferredLightingSetLayout(), descriptor->layout);
        ASSERT_EQ(28u, descriptor->bindings.size());
        const auto* fallback = FindDescriptorBinding(*descriptor, 29);
        const auto* lut = FindDescriptorBinding(*descriptor, 18);
        ASSERT_NE(nullptr, fallback);
        ASSERT_NE(nullptr, lut);
        ASSERT_NE(nullptr, lut->textureView);
        EXPECT_EQ(lut->textureView, fallback->textureView);
        EXPECT_FALSE(deferredLighting.GetStats().localIrradianceBound);
        const RVX::RHIDescriptorBinding* constants =
            FindDescriptorBinding(*descriptor, 0);
        ASSERT_NE(nullptr, constants);
        EXPECT_NE(nullptr, constants->buffer);
        EXPECT_EQ(0u, constants->offset);
        EXPECT_EQ(256u, constants->range);
        for (RVX::uint32 binding = 1; binding <= 6; ++binding)
        {
            const RVX::RHIDescriptorBinding* texture =
                FindDescriptorBinding(*descriptor, binding);
            ASSERT_NE(nullptr, texture) << binding;
            EXPECT_NE(nullptr, texture->textureView) << binding;
            EXPECT_EQ(nullptr, texture->buffer) << binding;
        }
        const RVX::RHIDescriptorBinding* materialTable =
            FindDescriptorBinding(*descriptor, 7);
        ASSERT_NE(nullptr, materialTable);
        EXPECT_EQ(graphInputs.materialTable.Get(), materialTable->buffer);
        EXPECT_EQ(0u, materialTable->offset);
        EXPECT_EQ(sizeof(RVX::MaterialGPUConstants),
                  materialTable->range);
        EXPECT_EQ(nullptr, materialTable->textureView);
        for (RVX::uint32 binding = 8; binding <= 20; ++binding)
        {
            const RVX::RHIDescriptorBinding* lighting =
                FindDescriptorBinding(*descriptor, binding);
            ASSERT_NE(nullptr, lighting) << binding;
        }
        EXPECT_EQ(graphInputs.inputs.lighting.frozenLightResources.lightConstantsBuffer.Get(),
                  FindDescriptorBinding(*descriptor, 10)->buffer);
        EXPECT_EQ(graphInputs.inputs.lighting.frozenLightResources.pointLightsBuffer.Get(),
                  FindDescriptorBinding(*descriptor, 11)->buffer);
        EXPECT_EQ(graphInputs.inputs.lighting.frozenLightResources.spotLightsBuffer.Get(),
                  FindDescriptorBinding(*descriptor, 12)->buffer);
        EXPECT_EQ(graphInputs.inputs.lighting.frozenLightResources.clusterConstantsBuffer.Get(),
                  FindDescriptorBinding(*descriptor, 13)->buffer);
        EXPECT_EQ(graphInputs.inputs.lighting.frozenLightResources.clusterBuffer.Get(),
                  FindDescriptorBinding(*descriptor, 14)->buffer);
        EXPECT_EQ(graphInputs.inputs.lighting.frozenLightResources.clusterLightIndexBuffer.Get(),
                  FindDescriptorBinding(*descriptor, 15)->buffer);
        const RVX::RHIDescriptorBinding* const exposureState =
            FindDescriptorBinding(
                *descriptor,
                RVX::PipelineCache::DeferredLightingExposureStateBinding);
        ASSERT_NE(nullptr, exposureState);
        EXPECT_EQ(graphInputs.exposureState.Get(), exposureState->buffer);
        EXPECT_EQ(0u, exposureState->offset);
        EXPECT_EQ(RVX::RVX_WHOLE_SIZE, exposureState->range);
        EXPECT_EQ(nullptr, exposureState->textureView);
        const RVX::RHIDescriptorBinding* const ambientOcclusion =
            FindDescriptorBinding(
                *descriptor,
                RVX::PipelineCache::DeferredLightingAmbientOcclusionBinding);
        ASSERT_NE(nullptr, ambientOcclusion);
        EXPECT_EQ(nullptr, ambientOcclusion->buffer);
        EXPECT_NE(nullptr, ambientOcclusion->textureView);
        EXPECT_EQ(graphInputs.GetAmbientOcclusionTexture(),
                  ambientOcclusion->textureView->GetTexture());
        EXPECT_EQ(RVX::RHIFormat::R8_UNORM,
                  ambientOcclusion->textureView->GetFormat());
        const RVX::RHIDescriptorBinding* const localShadowAtlas =
            FindDescriptorBinding(
                *descriptor,
                RVX::PipelineCache::DeferredLightingLocalShadowAtlasBinding);
        ASSERT_NE(nullptr, localShadowAtlas);
        EXPECT_EQ(nullptr, localShadowAtlas->buffer);
        ASSERT_NE(nullptr, localShadowAtlas->textureView);
        EXPECT_EQ(RVX::RHIFormat::D32_FLOAT,
                  localShadowAtlas->textureView->GetFormat());
        EXPECT_EQ(graphInputs.GetLocalShadowAtlasTexture(),
                  localShadowAtlas->textureView->GetTexture());

        for (const RVX::uint32 binding : {
                 RVX::PipelineCache::DeferredLightingBaseIndirectSpecularBinding,
                 RVX::PipelineCache::DeferredLightingSpecularResponseBinding,
                 RVX::PipelineCache::DeferredLightingReflectionGuideBinding})
        {
            const RVX::RHIDescriptorBinding* const replacementOutput =
                FindDescriptorBinding(*descriptor, binding);
            ASSERT_NE(nullptr, replacementOutput) << binding;
            EXPECT_EQ(nullptr, replacementOutput->buffer) << binding;
            ASSERT_NE(nullptr, replacementOutput->textureView) << binding;
            EXPECT_EQ(RVX::RHIFormat::RGBA16_FLOAT,
                      replacementOutput->textureView->GetFormat())
                << binding;
        }

        EXPECT_EQ(0, device.deferredLightingConstantDestructionCount)
            << "The graph must own the frame constants until this execution ends";
    }
    EXPECT_EQ(1, device.deferredLightingConstantDestructionCount);
}

TEST_F(PipelineCacheValidationFixture,
       DeferredLightingSharesExactNonzeroViewRangeWithoutOverwritingFrameConstants)
{
    using namespace RVX;
    ASSERT_TRUE(HasShaderFixtures());
    FakeDevice device;
    device.EnableNativeTimelineCompletion();
    device.SetConstantRangeAlignment(256);
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();
    DeferredLightingGraphInputs frame(device, cache, 17, 9);
    ASSERT_TRUE(frame.materialTableCreated) << frame.materialTableError;
    frame.view.time = 19.5f;

    // Produce the HDR input before its read/write lighting pass, so this
    // prefix cannot be culled or reordered after the two lighting uploads.
    struct Prefix { RGTextureHandle hdr; };
    RGConstantRange prefix;
    constexpr uint32 marker = 0x5aaa7733u;
    frame.graph.AddPass<Prefix>("LightingConstantPrefix", RenderGraphPassType::Compute,
        [&](RenderGraphBuilder& builder, Prefix& data)
        {
            data.hdr = builder.Write(frame.inputs.hdrSceneColor, RHIResourceState::UnorderedAccess);
        },
        [&](const Prefix&, RenderGraphPassContext& context)
        {
            prefix = context.UploadConstants(device, &marker, sizeof(marker), "Prefix");
        });
    auto builder = frame.CreateFeatureBuilder();
    DeferredLightingPass pass;
    pass.SetPipelineCache(&cache);
    ASSERT_TRUE(pass.AddToGraph(builder, frame.view, frame.inputs)) << pass.GetUnsupportedReason();
    RenderGraphValidationAccess::Compile(frame.graph);
    ASSERT_TRUE(frame.graph.GetCompileStats().compileValid);
    DeferredLightingRecordingCommandContext commands;
    RenderGraphValidationAccess::Execute(frame.graph, commands);
    ASSERT_TRUE(prefix);
    ASSERT_EQ(1u, commands.dispatches.size());

    const auto lookup = [&](std::string_view name, uint32 binding) -> const RHIDescriptorBinding*
    {
        const auto& sets = device.capturedDescriptorSetDescs;
        const auto it = std::find_if(sets.rbegin(), sets.rend(), [&](const auto& desc)
        {
            return desc.debugName && name == desc.debugName;
        });
        return it == sets.rend() ? nullptr : FindDescriptorBinding(*it, binding);
    };
    const auto* view = lookup("LightingBindingSnapshotFrameDescriptorSet", 0);
    const auto* deferredView = lookup("DeferredLightingDescriptorSet", 20);
    const auto* constants = lookup("DeferredLightingDescriptorSet", 0);
    ASSERT_NE(nullptr, view);
    ASSERT_NE(nullptr, deferredView);
    ASSERT_NE(nullptr, constants);
    ASSERT_EQ(prefix.buffer, view->buffer);
    ASSERT_EQ(prefix.buffer, constants->buffer);
    EXPECT_EQ(view->buffer, deferredView->buffer);
    EXPECT_EQ(view->offset, deferredView->offset);
    EXPECT_EQ(view->range, deferredView->range);
    EXPECT_EQ(0u, prefix.offset);
    EXPECT_EQ(256u, prefix.size);
    EXPECT_GE(view->offset, prefix.offset + prefix.size);
    EXPECT_EQ(0u, view->offset % 256);
    EXPECT_EQ(768u, view->range);
    EXPECT_GE(constants->offset, view->offset + view->range);
    EXPECT_EQ(0u, constants->offset % 256);
    EXPECT_EQ(256u, constants->range);
    const auto& bytes = static_cast<const FakeBuffer*>(prefix.buffer)->GetStorage();
    ASSERT_LE(view->offset + sizeof(ViewConstants), bytes.size());
    ASSERT_LE(constants->offset + constants->range, bytes.size());
    EXPECT_EQ(0, std::memcmp(bytes.data() + prefix.offset, &marker, sizeof(marker)));
    float viewTime = 0.0f;
    std::memcpy(&viewTime, bytes.data() + view->offset + offsetof(ViewConstants, time), sizeof(viewTime));
    EXPECT_FLOAT_EQ(frame.view.time, viewTime);
    std::array<float, 4> extent{};
    std::memcpy(extent.data(), bytes.data() + constants->offset + sizeof(Mat4), sizeof(extent));
    EXPECT_FLOAT_EQ(17.0f, extent[0]);
    EXPECT_FLOAT_EQ(9.0f, extent[1]);
    EXPECT_FLOAT_EQ(1.0f / 17.0f, extent[2]);
    EXPECT_FLOAT_EQ(1.0f / 9.0f, extent[3]);
}

TEST_F(PipelineCacheValidationFixture,
       DeferredLightingGraphUploadRejectionDoesNotRetryWithStandaloneConstants)
{
    using namespace RVX;
    ASSERT_TRUE(HasShaderFixtures());
    FakeDevice device;
    device.EnableNativeTimelineCompletion();
    device.SetConstantRangeAlignment(256);
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();
    DeferredLightingGraphInputs frame(device, cache, 8, 8);
    auto builder = frame.CreateFeatureBuilder();
    DeferredLightingPass pass;
    pass.SetPipelineCache(&cache);
    ASSERT_TRUE(pass.AddToGraph(builder, frame.view, frame.inputs));
    RenderGraphValidationAccess::Compile(frame.graph);
    ASSERT_TRUE(frame.graph.GetCompileStats().compileValid);
    device.rejectCommitName = "Graph.RecordConstants";
    const auto before = device.capturedBufferDescs.size();
    DeferredLightingRecordingCommandContext commands;
    RenderGraphValidationAccess::Execute(frame.graph, commands);
    EXPECT_TRUE(commands.dispatches.empty());
    const auto diagnostics = frame.graph.GetDiagnostics();
    ASSERT_EQ(1u, diagnostics.passes.size());
    EXPECT_FALSE(diagnostics.passes.front().semanticExecutionSucceededLastRun);
    ASSERT_EQ(before + 1, device.capturedBufferDescs.size());
    EXPECT_STREQ("Graph.RecordConstants", device.capturedBufferDescs.back().debugName);
}

TEST_F(PipelineCacheValidationFixture,
       DeferredLightingFailsClosedForPipelineDescriptorAndConstantAllocationFailures)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    {
        FakeDevice device(RVX::RHIBackendType::DX12);
        device.EnableNativeTimelineCompletion();
        PipelineCacheForValidation cache;
        ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()))
            << cache.GetLastError();
        device.failComputePipelineCreation = true;

        DeferredLightingGraphInputs graphInputs(device, cache, 8, 8);
        auto featureBuilder = graphInputs.CreateFeatureBuilder();
        RVX::DeferredLightingPass deferredLighting;
        deferredLighting.SetPipelineCache(&cache);
        EXPECT_FALSE(deferredLighting.AddToGraph(
            featureBuilder, graphInputs.view, graphInputs.inputs));
        EXPECT_TRUE(graphInputs.graph.GetDiagnostics().passes.empty());
        EXPECT_EQ(1u, device.capturedComputePipelines.size());
    }

    const auto expectExecutionFailureWithoutDispatch =
        [](bool failDescriptorSet, bool failConstantBuffer)
        {
            FakeDevice device(RVX::RHIBackendType::DX12);
            device.EnableNativeTimelineCompletion();
            PipelineCacheForValidation cache;
            EXPECT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()))
                << cache.GetLastError();

            DeferredLightingGraphInputs graphInputs(device, cache, 8, 8);
            auto featureBuilder = graphInputs.CreateFeatureBuilder();
            RVX::DeferredLightingPass deferredLighting;
            deferredLighting.SetPipelineCache(&cache);
            EXPECT_TRUE(deferredLighting.AddToGraph(
                featureBuilder, graphInputs.view, graphInputs.inputs))
                << deferredLighting.GetUnsupportedReason();
            RVX::RenderGraphValidationAccess::Compile(graphInputs.graph);
            EXPECT_TRUE(graphInputs.graph.GetCompileStats().compileValid);

            device.failDescriptorSetCreation = failDescriptorSet;
            device.failBufferCreation = failConstantBuffer;
            DeferredLightingRecordingCommandContext commands;
            RVX::RenderGraphValidationAccess::Execute(graphInputs.graph, commands);
            EXPECT_TRUE(commands.boundPipelines.empty());
            EXPECT_TRUE(commands.boundDescriptorSets.empty());
            EXPECT_TRUE(commands.dispatches.empty());
            const auto deferredDescriptorCount = std::count_if(
                device.capturedDescriptorSetDescs.begin(),
                device.capturedDescriptorSetDescs.end(),
                [](const RVX::RHIDescriptorSetDesc& desc)
                {
                    return desc.debugName != nullptr &&
                           std::string_view(desc.debugName) ==
                               "DeferredLightingDescriptorSet";
                });
            // Snapshot sealing precedes descriptor creation. Either failure
            // must remain fail-closed; only a successful seal may reach the
            // deferred descriptor allocation.
            EXPECT_LE(deferredDescriptorCount, 1u);
        };

    expectExecutionFailureWithoutDispatch(true, false);
    expectExecutionFailureWithoutDispatch(false, true);
}

TEST_F(PipelineCacheValidationFixture,
       DeferredLightingConsumesGraphOwnedCSMAndTextureIBLResources)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device(RVX::RHIBackendType::DX12);
    device.EnableNativeTimelineCompletion();
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()))
        << cache.GetLastError();

    DeferredLightingGraphInputs graphInputs(device, cache, 8, 8);
    ASSERT_TRUE(graphInputs.materialTableCreated) << graphInputs.materialTableError;
    ASSERT_TRUE(graphInputs.EnableCSMAndTextureIBL(device));

    RVX::ViewData view = graphInputs.view;
    view.directionalShadowEnabled = 1;
    view.directionalShadowCascadeCount = 1;
    view.textureIBLEnabled = 1;
    auto featureBuilder = graphInputs.CreateFeatureBuilder();
    RVX::DeferredLightingPass deferredLighting;
    deferredLighting.SetPipelineCache(&cache);
    ASSERT_TRUE(deferredLighting.AddToGraph(
        featureBuilder, view, graphInputs.inputs))
        << deferredLighting.GetUnsupportedReason();
    RVX::RenderGraphValidationAccess::Compile(graphInputs.graph);
    ASSERT_TRUE(graphInputs.graph.GetCompileStats().compileValid);

    const RVX::RenderGraph::Diagnostics graphDiagnostics =
        graphInputs.graph.GetDiagnostics();
    const auto lightingPass = std::find_if(
        graphDiagnostics.passes.begin(),
        graphDiagnostics.passes.end(),
        [](const RVX::RenderGraph::PassDiagnostic& diagnostic)
        {
            return diagnostic.name == "DeferredLightingPass";
        });
    ASSERT_NE(graphDiagnostics.passes.end(), lightingPass);
    const auto findTextureUsage = [lightingPass](RVX::RGTextureHandle texture)
    {
        return std::find_if(
            lightingPass->usages.begin(),
            lightingPass->usages.end(),
            [texture](const RVX::RenderGraph::ResourceUsageDiagnostic& usage)
            {
                return usage.type ==
                           RVX::RenderGraph::DiagnosticResourceType::Texture &&
                       usage.resourceIndex == texture.index;
            });
    };
    const auto hdrUsage = findTextureUsage(
        graphInputs.inputs.hdrSceneColor);
    const auto baseSpecularUsage = findTextureUsage(
        graphInputs.inputs.baseIndirectSpecular);
    const auto specularResponseUsage = findTextureUsage(
        graphInputs.inputs.specularResponse);
    const auto reflectionGuideUsage = findTextureUsage(
        graphInputs.inputs.reflectionGuide);
    ASSERT_NE(lightingPass->usages.end(), hdrUsage);
    ASSERT_NE(lightingPass->usages.end(), baseSpecularUsage);
    ASSERT_NE(lightingPass->usages.end(), specularResponseUsage);
    ASSERT_NE(lightingPass->usages.end(), reflectionGuideUsage);
    EXPECT_EQ(RVX::RenderGraph::DiagnosticAccessType::ReadWrite,
              hdrUsage->access);
    EXPECT_EQ(RVX::RenderGraph::DiagnosticAccessType::Write,
              baseSpecularUsage->access);
    EXPECT_EQ(RVX::RenderGraph::DiagnosticAccessType::Write,
              specularResponseUsage->access);
    EXPECT_EQ(RVX::RenderGraph::DiagnosticAccessType::Write,
              reflectionGuideUsage->access);
    EXPECT_EQ(RVX::RHIResourceState::UnorderedAccess,
              hdrUsage->desiredState);

    DeferredLightingRecordingCommandContext commands;
    RVX::RenderGraphValidationAccess::Execute(graphInputs.graph, commands);
    ASSERT_EQ(1u, commands.dispatches.size());

    const auto descriptor = std::find_if(
        device.capturedDescriptorSetDescs.begin(),
        device.capturedDescriptorSetDescs.end(),
        [](const RVX::RHIDescriptorSetDesc& desc)
        {
            return desc.debugName != nullptr &&
                   std::string_view(desc.debugName) == "DeferredLightingDescriptorSet";
        });
    ASSERT_NE(device.capturedDescriptorSetDescs.end(), descriptor);
    const RVX::RHIDescriptorBinding* const csm =
        FindDescriptorBinding(*descriptor, 8);
    const RVX::RHIDescriptorBinding* const irradiance =
        FindDescriptorBinding(*descriptor, 16);
    const RVX::RHIDescriptorBinding* const prefiltered =
        FindDescriptorBinding(*descriptor, 17);
    const RVX::RHIDescriptorBinding* const brdfLUT =
        FindDescriptorBinding(*descriptor, 18);
    const RVX::RHIDescriptorBinding* const csmSampler =
        FindDescriptorBinding(*descriptor, 9);
    const RVX::RHIDescriptorBinding* const iblSampler =
        FindDescriptorBinding(*descriptor, 19);
    const RVX::RHIDescriptorBinding* const viewConstants =
        FindDescriptorBinding(*descriptor, 20);
    ASSERT_NE(nullptr, csm);
    ASSERT_NE(nullptr, irradiance);
    ASSERT_NE(nullptr, prefiltered);
    ASSERT_NE(nullptr, brdfLUT);
    ASSERT_NE(nullptr, csmSampler);
    ASSERT_NE(nullptr, iblSampler);
    ASSERT_NE(nullptr, viewConstants);
    EXPECT_NE(nullptr, csm->textureView);
    EXPECT_NE(nullptr, irradiance->textureView);
    EXPECT_NE(nullptr, prefiltered->textureView);
    EXPECT_NE(nullptr, brdfLUT->textureView);
    EXPECT_NE(nullptr, csmSampler->sampler);
    EXPECT_NE(nullptr, iblSampler->sampler);
    EXPECT_NE(nullptr, viewConstants->buffer);
}

TEST_F(PipelineCacheValidationFixture,
       DeferredLightingBindsOnlyTheCurrentLocalIrradianceTableInBothVariants)
{
    using namespace RVX;
    ASSERT_TRUE(HasShaderFixtures());
    FakeDevice device;
    device.EnableNativeTimelineCompletion();
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();
    DeferredLightingPass pass;
    pass.SetPipelineCache(&cache);
    for (const bool diffuse : {false, true})
    {
        for (const bool local : {true, false})
        {
            SCOPED_TRACE(diffuse);
            SCOPED_TRACE(local);
            DeferredLightingGraphInputs frame(device, cache, 8, 8);
            ASSERT_TRUE(frame.EnableCSMAndTextureIBL(device));
            frame.view.directionalShadowEnabled = 1;
            frame.view.directionalShadowCascadeCount = 1;
            frame.view.textureIBLEnabled = 1;
            if (diffuse)
            {
                const auto desc = RHITextureDesc::Texture2D(8, 8, RHIFormat::RGBA16_FLOAT,
                    RHITextureUsage::ShaderResource | RHITextureUsage::UnorderedAccess);
                frame.inputs.baseIndirectDiffuse = frame.graph.ImportTexture(
                    device.CreateTexture(desc), RHIResourceState::Common);
                frame.inputs.diffuseResponse = frame.graph.ImportTexture(
                    device.CreateTexture(desc), RHIResourceState::Common);
            }
            const auto texture = device.CreateTexture(RHITextureDesc::Texture2D(
                16, 5, RHIFormat::RGBA16_FLOAT, RHITextureUsage::ShaderResource));
            if (local)
            {
                frame.view.localIrradianceTexture =
                    frame.graph.ImportTexture(texture, RHIResourceState::ShaderResource);
            }
            auto builder = frame.CreateFeatureBuilder();
            ASSERT_TRUE(pass.AddToGraph(builder, frame.view, frame.inputs))
                << pass.GetUnsupportedReason();
            EXPECT_FALSE(pass.GetStats().localIrradianceBound);
            RenderGraphValidationAccess::Compile(frame.graph);
            ASSERT_TRUE(frame.graph.GetCompileStats().compileValid);
            const auto diagnostics = frame.graph.GetDiagnostics();
            ASSERT_EQ(1u, diagnostics.passes.size());
            if (local)
            {
                const auto& usages = diagnostics.passes.front().usages;
                const auto usage = std::find_if(usages.begin(), usages.end(), [&](const auto& item)
                {
                    return item.type == RenderGraph::DiagnosticResourceType::Texture &&
                           item.resourceIndex == frame.view.localIrradianceTexture.index;
                });
                ASSERT_NE(usages.end(), usage);
                EXPECT_EQ(RenderGraph::DiagnosticAccessType::Read, usage->access);
                EXPECT_EQ(RHIResourceState::ShaderResource, usage->desiredState);
                EXPECT_EQ(RHIShaderStage::Compute, usage->stages);
            }
            const size_t before = device.capturedDescriptorSetDescs.size();
            DeferredLightingRecordingCommandContext commands;
            RenderGraphValidationAccess::Execute(frame.graph, commands);
            ASSERT_EQ(1u, commands.dispatches.size());
            const auto stats = pass.GetStats();
            EXPECT_EQ(local, stats.localIrradianceBound);
            EXPECT_EQ(local ? frame.graph.GetGraphIdentity() : 0u, stats.graphIdentity);
            EXPECT_EQ(local ? frame.graph.GetRecordingGeneration() : 0u, stats.graphRecordingGeneration);

            const auto& sets = device.capturedDescriptorSetDescs;
            const auto descriptor = std::find_if(sets.begin() + before, sets.end(), [](const auto& desc)
            {
                return desc.debugName && std::string_view(desc.debugName) == "DeferredLightingDescriptorSet";
            });
            ASSERT_NE(sets.end(), descriptor);
            EXPECT_EQ(diffuse ? 30u : 28u, descriptor->bindings.size());
            const auto* table = FindDescriptorBinding(*descriptor, 29);
            const auto* lut = FindDescriptorBinding(*descriptor, 18);
            ASSERT_NE(nullptr, table);
            ASSERT_NE(nullptr, lut);
            ASSERT_NE(nullptr, table->textureView);
            ASSERT_NE(nullptr, lut->textureView);
            if (local)
            {
                EXPECT_EQ(texture.Get(), table->textureView->GetTexture());
                EXPECT_NE(lut->textureView, table->textureView);
            }
            else
            {
                EXPECT_EQ(lut->textureView, table->textureView);
            }
            const auto* binding = FindDescriptorBinding(*descriptor, 0);
            ASSERT_NE(nullptr, binding);
            ASSERT_NE(nullptr, binding->buffer);
            const auto& bytes = static_cast<const FakeBuffer*>(binding->buffer)->GetStorage();
            // inverse VP, output extent, then depthBackgroundRule.w.
            constexpr size_t flagOffset = 23 * sizeof(float);
            ASSERT_GE(binding->range, flagOffset + sizeof(float));
            ASSERT_GE(bytes.size(), binding->offset + binding->range);
            float flag = -1.0f;
            std::memcpy(&flag, bytes.data() + binding->offset + flagOffset, sizeof(flag));
            EXPECT_FLOAT_EQ(local ? 1.0f : 0.0f, flag);
        }
    }
}

TEST_F(PipelineCacheValidationFixture,
       DeferredLightingLateOrFailedDispatchCannotPublishCurrentProbeEvidence)
{
    using namespace RVX;
    ASSERT_TRUE(HasShaderFixtures());
    FakeDevice device;
    device.EnableNativeTimelineCompletion();
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();
    DeferredLightingPass pass;
    pass.SetPipelineCache(&cache);
    DeferredLightingGraphInputs previous(device, cache, 8, 8);
    DeferredLightingGraphInputs current(device, cache, 8, 8);
    for (auto* frame : {&previous, &current})
    {
        ASSERT_TRUE(frame->EnableCSMAndTextureIBL(device));
        frame->view.directionalShadowEnabled = 1;
        frame->view.directionalShadowCascadeCount = 1;
        frame->view.textureIBLEnabled = 1;
        const auto desc = RHITextureDesc::Texture2D(
            16, 5, RHIFormat::RGBA16_FLOAT, RHITextureUsage::ShaderResource);
        frame->view.localIrradianceTexture = frame->graph.ImportTexture(
            device.CreateTexture(desc), RHIResourceState::ShaderResource);
        auto builder = frame->CreateFeatureBuilder();
        ASSERT_TRUE(pass.AddToGraph(builder, frame->view, frame->inputs))
            << pass.GetUnsupportedReason();
        RenderGraphValidationAccess::Compile(frame->graph);
        ASSERT_TRUE(frame->graph.GetCompileStats().compileValid);
    }
    DeferredLightingRecordingCommandContext previousCommands;
    RenderGraphValidationAccess::Execute(previous.graph, previousCommands);
    ASSERT_EQ(1u, previousCommands.dispatches.size());
    EXPECT_FALSE(pass.GetStats().localIrradianceBound);

    device.failDescriptorSetCreation = true;
    DeferredLightingRecordingCommandContext currentCommands;
    RenderGraphValidationAccess::Execute(current.graph, currentCommands);
    EXPECT_TRUE(currentCommands.dispatches.empty());
    EXPECT_FALSE(pass.GetStats().localIrradianceBound);
    EXPECT_EQ(0u, pass.GetStats().graphIdentity);
}

TEST_F(PipelineCacheValidationFixture,
       DeferredLightingRejectsStaleOrMalformedLocalIrradianceWithoutFallback)
{
    using namespace RVX;
    ASSERT_TRUE(HasShaderFixtures());
    FakeDevice device;
    device.EnableNativeTimelineCompletion();
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string())) << cache.GetLastError();
    DeferredLightingPass pass;
    pass.SetPipelineCache(&cache);
    for (int scenario = 0; scenario < 10; ++scenario)
    {
        SCOPED_TRACE(scenario);
        DeferredLightingGraphInputs frame(device, cache, 8, 8);
        if (scenario != 0)
        {
            ASSERT_TRUE(frame.EnableCSMAndTextureIBL(device));
            frame.view.directionalShadowEnabled = 1;
            frame.view.directionalShadowCascadeCount = 1;
            frame.view.textureIBLEnabled = 1;
        }
        auto desc = RHITextureDesc::Texture2D(
            16, 5, RHIFormat::RGBA16_FLOAT, RHITextureUsage::ShaderResource);
        if (scenario == 1) desc.width = 17;
        if (scenario == 2) desc.height = 4;
        if (scenario == 3) desc.format = RHIFormat::RGBA8_UNORM;
        if (scenario == 4) desc.arraySize = 2;
        if (scenario == 5) desc.mipLevels = 2;
        if (scenario == 6) desc.sampleCount = RHISampleCount::Count2;
        auto& table = frame.view.localIrradianceTexture;
        table = frame.graph.ImportTexture(device.CreateTexture(desc), RHIResourceState::ShaderResource);
        ASSERT_TRUE(table.IsValid());
        if (scenario == 7) ++table.graphIdentity;
        if (scenario == 8) ++table.recordingGeneration;
        if (scenario == 9) table = table.Subresource(0);
        auto builder = frame.CreateFeatureBuilder();
        EXPECT_FALSE(pass.AddToGraph(builder, frame.view, frame.inputs));
        EXPECT_FALSE(pass.GetUnsupportedReason().empty());
        EXPECT_EQ(0u, frame.graph.GetRecordedPassCount());
        EXPECT_FALSE(pass.GetStats().localIrradianceBound);
    }
}

TEST_F(PipelineCacheValidationFixture,
       DeferredLightingUsesExactRetainedIBLViewSubresources)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device(RVX::RHIBackendType::DX12);
    device.EnableNativeTimelineCompletion();
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()))
        << cache.GetLastError();

    DeferredLightingGraphInputs graphInputs(device, cache, 8, 8);
    ASSERT_TRUE(graphInputs.materialTableCreated) << graphInputs.materialTableError;
    ASSERT_TRUE(graphInputs.EnableCSMAndTextureIBL(
        device, true));

    RVX::ViewData view = graphInputs.view;
    view.directionalShadowEnabled = 1;
    view.directionalShadowCascadeCount = 1;
    view.textureIBLEnabled = 1;
    auto featureBuilder = graphInputs.CreateFeatureBuilder();
    RVX::DeferredLightingPass deferredLighting;
    deferredLighting.SetPipelineCache(&cache);
    ASSERT_TRUE(deferredLighting.AddToGraph(
        featureBuilder, view, graphInputs.inputs))
        << deferredLighting.GetUnsupportedReason();
    RVX::RenderGraphValidationAccess::Compile(graphInputs.graph);
    ASSERT_TRUE(graphInputs.graph.GetCompileStats().compileValid);

    DeferredLightingRecordingCommandContext commands;
    RVX::RenderGraphValidationAccess::Execute(graphInputs.graph, commands);
    ASSERT_EQ(1U, commands.dispatches.size());

    const auto descriptor = std::find_if(
        device.capturedDescriptorSetDescs.begin(),
        device.capturedDescriptorSetDescs.end(),
        [](const RVX::RHIDescriptorSetDesc& desc)
        {
            return desc.debugName != nullptr &&
                   std::string_view(desc.debugName) ==
                       "DeferredLightingDescriptorSet";
        });
    ASSERT_NE(device.capturedDescriptorSetDescs.end(), descriptor);

    const auto expectExactView = [](
        const RVX::RHIDescriptorBinding* binding,
        const RVX::RHITextureViewRef& expected)
    {
        ASSERT_NE(nullptr, binding);
        ASSERT_NE(nullptr, binding->textureView);
        ASSERT_TRUE(expected);
        EXPECT_EQ(expected->GetTexture(), binding->textureView->GetTexture());
        EXPECT_EQ(expected->GetFormat(), binding->textureView->GetFormat());
        const RVX::RHISubresourceRange& actualRange =
            binding->textureView->GetSubresourceRange();
        const RVX::RHISubresourceRange& expectedRange =
            expected->GetSubresourceRange();
        EXPECT_EQ(expectedRange.baseMipLevel, actualRange.baseMipLevel);
        EXPECT_EQ(expectedRange.mipLevelCount, actualRange.mipLevelCount);
        EXPECT_EQ(expectedRange.baseArrayLayer, actualRange.baseArrayLayer);
        EXPECT_EQ(expectedRange.arrayLayerCount, actualRange.arrayLayerCount);
        EXPECT_EQ(expectedRange.aspect, actualRange.aspect);
    };
    expectExactView(
        FindDescriptorBinding(*descriptor, 16),
        graphInputs.inputs.lighting.expectedIrradianceView);
    expectExactView(
        FindDescriptorBinding(*descriptor, 17),
        graphInputs.inputs.lighting.expectedPrefilteredEnvironmentView);
    expectExactView(
        FindDescriptorBinding(*descriptor, 18),
        graphInputs.inputs.lighting.expectedBRDFLUTView);
}

TEST_F(PipelineCacheValidationFixture,
       DeferredLightingFailsClosedForMissingOrInvalidMaterialClassificationTable)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device(RVX::RHIBackendType::DX12);
    device.EnableNativeTimelineCompletion();
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()))
        << cache.GetLastError();

    {
        DeferredLightingGraphInputs graphInputs(device, cache, 8, 8);
        ASSERT_TRUE(graphInputs.materialTableCreated)
            << graphInputs.materialTableError;
        graphInputs.inputs.materialTable = {};
        auto featureBuilder = graphInputs.CreateFeatureBuilder();
        RVX::DeferredLightingPass deferredLighting;
        deferredLighting.SetPipelineCache(&cache);
        EXPECT_FALSE(deferredLighting.AddToGraph(
            featureBuilder, graphInputs.view, graphInputs.inputs));
        EXPECT_TRUE(graphInputs.graph.GetDiagnostics().passes.empty());
    }

    {
        DeferredLightingGraphInputs graphInputs(device, cache, 8, 8);
        ASSERT_TRUE(graphInputs.materialTableCreated)
            << graphInputs.materialTableError;
        RVX::RHIBufferDesc invalidDesc;
        invalidDesc.size = sizeof(RVX::MaterialGPUConstants) - 4u;
        invalidDesc.stride = sizeof(RVX::MaterialGPUConstants) - 4u;
        invalidDesc.usage = RVX::RHIBufferUsage::Structured |
            RVX::RHIBufferUsage::ShaderResource;
        invalidDesc.memoryType = RVX::RHIMemoryType::Upload;
        invalidDesc.debugName = "InvalidDeferredMaterialTable";
        RVX::RHIBufferRef invalidTable = device.CreateBuffer(invalidDesc);
        ASSERT_TRUE(static_cast<bool>(invalidTable));
        graphInputs.inputs.materialTable = graphInputs.graph.ImportBuffer(
            invalidTable, RVX::RHIResourceState::ShaderResource);

        auto featureBuilder = graphInputs.CreateFeatureBuilder();
        RVX::DeferredLightingPass deferredLighting;
        deferredLighting.SetPipelineCache(&cache);
        ASSERT_TRUE(deferredLighting.AddToGraph(
            featureBuilder, graphInputs.view, graphInputs.inputs))
            << deferredLighting.GetUnsupportedReason();
        RVX::RenderGraphValidationAccess::Compile(graphInputs.graph);
        ASSERT_TRUE(graphInputs.graph.GetCompileStats().compileValid);

        DeferredLightingRecordingCommandContext commands;
        RVX::RenderGraphValidationAccess::Execute(graphInputs.graph, commands);
        EXPECT_TRUE(commands.dispatches.empty());
        const RVX::RenderGraph::Diagnostics diagnostics =
            graphInputs.graph.GetDiagnostics();
        ASSERT_EQ(1u, diagnostics.passes.size());
        EXPECT_TRUE(diagnostics.passes.front().executedLastRun);
        EXPECT_FALSE(
            diagnostics.passes.front().semanticExecutionSucceededLastRun);
    EXPECT_EQ("Deferred lighting graph inputs or sealed native dependencies are invalid",
                  diagnostics.passes.front().semanticExecutionDiagnostic);
}
}

TEST_F(PipelineCacheValidationFixture,
       DeferredLightingRejectsInvalidSelectedLobeBundleBeforeGraphRegistration)
{
    ASSERT_TRUE(HasShaderFixtures());
    FakeDevice device(RVX::RHIBackendType::DX12);
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()))
        << cache.GetLastError();

    for (RVX::uint32 invalidCase = 0; invalidCase < 8u; ++invalidCase)
    {
        SCOPED_TRACE(invalidCase);
        DeferredLightingGraphInputs graphInputs(device, cache, 8, 8);
        ASSERT_TRUE(graphInputs.materialTableCreated);
        RVX::RHITextureRef invalidGuide;
        switch (invalidCase)
        {
            case 0: graphInputs.inputs.reflectionGuide = {}; break;
            case 1:
                ++graphInputs.inputs.reflectionGuide.recordingGeneration;
                break;
            case 2:
                graphInputs.inputs.reflectionGuide = graphInputs.inputs.baseIndirectSpecular;
                break;
            case 3:
                graphInputs.inputs.reflectionGuide = graphInputs.inputs.specularResponse;
                break;
            case 4:
                graphInputs.inputs.reflectionGuide = graphInputs.inputs.hdrSceneColor;
                break;
            default:
            {
                auto desc = RVX::RHITextureDesc::Texture2D(
                    invalidCase == 5u ? 9u : 8u, 8u,
                    invalidCase == 6u ? RVX::RHIFormat::RGBA8_UNORM :
                                        RVX::RHIFormat::RGBA16_FLOAT,
                    RVX::RHITextureUsage::ShaderResource |
                        RVX::RHITextureUsage::UnorderedAccess);
                if (invalidCase == 7u)
                    desc.sampleCount = RVX::RHISampleCount::Count2;
                invalidGuide = device.CreateTexture(desc);
                ASSERT_TRUE(invalidGuide);
                graphInputs.inputs.reflectionGuide = graphInputs.graph.ImportTexture(
                    invalidGuide, RVX::RHIResourceState::Common);
                break;
            }
        }
        auto featureBuilder = graphInputs.CreateFeatureBuilder();
        RVX::DeferredLightingPass lighting;
        lighting.SetPipelineCache(&cache);
        EXPECT_FALSE(lighting.AddToGraph(
            featureBuilder, graphInputs.view, graphInputs.inputs));
        EXPECT_EQ(graphInputs.graph.GetRecordedPassCount(), 0u);
        EXPECT_FALSE(lighting.GetUnsupportedReason().empty());
    }
}

TEST_F(PipelineCacheValidationFixture, DeferredDiffuseExportsRequireDistinctCurrentSurfaces)
{
    ASSERT_TRUE(HasShaderFixtures());
    FakeDevice device(RVX::RHIBackendType::DX12);
    device.EnableNativeTimelineCompletion();
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()));
    for (int scenario = 0; scenario < 5; ++scenario)
    {
        SCOPED_TRACE(scenario);
        DeferredLightingGraphInputs graphInputs(device, cache, 8, 8);
        auto desc = RVX::RHITextureDesc::Texture2D(8, 8, RVX::RHIFormat::RGBA16_FLOAT,
            RVX::RHITextureUsage::ShaderResource | RVX::RHITextureUsage::UnorderedAccess);
        auto baseline = device.CreateTexture(desc);
        auto response = device.CreateTexture(desc);
        ASSERT_TRUE(baseline && response);
        graphInputs.inputs.baseIndirectDiffuse = graphInputs.graph.ImportTexture(baseline, RVX::RHIResourceState::Common);
        graphInputs.inputs.diffuseResponse = graphInputs.graph.ImportTexture(response, RVX::RHIResourceState::Common);
        if (scenario == 1) graphInputs.inputs.diffuseResponse = {};
        if (scenario == 2) graphInputs.inputs.diffuseResponse = graphInputs.inputs.baseIndirectDiffuse;
        if (scenario == 3) graphInputs.inputs.baseIndirectDiffuse = graphInputs.inputs.hdrSceneColor;
        if (scenario == 4) ++graphInputs.inputs.diffuseResponse.recordingGeneration;
        auto builder = graphInputs.CreateFeatureBuilder();
        RVX::DeferredLightingPass pass;
        pass.SetPipelineCache(&cache);
        const bool added = pass.AddToGraph(builder, graphInputs.view, graphInputs.inputs);
        EXPECT_EQ(added, scenario == 0) << pass.GetUnsupportedReason();
        if (!added) { EXPECT_EQ(graphInputs.graph.GetRecordedPassCount(), 0u); continue; }
        RVX::RenderGraphValidationAccess::Compile(graphInputs.graph);
        ASSERT_TRUE(graphInputs.graph.GetCompileStats().compileValid);
        DeferredLightingRecordingCommandContext commands;
        RVX::RenderGraphValidationAccess::Execute(graphInputs.graph, commands);
        ASSERT_FALSE(commands.dispatches.empty());
        const auto diagnostics = graphInputs.graph.GetDiagnostics();
        ASSERT_EQ(diagnostics.passes.size(), 1u);
        EXPECT_TRUE(diagnostics.passes.front().semanticExecutionSucceededLastRun)
            << diagnostics.passes.front().semanticExecutionDiagnostic;
    }
}

TEST_F(PipelineCacheValidationFixture,
       DeferredLightingRejectsMismatchedPlanIdentityAndMissingFrameResources)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    FakeDevice device(RVX::RHIBackendType::DX12);
    PipelineCacheForValidation cache;
    ASSERT_TRUE(cache.Initialize(&device, FindShaderDirectory().string()))
        << cache.GetLastError();

    DeferredLightingGraphInputs graphInputs(device, cache, 8, 8);
    ASSERT_TRUE(graphInputs.materialTableCreated) << graphInputs.materialTableError;
    auto featureBuilder = graphInputs.CreateFeatureBuilder();
    RVX::DeferredLightingPass deferredLighting;
    deferredLighting.SetPipelineCache(&cache);

    graphInputs.inputs.expectedLightingPlanIdentity =
        graphInputs.inputs.lighting.lightingPlanIdentity + 1u;
    EXPECT_FALSE(deferredLighting.AddToGraph(
        featureBuilder, graphInputs.view, graphInputs.inputs));
    EXPECT_TRUE(graphInputs.graph.GetDiagnostics().passes.empty());

    graphInputs.inputs.expectedLightingPlanIdentity =
        graphInputs.inputs.lighting.lightingPlanIdentity;
    graphInputs.inputs.lighting.clusterLightIndices = {};
    EXPECT_FALSE(deferredLighting.AddToGraph(
        featureBuilder, graphInputs.view, graphInputs.inputs));
    EXPECT_TRUE(graphInputs.graph.GetDiagnostics().passes.empty());
}

