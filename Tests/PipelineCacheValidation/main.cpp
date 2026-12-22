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
#include "Render/Pipelines/ToneBloomPipelines.h"
#include "Render/PostProcess/Exposure.h"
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

    fs::path RepositoryRootFromShaderDirectory(const fs::path& shaderDirectory)
    {
        return shaderDirectory.parent_path()
            .parent_path()
            .parent_path()
            .parent_path();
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
            return DeterministicShaderProgramProvider::Load(device, request);
        }

        std::vector<RVX::ShaderProgramRequest> requests;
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

        bool IsCompute() const override { return m_compute; }

    private:
        bool m_compute = false;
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
        bool failDescriptorSetCreation = false;
        bool failDeferredLightingSetLayoutCreation = false;
        bool rejectGPUSceneRasterObjectSetLayout = false;
        std::string failGraphicsPipelineDebugName;
        RVX::uint32 shaderCreateCount = 0;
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

    fs::path FindModelViewerSourcePath()
    {
        const fs::path shaderDir = FindShaderDirectory();
        if (shaderDir.empty())
        {
            return {};
        }

        const fs::path repoRoot = RepositoryRootFromShaderDirectory(shaderDir);
        const fs::path showcasePath =
            repoRoot / "Samples" / "Showcase" / "ModelViewer" / "main.cpp";
        if (fs::exists(showcasePath))
        {
            return showcasePath;
        }

        const fs::path legacyPath =
            repoRoot / "Samples" / "ModelViewer" / "main.cpp";
        return fs::exists(legacyPath) ? legacyPath : fs::path{};
    }

    fs::path FindRenderVerseSceneSourcePath(const char* fileName)
    {
        const fs::path shaderDir = FindShaderDirectory();
        if (shaderDir.empty())
        {
            return {};
        }

        const fs::path repoRoot = RepositoryRootFromShaderDirectory(shaderDir);
        const fs::path scenePath = repoRoot / "Samples" / "RenderVerseSamples" /
                                   "Scenes" / fileName;
        return fs::exists(scenePath) ? scenePath : fs::path{};
    }

    fs::path FindQualificationTestsCMakePath()
    {
        const fs::path shaderDir = FindShaderDirectory();
        if (shaderDir.empty())
        {
            return {};
        }

        const fs::path repoRoot = RepositoryRootFromShaderDirectory(shaderDir);
        const fs::path testsCMakePath =
            repoRoot / "Tests" / "CMake" / "QualificationTests.cmake";
        return fs::exists(testsCMakePath) ? testsCMakePath : fs::path{};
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

TEST_F(PipelineCacheValidationFixture, SkyboxShaderUsesFullscreenTriangleAndProceduralGradient)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const std::string shaderSource = ReadTextFile(FindShaderDirectory() / "Skybox.hlsl");

    EXPECT_NE(shaderSource.find("SV_VertexID"), std::string::npos);
    EXPECT_NE(shaderSource.find("SkyboxGroundColor.a"), std::string::npos);
    EXPECT_NE(shaderSource.find("SkyboxZenithColor"), std::string::npos);
    EXPECT_NE(shaderSource.find("SkyboxHorizonColor"), std::string::npos);
    EXPECT_NE(shaderSource.find("TextureCube SkyboxCubemap"), std::string::npos);
    EXPECT_NE(shaderSource.find("SamplerState SkyboxSampler"), std::string::npos);
    EXPECT_NE(shaderSource.find("SkyboxTextureParams.x"), std::string::npos);
    EXPECT_NE(shaderSource.find("smoothstep"), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, ToneMappingShaderUsesSingleDisplayConversion)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const std::string shaderSource =
        ReadTextFile(FindShaderDirectory() / "PostProcess" / "ToneMapping.hlsl");

    auto countOccurrences = [](const std::string& text, const std::string& needle)
    {
        size_t count = 0;
        size_t offset = 0;
        while ((offset = text.find(needle, offset)) != std::string::npos)
        {
            ++count;
            offset += needle.size();
        }
        return count;
    };

    EXPECT_EQ(shaderSource.find("LinearToSRGB"), std::string::npos);
    EXPECT_NE(shaderSource.find("#define TONE_MAPPING_OUTPUT_LINEAR 0"), std::string::npos);
    EXPECT_NE(shaderSource.find("#define TONE_MAPPING_OUTPUT_SRGB 1"), std::string::npos);
    EXPECT_NE(shaderSource.find("uint OutputColorSpace;"), std::string::npos);
    EXPECT_NE(shaderSource.find("if (outputColorSpace == TONE_MAPPING_OUTPUT_LINEAR)"), std::string::npos);
    EXPECT_NE(shaderSource.find("return linearColor;"), std::string::npos);
    EXPECT_NE(shaderSource.find("ApplyDisplayConversion(ldr, Gamma, OutputColorSpace)"), std::string::npos);
    EXPECT_EQ(countOccurrences(shaderSource, "ApplyDisplayConversion("), static_cast<size_t>(2));
    EXPECT_EQ(countOccurrences(shaderSource, "pow("), static_cast<size_t>(1));
}

TEST_F(PipelineCacheValidationFixture, FullscreenTrianglePassesPreserveUpperLeftTextureOrientation)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const fs::path shaderDirectory = FindShaderDirectory();
    const std::string toneMappingSource =
        ReadTextFile(shaderDirectory / "PostProcess" / "ToneMapping.hlsl");
    const std::string bloomSource =
        ReadTextFile(shaderDirectory / "PostProcess" / "Bloom.hlsl");
    const std::string skyboxSource =
        ReadTextFile(shaderDirectory / "Skybox.hlsl");
    const std::string fullscreenSource =
        ReadTextFile(shaderDirectory / "Include" / "FullscreenTriangle.hlsli");
    const std::string pipelineCacheSource =
        ReadTextFile(shaderDirectory.parent_path() / "Private" / "PipelineCache.cpp");
    const std::string rayTracingPipelineSource = ReadTextFile(
        shaderDirectory.parent_path() / "Private" / "Pipelines" / "RayTracingPipelines.cpp");

    struct FullscreenVertexShaderExpectation
    {
        const char* fileName = nullptr;
        const char* vertexIdName = nullptr;
        const char* descriptorName = nullptr;
        const std::string* compilerSource = nullptr;
    };
    const std::array<FullscreenVertexShaderExpectation, 7> postProcessShaders = {{
        {"RayTracedReflectionComposite.hlsl", "vertexID", "reflectionCompositeVsDesc", &rayTracingPipelineSource},
        {"RayTracedReflectionDenoise.hlsl", "vertexID", "reflectionDenoiseVsDesc", &rayTracingPipelineSource},
        {"ColorGrading.hlsl", "vertexId", "colorGradingVsDesc", &pipelineCacheSource},
        {"ChromaticAberration.hlsl", "vertexID", "chromaticAberrationVsDesc", &pipelineCacheSource},
        {"FilmGrain.hlsl", "vertexID", "filmGrainVsDesc", &pipelineCacheSource},
        {"FXAA.hlsl", "vertexID", "fxaaVsDesc", &pipelineCacheSource},
        {"Vignette.hlsl", "vertexID", "vignetteVsDesc", &pipelineCacheSource},
    }};

    EXPECT_NE(
        toneMappingSource.find("RVX_GetFullscreenTriangleTexCoord(vertexID)"),
        std::string::npos);
    EXPECT_NE(
        toneMappingSource.find("RVX_GetFullscreenTrianglePosition(output.TexCoord)"),
        std::string::npos);
    EXPECT_NE(
        bloomSource.find("RVX_GetFullscreenTriangleTexCoord(vertexID)"),
        std::string::npos);
    EXPECT_NE(
        bloomSource.find("RVX_GetFullscreenTrianglePosition(output.TexCoord)"),
        std::string::npos);
    EXPECT_NE(
        skyboxSource.find("RVX_GetFullscreenTriangleSemanticNdc(texCoord)"),
        std::string::npos);
    EXPECT_NE(
        skyboxSource.find("RVX_GetFullscreenTrianglePosition(texCoord)"),
        std::string::npos);
    EXPECT_NE(
        fullscreenSource.find("#if RVX_FULLSCREEN_UV_Y_MATCHES_CLIP_Y"),
        std::string::npos);
    EXPECT_NE(
        fullscreenSource.find("texCoord * 2.0 - 1.0"),
        std::string::npos);
    EXPECT_NE(
        fullscreenSource.find(
            "texCoord * float2(2.0, -2.0) + float2(-1.0, 1.0)"),
        std::string::npos);
    EXPECT_NE(
        pipelineCacheSource.find("RVX_FULLSCREEN_UV_Y_MATCHES_CLIP_Y"),
        std::string::npos);
    EXPECT_NE(
        pipelineCacheSource.find("backend == RHIBackendType::Vulkan || backend == RHIBackendType::OpenGL"),
        std::string::npos);

    for (const FullscreenVertexShaderExpectation& expectation : postProcessShaders)
    {
        const std::string shaderSource =
            ReadTextFile(shaderDirectory / "PostProcess" / expectation.fileName);
        EXPECT_NE(
            shaderSource.find("#include \"../Include/FullscreenTriangle.hlsli\""),
            std::string::npos)
            << expectation.fileName;
        EXPECT_NE(
            shaderSource.find(std::string("RVX_GetFullscreenTriangleTexCoord(") +
                              expectation.vertexIdName + ")"),
            std::string::npos)
            << expectation.fileName;
        EXPECT_NE(shaderSource.find("RVX_GetFullscreenTrianglePosition("),
                  std::string::npos)
            << expectation.fileName;
        EXPECT_NE(
            expectation.compilerSource->find(
                std::string(expectation.descriptorName) + ".defines.push_back(fullscreenUVYMappingDefine)"),
            std::string::npos)
            << expectation.descriptorName;
    }
}

TEST_F(PipelineCacheValidationFixture, BloomShaderUsesMipChainPyramidComposite)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const std::string shaderSource =
        ReadTextFile(FindShaderDirectory() / "PostProcess" / "Bloom.hlsl");

    auto countOccurrences = [](const std::string& text, const std::string& needle)
    {
        size_t count = 0;
        size_t offset = 0;
        while ((offset = text.find(needle, offset)) != std::string::npos)
        {
            ++count;
            offset += needle.size();
        }
        return count;
    };

    EXPECT_NE(shaderSource.find("ApplySoftThreshold"), std::string::npos);
    EXPECT_NE(shaderSource.find("SampleBloomThreshold"), std::string::npos);
    EXPECT_NE(shaderSource.find("float4 Mode_Padding;"), std::string::npos);
    EXPECT_NE(shaderSource.find("#define Mode Mode_Padding.x"), std::string::npos);
    EXPECT_NE(shaderSource.find("BLOOM_MODE_COPY_SCENE"), std::string::npos);
    EXPECT_NE(shaderSource.find("BLOOM_MODE_EXTRACT"), std::string::npos);
    EXPECT_NE(shaderSource.find("BLOOM_MODE_DOWNSAMPLE"), std::string::npos);
    EXPECT_NE(shaderSource.find("BLOOM_MODE_COMPOSITE_PYRAMID"), std::string::npos);
    EXPECT_NE(shaderSource.find("SampleBloomWideKernel"), std::string::npos);
    EXPECT_NE(shaderSource.find("ReconstructBloomPyramidLevel"),
              std::string::npos);
    EXPECT_EQ(shaderSource.find(
                  "SampleBloomWideKernel(BloomPyramid"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("return scene;"), std::string::npos);
    EXPECT_NE(shaderSource.find("ring1"), std::string::npos);
    EXPECT_NE(shaderSource.find("ring2"), std::string::npos);
    EXPECT_NE(shaderSource.find("float2 ring2 = radius * 2.0;"), std::string::npos);
    EXPECT_GE(countOccurrences(shaderSource, "SampleBloomThreshold("),
              static_cast<size_t>(13));
    EXPECT_NE(shaderSource.find(
                  "return float4(scene.rgb + bloom * max(Intensity, 0.0), scene.a);"),
              std::string::npos);
    EXPECT_EQ(shaderSource.find("tiny fullscreen-neighborhood"), std::string::npos);
    EXPECT_EQ(shaderSource.find("deliberately small one-pass"), std::string::npos);
    EXPECT_EQ(shaderSource.find("Minimum fullscreen bloom path"), std::string::npos);
    EXPECT_EQ(shaderSource.find("single-pass wide-kernel bloom approximation"), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, FXAAShaderUsesPostProcessDescriptorLayout)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const std::string shaderSource =
        ReadTextFile(FindShaderDirectory() / "PostProcess" / "FXAA.hlsl");

    EXPECT_NE(shaderSource.find("cbuffer FXAAConstants : register(b0, space0)"), std::string::npos);
    EXPECT_NE(shaderSource.find("Texture2D<float4> InputTexture : register(t1, space0)"), std::string::npos);
    EXPECT_NE(shaderSource.find("SamplerState LinearSampler : register(s2, space0)"), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture,
       ExposureShaderPreservesThePublicPhysicalScaleRange)
{
    const fs::path shaderDirectory = FindShaderDirectory();
    ASSERT_FALSE(shaderDirectory.empty());
    const std::string exposure = ReadTextFile(
        shaderDirectory / "PostProcess" / "Exposure.hlsl");
    const std::string exposureABI = ReadTextFile(
        shaderDirectory / "Include" / "Exposure.hlsli");

    EXPECT_NE(exposure.find("float targetEV100 = ManualEV100;"),
              std::string::npos);
    EXPECT_NE(exposure.find("candidate.ExposureValues = float4(\n        exposureScale,"),
              std::string::npos);
    EXPECT_EQ(exposure.find("max(exposureScale, 1.0e-6)"),
              std::string::npos);
    EXPECT_NE(exposureABI.find("return state.ExposureValues.x;"),
              std::string::npos);
    EXPECT_NE(exposureABI.find(
                  "state.ExposureValues.x >= RVX_EXPOSURE_MIN_SCALE"),
              std::string::npos);
    EXPECT_NE(exposureABI.find(
                  "state.ExposureValues.x <= RVX_EXPOSURE_MAX_SCALE"),
              std::string::npos);
    EXPECT_NE(exposureABI.find(
                  "state.ExposureValues.w >= RVX_EXPOSURE_MIN_EV100"),
              std::string::npos);
    EXPECT_NE(exposureABI.find(
                  "state.ExposureValues.w <= RVX_EXPOSURE_MAX_EV100"),
              std::string::npos);
    EXPECT_NE(exposureABI.find(
                  "state.StateMeta.z <= "
                  "RVX_EXPOSURE_STATE_MODE_HISTOGRAM_AUTO"),
              std::string::npos);
    EXPECT_NE(exposureABI.find(
                  "asfloat(state.TargetAndNonce.x) <= "
                  "RVX_EXPOSURE_MAX_EV100"),
              std::string::npos);
    EXPECT_EQ(exposureABI.find("isfinite("), std::string::npos);
    EXPECT_EQ(exposureABI.find("max(state.ExposureValues.x, 1.0e-6)"),
              std::string::npos);
    EXPECT_NE(exposure.find(
                  "RVX_EXPOSURE_MIN_METERED_LUMINANCE = 1.0e-4"),
              std::string::npos);
    EXPECT_NE(exposure.find(
                  "RVX_EXPOSURE_MAX_METERED_LUMINANCE = 65504.0"),
              std::string::npos);
    EXPECT_NE(exposure.find(
                  "(float)(RVX_EXPOSURE_HISTOGRAM_BIN_COUNT - 1u)"),
              std::string::npos);
    EXPECT_NE(exposure.find(
                  "luminance,\n        RVX_EXPOSURE_MIN_METERED_LUMINANCE,\n"
                  "        RVX_EXPOSURE_MAX_METERED_LUMINANCE"),
              std::string::npos);
    EXPECT_NE(exposure.find("uint CandidateStateContentHashLo;"),
              std::string::npos);
    EXPECT_NE(exposure.find("uint CandidateStateContentHashHi;"),
              std::string::npos);
    EXPECT_NE(exposure.find("CandidateStateContentHashLo,"),
              std::string::npos);
    EXPECT_NE(exposure.find("CandidateStateContentHashHi,"),
              std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, TAAResolveUsesOneCookedThreeTargetContract)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const std::string shaderSource =
        ReadTextFile(FindShaderDirectory() / "PostProcess" / "TAA.hlsl");

    EXPECT_NE(shaderSource.find("cbuffer TAAConstants : register(b0, space0)"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("Texture2D<float4> CurrentColor : register(t1, space0)"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("Texture2D<float4> HistoryColor : register(t2, space0)"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("Texture2D<float> CurrentDepth : register(t3, space0)"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("Texture2D<float> HistoryDepth : register(t4, space0)"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("Texture2D<float2> Velocity : register(t5, space0)"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("Texture2D<float> ReactiveMask : register(t6, space0)"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("SamplerState LinearClampSampler : register(s7, space0)"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("struct TAAResolveOutput"), std::string::npos);
    EXPECT_NE(shaderSource.find("float4 ResolvedColor : SV_TARGET0"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("float4 HistoryColorCandidate : SV_TARGET1"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("float HistoryDepthCandidate : SV_TARGET2"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("TAAResolveOutput PSResolve"),
              std::string::npos);
    EXPECT_EQ(shaderSource.find("PSStore"), std::string::npos);
    EXPECT_NE(shaderSource.find("RGBToYCoCg"), std::string::npos);
    EXPECT_NE(shaderSource.find("struct CurrentColorNeighborhood"), std::string::npos);
    EXPECT_NE(shaderSource.find("SampleCurrentColorNeighborhood"), std::string::npos);
    EXPECT_NE(shaderSource.find("minimumYCoCg"), std::string::npos);
    EXPECT_NE(shaderSource.find("maximumYCoCg"), std::string::npos);
    EXPECT_NE(shaderSource.find("axialAverageRGB"), std::string::npos);
    EXPECT_NE(shaderSource.find("for (int y = -1; y <= 1; ++y)"), std::string::npos);
    EXPECT_NE(shaderSource.find("for (int x = -1; x <= 1; ++x)"), std::string::npos);
    // Pixel reconstruction, reactive rejection and history reprojection are
    // verified by TAAStableGridNative on DX12/Vulkan against affine RGB values.
    // This unit owns the binding/MRT and single-neighborhood contracts only.
    EXPECT_EQ(shaderSource.find("SampleCurrentNeighborhoodMin"), std::string::npos);
    EXPECT_EQ(shaderSource.find("SampleCurrentNeighborhoodMax"), std::string::npos);
    const auto countOccurrences = [&shaderSource](const std::string_view token)
    {
        size_t count = 0;
        size_t offset = 0;
        while ((offset = shaderSource.find(token, offset)) != std::string::npos)
        {
            ++count;
            offset += token.size();
        }
        return count;
    };
    EXPECT_EQ(countOccurrences("CurrentColor.SampleLevel("), 0u);
    EXPECT_EQ(countOccurrences("CurrentColor.Load("), 1u);
    EXPECT_NE(shaderSource.find("CurrentDepth.Load(int3(pixel, 0))"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("Velocity.Load(int3(pixel, 0))"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("HistoryColor.SampleLevel("),
              std::string::npos);
    EXPECT_NE(shaderSource.find("HistoryDepth.SampleLevel("),
              std::string::npos);
    EXPECT_NE(shaderSource.find("int2 samplePixel = clamp("),
              std::string::npos);
    EXPECT_NE(shaderSource.find(
                  "const uint2 pixel = min(uint2(input.Position.xy), extent - 1u)"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("velocityNDC.x * 0.5, -velocityNDC.y * 0.5"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("depthMatches"), std::string::npos);
    EXPECT_NE(shaderSource.find("SanitizeColor"), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, VignetteShaderUsesPostProcessDescriptorLayout)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const std::string shaderSource =
        ReadTextFile(FindShaderDirectory() / "PostProcess" / "Vignette.hlsl");

    EXPECT_NE(shaderSource.find("cbuffer VignetteConstants : register(b0, space0)"), std::string::npos);
    EXPECT_NE(shaderSource.find("Texture2D<float4> InputTexture : register(t1, space0)"), std::string::npos);
    EXPECT_NE(shaderSource.find("SamplerState LinearSampler : register(s2, space0)"), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, FilmGrainShaderUsesPostProcessDescriptorLayout)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const std::string shaderSource =
        ReadTextFile(FindShaderDirectory() / "PostProcess" / "FilmGrain.hlsl");

    EXPECT_NE(shaderSource.find("cbuffer FilmGrainConstants : register(b0, space0)"), std::string::npos);
    EXPECT_NE(shaderSource.find("Texture2D<float4> InputTexture : register(t1, space0)"), std::string::npos);
    EXPECT_NE(shaderSource.find("SamplerState LinearSampler : register(s2, space0)"), std::string::npos);
    EXPECT_NE(shaderSource.find("VSMain"), std::string::npos);
    EXPECT_EQ(shaderSource.find("RWTexture2D"), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, GTAOShadersUseDedicatedDescriptorLayout)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const std::string shaderSource =
        ReadTextFile(FindShaderDirectory() / "Lighting" / "GTAO.hlsl");

    EXPECT_NE(shaderSource.find("cbuffer GTAOConstants : register(b0, space0)"), std::string::npos);
    EXPECT_NE(shaderSource.find("float4 HorizonParams;"), std::string::npos);
    EXPECT_NE(shaderSource.find("uint4 SamplingParams;"), std::string::npos);
    EXPECT_NE(shaderSource.find("float4 FilterParams;"), std::string::npos);
    EXPECT_NE(shaderSource.find("float4 TemporalParams;"), std::string::npos);
    EXPECT_NE(shaderSource.find("float4 CameraPosition;"), std::string::npos);
    EXPECT_NE(shaderSource.find("float4 CameraForward;"), std::string::npos);
    EXPECT_NE(shaderSource.find("float4x4 InverseViewProjection;"), std::string::npos);
    EXPECT_NE(shaderSource.find("float4x4 PreviousInverseViewProjection;"), std::string::npos);
    EXPECT_NE(shaderSource.find("Texture2D<float> DeviceDepth : register(t1, space0)"), std::string::npos);
    EXPECT_NE(shaderSource.find("Texture2D<float4> NormalSource : register(t2, space0)"), std::string::npos);
    EXPECT_NE(shaderSource.find("Texture2D<float> AOInput : register(t3, space0)"), std::string::npos);
    EXPECT_NE(shaderSource.find("Texture2D<float> AOHistory : register(t4, space0)"), std::string::npos);
    EXPECT_NE(shaderSource.find("Texture2D<float2> Velocity : register(t5, space0)"), std::string::npos);
    EXPECT_NE(shaderSource.find("Texture2D<float> HistoryDepth : register(t6, space0)"), std::string::npos);
    EXPECT_NE(shaderSource.find("SamplerState LinearClampSampler : register(s7, space0)"), std::string::npos);
    EXPECT_NE(shaderSource.find("float PSSurface("), std::string::npos);
    EXPECT_NE(shaderSource.find("float PSHorizon("), std::string::npos);
    EXPECT_NE(shaderSource.find("float PSBilateralHorizontal("), std::string::npos);
    EXPECT_NE(shaderSource.find("float PSBilateralVertical("), std::string::npos);
    EXPECT_NE(shaderSource.find("float PSTemporal("), std::string::npos);
    EXPECT_NE(shaderSource.find("directionIndex < 64u"), std::string::npos);
    EXPECT_NE(shaderSource.find("step <= 32u"), std::string::npos);
    EXPECT_NE(shaderSource.find("const int spatialRadius"), std::string::npos);
    EXPECT_NE(shaderSource.find("neighborhoodMinimum"), std::string::npos);
    EXPECT_NE(shaderSource.find("neighborhoodMaximum"), std::string::npos);
    EXPECT_NE(shaderSource.find("DeviceDepth.Load("), std::string::npos);
    EXPECT_NE(shaderSource.find("HistoryDepth.Load("), std::string::npos);
    EXPECT_NE(shaderSource.find(
                  "distance(currentWorldPosition, historyWorldPosition)"),
              std::string::npos);
    EXPECT_NE(shaderSource.find(
                  "dot(currentNormal, historyNormal) >="),
              std::string::npos);
    EXPECT_EQ(shaderSource.find(
                  "abs(dot(currentNormal, historyNormal))"),
              std::string::npos);
    EXPECT_EQ(shaderSource.find("DeviceDepth.SampleLevel("), std::string::npos);
    EXPECT_EQ(shaderSource.find("NormalSource.SampleLevel("), std::string::npos);
    EXPECT_NE(shaderSource.find("VSMain"), std::string::npos);
    EXPECT_EQ(shaderSource.find("PSMain"), std::string::npos);
    EXPECT_EQ(shaderSource.find("RWTexture2D"), std::string::npos);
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
       GTAONeutralFallbackUploadUsesPortableInitialTextureState)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const std::string frameBindingSource = ReadTextFile(
        FindShaderDirectory().parent_path() / "Private" / "Pipelines" /
        "FrameBindingResources.cpp");
    const size_t functionBegin = frameBindingSource.find(
        "bool FrameBindingResources::EnsureFrameAmbientOcclusionFallbackResources()");
    const size_t functionEnd = frameBindingSource.find(
        "bool FrameBindingResources::EnsureFrameFroxelVolumetricLightingFallbackResources()",
        functionBegin);
    ASSERT_NE(functionBegin, std::string::npos);
    ASSERT_NE(functionEnd, std::string::npos);
    const std::string fallbackUpload = frameBindingSource.substr(
        functionBegin, functionEnd - functionBegin);

    EXPECT_NE(fallbackUpload.find("NeutralVisibilityRowPitch = 256"),
              std::string::npos);
    EXPECT_NE(fallbackUpload.find("neutralVisibility.front() = 255u"),
              std::string::npos);
    EXPECT_NE(fallbackUpload.find("copyDesc.bufferRowPitch = NeutralVisibilityRowPitch"),
              std::string::npos);
    EXPECT_NE(fallbackUpload.find("copyDesc.textureRegion = {0, 0, 1, 1}"),
              std::string::npos);
    EXPECT_NE(fallbackUpload.find("RHIResourceState::Undefined"),
              std::string::npos);
    EXPECT_NE(fallbackUpload.find("RHIResourceState::CopyDest"),
              std::string::npos);
    EXPECT_NE(fallbackUpload.find("RHIResourceState::ShaderResource"),
              std::string::npos);
    EXPECT_EQ(fallbackUpload.find("RHIResourceState::Common"),
              std::string::npos);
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

TEST_F(PipelineCacheValidationFixture, GTAOQualificationProbeReadsFinalGPUVisibility)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const fs::path primitivePath = FindShaderDirectory().parent_path() /
        "Private" / "Lighting" / "GroundTruthAmbientOcclusion.cpp";
    const std::string primitiveSource = ReadTextFile(primitivePath);
    EXPECT_NE(primitiveSource.find("GTAOQualificationProbeCopy"), std::string::npos);
    EXPECT_NE(primitiveSource.find("RenderGraphPassType::Copy"), std::string::npos);
    EXPECT_NE(primitiveSource.find("RenderGraphQueueAffinity::Graphics"),
              std::string::npos);
    EXPECT_NE(primitiveSource.find("CopyTextureToBuffer"), std::string::npos);
    EXPECT_NE(primitiveSource.find("RHIMemoryType::Readback"), std::string::npos);
    EXPECT_NE(primitiveSource.find("NotifyQualificationProbeSubmission"),
              std::string::npos);
    EXPECT_NE(primitiveSource.find("PollQualificationProbe"), std::string::npos);
    EXPECT_NE(primitiveSource.find("m_probeReadback->Map()"), std::string::npos);
    EXPECT_NE(primitiveSource.find("occludedCount"), std::string::npos);
    EXPECT_EQ(primitiveSource.find("TryCalculateRenderAmbientOcclusion"),
              std::string::npos);
}

TEST_F(PipelineCacheValidationFixture,
       GTAOHistoryAndProbeRequireExactGraphExecutionEvidence)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const fs::path renderDirectory = FindShaderDirectory().parent_path();
    const std::string primitiveSource = ReadTextFile(
        renderDirectory / "Private" / "Lighting" /
        "GroundTruthAmbientOcclusion.cpp");
    const std::string adapterSource = ReadTextFile(
        renderDirectory / "Private" / "Features" /
        "AmbientOcclusionFeatureAdapter.cpp");
    EXPECT_NE(primitiveSource.find(
                  "FinalizeGraphExecution(\n    bool executionAccepted)"),
              std::string::npos);
    EXPECT_NE(primitiveSource.find(
                  "!executionAccepted || state->failed"),
              std::string::npos);
    EXPECT_NE(primitiveSource.find(
                  "!state->probeExpected || state->probeRecorded"),
              std::string::npos);
    EXPECT_NE(primitiveSource.find(
                  "IsReadyForBinding(data.pipelineBinding.setLayout.Get())"),
              std::string::npos);
    EXPECT_NE(adapterSource.find(
                  "m_gtao.FinalizeGraphExecution(executionAccepted)"),
              std::string::npos);
    EXPECT_NE(adapterSource.find(
                  "evidence.HasExactExecution()"),
              std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, ColorGradingShaderUsesPostProcessDescriptorLayout)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const std::string shaderSource =
        ReadTextFile(FindShaderDirectory() / "PostProcess" / "ColorGrading.hlsl");

    EXPECT_NE(shaderSource.find("cbuffer ColorGradingConstants : register(b0, space0)"), std::string::npos);
    EXPECT_NE(shaderSource.find("Texture2D<float4> InputTexture : register(t1, space0)"), std::string::npos);
    EXPECT_NE(shaderSource.find("SamplerState LinearSampler : register(s2, space0)"), std::string::npos);
    EXPECT_EQ(shaderSource.find("RWTexture2D"), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, ChromaticAberrationShaderUsesPostProcessDescriptorLayout)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const std::string shaderSource =
        ReadTextFile(FindShaderDirectory() / "PostProcess" / "ChromaticAberration.hlsl");

    EXPECT_NE(shaderSource.find("cbuffer ChromaticAberrationConstants : register(b0, space0)"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("Texture2D<float4> InputTexture : register(t1, space0)"), std::string::npos);
    EXPECT_NE(shaderSource.find("SamplerState LinearSampler : register(s2, space0)"), std::string::npos);
    EXPECT_NE(shaderSource.find("VSMain"), std::string::npos);
    EXPECT_NE(shaderSource.find("PSMain"), std::string::npos);
    EXPECT_EQ(shaderSource.find("RWTexture2D"), std::string::npos);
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

TEST_F(PipelineCacheValidationFixture, OpenGLDescriptorBindingsUseStableGLSLBindingABIAndSingleSamplerPropagation)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const fs::path repoRoot = RepositoryRootFromShaderDirectory(FindShaderDirectory());
    const std::string translatorSource =
        ReadTextFile(repoRoot / "Source" / "Developer" / "ShaderCompiler" / "Private" /
                     "SPIRVCrossTranslator.cpp");
    const std::string descriptorSource =
        ReadTextFile(repoRoot / "Source" / "Runtime" / "RHI_OpenGL" / "Private" /
                     "OpenGLDescriptor.cpp");
    const std::string bindingABISource =
        ReadTextFile(repoRoot / "Source" / "Runtime" / "ShaderContracts" / "Include" /
                     "ShaderContracts" / "GLSLBindingABI.h");

    EXPECT_NE(translatorSource.find("SortResourcesBySetBinding(glslCompiler, resources.uniform_buffers);"),
              std::string::npos);
    EXPECT_NE(translatorSource.find("SortResourcesBySetBinding(glslCompiler, resources.separate_images);"),
              std::string::npos);
    EXPECT_NE(translatorSource.find("SortResourcesBySetBinding(glslCompiler, resources.separate_samplers);"),
              std::string::npos);

    EXPECT_NE(translatorSource.find("GLSLBindingABI::TryFlattenBinding("), std::string::npos);
    EXPECT_NE(translatorSource.find("OpenGL binding ABI rejects resource"), std::string::npos);
    EXPECT_EQ(translatorSource.find("GLSLBindingABI::FlattenBinding("), std::string::npos);
    EXPECT_NE(translatorSource.find("GLSLBindingABI::RVX_GLSL_PUSH_CONSTANT_UBO_BINDING"),
              std::string::npos);

    EXPECT_NE(descriptorSource.find("glEntry.rhiBinding = binding.binding + binding.arrayElement"),
              std::string::npos);
    EXPECT_NE(descriptorSource.find("GLSLBindingABI::TryFlattenBinding("), std::string::npos);
    EXPECT_NE(descriptorSource.find("GLSLBindingABI::TryGetTextureSamplerUnit("), std::string::npos);
    EXPECT_NE(descriptorSource.find("if (separateSamplers.size() != 1)"), std::string::npos);
    EXPECT_NE(descriptorSource.find("cannot pair set {} sampler {} with sampled images"),
              std::string::npos);
    EXPECT_EQ(descriptorSource.find("sampledTextureSlots.push_back"), std::string::npos);
    EXPECT_EQ(descriptorSource.find("for (uint32 slot : sampledTextureSlots)"), std::string::npos);

    EXPECT_NE(bindingABISource.find("if (set == 2 && textureBinding >= 1 && textureBinding <= 13 &&"),
              std::string::npos);
    EXPECT_NE(bindingABISource.find("samplerBinding == textureBinding + 13"), std::string::npos);
    EXPECT_NE(bindingABISource.find("if (set == 0 && textureBinding == 16 && samplerBinding == 13)"),
              std::string::npos);
    EXPECT_NE(bindingABISource.find("outTextureUnit = RVX_INVALID_INDEX;"), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, OpenGLPBRMaterialSmokeHasVisualGoldenCoverage)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const fs::path testsCMakePath = FindQualificationTestsCMakePath();
    ASSERT_FALSE(testsCMakePath.empty());
    const std::string testsCMake = ReadTextFile(testsCMakePath);
    const bool hasDx12PbrWorkflow =
        testsCMake.find("rvx_add_renderverse_pbr_workflow_parity(dx12 DX12)") != std::string::npos;
    const bool hasDx12PbrResponse =
        testsCMake.find("rvx_add_renderverse_pbr_response_validation(dx12 DX12)") != std::string::npos;
    const bool hasDx12PbrTextureSmoke =
        testsCMake.find("rvx_add_renderverse_pbr_texture_smoke(dx12 DX12)") != std::string::npos;
    const bool hasVulkanPbrWorkflow =
        testsCMake.find("rvx_add_renderverse_pbr_workflow_parity(vulkan Vulkan)") != std::string::npos;
    const bool hasVulkanPbrResponse =
        testsCMake.find(
            "rvx_add_renderverse_pbr_response_validation(vulkan Vulkan)") != std::string::npos;
    const bool hasVulkanPbrTextureSmoke =
        testsCMake.find("rvx_add_renderverse_pbr_texture_smoke(vulkan Vulkan)") != std::string::npos;
    const bool hasMetalPbrWorkflow =
        testsCMake.find("rvx_add_renderverse_pbr_workflow_parity(metal Metal)") != std::string::npos;
    const bool hasMetalPbrResponse =
        testsCMake.find(
            "rvx_add_renderverse_pbr_response_validation(metal Metal)") != std::string::npos;
    const bool hasMetalPbrTextureSmoke =
        testsCMake.find("rvx_add_renderverse_pbr_texture_smoke(metal Metal)") != std::string::npos;
    if (!hasDx12PbrWorkflow && !hasVulkanPbrWorkflow && !hasMetalPbrWorkflow)
    {
        GTEST_SKIP()
            << "RenderVerseSamples PBR workflow tests are not registered in this configuration.";
    }

    auto expectPbrWorkflowContracts = [&](bool checkWorkflow,
                                          bool checkResponse,
                                          bool checkTextureSmoke)
    {
        const std::string factorPrefix = "RenderVerseSamples${BACKEND_LABEL}PBRMaterials";
        const std::string workflowParity = factorPrefix + "WorkflowParity";
        const std::string factorCapture = factorPrefix + "_320x180.ppm";
        const std::string textureCapture = factorPrefix + "Texture_320x180.ppm";
        const std::string workflowDiff = factorPrefix + "WorkflowDiff.ppm";
        const std::string workflowReport = factorPrefix + "WorkflowParity.json";
        const std::string responseImageVar = "${test_prefix}ResponseValidation";

        EXPECT_NE(testsCMake.find(
                      "set(test_prefix \"RenderVerseSamples${BACKEND_LABEL}${SAMPLE_LABEL}\")"),
                  std::string::npos);
        EXPECT_NE(testsCMake.find("NAME ${test_prefix}Smoke"), std::string::npos);
        EXPECT_NE(testsCMake.find(factorCapture), std::string::npos);
        if (checkResponse)
        {
            EXPECT_NE(testsCMake.find("set(test_prefix \"RenderVerseSamples${BACKEND_LABEL}${SAMPLE_LABEL}\")"),
                      std::string::npos);
            EXPECT_NE(testsCMake.find(responseImageVar), std::string::npos);
        }
        if (checkTextureSmoke)
        {
            EXPECT_NE(testsCMake.find(
                          "rvx_add_renderverse_primary_smoke(\n"
                          "        pbr-materials PBRMaterialsTexture pbr-material-texture-cube"),
                      std::string::npos);
            EXPECT_NE(testsCMake.find(textureCapture), std::string::npos);
        }
        if (checkWorkflow)
        {
            EXPECT_NE(testsCMake.find(workflowParity), std::string::npos);
            EXPECT_NE(testsCMake.find(workflowDiff), std::string::npos);
            EXPECT_NE(testsCMake.find(workflowReport), std::string::npos);
        }
    };

    EXPECT_NE(testsCMake.find("RenderVerseSamples"), std::string::npos);
    EXPECT_NE(testsCMake.find("rvx_add_renderverse_primary_smoke("), std::string::npos);
    EXPECT_NE(testsCMake.find("pbr-materials PBRMaterials pbr-material-grid"), std::string::npos);
    EXPECT_NE(testsCMake.find("pbr-materials PBRMaterialsTexture pbr-material-texture-cube"),
              std::string::npos);
    EXPECT_NE(testsCMake.find("rvx_add_renderverse_pbr_response_validation("),
              std::string::npos);
    EXPECT_NE(testsCMake.find("rvx_add_renderverse_pbr_texture_smoke("),
              std::string::npos);
    EXPECT_NE(testsCMake.find("--require-pbr-grid-response"), std::string::npos);
    EXPECT_NE(testsCMake.find("--min-pbr-metallic-luma-delta 40"), std::string::npos);
    EXPECT_NE(testsCMake.find("--min-pbr-roughness-contrast-delta 2"), std::string::npos);

    if (hasDx12PbrWorkflow || hasDx12PbrResponse || hasDx12PbrTextureSmoke)
    {
        expectPbrWorkflowContracts(hasDx12PbrWorkflow, hasDx12PbrResponse, hasDx12PbrTextureSmoke);
    }
    if (hasVulkanPbrWorkflow || hasVulkanPbrResponse || hasVulkanPbrTextureSmoke)
    {
        expectPbrWorkflowContracts(
            hasVulkanPbrWorkflow, hasVulkanPbrResponse, hasVulkanPbrTextureSmoke);
    }
    if (hasMetalPbrWorkflow || hasMetalPbrResponse || hasMetalPbrTextureSmoke)
    {
        expectPbrWorkflowContracts(
            hasMetalPbrWorkflow, hasMetalPbrResponse, hasMetalPbrTextureSmoke);
    }

    const fs::path repoRoot = RepositoryRootFromShaderDirectory(FindShaderDirectory());
    const fs::path sampleMainPath = repoRoot / "Samples" / "RenderVerseSamples" / "main.cpp";
    const fs::path sampleRegisterPath =
        repoRoot / "Samples" / "RenderVerseSamples" / "RegisterSamples.cpp";
    ASSERT_TRUE(fs::exists(sampleMainPath));
    ASSERT_TRUE(fs::exists(sampleRegisterPath));
    const std::string sampleMainSource = ReadTextFile(sampleMainPath);
    const std::string sampleRegisterSource = ReadTextFile(sampleRegisterPath);
    EXPECT_NE(sampleMainSource.find("RegisterRenderVerseSamples"), std::string::npos);
    EXPECT_NE(sampleMainSource.find("SampleRunner"), std::string::npos);
    EXPECT_NE(sampleRegisterSource.find("ModelViewerSample"), std::string::npos);
    EXPECT_NE(sampleRegisterSource.find("PBRMaterialsSample"), std::string::npos);

    const std::string renderRuntimeComposition =
        ReadTextFile(repoRoot / "Source" / "Runtime" / "Engine" / "Private" /
                     "ECS" / "EcsRenderRuntimeComposition.cpp");
    const std::string windowSubsystem =
        ReadTextFile(repoRoot / "Source" / "Runtime" / "RuntimeServices" / "Private" /
                     "Window" / "WindowSubsystem.cpp");
    EXPECT_NE(renderRuntimeComposition.find("m_services->CaptureRenderSurface()"), std::string::npos);
    EXPECT_NE(renderRuntimeComposition.find("m_services->ReleaseGraphicsContextFromUpdateThread()"),
              std::string::npos);
    EXPECT_NE(windowSubsystem.find("m_window->CaptureRenderSurfaceHandles()"), std::string::npos);
    EXPECT_NE(windowSubsystem.find("surface.backendWindow = handles.backendWindow"), std::string::npos);

    const std::string openGLCommandContext =
        ReadTextFile(repoRoot / "Source" / "Runtime" / "RHI_OpenGL" / "Private" /
                     "OpenGLCommandContext.cpp");
    const std::string openGLResources =
        ReadTextFile(repoRoot / "Source" / "Runtime" / "RHI_OpenGL" / "Private" /
                     "OpenGLResources.cpp");
    const std::string openGLResourcesHeader =
        ReadTextFile(repoRoot / "Source" / "Runtime" / "RHI_OpenGL" / "Private" /
                     "OpenGLResources.h");
    const std::string openGLUpload =
        ReadTextFile(repoRoot / "Source" / "Runtime" / "RHI_OpenGL" / "Private" /
                     "OpenGLUpload.cpp");
    const std::string particleCMake =
        ReadTextFile(repoRoot / "Source" / "Runtime" / "Particle" / "CMakeLists.txt");
    const std::string renderCMake =
        ReadTextFile(repoRoot / "Source" / "Runtime" / "Render" / "CMakeLists.txt");
    const std::string particleFeaturePass =
        ReadTextFile(repoRoot / "Source" / "Runtime" / "Render" / "Private" /
                     "Passes" / "ParticleFeaturePass.cpp");
    EXPECT_NE(openGLCommandContext.find("srcGL->GetHandle() == 0"), std::string::npos);
    EXPECT_NE(openGLCommandContext.find("glReadPixels"), std::string::npos);
    EXPECT_NE(openGLCommandContext.find("GL_PIXEL_PACK_BUFFER"), std::string::npos);
    EXPECT_NE(openGLCommandContext.find("std::array<uint32, VAOCacheKey::MAX_VERTEX_BUFFERS> currentOffsets"),
              std::string::npos);
    EXPECT_NE(openGLCommandContext.find("!m_vertexBuffers[elem.inputSlot].buffer"), std::string::npos);
    EXPECT_NE(openGLResources.find("m_desc.memoryType == RHIMemoryType::Upload"), std::string::npos);
    EXPECT_NE(openGLResourcesHeader.find("OpenGLBuffer(OpenGLDevice* device, const RHIBufferDesc& desc, GLuint existingBuffer, GLenum target)"),
              std::string::npos);
    EXPECT_NE(openGLUpload.find("MakeRef<OpenGLBuffer>(m_device, desc, m_pbo, GL_PIXEL_UNPACK_BUFFER)"),
              std::string::npos);
    EXPECT_NE(openGLUpload.find("m_wrapperBuffer.Reset();"), std::string::npos);
    EXPECT_EQ(openGLUpload.find("m_wrapperBuffer = m_device->CreateBuffer(desc);"), std::string::npos);
    EXPECT_EQ(particleCMake.find("Private/Rendering/ParticleRenderer.cpp"), std::string::npos);
    EXPECT_EQ(particleCMake.find("RVX_ShaderCompiler"), std::string::npos);
    EXPECT_EQ(particleCMake.find("add_custom_command(TARGET ${MODULE_NAME} POST_BUILD"),
              std::string::npos);
    EXPECT_EQ(particleCMake.find("SHADER_OUTPUT_DIR"), std::string::npos);
    EXPECT_EQ(particleCMake.find("copy_if_different"), std::string::npos);
    EXPECT_EQ(particleCMake.find("ParticleEmit.hlsl"), std::string::npos);
    EXPECT_EQ(particleCMake.find("ParticleSimulate.hlsl"), std::string::npos);
    EXPECT_EQ(particleCMake.find("ParticleBitonicSort.hlsl"), std::string::npos);
    EXPECT_EQ(particleCMake.find("ParticleStretchedBillboard.hlsl"), std::string::npos);
    EXPECT_NE(renderCMake.find("Private/Passes/ParticleFeaturePass.cpp"), std::string::npos);
    EXPECT_NE(particleFeaturePass.find("ParticleRenderSnapshotPayloadStatus::MetadataOnly"), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture,
       ParticleFallbackAndCompositePipelineDeclareNativeAttachmentContracts)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const fs::path repoRoot = RepositoryRootFromShaderDirectory(FindShaderDirectory());
    const std::string particlePass =
        ReadTextFile(repoRoot / "Source" / "Runtime" / "Render" / "Private" /
                     "Passes" / "ParticleFeaturePass.cpp");

    // The fallback is bound as an SRV even on permutations that do not sample
    // it. Keep its first upload and terminal sampled state explicit so Vulkan
    // descriptor validation cannot observe VK_IMAGE_LAYOUT_UNDEFINED.
    EXPECT_NE(particlePass.find(
                  "RHITextureUsage::ShaderResource | RHITextureUsage::CopyDst"),
              std::string::npos);
    const size_t fallbackBegin = particlePass.find(
        "bool InitializeFallbackTextureForSampling(");
    ASSERT_NE(fallbackBegin, std::string::npos);
    const size_t fallbackEnd = particlePass.find(
        "bool ValidateParticleGraphTargets(", fallbackBegin);
    ASSERT_NE(fallbackEnd, std::string::npos);
    const std::string_view fallbackInitializer(
        particlePass.data() + fallbackBegin, fallbackEnd - fallbackBegin);
    EXPECT_NE(fallbackInitializer.find("ParticleBillboard.FallbackTextureUpload"),
              std::string_view::npos);
    const size_t firstUploadBarrier = fallbackInitializer.find(
        "RHIResourceState::Undefined");
    const size_t copy = fallbackInitializer.find("uploadContext->CopyBufferToTexture");
    const size_t finalSampledBarrier = fallbackInitializer.find(
        "RHIResourceState::ShaderResource");
    ASSERT_NE(firstUploadBarrier, std::string_view::npos);
    ASSERT_NE(copy, std::string_view::npos);
    ASSERT_NE(finalSampledBarrier, std::string_view::npos);
    EXPECT_LT(firstUploadBarrier, copy);
    EXPECT_LT(copy, finalSampledBarrier);
    EXPECT_NE(fallbackInitializer.find(
                  "return !device.GetCapabilities().supportsExplicitResourceBarriers"),
              std::string_view::npos);

    const size_t compositeBegin = particlePass.find(
        "RHIGraphicsPipelineDesc compositePipelineDesc;");
    ASSERT_NE(compositeBegin, std::string::npos);
    const size_t compositeCreate = particlePass.find(
        "m_compositePipeline = m_device->CreateGraphicsPipeline", compositeBegin);
    ASSERT_NE(compositeCreate, std::string::npos);
    const std::string_view compositeDesc(
        particlePass.data() + compositeBegin, compositeCreate - compositeBegin);

    // The fullscreen composite begins a depthless, single-sample render pass.
    // Do not inherit RHIGraphicsPipelineDesc's default D24 attachment.
    EXPECT_NE(compositeDesc.find(
                  "compositePipelineDesc.depthStencilFormat = RHIFormat::Unknown"),
              std::string_view::npos);
    EXPECT_NE(compositeDesc.find(
                  "compositePipelineDesc.sampleCount = RHISampleCount::Count1"),
              std::string_view::npos);
    EXPECT_NE(particlePass.find(
                  "desc->sampleCount == RHISampleCount::Count1"),
              std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, RVXCookWorkflowDocumentationCoversCurrentCliContract)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const fs::path repoRoot = RepositoryRootFromShaderDirectory(FindShaderDirectory());
    const fs::path docPath = repoRoot / "Docs" / "rvxcook-workflow.md";
    ASSERT_TRUE(fs::exists(docPath));

    const std::string doc = ReadTextFile(docPath);
    const std::string cookMain =
        ReadTextFile(repoRoot / "Source" / "Programs" / "RVXCook" / "Private" /
                     "CookMain.cpp");
    const std::string testsCMake =
        ReadTextFile(repoRoot / "Tests" / "CMake" / "UnitTests.cmake");

    EXPECT_NE(cookMain.find("--texture-compression <auto|none|bc1|bc3|bc5|bc7>"), std::string::npos);
    EXPECT_NE(cookMain.find("mesh.generateLODs"), std::string::npos);
    EXPECT_NE(cookMain.find("mesh.lodCount"), std::string::npos);
    EXPECT_NE(cookMain.find("mesh.lodReductionFactor"), std::string::npos);
    EXPECT_NE(doc.find("--texture-compression <auto|none|bc1|bc3|bc5|bc7>"), std::string::npos);
    EXPECT_NE(doc.find("--rewrite-gltf-texture-uris"), std::string::npos);
    EXPECT_NE(doc.find("--fail-on-errors"), std::string::npos);
    EXPECT_NE(doc.find("--non-recursive"), std::string::npos);
    EXPECT_NE(doc.find("RVX_COOK_PROFILE_V1"), std::string::npos);
    EXPECT_NE(doc.find("texture.compression[pattern]"), std::string::npos);
    EXPECT_NE(doc.find("Later matching rules override earlier matching rules"), std::string::npos);
    EXPECT_NE(doc.find("mesh.generateTangents"), std::string::npos);
    EXPECT_NE(doc.find("mesh.generateLODs"), std::string::npos);
    EXPECT_NE(doc.find("mesh.lodCount"), std::string::npos);
    EXPECT_NE(doc.find("Mesh artifacts can include lower LOD payloads"), std::string::npos);
    EXPECT_NE(doc.find("runtimeGltfTextureUriRewrites=5"), std::string::npos);
    EXPECT_NE(doc.find("BC7 is explicit opt-in"), std::string::npos);
    EXPECT_NE(doc.find("binary `.glb` rewrite is not implemented"), std::string::npos);
    EXPECT_NE(doc.find("not a production-quality geometric simplifier"), std::string::npos);

    EXPECT_NE(doc.find("RVXCookCliAppliesMeshProfileLODOptions"), std::string::npos);
    EXPECT_NE(doc.find("RVXCookCliRejectsInvalidMeshCookProfile"), std::string::npos);
    EXPECT_NE(doc.find("RVXCookCliRewritesGltfTextureUrisToCookedArtifacts"), std::string::npos);
    EXPECT_NE(doc.find("ResourceManagerLoadsCookedMeshArtifactWithLOD"), std::string::npos);
    EXPECT_NE(doc.find("BC7TextureDataUploadsWithBlockLayout"), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, OpenGLRenderPassClearsIgnorePreviousWriteMasks)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const fs::path repoRoot = RepositoryRootFromShaderDirectory(FindShaderDirectory());
    const std::string openGLCommandContext =
        ReadTextFile(repoRoot / "Source" / "Runtime" / "RHI_OpenGL" / "Private" /
                     "OpenGLCommandContext.cpp");

    const size_t colorMaskSave =
        openGLCommandContext.find("glGetBooleani_v(GL_COLOR_WRITEMASK, i, previousColorMask)");
    const size_t colorMaskEnable =
        openGLCommandContext.find("glColorMaski(i, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE)");
    const size_t colorClear =
        openGLCommandContext.find("glClearNamedFramebufferfv(m_currentFBO, GL_COLOR, i, clearColor)");
    const size_t colorMaskRestore =
        openGLCommandContext.find("glColorMaski(i,\n                                      previousColorMask[0]");

    ASSERT_NE(colorMaskSave, std::string::npos);
    ASSERT_NE(colorMaskEnable, std::string::npos);
    ASSERT_NE(colorClear, std::string::npos);
    ASSERT_NE(colorMaskRestore, std::string::npos);
    EXPECT_LT(colorMaskSave, colorMaskEnable);
    EXPECT_LT(colorMaskEnable, colorClear);
    EXPECT_LT(colorClear, colorMaskRestore);

    const size_t depthMaskSave =
        openGLCommandContext.find("glGetBooleanv(GL_DEPTH_WRITEMASK, &previousDepthMask)");
    const size_t depthMaskEnable =
        openGLCommandContext.find("glDepthMask(GL_TRUE)");
    const size_t depthClear =
        openGLCommandContext.find("glClearNamedFramebufferfv(m_currentFBO, GL_DEPTH, 0, &ds.clearValue.depth)");
    const size_t depthMaskRestore =
        openGLCommandContext.find("glDepthMask(previousDepthMask)");

    ASSERT_NE(depthMaskSave, std::string::npos);
    ASSERT_NE(depthMaskEnable, std::string::npos);
    ASSERT_NE(depthClear, std::string::npos);
    ASSERT_NE(depthMaskRestore, std::string::npos);
    EXPECT_LT(depthMaskSave, depthMaskEnable);
    EXPECT_LT(depthMaskEnable, depthClear);
    EXPECT_LT(depthClear, depthMaskRestore);
}

TEST_F(PipelineCacheValidationFixture, ShaderCacheKeyIncludesCompilerAbiVersion)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const fs::path repoRoot = RepositoryRootFromShaderDirectory(FindShaderDirectory());
    const std::string formatHeader =
        ReadTextFile(repoRoot / "Source" / "Developer" / "ShaderCompiler" / "Include" /
                     "ShaderCompiler" / "ShaderCacheFormat.h");
    const std::string managerSource =
        ReadTextFile(repoRoot / "Source" / "Developer" / "ShaderCompiler" / "Private" /
                     "ShaderManager.cpp");
    const std::string cacheManagerSource =
        ReadTextFile(repoRoot / "Source" / "Developer" / "ShaderCompiler" / "Private" /
                     "ShaderCacheManager.cpp");

    EXPECT_NE(formatHeader.find("RVX_SHADER_COMPILER_CACHE_ABI_VERSION"), std::string::npos);
    EXPECT_NE(managerSource.find("hashCombine(hash, RVX_SHADER_COMPILER_CACHE_ABI_VERSION);"),
              std::string::npos);
    EXPECT_NE(cacheManagerSource.find("header.compilerVersion = RVX_SHADER_COMPILER_CACHE_ABI_VERSION;"),
              std::string::npos);
    EXPECT_NE(cacheManagerSource.find("header.compilerVersion != RVX_SHADER_COMPILER_CACHE_ABI_VERSION"),
              std::string::npos);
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

TEST_F(PipelineCacheValidationFixture, DefaultLitUsesObjectNormalMatrix)
{
    const std::string shader = ReadTextFile(FindShaderDirectory() / "DefaultLit.hlsl");
    EXPECT_NE(shader.find("float4x4 NormalMatrix;"), std::string::npos);
    EXPECT_NE(shader.find("float4x4 PreviousWorldViewProjection;"), std::string::npos);
    EXPECT_NE(shader.find("float4 ObjectVelocityParams;"), std::string::npos);
    EXPECT_NE(shader.find("float4 SkinningParams;"), std::string::npos);
    EXPECT_NE(shader.find("#include \"Include/Skinning.hlsli\""), std::string::npos);
    EXPECT_EQ(shader.find("SkinningMatrices["), std::string::npos);
    EXPECT_NE(shader.find("uint4 BoneIndices : BLENDINDICES;"), std::string::npos);
    EXPECT_NE(shader.find("float4 BoneWeights : BLENDWEIGHT;"), std::string::npos);
    EXPECT_NE(shader.find("RVXResolveCurrentSkinningPosition("),
              std::string::npos);
    EXPECT_NE(shader.find("mul((float3x3)NormalMatrix, localNormal)"), std::string::npos);
    EXPECT_EQ(shader.find("mul((float3x3)World, input.Normal)"), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, DrawPassesUploadRenderObjectNormalMatrix)
{
    const fs::path passesDir = FindShaderDirectory().parent_path() / "Private" / "Passes";

    const std::string objectVelocityPass = ReadTextFile(passesDir / "ObjectVelocityPass.cpp");

    EXPECT_NE(objectVelocityPass.find("UpdateRasterDrawBindingSnapshotObject("), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture,
       StructuredSkinningShaderABIUsesCurrentAndPreviousPaletteBuffers)
{
    const fs::path shaderDirectory = FindShaderDirectory();
    const std::string include = ReadTextFile(shaderDirectory / "Include" / "Skinning.hlsli");
    const std::string depth = ReadTextFile(shaderDirectory / "DepthOnly.hlsl");
    const std::string velocity = ReadTextFile(shaderDirectory / "ObjectVelocity.hlsl");

    EXPECT_NE(include.find("CurrentSkinningPalette : register(t2, space1)"), std::string::npos);
    EXPECT_NE(include.find("PreviousSkinningPalette : register(t3, space1)"), std::string::npos);
    EXPECT_NE(include.find("RVXResolveCurrentSkinningPosition"), std::string::npos);
    EXPECT_NE(include.find("RVXResolvePreviousSkinningPosition"), std::string::npos);
    EXPECT_EQ(include.find("SkinningMatrices["), std::string::npos);
    EXPECT_NE(depth.find("RVXResolveCurrentSkinningPosition("), std::string::npos);
    EXPECT_NE(velocity.find("RVXResolveCurrentSkinningPosition("), std::string::npos);
    EXPECT_NE(velocity.find("RVXResolvePreviousSkinningPosition("), std::string::npos);
    EXPECT_NE(velocity.find("BuildVelocityOutput("), std::string::npos);
    EXPECT_NE(velocity.find("PreviousWorldViewProjection, previousLocalPosition"), std::string::npos);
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

    const FakeBuffer* viewBuffer = FindCapturedBuffer(device, "ViewConstantBuffer");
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

    const FakeBuffer* viewBuffer = FindCapturedBuffer(device, "ViewConstantBuffer");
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
    std::memcpy(&uploaded, viewBuffer->GetStorage().data(), sizeof(uploaded));
    EXPECT_FLOAT_EQ(uploaded.reverseZ, 1.0f);
    cache.SetReverseZ(false);

    view.iblAmbientEnabled = 0;
    view.textureIBLEnabled = 0;
    cache.UpdateViewConstants(view);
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

    const FakeBuffer* viewBuffer = FindCapturedBuffer(device, "ViewConstantBuffer");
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

    const FakeBuffer* viewBuffer = FindCapturedBuffer(device, "ViewConstantBuffer");
    ASSERT_NE(viewBuffer, nullptr);

    RVX::ViewConstants uploaded{};
    std::memcpy(&uploaded, viewBuffer->GetStorage().data(), sizeof(uploaded));
    EXPECT_FLOAT_EQ(uploaded.iblTextureParams.z, 1.0f);

    view.textureIBLIntensity = -4.0f;
    cache.UpdateViewConstants(view);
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

    const FakeBuffer* dxViewBuffer = FindCapturedBuffer(dxDevice, "ViewConstantBuffer");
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
    std::memcpy(&uploadedCinematic, dxViewBuffer->GetStorage().data(), sizeof(uploadedCinematic));
    EXPECT_FLOAT_EQ(uploadedCinematic.directionalShadowReceiverParams.x, 0.03125f);
    EXPECT_FLOAT_EQ(uploadedCinematic.directionalShadowReceiverParams.y, 0.009f);
    EXPECT_FLOAT_EQ(uploadedCinematic.directionalShadowReceiverParams.z, 1.0f);
    EXPECT_FLOAT_EQ(uploadedCinematic.directionalShadowReceiverParams.w, 1.0f / 512.0f);

    FakeDevice vkDevice(RVX::RHIBackendType::Vulkan);
    PipelineCacheForValidation vkCache;
    ASSERT_TRUE(vkCache.Initialize(&vkDevice, FindShaderDirectory().string())) << vkCache.GetLastError();
    vkCache.UpdateViewConstants(view);

    const FakeBuffer* vkViewBuffer = FindCapturedBuffer(vkDevice, "ViewConstantBuffer");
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

    const FakeBuffer* reverseZViewBuffer = FindCapturedBuffer(reverseZDevice, "ViewConstantBuffer");
    ASSERT_NE(reverseZViewBuffer, nullptr);
    std::memcpy(&uploaded, reverseZViewBuffer->GetStorage().data(), sizeof(uploaded));
    EXPECT_FLOAT_EQ(uploaded.directionalShadowParams.x, 0.0f);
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

    const FakeBuffer* viewBuffer = FindCapturedBuffer(device, "ViewConstantBuffer");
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

TEST_F(PipelineCacheValidationFixture, DefaultLitUsesIBLAmbientViewConstants)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const std::string shader = ReadTextFile(FindShaderDirectory() / "DefaultLit.hlsl");
    EXPECT_NE(shader.find("IBLDiffuseAmbient"), std::string::npos);
    EXPECT_NE(shader.find("IBLSpecularAmbient"), std::string::npos);
    EXPECT_NE(shader.find("TextureCube IrradianceTexture : register(t10, space0);"), std::string::npos);
    EXPECT_NE(shader.find("TextureCube PrefilteredEnvironmentTexture : register(t11, space0);"), std::string::npos);
    EXPECT_NE(shader.find("Texture2D BRDFLUTTexture : register(t12, space0);"), std::string::npos);
    EXPECT_NE(shader.find("SamplerState IBLLinearClampSampler : register(s13, space0);"), std::string::npos);
    EXPECT_EQ(shader.find("IrradianceTexture.Sample("), std::string::npos);
    EXPECT_NE(shader.find("IrradianceTexture.SampleLevel(\n"
                          "            IBLLinearClampSampler,\n"
                          "            normal,\n"
                          "            0.0f)"),
              std::string::npos);
    EXPECT_EQ(shader.find("BRDFLUTTexture.Sample("), std::string::npos);
    EXPECT_NE(shader.find("BRDFLUTTexture.SampleLevel(\n"
                          "            IBLLinearClampSampler,\n"
                          "            float2(max(dot(normal, viewDir), 0.001), roughness), 0.0)"),
              std::string::npos);
    EXPECT_NE(shader.find("BRDFLUTTexture.SampleLevel(\n"
                          "                IBLLinearClampSampler,\n"
                          "                float2(max(dot(coatNormal, viewDir), 0.001), coatRoughness), 0.0)"),
              std::string::npos);
    EXPECT_NE(shader.find("return RVX_EvaluateLayeredIndirectSpecular("),
              std::string::npos);
    EXPECT_NE(shader.find("baseBrdf, coatBrdf, baseRadiance, coatRadiance"),
              std::string::npos);
    EXPECT_NE(shader.find("Texture2DArray<float> DirectionalShadowMapTexture : register(t1, space0);"),
              std::string::npos);
    EXPECT_NE(shader.find("SamplerState DirectionalShadowSampler : register(s2, space0);"), std::string::npos);
    EXPECT_NE(shader.find("float4 DirectionalShadowReceiverParams;"), std::string::npos);
    EXPECT_NE(shader.find("float4 CameraForwardAndShadowCascadeCount;"), std::string::npos);
    EXPECT_NE(shader.find("float4x4 DirectionalShadowViewProjections[4];"), std::string::npos);
    EXPECT_NE(shader.find("float4 DirectionalShadowCascadeSplits;"), std::string::npos);
    EXPECT_NE(shader.find("float4 DirectionalShadowCascadeFadeDistances;"), std::string::npos);
    EXPECT_NE(shader.find("#include \"Include/DirectionalShadow.hlsli\""), std::string::npos);
    const std::string shadowHeader =
        ReadTextFile(FindShaderDirectory() / "Include" / "DirectionalShadow.hlsli");
    EXPECT_NE(shadowHeader.find("int SelectDirectionalShadowCascade"), std::string::npos);
    EXPECT_NE(shadowHeader.find("float GetDirectionalShadowViewDepth"), std::string::npos);
    EXPECT_NE(shadowHeader.find("float SampleDirectionalShadowCascade"), std::string::npos);
    EXPECT_NE(shadowHeader.find("float SampleDirectionalShadow"), std::string::npos);
    EXPECT_NE(shadowHeader.find("float CompareDirectionalShadowDepth"), std::string::npos);
    EXPECT_NE(shadowHeader.find("float SampleDirectionalShadowPCF"), std::string::npos);
    EXPECT_NE(shader.find("float4 LightDirection_Intensity;"), std::string::npos);
    EXPECT_NE(shader.find("#define DirectionalLightIntensity LightDirection_Intensity.w"), std::string::npos);
    EXPECT_NE(shader.find("if (IBLTextureParams.x > 0.5)"), std::string::npos);
    EXPECT_NE(shader.find("IBLTextureParams.w"), std::string::npos);
    EXPECT_NE(shader.find("float4 DirectionalLightColor_ReverseZ;"), std::string::npos);
    EXPECT_NE(shader.find("#define DirectionalLightColor DirectionalLightColor_ReverseZ.xyz"), std::string::npos);
    EXPECT_NE(shader.find("#define ReverseZ DirectionalLightColor_ReverseZ.w"),
              std::string::npos);
    EXPECT_NE(shadowHeader.find("dot(worldPos - CameraPosition, cameraForward)"), std::string::npos);
    EXPECT_NE(shadowHeader.find("DirectionalShadowReceiverParams.x"), std::string::npos);
    EXPECT_NE(shadowHeader.find("DirectionalShadowCascadeSplits"), std::string::npos);
    EXPECT_NE(shadowHeader.find("DirectionalShadowCascadeFadeDistances"), std::string::npos);
    EXPECT_NE(shadowHeader.find("DirectionalShadowParams.w"), std::string::npos);
    EXPECT_NE(shadowHeader.find("float3(uv, (float)cascadeIndex)"), std::string::npos);
    EXPECT_NE(shadowHeader.find("nextCascadeIndex = cascadeIndex + 1"), std::string::npos);
    EXPECT_NE(shadowHeader.find("DirectionalShadowCascadeSplits[cascadeCount - 1]"), std::string::npos);
    EXPECT_NE(shadowHeader.find("insideFadeBand"), std::string::npos);
    EXPECT_NE(shadowHeader.find("nextShadow = SampleDirectionalShadowCascade"), std::string::npos);
    EXPECT_NE(shadowHeader.find("shadow = lerp(shadow, nextShadow, fadeT);"), std::string::npos);
    EXPECT_NE(shadowHeader.find("receiverNormal * normalBias"), std::string::npos);
    EXPECT_NE(shadowHeader.find("static const int RVX_DIRECTIONAL_SHADOW_POISSON_TAP_COUNT = 16;"), std::string::npos);
    EXPECT_NE(shadowHeader.find("static const float2 RVX_DIRECTIONAL_SHADOW_POISSON_DISK[16]"), std::string::npos);
    EXPECT_NE(shadowHeader.find("for (int i = 0; i < RVX_DIRECTIONAL_SHADOW_POISSON_TAP_COUNT; ++i)"),
              std::string::npos);
    EXPECT_NE(shadowHeader.find("RVX_DIRECTIONAL_SHADOW_POISSON_DISK[i] * filterStepUv"), std::string::npos);
    EXPECT_NE(shadowHeader.find("if (filterStepUv <= 1.0e-7)"), std::string::npos);
    EXPECT_EQ(shader.find("for (int y = -1; y <= 1; ++y)"), std::string::npos);
    EXPECT_EQ(shader.find("for (int x = -1; x <= 1; ++x)"), std::string::npos);
    EXPECT_NE(shadowHeader.find("tapCount > 0.5 ? visibility / tapCount : 1.0"), std::string::npos);
    EXPECT_NE(shadowHeader.find("SampleDirectionalShadowPCF"), std::string::npos);
    EXPECT_NE(shader.find("#define ReceivesShadow ObjectVelocityParams.y"), std::string::npos);
    const auto countShaderOccurrences = [&shader](std::string_view needle)
    {
        size_t count = 0;
        for (size_t offset = shader.find(needle);
             offset != std::string::npos;
             offset = shader.find(needle, offset + needle.size()))
        {
            ++count;
        }
        return count;
    };
    EXPECT_EQ(countShaderOccurrences(
                  "output.ReceivesShadowValue = ReceivesShadow;"),
              4u);
    EXPECT_NE(shader.find("(primitiveFlags & RVX_GPU_SCENE_PRIMITIVE_RECEIVES_SHADOW) != 0u"),
              std::string::npos);
    EXPECT_NE(shader.find("const bool receivesShadow = input.ReceivesShadowValue > 0.5;"),
              std::string::npos);
    EXPECT_NE(shader.find("receivesShadow ? SampleDirectionalShadow(input.WorldPos, normal) : 1.0"),
              std::string::npos);
    EXPECT_NE(shader.find("receivesShadow ? SampleRayTracedShadowMask(input.Position) : 1.0"),
              std::string::npos);
    EXPECT_NE(shader.find("ComposeDirectionalShadowVisibility(rasterShadowVisibility, rayTracedShadowVisibility)"),
              std::string::npos);
    EXPECT_NE(shader.find("DirectionalLightColor * DirectionalLightIntensity"),
              std::string::npos);
    EXPECT_EQ(shader.find("float3(DirectionalLightIntensity, DirectionalLightIntensity, DirectionalLightIntensity)"),
              std::string::npos);
    EXPECT_EQ(shader.find("float3(DirectionalLightIntensity, DirectionalLightIntensity, DirectionalLightIntensity),\n        1.0"),
              std::string::npos);
    EXPECT_EQ(shader.find("float storedDepth = DirectionalShadowMapTexture.SampleLevel(DirectionalShadowSampler, shadowUV, 0).r"),
              std::string::npos);
    EXPECT_EQ(shader.find("float lit = compareDepth <= storedDepth ? 1.0 : 0.0"), std::string::npos);
    EXPECT_EQ(shader.find("float3(4.0, 4.0, 4.0)"), std::string::npos);
    EXPECT_EQ(shader.find("ambientFloor = baseColor.rgb * 0.08"), std::string::npos);
    EXPECT_EQ(shader.find("ambientDiffuse = baseColor.rgb * (1.0 - fresnel) * (1.0 - metallic) * occlusion * 0.12;"),
              std::string::npos);
    EXPECT_EQ(shader.find("ambientSpecular = f0 * occlusion * (1.0 - clampedRoughness) * 0.04;"),
              std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, DefaultLitUsesOneGGXAlphaRoughnessContract)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const std::string brdf =
        ReadTextFile(FindShaderDirectory() / "Include" / "BRDF.hlsli");
    const std::string defaultLit =
        ReadTextFile(FindShaderDirectory() / "DefaultLit.hlsl");
    EXPECT_NE(
        brdf.find(
            "float PerceptualRoughnessToAlpha(float perceptualRoughness)"),
        std::string::npos);
    EXPECT_NE(
        brdf.find("return perceptualRoughness * perceptualRoughness;"),
        std::string::npos);
    EXPECT_NE(
        brdf.find("float D_GGX(float NdotH, float alphaRoughness)"),
        std::string::npos);
    EXPECT_NE(
        brdf.find("float alphaRoughnessSquared = alphaRoughness * alphaRoughness;"),
        std::string::npos);
    EXPECT_NE(
        brdf.find("PerceptualRoughnessToAlpha(perceptualRoughness)"),
        std::string::npos);
    EXPECT_NE(
        brdf.find("D_GGX(NdotH, alphaRoughness)"),
        std::string::npos);
    EXPECT_NE(
        brdf.find(
            "G_SmithGGXCorrelated(NdotV, NdotL, alphaRoughness)"),
        std::string::npos);
    EXPECT_EQ(
        brdf.find("G_SmithGGXCorrelated(NdotV, NdotL, roughness)"),
        std::string::npos);
    EXPECT_NE(defaultLit.find("const float roughness = clamp(surface.roughness, 0.04, 1.0);"),
              std::string::npos);
    EXPECT_NE(defaultLit.find("const float coatRoughness = clamp(surface.clearcoatRoughness, 0.04, 1.0);"),
              std::string::npos);
    for (const char* shaderName : {"DefaultLit.hlsl", "DeferredLighting.hlsl"})
    {
        SCOPED_TRACE(shaderName);
        const std::string shader = ReadTextFile(FindShaderDirectory() / shaderName);
        EXPECT_NE(shader.find("const float maximumMip = max(IBLTextureParams.y - 1.0, 0.0);"),
                  std::string::npos);
        EXPECT_NE(shader.find("roughness * maximumMip"), std::string::npos);
        EXPECT_NE(shader.find(shaderName == std::string_view("DefaultLit.hlsl")
                                ? "coatRoughness * maximumMip"
                                : "clearcoatRoughness * maximumMip"), std::string::npos);
        EXPECT_NE(shader.find("RVX_EvaluateLayeredIndirectSpecular("), std::string::npos);
        EXPECT_EQ(shader.find("PerceptualRoughnessToAlpha(roughness) * maximumMip"),
                  std::string::npos);
    }
    const std::string layered = ReadTextFile(
        FindShaderDirectory() / "Include" / "LayeredIndirectSpecular.hlsli");
    EXPECT_NE(layered.find("roughness = clamp(roughness, 0.04, 1.0);"),
              std::string::npos);
    EXPECT_NE(layered.find("clearcoatRoughness = clamp(clearcoatRoughness, 0.04, 1.0);"),
              std::string::npos);
}

TEST_F(PipelineCacheValidationFixture,
       ForwardAndDeferredApplyLambertNormalizationOnlyToCookedIrradiance)
{
    ASSERT_TRUE(HasShaderFixtures())
        << "Source/Runtime/Render/Shaders directory not found";

    const fs::path shaderDirectory = FindShaderDirectory();
    const std::string brdf = ReadTextFile(
        shaderDirectory / "Include" / "BRDF.hlsli");
    EXPECT_NE(std::string::npos, brdf.find(
        "float3 EvaluateLambertianIrradiance(float3 irradiance, float3 diffuseReflectance)"));
    EXPECT_NE(std::string::npos, brdf.find(
        "return irradiance * LambertianDiffuse(diffuseReflectance);"));
    EXPECT_NE(std::string::npos, brdf.find("return albedo * INV_PI;"));

    for (const char* shaderName : {"DefaultLit.hlsl", "DeferredLighting.hlsl"})
    {
        SCOPED_TRACE(shaderName);
        const std::string shader = ReadTextFile(shaderDirectory / shaderName);
        EXPECT_NE(std::string::npos, shader.find("#include \"Include/BRDF.hlsli\""));
        constexpr std::string_view call =
            "EvaluateLambertianIrradiance(irradiance, diffuseEnergy)";
        const size_t normalization = shader.find(call);
        ASSERT_NE(std::string::npos, normalization);
        size_t textureBranch = shader.rfind("if (IBLTextureParams.x > 0.5)", normalization);
        if (textureBranch == std::string::npos)
        {
            EXPECT_NE(shader.find("const bool textureIBL = IBLTextureParams.x > 0.5;"),
                      std::string::npos);
            textureBranch = shader.rfind("if (textureIBL)", normalization);
        }
        ASSERT_NE(std::string::npos, textureBranch);
        const size_t fallbackBranch = shader.find("\n    else\n", normalization);
        ASSERT_NE(std::string::npos, fallbackBranch);
        EXPECT_GT(normalization, textureBranch);
        EXPECT_LT(normalization, fallbackBranch);
        EXPECT_EQ(std::string::npos, shader.find(call, normalization + call.size()))
            << "Constant ambient, specular radiance and transmission must not be normalized as irradiance";
        EXPECT_NE(std::string::npos, shader.find(
            "IBLDiffuseAmbient.rgb * IBLDiffuseAmbient.a", fallbackBranch));
    }
}

TEST_F(PipelineCacheValidationFixture, DefaultLitConsumesMaterialWorkflowAndDoubleSidedFlags)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const std::string shader = ReadTextFile(FindShaderDirectory() / "DefaultLit.hlsl");
    const std::string surface = ReadTextFile(
        FindShaderDirectory() / "Include" / "SurfaceMaterial.hlsli");
    EXPECT_NE(surface.find("#define MATERIAL_WORKFLOW_METALLIC_ROUGHNESS 0"), std::string::npos);
    EXPECT_NE(surface.find("#define MATERIAL_WORKFLOW_SPECULAR_GLOSSINESS 1"), std::string::npos);
    EXPECT_NE(surface.find("#define MATERIAL_WORKFLOW_UNLIT 2"), std::string::npos);
    EXPECT_NE(surface.find("#define MATERIAL_BLEND_PREMULTIPLIED 3u"),
              std::string::npos);
    EXPECT_NE(shader.find(
                  "if (material.ShadingModel == MATERIAL_SHADING_MODEL_UNLIT)"),
              std::string::npos);
    EXPECT_NE(shader.find(
                  "material.Workflow != MATERIAL_WORKFLOW_UNLIT"),
              std::string::npos);
    EXPECT_NE(shader.find(
                  "const float3 unlit = (baseColor.rgb + emissive) * preExposure;"),
              std::string::npos);
    EXPECT_NE(shader.find(
                  "RVXApplyVolumetricSurfaceExtinction(input.Position, input.WorldPos, unlit)"),
              std::string::npos);
    EXPECT_NE(shader.find(
                  "material.ShadingModel != MATERIAL_SHADING_MODEL_STANDARD_LIT"),
              std::string::npos);
    EXPECT_NE(shader.find(
                  "material.ShadingModel != MATERIAL_SHADING_MODEL_TOON_LIT"),
              std::string::npos);
    EXPECT_NE(shader.find(
                  "material.Workflow != MATERIAL_WORKFLOW_METALLIC_ROUGHNESS"),
              std::string::npos);
    EXPECT_NE(shader.find("clip(-1.0f);"), std::string::npos);
    EXPECT_EQ(shader.find("Compatibility fallback"), std::string::npos);
    EXPECT_NE(shader.find("float4 doubleSidedTangent = input.WorldTangent;"), std::string::npos);
    EXPECT_NE(shader.find("bool isFrontFace : SV_IsFrontFace"), std::string::npos);
    EXPECT_NE(shader.find("RVXResolveFrontFaceBasis("), std::string::npos);
    EXPECT_NE(surface.find("if (doubleSided != 0u && !isFrontFace)"), std::string::npos);
    EXPECT_NE(surface.find("normal = -normal;"), std::string::npos);
    EXPECT_NE(surface.find("tangent = -tangent;"), std::string::npos);
    EXPECT_NE(shader.find("material.NormalScale"), std::string::npos);
    EXPECT_NE(shader.find("StructuredBuffer<MaterialParameterData> MaterialParameterTable"),
              std::string::npos);
    EXPECT_NE(shader.find("nointerpolation uint MaterialParameterSlot"),
              std::string::npos);
    EXPECT_NE(shader.find("VSMainInstancedMaterial"), std::string::npos);
    EXPECT_NE(shader.find("surface.material.BlendMode == MATERIAL_BLEND_PREMULTIPLIED"),
              std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, DefaultLitUsesFrameLocalLightResources)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const std::string shader = ReadTextFile(FindShaderDirectory() / "DefaultLit.hlsl");
    EXPECT_NE(shader.find("#include \"Include/Lighting.hlsli\""), std::string::npos);
    EXPECT_NE(shader.find("cbuffer LightConstants : register(b3, space0)"), std::string::npos);
    EXPECT_NE(shader.find("cbuffer ClusterConstants : register(b7, space0)"), std::string::npos);
    EXPECT_NE(shader.find("StructuredBuffer<PointLight> PointLights : register(t4, space0);"), std::string::npos);
    EXPECT_NE(shader.find("StructuredBuffer<SpotLight> SpotLights : register(t5, space0);"), std::string::npos);
    EXPECT_NE(shader.find("StructuredBuffer<GPUCluster> ClusterData : register(t8, space0);"), std::string::npos);
    EXPECT_NE(shader.find("StructuredBuffer<uint> ClusterLightIndices : register(t9, space0);"), std::string::npos);
    EXPECT_NE(shader.find("float3 EvaluateClusteredLocalLights("), std::string::npos);
    const size_t linearFallback =
        shader.find("return EvaluateLinearLocalLights(");
    ASSERT_NE(linearFallback, std::string::npos);
    EXPECT_NE(shader.find("receivesShadow);", linearFallback),
              std::string::npos);
    EXPECT_NE(shader.find("const uint packedLightIndex = ClusterLightIndices[cluster.offset + clusteredLightIndex];"),
              std::string::npos);
    EXPECT_NE(shader.find("const uint pointLightCount = min(NumPointLights, 256u);"), std::string::npos);
    EXPECT_NE(shader.find("const uint spotLightCount = min(NumSpotLights, 128u);"), std::string::npos);
    EXPECT_NE(shader.find("localLight += EvaluatePointLightWithExtensions("),
              std::string::npos);
    EXPECT_NE(shader.find("localLight += EvaluateSpotLightWithExtensions("),
              std::string::npos);
    EXPECT_NE(shader.find("directLight += EvaluateClusteredLocalLights("), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, SceneRendererWiresLightManagerIntoDefaultLitPasses)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const fs::path renderRoot = FindShaderDirectory().parent_path();
    const std::string rendererSource =
        ReadTextFile(renderRoot / "Private" / "Renderer" / "SceneRenderer.cpp");
    const std::string compositionSource =
        ReadTextFile(renderRoot / "Private" / "Features" / "DefaultRenderPassBundle.cpp");

    EXPECT_NE(rendererSource.find("#include \"Render/Lighting/LightManager.h\""), std::string::npos);
    EXPECT_NE(rendererSource.find("m_lightManager = std::make_unique<LightManager>();"), std::string::npos);
    EXPECT_NE(rendererSource.find("m_lightManager->Initialize(renderContext->GetDevice());"), std::string::npos);
    const std::string owner =
        ReadTextFile(renderRoot / "Private" / "Renderer" / "LightingFrameOwner.cpp");
    EXPECT_EQ(rendererSource.find("m_lightManager->CollectLights("), std::string::npos);
    EXPECT_EQ(owner.find("lights->CollectLights(scene"), std::string::npos);
    EXPECT_NE(owner.find("lights->CollectLights(*GetLightingPlan())"),
              std::string::npos);
    EXPECT_EQ(rendererSource.find("m_lightManager->CollectLights(m_renderScene, m_viewData.cullingMask);"),
              std::string::npos);
    EXPECT_NE(owner.find("lights->UpdateGPUBuffers();"), std::string::npos);
    EXPECT_NE(owner.find("local.pointLightCount = lights->GetPointLightCount();"),
              std::string::npos);
    EXPECT_NE(owner.find("local.spotLightCount = lights->GetSpotLightCount();"),
              std::string::npos);
    EXPECT_NE(owner.find("local.pointShadowRequestCount = lights->GetPointShadowRequestCount();"),
              std::string::npos);
    EXPECT_NE(owner.find("local.spotShadowRequestCount = lights->GetSpotShadowRequestCount();"),
              std::string::npos);
    EXPECT_NE(owner.find("local.localShadowRequestCount = lights->GetLocalShadowRequestCount();"),
              std::string::npos);
    EXPECT_NE(rendererSource.find("diagnostics.localShadowRequestCount = m_localLightingStats.localShadowRequestCount;"),
              std::string::npos);
    EXPECT_NE(rendererSource.find("m_pipelineCache->GetLastFrameLightBindingResult()"), std::string::npos);

    const size_t lightManagerInitialization =
        rendererSource.find("m_lightManager = std::make_unique<LightManager>();");
    const size_t featureCompositionSetup =
        rendererSource.find("if (!SetupDefaultRenderFeatures())");
    ASSERT_NE(lightManagerInitialization, std::string::npos);
    ASSERT_NE(featureCompositionSetup, std::string::npos);
    EXPECT_LT(lightManagerInitialization, featureCompositionSetup);

    EXPECT_NE(compositionSource.find("dependencies.lightManager"),
              std::string::npos);
    EXPECT_NE(compositionSource.find("dependencies.clusteredLighting"),
              std::string::npos);

    const size_t opaquePassConstruction =
        compositionSource.find("auto opaquePass = std::make_unique<OpaquePass>();");
    const size_t opaqueSetResources =
        compositionSource.find("opaquePass->SetResources(", opaquePassConstruction);
    const size_t opaqueLightManager =
        compositionSource.find("dependencies.lightManager,", opaqueSetResources);
    const size_t opaqueClusteredLighting =
        compositionSource.find("dependencies.clusteredLighting);", opaqueLightManager);
    const size_t opaqueAddPass =
        compositionSource.find("bundle->AddPass(std::move(opaquePass), dependencies.device);", opaqueClusteredLighting);
    ASSERT_NE(opaquePassConstruction, std::string::npos);
    ASSERT_NE(opaqueSetResources, std::string::npos);
    ASSERT_NE(opaqueLightManager, std::string::npos);
    ASSERT_NE(opaqueClusteredLighting, std::string::npos);
    ASSERT_NE(opaqueAddPass, std::string::npos);
    EXPECT_LT(opaquePassConstruction, opaqueSetResources);
    EXPECT_LT(opaqueSetResources, opaqueLightManager);
    EXPECT_LT(opaqueLightManager, opaqueClusteredLighting);
    EXPECT_LT(opaqueClusteredLighting, opaqueAddPass);

    const size_t transparentPassConstruction =
        compositionSource.find("auto transparentPass = std::make_unique<TransparentPass>();");
    const size_t transparentSetResources =
        compositionSource.find("transparentPass->SetResources(", transparentPassConstruction);
    const size_t transparentLightManager =
        compositionSource.find("dependencies.lightManager,", transparentSetResources);
    const size_t transparentClusteredLighting =
        compositionSource.find("dependencies.clusteredLighting);", transparentLightManager);
    const size_t transparentAddPass =
        compositionSource.find("bundle->AddPass(std::move(transparentPass), dependencies.device);", transparentClusteredLighting);
    ASSERT_NE(transparentPassConstruction, std::string::npos);
    ASSERT_NE(transparentSetResources, std::string::npos);
    ASSERT_NE(transparentLightManager, std::string::npos);
    ASSERT_NE(transparentClusteredLighting, std::string::npos);
    ASSERT_NE(transparentAddPass, std::string::npos);
    EXPECT_LT(transparentPassConstruction, transparentSetResources);
    EXPECT_LT(transparentSetResources, transparentLightManager);
    EXPECT_LT(transparentLightManager, transparentClusteredLighting);
    EXPECT_LT(transparentClusteredLighting, transparentAddPass);
}

TEST_F(PipelineCacheValidationFixture,
       LightingShaderMatchesPhotometricNearZeroReferencePolicy)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const std::string lighting = ReadTextFile(
        FindShaderDirectory() / "Include" / "Lighting.hlsli");
    EXPECT_NE(lighting.find(
                  "RVX_PHOTOMETRIC_MIN_DISTANCE_SQUARED = 1.0e-4"),
              std::string::npos);
    EXPECT_NE(lighting.find(
                  "distance * distance, RVX_PHOTOMETRIC_MIN_DISTANCE_SQUARED"),
              std::string::npos);
    EXPECT_NE(lighting.find("distance <= 0.0"), std::string::npos);
    EXPECT_EQ(lighting.find("distance <= 1.0e-4"), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, SceneRendererBuildsClusteredLightingFrameData)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const fs::path renderRoot = FindShaderDirectory().parent_path();
    const fs::path rendererHeaderPath = renderRoot / "Include" / "Render" / "Renderer" / "SceneRenderer.h";
    const fs::path rendererSourcePath = renderRoot / "Private" / "Renderer" / "SceneRenderer.cpp";
    const std::string header = ReadTextFile(rendererHeaderPath);
    const std::string source = ReadTextFile(rendererSourcePath);

    EXPECT_NE(source.find("#include \"Render/Lighting/ClusteredLighting.h\""), std::string::npos);
    EXPECT_NE(header.find("std::unique_ptr<ClusteredLighting> m_clusteredLighting;"), std::string::npos);
    EXPECT_NE(header.find("const SceneClusteredLightingStats& GetClusteredLightingStats() const"),
              std::string::npos);
    EXPECT_NE(source.find("m_clusteredLighting = std::make_unique<ClusteredLighting>();"), std::string::npos);
    EXPECT_NE(source.find("m_clusteredLighting->Initialize(renderContext->GetDevice())"), std::string::npos);
    const std::string owner =
        ReadTextFile(renderRoot / "Private" / "Renderer" / "LightingFrameOwner.cpp");
    const auto prepare = source.find("void SceneRenderer::PreparePassesForFrame()");
    const auto plan = source.find("PrepareLightingFramePlan(", prepare);
    const auto shadows = source.find("PrepareLocalShadowPlans(", plan);
    const auto uploadCall = source.find("m_lightingFrameOwner->UploadLighting(", shadows);
    const auto endPrepare = source.find("void SceneRenderer::EnsureDepthBuffer(", prepare);
    ASSERT_NE(endPrepare, std::string::npos);
    EXPECT_LT(uploadCall, endPrepare);
    const auto render = source.find("void SceneRenderer::Render()");
    const auto prepareCall = source.find("PreparePassesForFrame();", render);
    const auto updateView = source.find("m_pipelineCache->UpdateViewConstants(m_viewData);", prepareCall);
    const auto build = source.find("BuildRenderGraph();", updateView);
    ASSERT_NE(build, std::string::npos);
    const auto graph = source.find("void SceneRenderer::BuildRenderGraph()");
    const auto freeze = source.find("m_lightingFrameOwner->FreezeLighting(", graph);
    const auto publish = source.find("passRecordContext.lightingResources = std::move(lightingResources);", freeze);
    ASSERT_NE(publish, std::string::npos);
    EXPECT_EQ(source.find("m_pipelineCache->FreezeFrameLightResources("), std::string::npos);
    EXPECT_NE(owner.find("runtime.pipelines->FreezeFrameLightResources("), std::string::npos);
    EXPECT_NE(owner.find("ClusteredLightingView clusteredView;"), std::string::npos);
    EXPECT_NE(owner.find("clusteredView.inverseProjectionMatrix ="), std::string::npos);
    EXPECT_NE(owner.find("clusteredView.nearPlane = view.nearPlane;"),
              std::string::npos);
    EXPECT_NE(owner.find("clusteredView.farPlane = view.farPlane;"),
              std::string::npos);
    EXPECT_NE(owner.find("clusteredView.reverseZ = runtime.pipelines &&"),
              std::string::npos);
    EXPECT_NE(owner.find("clusters->BeginFrame(clusteredView)"),
              std::string::npos);
    EXPECT_NE(owner.find("clusters->AssignLights(*lights)"), std::string::npos);
    EXPECT_NE(owner.find("clusters->UploadFrameData()"), std::string::npos);
    const auto upload = owner.find("const LightingGpuUploadResult uploadResult =");
    ASSERT_NE(upload, std::string::npos);
    const auto uploadFailed = owner.find("if (!uploadResult.Succeeded())", upload);
    ASSERT_NE(uploadFailed, std::string::npos);
    const auto clearPlan = owner.find("ClearLightingPlan();", uploadFailed);
    ASSERT_NE(clearPlan, std::string::npos);
    const auto nextFrameStat = owner.find("local.frameCount++", uploadFailed);
    ASSERT_NE(nextFrameStat, std::string::npos);
    EXPECT_LT(clearPlan, nextFrameStat);
    EXPECT_NE(source.find("diagnostics.clusteredLightingGpuBuffersUploaded = m_clusteredLightingStats.gpuBuffersUploaded;"),
              std::string::npos);
    EXPECT_NE(source.find("diagnostics.clusteredLightingActiveClusters = m_clusteredLightingStats.activeClusters;"),
              std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, LightManagerCreatesStructuredLocalLightBuffers)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const fs::path lightManagerPath = FindShaderDirectory().parent_path() / "Private" / "Lighting" / "LightManager.cpp";
    const std::string source = ReadTextFile(lightManagerPath);
    EXPECT_NE(source.find("desc.size = AlignLightConstantsSize(sizeof(LightConstants));"), std::string::npos);
    EXPECT_NE(source.find("desc.usage = RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource;"),
              std::string::npos);
    EXPECT_NE(source.find("desc.stride = sizeof(GPUPointLight);"), std::string::npos);
    EXPECT_NE(source.find("desc.stride = sizeof(GPUSpotLight);"), std::string::npos);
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

TEST_F(PipelineCacheValidationFixture, SceneRendererClearsAmbientFloorWhenTextureIBLIsReady)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const fs::path sceneRendererPath = FindShaderDirectory().parent_path() /
        "Private" / "Renderer" / "SceneRenderer.cpp";
    const std::string source = ReadTextFile(sceneRendererPath);
    EXPECT_NE(source.find("m_viewData.textureIBLEnabled =\n        m_environmentIBLStats.textureIBLEnabled ? 1 : 0;"),
              std::string::npos);
    EXPECT_NE(source.find("m_environmentIBLStats.textureIBLEnabled ? 0.0f : 0.08f"),
              std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, SceneRendererUsesSamePrimaryDirectionalLightForDefaultLitAndShadowPass)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const fs::path sceneRendererPath = FindShaderDirectory().parent_path() /
        "Private" / "Renderer" / "SceneRenderer.cpp";
    const fs::path contextPath = FindShaderDirectory().parent_path() /
        "Include" / "Render" / "Passes" / "RenderPassRecordContext.h";
    const std::string source = ReadTextFile(sceneRendererPath);
    const std::string contextHeader = ReadTextFile(contextPath);
    EXPECT_NE(contextHeader.find("struct PrimaryDirectionalLightRecordInput"),
              std::string::npos);
    EXPECT_NE(contextHeader.find("PrimaryDirectionalLightRecordInput primaryDirectionalLight{};"),
              std::string::npos);
    EXPECT_NE(contextHeader.find("snapshot->primaryDirectionalLight = context.primaryDirectionalLight;"),
              std::string::npos);
    EXPECT_NE(contextHeader.find("snapshot->view.directionalLightDirection ="),
              std::string::npos);
    EXPECT_NE(contextHeader.find("SelectPrimaryDirectionalLightRecordInput("),
              std::string::npos);
    EXPECT_NE(contextHeader.find("later casters"), std::string::npos);
    const std::string owner = ReadTextFile(sceneRendererPath.parent_path() / "LightingFrameOwner.cpp");
    EXPECT_NE(owner.find("lights->CollectLights(*GetLightingPlan())"),
              std::string::npos);
    EXPECT_EQ(source.find("m_renderScene, m_viewData.cullingMask);"),
              std::string::npos);
    EXPECT_NE(source.find("passRecordContext.primaryDirectionalLight = m_primaryDirectionalLight;"),
              std::string::npos);
    EXPECT_NE(source.find("FindCompositionPass<ShadowPass>()->SetEnabled(frameSettings.shadows.enabled);"),
              std::string::npos);
    EXPECT_NE(source.find("frameSettings.rayTracing.enableShadows"),
              std::string::npos);
    EXPECT_EQ(source.find("FindCompositionPass<ShadowPass>()->SetDirectional" "Light("),
              std::string::npos);
    EXPECT_EQ(source.find("FindCompositionPass<RayTracedShadowPass>()->SetDirectional" "Light("),
              std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, SceneRendererAppliesShadowQualityConfigToShadowPass)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const fs::path renderRoot = FindShaderDirectory().parent_path();
    const std::string header = ReadTextFile(renderRoot / "Include" / "Render" / "Renderer" / "SceneRenderer.h");
    const std::string sceneRendererSource =
        ReadTextFile(renderRoot / "Private" / "Renderer" / "SceneRenderer.cpp");
    const std::string defaultForwardCompositionSource =
        ReadTextFile(renderRoot / "Private" / "Features" /
                     "DefaultForwardComposition.cpp");
    const std::string renderCompositionHeader =
        ReadTextFile(renderRoot / "Private" / "Features" /
                     "DefaultRenderComposition.h");
    const std::string renderCompositionSource =
        ReadTextFile(renderRoot / "Private" / "Features" /
                     "DefaultRenderComposition.cpp");
    const std::string passBundleHeader =
        ReadTextFile(renderRoot / "Private" / "Features" /
                     "DefaultRenderPassBundle.h");
    const std::string passBundleSource =
        ReadTextFile(renderRoot / "Private" / "Features" /
                     "DefaultRenderPassBundle.cpp");
    const std::string source =
        sceneRendererSource + "\n" + defaultForwardCompositionSource +
        "\n" + renderCompositionSource + "\n" + passBundleSource;

    ASSERT_FALSE(renderCompositionHeader.empty());
    ASSERT_FALSE(renderCompositionSource.empty());
    ASSERT_FALSE(passBundleHeader.empty());
    ASSERT_FALSE(passBundleSource.empty());

    EXPECT_NE(header.find("void ApplyShadowPassConfig(const ShadowPassConfig& config);"), std::string::npos);
    EXPECT_NE(header.find("const ShadowPassConfig& GetShadowPassConfig() const"), std::string::npos);
    EXPECT_NE(header.find("ShadowPassConfig m_shadowPassConfig;"), std::string::npos);
    EXPECT_NE(source.find("m_shadowPassConfig = config;"), std::string::npos);
    EXPECT_NE(source.find("m_shadowPassConfig.maxDistance = frameSettings.shadows.maxDistance;"),
              std::string::npos);
    EXPECT_NE(source.find("if (FindCompositionPass<ShadowPass>())"), std::string::npos);
    EXPECT_NE(source.find("FindCompositionPass<ShadowPass>()->SetConfig(m_shadowPassConfig);"), std::string::npos);
    EXPECT_NE(source.find("FindCompositionPass<RayTracedShadowPass>()->SetConfig(m_shadowPassConfig);"), std::string::npos);
    EXPECT_EQ(header.find("ShadowPass* m_shadowPass"), std::string::npos);
    EXPECT_EQ(header.find("RayTracedShadowPass* m_rayTracedShadowPass"), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture,
       RenderDiagnosticsProjectCurrentDirectionalAndLocalLightValues)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const fs::path renderRoot = FindShaderDirectory().parent_path();
    const std::string diagnostics = ReadTextFile(
        renderRoot / "Include" / "Render" / "RenderDiagnostics.h");
    const std::string rendererHeader = ReadTextFile(
        renderRoot / "Include" / "Render" / "Renderer" / "SceneRenderer.h");
    const std::string typesHeader = ReadTextFile(
        renderRoot / "Include" / "Render" / "Renderer" / "SceneRendererTypes.h");
    const std::string rendererSource = ReadTextFile(
        renderRoot / "Private" / "Renderer" / "SceneRenderer.cpp");
    const std::string subsystemSource = ReadTextFile(
        renderRoot / "Private" / "RenderSubsystem.cpp");

    for (const char* field : {"available", "outputReady", "requestedCascadeCount",
                              "producedCascadeCount", "resolvedCascadeCount",
                              "shadowMapSize", "shadowCasterCount", "drawCount"})
    {
        EXPECT_NE(rendererHeader.find("#include \"Render/Renderer/SceneRendererTypes.h\""),
              std::string::npos);
    EXPECT_NE(diagnostics.find(field), std::string::npos);
    }
    for (const char* field : {"pointLightRequested", "pointLightAdmitted",
                              "pointLightCapacity", "pointLightOverflow",
                              "spotLightRequested", "spotLightAdmitted",
                              "spotLightCapacity", "spotLightOverflow",
                              "pointShadowSupported", "spotShadowSupported"})
    {
        EXPECT_NE(diagnostics.find(field), std::string::npos);
    }
    EXPECT_NE(typesHeader.find("bool directionalShadowAvailable = false;"),
              std::string::npos);
    EXPECT_NE(rendererSource.find("m_activeRenderPassResults->shadowStats"),
              std::string::npos);
    EXPECT_NE(rendererSource.find("directionalShadowOutput.IsCompatibleWith("),
              std::string::npos);
    EXPECT_NE(rendererSource.find(
                  "diagnostics.directionalShadowRequested\n"
                  "                ? m_shadowPassConfig.numCascades"),
              std::string::npos);
    EXPECT_EQ(rendererSource.find(
                  "directionalShadowRequestedCascadeCount =\n"
                  "            shadowStats.configuredCascadeCount"),
              std::string::npos);
    EXPECT_EQ(subsystemSource.find("GetLastDirectionalShadowFrameBindingResult"),
              std::string::npos);
    EXPECT_NE(subsystemSource.find("features.localLighting.pointLightAdmitted"),
              std::string::npos);
    EXPECT_NE(subsystemSource.find("features.directionalShadow.outputReady"),
              std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, SceneRendererWiresRayTracingSceneBuildBeforeRenderPasses)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const fs::path renderRoot = FindShaderDirectory().parent_path();
    const std::string ownerHeader = ReadTextFile(
        renderRoot / "Private" / "Renderer" / "RayTracingFrameOwner.h");
    const std::string ownerSource = ReadTextFile(
        renderRoot / "Private" / "Renderer" / "RayTracingFrameOwner.cpp");
    const std::string header = ReadTextFile(renderRoot / "Include" / "Render" / "Renderer" / "SceneRenderer.h");
    const std::string source = ReadTextFile(renderRoot / "Private" / "Renderer" / "SceneRenderer.cpp");
    const std::string compositionSource =
        ReadTextFile(renderRoot / "Private" / "Features" / "DefaultRenderPassBundle.cpp");

    EXPECT_NE(header.find("#include \"Render/RayTracing/RayTracingSceneManager.h\""), std::string::npos);
    EXPECT_NE(header.find("const RayTracingSceneManagerStats& GetRayTracingSceneStats() const;"), std::string::npos);
    EXPECT_NE(header.find("RHIAccelerationStructure* GetRayTracingTopLevelAS() const;"), std::string::npos);
    EXPECT_NE(header.find("void PrepareRayTracingScene();"), std::string::npos);
    EXPECT_NE(header.find("[[nodiscard]] RayTracingSceneRecordInput AddRayTracingSceneBuildPass();"),
              std::string::npos);
    EXPECT_NE(ownerHeader.find("std::unique_ptr<RayTracingSceneManager> m_rayTracingSceneManager;"), std::string::npos);

    EXPECT_NE(ownerSource.find("m_rayTracingSceneManager = std::make_unique<RayTracingSceneManager>();"), std::string::npos);
    EXPECT_NE(source.find("m_rayTracingFrameOwner->Initialize(m_renderContext->GetDevice());"), std::string::npos);
    EXPECT_NE(ownerSource.find("RayTracingSceneBuildPlan plan = BuildRayTracingSceneBuildPlan("),
              std::string::npos);
    EXPECT_NE(ownerSource.find("*resources,\n        options);"), std::string::npos);
    EXPECT_NE(ownerSource.find("m_rayTracingSceneManager->SetBLASCacheEvictionFrameThreshold("),
              std::string::npos);
    EXPECT_NE(ownerSource.find("m_rayTracingSceneManager->SetTrackedResourceBudget("), std::string::npos);
    EXPECT_NE(ownerSource.find("m_rayTracingSceneManager->Prepare(plan);"), std::string::npos);
    EXPECT_NE(ownerSource.find("\"RayTracingSceneBuild\""), std::string::npos);
    EXPECT_NE(ownerSource.find("RenderGraphPassType::RayTracing"), std::string::npos);
    EXPECT_NE(ownerSource.find("data.manager->RecordBuildCommands(\n"
                          "                    context.Commands(),\n"
                          "                    *data.recordingToken,\n"
                          "                    RayTracingSceneRecordingFlags::EnableBLASCompaction)"),
              std::string::npos);

    const auto renderStart = source.find("void SceneRenderer::Render()");
    ASSERT_NE(renderStart, std::string::npos);
    const auto prepareCall = source.find("PrepareRayTracingScene();", renderStart);
    const auto definitionCall = source.find(
        "m_renderGraph = std::make_unique<RenderGraph>();", renderStart);
    ASSERT_NE(prepareCall, std::string::npos);
    ASSERT_NE(definitionCall, std::string::npos);
    EXPECT_LT(prepareCall, definitionCall);

    const auto buildGraphStart = source.find("void SceneRenderer::BuildRenderGraph()");
    ASSERT_NE(buildGraphStart, std::string::npos);
    const auto rtBuildPassCall = source.find(
        "RayTracingSceneRecordInput rayTracingSceneRecordInput =\n"
        "        AddRayTracingSceneBuildPass();",
        buildGraphStart);
    const auto featurePassRegistration = source.find(
        "m_defaultRenderComposition->AddPasses(featureGraphBuilder, blackboard);",
        buildGraphStart);
    ASSERT_NE(rtBuildPassCall, std::string::npos);
    ASSERT_NE(featurePassRegistration, std::string::npos);
    EXPECT_LT(rtBuildPassCall, featurePassRegistration);

    const auto rayTracedShadowConstruction =
        compositionSource.find("auto rayTracedShadowPass = std::make_unique<RayTracedShadowPass>();");
    const auto rayTracedShadowSceneInjection = compositionSource.find(
        "rayTracedShadowPass->SetRayTracingScene(dependencies.rayTracingScene);",
        rayTracedShadowConstruction);
    const auto rayTracedShadowRegistration = compositionSource.find(
        "bundle->AddPass(std::move(rayTracedShadowPass), dependencies.device);",
        rayTracedShadowSceneInjection);
    ASSERT_NE(rayTracedShadowConstruction, std::string::npos);
    ASSERT_NE(rayTracedShadowSceneInjection, std::string::npos);
    ASSERT_NE(rayTracedShadowRegistration, std::string::npos);
    EXPECT_LT(rayTracedShadowConstruction, rayTracedShadowSceneInjection);
    EXPECT_LT(rayTracedShadowSceneInjection, rayTracedShadowRegistration);

    const auto rayTracedReflectionConstruction = compositionSource.find(
        "std::make_unique<RayTracedReflectionPass>();");
    const auto rayTracedReflectionSceneInjection = compositionSource.find(
        "rayTracedReflectionPass->SetRayTracingScene(",
        rayTracedReflectionConstruction);
    const auto rayTracedReflectionRegistration = compositionSource.find(
        "bundle->AddPass(std::move(rayTracedReflectionPass), dependencies.device);",
        rayTracedReflectionSceneInjection);
    ASSERT_NE(rayTracedReflectionConstruction, std::string::npos);
    ASSERT_NE(rayTracedReflectionSceneInjection, std::string::npos);
    ASSERT_NE(rayTracedReflectionRegistration, std::string::npos);
    EXPECT_LT(rayTracedReflectionConstruction, rayTracedReflectionSceneInjection);
    EXPECT_LT(rayTracedReflectionSceneInjection, rayTracedReflectionRegistration);

    EXPECT_NE(ownerSource.find("RHIBuffer* const topLevelASStorage ="),
              std::string::npos);
    EXPECT_NE(ownerSource.find("topLevelAS ? topLevelAS->GetStorageBuffer() : nullptr;"),
              std::string::npos);
    EXPECT_NE(ownerSource.find(
                  "const RHIBufferAccessSnapshot topLevelASStorageAccess =\n"
                  "        MakeRHIBufferAccessSnapshot(\n"
                  "            RHIResourceState::AccelerationStructureRead,\n"
                  "            RHIShaderStage::AllRayTracing);"),
              std::string::npos);
    EXPECT_NE(ownerSource.find(
                  "graph->ImportBuffer(\n"
                  "        RHIBufferRef(topLevelASStorage),\n"
                  "        topLevelASStorageAccess);"),
              std::string::npos);
    EXPECT_NE(ownerSource.find(
                  "graph->SetExportAccess(\n"
                  "        topLevelASStorageHandle,\n"
                  "        topLevelASStorageAccess.uniformAccess);"),
              std::string::npos);
    EXPECT_NE(ownerSource.find(
                  "data.topLevelASStorage = builder.Write(\n"
                  "                topLevelASStorageHandle,\n"
                  "                RHIResourceState::AccelerationStructureBuildWrite);"),
              std::string::npos);
    EXPECT_NE(ownerSource.find(
                  "result.topLevelASStorage = topLevelASStorageHandle;"),
              std::string::npos);
    EXPECT_NE(ownerSource.find(
                  "result.storageResourceId = topLevelASStorage->GetResourceInstanceId();"),
              std::string::npos);
    EXPECT_NE(source.find(
                  "RayTracingSceneRecordInput rayTracingSceneRecordInput =\n"
                  "        AddRayTracingSceneBuildPass();"),
              std::string::npos);

    const std::string shadowPassSource = ReadTextFile(
        renderRoot / "Private" / "Passes" / "RayTracedShadowPass.cpp");
    const std::string reflectionPassSource = ReadTextFile(
        renderRoot / "Private" / "Passes" / "RayTracedReflectionPass.cpp");
    const std::string recordContextHeader = ReadTextFile(
        renderRoot / "Include" / "Render" / "Passes" /
        "RenderPassRecordContext.h");
    EXPECT_NE(recordContextHeader.find("struct RayTracingSceneRecordInput"),
              std::string::npos);
    EXPECT_NE(recordContextHeader.find("RGBufferHandle topLevelASStorage{};"),
              std::string::npos);
    EXPECT_NE(recordContextHeader.find("RHIResourceInstanceId storageResourceId{};"),
              std::string::npos);
    EXPECT_NE(shadowPassSource.find(
                  "data->execution.rayTracingScene.topLevelASStorage,\n"
                  "                        RHIResourceState::AccelerationStructureRead,"),
              std::string::npos);
    EXPECT_NE(reflectionPassSource.find(
                  "data->execution.rayTracingScene.topLevelASStorage,\n"
                  "                        RHIResourceState::AccelerationStructureRead,"),
              std::string::npos);
}

TEST_F(PipelineCacheValidationFixture,
       SceneRendererShutdownReleasesDepthOwnershipBeforeRenderContext)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const fs::path renderRoot = FindShaderDirectory().parent_path();
    const std::string source =
        ReadTextFile(renderRoot / "Private" / "Renderer" / "SceneRenderer.cpp");
    const size_t shutdownStart =
        source.find("void SceneRenderer::Shutdown(bool deviceLost)");
    const size_t shutdownEnd = source.find("void SceneRenderer::RequestTemporalHistoryReset()",
                                           shutdownStart);
    ASSERT_NE(shutdownStart, std::string::npos);
    ASSERT_NE(shutdownEnd, std::string::npos);
    const std::string shutdown = source.substr(shutdownStart, shutdownEnd - shutdownStart);

    const size_t renderGraphReset = shutdown.find("m_renderGraph.reset();");
    const size_t clearDepthHandle = shutdown.find("m_depthGraphHandle = {};", renderGraphReset);
    const size_t invalidateDepthAccess = shutdown.find(
        "m_depthAccessSnapshot = MakeRHITextureAccessSnapshot(", clearDepthHandle);
    const size_t releaseDepthView = shutdown.find("m_depthTextureView.Reset();",
                                                  invalidateDepthAccess);
    const size_t releaseDepthTexture = shutdown.find("m_depthTexture.Reset();",
                                                     releaseDepthView);
    const size_t releaseRenderContext = shutdown.find("m_renderContext = nullptr;",
                                                      releaseDepthTexture);
    ASSERT_NE(renderGraphReset, std::string::npos);
    ASSERT_NE(clearDepthHandle, std::string::npos);
    ASSERT_NE(invalidateDepthAccess, std::string::npos);
    ASSERT_NE(releaseDepthView, std::string::npos);
    ASSERT_NE(releaseDepthTexture, std::string::npos);
    ASSERT_NE(releaseRenderContext, std::string::npos);
    EXPECT_LT(renderGraphReset, clearDepthHandle);
    EXPECT_LT(clearDepthHandle, invalidateDepthAccess);
    EXPECT_LT(invalidateDepthAccess, releaseDepthView);
    EXPECT_LT(releaseDepthView, releaseDepthTexture);
    EXPECT_LT(releaseDepthTexture, releaseRenderContext);
}

TEST_F(PipelineCacheValidationFixture, RayTracingSceneManagerInvalidatesFrameOutputsOnFallback)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const fs::path renderRoot = FindShaderDirectory().parent_path();
    const std::string managerHeader =
        ReadTextFile(renderRoot / "Include" / "Render" / "RayTracing" / "RayTracingSceneManager.h");
    const std::string managerSource =
        ReadTextFile(renderRoot / "Private" / "RayTracing" / "RayTracingSceneManager.cpp");

    EXPECT_NE(managerHeader.find("void InvalidateFrameOutputs();"), std::string::npos);
    EXPECT_NE(managerHeader.find("void SetTrackedResourceBudget(uint64 budgetBytes)"), std::string::npos);
    EXPECT_EQ(managerHeader.find("BLASScratchReleaseFrameDelay"), std::string::npos);
    EXPECT_NE(managerHeader.find("void RetireOwnerSnapshots(const GPUCompletionToken& completion"),
              std::string::npos);
    EXPECT_NE(managerHeader.find("size_t resourceBudgetEvictedBLASCount = 0;"), std::string::npos);
    EXPECT_NE(managerHeader.find("size_t releasedBLASScratchCount = 0;"), std::string::npos);
    EXPECT_NE(managerHeader.find("size_t pendingBLASScratchReleaseCount = 0;"), std::string::npos);
    EXPECT_NE(managerHeader.find("bool resourceBudgetEvictionAttempted = false;"), std::string::npos);
    EXPECT_NE(managerHeader.find("bool resourceBudgetExceeded = false;"), std::string::npos);
    EXPECT_NE(managerHeader.find("bool resourceByteAccountingOverflowed = false;"), std::string::npos);
    EXPECT_NE(managerHeader.find("uint64 trackedResourceBudget = 0;"), std::string::npos);
    EXPECT_NE(managerSource.find("void RayTracingSceneManager::EvictUnusedBLASForResourceBudget"),
              std::string::npos);
    EXPECT_NE(managerSource.find("void RayTracingSceneManager::ReleaseRetiredBLASScratchBuffers()"),
              std::string::npos);
    EXPECT_NE(managerSource.find("ReleaseRetiredBLASScratchBuffers();"), std::string::npos);
    EXPECT_NE(managerSource.find("entry->scratchReleasePending = true;"), std::string::npos);
    EXPECT_NE(managerSource.find("QueueRenderOwnerRetirement("), std::string::npos);
    EXPECT_NE(managerSource.find("m_stats.releasedBLASScratchBytes = AddSaturatingUint64("),
              std::string::npos);
    EXPECT_EQ(managerSource.find("m_stats.releasedBLASScratchBytes +="), std::string::npos);
    EXPECT_NE(managerSource.find("m_stats.resourceBudgetEvictionAttempted = true;"), std::string::npos);
    EXPECT_NE(managerSource.find("++m_stats.resourceBudgetEvictedBLASCount;"), std::string::npos);
    EXPECT_NE(managerSource.find("isRequestedThisFrame(it->key)"), std::string::npos);
    EXPECT_NE(managerSource.find("m_stats.resourceBudgetExceeded ="), std::string::npos);
    EXPECT_NE(managerSource.find("if (!m_stats.resourceBudgetExceeded)"), std::string::npos);
    EXPECT_NE(managerSource.find("while (m_stats.resourceBudgetExceeded)"), std::string::npos);
    EXPECT_EQ(managerSource.find("while (m_stats.totalTrackedResourceBytes > m_trackedResourceBudget)"),
              std::string::npos);

    const auto prepareStart = managerSource.find("bool RayTracingSceneManager::Prepare");
    ASSERT_NE(prepareStart, std::string::npos);
    const auto firstBudgetEviction =
        managerSource.find("EvictUnusedBLASForResourceBudget(plan.blasBuilds);", prepareStart);
    ASSERT_NE(firstBudgetEviction, std::string::npos);
    const auto blasCreation = managerSource.find("GetOrCreateBLAS(build)", firstBudgetEviction);
    ASSERT_NE(blasCreation, std::string::npos);
    const auto postCreateBudgetEviction =
        managerSource.find("EvictUnusedBLASForResourceBudget(plan.blasBuilds);", blasCreation);
    ASSERT_NE(postCreateBudgetEviction, std::string::npos);
    const auto collectFrameBLASLambda =
        managerSource.find("auto collectFrameBLAS = [this, &plan]", postCreateBudgetEviction);
    ASSERT_NE(collectFrameBLASLambda, std::string::npos);
    const auto frameBLASCollection =
        managerSource.find("m_frameBLAS.reserve(plan.blasBuilds.size());", collectFrameBLASLambda);
    ASSERT_NE(frameBLASCollection, std::string::npos);
    EXPECT_LT(firstBudgetEviction, blasCreation);
    EXPECT_LT(blasCreation, postCreateBudgetEviction);
    EXPECT_LT(postCreateBudgetEviction, collectFrameBLASLambda);
    EXPECT_LT(collectFrameBLASLambda, frameBLASCollection);

    const auto finalResourceStats = managerSource.find("UpdateResourceStats();", frameBLASCollection);
    ASSERT_NE(finalResourceStats, std::string::npos);
    const auto finalBudgetEviction =
        managerSource.find("EvictUnusedBLASForResourceBudget(plan.blasBuilds);", finalResourceStats);
    ASSERT_NE(finalBudgetEviction, std::string::npos);
    const auto finalFrameBLASRefresh = managerSource.find("if (!collectFrameBLAS(nullptr))", finalBudgetEviction);
    ASSERT_NE(finalFrameBLASRefresh, std::string::npos);
    const auto finalPendingBuildCountRefresh =
        managerSource.find("m_stats.pendingBLASBuildCount = m_pendingBLASBuilds.size();", finalFrameBLASRefresh);
    ASSERT_NE(finalPendingBuildCountRefresh, std::string::npos);
    EXPECT_LT(finalResourceStats, finalBudgetEviction);
    EXPECT_LT(finalBudgetEviction, finalFrameBLASRefresh);
    EXPECT_LT(finalFrameBLASRefresh, finalPendingBuildCountRefresh);
    const auto budgetEvictionStart =
        managerSource.find("void RayTracingSceneManager::EvictUnusedBLASForResourceBudget");
    ASSERT_NE(budgetEvictionStart, std::string::npos);
    const auto noEvictionCandidateBreak =
        managerSource.find("if (evictionCandidate == m_blasCache.end())", budgetEvictionStart);
    ASSERT_NE(noEvictionCandidateBreak, std::string::npos);
    const auto evictionAttemptMarker =
        managerSource.find("m_stats.resourceBudgetEvictionAttempted = true;", budgetEvictionStart);
    ASSERT_NE(evictionAttemptMarker, std::string::npos);
    const auto eraseEvictionCandidate =
        managerSource.find("m_blasCache.erase(evictionCandidate);", budgetEvictionStart);
    ASSERT_NE(eraseEvictionCandidate, std::string::npos);
    EXPECT_LT(noEvictionCandidateBreak, evictionAttemptMarker);
    EXPECT_LT(evictionAttemptMarker, eraseEvictionCandidate);
    EXPECT_NE(managerSource.find("#include <limits>"), std::string::npos);
    EXPECT_NE(managerSource.find("bool TryMultiplyUint64"), std::string::npos);
    EXPECT_NE(managerSource.find("bool TryAlignUpUint64"), std::string::npos);
    EXPECT_NE(managerSource.find("uint64 AddSaturatingUint64"), std::string::npos);
    EXPECT_NE(managerSource.find("std::numeric_limits<uint64>::max()"), std::string::npos);
    EXPECT_NE(managerSource.find("TryMultiplyUint64(static_cast<uint64>(records.size()), sizeof(RHIRayTracingInstanceRecord), dataSize)"),
              std::string::npos);
    EXPECT_NE(managerSource.find("TryAlignUpUint64(dataSize, RVX_RAY_TRACING_INSTANCE_BUFFER_ALIGNMENT, requiredSize)"),
              std::string::npos);
    EXPECT_NE(managerSource.find("TryMultiplyUint64(static_cast<uint64>(records.size()), sizeof(RayTracingInstanceMaterialMetadata), dataSize)"),
              std::string::npos);
    EXPECT_NE(managerSource.find("TryMultiplyUint64(static_cast<uint64>(records.size()), sizeof(RayTracingInstanceAlphaMetadata), dataSize)"),
              std::string::npos);
    EXPECT_NE(managerSource.find("bool trackedResourceByteAccountingOverflowed = false;"),
              std::string::npos);
    EXPECT_NE(managerSource.find("m_stats.resourceByteAccountingOverflowed =\n"
                                 "        m_stats.resourceByteAccountingOverflowed || trackedResourceByteAccountingOverflowed;"),
              std::string::npos);
    EXPECT_NE(managerSource.find("trackedResourceByteAccountingOverflowed ||"), std::string::npos);
    EXPECT_EQ(managerSource.find("(m_stats.resourceByteAccountingOverflowed ||\n"
                                 "         m_stats.totalTrackedResourceBytes > m_trackedResourceBudget)"),
              std::string::npos);
    EXPECT_NE(managerSource.find("cachedBLASAccelerationStructureBytes = AddSaturatingUint64"),
              std::string::npos);
    EXPECT_NE(managerSource.find("uint64 totalBLASResourceBytes = 0;"), std::string::npos);
    EXPECT_NE(managerSource.find("totalBLASResourceBytes = AddSaturatingUint64"),
              std::string::npos);
    EXPECT_EQ(managerSource.find("return accelerationStructureBytes + scratchBytes;"),
              std::string::npos);
    EXPECT_NE(managerSource.find("totalTrackedResourceBytes = AddSaturatingUint64"), std::string::npos);
    EXPECT_EQ(managerSource.find("records.size() * sizeof("), std::string::npos);
    EXPECT_EQ(managerSource.find("AlignUp(dataSize"), std::string::npos);
    EXPECT_EQ(managerSource.find("cachedBLASAccelerationStructureBytes +="), std::string::npos);
    EXPECT_EQ(managerSource.find("cachedBLASScratchBytes +="), std::string::npos);
    EXPECT_EQ(managerSource.find("m_stats.cachedBLASAccelerationStructureBytes +"), std::string::npos);

    const auto invalidateStart =
        managerSource.find("void RayTracingSceneManager::InvalidateFrameOutputs()");
    ASSERT_NE(invalidateStart, std::string::npos);
    const auto fallbackStart =
        managerSource.find("void RayTracingSceneManager::SetFallback", invalidateStart);
    ASSERT_NE(fallbackStart, std::string::npos);
    const std::string invalidateBody = managerSource.substr(invalidateStart, fallbackStart - invalidateStart);

    EXPECT_NE(invalidateBody.find("m_frameBLAS.clear();"), std::string::npos);
    EXPECT_NE(invalidateBody.find("m_pendingBLASBuilds.clear();"), std::string::npos);
    EXPECT_NE(invalidateBody.find("m_instanceRecords.clear();"), std::string::npos);
    EXPECT_NE(invalidateBody.find("m_instanceMaterialMetadataRecords.clear();"), std::string::npos);
    EXPECT_NE(invalidateBody.find("m_instanceMaterialTextureIds.clear();"), std::string::npos);
    EXPECT_NE(invalidateBody.find("m_instanceAlphaMetadataRecords.clear();"), std::string::npos);
    EXPECT_NE(invalidateBody.find("m_instanceAlphaTextureIds.clear();"), std::string::npos);
    EXPECT_NE(invalidateBody.find("m_instanceBuffer, m_pendingOwnerRetirements"), std::string::npos);
    EXPECT_NE(invalidateBody.find("m_instanceBufferSize = 0;"), std::string::npos);
    EXPECT_NE(invalidateBody.find("m_instanceMaterialMetadataBuffer, m_pendingOwnerRetirements"), std::string::npos);
    EXPECT_NE(invalidateBody.find("m_instanceMaterialMetadataBufferSize = 0;"), std::string::npos);
    EXPECT_NE(invalidateBody.find("m_instanceAlphaMetadataBuffer, m_pendingOwnerRetirements"), std::string::npos);
    EXPECT_NE(invalidateBody.find("m_instanceAlphaMetadataBufferSize = 0;"), std::string::npos);
    EXPECT_NE(invalidateBody.find("m_topLevelAS, m_pendingOwnerRetirements"), std::string::npos);
    EXPECT_NE(invalidateBody.find("m_topLevelSizes = {};"), std::string::npos);
    EXPECT_NE(invalidateBody.find("m_topLevelScratchBuffer, m_pendingOwnerRetirements"), std::string::npos);
    EXPECT_NE(invalidateBody.find("m_topLevelBuildDesc = {};"), std::string::npos);
    EXPECT_EQ(invalidateBody.find("m_blasCache.clear();"), std::string::npos);

    const auto fallbackInvalidate = managerSource.find("InvalidateFrameOutputs();", fallbackStart);
    const auto fallbackPreparedFalse = managerSource.find("m_stats.prepared = false;", fallbackStart);
    ASSERT_NE(fallbackInvalidate, std::string::npos);
    ASSERT_NE(fallbackPreparedFalse, std::string::npos);
    EXPECT_LT(fallbackInvalidate, fallbackPreparedFalse);
    EXPECT_NE(managerSource.find("m_stats.hasTopLevelAS = false;", fallbackStart), std::string::npos);
    EXPECT_NE(managerSource.find("m_stats.hasInstanceBuffer = false;", fallbackStart), std::string::npos);
    EXPECT_NE(managerSource.find("m_stats.hasMaterialMetadataBuffer = false;", fallbackStart), std::string::npos);
    EXPECT_NE(managerSource.find("m_stats.hasAlphaMetadataBuffer = false;", fallbackStart), std::string::npos);
    EXPECT_NE(managerSource.find("m_stats.pendingBLASBuildCount = 0;", fallbackStart), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, RayTracingSceneManagerRetriesIncompleteBLASCacheEntries)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const fs::path renderRoot = FindShaderDirectory().parent_path();
    const std::string managerSource =
        ReadTextFile(renderRoot / "Private" / "RayTracing" / "RayTracingSceneManager.cpp");

    const auto getOrCreateStart =
        managerSource.find("RayTracingSceneManager::BLASCacheEntry* RayTracingSceneManager::GetOrCreateBLAS(");
    ASSERT_NE(getOrCreateStart, std::string::npos);
    const auto scratchStart = managerSource.find("bool RayTracingSceneManager::EnsureScratchBuffer", getOrCreateStart);
    ASSERT_NE(scratchStart, std::string::npos);
    const std::string getOrCreateBody = managerSource.substr(getOrCreateStart, scratchStart - getOrCreateStart);

    EXPECT_NE(getOrCreateBody.find("const bool sizesMissing = !entry->sizes.IsValid();"), std::string::npos);
    EXPECT_NE(getOrCreateBody.find("const bool accelerationStructureMissing ="), std::string::npos);
    EXPECT_NE(getOrCreateBody.find("const bool buildRequired ="), std::string::npos);
    EXPECT_NE(getOrCreateBody.find("entry->needsBuild"), std::string::npos);
    EXPECT_NE(getOrCreateBody.find("if (buildRequired)"), std::string::npos);
    EXPECT_NE(getOrCreateBody.find("EnsureScratchBuffer(entry->scratchBuffer"), std::string::npos);
    EXPECT_NE(getOrCreateBody.find("entry->scratchReleasePending = false;"), std::string::npos);
    EXPECT_EQ(getOrCreateBody.find("!entry->scratchBuffer ||"), std::string::npos);

    const auto buildRequiredCheck = getOrCreateBody.find("const bool buildRequired =");
    const auto createBranch = getOrCreateBody.find("if (buildRequired)");
    const auto dirtyMark = getOrCreateBody.find("entry->needsBuild = true;");
    const auto scratchEnsure = getOrCreateBody.find("EnsureScratchBuffer(entry->scratchBuffer");
    const auto reusedBranch = getOrCreateBody.find("++m_stats.reusedBLASCount;");
    ASSERT_NE(buildRequiredCheck, std::string::npos);
    ASSERT_NE(createBranch, std::string::npos);
    ASSERT_NE(dirtyMark, std::string::npos);
    ASSERT_NE(scratchEnsure, std::string::npos);
    ASSERT_NE(reusedBranch, std::string::npos);
    EXPECT_LT(buildRequiredCheck, createBranch);
    EXPECT_LT(createBranch, dirtyMark);
    EXPECT_LT(dirtyMark, scratchEnsure);
    EXPECT_LT(scratchEnsure, reusedBranch);
}

TEST_F(PipelineCacheValidationFixture, RayTracingValidationRejectsNonFiniteTLASInstanceTransforms)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const fs::path rhiRoot = RepositoryRootFromShaderDirectory(FindShaderDirectory()) /
                             "Source" / "Runtime" / "RHI";
    const std::string rhiHeader = ReadTextFile(rhiRoot / "Include" / "RHI" / "RHIRayTracing.h");
    const std::string descriptorHeader = ReadTextFile(rhiRoot / "Include" / "RHI" / "RHIDescriptor.h");

    EXPECT_NE(descriptorHeader.find("#include \"RHI/RHIRayTracing.h\""), std::string::npos);
    EXPECT_NE(descriptorHeader.find("binding.accelerationStructure->GetType() != RHIAccelerationStructureType::TopLevel"),
              std::string::npos);
    EXPECT_NE(descriptorHeader.find("descriptor acceleration structure binding requires a top-level acceleration structure"),
              std::string::npos);
    EXPECT_NE(descriptorHeader.find("binding.accelerationStructure->GetGPUVirtualAddress() == 0"),
              std::string::npos);
    EXPECT_NE(descriptorHeader.find("descriptor acceleration structure binding requires a non-zero GPU address"),
              std::string::npos);

    EXPECT_NE(rhiHeader.find("#include <cmath>"), std::string::npos);
    EXPECT_NE(rhiHeader.find("inline bool IsRHIRayTracingInstanceTransformFinite"), std::string::npos);
    EXPECT_NE(rhiHeader.find("ValidateRHIAccelerationStructureDesc"), std::string::npos);
    EXPECT_NE(rhiHeader.find("AreRHIRayTracingGeometryFlagsValid"), std::string::npos);
    EXPECT_NE(rhiHeader.find("AreRHIAccelerationStructureBuildFlagsValid"), std::string::npos);
    EXPECT_NE(rhiHeader.find("AreRHIRayTracingInstanceFlagsValid"), std::string::npos);
    EXPECT_NE(rhiHeader.find("ray tracing geometry flags contain unknown bits"), std::string::npos);
    EXPECT_NE(rhiHeader.find("ray tracing geometry type is invalid"), std::string::npos);
    EXPECT_NE(rhiHeader.find("BLAS build flags contain unknown bits"), std::string::npos);
    EXPECT_NE(rhiHeader.find("TLAS build flags contain unknown bits"), std::string::npos);
    EXPECT_NE(rhiHeader.find("TLAS instance flags contain unknown bits"), std::string::npos);
    EXPECT_NE(rhiHeader.find("TLAS build desc must use either an instance buffer or CPU instances, not both"),
              std::string::npos);
    EXPECT_NE(rhiHeader.find("desc.instanceBuffer && !desc.instances.empty()"), std::string::npos);
    EXPECT_NE(rhiHeader.find("TryMultiplyRHIRayTracingCount"), std::string::npos);
    EXPECT_NE(rhiHeader.find("TryGetRHIRayTracingDispatchRayCount"), std::string::npos);
    EXPECT_NE(rhiHeader.find("DispatchRays ray count exceeds 64-bit range"), std::string::npos);
    EXPECT_NE(rhiHeader.find("GetRayTracingPipeline() const = 0"), std::string::npos);
    EXPECT_NE(rhiHeader.find("boundRayTracingPipeline = nullptr"), std::string::npos);
    EXPECT_NE(rhiHeader.find("DispatchRays shader table must match the bound ray tracing pipeline"),
              std::string::npos);
    EXPECT_NE(rhiHeader.find("acceleration structure type is invalid"), std::string::npos);
    EXPECT_NE(rhiHeader.find("acceleration structure size must be non-zero"), std::string::npos);
    EXPECT_NE(rhiHeader.find("RVX_RAY_TRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT = 256"),
              std::string::npos);
    EXPECT_NE(rhiHeader.find("IsRHIRayTracingAccelerationStructureSizeAligned"), std::string::npos);
    EXPECT_NE(rhiHeader.find("IsRHIRayTracingAccelerationStructureSizeAligned(accelerationStructureSize)"),
              std::string::npos);
    EXPECT_NE(rhiHeader.find("HasValidUpdateScratchSize()"), std::string::npos);
    EXPECT_NE(rhiHeader.find("IsRHIRayTracingAccelerationStructureSizeAligned(desc.size)"),
              std::string::npos);
    EXPECT_NE(rhiHeader.find("acceleration structure size must be 256-byte aligned"), std::string::npos);
    EXPECT_NE(rhiHeader.find("!std::isfinite(value)"), std::string::npos);
    EXPECT_NE(rhiHeader.find("inline bool HasRHIRayTracingASInputUsage"), std::string::npos);
    EXPECT_NE(rhiHeader.find("inline bool IsRHIRayTracingBufferRangeValid"), std::string::npos);
    EXPECT_NE(rhiHeader.find("inline bool TryGetRHIRayTracingStridedRangeSize"), std::string::npos);
    EXPECT_NE(rhiHeader.find("inline constexpr uint32 RVX_RAY_TRACING_MAX_ATTRIBUTE_SIZE = 32;"),
              std::string::npos);
    EXPECT_NE(rhiHeader.find("ray tracing pipeline max attribute size exceeds the native 32-byte limit"),
              std::string::npos);
    EXPECT_NE(rhiHeader.find("general shader group cannot include hit shaders"), std::string::npos);
    EXPECT_NE(rhiHeader.find("triangle hit group cannot include general or intersection shaders"),
              std::string::npos);
    EXPECT_NE(rhiHeader.find("procedural hit group cannot include a general shader"), std::string::npos);
    EXPECT_NE(rhiHeader.find("procedural hit group any-hit shader has the wrong stage"), std::string::npos);
    EXPECT_NE(rhiHeader.find("ray tracing pipeline shader group has an invalid type"), std::string::npos);
    EXPECT_NE(rhiHeader.find("ray tracing pipeline requires a ray-generation shader group"),
              std::string::npos);
    EXPECT_NE(rhiHeader.find("hasRayGenerationGroup"), std::string::npos);
    EXPECT_NE(rhiHeader.find("group.type == RHIRayTracingShaderGroupType::ProceduralHitGroup"),
              std::string::npos);
    EXPECT_NE(rhiHeader.find("#include <unordered_set>"), std::string::npos);
    EXPECT_NE(rhiHeader.find("MakeRHIRayTracingDefaultGeneralExportName"), std::string::npos);
    EXPECT_NE(rhiHeader.find("MakeRHIRayTracingDefaultHitGroupExportName"), std::string::npos);
    EXPECT_NE(rhiHeader.find("AddRHIRayTracingStateObjectExport"), std::string::npos);
    EXPECT_NE(rhiHeader.find("std::unordered_set<std::string> stateObjectExports"), std::string::npos);
    EXPECT_NE(rhiHeader.find("ray tracing pipeline shader group export name cannot be empty"),
              std::string::npos);
    EXPECT_NE(rhiHeader.find("ray tracing pipeline shader exports must be unique"), std::string::npos);
    EXPECT_NE(rhiHeader.find("groupExportName + \"_ClosestHit\""), std::string::npos);
    EXPECT_NE(rhiHeader.find("groupExportName + \"_AnyHit\""), std::string::npos);
    EXPECT_NE(rhiHeader.find("groupExportName + \"_Intersection\""), std::string::npos);
    EXPECT_NE(rhiHeader.find("HasRHIRayTracingASInputUsage(*desc.instanceBuffer)"), std::string::npos);
    EXPECT_NE(rhiHeader.find("desc.instanceBuffer->GetSize()"), std::string::npos);
    EXPECT_NE(rhiHeader.find("TLAS instance buffer requires AccelerationStructureInput and DeviceAddress usage"),
              std::string::npos);
    EXPECT_NE(rhiHeader.find("TLAS instance buffer range exceeds buffer size"), std::string::npos);
    EXPECT_NE(rhiHeader.find("triangle geometry vertex buffer requires AccelerationStructureInput and DeviceAddress usage"),
              std::string::npos);
    EXPECT_NE(rhiHeader.find("indexed triangle geometry index buffer requires AccelerationStructureInput and DeviceAddress usage"),
              std::string::npos);
    EXPECT_NE(rhiHeader.find("AABB geometry buffer requires AccelerationStructureInput and DeviceAddress usage"),
              std::string::npos);
    EXPECT_NE(rhiHeader.find("triangle geometry vertex range exceeds vertex buffer size"), std::string::npos);
    EXPECT_NE(rhiHeader.find("indexed triangle geometry range exceeds index buffer size"), std::string::npos);
    EXPECT_NE(rhiHeader.find("AABB geometry range exceeds AABB buffer size"), std::string::npos);
    EXPECT_NE(rhiHeader.find("instance.bottomLevel->GetType() != RHIAccelerationStructureType::BottomLevel"),
              std::string::npos);
    EXPECT_NE(rhiHeader.find("instance.bottomLevel->GetGPUVirtualAddress() == 0"),
              std::string::npos);
    EXPECT_NE(rhiHeader.find("TLAS instance requires a bottom-level acceleration structure"),
              std::string::npos);
    EXPECT_NE(rhiHeader.find("TLAS instance requires a non-zero BLAS GPU address"),
              std::string::npos);
    EXPECT_NE(rhiHeader.find("TLAS instance transform must contain only finite values"),
              std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, RayTracingSceneBuildPlanSkipsZeroInstanceMasksBeforeBLASWork)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const fs::path renderRoot = FindShaderDirectory().parent_path();
    const std::string sceneHeader =
        ReadTextFile(renderRoot / "Include" / "Render" / "RayTracing" / "RayTracingScene.h");
    const std::string sceneSource =
        ReadTextFile(renderRoot / "Private" / "RayTracing" / "RayTracingScene.cpp");

    EXPECT_NE(sceneHeader.find("InstanceMaskZero"), std::string::npos);
    EXPECT_NE(sceneSource.find("const uint32 instanceMask = ResolveRayTracingInstanceMask"),
              std::string::npos);
    EXPECT_NE(sceneSource.find("if (instanceMask == 0)"), std::string::npos);
    EXPECT_NE(sceneSource.find("RayTracingSceneSkipReason::InstanceMaskZero"), std::string::npos);
    EXPECT_NE(sceneHeader.find("InvalidTransform"), std::string::npos);
    EXPECT_NE(sceneSource.find("bool IsFiniteTransform(const Mat4& matrix)"), std::string::npos);
    EXPECT_NE(sceneSource.find("if (!IsFiniteTransform(object.worldMatrix))"), std::string::npos);
    EXPECT_NE(sceneSource.find("RayTracingSceneSkipReason::InvalidTransform"), std::string::npos);
    EXPECT_NE(sceneSource.find("instance.desc.instanceMask = instanceMask;"), std::string::npos);
    EXPECT_EQ(sceneSource.find("instance.desc.instanceMask = ResolveRayTracingInstanceMask"),
              std::string::npos);

    const auto maskFilter = sceneSource.find("if (instanceMask == 0)");
    const auto transformFilter = sceneSource.find("if (!IsFiniteTransform(object.worldMatrix))", maskFilter);
    const auto blasKey = sceneSource.find("RayTracingBLASKey key;", maskFilter);
    ASSERT_NE(maskFilter, std::string::npos);
    ASSERT_NE(transformFilter, std::string::npos);
    ASSERT_NE(blasKey, std::string::npos);
    EXPECT_LT(maskFilter, transformFilter);
    EXPECT_LT(transformFilter, blasKey);
}

TEST_F(PipelineCacheValidationFixture, RayTracingSceneBuildPassTransitionsScratchBuffersAsUAV)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const fs::path renderRoot = FindShaderDirectory().parent_path();
    const std::string managerHeader =
        ReadTextFile(renderRoot / "Include" / "Render" / "RayTracing" / "RayTracingSceneManager.h");
    const std::string managerSource =
        ReadTextFile(renderRoot / "Private" / "RayTracing" / "RayTracingSceneManager.cpp");
    const std::string ownerSource =
        ReadTextFile(renderRoot / "Private" / "Renderer" / "RayTracingFrameOwner.cpp");

    EXPECT_NE(managerHeader.find("void GatherPendingBuildScratchBuffers(std::vector<RHIBuffer*>& outScratchBuffers) const;"),
              std::string::npos);
    EXPECT_NE(managerSource.find("void RayTracingSceneManager::GatherPendingBuildScratchBuffers"),
              std::string::npos);
    EXPECT_NE(managerSource.find("outScratchBuffers.push_back(scratchBuffer);"), std::string::npos);
    EXPECT_NE(ownerSource.find("GatherPendingBuildScratchBuffers(blasScratchBuffers);"),
              std::string::npos);
    EXPECT_NE(ownerSource.find("SetExportState(scratchBufferHandle, RHIResourceState::Common)"),
              std::string::npos);
    EXPECT_NE(ownerSource.find(
                  "ImportBuffer(RHIBufferRef(instanceBuffer), RHIResourceState::ShaderResource)"),
              std::string::npos);
    EXPECT_NE(ownerSource.find("SetExportState(instanceHandle, RHIResourceState::ShaderResource)"),
              std::string::npos);
    EXPECT_NE(ownerSource.find("SetExportState(scratchHandle, RHIResourceState::Common)"),
              std::string::npos);
    EXPECT_NE(ownerSource.find("builder.Write(handle, RHIResourceState::UnorderedAccess)"),
              std::string::npos);
    EXPECT_NE(ownerSource.find("builder.Write(scratchHandle, RHIResourceState::UnorderedAccess)"),
              std::string::npos);
    EXPECT_EQ(ownerSource.find("builder.Write(scratchHandle, RHIResourceState::AccelerationStructureBuildWrite)"),
              std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, SceneRendererWiresRayTracedShadowPassAfterRasterShadow)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const fs::path renderRoot = FindShaderDirectory().parent_path();
    const std::string header = ReadTextFile(renderRoot / "Include" / "Render" / "Renderer" / "SceneRenderer.h");
    const std::string rayTracingOwnerHeader = ReadTextFile(
        renderRoot / "Private" / "Renderer" / "RayTracingFrameOwner.h");
    const std::string rayTracingOwnerSource = ReadTextFile(
        renderRoot / "Private" / "Renderer" / "RayTracingFrameOwner.cpp");
    const std::string typesHeader = ReadTextFile(
        renderRoot / "Include" / "Render" / "Renderer" / "SceneRendererTypes.h");
    const std::string sceneRendererSource =
        ReadTextFile(renderRoot / "Private" / "Renderer" / "SceneRenderer.cpp");
    const std::string defaultForwardCompositionSource =
        ReadTextFile(renderRoot / "Private" / "Features" /
                     "DefaultForwardComposition.cpp");
    const std::string renderCompositionHeader =
        ReadTextFile(renderRoot / "Private" / "Features" /
                     "DefaultRenderComposition.h");
    const std::string passBundleHeader =
        ReadTextFile(renderRoot / "Private" / "Features" /
                     "DefaultRenderPassBundle.h");
    const std::string passBundleSource =
        ReadTextFile(renderRoot / "Private" / "Features" /
                     "DefaultRenderPassBundle.cpp");
    const std::string source =
        sceneRendererSource + "\n" + defaultForwardCompositionSource +
        "\n" + passBundleSource;

    EXPECT_NE(header.find("#include \"Render/Passes/RayTracedShadowPass.h\""), std::string::npos);
    EXPECT_NE(header.find("#include \"Render/Passes/CameraVelocityPass.h\""), std::string::npos);
    EXPECT_NE(header.find("#include \"Render/Passes/RayTracedReflectionCompositePass.h\""), std::string::npos);
    EXPECT_NE(header.find("#include \"Render/Passes/RayTracedReflectionDenoisePass.h\""), std::string::npos);
    EXPECT_NE(header.find("#include \"Render/Passes/RayTracedReflectionPass.h\""), std::string::npos);
    EXPECT_NE(header.find("const RayTracedShadowPassStats& GetRayTracedShadowStats() const;"), std::string::npos);
    EXPECT_NE(header.find("const CameraVelocityPassStats& GetCameraVelocityStats() const;"), std::string::npos);
    EXPECT_NE(header.find("const RayTracedReflectionPassStats& GetRayTracedReflectionStats() const;"),
              std::string::npos);
    EXPECT_NE(header.find("const RayTracedReflectionDenoisePassStats& GetRayTracedReflectionDenoiseStats() const;"),
              std::string::npos);
    EXPECT_NE(header.find("const RayTracedReflectionCompositePassStats& GetRayTracedReflectionCompositeStats() const;"),
              std::string::npos);
    EXPECT_NE(typesHeader.find("struct SceneRayTracingBudgetSettings"), std::string::npos);
    EXPECT_NE(typesHeader.find("struct SceneRayTracingFrameStats"), std::string::npos);
    EXPECT_NE(header.find("SceneRayTracingFrameStats GetRayTracingFrameStats() const;"), std::string::npos);
    EXPECT_NE(header.find("void ApplyRayTracingBudgetSettings(const SceneRayTracingBudgetSettings& settings);"),
              std::string::npos);
    EXPECT_NE(header.find("const SceneRayTracingBudgetSettings& GetRayTracingBudgetSettings() const"),
              std::string::npos);
    EXPECT_NE(typesHeader.find("bool shadowGpuTimingSupported = false;"), std::string::npos);
    EXPECT_NE(typesHeader.find("bool shadowGpuTimingQueriesRecorded = false;"), std::string::npos);
    EXPECT_NE(typesHeader.find("bool shadowGpuTimingResolveRecorded = false;"), std::string::npos);
    EXPECT_NE(typesHeader.find("bool shadowGpuTimingReadbackBufferAvailable = false;"), std::string::npos);
    EXPECT_NE(typesHeader.find("bool shadowGpuTimingResultAvailable = false;"), std::string::npos);
    EXPECT_NE(typesHeader.find("bool reflectionGpuTimingSupported = false;"), std::string::npos);
    EXPECT_NE(typesHeader.find("bool reflectionGpuTimingQueriesRecorded = false;"), std::string::npos);
    EXPECT_NE(typesHeader.find("bool reflectionGpuTimingResolveRecorded = false;"), std::string::npos);
    EXPECT_NE(typesHeader.find("bool reflectionGpuTimingReadbackBufferAvailable = false;"), std::string::npos);
    EXPECT_NE(typesHeader.find("bool reflectionGpuTimingResultAvailable = false;"), std::string::npos);
    EXPECT_NE(typesHeader.find("uint64 shadowGpuTimestampFrequency = 0;"), std::string::npos);
    EXPECT_NE(typesHeader.find("uint64 reflectionGpuTimestampFrequency = 0;"), std::string::npos);
    EXPECT_NE(typesHeader.find("uint64 shadowGpuTimingReadbackBytes = 0;"), std::string::npos);
    EXPECT_NE(typesHeader.find("uint64 reflectionGpuTimingReadbackBytes = 0;"), std::string::npos);
    EXPECT_NE(typesHeader.find("uint64 shadowGpuTimingElapsedTicks = 0;"), std::string::npos);
    EXPECT_NE(typesHeader.find("uint64 reflectionGpuTimingElapsedTicks = 0;"), std::string::npos);
    EXPECT_NE(typesHeader.find("float shadowGpuTimingElapsedMs = 0.0f;"), std::string::npos);
    EXPECT_NE(typesHeader.find("float reflectionGpuTimingElapsedMs = 0.0f;"), std::string::npos);
    EXPECT_NE(typesHeader.find("float totalMeasuredRayTracingGpuMs = 0.0f;"), std::string::npos);
    EXPECT_NE(typesHeader.find("float gpuTimeBudget = 0.0f;"), std::string::npos);
    EXPECT_NE(typesHeader.find("float shadowGpuTimeBudget = 0.0f;"), std::string::npos);
    EXPECT_NE(typesHeader.find("float reflectionGpuTimeBudget = 0.0f;"), std::string::npos);
    EXPECT_NE(typesHeader.find("float measuredGpuTimeForBudgetMs = 0.0f;"), std::string::npos);
    EXPECT_NE(typesHeader.find("float measuredShadowGpuTimeForBudgetMs = 0.0f;"), std::string::npos);
    EXPECT_NE(typesHeader.find("float measuredReflectionGpuTimeForBudgetMs = 0.0f;"), std::string::npos);
    EXPECT_NE(typesHeader.find("float gpuTimeBudgetQualityScale = 1.0f;"), std::string::npos);
    EXPECT_NE(typesHeader.find("float shadowGpuTimeBudgetQualityScale = 1.0f;"), std::string::npos);
    EXPECT_NE(typesHeader.find("float reflectionGpuTimeBudgetQualityScale = 1.0f;"), std::string::npos);
    EXPECT_NE(typesHeader.find("float gpuTimingRecoveryRate = 0.05f;"), std::string::npos);
    EXPECT_NE(typesHeader.find("uint32 gpuTimeBudgetOverBudgetFrameCount = 0;"), std::string::npos);
    EXPECT_NE(typesHeader.find("uint32 gpuTimeBudgetUnderBudgetFrameCount = 0;"), std::string::npos);
    EXPECT_NE(typesHeader.find("uint32 shadowGpuTimeBudgetOverBudgetFrameCount = 0;"), std::string::npos);
    EXPECT_NE(typesHeader.find("uint32 shadowGpuTimeBudgetUnderBudgetFrameCount = 0;"), std::string::npos);
    EXPECT_NE(typesHeader.find("uint32 reflectionGpuTimeBudgetOverBudgetFrameCount = 0;"), std::string::npos);
    EXPECT_NE(typesHeader.find("uint32 reflectionGpuTimeBudgetUnderBudgetFrameCount = 0;"), std::string::npos);
    EXPECT_NE(typesHeader.find("uint32 gpuTimeBudgetAdjustmentFrameCount = 0;"), std::string::npos);
    EXPECT_NE(typesHeader.find("uint32 shadowGpuTimingReadbackBufferCount = 0;"), std::string::npos);
    EXPECT_NE(typesHeader.find("uint32 reflectionGpuTimingReadbackFrameIndex = RVX_INVALID_INDEX;"), std::string::npos);
    EXPECT_NE(typesHeader.find("bool budgetEnabled = false;"), std::string::npos);
    EXPECT_NE(typesHeader.find("bool budgetApplied = false;"), std::string::npos);
    EXPECT_NE(typesHeader.find("bool rayBudgetExceeded = false;"), std::string::npos);
    EXPECT_NE(typesHeader.find("bool denoiseTapBudgetExceeded = false;"), std::string::npos);
    EXPECT_NE(typesHeader.find("bool resourceBudgetExceeded = false;"), std::string::npos);
    EXPECT_NE(typesHeader.find("bool resourceBudgetEvictionAttempted = false;"), std::string::npos);
    EXPECT_NE(typesHeader.find("bool resourceByteAccountingOverflowed = false;"), std::string::npos);
    EXPECT_NE(typesHeader.find("bool gpuTimeBudgetExceeded = false;"), std::string::npos);
    EXPECT_NE(typesHeader.find("bool gpuTimeBudgetApplied = false;"), std::string::npos);
    EXPECT_NE(typesHeader.find("bool gpuTimeBudgetQualityScaleAdjusted = false;"), std::string::npos);
    EXPECT_NE(typesHeader.find("bool shadowGpuTimeBudgetExceeded = false;"), std::string::npos);
    EXPECT_NE(typesHeader.find("bool shadowGpuTimeBudgetApplied = false;"), std::string::npos);
    EXPECT_NE(typesHeader.find("bool shadowGpuTimeBudgetQualityScaleAdjusted = false;"), std::string::npos);
    EXPECT_NE(typesHeader.find("bool reflectionGpuTimeBudgetExceeded = false;"), std::string::npos);
    EXPECT_NE(typesHeader.find("bool reflectionGpuTimeBudgetApplied = false;"), std::string::npos);
    EXPECT_NE(typesHeader.find("bool reflectionGpuTimeBudgetQualityScaleAdjusted = false;"), std::string::npos);
    EXPECT_NE(typesHeader.find("bool shadowHistoryAvailable = false;"), std::string::npos);
    EXPECT_NE(typesHeader.find("bool shadowDepthHistoryAvailable = false;"), std::string::npos);
    EXPECT_NE(typesHeader.find("bool shadowNormalHistoryAvailable = false;"), std::string::npos);
    EXPECT_NE(typesHeader.find("bool shadowHistoryReset = false;"), std::string::npos);
    EXPECT_NE(typesHeader.find("bool shadowHistoryRecreated = false;"), std::string::npos);
    EXPECT_NE(typesHeader.find("bool shadowHistoryResolutionChanged = false;"), std::string::npos);
    EXPECT_NE(typesHeader.find("bool shadowHistoryConfigChanged = false;"), std::string::npos);
    EXPECT_NE(typesHeader.find("bool shadowTemporalAccumulated = false;"), std::string::npos);
    EXPECT_NE(typesHeader.find("bool reflectionHistoryAvailable = false;"), std::string::npos);
    EXPECT_NE(typesHeader.find("bool reflectionDepthHistoryAvailable = false;"), std::string::npos);
    EXPECT_NE(typesHeader.find("bool reflectionNormalHistoryAvailable = false;"), std::string::npos);
    EXPECT_NE(typesHeader.find("bool reflectionHistoryReset = false;"), std::string::npos);
    EXPECT_NE(typesHeader.find("bool reflectionHistoryRecreated = false;"), std::string::npos);
    EXPECT_NE(typesHeader.find("bool reflectionHistoryResolutionChanged = false;"), std::string::npos);
    EXPECT_NE(typesHeader.find("bool reflectionHistoryConfigChanged = false;"), std::string::npos);
    EXPECT_NE(typesHeader.find("bool reflectionTemporalAccumulated = false;"), std::string::npos);
    EXPECT_NE(typesHeader.find("bool measuredGpuTimeAvailable = false;"), std::string::npos);
    EXPECT_NE(typesHeader.find("uint64 trackedResourceBudget = 0;"), std::string::npos);
    EXPECT_NE(typesHeader.find("uint64 estimatedRayCountBeforeBudget = 0;"), std::string::npos);
    EXPECT_NE(typesHeader.find("uint64 estimatedDenoiseTapCountBeforeBudget = 0;"), std::string::npos);
    EXPECT_NE(typesHeader.find("uint64 maxTrackedResourceBytes = 0;"), std::string::npos);
    EXPECT_NE(typesHeader.find("float maxMeasuredGpuMs = 0.0f;"), std::string::npos);
    EXPECT_NE(typesHeader.find("float maxShadowMeasuredGpuMs = 0.0f;"), std::string::npos);
    EXPECT_NE(typesHeader.find("float maxReflectionMeasuredGpuMs = 0.0f;"), std::string::npos);
    EXPECT_NE(typesHeader.find("float gpuTimingHysteresis = 0.15f;"), std::string::npos);
    EXPECT_NE(typesHeader.find("float gpuTimingRecoveryRate = 0.05f;"), std::string::npos);
    EXPECT_NE(typesHeader.find("uint32 gpuTimingAdjustmentFrameCount = 2;"), std::string::npos);
    EXPECT_NE(typesHeader.find("float minReflectionResolutionScale = 0.25f;"), std::string::npos);
    EXPECT_NE(header.find("void ApplyRayTracingBudget(ShadowPassConfig& shadowConfig,"), std::string::npos);
    EXPECT_NE(rayTracingOwnerHeader.find("SceneRayTracingBudgetSettings m_rayTracingBudgetSettings;"), std::string::npos);
    EXPECT_NE(rayTracingOwnerHeader.find("SceneRayTracingFrameStats m_rayTracingFrameBudgetStats;"), std::string::npos);
    EXPECT_NE(rayTracingOwnerHeader.find("float m_rayTracingGpuBudgetQualityScale = 1.0f;"), std::string::npos);
    EXPECT_NE(rayTracingOwnerHeader.find("float m_rayTracingShadowGpuBudgetQualityScale = 1.0f;"), std::string::npos);
    EXPECT_NE(rayTracingOwnerHeader.find("float m_rayTracingReflectionGpuBudgetQualityScale = 1.0f;"), std::string::npos);
    EXPECT_NE(rayTracingOwnerHeader.find("float m_rayTracingLastShadowMeasuredGpuMs = 0.0f;"), std::string::npos);
    EXPECT_NE(rayTracingOwnerHeader.find("float m_rayTracingLastReflectionMeasuredGpuMs = 0.0f;"), std::string::npos);
    EXPECT_NE(rayTracingOwnerHeader.find("bool m_rayTracingLastMeasuredGpuMsValid = false;"), std::string::npos);
    EXPECT_NE(rayTracingOwnerHeader.find("bool m_rayTracingLastShadowMeasuredGpuMsValid = false;"), std::string::npos);
    EXPECT_NE(rayTracingOwnerHeader.find("bool m_rayTracingLastReflectionMeasuredGpuMsValid = false;"), std::string::npos);
    EXPECT_NE(rayTracingOwnerHeader.find("uint64 m_rayTracingGpuBudgetLastShadowEndTimestamp = 0;"), std::string::npos);
    EXPECT_NE(rayTracingOwnerHeader.find("uint32 m_rayTracingGpuBudgetOverBudgetFrameCount = 0;"), std::string::npos);
    EXPECT_NE(rayTracingOwnerHeader.find("uint32 m_rayTracingGpuBudgetUnderBudgetFrameCount = 0;"), std::string::npos);
    EXPECT_NE(rayTracingOwnerHeader.find("uint32 m_rayTracingShadowGpuBudgetOverBudgetFrameCount = 0;"), std::string::npos);
    EXPECT_NE(rayTracingOwnerHeader.find("uint32 m_rayTracingShadowGpuBudgetUnderBudgetFrameCount = 0;"), std::string::npos);
    EXPECT_NE(rayTracingOwnerHeader.find("uint32 m_rayTracingReflectionGpuBudgetOverBudgetFrameCount = 0;"), std::string::npos);
    EXPECT_NE(rayTracingOwnerHeader.find("uint32 m_rayTracingReflectionGpuBudgetUnderBudgetFrameCount = 0;"), std::string::npos);
    EXPECT_NE(typesHeader.find("bool sceneSupported = false;"), std::string::npos);
    EXPECT_NE(typesHeader.find("bool shadowSupported = false;"), std::string::npos);
    EXPECT_NE(typesHeader.find("bool reflectionSupported = false;"), std::string::npos);
    EXPECT_NE(typesHeader.find("bool reflectionDenoiseSupported = false;"), std::string::npos);
    EXPECT_NE(typesHeader.find("bool reflectionCompositeSupported = false;"), std::string::npos);
    EXPECT_NE(typesHeader.find("uint64 estimatedShadowRayCount = 0;"), std::string::npos);
    EXPECT_NE(typesHeader.find("uint64 estimatedReflectionRayCount = 0;"), std::string::npos);
    EXPECT_NE(typesHeader.find("uint64 estimatedTotalRayCount = 0;"), std::string::npos);
    EXPECT_NE(typesHeader.find("uint64 estimatedReflectionDenoiseTapCount = 0;"), std::string::npos);
    EXPECT_NE(typesHeader.find("size_t cachedBLASCount = 0;"), std::string::npos);
    EXPECT_NE(typesHeader.find("size_t evictedBLASCount = 0;"), std::string::npos);
    EXPECT_NE(typesHeader.find("size_t resourceBudgetEvictedBLASCount = 0;"), std::string::npos);
    EXPECT_NE(typesHeader.find("size_t releasedBLASScratchCount = 0;"), std::string::npos);
    EXPECT_NE(typesHeader.find("size_t pendingBLASScratchReleaseCount = 0;"), std::string::npos);
    EXPECT_NE(typesHeader.find("uint64 cachedBLASAccelerationStructureBytes = 0;"), std::string::npos);
    EXPECT_NE(typesHeader.find("uint64 cachedBLASScratchBytes = 0;"), std::string::npos);
    EXPECT_NE(typesHeader.find("uint64 releasedBLASScratchBytes = 0;"), std::string::npos);
    EXPECT_NE(typesHeader.find("uint64 topLevelAccelerationStructureBytes = 0;"), std::string::npos);
    EXPECT_NE(typesHeader.find("uint64 topLevelScratchBytes = 0;"), std::string::npos);
    EXPECT_NE(typesHeader.find("uint64 instanceBufferBytes = 0;"), std::string::npos);
    EXPECT_NE(typesHeader.find("uint64 materialMetadataBufferBytes = 0;"), std::string::npos);
    EXPECT_NE(typesHeader.find("uint64 alphaMetadataBufferBytes = 0;"), std::string::npos);
    EXPECT_NE(typesHeader.find("uint64 totalTrackedResourceBytes = 0;"), std::string::npos);
    EXPECT_NE(typesHeader.find("uint32 reflectionDenoiseKernelTapCount = 0;"), std::string::npos);
    EXPECT_NE(header.find("std::unique_ptr<DefaultRenderComposition> m_defaultRenderComposition;"),
              std::string::npos);
    EXPECT_NE(renderCompositionHeader.find(
                  "std::unique_ptr<DefaultRenderPassBundle> m_passBundle;"),
              std::string::npos);
    EXPECT_NE(renderCompositionHeader.find(
                  "std::unique_ptr<RenderFeatureRegistry> m_featureRegistry;"),
              std::string::npos);
    EXPECT_NE(passBundleHeader.find(
                  "std::unique_ptr<RenderPassRegistry> m_registry;"),
              std::string::npos);
    EXPECT_NE(passBundleHeader.find(
                  "std::unique_ptr<DeferredLightingPass> m_deferredLighting;"),
              std::string::npos);
    EXPECT_NE(header.find("std::unique_ptr<RenderViewHistoryCoordinator> m_viewHistoryCoordinator;"),
              std::string::npos);
    EXPECT_NE(header.find("std::optional<RenderViewHistoryIdentity> m_activeViewHistoryCandidate;"),
              std::string::npos);
    EXPECT_NE(renderCompositionHeader.find("FindPass"), std::string::npos);
    EXPECT_NE(passBundleSource.find("CreateDefaultRenderPassBundle"),
              std::string::npos);

    EXPECT_NE(source.find("#include \"Render/Passes/CameraVelocityPass.h\""), std::string::npos);
    EXPECT_NE(source.find("#include \"Render/Passes/RayTracedShadowPass.h\""), std::string::npos);
    EXPECT_NE(source.find("#include \"Render/Passes/RayTracedReflectionCompositePass.h\""), std::string::npos);
    EXPECT_NE(source.find("#include \"Render/Passes/RayTracedReflectionDenoisePass.h\""), std::string::npos);
    EXPECT_NE(source.find("#include \"Render/Passes/RayTracedReflectionPass.h\""), std::string::npos);
    EXPECT_NE(source.find("SceneRayTracingFrameStats SceneRenderer::GetRayTracingFrameStats() const"),
              std::string::npos);
    EXPECT_NE(source.find("const RayTracedShadowPassStats& shadowStats =\n        m_activeRenderPassResults"),
              std::string::npos);
    EXPECT_NE(source.find(": GetRayTracedShadowStats();"),
              std::string::npos);
    EXPECT_NE(source.find("const bool hasExactGraphResults = m_activeRenderPassResults"),
              std::string::npos);
    EXPECT_NE(source.find("? m_activeRenderPassResults->rayTracedReflectionStats"),
              std::string::npos);
    EXPECT_NE(source.find("? m_activeRenderPassResults->rayTracedReflectionDenoiseStats"),
              std::string::npos);
    EXPECT_NE(source.find("? m_activeRenderPassResults->rayTracedReflectionCompositeStats"),
              std::string::npos);
    EXPECT_NE(source.find(": GetRayTracedReflectionStats();"),
              std::string::npos);
    EXPECT_NE(source.find(": GetRayTracedReflectionDenoiseStats();"),
              std::string::npos);
    EXPECT_NE(source.find(": GetRayTracedReflectionCompositeStats();"),
              std::string::npos);
    EXPECT_NE(source.find("SceneRayTracingFrameStats stats = m_rayTracingFrameOwner->GetBudgetStats();"), std::string::npos);
    EXPECT_NE(source.find("void SceneRenderer::ApplyRayTracingBudgetSettings(const SceneRayTracingBudgetSettings& settings)"),
              std::string::npos);
    EXPECT_NE(source.find("void SceneRenderer::ApplyRayTracingBudget(ShadowPassConfig& shadowConfig,"),
              std::string::npos);
    EXPECT_NE(source.find("ApplyRayTracingBudget(effectiveShadowConfig,"), std::string::npos);
    EXPECT_NE(source.find("FindCompositionPass<RayTracedShadowPass>()->SetConfig(effectiveShadowConfig);"), std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("budgetStats.estimatedRayCountBeforeBudget"), std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("budgetStats.estimatedDenoiseTapCountBeforeBudget"), std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("budgetStats.trackedResourceBudget = m_rayTracingBudgetSettings.maxTrackedResourceBytes;"),
              std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("budgetStats.resourceBudgetExceeded ="), std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("budgetStats.resourceByteAccountingOverflowed = m_rayTracingSceneStats.resourceByteAccountingOverflowed;"),
              std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("m_rayTracingSceneStats.resourceBudgetExceeded;"), std::string::npos);
    EXPECT_EQ(rayTracingOwnerSource.find("budgetStats.resourceByteAccountingOverflowed ||"), std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("budgetStats.resourceBudgetEvictedBLASCount = m_rayTracingSceneStats.resourceBudgetEvictedBLASCount;"),
              std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("budgetStats.releasedBLASScratchCount = m_rayTracingSceneStats.releasedBLASScratchCount;"),
              std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("budgetStats.pendingBLASScratchReleaseCount = m_rayTracingSceneStats.pendingBLASScratchReleaseCount;"),
              std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("budgetStats.releasedBLASScratchBytes = m_rayTracingSceneStats.releasedBLASScratchBytes;"),
              std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("budgetStats.resourceBudgetEvictionAttempted = m_rayTracingSceneStats.resourceBudgetEvictionAttempted;"),
              std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("uint32 ApplyRayTracingGpuBudgetScale"), std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("m_rayTracingBudgetSettings.maxMeasuredGpuMs ="), std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("m_rayTracingBudgetSettings.maxShadowMeasuredGpuMs ="), std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("m_rayTracingBudgetSettings.maxReflectionMeasuredGpuMs ="), std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("m_rayTracingBudgetSettings.maxTrackedResourceBytes = settings.maxTrackedResourceBytes;"),
              std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("m_rayTracingBudgetSettings.gpuTimingRecoveryRate ="), std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("m_rayTracingBudgetSettings.gpuTimingAdjustmentFrameCount ="), std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("m_rayTracingBudgetSettings.blasCacheEvictionFrameThreshold ="), std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("const bool hasNewGpuTimingSample ="), std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("const bool hasNewShadowGpuTimingSample ="), std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("const bool hasNewReflectionGpuTimingSample ="), std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("const auto updateGpuBudgetFeedback ="), std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("m_rayTracingGpuBudgetLastShadowEndTimestamp"), std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("overBudgetFrameCount >= adjustmentFrameCount"), std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("underBudgetFrameCount >= adjustmentFrameCount"), std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("qualityScale = std::clamp("), std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("qualityScale * (1.0f + m_rayTracingBudgetSettings.gpuTimingRecoveryRate)"),
              std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("budgetStats.gpuTimeBudgetQualityScaleAdjusted"), std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("updateGpuBudgetFeedback(m_rayTracingBudgetSettings.maxShadowMeasuredGpuMs,"),
              std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("updateGpuBudgetFeedback(m_rayTracingBudgetSettings.maxReflectionMeasuredGpuMs,"),
              std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("budgetStats.gpuTimeBudgetOverBudgetFrameCount = m_rayTracingGpuBudgetOverBudgetFrameCount;"),
              std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("budgetStats.shadowGpuTimeBudgetOverBudgetFrameCount = m_rayTracingShadowGpuBudgetOverBudgetFrameCount;"),
              std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("budgetStats.reflectionGpuTimeBudgetUnderBudgetFrameCount = m_rayTracingReflectionGpuBudgetUnderBudgetFrameCount;"),
              std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("budgetStats.gpuTimeBudgetApplied ="), std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("budgetStats.gpuTimeBudgetQualityScale = m_rayTracingGpuBudgetQualityScale;"),
              std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("budgetStats.shadowGpuTimeBudgetApplied = true;"), std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("budgetStats.reflectionGpuTimeBudgetApplied = true;"), std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("std::min(m_rayTracingGpuBudgetQualityScale, m_rayTracingShadowGpuBudgetQualityScale)"),
              std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("std::min(m_rayTracingGpuBudgetQualityScale, m_rayTracingReflectionGpuBudgetQualityScale)"),
              std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("budgetStats.shadowGpuTimeBudgetQualityScale = m_rayTracingShadowGpuBudgetQualityScale;"),
              std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("budgetStats.reflectionGpuTimeBudgetQualityScale = m_rayTracingReflectionGpuBudgetQualityScale;"),
              std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("budgetStats.budgetApplied = true;"), std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("float ReduceReflectionResolutionScaleToFitRayBudget(uint32 width,"), std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("std::nextafter(static_cast<float>(scaledWidth - 1u) / static_cast<float>(width), 0.0f)"),
              std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("appliedReflectionScale = ReduceReflectionResolutionScaleToFitRayBudget("),
              std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("budgetStats.rayBudgetExceeded = estimatedRays > m_rayTracingBudgetSettings.maxRayCount;"),
              std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("budgetStats.denoiseTapBudgetExceeded ="), std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("budgetStats.gpuTimeBudgetExceeded ="), std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("budgetStats.shadowGpuTimeBudgetExceeded ="), std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("budgetStats.reflectionGpuTimeBudgetExceeded ="), std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("appliedReflectionScale = std::max(m_rayTracingBudgetSettings.minReflectionResolutionScale,"),
              std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("reflectionConfig.resolutionScale = appliedReflectionScale;"), std::string::npos);
    EXPECT_NE(rayTracingOwnerSource.find("denoiseConfig.radius = appliedDenoiseRadius;"), std::string::npos);
    EXPECT_NE(source.find("SceneRayTracingFrameStats stats = m_rayTracingFrameOwner->GetBudgetStats();"), std::string::npos);
    EXPECT_NE(source.find("stats.sceneSupported = m_rayTracingFrameOwner->GetStats().supported;"), std::string::npos);
    EXPECT_NE(source.find("stats.scenePrepared = m_rayTracingFrameOwner->GetStats().prepared;"), std::string::npos);
    EXPECT_NE(source.find("stats.tlasAvailable = m_rayTracingFrameOwner->GetStats().hasTopLevelAS || GetRayTracingTopLevelAS() != nullptr;"),
              std::string::npos);
    EXPECT_NE(source.find("stats.shadowSupported = shadowStats.supported;"), std::string::npos);
    EXPECT_NE(source.find("stats.reflectionSupported = reflectionStats.supported;"), std::string::npos);
    EXPECT_NE(source.find("stats.reflectionDenoiseSupported = denoiseStats.supported;"), std::string::npos);
    EXPECT_NE(source.find("stats.reflectionCompositeSupported = compositeStats.supported;"), std::string::npos);
    EXPECT_NE(source.find("stats.shadowHistoryAvailable = shadowStats.historyAvailable;"), std::string::npos);
    EXPECT_NE(source.find("stats.shadowDepthHistoryAvailable = shadowStats.depthHistoryAvailable;"),
              std::string::npos);
    EXPECT_NE(source.find("stats.shadowHistoryRecreated = shadowStats.historyRecreated;"), std::string::npos);
    EXPECT_NE(source.find("stats.shadowHistoryResolutionChanged = shadowStats.historyResolutionChanged;"),
              std::string::npos);
    EXPECT_NE(source.find("stats.shadowHistoryConfigChanged = shadowStats.historyConfigChanged;"),
              std::string::npos);
    EXPECT_NE(source.find("stats.shadowTemporalAccumulated = shadowStats.temporalAccumulated;"),
              std::string::npos);
    EXPECT_NE(source.find("stats.reflectionHistoryAvailable = reflectionStats.historyAvailable;"),
              std::string::npos);
    EXPECT_NE(source.find("stats.reflectionDepthHistoryAvailable = reflectionStats.depthHistoryAvailable;"),
              std::string::npos);
    EXPECT_NE(source.find("stats.reflectionHistoryRecreated = reflectionStats.historyRecreated;"),
              std::string::npos);
    EXPECT_NE(source.find("stats.reflectionHistoryResolutionChanged = reflectionStats.historyResolutionChanged;"),
              std::string::npos);
    EXPECT_NE(source.find("stats.reflectionHistoryConfigChanged = reflectionStats.historyConfigChanged;"),
              std::string::npos);
    EXPECT_NE(source.find("stats.reflectionTemporalAccumulated = reflectionStats.temporalAccumulated;"),
              std::string::npos);
    EXPECT_NE(source.find("stats.shadowGpuTimingSupported = shadowStats.gpuTimingSupported;"), std::string::npos);
    EXPECT_NE(source.find("stats.shadowGpuTimingQueriesRecorded = shadowStats.gpuTimingQueriesRecorded;"),
              std::string::npos);
    EXPECT_NE(source.find("stats.shadowGpuTimingResolveRecorded = shadowStats.gpuTimingResolveRecorded;"),
              std::string::npos);
    EXPECT_NE(source.find("stats.shadowGpuTimingReadbackBufferAvailable = shadowStats.gpuTimingReadbackBufferAvailable;"),
              std::string::npos);
    EXPECT_NE(source.find("stats.shadowGpuTimingResultAvailable = shadowStats.gpuTimingResultAvailable;"),
              std::string::npos);
    EXPECT_NE(source.find("stats.reflectionGpuTimingSupported = reflectionStats.gpuTimingSupported;"),
              std::string::npos);
    EXPECT_NE(source.find("stats.reflectionGpuTimingQueriesRecorded = reflectionStats.gpuTimingQueriesRecorded;"),
              std::string::npos);
    EXPECT_NE(source.find("stats.reflectionGpuTimingResolveRecorded = reflectionStats.gpuTimingResolveRecorded;"),
              std::string::npos);
    EXPECT_NE(source.find("stats.reflectionGpuTimingReadbackBufferAvailable = reflectionStats.gpuTimingReadbackBufferAvailable;"),
              std::string::npos);
    EXPECT_NE(source.find("stats.reflectionGpuTimingResultAvailable = reflectionStats.gpuTimingResultAvailable;"),
              std::string::npos);
    EXPECT_NE(source.find("stats.shadowGpuTimestampFrequency = shadowStats.gpuTimestampFrequency;"),
              std::string::npos);
    EXPECT_NE(source.find("stats.reflectionGpuTimestampFrequency = reflectionStats.gpuTimestampFrequency;"),
              std::string::npos);
    EXPECT_NE(source.find("stats.shadowGpuTimingReadbackBytes = shadowStats.gpuTimingReadbackBytes;"),
              std::string::npos);
    EXPECT_NE(source.find("stats.reflectionGpuTimingReadbackBytes = reflectionStats.gpuTimingReadbackBytes;"),
              std::string::npos);
    EXPECT_NE(source.find("stats.shadowGpuTimingElapsedMs = shadowStats.gpuTimingElapsedMs;"),
              std::string::npos);
    EXPECT_NE(source.find("stats.reflectionGpuTimingElapsedMs = reflectionStats.gpuTimingElapsedMs;"),
              std::string::npos);
    EXPECT_NE(source.find("stats.totalMeasuredRayTracingGpuMs ="),
              std::string::npos);
    EXPECT_NE(source.find("stats.shadowGpuTimingReadbackBufferCount = shadowStats.gpuTimingReadbackBufferCount;"),
              std::string::npos);
    EXPECT_NE(source.find("stats.reflectionGpuTimingReadbackFrameIndex = reflectionStats.gpuTimingReadbackFrameIndex;"),
              std::string::npos);
    EXPECT_NE(source.find("stats.estimatedTotalRayCount = stats.estimatedShadowRayCount + stats.estimatedReflectionRayCount;"),
              std::string::npos);
    EXPECT_NE(source.find("stats.estimatedReflectionDenoiseTapCount = denoiseStats.estimatedTapCount;"),
              std::string::npos);
    EXPECT_NE(source.find("stats.trackedResourceBudget = m_rayTracingFrameOwner->GetBudgetSettings().maxTrackedResourceBytes;"),
              std::string::npos);
    EXPECT_NE(source.find("stats.blasCacheEvictionFrameThreshold = m_rayTracingFrameOwner->GetBudgetSettings().blasCacheEvictionFrameThreshold;"),
              std::string::npos);
    EXPECT_NE(source.find("stats.cachedBLASCount = m_rayTracingFrameOwner->GetStats().cachedBLASCount;"),
              std::string::npos);
    EXPECT_NE(source.find("stats.evictedBLASCount = m_rayTracingFrameOwner->GetStats().evictedBLASCount;"),
              std::string::npos);
    EXPECT_NE(source.find("stats.resourceBudgetEvictedBLASCount = m_rayTracingFrameOwner->GetStats().resourceBudgetEvictedBLASCount;"),
              std::string::npos);
    EXPECT_NE(source.find("stats.releasedBLASScratchCount = m_rayTracingFrameOwner->GetStats().releasedBLASScratchCount;"),
              std::string::npos);
    EXPECT_NE(source.find("stats.pendingBLASScratchReleaseCount = m_rayTracingFrameOwner->GetStats().pendingBLASScratchReleaseCount;"),
              std::string::npos);
    EXPECT_NE(source.find("stats.cachedBLASAccelerationStructureBytes = m_rayTracingFrameOwner->GetStats().cachedBLASAccelerationStructureBytes;"),
              std::string::npos);
    EXPECT_NE(source.find("stats.cachedBLASScratchBytes = m_rayTracingFrameOwner->GetStats().cachedBLASScratchBytes;"),
              std::string::npos);
    EXPECT_NE(source.find("stats.releasedBLASScratchBytes = m_rayTracingFrameOwner->GetStats().releasedBLASScratchBytes;"),
              std::string::npos);
    EXPECT_NE(source.find("stats.topLevelAccelerationStructureBytes = m_rayTracingFrameOwner->GetStats().topLevelAccelerationStructureBytes;"),
              std::string::npos);
    EXPECT_NE(source.find("stats.topLevelScratchBytes = m_rayTracingFrameOwner->GetStats().topLevelScratchBytes;"),
              std::string::npos);
    EXPECT_NE(source.find("stats.instanceBufferBytes = m_rayTracingFrameOwner->GetStats().instanceBufferBytes;"),
              std::string::npos);
    EXPECT_NE(source.find("stats.materialMetadataBufferBytes = m_rayTracingFrameOwner->GetStats().materialMetadataBufferBytes;"),
              std::string::npos);
    EXPECT_NE(source.find("stats.alphaMetadataBufferBytes = m_rayTracingFrameOwner->GetStats().alphaMetadataBufferBytes;"),
              std::string::npos);
    EXPECT_NE(source.find("stats.totalTrackedResourceBytes = m_rayTracingFrameOwner->GetStats().totalTrackedResourceBytes;"),
              std::string::npos);
    EXPECT_NE(source.find("stats.resourceBudgetExceeded ="), std::string::npos);
    EXPECT_NE(source.find("stats.resourceByteAccountingOverflowed = m_rayTracingFrameOwner->GetStats().resourceByteAccountingOverflowed;"),
              std::string::npos);
    EXPECT_NE(source.find("m_rayTracingFrameOwner->GetStats().resourceBudgetExceeded;"), std::string::npos);
    EXPECT_EQ(source.find("stats.resourceByteAccountingOverflowed ||"), std::string::npos);
    EXPECT_NE(source.find("stats.resourceBudgetEvictionAttempted = m_rayTracingFrameOwner->GetStats().resourceBudgetEvictionAttempted;"),
              std::string::npos);
    EXPECT_NE(source.find("stats.shadowSamplesPerPixel = shadowStats.requested ? shadowStats.samplesPerPixel : stats.shadowSamplesPerPixel;"),
              std::string::npos);
    EXPECT_NE(source.find("stats.reflectionSamplesPerPixel = reflectionStats.requested"),
              std::string::npos);
    EXPECT_NE(source.find("stats.reflectionDenoiseKernelTapCount = denoiseStats.requested"),
              std::string::npos);
    EXPECT_NE(source.find("stats.denoiseFallbackToRaw = compositeStats.denoiseFallbackToRaw;"),
              std::string::npos);
    EXPECT_NE(passBundleSource.find("std::make_unique<RayTracedShadowPass>()"), std::string::npos);
    EXPECT_NE(passBundleSource.find("std::make_unique<CameraVelocityPass>()"), std::string::npos);
    EXPECT_NE(passBundleSource.find("cameraVelocityPass->SetResources("),
              std::string::npos);
    EXPECT_NE(passBundleSource.find("std::make_unique<RayTracedReflectionPass>()"), std::string::npos);
    EXPECT_NE(passBundleSource.find("std::make_unique<RayTracedReflectionDenoisePass>()"), std::string::npos);
    EXPECT_NE(passBundleSource.find("std::make_unique<RayTracedReflectionCompositePass>()"), std::string::npos);
    EXPECT_NE(passBundleSource.find("rayTracedShadowPass->SetResources("), std::string::npos);
    EXPECT_NE(passBundleSource.find("rayTracedReflectionPass->SetResources("), std::string::npos);
    EXPECT_NE(passBundleSource.find("rayTracedReflectionDenoisePass->SetResources("), std::string::npos);
    EXPECT_NE(passBundleSource.find("rayTracedReflectionCompositePass->SetResources("), std::string::npos);
    EXPECT_NE(passBundleSource.find("rayTracedShadowPass->SetResourceRegistry(dependencies.resourceRegistry);"),
              std::string::npos);
    EXPECT_NE(passBundleSource.find("rayTracedReflectionPass->SetResourceRegistry(\n        dependencies.resourceRegistry);"),
              std::string::npos);
    EXPECT_NE(passBundleSource.find("dependencies.pipelineCache"), std::string::npos);
    EXPECT_NE(passBundleSource.find("dependencies.resourceViewCache"),
              std::string::npos);
    EXPECT_NE(passBundleSource.find("rayTracedShadowPass->SetRayTracingScene(dependencies.rayTracingScene);"), std::string::npos);
    EXPECT_NE(passBundleSource.find("rayTracedReflectionPass->SetRayTracingScene(dependencies.rayTracingScene);"),
              std::string::npos);
    EXPECT_NE(source.find("FindCompositionPass<RayTracedShadowPass>()->SetRayTracingScene(m_rayTracingFrameOwner->GetManager());"),
              std::string::npos);
    EXPECT_NE(source.find("FindCompositionPass<RayTracedReflectionPass>()->SetRayTracingScene(m_rayTracingFrameOwner->GetManager());"),
              std::string::npos);
    EXPECT_NE(passBundleSource.find("rayTracedReflectionCompositePass->SetReflectionSource(reflectionSource);"),
              std::string::npos);
    EXPECT_NE(passBundleSource.find("rayTracedReflectionCompositePass->SetDenoisedReflectionSource(\n        denoisedReflectionSource);"),
              std::string::npos);
    EXPECT_NE(source.find("FindCompositionPass<RayTracedReflectionDenoisePass>()->SetReflectionSource(FindCompositionPass<RayTracedReflectionPass>());"),
              std::string::npos);
    EXPECT_NE(source.find("FindCompositionPass<RayTracedReflectionCompositePass>()->SetReflectionSource(FindCompositionPass<RayTracedReflectionPass>());"),
              std::string::npos);
    EXPECT_NE(source.find("FindCompositionPass<RayTracedReflectionCompositePass>()->SetDenoisedReflectionSource(FindCompositionPass<RayTracedReflectionDenoisePass>());"),
              std::string::npos);
    EXPECT_NE(source.find("FindCompositionPass<RayTracedShadowPass>()->SetEnabled(\n"
                          "            frameSettings.rayTracing.enabled &&\n"
                          "            frameSettings.rayTracing.enableShadows);"),
              std::string::npos);
    EXPECT_NE(source.find("FindCompositionPass<CameraVelocityPass>()->SetEnabled(false);"), std::string::npos);
    EXPECT_NE(source.find("const bool cameraVelocityRequested =\n"
                          "        m_postProcessSettings.enableVelocityOutput;"),
              std::string::npos);
    EXPECT_EQ(source.find("m_postProcessSettings.enableTAA"), std::string::npos);
    EXPECT_EQ(source.find("m_postProcessSettings.enableFXAA"), std::string::npos);
    EXPECT_NE(source.find("m_postProcessSettings.antiAliasingMode ="),
              std::string::npos);
    EXPECT_NE(source.find("RenderAntiAliasingMode::TAA"), std::string::npos);
    EXPECT_NE(source.find("FindCompositionPass<CameraVelocityPass>()->SetEnabled(cameraVelocityRequested);"), std::string::npos);
    EXPECT_NE(source.find("velocityDesc.debugName = \"SceneCameraVelocity\";"), std::string::npos);
    EXPECT_NE(source.find("m_viewData.velocityTarget = m_renderGraph->CreateTexture(velocityDesc);"),
              std::string::npos);
    EXPECT_NE(source.find("m_renderGraph->SetExportAccess(\n"
                          "            m_viewData.velocityTarget,"),
              std::string::npos);
    EXPECT_NE(source.find("reactiveMaskDesc.debugName = \"SceneReactiveMask\";"),
              std::string::npos);
    EXPECT_NE(source.find("AddReactiveMaskInitializationPass("),
              std::string::npos);
    EXPECT_NE(source.find("postProcessRecordContext.frameInputs.reactiveMask ="),
              std::string::npos);
    EXPECT_NE(source.find("void SceneRenderer::RequestTemporalHistoryReset()"), std::string::npos);
    EXPECT_NE(source.find("m_pendingTemporalHistoryReset = true;"), std::string::npos);
    EXPECT_NE(source.find("m_viewData.SetupFromSnapshot(m_renderScene.GetView(),"),
              std::string::npos);
    EXPECT_NE(source.find("result.temporalHistoryReset);"),
              std::string::npos);
    EXPECT_NE(source.find("const bool previousViewValid ="), std::string::npos);
    EXPECT_NE(source.find("m_renderScene.GetLastRenderedView()"),
              std::string::npos);
    EXPECT_NE(source.find("const Mat4& previousViewProjection = previousViewValid"),
              std::string::npos);
    EXPECT_NE(source.find("FindCompositionPass<RayTracedReflectionPass>()->SetEnabled(false);"), std::string::npos);
    EXPECT_NE(source.find("FindCompositionPass<RayTracedReflectionDenoisePass>()->SetEnabled(false);"), std::string::npos);
    EXPECT_NE(source.find("FindCompositionPass<RayTracedReflectionDenoisePass>()->SetEnabled("), std::string::npos);
    EXPECT_NE(source.find("m_postProcessSettings.enableRayTracedReflectionDenoise"), std::string::npos);
    EXPECT_NE(source.find("FindCompositionPass<RayTracedReflectionCompositePass>()->SetEnabled(false);"), std::string::npos);
    EXPECT_NE(source.find("RayTracedReflectionPassConfig reflectionConfig;"), std::string::npos);
    EXPECT_NE(source.find("RayTracedReflectionDenoisePassConfig denoiseConfig;"), std::string::npos);
    EXPECT_NE(source.find("reflectionConfig.intensity ="), std::string::npos);
    EXPECT_NE(source.find("m_postProcessSettings.rayTracedReflectionIntensity"), std::string::npos);
    EXPECT_NE(source.find("reflectionConfig.resolutionScale ="), std::string::npos);
    EXPECT_NE(source.find("m_postProcessSettings.rayTracedReflectionResolutionScale"), std::string::npos);
    EXPECT_NE(source.find("reflectionConfig.maxRoughness ="), std::string::npos);
    EXPECT_NE(source.find("m_postProcessSettings.rayTracedReflectionMaxRoughness"), std::string::npos);
    EXPECT_NE(source.find("reflectionConfig.maxTraceDistance ="),
              std::string::npos);
    EXPECT_NE(source.find("m_postProcessSettings.rayTracedReflectionMaxDistance"),
              std::string::npos);
    EXPECT_NE(source.find("reflectionConfig.distanceFadeStart ="),
              std::string::npos);
    EXPECT_NE(source.find("m_postProcessSettings.rayTracedReflectionDistanceFadeStart"),
              std::string::npos);
    EXPECT_NE(source.find("reflectionConfig.instanceMask ="),
              std::string::npos);
    EXPECT_NE(source.find("m_postProcessSettings.rayTracedReflectionInstanceMask"), std::string::npos);
    EXPECT_NE(source.find("reflectionConfig.samplesPerPixel ="), std::string::npos);
    EXPECT_NE(source.find("m_postProcessSettings.rayTracedReflectionSamplesPerPixel"), std::string::npos);
    EXPECT_NE(source.find("reflectionConfig.roughnessConeSpread ="), std::string::npos);
    EXPECT_NE(source.find("m_postProcessSettings.rayTracedReflectionRoughnessConeSpread"), std::string::npos);
    EXPECT_NE(source.find("reflectionConfig.normalBias ="), std::string::npos);
    EXPECT_NE(source.find("m_postProcessSettings.rayTracedReflectionNormalBias"), std::string::npos);
    EXPECT_NE(source.find("reflectionConfig.rayMinT ="), std::string::npos);
    EXPECT_NE(source.find("m_postProcessSettings.rayTracedReflectionRayMinT"), std::string::npos);
    EXPECT_NE(source.find("reflectionConfig.fireflyClamp ="), std::string::npos);
    EXPECT_NE(source.find("m_postProcessSettings.rayTracedReflectionFireflyClamp"), std::string::npos);
    EXPECT_NE(source.find("reflectionConfig.temporalBlendFactor ="), std::string::npos);
    EXPECT_NE(source.find("m_postProcessSettings.rayTracedReflectionTemporalBlendFactor"), std::string::npos);
    EXPECT_NE(source.find("reflectionConfig.historyDepthThreshold ="), std::string::npos);
    EXPECT_NE(source.find("m_postProcessSettings.rayTracedReflectionHistoryDepthThreshold"), std::string::npos);
    EXPECT_NE(source.find("reflectionConfig.historyNormalThreshold ="), std::string::npos);
    EXPECT_NE(source.find("m_postProcessSettings.rayTracedReflectionHistoryNormalThreshold"), std::string::npos);
    EXPECT_NE(source.find("reflectionConfig.historyLuminanceTolerance ="), std::string::npos);
    EXPECT_NE(source.find("m_postProcessSettings.rayTracedReflectionHistoryLuminanceTolerance"), std::string::npos);
    EXPECT_NE(source.find("reflectionConfig.historyConfidenceThreshold ="), std::string::npos);
    EXPECT_NE(source.find("m_postProcessSettings.rayTracedReflectionHistoryConfidenceThreshold"), std::string::npos);
    EXPECT_NE(source.find("reflectionConfig.historyVelocityRejectionScale ="), std::string::npos);
    EXPECT_NE(source.find("m_postProcessSettings.rayTracedReflectionHistoryVelocityRejectionScale"), std::string::npos);
    EXPECT_NE(source.find("m_postProcessSettings.rayTracedReflectionDenoiseRadius"), std::string::npos);
    EXPECT_NE(source.find("m_postProcessSettings.rayTracedReflectionDenoiseDepthSigma"), std::string::npos);
    EXPECT_NE(source.find("m_postProcessSettings.rayTracedReflectionDenoiseNormalThreshold"), std::string::npos);
    EXPECT_NE(source.find("m_postProcessSettings.rayTracedReflectionDenoiseConfidencePower"), std::string::npos);
    EXPECT_NE(source.find("m_postProcessSettings.rayTracedReflectionDenoiseCenterWeight"), std::string::npos);
    EXPECT_NE(source.find("m_postProcessSettings.rayTracedReflectionDenoiseLowConfidenceDepthScale"), std::string::npos);
    EXPECT_NE(source.find("FindCompositionPass<RayTracedReflectionPass>()->SetConfig(reflectionConfig);"), std::string::npos);
    EXPECT_NE(source.find("FindCompositionPass<RayTracedReflectionDenoisePass>()->SetConfig(denoiseConfig);"), std::string::npos);
    EXPECT_NE(source.find("denoiseConfig.centerWeight ="), std::string::npos);
    EXPECT_NE(source.find("denoiseConfig.lowConfidenceDepthScale ="), std::string::npos);
    EXPECT_NE(source.find("FindCompositionPass<RayTracedReflectionPass>()->SetEnabled(true);"), std::string::npos);
    EXPECT_NE(source.find("reflectionConfig.temporalAccumulation =\n"
                          "            rayTracedReflectionDenoiseRequested;"),
              std::string::npos);
    EXPECT_NE(source.find("FindCompositionPass<RayTracedReflectionCompositePass>()->SetEnabled(true);"), std::string::npos);
    EXPECT_NE(source.find("m_postProcessSettings.enableRayTracedReflections"), std::string::npos);

    const auto setupStart =
        defaultForwardCompositionSource.find("bool DefaultRenderComposition::InitializeDefaultFeatures(");
    ASSERT_NE(setupStart, std::string::npos);
    const auto shadowCreate = passBundleSource.find("std::make_unique<ShadowPass>()");
    const auto rayShadowCreate = passBundleSource.find("std::make_unique<RayTracedShadowPass>()");
    const auto rayReflectionCreate = passBundleSource.find("std::make_unique<RayTracedReflectionPass>()");
    const auto rayReflectionDenoiseCreate =
        passBundleSource.find("std::make_unique<RayTracedReflectionDenoisePass>()");
    const auto rayReflectionCompositeCreate =
        passBundleSource.find("std::make_unique<RayTracedReflectionCompositePass>()");
    const auto opaqueCreate = passBundleSource.find("std::make_unique<OpaquePass>()");
    ASSERT_NE(shadowCreate, std::string::npos);
    ASSERT_NE(rayShadowCreate, std::string::npos);
    ASSERT_NE(rayReflectionCreate, std::string::npos);
    ASSERT_NE(rayReflectionDenoiseCreate, std::string::npos);
    ASSERT_NE(rayReflectionCompositeCreate, std::string::npos);
    ASSERT_NE(opaqueCreate, std::string::npos);
    EXPECT_LT(shadowCreate, rayShadowCreate);
    EXPECT_LT(rayShadowCreate, rayReflectionCreate);
    EXPECT_LT(rayReflectionCreate, rayReflectionDenoiseCreate);
    EXPECT_LT(rayReflectionDenoiseCreate, rayReflectionCompositeCreate);
    EXPECT_LT(rayReflectionCompositeCreate, opaqueCreate);

    const auto renderStart = source.find("void SceneRenderer::Render()");
    ASSERT_NE(renderStart, std::string::npos);
    const auto prepareRTScene = source.find("PrepareRayTracingScene();", renderStart);
    const auto enableReflection = source.find("FindCompositionPass<RayTracedReflectionPass>()->SetEnabled(true);",
                                              renderStart);
    const auto enableReflectionDenoise =
        source.find("FindCompositionPass<RayTracedReflectionDenoisePass>()->SetEnabled(", renderStart);
    const auto enableReflectionComposite =
        source.find("FindCompositionPass<RayTracedReflectionCompositePass>()->SetEnabled(true);", renderStart);
    const auto buildGraph = source.find("BuildRenderGraph();", renderStart);
    ASSERT_NE(prepareRTScene, std::string::npos);
    ASSERT_NE(enableReflection, std::string::npos);
    ASSERT_NE(enableReflectionDenoise, std::string::npos);
    ASSERT_NE(enableReflectionComposite, std::string::npos);
    ASSERT_NE(buildGraph, std::string::npos);
    EXPECT_LT(prepareRTScene, enableReflection);
    EXPECT_LT(enableReflection, enableReflectionDenoise);
    EXPECT_LT(enableReflectionDenoise, enableReflectionComposite);
    EXPECT_LT(enableReflectionComposite, buildGraph);
}

TEST_F(PipelineCacheValidationFixture, RenderDiagnosticsProjectsReflectionExposureStateFacts)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const fs::path renderRoot = FindShaderDirectory().parent_path();
    const std::string diagnosticsHeader =
        ReadTextFile(renderRoot / "Include" / "Render" / "RenderDiagnostics.h");
    const std::string subsystemSource =
        ReadTextFile(renderRoot / "Private" / "RenderSubsystem.cpp");

    EXPECT_NE(diagnosticsHeader.find("bool reflectionExposureStateAvailable = false;"),
              std::string::npos);
    EXPECT_NE(diagnosticsHeader.find("bool reflectionExposureStateReadDeclared = false;"),
              std::string::npos);
    EXPECT_NE(diagnosticsHeader.find("bool reflectionExposureStateDescriptorBound = false;"),
              std::string::npos);
    EXPECT_NE(diagnosticsHeader.find("uint64 reflectionExposureStateContentHash = 0;"),
              std::string::npos);
    EXPECT_NE(subsystemSource.find("RVX_COPY_RAY_TRACING_FIELD(reflectionExposureStateAvailable);"),
              std::string::npos);
    EXPECT_NE(subsystemSource.find("RVX_COPY_RAY_TRACING_FIELD(reflectionExposureStateReadDeclared);"),
              std::string::npos);
    EXPECT_NE(subsystemSource.find("RVX_COPY_RAY_TRACING_FIELD(reflectionExposureStateDescriptorBound);"),
              std::string::npos);
    EXPECT_NE(subsystemSource.find("RVX_COPY_RAY_TRACING_FIELD(reflectionExposureStateContentHash);"),
              std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, RayTracingResourceBindingsMatchBetweenCppAndHlsl)
{
    const fs::path shaderDir = FindShaderDirectory();
    ASSERT_FALSE(shaderDir.empty()) << "Source/Runtime/Render/Shaders directory not found";

    const fs::path renderRoot = shaderDir.parent_path();
    const std::string cppBindings = ReadTextFile(renderRoot / "Include" / "Render" / "RayTracing" / "RayTracingResourceBindings.h");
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
        "RVX_RT_SHADOW_MAX_MATERIAL_TEXTURES",
        "RVX_RT_SHADOW_MAX_ALPHA_TEXTURES",
        "RVX_RT_SHADOW_MAX_ALPHA_GEOMETRY_BUFFERS",
        "RVX_RT_REFLECTION_MAX_MATERIAL_TEXTURES",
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
    const std::string sceneHeader = ReadTextFile(renderRoot / "Include" / "Render" / "RayTracing" / "RayTracingScene.h");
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
        {"HasMetallicRoughnessTexture", "RT_MATERIAL_HAS_METALLIC_ROUGHNESS_TEXTURE", CppConstantSource::SceneHeader, true},
        {"HasNormalTexture", "RT_MATERIAL_HAS_NORMAL_TEXTURE", CppConstantSource::SceneHeader, true},
        {"HasEmissiveTexture", "RT_MATERIAL_HAS_EMISSIVE_TEXTURE", CppConstantSource::SceneHeader, true},
        {"Unlit", "RT_MATERIAL_UNLIT", CppConstantSource::SceneHeader, true},
        {"ShadowCaster", "RT_MATERIAL_SHADOW_CASTER", CppConstantSource::SceneHeader, true},
        {"AlphaTestEnabled", "RT_ALPHA_TEST_ENABLED", CppConstantSource::SceneManagerHeader, true},
        {"HasBaseColorTexture", "RT_ALPHA_HAS_BASE_COLOR_TEXTURE", CppConstantSource::SceneManagerHeader, true},
        {"HasResolvedBaseColorTexture", "RT_ALPHA_HAS_RESOLVED_BASE_COLOR_TEXTURE", CppConstantSource::SceneManagerHeader, true},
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

TEST_F(PipelineCacheValidationFixture, RayTracedShadowPassCreatesDescriptorSetAndDispatchesRays)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const fs::path renderRoot = FindShaderDirectory().parent_path();
    std::string passHeader = ReadTextFile(renderRoot / "Include" / "Render" / "Passes" / "RayTracedShadowPass.h");
    passHeader += ReadTextFile(renderRoot / "Include" / "Render" / "Passes" / "RenderPassRecordContext.h");
    const std::string passSource = ReadTextFile(renderRoot / "Private" / "Passes" / "RayTracedShadowPass.cpp");
    const std::string viewDataHeader = ReadTextFile(renderRoot / "Include" / "Render" / "Renderer" / "ViewData.h");
    const std::string pipelineHeader = ReadTextFile(renderRoot / "Include" / "Render" / "PipelineCache.h");
    const std::string rayTracingPipelineSource = ReadTextFile(
        renderRoot / "Private" / "Pipelines" / "RayTracingPipelines.cpp");
    const std::string sceneRendererSource =
        ReadTextFile(renderRoot / "Private" / "Renderer" / "SceneRenderer.cpp");
    const std::string shaderSource = ReadTextFile(FindShaderDirectory() / "RayTracing" / "RayTracedShadow.hlsl");
    const std::string metadataSource =
        ReadTextFile(FindShaderDirectory() / "RayTracing" / "RayTracingSceneMetadata.hlsli");

    EXPECT_NE(passHeader.find("void SetResources(PipelineCache* pipelineCache, ResourceViewCache* viewCache);"),
              std::string::npos);
    EXPECT_NE(passHeader.find("void SetResourceRegistry(const RenderResourceRegistry* registry)"),
              std::string::npos);
    EXPECT_NE(passSource.find("bool EnsureHistoryTextures("), std::string::npos);
    EXPECT_NE(passSource.find("void ResetHistoryTextures("), std::string::npos);
    EXPECT_NE(passSource.find("ShadowPassConfig lastHistoryConfig{};"), std::string::npos);
    EXPECT_NE(passSource.find("bool lastHistoryConfigValid = false;"), std::string::npos);
    EXPECT_NE(passHeader.find("bool temporalAccumulated = false;"), std::string::npos);
    EXPECT_NE(passHeader.find("bool resourceViewsAvailable = false;"), std::string::npos);
    EXPECT_NE(passHeader.find("bool descriptorSetAvailable = false;"), std::string::npos);
    EXPECT_NE(passHeader.find("bool depthHistoryAvailable = false;"), std::string::npos);
    EXPECT_NE(passHeader.find("bool normalHistoryAvailable = false;"), std::string::npos);
    EXPECT_NE(passHeader.find("bool velocityAvailable = false;"), std::string::npos);
    EXPECT_NE(passHeader.find("bool historyReset = false;"), std::string::npos);
    EXPECT_NE(passHeader.find("bool historyRecreated = false;"), std::string::npos);
    EXPECT_NE(passHeader.find("bool historyResolutionChanged = false;"), std::string::npos);
    EXPECT_NE(passHeader.find("bool historyConfigChanged = false;"), std::string::npos);
    EXPECT_NE(passHeader.find("bool materialMetadataAvailable = false;"), std::string::npos);
    EXPECT_NE(passHeader.find("bool materialTextureTableAvailable = false;"), std::string::npos);
    EXPECT_NE(passHeader.find("bool alphaMetadataAvailable = false;"), std::string::npos);
    EXPECT_NE(passHeader.find("bool alphaTextureTableAvailable = false;"), std::string::npos);
    EXPECT_NE(passHeader.find("bool alphaGeometryTableAvailable = false;"), std::string::npos);
    EXPECT_NE(passHeader.find("uint32 alphaTexturesBound = 0;"), std::string::npos);
    EXPECT_NE(passHeader.find("uint32 materialTextureCount = 0;"), std::string::npos);
    EXPECT_NE(passHeader.find("uint32 materialTexturesBound = 0;"), std::string::npos);
    EXPECT_NE(passHeader.find("uint32 alphaIndexBufferCount = 0;"), std::string::npos);
    EXPECT_NE(passHeader.find("uint32 alphaUVBufferCount = 0;"), std::string::npos);
    EXPECT_NE(passHeader.find("bool gpuTimingSupported = false;"), std::string::npos);
    EXPECT_NE(passHeader.find("bool gpuTimingQueriesRecorded = false;"), std::string::npos);
    EXPECT_NE(passHeader.find("bool gpuTimingResolveRecorded = false;"), std::string::npos);
    EXPECT_NE(passHeader.find("bool gpuTimingReadbackBufferAvailable = false;"), std::string::npos);
    EXPECT_NE(passHeader.find("bool gpuTimingResultAvailable = false;"), std::string::npos);
    EXPECT_NE(passHeader.find("uint32 gpuTimingStartQueryIndex = 0;"), std::string::npos);
    EXPECT_NE(passHeader.find("uint32 gpuTimingEndQueryIndex = 1;"), std::string::npos);
    EXPECT_NE(passHeader.find("uint64 gpuTimestampFrequency = 0;"), std::string::npos);
    EXPECT_NE(passHeader.find("uint64 gpuTimingReadbackBytes = 0;"), std::string::npos);
    EXPECT_NE(passHeader.find("uint64 gpuTimingElapsedTicks = 0;"), std::string::npos);
    EXPECT_NE(passHeader.find("float32 gpuTimingElapsedMs = 0.0f;"), std::string::npos);
    EXPECT_NE(passHeader.find("uint32 gpuTimingReadbackBufferCount = 0;"), std::string::npos);
    EXPECT_NE(passHeader.find("uint32 gpuTimingReadbackFrameIndex = RVX_INVALID_INDEX;"), std::string::npos);
    EXPECT_NE(passSource.find("RHIQueryPoolRef timingQueryPool;"), std::string::npos);
    EXPECT_NE(passSource.find("RHIBufferRef timingReadbackBuffer;"),
              std::string::npos);
    EXPECT_NE(passSource.find("std::vector<PendingTimingSample> pendingTimingSamples;"),
              std::string::npos);
    EXPECT_NE(passHeader.find("void RefreshCompletionDiagnostics();"), std::string::npos);
    EXPECT_NE(passSource.find("std::vector<std::shared_ptr<RayTracedShadowSubmissionRecord>> submissionRecords;"),
              std::string::npos);
    EXPECT_NE(passSource.find("RenderPassRecordIdentity lastSubmittedIdentity{};"),
              std::string::npos);
    EXPECT_NE(passSource.find("bool legacyAdapter = false;"), std::string::npos);
    EXPECT_NE(passSource.find("state->submissionRecord->stats = state->stats;"),
              std::string::npos);
    EXPECT_NE(passSource.find("legacyRecordingAlreadyActive"), std::string::npos);
    EXPECT_NE(passSource.find("owner.lastSubmittedIdentity = identity;"),
              std::string::npos);
    EXPECT_NE(passSource.find("m_lastSubmittedStats = (*submission)->stats;"),
              std::string::npos);
    EXPECT_NE(passSource.find("isNewestSubmittedRecording &&"), std::string::npos);
    EXPECT_NE(passSource.find("MakeRHITextureAccessSnapshot(RHIResourceState::Undefined)"),
              std::string::npos);
    EXPECT_NE(passSource.find("std::vector<HistorySlot> slots;"),
              std::string::npos);
    const auto expectImportedTextureClass =
        [&passSource](std::string_view diagnosticName,
                      std::string_view resourceClass)
    {
        const size_t namePosition = passSource.find(diagnosticName);
        ASSERT_NE(namePosition, std::string::npos);
        const size_t classPosition = passSource.find(resourceClass, namePosition);
        ASSERT_NE(classPosition, std::string::npos);
        EXPECT_LT(classPosition, namePosition + 160u);
    };
    for (const std::string_view historyName : {
             "\"RayTracedShadowHistoryMaskRead\"",
             "\"RayTracedShadowHistoryDepthRead\"",
             "\"RayTracedShadowHistoryNormalRead\"",
             "\"RayTracedShadowHistoryMaskWrite\"",
             "\"RayTracedShadowHistoryDepthWrite\"",
             "\"RayTracedShadowHistoryNormalWrite\""})
    {
        expectImportedTextureClass(
            historyName, "RGImportedResourceClass::History");
    }
    for (const std::string_view fallbackName : {
             "\"RayTracedShadowFallbackHistoryMask\"",
             "\"RayTracedShadowFallbackHistoryDepth\"",
             "\"RayTracedShadowFallbackHistoryNormal\""})
    {
        expectImportedTextureClass(
            fallbackName, "RGImportedResourceClass::Persistent");
    }
    EXPECT_NE(passSource.find("recordedGraph->GetRealizedAccess(reservation->shadowMaskHandle)"),
              std::string::npos);
    const auto applyRayTracingBudget = sceneRendererSource.find(
        "void SceneRenderer::ApplyRayTracingBudget(ShadowPassConfig& shadowConfig,");
    const auto refreshShadowDiagnostics = sceneRendererSource.find(
        "shadow->RefreshCompletionDiagnostics();", applyRayTracingBudget);
    const auto dispatchBudget = sceneRendererSource.find(
        "m_rayTracingFrameOwner->ApplyBudget(", applyRayTracingBudget);
    const auto readPreviousShadowStats = sceneRendererSource.find(
        "GetRayTracedShadowStats(), GetRayTracedReflectionStats(),", dispatchBudget);
    ASSERT_NE(applyRayTracingBudget, std::string::npos);
    ASSERT_NE(refreshShadowDiagnostics, std::string::npos);
    ASSERT_NE(dispatchBudget, std::string::npos);
    ASSERT_NE(readPreviousShadowStats, std::string::npos);
    EXPECT_LT(refreshShadowDiagnostics, dispatchBudget);
    EXPECT_LT(dispatchBudget, readPreviousShadowStats);
    EXPECT_NE(passHeader.find("uint32 samplesPerPixel = 1;"), std::string::npos);
    EXPECT_NE(passHeader.find("uint64 dispatchPixelCount = 0;"), std::string::npos);
    EXPECT_NE(passHeader.find("uint64 estimatedRayCount = 0;"), std::string::npos);
    EXPECT_NE(passSource.find("std::vector<RHITextureViewRef> materialTextureViews;"),
              std::string::npos);
    EXPECT_NE(passSource.find("struct HistorySlot"), std::string::npos);
    EXPECT_NE(passSource.find("AppendHistorySlot(owner, device)"), std::string::npos);
    EXPECT_EQ(passSource.find("RVX_MAX_FRAME_COUNT + 1"), std::string::npos);
    EXPECT_NE(passSource.find("RGTextureHandle velocityHandle{};"), std::string::npos);
    EXPECT_EQ(passHeader.find("m_fallbackVelocityTexture"), std::string::npos);
    EXPECT_NE(passHeader.find("bool CreateFrameFallbackTextures(RayTracedShadowFrameState& state) const;"), std::string::npos);
    EXPECT_NE(passSource.find("GetRayTracedShadowPipeline()"), std::string::npos);
    EXPECT_NE(passSource.find("GetRayTracedShadowShaderTable()"), std::string::npos);
    EXPECT_NE(passSource.find("EnsureHistoryTextures(*state->historyOwner,"), std::string::npos);
    EXPECT_NE(passSource.find("stats.historyReset = stats.historyReset || resetRequested || configChanged;"), std::string::npos);
    EXPECT_NE(passSource.find("stats.historyRecreated = true;"), std::string::npos);
    EXPECT_NE(passSource.find("ShadowHistoryConfigChanged(owner.lastHistoryConfig, config)"),
              std::string::npos);
    EXPECT_NE(passSource.find("stats.historyConfigChanged = configChanged;"), std::string::npos);
    EXPECT_NE(passSource.find("owner.lastHistoryConfig = reservation->config;"), std::string::npos);
    EXPECT_NE(passSource.find("owner.lastHistoryConfigValid = true;"), std::string::npos);
    EXPECT_NE(passSource.find("stats.historyResolutionChanged = resolutionChanged;"),
              std::string::npos);
    EXPECT_NE(passSource.find("reservation->historyAvailable = reusableHistory;"), std::string::npos);
    EXPECT_NE(passSource.find("viewCache->InvalidateTexture(slot.mask.Get())"), std::string::npos);
    const auto shadowOnAdd = passSource.find("void RayTracedShadowPass::OnAdd(IRHIDevice* device)");
    ASSERT_NE(shadowOnAdd, std::string::npos);
    const auto shadowDeviceChange = passSource.find("if (m_device != device)", shadowOnAdd);
    ASSERT_NE(shadowDeviceChange, std::string::npos);
    const auto shadowResetHistoryOnDeviceChange = passSource.find("ResetHistoryTextures(*m_historyOwner, m_viewCache);", shadowDeviceChange);
    const auto shadowDeviceAssign = passSource.find("m_device = device;", shadowDeviceChange);
    ASSERT_NE(shadowResetHistoryOnDeviceChange, std::string::npos);
    ASSERT_NE(shadowDeviceAssign, std::string::npos);
    EXPECT_LT(shadowResetHistoryOnDeviceChange, shadowDeviceAssign);
    EXPECT_EQ(passSource.find("m_retainedDescriptorSets"), std::string::npos);
    EXPECT_NE(passSource.find("context.RetainSubmissionResource("), std::string::npos);
    EXPECT_NE(passSource.find("state->execution.view.resetTemporalHistory"), std::string::npos);
    EXPECT_NE(passSource.find("owner.historyValid = false;"), std::string::npos);
    EXPECT_NE(passSource.find("owner.historyViewValid = false;"), std::string::npos);
    EXPECT_EQ(passSource.find("view.renderGraph->"), std::string::npos);
    EXPECT_NE(passSource.find("shadowMask, RHIResourceState::ShaderResource"),
              std::string::npos);
    EXPECT_NE(passSource.find("RayTracedShadowDepthHistory"), std::string::npos);
    EXPECT_NE(passSource.find("RayTracedShadowNormalHistory"), std::string::npos);
    EXPECT_NE(passSource.find("historyDepthWrite, RHIResourceState::ShaderResource"),
              std::string::npos);
    EXPECT_NE(passSource.find("historyNormalWrite, RHIResourceState::ShaderResource"),
              std::string::npos);
    EXPECT_NE(passSource.find("data->shadowMaskViewHandle = declareView("), std::string::npos);
    EXPECT_NE(passSource.find("data->depthViewHandle = declareView("),
              std::string::npos);
    EXPECT_NE(passSource.find("state->stats.velocityAvailable = state->execution.view.velocityTarget.IsValid();"), std::string::npos);
    EXPECT_NE(passSource.find("state->stats.samplesPerPixel = std::clamp(state->config.rayTracedSamplesPerPixel, 1u, 8u);"),
              std::string::npos);
    EXPECT_NE(passSource.find("TryGetRHIRayTracingDispatchRayCount(state->stats.width, state->stats.height, 1, state->stats.dispatchPixelCount)"),
              std::string::npos);
    EXPECT_NE(passSource.find("TryMultiplyRHIRayTracingCount(state->stats.dispatchPixelCount"),
              std::string::npos);
    EXPECT_NE(passSource.find("RVX_RAY_TRACED_SHADOW_TIMING_QUERY_COUNT_PER_FRAME = 2"),
              std::string::npos);
    EXPECT_NE(passSource.find("queryDesc.count = RVX_RAY_TRACED_SHADOW_TIMING_QUERY_COUNT_PER_FRAME;"),
              std::string::npos);
    EXPECT_NE(passSource.find("queryDesc.debugName = \"RayTracedShadowTimingQueries\";"), std::string::npos);
    EXPECT_NE(passSource.find("RVX_RAY_TRACED_SHADOW_TIMING_READBACK_BYTES = sizeof(uint64) * 2"),
              std::string::npos);
    EXPECT_NE(passSource.find("status == GPUCompletionStatus::Completed ||\n                status == GPUCompletionStatus::CompatibilityWaitIdle"),
              std::string::npos);
    EXPECT_NE(passSource.find("readbackDesc.usage = RHIBufferUsage::CopyDst;"), std::string::npos);
    EXPECT_NE(passSource.find("readbackDesc.memoryType = RHIMemoryType::Readback;"), std::string::npos);
    EXPECT_NE(passSource.find("readbackDesc.debugName = \"RayTracedShadowTimingReadback\";"), std::string::npos);
    EXPECT_NE(passSource.find("data->stats.gpuTimingSupported = data->timingQueryPool != nullptr;"), std::string::npos);
    EXPECT_NE(passSource.find("data->stats.gpuTimingReadbackBufferAvailable = data->timingReadbackBuffer != nullptr;"),
              std::string::npos);
    EXPECT_NE(passSource.find("data->stats.gpuTimingReadbackBufferCount ="),
              std::string::npos);
    EXPECT_NE(passSource.find("data->stats.gpuTimingReadbackBytes = data->timingReadbackBuffer"),
              std::string::npos);
    EXPECT_NE(passSource.find("data->stats.gpuTimingReadbackFrameIndex = RVX_INVALID_INDEX;"),
              std::string::npos);
    EXPECT_TRUE(SourceContainsInOrder(passSource, {
        "const bool timingStarted = data->timingQueryPool &&",
        "ctx.GetQueueType() == RHICommandQueueType::Graphics &&",
        "ctx.TryResetQueries(data->timingQueryPool.Get(),\n"
        "                        data->stats.gpuTimingStartQueryIndex,\n"
        "                        RVX_RAY_TRACED_SHADOW_TIMING_QUERY_COUNT_PER_FRAME) &&",
        "ctx.TryWriteTimestamp(data->timingQueryPool.Get(),\n"
        "                        data->stats.gpuTimingStartQueryIndex);",
        "ctx.DispatchRays(dispatchDesc);",
        "if (timingStarted &&\n"
        "                    ctx.TryWriteTimestamp(data->timingQueryPool.Get(), data->stats.gpuTimingEndQueryIndex))",
        "data->stats.gpuTimingQueriesRecorded = true;",
        "if (data->timingReadbackBuffer &&\n"
        "                        ctx.TryResolveQueries(data->timingQueryPool.Get(),\n"
        "                            data->stats.gpuTimingStartQueryIndex,\n"
        "                            RVX_RAY_TRACED_SHADOW_TIMING_QUERY_COUNT_PER_FRAME,\n"
        "                            data->timingReadbackBuffer.Get(), 0))",
        "data->stats.gpuTimingResolveRecorded = true;",
        "data->reservation->timingResolveRecorded = true;",
    }));
    EXPECT_NE(passSource.find("PollCompletedTimingSamples();"), std::string::npos);
    EXPECT_NE(passSource.find("m_lastSubmittedStats.gpuTimingElapsedMs = static_cast<float32>("), std::string::npos);
    EXPECT_NE(passSource.find("const RGTextureHandle velocityHandle = view.velocityTarget.IsValid()"),
              std::string::npos);
    EXPECT_NE(passSource.find("context.GetTextureView(\n                    data->depthViewHandle)"), std::string::npos);
    EXPECT_NE(passSource.find("context.GetTexture(data->velocityHandle)"),
              std::string::npos);
    EXPECT_NE(passSource.find("bool RayTracedShadowPass::CreateFrameFallbackTextures("), std::string::npos);
    EXPECT_NE(passSource.find("RHIFormat::RG16_FLOAT, RHITextureUsage::ShaderResource"), std::string::npos);
    EXPECT_NE(passSource.find("RayTracedShadowFallbackVelocity"), std::string::npos);
    EXPECT_NE(passSource.find("data->fallbackVelocityTexture,\n                        RHIResourceState::Undefined"), std::string::npos);
    EXPECT_NE(passSource.find("data->velocityViewHandle"), std::string::npos);
    EXPECT_NE(passSource.find("data->historyReadViewHandle"), std::string::npos);
    EXPECT_NE(passSource.find("data->historyDepthReadViewHandle"), std::string::npos);
    EXPECT_NE(passSource.find("data->historyDepthWriteViewHandle"), std::string::npos);
    EXPECT_NE(passSource.find("data->historyNormalReadViewHandle"), std::string::npos);
    EXPECT_NE(passSource.find("data->historyNormalWriteViewHandle"), std::string::npos);
    EXPECT_NE(passSource.find("CreateFrameConstantBuffer(*state)"), std::string::npos);
    EXPECT_NE(passSource.find("UpdateConstants(*data)"), std::string::npos);
    EXPECT_NE(passSource.find("descriptorDesc.BindAccelerationStructure(RTShadowBindings::RVX_RT_SHADOW_TLAS_BINDING, data->tlas.Get());"), std::string::npos);
    EXPECT_NE(passSource.find("descriptorDesc.BindTexture(RTShadowBindings::RVX_RT_SHADOW_OUTPUT_MASK_BINDING, shadowMaskUAV);"), std::string::npos);
    EXPECT_NE(passSource.find("descriptorDesc.BindTexture(RTShadowBindings::RVX_RT_SHADOW_SCENE_DEPTH_BINDING, depthSRV);"), std::string::npos);
    EXPECT_NE(passSource.find("descriptorDesc.BindBuffer(RTShadowBindings::RVX_RT_SHADOW_CONSTANTS_BINDING,"), std::string::npos);
    EXPECT_NE(passSource.find("descriptorDesc.BindTexture(RTShadowBindings::RVX_RT_SHADOW_PREVIOUS_MASK_BINDING, previousShadowMaskSRV);"), std::string::npos);
    EXPECT_NE(passSource.find("descriptorDesc.BindTexture(RTShadowBindings::RVX_RT_SHADOW_PREVIOUS_DEPTH_BINDING, previousDepthHistorySRV);"), std::string::npos);
    EXPECT_NE(passSource.find("descriptorDesc.BindTexture(RTShadowBindings::RVX_RT_SHADOW_OUTPUT_DEPTH_BINDING, currentDepthHistoryUAV);"), std::string::npos);
    EXPECT_NE(passSource.find("descriptorDesc.BindTexture(RTShadowBindings::RVX_RT_SHADOW_PREVIOUS_NORMAL_BINDING, previousNormalHistorySRV);"), std::string::npos);
    EXPECT_NE(passSource.find("descriptorDesc.BindTexture(RTShadowBindings::RVX_RT_SHADOW_OUTPUT_NORMAL_BINDING, currentNormalHistoryUAV);"), std::string::npos);
    EXPECT_NE(passSource.find("state->materialMetadata = RHIBufferRef(m_sceneManager->GetInstanceMaterialMetadataBuffer());"),
              std::string::npos);
    EXPECT_NE(passSource.find("state->materialTextureViews.emplace_back(view);"), std::string::npos);
    EXPECT_NE(passSource.find("data->stats.resourceViewsAvailable = true;"), std::string::npos);
    EXPECT_NE(passSource.find("descriptorDesc.BindBuffer(RTShadowBindings::RVX_RT_SHADOW_ALPHA_METADATA_BINDING, data->alphaMetadata.Get());"), std::string::npos);
    EXPECT_NE(passSource.find("RHITextureView* alphaFallback"), std::string::npos);
    EXPECT_NE(passSource.find("index < data->alphaTextureViews.size()"),
              std::string::npos);
    EXPECT_NE(passSource.find("index < data->alphaIndexBuffers.size()"),
              std::string::npos);
    EXPECT_NE(passSource.find(": data->alphaMetadata.Get();"), std::string::npos);
    EXPECT_NE(passSource.find("descriptorDesc.BindBuffer(RTShadowBindings::RVX_RT_SHADOW_MATERIAL_METADATA_BINDING, data->materialMetadata.Get());"), std::string::npos);
    EXPECT_NE(passSource.find("RHITextureView* materialFallback"), std::string::npos);
    EXPECT_NE(passSource.find("index < data->materialTextureViews.size()"),
              std::string::npos);
    EXPECT_NE(passSource.find("descriptorDesc.BindTexture(RTShadowBindings::RVX_RT_SHADOW_SCENE_VELOCITY_BINDING, velocitySRV);"), std::string::npos);
    EXPECT_NE(passSource.find("data->stats.descriptorSetAvailable = true;"), std::string::npos);
    const auto shadowResourceViewsReady = passSource.find("data->stats.resourceViewsAvailable = true;");
    const auto shadowCreateDescriptorSet = passSource.find("data->descriptorDevice->CreateDescriptorSet(descriptorDesc);");
    const auto shadowDescriptorSetReady = passSource.find("data->stats.descriptorSetAvailable = true;");
    const auto shadowSetPipeline = passSource.find("ctx.SetPipeline(data->pipeline.Get());");
    ASSERT_NE(shadowResourceViewsReady, std::string::npos);
    ASSERT_NE(shadowCreateDescriptorSet, std::string::npos);
    ASSERT_NE(shadowDescriptorSetReady, std::string::npos);
    ASSERT_NE(shadowSetPipeline, std::string::npos);
    EXPECT_LT(shadowResourceViewsReady, shadowCreateDescriptorSet);
    EXPECT_LT(shadowCreateDescriptorSet, shadowDescriptorSetReady);
    EXPECT_LT(shadowDescriptorSetReady, shadowSetPipeline);
    EXPECT_NE(passSource.find("m_sceneManager->GetInstanceMaterialTextureTable()"), std::string::npos);
    EXPECT_NE(passSource.find("state.config.rayTracedTemporalAccumulation"), std::string::npos);
    EXPECT_NE(passSource.find("state.config.rayTracedLightAngularRadius"), std::string::npos);
    EXPECT_NE(passSource.find("state.config.rayTracedTemporalBlendFactor"), std::string::npos);
    EXPECT_NE(passSource.find("state.config.rayTracedHistoryDepthThreshold"), std::string::npos);
    EXPECT_NE(passSource.find("state.config.rayTracedHistoryNormalThreshold"), std::string::npos);
    EXPECT_NE(passSource.find("state.config.rayTracedHistoryVelocityRejectionScale"), std::string::npos);
    EXPECT_NE(passSource.find("state.execution.view.velocityTarget.IsValid() ? 1.0f : 0.0f"), std::string::npos);
    EXPECT_NE(passSource.find("ClampFiniteNonNegative(state.config.rayTracedHistoryVelocityRejectionScale, 8.0f)"),
              std::string::npos);
    EXPECT_NE(passSource.find("state.config.rayTracedInstanceMask"), std::string::npos);
    EXPECT_NE(passSource.find("constants.previousViewProjection = state.reservation->historyViewValid"),
              std::string::npos);
    EXPECT_NE(passSource.find("historyReprojectionParams"), std::string::npos);
    EXPECT_NE(passSource.find("softShadowParams"), std::string::npos);
    EXPECT_NE(passSource.find("rayOptions"), std::string::npos);
    EXPECT_NE(passSource.find("std::min<uint32>(state.config.rayTracedInstanceMask, 0xFFu)"),
              std::string::npos);
    EXPECT_NE(passSource.find("static_cast<float32>(state.stats.samplesPerPixel)"),
              std::string::npos);
    EXPECT_NE(passSource.find("view.frameNumber & 0x00FFFFFFull"), std::string::npos);
    EXPECT_NE(passSource.find("ctx.DispatchRays(dispatchDesc);"), std::string::npos);
    EXPECT_NE(viewDataHeader.find("bool resetTemporalHistory = false;"), std::string::npos);

    const std::string shadowPassHeader =
        ReadTextFile(renderRoot / "Include" / "Render" / "Passes" / "ShadowPass.h");
    EXPECT_NE(shadowPassHeader.find("bool rayTracedTemporalAccumulation = true;"), std::string::npos);
    EXPECT_NE(shadowPassHeader.find("float rayTracedLightAngularRadius = 0.00465f;"), std::string::npos);
    EXPECT_NE(shadowPassHeader.find("uint32_t rayTracedSamplesPerPixel = 1;"), std::string::npos);
    EXPECT_NE(shadowPassHeader.find("float rayTracedTemporalBlendFactor = 0.75f;"), std::string::npos);
    EXPECT_NE(shadowPassHeader.find("float rayTracedHistoryDepthThreshold = 0.01f;"), std::string::npos);
    EXPECT_NE(shadowPassHeader.find("float rayTracedHistoryNormalThreshold = 0.85f;"), std::string::npos);
    EXPECT_NE(shadowPassHeader.find("float rayTracedHistoryVelocityRejectionScale = 8.0f;"), std::string::npos);
    EXPECT_NE(shadowPassHeader.find("uint32_t rayTracedInstanceMask = 0xFF;"), std::string::npos);

    EXPECT_NE(pipelineHeader.find("GetRayTracedShadowPipeline()"), std::string::npos);
    EXPECT_NE(pipelineHeader.find("GetRayTracedShadowShaderTable()"), std::string::npos);
    EXPECT_NE(pipelineHeader.find("GetRayTracedShadowSetLayout()"), std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("m_rayTracedShadowAnyHitShader"), std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("m_rayTracedShadowAnyHitCompileResult"), std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("RayTracing/RayTracedShadow.hlsl"), std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("CreateRayTracedShadowPipelineLayout()"), std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("anyHitDesc.entryPoint = \"ShadowAnyHit\""), std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("anyHitDesc.stage = RHIShaderStage::AnyHit"), std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("RHIBindingType::AccelerationStructure"), std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("RHIBindingType::StorageTexture"), std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("setLayoutDesc.AddBinding(RTShadowBindings::RVX_RT_SHADOW_SCENE_DEPTH_BINDING, RHIBindingType::SampledTexture"),
              std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("setLayoutDesc.AddBinding(RTShadowBindings::RVX_RT_SHADOW_CONSTANTS_BINDING, RHIBindingType::UniformBuffer"),
              std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("setLayoutDesc.AddBinding(RTShadowBindings::RVX_RT_SHADOW_PREVIOUS_MASK_BINDING, RHIBindingType::SampledTexture"),
              std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("setLayoutDesc.AddBinding(RTShadowBindings::RVX_RT_SHADOW_PREVIOUS_DEPTH_BINDING, RHIBindingType::SampledTexture"),
              std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("setLayoutDesc.AddBinding(RTShadowBindings::RVX_RT_SHADOW_OUTPUT_DEPTH_BINDING, RHIBindingType::StorageTexture"),
              std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("setLayoutDesc.AddBinding(RTShadowBindings::RVX_RT_SHADOW_PREVIOUS_NORMAL_BINDING, RHIBindingType::SampledTexture"),
              std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("setLayoutDesc.AddBinding(RTShadowBindings::RVX_RT_SHADOW_OUTPUT_NORMAL_BINDING, RHIBindingType::StorageTexture"),
              std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("setLayoutDesc.AddBinding(RTShadowBindings::RVX_RT_SHADOW_ALPHA_METADATA_BINDING, RHIBindingType::ShaderResourceBuffer"),
              std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("setLayoutDesc.AddBinding(RTShadowBindings::RVX_RT_SHADOW_ALPHA_TEXTURES_BINDING, RHIBindingType::SampledTexture"),
              std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("setLayoutDesc.AddBinding(RTShadowBindings::RVX_RT_SHADOW_ALPHA_INDEX_BUFFERS_BINDING, RHIBindingType::ShaderResourceBuffer"),
              std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("setLayoutDesc.AddBinding(RTShadowBindings::RVX_RT_SHADOW_ALPHA_UV_BUFFERS_BINDING, RHIBindingType::ShaderResourceBuffer"),
              std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("setLayoutDesc.AddBinding(RTShadowBindings::RVX_RT_SHADOW_MATERIAL_METADATA_BINDING, RHIBindingType::ShaderResourceBuffer"),
              std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("setLayoutDesc.AddBinding(RTShadowBindings::RVX_RT_SHADOW_MATERIAL_TEXTURES_BINDING, RHIBindingType::SampledTexture"),
              std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("setLayoutDesc.AddBinding(RTShadowBindings::RVX_RT_SHADOW_SCENE_VELOCITY_BINDING, RHIBindingType::SampledTexture"),
              std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("CreateRayTracedShadowPipeline()"), std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("shaderTableDesc.rayTracingPipelineOwner = m_rayTracedShadowPipeline;"),
              std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("RHIRayTracingShaderGroupType::TrianglesHitGroup"), std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("hitGroup.anyHitShader = m_rayTracedShadowAnyHitShader.Get();"),
              std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("shaderTableDesc.rayGenerationRecords.push_back({0});"), std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("shaderTableDesc.missRecords.push_back({1});"), std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("shaderTableDesc.hitGroupRecords.push_back({2});"), std::string::npos);

    EXPECT_NE(shaderSource.find("#include \"RayTracingResourceBindings.hlsli\""), std::string::npos);
    EXPECT_NE(shaderSource.find("#include \"RayTracingSceneMetadata.hlsli\""), std::string::npos);
    EXPECT_NE(shaderSource.find("[shader(\"raygeneration\")]"), std::string::npos);
    EXPECT_NE(shaderSource.find("TraceRay(gScene"), std::string::npos);
    EXPECT_NE(shaderSource.find("RWTexture2D<float> gShadowMask"), std::string::npos);
    EXPECT_NE(shaderSource.find("Texture2D<float> gSceneDepth : register(RVX_RT_SHADOW_SCENE_DEPTH_REGISTER, space0);"), std::string::npos);
    EXPECT_NE(shaderSource.find("Texture2D<float> gPreviousShadowMask : register(RVX_RT_SHADOW_PREVIOUS_MASK_REGISTER, space0);"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("Texture2D<float> gPreviousDepthHistory : register(RVX_RT_SHADOW_PREVIOUS_DEPTH_REGISTER, space0);"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("RWTexture2D<float> gCurrentDepthHistory : register(RVX_RT_SHADOW_OUTPUT_DEPTH_REGISTER, space0);"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("Texture2D<float4> gPreviousNormalHistory : register(RVX_RT_SHADOW_PREVIOUS_NORMAL_REGISTER, space0);"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("RWTexture2D<float4> gCurrentNormalHistory : register(RVX_RT_SHADOW_OUTPUT_NORMAL_REGISTER, space0);"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("StructuredBuffer<RayTracingInstanceAlphaMetadata> gInstanceAlphaMetadata : register(RVX_RT_SHADOW_ALPHA_METADATA_REGISTER, space0);"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("Texture2D<float4> gAlphaBaseColorTextures[RT_MAX_ALPHA_TEXTURES] : register(RVX_RT_SHADOW_ALPHA_TEXTURES_REGISTER, space0);"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("ByteAddressBuffer gAlphaIndexBuffers[RT_MAX_ALPHA_GEOMETRY_BUFFERS] : register(RVX_RT_SHADOW_ALPHA_INDEX_BUFFERS_REGISTER, space0);"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("ByteAddressBuffer gAlphaUVBuffers[RT_MAX_ALPHA_GEOMETRY_BUFFERS] : register(RVX_RT_SHADOW_ALPHA_UV_BUFFERS_REGISTER, space0);"),
              std::string::npos);
    EXPECT_NE(metadataSource.find("struct RayTracingInstanceAlphaMetadata"), std::string::npos);
    EXPECT_NE(metadataSource.find("struct RayTracingInstanceMaterialMetadata"), std::string::npos);
    EXPECT_NE(shaderSource.find("StructuredBuffer<RayTracingInstanceMaterialMetadata> gInstanceMaterialMetadata : register(RVX_RT_SHADOW_MATERIAL_METADATA_REGISTER, space0);"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("Texture2D<float4> gMaterialTextures[RT_MAX_MATERIAL_TEXTURES] : register(RVX_RT_SHADOW_MATERIAL_TEXTURES_REGISTER, space0);"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("Texture2D<float2> gSceneVelocity : register(RVX_RT_SHADOW_SCENE_VELOCITY_REGISTER, space0);"),
              std::string::npos);
    EXPECT_NE(metadataSource.find("struct RayTracingMaterialTextureSamplingMetadata"), std::string::npos);
    EXPECT_NE(metadataSource.find("float2 UVOffset;"), std::string::npos);
    EXPECT_NE(metadataSource.find("float2 UVScale;"), std::string::npos);
    EXPECT_NE(metadataSource.find("float UVRotation;"), std::string::npos);
    EXPECT_NE(metadataSource.find("uint SamplerFlags;"), std::string::npos);
    EXPECT_NE(shaderSource.find("static const uint RT_MAX_MATERIAL_TEXTURES = RVX_RT_SHADOW_MAX_MATERIAL_TEXTURES;"), std::string::npos);
    EXPECT_NE(metadataSource.find("static const uint RT_MATERIAL_ALPHA_TEST = 1u << 0;"), std::string::npos);
    EXPECT_NE(metadataSource.find("static const uint RT_MATERIAL_SHADOW_CASTER = 1u << 8;"),
              std::string::npos);
    EXPECT_NE(metadataSource.find("float4 BaseColorFactor;"), std::string::npos);
    EXPECT_NE(metadataSource.find("float4 EmissiveFactor;"), std::string::npos);
    EXPECT_NE(metadataSource.find("float4 MaterialFactors; // x: metallic, y: roughness, z: alpha cutoff, w: normal scale"),
              std::string::npos);
    EXPECT_NE(metadataSource.find("uint BaseColorTextureTableIndex;"), std::string::npos);
    EXPECT_NE(metadataSource.find("uint MetallicRoughnessTextureTableIndex;"), std::string::npos);
    EXPECT_NE(metadataSource.find("uint NormalTextureTableIndex;"), std::string::npos);
    EXPECT_NE(metadataSource.find("uint EmissiveTextureTableIndex;"), std::string::npos);
    EXPECT_NE(metadataSource.find("RayTracingMaterialTextureSamplingMetadata BaseColorTextureSampling;"),
              std::string::npos);
    EXPECT_NE(metadataSource.find("RayTracingMaterialTextureSamplingMetadata MetallicRoughnessTextureSampling;"),
              std::string::npos);
    EXPECT_NE(metadataSource.find("RayTracingMaterialTextureSamplingMetadata NormalTextureSampling;"),
              std::string::npos);
    EXPECT_NE(metadataSource.find("RayTracingMaterialTextureSamplingMetadata EmissiveTextureSampling;"),
              std::string::npos);
    EXPECT_NE(metadataSource.find("uint BaseColorTextureTableIndex;"), std::string::npos);
    EXPECT_NE(metadataSource.find("uint IndexBufferTableIndex;"), std::string::npos);
    EXPECT_NE(metadataSource.find("uint BaseColorSamplerFlags;"), std::string::npos);
    EXPECT_NE(metadataSource.find("uint NormalBufferTableIndex;"), std::string::npos);
    EXPECT_NE(metadataSource.find("uint TangentBufferTableIndex;"), std::string::npos);
    EXPECT_NE(metadataSource.find("float2 BaseColorUVOffset;"), std::string::npos);
    EXPECT_NE(metadataSource.find("float2 BaseColorUVScale;"), std::string::npos);
    EXPECT_NE(metadataSource.find("float BaseColorUVRotation;"), std::string::npos);
    EXPECT_NE(shaderSource.find("uint LoadAlphaIndex"), std::string::npos);
    EXPECT_NE(shaderSource.find("float2 TransformAlphaUV"), std::string::npos);
    EXPECT_NE(shaderSource.find("float SampleAlphaTexture"), std::string::npos);
    EXPECT_NE(shaderSource.find("float SampleMaterialBaseColorAlpha"), std::string::npos);
    EXPECT_NE(shaderSource.find("LoadMaterialBaseColorAlphaTexel"), std::string::npos);
    EXPECT_NE(shaderSource.find("WrapAlphaCoordinate"), std::string::npos);
    EXPECT_NE(metadataSource.find("RT_ALPHA_MAG_NEAREST"), std::string::npos);
    EXPECT_NE(metadataSource.find("RT_ALPHA_WRAP_T_MIRROR"), std::string::npos);
    EXPECT_NE(metadataSource.find("RT_ALPHA_INDEX_FORMAT_UINT16"), std::string::npos);
    EXPECT_NE(metadataSource.find("RT_ALPHA_HAS_NORMAL_BUFFER"), std::string::npos);
    EXPECT_NE(metadataSource.find("RT_ALPHA_HAS_TANGENT_BUFFER"), std::string::npos);
    EXPECT_NE(shaderSource.find("PrimitiveIndex() * 3u"), std::string::npos);
    EXPECT_NE(shaderSource.find("attributes.barycentrics"), std::string::npos);
    EXPECT_NE(shaderSource.find(".Load(int3(texel, 0)).a"), std::string::npos);
    EXPECT_NE(shaderSource.find("const RayTracingInstanceMaterialMetadata material = gInstanceMaterialMetadata[instanceId];"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("material.BaseColorFactor.a"), std::string::npos);
    EXPECT_NE(shaderSource.find("material.MaterialFactors.z"), std::string::npos);
    EXPECT_NE(shaderSource.find("canSampleMaterialBaseColor"), std::string::npos);
    EXPECT_NE(shaderSource.find("SampleMaterialBaseColorAlpha(material.BaseColorTextureTableIndex, alpha, uv)"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("cbuffer RayTracedShadowConstants : register(RVX_RT_SHADOW_CONSTANTS_REGISTER, space0)"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("float4x4 gPreviousViewProjection;"), std::string::npos);
    EXPECT_NE(shaderSource.find("float4 gHistoryReprojectionParams;"), std::string::npos);
    EXPECT_NE(shaderSource.find("z: velocity available, w: velocity rejection scale"), std::string::npos);
    EXPECT_NE(shaderSource.find("float4 gSoftShadowParams;"), std::string::npos);
    EXPECT_NE(shaderSource.find("float4 gRayOptions;"), std::string::npos);
    EXPECT_NE(shaderSource.find("uint HashUInt(uint value)"), std::string::npos);
    EXPECT_NE(shaderSource.find("float RandomFloat01(uint seed)"), std::string::npos);
    EXPECT_NE(shaderSource.find("float3 BuildSoftShadowRayDirection(float3 lightDirection, uint2 pixel, uint sampleIndex)"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("float TraceShadowVisibility"), std::string::npos);
    EXPECT_NE(shaderSource.find("((uint)gRayOptions.x) & 0xFFu"), std::string::npos);
    EXPECT_NE(shaderSource.find("sqrt(u0) * tan(min(angularRadius"), std::string::npos);
    EXPECT_NE(shaderSource.find("sampleIndex * 0x9e3779b9u"), std::string::npos);
    EXPECT_NE(shaderSource.find("TryReconstructWorldNormal"), std::string::npos);
    EXPECT_NE(shaderSource.find("EncodeNormalHistory"), std::string::npos);
    EXPECT_NE(shaderSource.find("DecodeNormalHistory"), std::string::npos);
    EXPECT_NE(shaderSource.find("bool TryLoadReprojectedHistory"), std::string::npos);
    EXPECT_NE(shaderSource.find("float ComputeVelocityHistoryWeight(uint2 pixel)"), std::string::npos);
    EXPECT_NE(shaderSource.find("gSceneVelocity.Load(int3(pixel, 0)).xy"), std::string::npos);
    EXPECT_NE(shaderSource.find("return saturate(1.0f - length(velocityNdc) * velocityRejectionScale);"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("mul(gPreviousViewProjection"), std::string::npos);
    EXPECT_NE(shaderSource.find("gPreviousDepthHistory.Load"), std::string::npos);
    EXPECT_NE(shaderSource.find("gCurrentDepthHistory[pixel] = depth;"), std::string::npos);
    EXPECT_NE(shaderSource.find("gPreviousNormalHistory.Load"), std::string::npos);
    EXPECT_NE(shaderSource.find("gCurrentNormalHistory[pixel] = EncodeNormalHistory"), std::string::npos);
    EXPECT_NE(shaderSource.find("dot(previousNormal, currentNormal)"), std::string::npos);
    EXPECT_NE(shaderSource.find("const uint sampleCount = min(max((uint)gSoftShadowParams.z, 1u), 8u);"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("for (uint sampleIndex = 0u; sampleIndex < sampleCount; ++sampleIndex)"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("const float velocityHistoryWeight = ComputeVelocityHistoryWeight(pixel);"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("const float historyWeight = saturate(gDepthAndBiasParams.w) * velocityHistoryWeight;"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("lerp(visibility, previousVisibility, historyWeight)"), std::string::npos);
    EXPECT_NE(shaderSource.find("BuildSoftShadowRayDirection(baseRayDirection, pixel, sampleIndex)"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("visibility *= 1.0f / (float)sampleCount;"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("gDepthAndBiasParams.z > 0.5f"), std::string::npos);
    EXPECT_NE(shaderSource.find("lerp(visibility, previousVisibility"), std::string::npos);
    EXPECT_NE(shaderSource.find("ReconstructWorldPosition"), std::string::npos);
    EXPECT_NE(shaderSource.find("gSceneDepth.Load(int3(pixel, 0)).r"), std::string::npos);
    EXPECT_NE(shaderSource.find("ray.Origin = worldPosition + rayDirection * originBias;"), std::string::npos);
    EXPECT_NE(shaderSource.find("[shader(\"miss\")]"), std::string::npos);
    EXPECT_NE(shaderSource.find("[shader(\"anyhit\")]"), std::string::npos);
    EXPECT_NE(shaderSource.find("void ShadowAnyHit"), std::string::npos);
    EXPECT_NE(shaderSource.find("const uint instanceId = InstanceID();"), std::string::npos);
    EXPECT_NE(shaderSource.find("(material.Flags & RT_MATERIAL_SHADOW_CASTER) == 0u"), std::string::npos);
    EXPECT_NE(shaderSource.find("RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_FORCE_NON_OPAQUE"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("gInstanceAlphaMetadata[instanceId]"), std::string::npos);
    EXPECT_NE(shaderSource.find("IgnoreHit();"), std::string::npos);
    EXPECT_NE(shaderSource.find("[shader(\"closesthit\")]"), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, RayTracedReflectionPipelineCacheResources)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const fs::path renderRoot = FindShaderDirectory().parent_path();
    const std::string pipelineHeader = ReadTextFile(renderRoot / "Include" / "Render" / "PipelineCache.h");
    const std::string pipelineSource = ReadTextFile(renderRoot / "Private" / "PipelineCache.cpp");
    const std::string rayTracingPipelineSource = ReadTextFile(
        renderRoot / "Private" / "Pipelines" / "RayTracingPipelines.cpp");
    const std::string rayTracingPipelineHeader = ReadTextFile(
        renderRoot / "Include" / "Render" / "Pipelines" / "RayTracingPipelines.h");
    const std::string postProcessPipelineSource = ReadTextFile(
        renderRoot / "Private" / "Pipelines" / "PostProcessPipelines.cpp");
    const std::string passHeader =
        ReadTextFile(renderRoot / "Include" / "Render" / "Passes" / "RayTracedReflectionPass.h");
    const std::string passSource =
        ReadTextFile(renderRoot / "Private" / "Passes" / "RayTracedReflectionPass.cpp");
    const std::string cameraVelocityPassHeader =
        ReadTextFile(renderRoot / "Include" / "Render" / "Passes" / "CameraVelocityPass.h");
    const std::string cameraVelocityPassSource =
        ReadTextFile(renderRoot / "Private" / "Passes" / "CameraVelocityPass.cpp");
    const std::string renderPassRecordContextHeader =
        ReadTextFile(renderRoot / "Include" / "Render" / "Passes" / "RenderPassRecordContext.h");
    const std::string viewDataHeader = ReadTextFile(renderRoot / "Include" / "Render" / "Renderer" / "ViewData.h");
    const std::string compositePassHeader =
        ReadTextFile(renderRoot / "Include" / "Render" / "Passes" / "RayTracedReflectionCompositePass.h");
    const std::string compositePassSource =
        ReadTextFile(renderRoot / "Private" / "Passes" / "RayTracedReflectionCompositePass.cpp");
    const std::string denoisePassHeader =
        ReadTextFile(renderRoot / "Include" / "Render" / "Passes" / "RayTracedReflectionDenoisePass.h");
    const std::string denoisePassSource =
        ReadTextFile(renderRoot / "Private" / "Passes" / "RayTracedReflectionDenoisePass.cpp");
    const std::string shaderSource = ReadTextFile(FindShaderDirectory() / "RayTracing" / "RayTracedReflection.hlsl");
    const std::string metadataSource =
        ReadTextFile(FindShaderDirectory() / "RayTracing" / "RayTracingSceneMetadata.hlsli");
    const std::string compositeShaderSource =
        ReadTextFile(FindShaderDirectory() / "PostProcess" / "RayTracedReflectionComposite.hlsl");
    const std::string denoiseShaderSource =
        ReadTextFile(FindShaderDirectory() / "PostProcess" / "RayTracedReflectionDenoise.hlsl");
    const std::string cameraVelocityShaderSource =
        ReadTextFile(FindShaderDirectory() / "PostProcess" / "CameraVelocity.hlsl");

    EXPECT_NE(pipelineHeader.find("GetRayTracedReflectionPipeline()"), std::string::npos);
    EXPECT_NE(pipelineHeader.find("GetRayTracedReflectionShaderTable()"), std::string::npos);
    EXPECT_NE(pipelineHeader.find("GetRayTracedReflectionLayout()"), std::string::npos);
    EXPECT_NE(pipelineHeader.find("GetRayTracedReflectionSetLayout()"), std::string::npos);
    EXPECT_NE(pipelineHeader.find("GetRayTracedReflectionCompositePipeline()"), std::string::npos);
    EXPECT_NE(pipelineHeader.find("GetRayTracedReflectionCompositePipeline(RHIFormat outputFormat)"),
              std::string::npos);
    EXPECT_NE(pipelineHeader.find("GetRayTracedReflectionDenoisePipeline()"), std::string::npos);
    EXPECT_NE(pipelineHeader.find("GetRayTracedReflectionDenoisePipeline(RHIFormat outputFormat)"),
              std::string::npos);
    EXPECT_NE(pipelineHeader.find("GetCameraVelocityPipeline()"), std::string::npos);
    EXPECT_NE(pipelineHeader.find("GetCameraVelocityPipeline(RHIFormat outputFormat)"), std::string::npos);
    EXPECT_NE(pipelineHeader.find("GetRayTracedReflectionDenoiseSetLayout()"), std::string::npos);
    EXPECT_NE(rayTracingPipelineHeader.find("CreateRayTracedReflectionPipelineLayout()"), std::string::npos);
    EXPECT_NE(rayTracingPipelineHeader.find("CreateRayTracedReflectionDenoisePipelineLayout()"), std::string::npos);
    EXPECT_NE(rayTracingPipelineHeader.find("CreateRayTracedReflectionPipeline()"), std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("m_rayTracedReflectionRayGenShader"), std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("m_rayTracedReflectionClosestHitShader"), std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("m_rayTracedReflectionAnyHitShader"), std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("m_rayTracedReflectionAnyHitCompileResult"), std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("m_rayTracedReflectionShaderTable"), std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("m_rayTracedReflectionCompositeVertexShader"), std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("m_rayTracedReflectionCompositePixelShader"), std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("m_rayTracedReflectionCompositePipeline"), std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("m_rayTracedReflectionDenoiseVertexShader"), std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("m_rayTracedReflectionDenoisePixelShader"), std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("m_rayTracedReflectionDenoisePipeline"), std::string::npos);
    EXPECT_NE(pipelineHeader.find("m_cameraVelocityPixelShader"), std::string::npos);

    EXPECT_NE(rayTracingPipelineSource.find("RayTracing/RayTracedReflection.hlsl"), std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("PostProcess/RayTracedReflectionComposite.hlsl"), std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("PostProcess/RayTracedReflectionDenoise.hlsl"), std::string::npos);
    EXPECT_NE(pipelineSource.find("PostProcess/CameraVelocity.hlsl"), std::string::npos);
    EXPECT_EQ(
        pipelineSource.find("std::filesystem::exists(cameraVelocityShaderPath)"),
        std::string::npos);
    EXPECT_NE(pipelineSource.find("Failed to compile CameraVelocity pixel shader"), std::string::npos);
    EXPECT_NE(pipelineSource.find("GetCameraVelocityPipeline(RHIFormat outputFormat)"), std::string::npos);
    EXPECT_NE(pipelineSource.find(
                  "ConfigureProgram(PostProcessEffect::CameraVelocity, m_toneMappingVertexShader,\n"
                  "        m_cameraVelocityPixelShader"),
              std::string::npos);
    EXPECT_NE(pipelineSource.find("Prewarm(PostProcessEffect::CameraVelocity, format)"), std::string::npos);
    EXPECT_NE(pipelineSource.find("Acquire(PostProcessEffect::CameraVelocity, format)"), std::string::npos);
    EXPECT_NE(postProcessPipelineSource.find(
                  "{PostProcessLayout::Fullscreen, \"CameraVelocityPipeline\", \"CameraVelocity\"}"),
              std::string::npos);
    EXPECT_NE(postProcessPipelineSource.find("desc.pixelShader = program.pixel.Get();"),
              std::string::npos);
    EXPECT_NE(postProcessPipelineSource.find("desc.renderTargetFormats[0] = outputFormat;"),
              std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("ReflectionRayGen"), std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("ReflectionMiss"), std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("ReflectionClosestHit"), std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("reflectionAnyHitDesc.entryPoint = \"ReflectionAnyHit\""), std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("reflectionAnyHitDesc.stage = RHIShaderStage::AnyHit"), std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("CreateRayTracedReflectionPipelineLayout()"), std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("shaderTableDesc.rayTracingPipelineOwner = m_rayTracedReflectionPipeline;"),
              std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("setLayoutDesc.debugName = \"RayTracedReflectionSetLayout\""),
              std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("setLayoutDesc.AddBinding(RTReflectionBindings::RVX_RT_REFLECTION_TLAS_BINDING, RHIBindingType::AccelerationStructure"),
              std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("setLayoutDesc.AddBinding(RTReflectionBindings::RVX_RT_REFLECTION_OUTPUT_BINDING, RHIBindingType::StorageTexture"),
              std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("setLayoutDesc.AddBinding(RTReflectionBindings::RVX_RT_REFLECTION_MATERIAL_METADATA_BINDING, RHIBindingType::ShaderResourceBuffer"),
              std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("setLayoutDesc.AddBinding(RTReflectionBindings::RVX_RT_REFLECTION_MATERIAL_TEXTURES_BINDING, RHIBindingType::SampledTexture"),
              std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("setLayoutDesc.AddBinding(RTReflectionBindings::RVX_RT_REFLECTION_PREVIOUS_HISTORY_BINDING, RHIBindingType::SampledTexture"),
              std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("setLayoutDesc.AddBinding(RTReflectionBindings::RVX_RT_REFLECTION_OUTPUT_DEPTH_BINDING, RHIBindingType::StorageTexture"),
              std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("setLayoutDesc.AddBinding(RTReflectionBindings::RVX_RT_REFLECTION_OUTPUT_NORMAL_BINDING, RHIBindingType::StorageTexture"),
              std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("setLayoutDesc.AddBinding(RTReflectionBindings::RVX_RT_REFLECTION_GEOMETRY_METADATA_BINDING, RHIBindingType::ShaderResourceBuffer"),
              std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("setLayoutDesc.AddBinding(RTReflectionBindings::RVX_RT_REFLECTION_INDEX_BUFFERS_BINDING, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::AllRayTracing, RTReflectionBindings::RVX_RT_REFLECTION_MAX_GEOMETRY_BUFFERS)"),
              std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("setLayoutDesc.AddBinding(RTReflectionBindings::RVX_RT_REFLECTION_UV_BUFFERS_BINDING, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::AllRayTracing, RTReflectionBindings::RVX_RT_REFLECTION_MAX_GEOMETRY_BUFFERS)"),
              std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("setLayoutDesc.AddBinding(RTReflectionBindings::RVX_RT_REFLECTION_NORMAL_BUFFERS_BINDING, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::AllRayTracing, RTReflectionBindings::RVX_RT_REFLECTION_MAX_GEOMETRY_BUFFERS)"),
              std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("setLayoutDesc.AddBinding(RTReflectionBindings::RVX_RT_REFLECTION_TANGENT_BUFFERS_BINDING, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::AllRayTracing, RTReflectionBindings::RVX_RT_REFLECTION_MAX_GEOMETRY_BUFFERS)"),
              std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("setLayoutDesc.AddBinding(RTReflectionBindings::RVX_RT_REFLECTION_SCENE_VELOCITY_BINDING, RHIBindingType::SampledTexture"),
              std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("setLayoutDesc.AddBinding(RTReflectionBindings::RVX_RT_REFLECTION_EXPOSURE_STATE_BINDING, RHIBindingType::ShaderResourceBuffer"),
              std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("pipelineDesc.debugName = \"RayTracedReflectionPipeline\""),
              std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("pipelineDesc.maxPayloadSize = sizeof(Vec4) + sizeof(float);"),
              std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("hitGroup.exportName = \"ReflectionHitGroup\""), std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("hitGroup.anyHitShader = m_rayTracedReflectionAnyHitShader.Get();"),
              std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("shaderTableDesc.debugName = \"RayTracedReflectionShaderTable\""),
              std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("BuildRayTracedReflectionCompositePipelineDesc"), std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("pipelineDesc.debugName = \"RayTracedReflectionCompositePipeline\""),
              std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("BuildRayTracedReflectionDenoisePipelineDesc"), std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("setLayoutDesc.debugName = \"RayTracedReflectionDenoiseSetLayout\""),
              std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("setLayoutDesc.AddBinding(2, RHIBindingType::SampledTexture, RHIShaderStage::Pixel);"),
              std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("setLayoutDesc.AddBinding(3, RHIBindingType::SampledTexture, RHIShaderStage::Pixel);"),
              std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("pipelineDesc.debugName = \"RayTracedReflectionDenoisePipeline\""),
              std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("pipelineDesc.pipelineLayout = m_rayTracedReflectionDenoisePipelineLayout.Get();"),
              std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("pipelineDesc.blendState.renderTargets[0].srcColorBlend = RHIBlendFactor::SrcAlpha"),
              std::string::npos);
    EXPECT_NE(rayTracingPipelineSource.find("pipelineDesc.blendState.renderTargets[0].dstColorBlend = RHIBlendFactor::InvSrcAlpha"),
              std::string::npos);

    EXPECT_NE(passHeader.find("class RayTracedReflectionPass : public IRenderPass"), std::string::npos);
    EXPECT_NE(passHeader.find("struct RayTracedReflectionPassConfig"), std::string::npos);
    EXPECT_NE(passHeader.find("void SetConfig(const RayTracedReflectionPassConfig& config)"), std::string::npos);
    EXPECT_NE(passHeader.find("float resolutionScale = 1.0f;"), std::string::npos);
    EXPECT_NE(passHeader.find("uint32 samplesPerPixel = 1;"), std::string::npos);
    EXPECT_NE(passHeader.find("float intensity = 1.0f;"), std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("float maxTraceDistance = 0.0f;"),
              std::string::npos);
    EXPECT_NE(passHeader.find("float maxRoughness = 1.0f;"), std::string::npos);
    EXPECT_NE(passHeader.find("float distanceFadeStart = 0.8f;"), std::string::npos);
    EXPECT_NE(passHeader.find("float roughnessConeSpread = 1.0f;"), std::string::npos);
    EXPECT_NE(passHeader.find("float normalBias = 0.02f;"), std::string::npos);
    EXPECT_NE(passHeader.find("float rayMinT = 0.001f;"), std::string::npos);
    EXPECT_NE(passHeader.find("float fireflyClamp = 64.0f;"), std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("float temporalBlendFactor = 0.0f;"),
              std::string::npos);
    EXPECT_NE(passHeader.find("float historyDepthThreshold = 0.01f;"), std::string::npos);
    EXPECT_NE(passHeader.find("float historyNormalThreshold = 0.85f;"), std::string::npos);
    EXPECT_NE(passHeader.find("float historyLuminanceTolerance = 4.0f;"), std::string::npos);
    EXPECT_NE(passHeader.find("float historyConfidenceThreshold = 0.05f;"), std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("float historyVelocityRejectionScale = 0.0f;"),
              std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("bool gpuTimingSupported = false;"), std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("bool gpuTimingQueriesRecorded = false;"), std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("bool gpuTimingResolveRecorded = false;"), std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("bool gpuTimingReadbackBufferAvailable = false;"), std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("bool gpuTimingResultAvailable = false;"), std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("uint64 gpuTimestampFrequency = 0;"), std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("uint64 gpuTimingReadbackBytes = 0;"), std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("uint64 gpuTimingElapsedTicks = 0;"), std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("float gpuTimingElapsedMs = 0.0f;"), std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("uint32 gpuTimingReadbackBufferCount = 0;"), std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("uint32 gpuTimingReadbackFrameIndex = RVX_INVALID_INDEX;"), std::string::npos);
    EXPECT_NE(passHeader.find("RHIQueryPoolRef m_timingQueryPool;"), std::string::npos);
    EXPECT_NE(passHeader.find("std::array<RHIBufferRef, RVX_MAX_FRAME_COUNT> m_timingReadbackBuffers;"),
              std::string::npos);
    EXPECT_NE(passHeader.find("std::array<bool, RVX_MAX_FRAME_COUNT> m_timingReadbackValid{};"),
              std::string::npos);
    EXPECT_NE(passHeader.find("float distanceFadeStart = 0.8f;"), std::string::npos);
    EXPECT_NE(passHeader.find("uint32 samplesPerPixel = 1;"), std::string::npos);
    EXPECT_NE(passHeader.find("float roughnessConeSpread = 1.0f;"), std::string::npos);
    EXPECT_NE(passHeader.find("float normalBias = 0.02f;"), std::string::npos);
    EXPECT_NE(passHeader.find("float rayMinT = 0.001f;"), std::string::npos);
    EXPECT_NE(passHeader.find("float fireflyClamp = 64.0f;"), std::string::npos);
    EXPECT_NE(passHeader.find("GetCurrentNormalHistoryHandle() const"), std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("bool materialMetadataAvailable = false;"), std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("bool materialTextureTableAvailable = false;"), std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("bool velocityAvailable = false;"), std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("bool exposureStateAvailable = false;"),
              std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("bool exposureStateReadDeclared = false;"),
              std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("bool exposureStateDescriptorBound = false;"),
              std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("uint64 exposureStateContentHash = 0;"),
              std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("bool geometryMetadataAvailable = false;"), std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("bool geometryTableAvailable = false;"), std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("uint32 geometryIndexBufferCount = 0;"), std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("uint32 geometryUVBufferCount = 0;"), std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("uint32 geometryNormalBufferCount = 0;"), std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("uint32 geometryTangentBufferCount = 0;"), std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("bool historyAvailable = false;"), std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("bool resourceViewsAvailable = false;"), std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("bool descriptorSetAvailable = false;"), std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("bool historyReset = false;"), std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("bool historyRecreated = false;"), std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("bool historyResolutionChanged = false;"), std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("bool historyConfigChanged = false;"), std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("bool temporalAccumulated = false;"), std::string::npos);
    EXPECT_NE(passHeader.find("bool temporalAccumulation = true;"), std::string::npos);
    EXPECT_NE(passHeader.find("float temporalBlendFactor = 0.85f;"), std::string::npos);
    EXPECT_NE(passHeader.find("float historyLuminanceTolerance = 4.0f;"), std::string::npos);
    EXPECT_NE(passHeader.find("float historyConfidenceThreshold = 0.05f;"), std::string::npos);
    EXPECT_NE(passHeader.find("float historyVelocityRejectionScale = 8.0f;"), std::string::npos);
    EXPECT_NE(passHeader.find("std::array<RHITextureRef, 2> m_historyTextures;"), std::string::npos);
    EXPECT_NE(passHeader.find("RayTracedReflectionPassConfig m_lastHistoryConfig;"), std::string::npos);
    EXPECT_NE(passHeader.find("bool m_lastHistoryConfigValid = false;"), std::string::npos);
    EXPECT_NE(passHeader.find("RGTextureHandle m_velocityReadHandle;"), std::string::npos);
    EXPECT_NE(passHeader.find("RGBufferHandle m_exposureStateReadHandle;"),
              std::string::npos);
    EXPECT_NE(passHeader.find("RHITextureRef m_fallbackVelocityTexture;"), std::string::npos);
    EXPECT_NE(passHeader.find("bool EnsureFallbackVelocityTexture();"), std::string::npos);
    EXPECT_NE(passHeader.find("bool ResolveMaterialTextureViews(std::vector<RHITextureView*>& outViews) const;"),
              std::string::npos);
    EXPECT_NE(passHeader.find("bool ResolveGeometryBuffers(std::vector<RHIBuffer*>& outIndexBuffers"),
              std::string::npos);
    EXPECT_NE(passSource.find("GetRayTracedReflectionPipeline()"), std::string::npos);
    EXPECT_NE(passSource.find("GetRayTracedReflectionShaderTable()"), std::string::npos);
    EXPECT_NE(passSource.find("descriptorDesc.BindAccelerationStructure(RTReflectionBindings::RVX_RT_REFLECTION_TLAS_BINDING, tlas);"), std::string::npos);
    EXPECT_NE(passSource.find("descriptorDesc.BindTexture(RTReflectionBindings::RVX_RT_REFLECTION_OUTPUT_BINDING, reflectionUAV);"), std::string::npos);
    EXPECT_NE(passSource.find("descriptorDesc.BindTexture(RTReflectionBindings::RVX_RT_REFLECTION_SCENE_COLOR_BINDING, sceneColorSRV);"), std::string::npos);
    EXPECT_NE(passSource.find("descriptorDesc.BindTexture(RTReflectionBindings::RVX_RT_REFLECTION_SCENE_DEPTH_BINDING, sceneDepthSRV);"), std::string::npos);
    EXPECT_NE(passSource.find("descriptorDesc.BindBuffer(RTReflectionBindings::RVX_RT_REFLECTION_CONSTANTS_BINDING,"), std::string::npos);
    EXPECT_NE(passSource.find("descriptorDesc.BindBuffer(RTReflectionBindings::RVX_RT_REFLECTION_MATERIAL_METADATA_BINDING, materialMetadataBuffer);"), std::string::npos);
    EXPECT_NE(passSource.find("RHITextureView* materialTextureFallback"), std::string::npos);
    EXPECT_NE(passSource.find("textureIndex < RTReflectionBindings::RVX_RT_REFLECTION_MAX_MATERIAL_TEXTURES"),
              std::string::npos);
    EXPECT_NE(passSource.find("descriptorDesc.BindTexture(RTReflectionBindings::RVX_RT_REFLECTION_PREVIOUS_HISTORY_BINDING, previousReflectionSRV);"), std::string::npos);
    EXPECT_NE(passSource.find("descriptorDesc.BindTexture(RTReflectionBindings::RVX_RT_REFLECTION_OUTPUT_DEPTH_BINDING, currentDepthHistoryUAV);"), std::string::npos);
    EXPECT_NE(passSource.find("descriptorDesc.BindTexture(RTReflectionBindings::RVX_RT_REFLECTION_OUTPUT_NORMAL_BINDING, currentNormalHistoryUAV);"), std::string::npos);
    EXPECT_NE(passSource.find("descriptorDesc.BindTexture(RTReflectionBindings::RVX_RT_REFLECTION_SCENE_VELOCITY_BINDING, sceneVelocitySRV);"), std::string::npos);
    EXPECT_NE(passSource.find("m_exposureStateReadHandle = builder.Read("),
              std::string::npos);
    EXPECT_NE(passSource.find("RHIShaderStage::AllRayTracing"),
              std::string::npos);
    EXPECT_NE(passSource.find("context.GetBuffer(m_exposureStateReadHandle)"),
              std::string::npos);
    EXPECT_NE(passSource.find("descriptorDesc.BindBuffer(\n            RTReflectionBindings::RVX_RT_REFLECTION_EXPOSURE_STATE_BINDING,\n            exposureStateBuffer);"),
              std::string::npos);
    EXPECT_NE(passSource.find("m_stats.exposureStateDescriptorBound = true;"),
              std::string::npos);
    EXPECT_NE(passSource.find("m_stats.descriptorSetAvailable = true;"), std::string::npos);
    const auto reflectionResourceViewsReady = passSource.find("m_stats.resourceViewsAvailable = true;");
    const auto reflectionCreateDescriptorSet = passSource.find("device->CreateDescriptorSet(descriptorDesc);");
    const auto reflectionDescriptorSetReady = passSource.find("m_stats.descriptorSetAvailable = true;");
    const auto reflectionSetPipeline = passSource.find("ctx.SetPipeline(pipeline);");
    ASSERT_NE(reflectionResourceViewsReady, std::string::npos);
    ASSERT_NE(reflectionCreateDescriptorSet, std::string::npos);
    ASSERT_NE(reflectionDescriptorSetReady, std::string::npos);
    ASSERT_NE(reflectionSetPipeline, std::string::npos);
    EXPECT_LT(reflectionResourceViewsReady, reflectionCreateDescriptorSet);
    EXPECT_LT(reflectionCreateDescriptorSet, reflectionDescriptorSetReady);
    EXPECT_LT(reflectionDescriptorSetReady, reflectionSetPipeline);
    EXPECT_NE(passSource.find("RHIBuffer* geometryMetadataBuffer = m_sceneManager->GetInstanceAlphaMetadataBuffer();"),
              std::string::npos);
    EXPECT_NE(passSource.find("std::vector<RHIBuffer*> geometryTangentBuffers;"), std::string::npos);
    EXPECT_NE(passSource.find("geometryTangentBuffers))"),
              std::string::npos);
    EXPECT_NE(passSource.find("m_stats.resourceViewsAvailable = true;"), std::string::npos);
    EXPECT_NE(passSource.find("m_sceneManager->GetInstanceAlphaTangentBufferTable()"), std::string::npos);
    EXPECT_NE(passSource.find("descriptorDesc.BindBuffer(RTReflectionBindings::RVX_RT_REFLECTION_GEOMETRY_METADATA_BINDING, geometryMetadataBuffer);"), std::string::npos);
    EXPECT_NE(passSource.find("bufferIndex < RTReflectionBindings::RVX_RT_REFLECTION_MAX_GEOMETRY_BUFFERS"),
              std::string::npos);
    EXPECT_NE(passSource.find(": geometryMetadataBuffer;"), std::string::npos);
    EXPECT_NE(passSource.find("RTReflectionBindings::RVX_RT_REFLECTION_INDEX_BUFFERS_BINDING"),
              std::string::npos);
    EXPECT_NE(passSource.find("RTReflectionBindings::RVX_RT_REFLECTION_UV_BUFFERS_BINDING"),
              std::string::npos);
    EXPECT_NE(passSource.find("RTReflectionBindings::RVX_RT_REFLECTION_NORMAL_BUFFERS_BINDING"),
              std::string::npos);
    EXPECT_NE(passSource.find("RTReflectionBindings::RVX_RT_REFLECTION_TANGENT_BUFFERS_BINDING"),
              std::string::npos);
    EXPECT_NE(passSource.find("m_stats.geometryTangentBufferCount"), std::string::npos);
    EXPECT_NE(passSource.find("m_config.maxTraceDistance"), std::string::npos);
    EXPECT_NE(passSource.find("m_config.maxRoughness"), std::string::npos);
    EXPECT_NE(passSource.find("m_config.instanceMask"), std::string::npos);
    EXPECT_NE(passSource.find("ResolveReflectionResolutionScale(m_config.resolutionScale)"), std::string::npos);
    EXPECT_NE(passSource.find("ResolveScaledReflectionDimension(view.viewportWidth, resolutionScale)"),
              std::string::npos);
    EXPECT_NE(passSource.find("EnsureHistoryTextures(outputWidth, outputHeight)"), std::string::npos);
    EXPECT_NE(passSource.find("m_stats.samplesPerPixel = ResolveReflectionSamplesPerPixel(m_config.samplesPerPixel);"),
              std::string::npos);
    EXPECT_NE(passSource.find("m_stats.intensity = ClampFiniteRange(m_config.intensity, 1.0f, 0.0f, 1.0f);"),
              std::string::npos);
    EXPECT_NE(passSource.find("m_stats.maxTraceDistance = ResolveReflectionMaxTraceDistance(m_config.maxTraceDistance, view.farPlane);"),
              std::string::npos);
    EXPECT_NE(passSource.find("m_stats.maxRoughness = ClampFiniteRange(m_config.maxRoughness, 1.0f, 0.01f, 1.0f);"),
              std::string::npos);
    EXPECT_NE(passSource.find("m_stats.fireflyClamp = ClampFiniteNonNegative(m_config.fireflyClamp, 64.0f);"),
              std::string::npos);
    EXPECT_NE(passSource.find("m_stats.historyConfidenceThreshold ="),
              std::string::npos);
    EXPECT_NE(passSource.find("m_stats.temporalBlendFactor = ClampFiniteRange(m_config.temporalBlendFactor, 0.85f, 0.0f, 0.95f);"),
              std::string::npos);
    EXPECT_NE(passSource.find("m_stats.historyVelocityRejectionScale ="),
              std::string::npos);
    EXPECT_NE(passSource.find("TryGetRHIRayTracingDispatchRayCount(outputWidth, outputHeight, 1, m_stats.dispatchPixelCount)"),
              std::string::npos);
    EXPECT_NE(passSource.find("TryMultiplyRHIRayTracingCount(m_stats.dispatchPixelCount"),
              std::string::npos);
    EXPECT_NE(passSource.find("RVX_RAY_TRACED_REFLECTION_TIMING_QUERY_COUNT_PER_FRAME = 2"),
              std::string::npos);
    EXPECT_NE(passSource.find("queryDesc.count = RVX_MAX_FRAME_COUNT * RVX_RAY_TRACED_REFLECTION_TIMING_QUERY_COUNT_PER_FRAME;"),
              std::string::npos);
    EXPECT_NE(passSource.find("queryDesc.debugName = \"RayTracedReflectionTimingQueries\";"), std::string::npos);
    EXPECT_NE(passSource.find("RVX_RAY_TRACED_REFLECTION_TIMING_READBACK_BYTES = sizeof(uint64) * 2"),
              std::string::npos);
    EXPECT_NE(passSource.find("readbackDesc.usage = RHIBufferUsage::CopyDst;"), std::string::npos);
    EXPECT_NE(passSource.find("readbackDesc.memoryType = RHIMemoryType::Readback;"), std::string::npos);
    EXPECT_NE(passSource.find("readbackDesc.debugName = \"RayTracedReflectionTimingReadback\";"), std::string::npos);
    EXPECT_NE(passSource.find("m_stats.gpuTimingSupported = m_timingQueryPool != nullptr;"), std::string::npos);
    EXPECT_NE(passSource.find("m_stats.gpuTimingReadbackBufferAvailable = timingReadbackBuffer != nullptr;"),
              std::string::npos);
    EXPECT_NE(passSource.find("m_stats.gpuTimingReadbackBytes = static_cast<uint64>(timingReadbackBufferCount) *"),
              std::string::npos);
    EXPECT_NE(passSource.find("m_stats.gpuTimestampFrequency = m_timingQueryPool ? m_timingQueryPool->GetTimestampFrequency() : 0;"),
              std::string::npos);
    EXPECT_TRUE(SourceContainsInOrder(passSource, {
        "const bool timingStarted = m_timingQueryPool &&",
        "ctx.GetQueueType() == RHICommandQueueType::Graphics &&",
        "ctx.TryResetQueries(m_timingQueryPool.Get(), timingStartQuery,\n"
        "                RVX_RAY_TRACED_REFLECTION_TIMING_QUERY_COUNT_PER_FRAME) &&",
        "ctx.TryWriteTimestamp(m_timingQueryPool.Get(), timingStartQuery);",
        "ctx.DispatchRays(dispatchDesc);",
        "if (timingStarted && ctx.TryWriteTimestamp(m_timingQueryPool.Get(), timingEndQuery))",
        "m_stats.gpuTimingQueriesRecorded = true;",
        "if (timingReadbackBuffer &&\n"
        "                ctx.TryResolveQueries(m_timingQueryPool.Get(), timingStartQuery,\n"
        "                    RVX_RAY_TRACED_REFLECTION_TIMING_QUERY_COUNT_PER_FRAME,\n"
        "                    timingReadbackBuffer, 0))",
        "m_timingReadbackValid[timingFrameIndex] = true;",
        "m_stats.gpuTimingResolveRecorded = true;",
    }));
    EXPECT_NE(passSource.find("TryReadbackTimingResult(timingFrameIndex);"), std::string::npos);
    EXPECT_NE(passSource.find("m_stats.gpuTimingElapsedMs = static_cast<float>("), std::string::npos);
    EXPECT_NE(passSource.find("m_stats.velocityAvailable = view.velocityTarget.IsValid();"), std::string::npos);
    EXPECT_NE(passSource.find("m_velocityReadHandle = view.velocityTarget;"),
              std::string::npos);
    EXPECT_NE(passSource.find("RHITexture* sceneVelocity = context.GetTexture(m_velocityReadHandle);"),
              std::string::npos);
    EXPECT_NE(passSource.find("EnsureFallbackVelocityTexture()"), std::string::npos);
    EXPECT_NE(passSource.find("RHITextureDesc::Texture2D(1, 1, RHIFormat::RG16_FLOAT)"), std::string::npos);
    EXPECT_NE(passSource.find("RayTracedReflectionFallbackVelocity"), std::string::npos);
    EXPECT_NE(passSource.find("m_velocityReadHandle = builder.ImportTexture("), std::string::npos);
    EXPECT_NE(passSource.find("context.GetTextureView(m_velocityViewHandle)"), std::string::npos);
    EXPECT_EQ(passSource.find("sceneVelocity ? m_viewCache->GetDefaultSRV(sceneVelocity) : sceneColorSRV"),
              std::string::npos);
    EXPECT_NE(passSource.find("m_stats.historyReset = view.resetTemporalHistory;"), std::string::npos);
    EXPECT_NE(passSource.find("m_stats.historyRecreated = true;"), std::string::npos);
    EXPECT_NE(passSource.find("ReflectionHistoryConfigChanged(m_lastHistoryConfig, m_config)"),
              std::string::npos);
    EXPECT_NE(passSource.find("m_stats.historyConfigChanged = historyConfigChanged;"), std::string::npos);
    EXPECT_NE(passSource.find("m_lastHistoryConfig = reservation->config;"),
              std::string::npos);
    EXPECT_NE(passSource.find("m_lastHistoryConfigValid = true;"), std::string::npos);
    EXPECT_NE(passSource.find("m_stats.historyResolutionChanged = historyResolutionChanged;"),
              std::string::npos);
    EXPECT_NE(passSource.find("m_stats.historyAvailable = false;"), std::string::npos);
    EXPECT_NE(passSource.find("m_viewCache->InvalidateTexture(texture.Get())"), std::string::npos);
    const auto reflectionOnAdd = passSource.find("void RayTracedReflectionPass::OnAdd(IRHIDevice* device)");
    ASSERT_NE(reflectionOnAdd, std::string::npos);
    const auto reflectionDeviceChange = passSource.find("if (m_device != device)", reflectionOnAdd);
    ASSERT_NE(reflectionDeviceChange, std::string::npos);
    const auto reflectionResetHistoryOnDeviceChange = passSource.find("ResetHistoryTextures();", reflectionDeviceChange);
    const auto reflectionConstantBufferResetOnDeviceChange = passSource.find("m_constantBuffer.Reset();", reflectionDeviceChange);
    const auto reflectionDeviceAssign = passSource.find("m_device = device;", reflectionDeviceChange);
    ASSERT_NE(reflectionResetHistoryOnDeviceChange, std::string::npos);
    ASSERT_NE(reflectionConstantBufferResetOnDeviceChange, std::string::npos);
    ASSERT_NE(reflectionDeviceAssign, std::string::npos);
    EXPECT_LT(reflectionResetHistoryOnDeviceChange, reflectionConstantBufferResetOnDeviceChange);
    EXPECT_LT(reflectionConstantBufferResetOnDeviceChange, reflectionDeviceAssign);
    EXPECT_EQ(passSource.find("m_retainedDescriptorSets"), std::string::npos);
    EXPECT_NE(passSource.find("context.RetainSubmissionResource("), std::string::npos);

    const auto reflectionOnRemove = passSource.find("void RayTracedReflectionPass::OnRemove()");
    ASSERT_NE(reflectionOnRemove, std::string::npos);
    const auto reflectionResetHistoryOnRemove = passSource.find("ResetHistoryTextures();", reflectionOnRemove);
    const auto reflectionClearViewCacheOnRemove = passSource.find("m_viewCache = nullptr;", reflectionOnRemove);
    ASSERT_NE(reflectionResetHistoryOnRemove, std::string::npos);
    ASSERT_NE(reflectionClearViewCacheOnRemove, std::string::npos);
    EXPECT_LT(reflectionResetHistoryOnRemove, reflectionClearViewCacheOnRemove);
    EXPECT_NE(passSource.find("if (view.resetTemporalHistory)"), std::string::npos);
    EXPECT_NE(passSource.find("m_historyValid = false;"), std::string::npos);
    EXPECT_NE(passSource.find("m_historyViewValid = false;"), std::string::npos);
    EXPECT_NE(passSource.find("m_config.temporalAccumulation"), std::string::npos);
    EXPECT_NE(passSource.find("constants.previousViewProjection"), std::string::npos);
    EXPECT_NE(passSource.find("constants.outputSizeAndInvSize ="), std::string::npos);
    EXPECT_NE(passSource.find("constants.sceneSizeAndInvSize ="), std::string::npos);
    EXPECT_NE(passSource.find("m_config.distanceFadeStart"), std::string::npos);
    EXPECT_NE(passSource.find("constants.reflectionOptions = Vec4(intensity, maxRoughness, static_cast<float>(rayMask), distanceFadeStart);"),
              std::string::npos);
    EXPECT_NE(passSource.find("Vec4 stochasticParams{1.0f, 0.0f, 1.0f, 0.0f};"), std::string::npos);
    EXPECT_NE(passSource.find("Vec4 rayBiasParams{0.02f, 0.001f, 64.0f, 0.0f};"), std::string::npos);
    EXPECT_NE(passSource.find("Vec4 historyClampParams{4.0f, 0.05f, 0.0f, 8.0f};"), std::string::npos);
    EXPECT_NE(passSource.find("ResolveReflectionSamplesPerPixel(m_config.samplesPerPixel)"), std::string::npos);
    EXPECT_NE(passSource.find("ClampFiniteRange(m_config.intensity, 1.0f, 0.0f, 1.0f)"), std::string::npos);
    EXPECT_NE(passSource.find("ResolveReflectionMaxTraceDistance(m_config.maxTraceDistance, view.farPlane)"),
              std::string::npos);
    EXPECT_NE(passSource.find("m_config.roughnessConeSpread"), std::string::npos);
    EXPECT_NE(passSource.find("m_config.normalBias"), std::string::npos);
    EXPECT_NE(passSource.find("m_config.rayMinT"), std::string::npos);
    EXPECT_NE(passSource.find("m_config.fireflyClamp"), std::string::npos);
    EXPECT_NE(passSource.find("m_config.historyLuminanceTolerance"), std::string::npos);
    EXPECT_NE(passSource.find("m_config.historyConfidenceThreshold"), std::string::npos);
    EXPECT_NE(passSource.find("m_config.historyVelocityRejectionScale"), std::string::npos);
    EXPECT_NE(passSource.find("constants.stochasticParams ="), std::string::npos);
    EXPECT_NE(passSource.find("constants.rayBiasParams = Vec4(normalBias, rayMinT, fireflyClamp, 0.0f);"),
              std::string::npos);
    EXPECT_NE(passSource.find("constants.historyClampParams ="), std::string::npos);
    EXPECT_NE(passSource.find("view.velocityTarget.IsValid() ? 1.0f : 0.0f"), std::string::npos);
    EXPECT_NE(passSource.find("historyVelocityRejectionScale);"), std::string::npos);
    EXPECT_NE(passSource.find("constants.historyParams ="), std::string::npos);
    EXPECT_NE(passSource.find("m_stats.temporalAccumulated = m_temporalAccumulatedThisFrame;"),
              std::string::npos);
    EXPECT_NE(passSource.find("ctx.DispatchRays(dispatchDesc);"), std::string::npos);

    // Per-recording camera velocity diagnostics are graph-owned results, not
    // mutable pass state.  Keep both the type and its result slot in the
    // record context so a stale callback cannot publish another recording's
    // camera velocity evidence.
    EXPECT_EQ(cameraVelocityPassHeader.find("struct CameraVelocityPassStats"), std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("struct CameraVelocityPassStats"),
              std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("bool previousViewProjectionAvailable = false;"),
              std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("uint32 velocityTargetResourceIndex = RVX_INVALID_INDEX;"),
              std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("uint64 velocityTargetGraphIdentity = 0;"),
              std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("uint64 velocityTargetRecordingGeneration = 0;"),
              std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("bool MatchesVelocityTarget("),
              std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("CameraVelocityPassStats cameraVelocityStats{};"),
              std::string::npos);
    EXPECT_NE(cameraVelocityPassHeader.find("class CameraVelocityPass : public IRenderPass"), std::string::npos);
    EXPECT_NE(cameraVelocityPassHeader.find("PassPriority::PostProcess - 300"), std::string::npos);
    EXPECT_NE(cameraVelocityPassHeader.find("void SetEnabled(bool enabled)"), std::string::npos);
    EXPECT_NE(cameraVelocityPassHeader.find("void AddToGraph(RenderGraph& graph,"),
              std::string::npos);
    EXPECT_NE(cameraVelocityPassHeader.find("void PublishRecordResults("), std::string::npos);
    EXPECT_NE(cameraVelocityPassSource.find("GetCameraVelocityPipeline(RHIFormat::RG16_FLOAT)"),
              std::string::npos);
    EXPECT_NE(cameraVelocityPassSource.find("view.previousViewProjectionValid != 0 && !view.resetTemporalHistory"),
              std::string::npos);
    EXPECT_NE(cameraVelocityPassSource.find("data.depthViewHandle = builder.Read("),
              std::string::npos);
    EXPECT_NE(cameraVelocityPassSource.find(
                  "builder.CreateTextureView(data.depthHandle, depthViewDesc)"),
              std::string::npos);
    EXPECT_NE(cameraVelocityPassSource.find("data.velocityViewHandle = builder.Write("),
              std::string::npos);
    EXPECT_NE(cameraVelocityPassSource.find(
                  "builder.CreateTextureView(data.velocityHandle, velocityViewDesc)"),
              std::string::npos);
    EXPECT_NE(cameraVelocityPassSource.find("descriptorDesc.debugName = \"CameraVelocityDescriptorSet\""),
              std::string::npos);
    EXPECT_NE(cameraVelocityPassSource.find("descriptorDesc.BindTexture(1, depthView);"), std::string::npos);
    EXPECT_NE(cameraVelocityPassSource.find("RHIFormat::RG16_FLOAT"), std::string::npos);
    EXPECT_NE(cameraVelocityPassSource.find(
                  "constants.inverseViewProjection = view.inverseJitteredViewProjectionMatrix;"),
              std::string::npos);
    EXPECT_NE(cameraVelocityPassSource.find("constants.previousViewProjection = previousValid"),
              std::string::npos);
    EXPECT_NE(cameraVelocityPassSource.find("? view.previousJitteredViewProjectionMatrix"),
              std::string::npos);
    EXPECT_NE(cameraVelocityPassSource.find(": view.jitteredViewProjectionMatrix;"),
              std::string::npos);
    EXPECT_EQ(cameraVelocityPassSource.find(
                  "view.inverseViewMatrix * view.inverseProjectionMatrix"),
              std::string::npos);
    EXPECT_NE(cameraVelocityPassSource.find("constants.velocityParams = Vec4("),
              std::string::npos);
    EXPECT_NE(cameraVelocityPassSource.find("previousValid ? 1.0f : 0.0f"),
              std::string::npos);
    EXPECT_NE(cameraVelocityPassSource.find("commands.Draw(3, 1, 0, 0);"),
              std::string::npos);
    EXPECT_NE(cameraVelocityPassSource.find("data.results->cameraVelocityStats"),
              std::string::npos);
    EXPECT_NE(cameraVelocityPassSource.find("data.results->identity != data.identity"),
              std::string::npos);
    EXPECT_NE(cameraVelocityPassSource.find(
                  "stats.MatchesVelocityTarget(data.velocityHandle, data.identity)"),
              std::string::npos);

    EXPECT_NE(cameraVelocityShaderSource.find("cbuffer CameraVelocityConstants : register(b0, space0)"),
              std::string::npos);
    EXPECT_NE(cameraVelocityShaderSource.find("Texture2D<float> DepthTexture : register(t1, space0);"),
              std::string::npos);
    EXPECT_NE(cameraVelocityShaderSource.find("const float backgroundDelta = abs(depth - VelocityParams.z);"),
              std::string::npos);
    EXPECT_NE(cameraVelocityShaderSource.find("VelocityParams.x <= 0.5f || backgroundDelta <= VelocityParams.w"),
              std::string::npos);
    EXPECT_NE(cameraVelocityShaderSource.find("const float2 currentNdc"), std::string::npos);
    EXPECT_NE(cameraVelocityShaderSource.find("mul(InverseViewProjection, float4(currentNdc, depth, 1.0f))"),
              std::string::npos);
    EXPECT_NE(cameraVelocityShaderSource.find("mul(PreviousViewProjection, float4(world.xyz, 1.0f))"),
              std::string::npos);
    EXPECT_NE(cameraVelocityShaderSource.find("return currentNdc - previousNdc;"), std::string::npos);

    EXPECT_NE(shaderSource.find("RaytracingAccelerationStructure gScene : register(RVX_RT_REFLECTION_TLAS_REGISTER, space0);"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("RWTexture2D<float4> gReflectionOutput : register(RVX_RT_REFLECTION_OUTPUT_REGISTER, space0);"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("Texture2D<float4> gSceneColor : register(RVX_RT_REFLECTION_SCENE_COLOR_REGISTER, space0);"), std::string::npos);
    EXPECT_NE(shaderSource.find("Texture2D<float> gSceneDepth : register(RVX_RT_REFLECTION_SCENE_DEPTH_REGISTER, space0);"), std::string::npos);
    EXPECT_NE(shaderSource.find("#include \"RayTracingResourceBindings.hlsli\""), std::string::npos);
    EXPECT_NE(shaderSource.find("#include \"RayTracingSceneMetadata.hlsli\""), std::string::npos);
    EXPECT_NE(metadataSource.find("RT_MATERIAL_HAS_METALLIC_ROUGHNESS_TEXTURE"), std::string::npos);
    EXPECT_NE(metadataSource.find("RT_MATERIAL_HAS_NORMAL_TEXTURE"), std::string::npos);
    EXPECT_NE(metadataSource.find("RT_MATERIAL_HAS_EMISSIVE_TEXTURE"), std::string::npos);
    EXPECT_NE(metadataSource.find("RT_MATERIAL_ALPHA_TEST"), std::string::npos);
    EXPECT_NE(metadataSource.find("RT_ALPHA_TEST_ENABLED"), std::string::npos);
    EXPECT_NE(metadataSource.find("RT_ALPHA_HAS_TANGENT_BUFFER"), std::string::npos);
    EXPECT_NE(shaderSource.find("StructuredBuffer<RayTracingInstanceMaterialMetadata> gInstanceMaterialMetadata : register(RVX_RT_REFLECTION_MATERIAL_METADATA_REGISTER, space0);"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("Texture2D<float4> gMaterialTextures[RT_MAX_MATERIAL_TEXTURES] : register(RVX_RT_REFLECTION_MATERIAL_TEXTURES_REGISTER, space0);"),
              std::string::npos);
    EXPECT_NE(metadataSource.find("struct RayTracingMaterialTextureSamplingMetadata"), std::string::npos);
    EXPECT_NE(metadataSource.find("RayTracingMaterialTextureSamplingMetadata BaseColorTextureSampling;"),
              std::string::npos);
    EXPECT_NE(metadataSource.find("RayTracingMaterialTextureSamplingMetadata MetallicRoughnessTextureSampling;"),
              std::string::npos);
    EXPECT_NE(metadataSource.find("RayTracingMaterialTextureSamplingMetadata EmissiveTextureSampling;"),
              std::string::npos);
    EXPECT_NE(metadataSource.find("uint TangentBufferTableIndex;"), std::string::npos);
    EXPECT_NE(shaderSource.find("Texture2D<float4> gPreviousReflectionHistory : register(RVX_RT_REFLECTION_PREVIOUS_HISTORY_REGISTER, space0);"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("RWTexture2D<float> gCurrentDepthHistory : register(RVX_RT_REFLECTION_OUTPUT_DEPTH_REGISTER, space0);"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("RWTexture2D<float4> gCurrentNormalHistory : register(RVX_RT_REFLECTION_OUTPUT_NORMAL_REGISTER, space0);"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("StructuredBuffer<RayTracingInstanceAlphaMetadata> gInstanceGeometryMetadata : register(RVX_RT_REFLECTION_GEOMETRY_METADATA_REGISTER, space0);"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("ByteAddressBuffer gReflectionIndexBuffers[RT_MAX_GEOMETRY_BUFFERS] : register(RVX_RT_REFLECTION_INDEX_BUFFERS_REGISTER, space0);"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("ByteAddressBuffer gReflectionUVBuffers[RT_MAX_GEOMETRY_BUFFERS] : register(RVX_RT_REFLECTION_UV_BUFFERS_REGISTER, space0);"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("ByteAddressBuffer gReflectionNormalBuffers[RT_MAX_GEOMETRY_BUFFERS] : register(RVX_RT_REFLECTION_NORMAL_BUFFERS_REGISTER, space0);"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("ByteAddressBuffer gReflectionTangentBuffers[RT_MAX_GEOMETRY_BUFFERS] : register(RVX_RT_REFLECTION_TANGENT_BUFFERS_REGISTER, space0);"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("Texture2D<float2> gSceneVelocity : register(RVX_RT_REFLECTION_SCENE_VELOCITY_REGISTER, space0);"),
              std::string::npos);
    EXPECT_NE(shaderSource.find(
                  "StructuredBuffer<RVXExposureState> gExposureState : "
                  "register(RVX_RT_REFLECTION_EXPOSURE_STATE_REGISTER, space0);"),
              std::string::npos);
    EXPECT_NE(shaderSource.find(
                  "RVXExposureProducerScale(exposureState)"),
              std::string::npos);
    EXPECT_NE(shaderSource.find(
                  "historyPreExposureRatio =\n        "
                  "currentProducerPreExposure / previousProducerPreExposure;"),
              std::string::npos);
    EXPECT_NE(shaderSource.find(
                  "previousReflection.rgb = max(previousReflection.rgb, 0.0f) *\n"
                  "        historyPreExposureRatio;"),
              std::string::npos);
    EXPECT_NE(shaderSource.find(
                  "accumulatedColor * invSampleCount * "
                  "currentProducerPreExposure"),
              std::string::npos);
    EXPECT_NE(shaderSource.find(
                  "A reflection in an unknown HDR domain cannot be composited safely"),
              std::string::npos);
    EXPECT_NE(shaderSource.find(
                  "gReflectionOutput[pixel] = "
                  "float4(0.0f, 0.0f, 0.0f, 0.0f);"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("cbuffer RayTracedReflectionConstants : register(RVX_RT_REFLECTION_CONSTANTS_REGISTER, space0)"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("float4x4 gPreviousViewProjection;"), std::string::npos);
    EXPECT_NE(shaderSource.find("float4 gOutputSizeAndInvSize;"), std::string::npos);
    EXPECT_NE(shaderSource.find("float4 gSceneSizeAndInvSize;"), std::string::npos);
    EXPECT_NE(shaderSource.find("float4 gHistoryParams;"), std::string::npos);
    EXPECT_NE(shaderSource.find("w: distance fade start"), std::string::npos);
    EXPECT_NE(shaderSource.find("float4 gStochasticParams;"), std::string::npos);
    EXPECT_NE(shaderSource.find("float4 gRayBiasParams;"), std::string::npos);
    EXPECT_NE(shaderSource.find("z: firefly clamp luminance"), std::string::npos);
    EXPECT_NE(shaderSource.find("float4 gHistoryClampParams;"), std::string::npos);
    EXPECT_NE(shaderSource.find("x: luminance tolerance, y: min current confidence"), std::string::npos);
    EXPECT_NE(shaderSource.find("z: velocity available, w: velocity rejection scale"), std::string::npos);
    EXPECT_NE(shaderSource.find("RVX_RT_REFLECTION_MAX_SAMPLES_PER_PIXEL"), std::string::npos);
    EXPECT_NE(shaderSource.find("float hitT;"), std::string::npos);
    EXPECT_NE(shaderSource.find("ComputeHitDistanceConfidence"), std::string::npos);
    EXPECT_NE(shaderSource.find("ClampReflectionSampleRadiance"), std::string::npos);
    EXPECT_NE(shaderSource.find("dot(radiance, float3(0.2126f, 0.7152f, 0.0722f))"), std::string::npos);
    EXPECT_NE(shaderSource.find("ReflectionLuminance"), std::string::npos);
    EXPECT_NE(shaderSource.find("ClampReflectionHistoryRadiance"), std::string::npos);
    EXPECT_NE(shaderSource.find("ComputeVelocityHistoryWeight"), std::string::npos);
    EXPECT_NE(shaderSource.find("ComputeReflectionHistoryWeight"), std::string::npos);
    EXPECT_NE(shaderSource.find("currentReflection.a <= minConfidence"), std::string::npos);
    EXPECT_NE(shaderSource.find("baseWeight * luminanceWeight * motionWeight"), std::string::npos);
    EXPECT_NE(shaderSource.find("HasMaterialTexture"), std::string::npos);
    EXPECT_NE(shaderSource.find("LoadMaterialTextureRepresentative"), std::string::npos);
    EXPECT_NE(shaderSource.find("TryLoadHitUV"), std::string::npos);
    EXPECT_NE(shaderSource.find("PrimitiveIndex() * 3u"), std::string::npos);
    EXPECT_NE(shaderSource.find("gReflectionUVBuffers[NonUniformResourceIndex(geometry.UVBufferTableIndex)].Load2"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("TryLoadHitNormal"), std::string::npos);
    EXPECT_NE(shaderSource.find("gReflectionNormalBuffers[NonUniformResourceIndex(geometry.NormalBufferTableIndex)].Load3"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("TryLoadHitTangent"), std::string::npos);
    EXPECT_NE(shaderSource.find("gReflectionTangentBuffers[NonUniformResourceIndex(geometry.TangentBufferTableIndex)].Load4"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("TryApplyNormalMap"), std::string::npos);
    EXPECT_NE(shaderSource.find("material.NormalTextureTableIndex"), std::string::npos);
    EXPECT_NE(shaderSource.find("material.NormalTextureSampling"), std::string::npos);
    EXPECT_NE(shaderSource.find("material.MaterialFactors.w"), std::string::npos);
    EXPECT_EQ(shaderSource.find("ObjectRayDirection()"), std::string::npos);
    EXPECT_TRUE(SourceContainsInOrder(shaderSource, {
        "const float3x3 objectToWorld = (float3x3)ObjectToWorld3x4();",
        "const float3 worldTangent = mul(objectToWorld, hitTangent.xyz);",
        "normalize(worldTangent - hitNormal * dot(hitNormal, worldTangent))",
        "hitTangent.w * (determinant(objectToWorld) < 0.0f ? -1.0f : 1.0f)",
        "const float3 bitangent = normalize(cross(hitNormal, tangent)) * tangentSign;",
        "void ReflectionClosestHit(",
        "if (TryLoadHitNormal(geometry, attributes, hitNormal))",
        "hitNormal = normalize(mul(hitNormal, (float3x3)WorldToObject3x4()));",
        "TryApplyNormalMap(material, geometry, attributes, hitUVValid, hitUV, hitNormal);",
        "const float3 hitViewDirection = normalize(-WorldRayDirection());",
        "hitNormal = dot(hitNormal, hitViewDirection) < 0.0f ? -hitNormal : hitNormal;",
        "nDotV = max(dot(hitNormal, hitViewDirection), 0.001f);",
    }));
    EXPECT_NE(shaderSource.find("SampleMaterialTextureAtUV"), std::string::npos);
    EXPECT_NE(shaderSource.find("SampleMaterialTextureAtUV(textureTableIndex, sampling, hitUV)"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("TransformMaterialUV(sampling, uv)"), std::string::npos);
    EXPECT_NE(shaderSource.find("sampling.SamplerFlags & RT_ALPHA_WRAP_S_CLAMP"), std::string::npos);
    EXPECT_NE(shaderSource.find("material.BaseColorTextureSampling"), std::string::npos);
    EXPECT_NE(shaderSource.find("ReflectionRandom2"), std::string::npos);
    EXPECT_NE(shaderSource.find("BuildStochasticReflectionDirection"), std::string::npos);
    EXPECT_NE(shaderSource.find("uint2 MapOutputPixelToScenePixel(uint2 outputPixel)"), std::string::npos);
    EXPECT_NE(shaderSource.find("const uint2 scenePixel = MapOutputPixelToScenePixel(pixel);"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("gSceneDepth.Load(int3(scenePixel, 0)).r"), std::string::npos);
    EXPECT_NE(shaderSource.find("[shader(\"raygeneration\")]"), std::string::npos);
    EXPECT_NE(shaderSource.find("void ReflectionRayGen()"), std::string::npos);
    EXPECT_NE(shaderSource.find("TraceRay(gScene"), std::string::npos);
    EXPECT_NE(shaderSource.find("ray.Origin = worldPosition + worldNormal * max(gRayBiasParams.x, 0.0f);"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("ray.TMin = max(gRayBiasParams.y, 0.0f);"), std::string::npos);
    EXPECT_NE(shaderSource.find("reflect(viewDirection, worldNormal)"), std::string::npos);
    EXPECT_NE(shaderSource.find("for (uint sampleIndex = 0u; sampleIndex < RVX_RT_REFLECTION_MAX_SAMPLES_PER_PIXEL; ++sampleIndex)"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("accumulatedColor += ClampReflectionSampleRadiance(payload.color, gRayBiasParams.z);"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("accumulatedConfidence += payload.hit != 0u"), std::string::npos);
    EXPECT_NE(shaderSource.find("TryResolvePreviousReflectionHistoryPixel"), std::string::npos);
    EXPECT_NE(shaderSource.find("gHistoryClampParams.z > 0.5f"), std::string::npos);
    EXPECT_NE(shaderSource.find("gSceneVelocity.Load(int3(scenePixel, 0)).xy"), std::string::npos);
    EXPECT_NE(shaderSource.find("return saturate(1.0f - length(velocityNdc) * velocityRejectionScale);"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("previousUv = currentUv - velocityUv;"), std::string::npos);
    EXPECT_NE(shaderSource.find("TryLoadReprojectedReflection"), std::string::npos);
    EXPECT_NE(shaderSource.find("TryLoadReprojectedReflection("), std::string::npos);
    EXPECT_NE(shaderSource.find("historyPreExposureRatio,"), std::string::npos);
    EXPECT_NE(shaderSource.find("const float velocityHistoryWeight = ComputeVelocityHistoryWeight(scenePixel);"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("ComputeReflectionHistoryWeight(reflection, previousReflection, velocityHistoryWeight)"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("ClampReflectionHistoryRadiance(previousReflection.rgb, reflection.rgb, gHistoryClampParams.x);"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("reflection = lerp(reflection, previousReflection, historyWeight);"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("gReflectionOutput[pixel] = reflection;"),
              std::string::npos);
    EXPECT_NE(viewDataHeader.find("RGTextureHandle velocityTarget;"), std::string::npos);
    EXPECT_NE(viewDataHeader.find("Mat4 previousViewProjectionMatrix = Mat4Identity();"), std::string::npos);
    EXPECT_NE(viewDataHeader.find("uint8 previousViewProjectionValid = 0;"), std::string::npos);
    EXPECT_NE(shaderSource.find("[shader(\"miss\")]"), std::string::npos);
    EXPECT_NE(shaderSource.find("[shader(\"anyhit\")]"), std::string::npos);
    EXPECT_NE(shaderSource.find("void ReflectionAnyHit"), std::string::npos);
    EXPECT_NE(shaderSource.find("ShouldIgnoreReflectionHitForAlpha"), std::string::npos);
    EXPECT_NE(shaderSource.find("(material.Flags & RT_MATERIAL_ALPHA_TEST) != 0u"), std::string::npos);
    EXPECT_NE(shaderSource.find("(geometry.Flags & RT_ALPHA_TEST_ENABLED) != 0u"), std::string::npos);
    EXPECT_NE(shaderSource.find("LoadMaterialTexture("), std::string::npos);
    EXPECT_NE(shaderSource.find("IgnoreHit();"), std::string::npos);
    EXPECT_NE(shaderSource.find("[shader(\"closesthit\")]"), std::string::npos);
    EXPECT_NE(shaderSource.find("const uint instanceId = InstanceID();"), std::string::npos);
    EXPECT_NE(shaderSource.find("gInstanceMaterialMetadata[instanceId]"), std::string::npos);
    EXPECT_NE(shaderSource.find("material.MaterialFactors.y"), std::string::npos);
    EXPECT_NE(shaderSource.find("material.MaterialFactors.x"), std::string::npos);
    EXPECT_NE(shaderSource.find("material.MetallicRoughnessTextureTableIndex"), std::string::npos);
    EXPECT_NE(shaderSource.find("metallicRoughness.b"), std::string::npos);
    EXPECT_NE(shaderSource.find("material.MetallicRoughnessTextureSampling"), std::string::npos);
    EXPECT_NE(shaderSource.find("material.EmissiveTextureTableIndex"), std::string::npos);
    EXPECT_NE(shaderSource.find("material.EmissiveTextureSampling"), std::string::npos);
    EXPECT_NE(shaderSource.find("ComputeReflectionF0"), std::string::npos);
    EXPECT_NE(shaderSource.find("FresnelSchlickRoughness"), std::string::npos);
    EXPECT_NE(shaderSource.find("RoughnessSpecularVisibility"), std::string::npos);
    EXPECT_NE(shaderSource.find("EvaluateReflectionHitRadiance"), std::string::npos);
    EXPECT_NE(shaderSource.find("payload.hitT = RayTCurrent();"), std::string::npos);

    EXPECT_NE(compositePassHeader.find("class RayTracedReflectionCompositePass : public IRenderPass"),
              std::string::npos);
    EXPECT_NE(compositePassHeader.find("SetReflectionSource(const RayTracedReflectionPass* reflectionPass)"),
              std::string::npos);
    EXPECT_NE(compositePassHeader.find("SetDenoisedReflectionSource(const RayTracedReflectionDenoisePass* denoisePass)"),
              std::string::npos);
    EXPECT_NE(compositePassHeader.find("enum class RayTracedReflectionCompositeSource"), std::string::npos);
    EXPECT_NE(compositePassHeader.find("DenoisedReflection"), std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("struct RayTracedReflectionCompositePassStats"),
              std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("bool denoiseRequested = false;"), std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("bool denoisedSourceUsed = false;"), std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("bool rawSourceUsed = false;"), std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("bool denoiseFallbackToRaw = false;"), std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("RayTracedReflectionCompositeSource source{};"),
              std::string::npos);
    EXPECT_NE(compositePassSource.find("GetRayTracedReflectionCompositePipeline(\n                m_outputFormat)"),
              std::string::npos);
    EXPECT_NE(compositePassSource.find("m_denoisePass->GetDenoisedReflectionHandle()"), std::string::npos);
    EXPECT_NE(compositePassSource.find("m_stats.denoisedSourceUsed = true;"), std::string::npos);
    EXPECT_NE(compositePassSource.find("m_stats.source = RayTracedReflectionCompositeSource::DenoisedReflection;"),
              std::string::npos);
    EXPECT_NE(compositePassSource.find("m_stats.rawSourceUsed = reflectionHandle.IsValid();"), std::string::npos);
    EXPECT_NE(compositePassSource.find("m_stats.denoiseFallbackToRaw = m_stats.rawSourceUsed && m_stats.denoiseRequested;"),
              std::string::npos);
    EXPECT_NE(compositePassSource.find("m_stats.source = RayTracedReflectionCompositeSource::RawReflection;"),
              std::string::npos);
    EXPECT_NE(compositePassSource.find("descriptorDesc.BindTexture(1, reflectionView);"), std::string::npos);
    EXPECT_NE(compositePassSource.find("renderPassDesc.AddColorAttachment(colorTargetView, RHILoadOp::Load"),
              std::string::npos);
    EXPECT_NE(compositePassSource.find("ctx.Draw(3, 1, 0, 0);"), std::string::npos);
    EXPECT_NE(compositeShaderSource.find("Texture2D<float4> ReflectionTexture : register(t1, space0);"),
              std::string::npos);
    EXPECT_NE(compositeShaderSource.find("const float alpha = saturate(reflection.a * max(IntensityScale, 0.0));"),
              std::string::npos);

    EXPECT_NE(denoisePassHeader.find("class RayTracedReflectionDenoisePass : public IRenderPass"),
              std::string::npos);
    EXPECT_NE(denoisePassHeader.find("struct RayTracedReflectionDenoisePassConfig"), std::string::npos);
    EXPECT_NE(denoisePassHeader.find("RGTextureHandle GetDenoisedReflectionHandle() const"), std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("bool normalGuideAvailable = false;"), std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("uint32 radius = 0;"), std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("float depthSigma = 0.0f;"), std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("float normalThreshold = 0.0f;"), std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("float confidencePower = 0.0f;"), std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("float centerWeight = 0.0f;"), std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("float lowConfidenceDepthScale = 0.0f;"), std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("uint32 kernelTapCount = 0;"), std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("uint64 dispatchPixelCount = 0;"), std::string::npos);
    EXPECT_NE(renderPassRecordContextHeader.find("uint64 estimatedTapCount = 0;"), std::string::npos);
    EXPECT_NE(denoisePassHeader.find("uint32 radius = 1;"), std::string::npos);
    EXPECT_NE(denoisePassHeader.find("float normalThreshold = 0.85f;"), std::string::npos);
    EXPECT_NE(denoisePassHeader.find("float centerWeight = 1.0f;"), std::string::npos);
    EXPECT_NE(denoisePassHeader.find("float lowConfidenceDepthScale = 4.0f;"), std::string::npos);
    EXPECT_NE(denoisePassSource.find("GetRayTracedReflectionDenoisePipeline(\n                m_outputFormat)"), std::string::npos);
    EXPECT_NE(denoisePassSource.find("GetRayTracedReflectionDenoiseSetLayout()"), std::string::npos);
    EXPECT_NE(denoisePassSource.find("RHITextureDesc::RenderTarget(view.viewportWidth, view.viewportHeight, RHIFormat::RGBA16_FLOAT)"),
              std::string::npos);
    EXPECT_EQ(denoisePassSource.find("outputDesc.width = view.viewportWidth;"), std::string::npos);
    EXPECT_EQ(denoisePassSource.find("outputDesc.height = view.viewportHeight;"), std::string::npos);
    EXPECT_NE(denoisePassSource.find("m_reflectionPass->GetCurrentNormalHistoryHandle()"), std::string::npos);
    EXPECT_NE(denoisePassSource.find("m_stats.radius = std::min<uint32>(m_config.radius, 3u);"),
              std::string::npos);
    EXPECT_NE(denoisePassSource.find("m_stats.depthSigma = std::max(m_config.depthSigma, 1.0e-5f);"),
              std::string::npos);
    EXPECT_NE(denoisePassSource.find("m_stats.normalThreshold = std::clamp(m_config.normalThreshold, 0.0f, 1.0f);"),
              std::string::npos);
    EXPECT_NE(denoisePassSource.find("m_stats.confidencePower = std::max(m_config.confidencePower, 0.01f);"),
              std::string::npos);
    EXPECT_NE(denoisePassSource.find("m_stats.centerWeight = std::max(m_config.centerWeight, 0.0f);"),
              std::string::npos);
    EXPECT_NE(denoisePassSource.find("m_stats.lowConfidenceDepthScale = std::max(m_config.lowConfidenceDepthScale, 1.0f);"),
              std::string::npos);
    EXPECT_NE(denoisePassSource.find("m_normalGuideViewHandle = createReadView("),
              std::string::npos);
    EXPECT_NE(denoisePassSource.find("descriptorDesc.BindTexture(1, reflectionView);"), std::string::npos);
    EXPECT_NE(denoisePassSource.find("descriptorDesc.BindTexture(2, depthView);"), std::string::npos);
    EXPECT_NE(denoisePassSource.find("descriptorDesc.BindTexture(3, normalGuideView);"), std::string::npos);
    EXPECT_NE(denoisePassSource.find("float denoiseQualityParams[4] = {1.0f, 4.0f, 0.0f, 0.0f};"),
              std::string::npos);
    EXPECT_NE(denoisePassSource.find("constants.denoiseQualityParams[0] = std::max(m_config.centerWeight, 0.0f);"),
              std::string::npos);
    EXPECT_NE(denoisePassSource.find("constants.denoiseQualityParams[1] = std::max(m_config.lowConfidenceDepthScale, 1.0f);"),
              std::string::npos);
    EXPECT_NE(denoisePassSource.find("renderPassDesc.AddColorAttachment(outputView, RHILoadOp::DontCare"),
              std::string::npos);
    EXPECT_NE(denoisePassSource.find("ctx.Draw(3, 1, 0, 0);"), std::string::npos);
    EXPECT_NE(denoiseShaderSource.find("Texture2D<float4> ReflectionTexture : register(t1, space0);"),
              std::string::npos);
    EXPECT_NE(denoiseShaderSource.find("Texture2D<float> SceneDepthTexture : register(t2, space0);"),
              std::string::npos);
    EXPECT_NE(denoiseShaderSource.find("Texture2D<float4> NormalGuideTexture : register(t3, space0);"),
              std::string::npos);
    EXPECT_NE(denoiseShaderSource.find("float4 OutputSizeAndInvSize;"), std::string::npos);
    EXPECT_NE(denoiseShaderSource.find("float4 SceneDepthSizeAndInvSize;"), std::string::npos);
    EXPECT_NE(denoiseShaderSource.find("float4 DenoiseQualityParams;"), std::string::npos);
    EXPECT_NE(denoiseShaderSource.find("MapOutputPixelToSceneDepthPixel"), std::string::npos);
    EXPECT_NE(denoiseShaderSource.find("DecodeNormalGuide"), std::string::npos);
    EXPECT_NE(denoiseShaderSource.find("NormalWeight"), std::string::npos);
    EXPECT_NE(denoiseShaderSource.find("DepthWeight(sampleDepth, centerDepth, adaptiveDepthSigma)"), std::string::npos);
    EXPECT_NE(denoiseShaderSource.find("confidenceWeight"), std::string::npos);
    EXPECT_NE(denoiseShaderSource.find("const float centerPreservation = max(DenoiseQualityParams.x, 0.0);"),
              std::string::npos);
    EXPECT_NE(denoiseShaderSource.find("const float lowConfidenceDepthScale = max(DenoiseQualityParams.y, 1.0);"),
              std::string::npos);
    EXPECT_NE(denoiseShaderSource.find("const float adaptiveDepthSigma = depthSigma * lerp(lowConfidenceDepthScale, 1.0, centerConfidence);"),
              std::string::npos);
    EXPECT_NE(denoiseShaderSource.find("const float centerWeight = centerPreservation * max(centerConfidence, 0.05);"),
              std::string::npos);
    EXPECT_NE(denoiseShaderSource.find("weightedReflection += centerReflection.rgb * centerWeight;"),
              std::string::npos);
    EXPECT_NE(denoiseShaderSource.find("spatialWeight * edgeWeight * normalWeight * confidenceWeight"),
              std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, OpaquePassConsumesRayTracedShadowMask)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const fs::path renderRoot = FindShaderDirectory().parent_path();
    const std::string opaqueHeader = ReadTextFile(renderRoot / "Include" / "Render" / "Passes" / "OpaquePass.h");
    const std::string opaqueSource = ReadTextFile(renderRoot / "Private" / "Passes" / "OpaquePass.cpp");
    const std::string sceneRendererSource = ReadTextFile(renderRoot / "Private" / "Renderer" / "SceneRenderer.cpp");
    const std::string legacyForwardAdapterSource =
        ReadTextFile(renderRoot / "Private" / "Features" / "LegacyForwardFeatureAdapter.cpp");
    const std::string pipelineHeader = ReadTextFile(renderRoot / "Include" / "Render" / "PipelineCache.h");
    const std::string pipelineSource = ReadTextFile(renderRoot / "Private" / "PipelineCache.cpp");
    const std::string defaultLitSource = ReadTextFile(FindShaderDirectory() / "DefaultLit.hlsl");

    EXPECT_EQ(opaqueHeader.find("SetRayTraced" "ShadowRecordInputs"),
              std::string::npos);
    EXPECT_NE(opaqueSource.find("m_rayTracedShadowInputs = rayTracedShadow;"),
              std::string::npos);
    EXPECT_NE(opaqueSource.find("m_rayTracedShadowMaskViewHandle =\n                    builder.CreateTextureView(shadowMask, viewDesc);"),
              std::string::npos);
    EXPECT_NE(opaqueSource.find("RayTracedShadowFrameResources rayTracedShadowResources;"),
              std::string::npos);
    EXPECT_NE(opaqueSource.find("lightingRequest.rayTracedShadow = rayTracedShadowResources;"),
              std::string::npos);
    EXPECT_NE(opaqueSource.find("drawView.rayTracedShadowEnabled = rayTracedShadowResources.enabled ? 1 : 0;"),
              std::string::npos);
    EXPECT_NE(opaqueSource.find("m_rayTracedShadowInputs.filterRadiusTexels"),
              std::string::npos);
    EXPECT_NE(opaqueSource.find("drawView.rayTracedShadowMode = m_rayTracedShadowInputs.mode;"),
              std::string::npos);
    EXPECT_NE(opaqueSource.find("drawView.rayTracedShadowMode == RayTracedShadowMode::ReplaceRaster"),
              std::string::npos);
    EXPECT_NE(opaqueSource.find("ResolveDirectionalShadowViewData("),
              std::string::npos);
    EXPECT_NE(opaqueSource.find("dispatchReady.load(std::memory_order_acquire)"),
              std::string::npos);
    EXPECT_NE(opaqueSource.find("rayTracedExecutionFailed"), std::string::npos);
    EXPECT_EQ(sceneRendererSource.find("passRecordContext.rayTracedShadow ="),
              std::string::npos);
    EXPECT_NE(legacyForwardAdapterSource.find(
                  "pass->GetPriority() >= firstLightingConsumerPriority"),
              std::string::npos);
    EXPECT_NE(legacyForwardAdapterSource.find(
                  "Forward lighting requires graph-owned recording results"),
              std::string::npos);
    EXPECT_NE(legacyForwardAdapterSource.find(
                  "opaqueContext.rayTracedShadow =\n"
                  "        opaqueContext.results->rayTracedShadowOutput;"),
              std::string::npos);
    EXPECT_NE(legacyForwardAdapterSource.find(
                  "if (opaqueContext.rayTracedShadow.identity != opaqueContext.identity)"),
              std::string::npos);
    EXPECT_NE(legacyForwardAdapterSource.find("opaqueContext.rayTracedShadow = {};"),
              std::string::npos);
    EXPECT_EQ(sceneRendererSource.find("SetRayTracedShadowSource("), std::string::npos);

    const size_t opaquePassGate = legacyForwardAdapterSource.find(
        "pass->GetPriority() >= firstLightingConsumerPriority");
    const size_t rayTracedShadowPropagation = legacyForwardAdapterSource.find(
        "opaqueContext.rayTracedShadow =\n"
        "        opaqueContext.results->rayTracedShadowOutput;",
        opaquePassGate);
    const size_t rayTracedShadowIdentityGate = legacyForwardAdapterSource.find(
        "if (opaqueContext.rayTracedShadow.identity != opaqueContext.identity)",
        rayTracedShadowPropagation);
    const size_t rayTracedShadowReset = legacyForwardAdapterSource.find(
        "opaqueContext.rayTracedShadow = {};",
        rayTracedShadowIdentityGate);
    ASSERT_NE(opaquePassGate, std::string::npos);
    ASSERT_NE(rayTracedShadowPropagation, std::string::npos);
    ASSERT_NE(rayTracedShadowIdentityGate, std::string::npos);
    ASSERT_NE(rayTracedShadowReset, std::string::npos);
    EXPECT_LT(opaquePassGate, rayTracedShadowPropagation);
    EXPECT_LT(rayTracedShadowPropagation, rayTracedShadowIdentityGate);
    EXPECT_LT(rayTracedShadowIdentityGate, rayTracedShadowReset);

    const auto shadowStatsAccessor = sceneRendererSource.find(
        "const RayTracedShadowPassStats& SceneRenderer::GetRayTracedShadowStats() const");
    ASSERT_NE(shadowStatsAccessor, std::string::npos);
    const auto shadowStatsAccessorEnd = sceneRendererSource.find(
        "const RayTracedReflectionPassStats& SceneRenderer::GetRayTracedReflectionStats() const",
        shadowStatsAccessor);
    ASSERT_NE(shadowStatsAccessorEnd, std::string::npos);
    const std::string shadowStatsAccessorBody = sceneRendererSource.substr(
        shadowStatsAccessor, shadowStatsAccessorEnd - shadowStatsAccessor);
    EXPECT_NE(shadowStatsAccessorBody.find("FindCompositionPass<RayTracedShadowPass>() ? FindCompositionPass<RayTracedShadowPass>()->GetStats()"),
              std::string::npos);
    EXPECT_EQ(shadowStatsAccessorBody.find("m_activeRenderPassResults->rayTracedShadowStats"),
              std::string::npos);
    EXPECT_NE(sceneRendererSource.find("? m_activeRenderPassResults->rayTracedShadowStats"),
              std::string::npos);

    EXPECT_NE(pipelineHeader.find("RayTracedShadowFrameResources"), std::string::npos);
    EXPECT_NE(pipelineHeader.find("UpdateRayTracedShadowFrameResources"), std::string::npos);
    const std::string materialLayoutSource =
        ReadTextFile(renderRoot / "Private" / "Pipelines" / "MaterialPipelineLayout.cpp");
    EXPECT_NE(materialLayoutSource.find("frameLayout.AddBinding(6, RHIBindingType::SampledTexture"),
              std::string::npos);
    EXPECT_NE(pipelineSource.find("frameSetDesc.BindTexture(6, m_frameBindings->GetFallbackRayTracedShadowMaskView().Get());"),
              std::string::npos);
    const std::string frameBindingSource = ReadTextFile(
        renderRoot / "Private" / "Pipelines" / "FrameBindingResources.cpp");
    EXPECT_NE(frameBindingSource.find("bindings.push_back({6, nullptr, 0, 0, owners.rayTracedShadowMaskView.Get(), nullptr});"),
              std::string::npos);
    EXPECT_NE(frameBindingSource.find("view.rayTracedShadowMode == RayTracedShadowMode::ReplaceRaster ? 1.0f : 0.0f"),
              std::string::npos);

    EXPECT_NE(defaultLitSource.find("Texture2D<float> RayTracedShadowMaskTexture : register(t6, space0);"),
              std::string::npos);
    EXPECT_NE(defaultLitSource.find("float SampleRayTracedShadowMask(float4 screenPosition)"),
              std::string::npos);
    EXPECT_NE(defaultLitSource.find("int filterRadius = (int)round(clamp(RayTracedShadowParams.y"),
              std::string::npos);
    EXPECT_NE(defaultLitSource.find("visibility * (1.0 / 16.0)"), std::string::npos);
    EXPECT_NE(defaultLitSource.find("float ComposeDirectionalShadowVisibility(float rasterVisibility, float rayTracedVisibility)"),
              std::string::npos);
    EXPECT_NE(defaultLitSource.find("const float compositionMode = round(RayTracedShadowParams.z);"),
              std::string::npos);
    EXPECT_NE(defaultLitSource.find("return rasterVisibility * rayTracedVisibility;"),
              std::string::npos);
    EXPECT_NE(defaultLitSource.find("ComposeDirectionalShadowVisibility(rasterShadowVisibility, rayTracedShadowVisibility)"),
              std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, DX12BackendImplementsRayTracingPipelineShaderTableAndDispatch)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const fs::path repoRoot = RepositoryRootFromShaderDirectory(FindShaderDirectory());
    const fs::path dx12Dir = repoRoot / "Source" / "Runtime" / "RHI_DX12" / "Private";
    const std::string pipelineHeader = ReadTextFile(dx12Dir / "DX12Pipeline.h");
    const std::string pipelineSource = ReadTextFile(dx12Dir / "DX12Pipeline.cpp");
    const std::string resourcesHeader = ReadTextFile(dx12Dir / "DX12Resources.h");
    const std::string resourcesSource = ReadTextFile(dx12Dir / "DX12Resources.cpp");
    const std::string deviceHeader = ReadTextFile(dx12Dir / "DX12Device.h");
    const std::string deviceSource = ReadTextFile(dx12Dir / "DX12Device.cpp");
    const std::string commandHeader = ReadTextFile(dx12Dir / "DX12CommandContext.h");
    const std::string commandSource = ReadTextFile(dx12Dir / "DX12CommandContext.cpp");

    EXPECT_NE(pipelineHeader.find("DX12Pipeline(DX12Device* device, const RHIRayTracingPipelineDesc& desc);"),
              std::string::npos);
    EXPECT_NE(pipelineHeader.find("class DX12ShaderTable : public RHIShaderTable"), std::string::npos);
    EXPECT_NE(pipelineHeader.find("RHIPipeline* GetRayTracingPipeline() const override"), std::string::npos);
    EXPECT_NE(pipelineHeader.find("DX12Pipeline* GetPipeline() const"), std::string::npos);
    EXPECT_NE(pipelineHeader.find("RHIPipelineRef m_pipelineOwner"), std::string::npos);
    EXPECT_NE(pipelineHeader.find("DX12Pipeline* m_pipeline = nullptr"), std::string::npos);
    EXPECT_NE(pipelineHeader.find("D3D12_DISPATCH_RAYS_DESC BuildDispatchRaysDesc"), std::string::npos);
    EXPECT_NE(pipelineHeader.find("bool IsValid() const;"), std::string::npos);
    EXPECT_EQ(pipelineHeader.find("bool IsValid() const { return m_buffer.Get() != nullptr; }"),
              std::string::npos);
    EXPECT_NE(pipelineHeader.find("GetRayTracingShaderGroupCount() const override"), std::string::npos);
    EXPECT_NE(pipelineHeader.find("RHIShaderStage GetRayTracingShaderGroupStage"), std::string::npos);
    EXPECT_NE(pipelineHeader.find("bool IsRayTracingHitGroup"), std::string::npos);
    EXPECT_NE(pipelineHeader.find("std::vector<RHIShaderStage> m_shaderGroupStages"), std::string::npos);
    EXPECT_NE(pipelineHeader.find("std::vector<uint8> m_shaderGroupIsHitGroup"), std::string::npos);
    EXPECT_NE(pipelineHeader.find("uint32 GetSetLayoutCount() const"), std::string::npos);
    EXPECT_NE(pipelineHeader.find("DX12DescriptorSetLayout* GetSetLayout(uint32 setIndex) const;"),
              std::string::npos);
    EXPECT_NE(pipelineHeader.find("std::vector<SetLayout> m_setLayouts;"), std::string::npos);
    EXPECT_NE(pipelineHeader.find("DX12DescriptorSetLayout* layout = nullptr;"), std::string::npos);
    EXPECT_NE(commandHeader.find("class DX12DescriptorSetLayout;"), std::string::npos);
    EXPECT_NE(commandHeader.find("std::vector<DX12DescriptorSetLayout*> m_boundRayTracingDescriptorSetLayouts;"),
              std::string::npos);
    EXPECT_NE(pipelineSource.find("D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE"), std::string::npos);
    EXPECT_NE(pipelineSource.find("const RHICapabilities& caps = m_device->GetCapabilities();"),
              std::string::npos);
    EXPECT_NE(pipelineSource.find("caps.maxRayRecursionDepth == 0"), std::string::npos);
    EXPECT_NE(pipelineSource.find("desc.maxRecursionDepth > caps.maxRayRecursionDepth"),
              std::string::npos);
    EXPECT_NE(pipelineSource.find("recursion depth {} exceeds device limit {}"), std::string::npos);
    EXPECT_NE(pipelineSource.find("D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY"), std::string::npos);
    EXPECT_NE(pipelineSource.find("D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP"), std::string::npos);
    EXPECT_NE(pipelineSource.find("D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE"), std::string::npos);
    EXPECT_EQ(pipelineSource.find("D3D12_STATE_SUBOBJECT_TYPE_LOCAL_ROOT_SIGNATURE"), std::string::npos);
    EXPECT_NE(pipelineSource.find("hitGroup.anyHitImport = hitGroup.exportName + L\"_AnyHit\""),
              std::string::npos);
    EXPECT_NE(pipelineSource.find("hitGroup.desc.AnyHitShaderImport"), std::string::npos);
    EXPECT_NE(pipelineSource.find("GetShaderIdentifier"), std::string::npos);
    EXPECT_NE(pipelineSource.find("MakeRHIRayTracingDefaultGeneralExportName"), std::string::npos);
    EXPECT_NE(pipelineSource.find("MakeRHIRayTracingDefaultHitGroupExportName"), std::string::npos);
    EXPECT_EQ(pipelineSource.find("MakeDefaultRayTracingExportName"), std::string::npos);
    EXPECT_EQ(pipelineSource.find("MakeDefaultHitGroupExportName"), std::string::npos);
    EXPECT_NE(pipelineSource.find("GetRayTracingShaderGroupStage"), std::string::npos);
    EXPECT_NE(pipelineSource.find("IsRayTracingHitGroup"), std::string::npos);
    EXPECT_NE(pipelineSource.find("shaderGroupStages.push_back(group.generalShader->GetStage())"),
              std::string::npos);
    EXPECT_NE(pipelineSource.find("shaderGroupIsHitGroup.push_back(1)"), std::string::npos);
    EXPECT_NE(pipelineSource.find("m_shaderGroupStages = std::move(shaderGroupStages);"), std::string::npos);
    EXPECT_NE(pipelineSource.find("dx12Shader->GetEntryPoint()"), std::string::npos);
    EXPECT_NE(pipelineSource.find("#include <limits>"), std::string::npos);
    EXPECT_NE(pipelineSource.find("bool TryAddUint64"), std::string::npos);
    EXPECT_NE(pipelineSource.find("bool TryMultiplyUint64"), std::string::npos);
    EXPECT_NE(pipelineSource.find("bool TryAlignUpUint64"), std::string::npos);
    EXPECT_NE(pipelineSource.find("records.size() > std::numeric_limits<uint32>::max()"),
              std::string::npos);
    EXPECT_NE(pipelineSource.find("shader table record count exceeds the RHI limit"),
              std::string::npos);
    EXPECT_NE(pipelineSource.find("TryAddUint64(handleSize, static_cast<uint64>(record.localRootDataSize), recordSize)"),
              std::string::npos);
    EXPECT_NE(pipelineSource.find("TryAlignUpUint64(cursor, tableAlignment, section.offset)"),
              std::string::npos);
    EXPECT_NE(pipelineSource.find("TryAlignUpUint64(maxRecordSize, recordAlignment, section.stride)"),
              std::string::npos);
    EXPECT_NE(pipelineSource.find("TryMultiplyUint64(section.stride, static_cast<uint64>(section.count), section.size)"),
              std::string::npos);
    EXPECT_NE(pipelineSource.find("TryAddUint64(section.offset, alignedSectionSize, cursor)"),
              std::string::npos);
    EXPECT_NE(pipelineSource.find("RVX_DX12_MAX_SHADER_RECORD_STRIDE"),
              std::string::npos);
    EXPECT_NE(pipelineSource.find("shader record stride"), std::string::npos);
    EXPECT_NE(pipelineSource.find("shader table section size overflowed"), std::string::npos);
    EXPECT_NE(pipelineSource.find("shader table size alignment overflowed"), std::string::npos);
    EXPECT_NE(pipelineSource.find("bool DX12ShaderTable::IsValid() const"), std::string::npos);
    EXPECT_NE(pipelineSource.find("auto sectionRangeValid = [&](const Section& section, bool required) -> bool"),
              std::string::npos);
    EXPECT_NE(pipelineSource.find("recordAlignment == 0 || tableAlignment == 0"), std::string::npos);
    EXPECT_NE(pipelineSource.find("section.stride > RVX_DX12_MAX_SHADER_RECORD_STRIDE"), std::string::npos);
    EXPECT_NE(pipelineSource.find("expectedSectionSize != section.size"), std::string::npos);
    EXPECT_NE(pipelineSource.find("sectionEnd > bufferSize"), std::string::npos);
    EXPECT_NE(pipelineSource.find("(sectionAddress % tableAlignment) != 0"), std::string::npos);
    EXPECT_NE(pipelineSource.find("m_rayGenerationSection.count == 1"), std::string::npos);
    EXPECT_NE(pipelineSource.find("shader table buffer must be GPU-addressable"), std::string::npos);
    EXPECT_NE(pipelineSource.find("if (baseAddress == 0)"), std::string::npos);
    EXPECT_NE(pipelineSource.find("internal shader table validation failed"), std::string::npos);
    EXPECT_EQ(pipelineSource.find("section.stride * section.count"), std::string::npos);
    EXPECT_EQ(pipelineSource.find("AlignUp(section.size, tableAlignment)"), std::string::npos);
    EXPECT_NE(pipelineSource.find("desc.RayGenerationShaderRecord.SizeInBytes = m_rayGenerationSection.size;"),
              std::string::npos);
    EXPECT_NE(pipelineSource.find("desc.MissShaderTable.SizeInBytes = m_missSection.size;"),
              std::string::npos);
    EXPECT_NE(pipelineSource.find("desc.HitGroupTable.SizeInBytes = m_hitGroupSection.size;"),
              std::string::npos);
    EXPECT_NE(pipelineSource.find("RHIBufferUsage::ShaderBindingTable"), std::string::npos);
    EXPECT_NE(pipelineSource.find("desc.GetRayTracingPipeline()"), std::string::npos);
    EXPECT_NE(pipelineSource.find("m_pipelineOwner = desc.rayTracingPipelineOwner;"), std::string::npos);
    EXPECT_NE(pipelineSource.find("m_pipelineOwner.Reset();"), std::string::npos);
    EXPECT_NE(pipelineSource.find("m_pipeline = pipeline;"), std::string::npos);
    EXPECT_NE(pipelineSource.find("m_pipeline = nullptr;"), std::string::npos);
    EXPECT_NE(pipelineSource.find("DX12DescriptorSetLayout* DX12PipelineLayout::GetSetLayout"),
              std::string::npos);
    EXPECT_NE(pipelineSource.find("m_setLayouts.reserve(desc.setLayouts.size())"), std::string::npos);
    EXPECT_NE(pipelineSource.find("auto& roots = m_setLayouts.emplace_back();"), std::string::npos);
    EXPECT_NE(pipelineSource.find("roots.layout = setLayout;"), std::string::npos);
    EXPECT_NE(pipelineSource.find("m_setLayouts[setIndex].layout : nullptr"), std::string::npos);
    EXPECT_NE(resourcesHeader.find("const char* GetEntryPoint() const"), std::string::npos);
    EXPECT_NE(resourcesHeader.find("std::string m_entryPoint"), std::string::npos);
    EXPECT_NE(resourcesSource.find("m_entryPoint(desc.entryPoint ? desc.entryPoint : \"main\")"), std::string::npos);
    EXPECT_NE(resourcesSource.find("ValidateRHIAccelerationStructureDesc(desc)"), std::string::npos);
    EXPECT_NE(resourcesSource.find("Cannot create acceleration structure: {}"), std::string::npos);
    EXPECT_EQ(resourcesSource.find("Cannot create zero-sized acceleration structure"), std::string::npos);

    EXPECT_NE(deviceHeader.find("RHIPipelineRef CreateRayTracingPipeline"), std::string::npos);
    EXPECT_NE(deviceHeader.find("RHIShaderTableRef CreateShaderTable"), std::string::npos);
    EXPECT_NE(deviceSource.find("CreateDX12RayTracingPipeline(this, desc)"), std::string::npos);
    EXPECT_NE(deviceSource.find("CreateDX12ShaderTable(this, desc)"), std::string::npos);
    EXPECT_NE(deviceSource.find("m_capabilities.supportsAccelerationStructureUpdate = m_capabilities.supportsRaytracing;"),
              std::string::npos);
    EXPECT_NE(deviceSource.find("m_capabilities.supportsAccelerationStructureCompaction =\n                m_capabilities.supportsRaytracing;"),
              std::string::npos);
    EXPECT_NE(deviceSource.find("#include <limits>"), std::string::npos);
    EXPECT_NE(deviceSource.find("bool TryAddDX12GPUVirtualAddress"), std::string::npos);
    EXPECT_NE(deviceSource.find("offset > std::numeric_limits<uint64>::max() - baseAddress64"),
              std::string::npos);
    EXPECT_NE(deviceSource.find("TryAddDX12GPUVirtualAddress(dx12Buffer->GetGPUVirtualAddress(), offset, address)"),
              std::string::npos);
    EXPECT_EQ(deviceSource.find("dx12Buffer->GetGPUVirtualAddress() + offset"), std::string::npos);
    EXPECT_NE(deviceSource.find("ValidateDX12ASBuildFlags(m_capabilities, desc.buildFlags, \"BLAS size query\")"),
              std::string::npos);
    EXPECT_NE(deviceSource.find("ValidateDX12ASBuildFlags(m_capabilities, desc.buildFlags, \"TLAS size query\")"),
              std::string::npos);

    EXPECT_NE(commandHeader.find("void DispatchRays(const RHIDispatchRaysDesc& desc) override;"),
              std::string::npos);
    EXPECT_NE(resourcesHeader.find("return m_resource ? m_resource->GetGPUVirtualAddress() : 0;"),
              std::string::npos);
    EXPECT_NE(resourcesSource.find("D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE"),
              std::string::npos);
    EXPECT_NE(commandSource.find("#include <limits>"), std::string::npos);
    EXPECT_NE(commandSource.find("ValidateDX12BLASGeometryInputAddresses"), std::string::npos);
    EXPECT_NE(commandSource.find("bool TryAddDX12GPUVirtualAddress"), std::string::npos);
    EXPECT_NE(commandSource.find("offset > std::numeric_limits<uint64>::max() - baseAddress64"),
              std::string::npos);
    EXPECT_NE(commandSource.find("ValidateDX12BufferAddressRange"), std::string::npos);
    EXPECT_NE(commandSource.find("IsRHIRayTracingBufferRangeValid(*buffer, offset, requiredBytes)"),
              std::string::npos);
    EXPECT_NE(commandSource.find("GPU address overflowed"), std::string::npos);
    EXPECT_NE(commandSource.find("TryGetRHIRayTracingStridedRangeSize(triangles.vertexCount"),
              std::string::npos);
    EXPECT_NE(commandSource.find("buildDesc.ScratchAccelerationStructureData = scratchAddress;"),
              std::string::npos);
    EXPECT_NE(commandSource.find("buildDesc.Inputs.InstanceDescs = instanceAddress;"),
              std::string::npos);
    EXPECT_EQ(commandSource.find("scratch->GetGPUVirtualAddress() + scratchOffset"), std::string::npos);
    EXPECT_EQ(commandSource.find("instanceBuffer->GetGPUVirtualAddress() + desc.instanceOffset"),
              std::string::npos);
    EXPECT_NE(commandSource.find("ValidateDX12ASBuildFlags(m_device->GetCapabilities(), desc.buildFlags, \"BLAS build\")"),
              std::string::npos);
    EXPECT_NE(commandSource.find("ValidateDX12ASBuildFlags(m_device->GetCapabilities(), desc.buildFlags, \"TLAS build\")"),
              std::string::npos);
    EXPECT_NE(commandSource.find("AllowCompaction requires acceleration structure compaction support"),
              std::string::npos);
    EXPECT_NE(commandSource.find("SubmittedBuildWasOnQueue(m_queueType)"),
              std::string::npos);
    EXPECT_NE(commandSource.find("expectedCompactedSize == 0"),
              std::string::npos);
    EXPECT_NE(commandSource.find("dstAS->GetSize() < expectedCompactedSize"),
              std::string::npos);
    EXPECT_NE(commandSource.find("expectedCompactedSize > srcAS->GetSize()"),
              std::string::npos);
    EXPECT_NE(commandSource.find("D3D12_BARRIER_SYNC_EMIT_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO"),
              std::string::npos);
    EXPECT_NE(commandSource.find("D3D12_BARRIER_SYNC_COPY_RAYTRACING_ACCELERATION_STRUCTURE"),
              std::string::npos);
    EXPECT_NE(commandSource.find("ValidateDX12ASBuildResources"), std::string::npos);
    EXPECT_NE(commandSource.find("ValidateDX12RayTracingCommandState"), std::string::npos);
    EXPECT_NE(commandSource.find("requires active command recording"), std::string::npos);
    EXPECT_NE(commandSource.find("cannot run inside a render pass"), std::string::npos);
    EXPECT_NE(commandSource.find("D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT"),
              std::string::npos);
    EXPECT_NE(commandSource.find("update && !sizes.HasValidUpdateScratchSize()"), std::string::npos);
    EXPECT_NE(commandSource.find("update requires valid acceleration structure update scratch size"),
              std::string::npos);
    EXPECT_NE(commandSource.find("scratch buffer range is too small"), std::string::npos);
    EXPECT_NE(commandSource.find("destination AS has the wrong type"), std::string::npos);
    EXPECT_NE(commandSource.find("source AS has the wrong type for update"), std::string::npos);
    EXPECT_NE(commandSource.find("scratch buffer must use default memory"), std::string::npos);
    EXPECT_NE(commandSource.find("scratch buffer requires unordered access and device address usage"),
              std::string::npos);
    EXPECT_NE(commandSource.find("destination AS is too small"), std::string::npos);
    EXPECT_NE(commandSource.find("source AS is too small for update"), std::string::npos);
    EXPECT_NE(commandSource.find("requires a GPU-addressable {}"), std::string::npos);
    EXPECT_NE(commandSource.find("\"vertex buffer\""), std::string::npos);
    EXPECT_NE(commandSource.find("\"index buffer\""), std::string::npos);
    EXPECT_NE(commandSource.find("\"transform buffer\""), std::string::npos);
    EXPECT_NE(commandSource.find("\"AABB buffer\""), std::string::npos);
    EXPECT_NE(commandSource.find("SetPipeline requires a pipeline"), std::string::npos);
    EXPECT_NE(commandSource.find("ray tracing pipeline binding cannot run on the copy queue"),
              std::string::npos);
    EXPECT_NE(commandSource.find("ValidateDX12RayTracingCommandState(m_isRecording, m_inRenderPass, \"ray tracing pipeline binding\")"),
              std::string::npos);
    EXPECT_NE(commandSource.find("ray tracing pipeline binding requires a valid DX12 state object"),
              std::string::npos);
    EXPECT_NE(commandSource.find("ray tracing pipeline binding requires a pipeline layout and global root signature"),
              std::string::npos);
    EXPECT_NE(commandSource.find("bindingRayTracingPipeline"), std::string::npos);
    EXPECT_NE(commandSource.find("ray tracing descriptor set binding"), std::string::npos);
    EXPECT_NE(commandSource.find("descriptor set binding requires a complete valid DX12 descriptor snapshot"),
              std::string::npos);
    EXPECT_NE(commandSource.find("descriptor set binding requires a pipeline layout"),
              std::string::npos);
    EXPECT_NE(commandSource.find("pipelineLayout->GetSetLayout(slot)"), std::string::npos);
    EXPECT_NE(commandSource.find("expectedLayout != setLayout"), std::string::npos);
    EXPECT_NE(commandSource.find("descriptor set layout does not match pipeline slot"),
              std::string::npos);
    EXPECT_NE(commandSource.find("m_boundRayTracingDescriptorSetLayouts.clear();"), std::string::npos);
    EXPECT_NE(commandSource.find("m_boundRayTracingDescriptorSetLayouts.resize(pipelineLayout->GetSetLayoutCount(), nullptr)"),
              std::string::npos);
    EXPECT_NE(commandSource.find("m_boundRayTracingDescriptorSetLayouts[slot] = setLayout;"),
              std::string::npos);
    EXPECT_NE(commandSource.find("DispatchRays requires descriptor set {} to be bound with the ray tracing pipeline layout"),
              std::string::npos);
    EXPECT_NE(commandSource.find("expectedLayout->GetEntries().empty()"), std::string::npos);
    EXPECT_NE(commandSource.find("ray tracing push constants binding"), std::string::npos);
    EXPECT_NE(commandSource.find("SetPipelineState1(dx12Pipeline->GetStateObject())"), std::string::npos);
    EXPECT_NE(commandSource.find("ValidateRHIDispatchRaysDesc(desc, m_currentPipeline)"), std::string::npos);
    EXPECT_NE(commandSource.find("shaderTable->GetPipeline() != m_currentPipeline"), std::string::npos);
    EXPECT_NE(commandSource.find("shader table does not match the bound ray tracing pipeline"), std::string::npos);
    EXPECT_NE(commandSource.find("m_currentPipeline->UsesComputeRootSignature()"), std::string::npos);

    const auto setPipelineStart = commandSource.find("void DX12CommandContext::SetPipeline");
    const auto setVertexBufferStart = commandSource.find("void DX12CommandContext::SetVertexBuffer", setPipelineStart);
    ASSERT_NE(setPipelineStart, std::string::npos);
    ASSERT_NE(setVertexBufferStart, std::string::npos);

    const std::string setPipelineBody = commandSource.substr(setPipelineStart, setVertexBufferStart - setPipelineStart);
    EXPECT_NE(setPipelineBody.find("m_currentPipeline = nullptr;"), std::string::npos);
    EXPECT_NE(setPipelineBody.find("m_boundRayTracingDescriptorSetLayouts.clear();"), std::string::npos);
    EXPECT_NE(setPipelineBody.find("if (!pipeline)"), std::string::npos);
    EXPECT_NE(setPipelineBody.find("if (m_queueType == RHICommandQueueType::Copy)"), std::string::npos);
    EXPECT_NE(setPipelineBody.find("ValidateDX12RayTracingCommandState(m_isRecording, m_inRenderPass, \"ray tracing pipeline binding\")"),
              std::string::npos);
    EXPECT_NE(setPipelineBody.find("!dx12Pipeline->IsValid() || !dx12Pipeline->GetStateObject()"),
              std::string::npos);
    EXPECT_NE(setPipelineBody.find("!dx12Pipeline->GetPipelineLayout() || !dx12Pipeline->GetRootSignature()"),
              std::string::npos);
    const auto rtBindingStateValidation = setPipelineBody.find("ValidateDX12RayTracingCommandState");
    const auto rtStateObjectValidityCheck = setPipelineBody.find("!dx12Pipeline->IsValid() || !dx12Pipeline->GetStateObject()");
    const auto rtRootSignatureValidityCheck = setPipelineBody.find("!dx12Pipeline->GetPipelineLayout() || !dx12Pipeline->GetRootSignature()");
    const auto rtStateObjectBind = setPipelineBody.find("SetPipelineState1(dx12Pipeline->GetStateObject())");
    const auto rtDescriptorSetTrackingResize =
        setPipelineBody.find("m_boundRayTracingDescriptorSetLayouts.resize(pipelineLayout->GetSetLayoutCount(), nullptr)");
    const auto rtCurrentPipelineAssign = setPipelineBody.find("m_currentPipeline = dx12Pipeline;", rtStateObjectBind);
    ASSERT_NE(rtBindingStateValidation, std::string::npos);
    ASSERT_NE(rtStateObjectValidityCheck, std::string::npos);
    ASSERT_NE(rtRootSignatureValidityCheck, std::string::npos);
    ASSERT_NE(rtStateObjectBind, std::string::npos);
    ASSERT_NE(rtDescriptorSetTrackingResize, std::string::npos);
    ASSERT_NE(rtCurrentPipelineAssign, std::string::npos);
    EXPECT_LT(rtBindingStateValidation, rtStateObjectValidityCheck);
    EXPECT_LT(rtStateObjectValidityCheck, rtRootSignatureValidityCheck);
    EXPECT_LT(rtRootSignatureValidityCheck, rtStateObjectBind);
    EXPECT_LT(rtStateObjectBind, rtDescriptorSetTrackingResize);
    EXPECT_LT(rtDescriptorSetTrackingResize, rtCurrentPipelineAssign);

    const auto setDescriptorSetStart = commandSource.find("void DX12CommandContext::SetDescriptorSet", setVertexBufferStart);
    const auto setPushConstantsStart = commandSource.find("void DX12CommandContext::SetPushConstants", setDescriptorSetStart);
    const auto setViewportStart = commandSource.find("void DX12CommandContext::SetViewport", setPushConstantsStart);
    ASSERT_NE(setDescriptorSetStart, std::string::npos);
    ASSERT_NE(setPushConstantsStart, std::string::npos);
    ASSERT_NE(setViewportStart, std::string::npos);

    const std::string setDescriptorSetBody =
        commandSource.substr(setDescriptorSetStart, setPushConstantsStart - setDescriptorSetStart);
    const std::string setPushConstantsBody =
        commandSource.substr(setPushConstantsStart, setViewportStart - setPushConstantsStart);
    EXPECT_NE(setDescriptorSetBody.find("bindingRayTracingPipeline"), std::string::npos);
    EXPECT_NE(setDescriptorSetBody.find("ValidateDX12RayTracingCommandState(m_isRecording, m_inRenderPass, \"ray tracing descriptor set binding\")"),
              std::string::npos);
    EXPECT_NE(setDescriptorSetBody.find("descriptor set binding requires a complete valid DX12 descriptor snapshot"),
              std::string::npos);
    EXPECT_NE(setDescriptorSetBody.find("auto* setLayout = dx12Set->GetLayout();"), std::string::npos);
    EXPECT_NE(setDescriptorSetBody.find("pipelineLayout->GetSetLayout(slot)"), std::string::npos);
    EXPECT_NE(setDescriptorSetBody.find("expectedLayout != setLayout"), std::string::npos);
    EXPECT_NE(setDescriptorSetBody.find("descriptor set layout does not match pipeline slot"),
              std::string::npos);
    EXPECT_NE(setDescriptorSetBody.find("m_boundRayTracingDescriptorSetLayouts[slot] = setLayout;"),
              std::string::npos);
    const auto rtDescriptorStateValidation = setDescriptorSetBody.find("ValidateDX12RayTracingCommandState");
    const auto rtDescriptorLayoutValidation = setDescriptorSetBody.find("pipelineLayout->GetSetLayout(slot)");
    const auto rtDescriptorLayoutMismatch = setDescriptorSetBody.find("expectedLayout != setLayout");
    const auto rtDescriptorTableBind = setDescriptorSetBody.find("SetComputeRootDescriptorTable");
    const auto rtDescriptorSetTracking = setDescriptorSetBody.find("m_boundRayTracingDescriptorSetLayouts[slot] = setLayout;");
    ASSERT_NE(rtDescriptorStateValidation, std::string::npos);
    ASSERT_NE(rtDescriptorLayoutValidation, std::string::npos);
    ASSERT_NE(rtDescriptorLayoutMismatch, std::string::npos);
    ASSERT_NE(rtDescriptorTableBind, std::string::npos);
    ASSERT_NE(rtDescriptorSetTracking, std::string::npos);
    EXPECT_LT(rtDescriptorStateValidation, rtDescriptorLayoutValidation);
    EXPECT_LT(rtDescriptorLayoutMismatch, rtDescriptorTableBind);
    EXPECT_LT(rtDescriptorTableBind, rtDescriptorSetTracking);

    EXPECT_NE(setPushConstantsBody.find("ValidateDX12RayTracingCommandState(m_isRecording, m_inRenderPass, \"ray tracing push constants binding\")"),
              std::string::npos);
    const auto rtPushConstantsStateValidation = setPushConstantsBody.find("ValidateDX12RayTracingCommandState");
    const auto rtPushConstantsWrite = setPushConstantsBody.find("SetComputeRoot32BitConstants");
    ASSERT_NE(rtPushConstantsStateValidation, std::string::npos);
    ASSERT_NE(rtPushConstantsWrite, std::string::npos);
    EXPECT_LT(rtPushConstantsStateValidation, rtPushConstantsWrite);

    const auto blasBuildStart =
        commandSource.find("void DX12CommandContext::BuildBottomLevelAccelerationStructure");
    const auto tlasBuildStart =
        commandSource.find("void DX12CommandContext::BuildTopLevelAccelerationStructure", blasBuildStart);
    const auto dispatchStart = commandSource.find("void DX12CommandContext::DispatchRays", tlasBuildStart);
    ASSERT_NE(blasBuildStart, std::string::npos);
    ASSERT_NE(tlasBuildStart, std::string::npos);
    ASSERT_NE(dispatchStart, std::string::npos);

    const std::string blasBuildBody = commandSource.substr(blasBuildStart, tlasBuildStart - blasBuildStart);
    const std::string tlasBuildBody = commandSource.substr(tlasBuildStart, dispatchStart - tlasBuildStart);
    const std::string dispatchBody = commandSource.substr(dispatchStart);
    EXPECT_NE(commandSource.find("D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE"),
              std::string::npos);
    EXPECT_NE(commandSource.find("bool performUpdate = false"), std::string::npos);
    EXPECT_NE(blasBuildBody.find("ValidateDX12RayTracingCommandState(m_isRecording, m_inRenderPass, \"BLAS build\")"),
              std::string::npos);
    EXPECT_NE(tlasBuildBody.find("ValidateDX12RayTracingCommandState(m_isRecording, m_inRenderPass, \"TLAS build\")"),
              std::string::npos);
    EXPECT_NE(dispatchBody.find("ValidateDX12RayTracingCommandState(m_isRecording, m_inRenderPass, \"DispatchRays\")"),
              std::string::npos);
    EXPECT_NE(blasBuildBody.find("const bool update = srcAS != nullptr;"), std::string::npos);
    EXPECT_NE(tlasBuildBody.find("const bool update = srcAS != nullptr;"), std::string::npos);
    EXPECT_NE(blasBuildBody.find("BLAS update requires AllowUpdate build flag"), std::string::npos);
    EXPECT_NE(tlasBuildBody.find("TLAS update requires AllowUpdate build flag"), std::string::npos);
    EXPECT_NE(blasBuildBody.find("if (!ValidateDX12BLASGeometryInputAddresses(desc))"), std::string::npos);
    EXPECT_NE(blasBuildBody.find("m_device->GetBottomLevelASBuildSizes(desc)"), std::string::npos);
    EXPECT_NE(tlasBuildBody.find("m_device->GetTopLevelASBuildSizes(desc)"), std::string::npos);
    EXPECT_NE(blasBuildBody.find("ValidateDX12ASBuildResources(\"BLAS build\", RHIAccelerationStructureType::BottomLevel, sizes, update, dstAS, srcAS, scratch, scratchOffset)"),
              std::string::npos);
    EXPECT_NE(tlasBuildBody.find("ValidateDX12ASBuildResources(\"TLAS build\", RHIAccelerationStructureType::TopLevel, sizes, update, dstAS, srcAS, scratch, scratchOffset)"),
              std::string::npos);
    const auto blasStateValidation = blasBuildBody.find("ValidateDX12RayTracingCommandState");
    const auto tlasStateValidation = tlasBuildBody.find("ValidateDX12RayTracingCommandState");
    const auto dispatchStateValidation = dispatchBody.find("ValidateDX12RayTracingCommandState");
    const auto dispatchDescValidation = dispatchBody.find("ValidateRHIDispatchRaysDesc(desc, m_currentPipeline)");
    const auto blasInputValidation = blasBuildBody.find("ValidateDX12BLASGeometryInputAddresses(desc)");
    const auto blasSizeQuery = blasBuildBody.find("m_device->GetBottomLevelASBuildSizes(desc)");
    const auto blasResourceValidation = blasBuildBody.find("ValidateDX12ASBuildResources");
    const auto blasGeometryBuild = blasBuildBody.find("BuildDX12GeometryDescs(desc)");
    const auto tlasSizeQuery = tlasBuildBody.find("m_device->GetTopLevelASBuildSizes(desc)");
    const auto tlasResourceValidation = tlasBuildBody.find("ValidateDX12ASBuildResources");
    ASSERT_NE(blasStateValidation, std::string::npos);
    ASSERT_NE(tlasStateValidation, std::string::npos);
    ASSERT_NE(dispatchStateValidation, std::string::npos);
    ASSERT_NE(dispatchDescValidation, std::string::npos);
    ASSERT_NE(blasInputValidation, std::string::npos);
    ASSERT_NE(blasSizeQuery, std::string::npos);
    ASSERT_NE(blasResourceValidation, std::string::npos);
    ASSERT_NE(blasGeometryBuild, std::string::npos);
    ASSERT_NE(tlasSizeQuery, std::string::npos);
    ASSERT_NE(tlasResourceValidation, std::string::npos);
    EXPECT_LT(blasStateValidation, blasInputValidation);
    EXPECT_LT(tlasStateValidation, tlasSizeQuery);
    EXPECT_LT(dispatchStateValidation, dispatchDescValidation);
    EXPECT_LT(blasInputValidation, blasSizeQuery);
    EXPECT_LT(blasSizeQuery, blasResourceValidation);
    EXPECT_LT(blasResourceValidation, blasGeometryBuild);
    EXPECT_LT(tlasSizeQuery, tlasResourceValidation);
    EXPECT_NE(blasBuildBody.find("buildDesc.Inputs.Flags = ToD3D12ASBuildFlags(desc.buildFlags, update);"),
              std::string::npos);
    EXPECT_NE(tlasBuildBody.find("buildDesc.Inputs.Flags = ToD3D12ASBuildFlags(desc.buildFlags, update);"),
              std::string::npos);
    EXPECT_NE(blasBuildBody.find("buildDesc.SourceAccelerationStructureData = update ? srcAS->GetGPUVirtualAddress() : 0;"),
              std::string::npos);
    EXPECT_NE(tlasBuildBody.find("buildDesc.SourceAccelerationStructureData = update ? srcAS->GetGPUVirtualAddress() : 0;"),
              std::string::npos);
    const auto blasDxrBuild = blasBuildBody.find("BuildRaytracingAccelerationStructure(&buildDesc, 0, nullptr);");
    const auto blasUavBarrier =
        blasBuildBody.find("InsertAccelerationStructureBarrier(dstAS);");
    const auto tlasDxrBuild = tlasBuildBody.find("BuildRaytracingAccelerationStructure(&buildDesc, 0, nullptr);");
    const auto tlasUavBarrier =
        tlasBuildBody.find("InsertAccelerationStructureBarrier(dstAS);");
    ASSERT_NE(blasDxrBuild, std::string::npos);
    ASSERT_NE(blasUavBarrier, std::string::npos);
    ASSERT_NE(tlasDxrBuild, std::string::npos);
    ASSERT_NE(tlasUavBarrier, std::string::npos);
    EXPECT_LT(blasDxrBuild, blasUavBarrier);
    EXPECT_LT(tlasDxrBuild, tlasUavBarrier);
    const auto shaderTablePipelineCheck = dispatchBody.find("shaderTable->GetPipeline() != m_currentPipeline");
    const auto dispatchDescriptorSetBindingCheck = dispatchBody.find("descriptorSetBound");
    const auto dispatchCall = dispatchBody.find("commandList4->DispatchRays(&d3dDesc);");
    ASSERT_NE(shaderTablePipelineCheck, std::string::npos);
    ASSERT_NE(dispatchDescriptorSetBindingCheck, std::string::npos);
    ASSERT_NE(dispatchCall, std::string::npos);
    EXPECT_LT(shaderTablePipelineCheck, dispatchDescriptorSetBindingCheck);
    EXPECT_LT(dispatchDescriptorSetBindingCheck, dispatchCall);
    EXPECT_NE(commandSource.find("commandList4->DispatchRays(&d3dDesc);"), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture,
       VulkanBackendRayTracingRequiresCompleteExtensionAndCommandPath)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const fs::path repoRoot = RepositoryRootFromShaderDirectory(FindShaderDirectory());
    const fs::path vulkanDir = repoRoot / "Source" / "Runtime" / "RHI_Vulkan" / "Private";
    const std::string deviceHeader = ReadTextFile(vulkanDir / "VulkanDevice.h");
    const std::string deviceSource = ReadTextFile(vulkanDir / "VulkanDevice.cpp");
    const std::string commandHeader = ReadTextFile(vulkanDir / "VulkanCommandContext.h");
    const std::string commandSource = ReadTextFile(vulkanDir / "VulkanCommandContext.cpp");
    const std::string rayTracingHeader = ReadTextFile(vulkanDir / "VulkanRayTracing.h");
    const std::string pipelineSource = ReadTextFile(vulkanDir / "VulkanPipeline.cpp");
    const std::string resourceSource = ReadTextFile(vulkanDir / "VulkanResources.cpp");
    const std::string descriptorSource =
        ReadTextFile(vulkanDir / "VulkanDescriptorAllocator.cpp");

    EXPECT_NE(deviceHeader.find("CreateRayTracingPipeline"), std::string::npos);
    EXPECT_NE(deviceHeader.find("CreateShaderTable"), std::string::npos);
    EXPECT_NE(deviceHeader.find("CreateAccelerationStructure"), std::string::npos);
    EXPECT_NE(deviceHeader.find("GetBottomLevelASBuildSizes"), std::string::npos);
    EXPECT_NE(deviceHeader.find("GetTopLevelASBuildSizes"), std::string::npos);
    EXPECT_NE(commandHeader.find("BuildBottomLevelAccelerationStructure"), std::string::npos);
    EXPECT_NE(commandHeader.find("BuildTopLevelAccelerationStructure"), std::string::npos);
    EXPECT_NE(commandHeader.find("DispatchRays"), std::string::npos);

    // Keep the required KHR group structural so a future partial refactor
    // cannot advertise RT after enabling only a subset of the native path.
    // Pipeline-library support is intentionally outside this GFX20 contract:
    // no library creation or interface path is implemented yet.
    EXPECT_NE(deviceSource.find("rayTracingExtensionsAvailable"), std::string::npos);
    EXPECT_NE(deviceSource.find("VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME"),
              std::string::npos);
    EXPECT_NE(deviceSource.find("VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME"),
              std::string::npos);
    EXPECT_NE(deviceSource.find("VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME"),
              std::string::npos);
    EXPECT_NE(deviceSource.find("const bool enableRayTracing"), std::string::npos);
    EXPECT_NE(deviceSource.find("const bool enableBufferDeviceAddress"),
              std::string::npos);
    EXPECT_NE(deviceSource.find("IsVulkanRayTracingFeatureSetSupported(rayTracingFeatureSupport)"),
              std::string::npos);
    EXPECT_NE(deviceSource.find("supportedVulkan12.descriptorBindingPartiallyBound == VK_TRUE"),
              std::string::npos);
    EXPECT_NE(deviceSource.find("supportedVulkan12.runtimeDescriptorArray == VK_TRUE"),
              std::string::npos);
    EXPECT_NE(deviceSource.find("supportedVulkan12.shaderSampledImageArrayNonUniformIndexing"),
              std::string::npos);
    EXPECT_NE(deviceSource.find("supportedVulkan12.shaderStorageBufferArrayNonUniformIndexing"),
              std::string::npos);
    EXPECT_NE(deviceSource.find("vulkan12Features.shaderSampledImageArrayNonUniformIndexing"),
              std::string::npos);
    EXPECT_NE(deviceSource.find("vulkan12Features.shaderStorageBufferArrayNonUniformIndexing"),
              std::string::npos);
    EXPECT_NE(deviceSource.find("supportedAccelerationStructure.accelerationStructure == VK_TRUE"),
              std::string::npos);
    EXPECT_NE(deviceSource.find("supportedRayTracingPipeline.rayTracingPipeline == VK_TRUE"),
              std::string::npos);
    EXPECT_NE(deviceSource.find("m_enabledRayTracing = enableRayTracing;"),
              std::string::npos);
    EXPECT_NE(deviceSource.find("m_enabledRayTracing && !LoadRayTracingFunctions()"),
              std::string::npos);
    EXPECT_NE(deviceSource.find("bool VulkanDevice::LoadRayTracingFunctions()"),
              std::string::npos);
    EXPECT_NE(deviceSource.find("m_rayTracingFunctions.IsComplete()"),
              std::string::npos);

    EXPECT_NE(rayTracingHeader.find("createAccelerationStructure"), std::string::npos);
    EXPECT_NE(rayTracingHeader.find("destroyAccelerationStructure"), std::string::npos);
    EXPECT_NE(rayTracingHeader.find("getAccelerationStructureBuildSizes"), std::string::npos);
    EXPECT_NE(rayTracingHeader.find("getAccelerationStructureDeviceAddress"),
              std::string::npos);
    EXPECT_NE(rayTracingHeader.find("cmdBuildAccelerationStructures"), std::string::npos);
    EXPECT_NE(rayTracingHeader.find("createRayTracingPipelines"), std::string::npos);
    EXPECT_NE(rayTracingHeader.find("getRayTracingShaderGroupHandles"), std::string::npos);
    EXPECT_NE(rayTracingHeader.find("cmdTraceRays"), std::string::npos);
    EXPECT_NE(pipelineSource.find("CreateRayTracingPipeline"), std::string::npos);
    EXPECT_NE(pipelineSource.find("CreateVulkanShaderTable"), std::string::npos);
    EXPECT_NE(resourceSource.find("CreateVulkanAccelerationStructure"), std::string::npos);
    EXPECT_NE(descriptorSource.find("VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR"),
              std::string::npos);
    EXPECT_NE(pipelineSource.find("VkWriteDescriptorSetAccelerationStructureKHR"),
              std::string::npos);
    EXPECT_NE(commandSource.find("cmdBuildAccelerationStructures"), std::string::npos);
    EXPECT_NE(commandSource.find("cmdTraceRays"), std::string::npos);
    EXPECT_NE(commandSource.find("VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT"),
              std::string::npos);
    EXPECT_EQ(commandSource.find("VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_COPY_BIT_KHR"),
              std::string::npos);
    EXPECT_NE(commandSource.find("SubmittedBuildWasOnQueue(m_queueType)"),
              std::string::npos);
    EXPECT_NE(commandSource.find("expectedCompactedSize == 0"),
              std::string::npos);
    EXPECT_NE(commandSource.find("dstAS->GetSize() < expectedCompactedSize"),
              std::string::npos);
    EXPECT_NE(commandSource.find("expectedCompactedSize > srcAS->GetSize()"),
              std::string::npos);

    EXPECT_NE(deviceSource.find("m_capabilities.supportsRaytracing = hasRayTracingImplementation;"),
              std::string::npos);
    EXPECT_NE(deviceSource.find("m_capabilities.supportsRaytracingPipeline ="),
              std::string::npos);
    EXPECT_NE(deviceSource.find("m_capabilities.supportsRayQuery = false;"), std::string::npos);
    EXPECT_NE(deviceSource.find("m_capabilities.supportsAccelerationStructureUpdate ="),
              std::string::npos);
    EXPECT_NE(deviceSource.find("m_capabilities.supportsAccelerationStructureCompaction =\n            hasRayTracingImplementation;"),
              std::string::npos);
    EXPECT_NE(deviceSource.find("m_capabilities.maxRayRecursionDepth = hasRayTracingImplementation"),
              std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, ToneMappingOperatorUsesSharedRuntimeSettings)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const fs::path renderRoot = FindShaderDirectory().parent_path();
    const fs::path postProcessIncludeDir = renderRoot / "Include" / "Render" / "PostProcess";
    const std::string settingsHeader = ReadTextFile(postProcessIncludeDir / "PostProcessStack.h");
    const std::string toneMappingHeader = ReadTextFile(postProcessIncludeDir / "ToneMapping.h");
    const std::string toneMappingTypesHeader = ReadTextFile(postProcessIncludeDir / "ToneMappingTypes.h");
    const std::string toneMappingSource =
        ReadTextFile(renderRoot / "Private" / "PostProcess" / "ToneMapping.cpp");
    const std::string sceneRendererSource =
        ReadTextFile(renderRoot / "Private" / "Renderer" / "SceneRenderer.cpp");

    EXPECT_NE(toneMappingTypesHeader.find("enum class ToneMappingOperator : uint8"), std::string::npos);
    EXPECT_NE(toneMappingTypesHeader.find("enum class ToneMappingOutputColorSpace : uint8"), std::string::npos);
    EXPECT_EQ(toneMappingTypesHeader.find("ToneMappingExposureMode"),
              std::string::npos);
    EXPECT_EQ(toneMappingTypesHeader.find("ManualMultiplier"),
              std::string::npos);
    EXPECT_EQ(toneMappingTypesHeader.find("CameraEV100"),
              std::string::npos);
    EXPECT_NE(toneMappingTypesHeader.find("Linear"), std::string::npos);
    EXPECT_NE(toneMappingTypesHeader.find("SRGB"), std::string::npos);
    EXPECT_EQ(toneMappingHeader.find("enum class ToneMappingOperator"), std::string::npos);
    EXPECT_NE(settingsHeader.find("#include \"Render/PostProcess/ToneMappingTypes.h\""), std::string::npos);
    EXPECT_NE(toneMappingHeader.find("#include \"Render/PostProcess/ToneMappingTypes.h\""), std::string::npos);
    EXPECT_EQ(settingsHeader.find("#include \"Render/PostProcess/ToneMapping.h\""), std::string::npos);
    EXPECT_NE(settingsHeader.find("RenderExposureSettings exposureSettings{};"),
              std::string::npos);
    EXPECT_EQ(settingsHeader.find("ToneMappingExposureMode exposureMode"),
              std::string::npos);
    EXPECT_EQ(settingsHeader.find("float cameraEV100"), std::string::npos);
    EXPECT_NE(settingsHeader.find("ToneMappingOperator toneMappingOperator = ToneMappingOperator::ACES;"),
              std::string::npos);
    EXPECT_NE(settingsHeader.find("ToneMappingOutputColorSpace toneMappingOutputColorSpace = ToneMappingOutputColorSpace::SRGB;"),
              std::string::npos);
    EXPECT_NE(settingsHeader.find("bool enableRayTracedReflections = false;"), std::string::npos);
    EXPECT_NE(settingsHeader.find("bool enableRayTracedReflectionDenoise = true;"), std::string::npos);
    EXPECT_NE(settingsHeader.find("float rayTracedReflectionIntensity = 1.0f;"), std::string::npos);
    EXPECT_NE(settingsHeader.find("float rayTracedReflectionResolutionScale = 1.0f;"), std::string::npos);
    EXPECT_NE(settingsHeader.find("float rayTracedReflectionMaxDistance = 50.0f;"), std::string::npos);
    EXPECT_NE(settingsHeader.find("float rayTracedReflectionMaxRoughness = 1.0f;"), std::string::npos);
    EXPECT_NE(settingsHeader.find("float rayTracedReflectionDistanceFadeStart = 0.8f;"), std::string::npos);
    EXPECT_NE(settingsHeader.find("uint32 rayTracedReflectionInstanceMask = 0xFFu;"), std::string::npos);
    EXPECT_NE(settingsHeader.find("uint32 rayTracedReflectionSamplesPerPixel = 1;"), std::string::npos);
    EXPECT_NE(settingsHeader.find("float rayTracedReflectionRoughnessConeSpread = 1.0f;"), std::string::npos);
    EXPECT_NE(settingsHeader.find("float rayTracedReflectionNormalBias = 0.02f;"), std::string::npos);
    EXPECT_NE(settingsHeader.find("float rayTracedReflectionRayMinT = 0.001f;"), std::string::npos);
    EXPECT_NE(settingsHeader.find("float rayTracedReflectionFireflyClamp = 64.0f;"), std::string::npos);
    EXPECT_NE(settingsHeader.find("float rayTracedReflectionTemporalBlendFactor = 0.85f;"), std::string::npos);
    EXPECT_NE(settingsHeader.find("float rayTracedReflectionHistoryLuminanceTolerance = 4.0f;"), std::string::npos);
    EXPECT_NE(settingsHeader.find("float rayTracedReflectionHistoryConfidenceThreshold = 0.05f;"), std::string::npos);
    EXPECT_NE(settingsHeader.find("float rayTracedReflectionHistoryVelocityRejectionScale = 8.0f;"), std::string::npos);
    EXPECT_NE(settingsHeader.find("uint32 rayTracedReflectionDenoiseRadius = 1;"), std::string::npos);
    EXPECT_NE(settingsHeader.find("float rayTracedReflectionDenoiseNormalThreshold = 0.85f;"),
              std::string::npos);
    EXPECT_NE(settingsHeader.find("float rayTracedReflectionDenoiseCenterWeight = 1.0f;"), std::string::npos);
    EXPECT_NE(settingsHeader.find("float rayTracedReflectionDenoiseLowConfidenceDepthScale = 4.0f;"), std::string::npos);
    EXPECT_NE(toneMappingSource.find("AddToGraphWithExposure"), std::string::npos);
    EXPECT_NE(toneMappingSource.find("Acquire(ToneBloomEffect::ToneMapping, data.outputFormat)"),
              std::string::npos);
    EXPECT_NE(toneMappingSource.find("descriptorDesc.BindBuffer(4, exposureState);"),
              std::string::npos);
    EXPECT_EQ(toneMappingSource.find("ResolveToneMappingExposure"),
              std::string::npos);
    EXPECT_EQ(toneMappingSource.find("settings.exposureMode"),
              std::string::npos);
    EXPECT_EQ(toneMappingHeader.find("SetExposure("), std::string::npos);
    EXPECT_EQ(toneMappingHeader.find("GetExposure("), std::string::npos);
    EXPECT_EQ(toneMappingHeader.find("m_exposure"), std::string::npos);
    EXPECT_EQ(toneMappingSource.find("m_exposure"), std::string::npos);
    EXPECT_NE(toneMappingSource.find("m_operator = settings.toneMappingOperator;"), std::string::npos);
    EXPECT_NE(toneMappingSource.find("m_outputColorSpace = settings.toneMappingOutputColorSpace;"),
              std::string::npos);
    EXPECT_NE(toneMappingSource.find("constants.outputColorSpace = static_cast<uint32>(data.outputColorSpace);"),
              std::string::npos);
    EXPECT_NE(sceneRendererSource.find("ToneMappingOutputColorSpace SceneRenderer::ResolveToneMappingOutputColorSpace"),
              std::string::npos);
    EXPECT_NE(sceneRendererSource.find("IsSRGBFormat(outputFormat)"), std::string::npos);
    EXPECT_NE(sceneRendererSource.find("return ToneMappingOutputColorSpace::Linear;"), std::string::npos);
    EXPECT_NE(sceneRendererSource.find("return ToneMappingOutputColorSpace::SRGB;"), std::string::npos);
    EXPECT_NE(sceneRendererSource.find("policy.toneMappingOutputColorSpace = ResolveToneMappingOutputColorSpace(policy.toneMappingOutputFormat);"),
              std::string::npos);
    EXPECT_NE(sceneRendererSource.find("effectivePostProcessSettings.toneMappingOutputColorSpace ="),
              std::string::npos);
    EXPECT_NE(sceneRendererSource.find("ResolveToneMappingOutputColorSpace(backBufferFormat)"),
              std::string::npos);
    EXPECT_NE(sceneRendererSource.find("m_postProcessStats.toneMappingOutputColorSpace = m_sceneColorFormatPolicy.toneMappingOutputColorSpace;"),
              std::string::npos);
    EXPECT_NE(sceneRendererSource.find("diagnostics.toneMappingOutputColorSpace = m_postProcessStats.toneMappingOutputColorSpace;"),
              std::string::npos);

    const auto defaultsStart = sceneRendererSource.find("PostProcessSettings MakeDefaultRuntimePostProcessSettings()");
    ASSERT_NE(defaultsStart, std::string::npos);
    const auto defaultsEnd = sceneRendererSource.find("SceneRenderer::SceneRenderer()", defaultsStart);
    ASSERT_NE(defaultsEnd, std::string::npos);
    const std::string defaultsBody = sceneRendererSource.substr(defaultsStart, defaultsEnd - defaultsStart);
    EXPECT_NE(defaultsBody.find("settings.toneMappingOperator = ToneMappingOperator::ACES;"), std::string::npos);
    EXPECT_NE(defaultsBody.find("settings.enableRayTracedReflections = false;"), std::string::npos);
    EXPECT_NE(defaultsBody.find("settings.enableRayTracedReflectionDenoise = true;"), std::string::npos);

    const auto setupStart = sceneRendererSource.find("void SceneRenderer::SetupDefaultPostProcess()");
    ASSERT_NE(setupStart, std::string::npos);
    const std::string setupBody = sceneRendererSource.substr(setupStart);
    EXPECT_EQ(setupBody.find("SetOperator(ToneMappingOperator::None)"), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, ModelViewerExposesShadowQualityPresets)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const fs::path modelViewerPath = FindModelViewerSourcePath();
    if (modelViewerPath.empty())
    {
        const fs::path samplePath =
            FindRenderVerseSceneSourcePath("ModelViewerSample.cpp");
        ASSERT_FALSE(samplePath.empty());
        const std::string currentSource = ReadTextFile(samplePath);
        EXPECT_NE(currentSource.find("context.renderSettings.shadows.enabled = true;"),
                  std::string::npos);
        EXPECT_NE(currentSource.find("context.renderSettings.shadows.atlasResolution ="),
                  std::string::npos);
        EXPECT_NE(currentSource.find("context.renderSettings.shadows.cascadeCount ="),
                  std::string::npos);
        EXPECT_NE(currentSource.find(
                      "context.options.quality == \"low\" ? 1024u : 2048u"),
                  std::string::npos);
        EXPECT_NE(currentSource.find("MakeDirectionalLight("), std::string::npos);
        EXPECT_EQ(currentSource.find("engine.SetRenderFrameSettings("),
                  std::string::npos);
        EXPECT_EQ(currentSource.find("GetSceneRenderer("), std::string::npos);
        return;
    }
    ASSERT_FALSE(modelViewerPath.empty());
    const std::string source = ReadTextFile(modelViewerPath);

    EXPECT_NE(source.find("--shadow-quality <default|low|medium|high|ultra>"), std::string::npos);
    EXPECT_NE(source.find("enum class ShadowQualityPreset"), std::string::npos);
    EXPECT_NE(source.find("bool ParseShadowQualityPreset"), std::string::npos);
    EXPECT_NE(source.find("value == \"default\""), std::string::npos);
    EXPECT_NE(source.find("value == \"low\""), std::string::npos);
    EXPECT_NE(source.find("value == \"medium\""), std::string::npos);
    EXPECT_NE(source.find("value == \"high\""), std::string::npos);
    EXPECT_NE(source.find("value == \"ultra\""), std::string::npos);
    EXPECT_NE(source.find("RenderShadowSettings MakeShadowQualityConfig"), std::string::npos);
    EXPECT_NE(source.find("return RenderShadowSettings{};"), std::string::npos);
    EXPECT_NE(source.find("config.atlasResolution = 4096;"), std::string::npos);
    EXPECT_NE(source.find("config.shadowBias = 0.0025f;"), std::string::npos);
    EXPECT_NE(source.find("config.normalBias = 0.0300f;"), std::string::npos);
    EXPECT_NE(source.find("MakeShadowQualityConfig(options.shadowQualityPreset)"), std::string::npos);
    EXPECT_NE(source.find("frameSettings.shadows ="), std::string::npos);
    EXPECT_NE(source.find("engine.SetRenderFrameSettings(frameSettings)"), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, ModelViewerExposesTonemapOperatorSelection)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const fs::path modelViewerPath = FindModelViewerSourcePath();
    if (modelViewerPath.empty())
    {
        const fs::path samplePath =
            FindRenderVerseSceneSourcePath("RenderPipelineShowcaseSample.cpp");
        ASSERT_FALSE(samplePath.empty());
        const std::string currentSource = ReadTextFile(samplePath);
        EXPECT_NE(currentSource.find(
                      "context.renderSettings.postProcess.toneMappingOperator ="),
                  std::string::npos);
        EXPECT_NE(currentSource.find("RenderToneMappingOperator::ACES"),
                  std::string::npos);
        EXPECT_NE(currentSource.find(
                      "context.renderSettings.postProcess.exposureSettings.mode ="),
                  std::string::npos);
        EXPECT_NE(currentSource.find(
                      "RenderExposureMode::ManualEV100"),
                  std::string::npos);
        EXPECT_NE(currentSource.find(
                      "context.renderSettings.postProcess.exposureSettings.manualEV100 ="),
                  std::string::npos);
        EXPECT_NE(currentSource.find(
                      "context.renderSettings.postProcess.exposureSettings.exposureCompensationEV ="),
                  std::string::npos);
        EXPECT_NE(currentSource.find(
                      "context.renderSettings.postProcess.gamma = 2.2f;"),
                  std::string::npos);
        EXPECT_NE(currentSource.find(
                      "context.renderSettings.postProcess.enableBloom = true;"),
                  std::string::npos);
        EXPECT_NE(currentSource.find(
                      "reporter.Enable(\"ACESToneMappingRequested\")"),
                  std::string::npos);
        EXPECT_EQ(currentSource.find("GetPostProcessSettings("), std::string::npos);
        EXPECT_EQ(currentSource.find("ApplyPostProcessSettings("), std::string::npos);
        EXPECT_EQ(currentSource.find("postProcess.exposure ="),
                  std::string::npos);
        return;
    }
    ASSERT_FALSE(modelViewerPath.empty());
    const std::string source = ReadTextFile(modelViewerPath);

    EXPECT_NE(source.find("#include \"Engine/Engine.h\""), std::string::npos);
    EXPECT_NE(source.find("--tonemap <default|none|reinhard|reinhard-extended|aces|uncharted2|neutral>"),
              std::string::npos);
    EXPECT_NE(source.find("--post-exposure <linear>"), std::string::npos);
    EXPECT_NE(source.find("range [0.0, 64.0]"), std::string::npos);
    EXPECT_NE(source.find("--camera-ev100 <value>"), std::string::npos);
    EXPECT_NE(source.find("range [-16.0, 32.0]"), std::string::npos);
    EXPECT_NE(source.find("--exposure-compensation <ev>"), std::string::npos);
    EXPECT_NE(source.find("range [-16.0, 16.0]"), std::string::npos);
    EXPECT_NE(source.find("--display-gamma <value>"), std::string::npos);
    EXPECT_NE(source.find("range [0.1, 10.0]"), std::string::npos);
    EXPECT_NE(source.find("--bloom-intensity <value>"), std::string::npos);
    EXPECT_NE(source.find("range [0.0, 16.0]"), std::string::npos);
    EXPECT_NE(source.find("--bloom-threshold <value>"), std::string::npos);
    EXPECT_NE(source.find("range [0.0, 64.0]"), std::string::npos);
    EXPECT_NE(source.find("--bloom-radius <texels>"), std::string::npos);
    EXPECT_NE(source.find("enum class ToneMapSelection"), std::string::npos);
    EXPECT_NE(source.find("bool postExposureSet = false;"), std::string::npos);
    EXPECT_NE(source.find("bool displayGammaSet = false;"), std::string::npos);
    EXPECT_NE(source.find("bool cameraEV100Set = false;"), std::string::npos);
    EXPECT_NE(source.find("bool exposureCompensationSet = false;"), std::string::npos);
    EXPECT_NE(source.find("bool bloomIntensitySet = false;"), std::string::npos);
    EXPECT_NE(source.find("bool bloomThresholdSet = false;"), std::string::npos);
    EXPECT_NE(source.find("bool bloomRadiusSet = false;"), std::string::npos);
    EXPECT_NE(source.find("float postExposure = 1.0f;"), std::string::npos);
    EXPECT_NE(source.find("float displayGamma = 2.2f;"), std::string::npos);
    EXPECT_NE(source.find("float cameraEV100 = 0.0f;"), std::string::npos);
    EXPECT_NE(source.find("float exposureCompensationEV = 0.0f;"), std::string::npos);
    EXPECT_NE(source.find("float bloomIntensity = 0.0f;"), std::string::npos);
    EXPECT_NE(source.find("float bloomThreshold = 1.0f;"), std::string::npos);
    EXPECT_NE(source.find("float bloomRadius = 0.5f;"), std::string::npos);

    const auto parseStart = source.find("bool ParseToneMapSelection");
    ASSERT_NE(parseStart, std::string::npos);
    const auto parseEnd = source.find("bool TryGetToneMappingOperator", parseStart);
    ASSERT_NE(parseEnd, std::string::npos);
    const std::string parseBody = source.substr(parseStart, parseEnd - parseStart);
    EXPECT_NE(parseBody.find("value == \"default\""), std::string::npos);
    EXPECT_NE(parseBody.find("value == \"none\""), std::string::npos);
    EXPECT_NE(parseBody.find("value == \"reinhard\""), std::string::npos);
    EXPECT_NE(parseBody.find("value == \"reinhard-extended\""), std::string::npos);
    EXPECT_NE(parseBody.find("value == \"aces\""), std::string::npos);
    EXPECT_NE(parseBody.find("value == \"uncharted2\""), std::string::npos);
    EXPECT_NE(parseBody.find("value == \"neutral\""), std::string::npos);

    const auto operatorStart = source.find("bool TryGetToneMappingOperator");
    ASSERT_NE(operatorStart, std::string::npos);
    const auto operatorEnd = source.find("RenderShadowSettings MakeShadowQualityConfig", operatorStart);
    ASSERT_NE(operatorEnd, std::string::npos);
    const std::string operatorBody = source.substr(operatorStart, operatorEnd - operatorStart);
    EXPECT_NE(operatorBody.find("outOperator = RenderToneMappingOperator::None;"), std::string::npos);
    EXPECT_NE(operatorBody.find("outOperator = RenderToneMappingOperator::Reinhard;"), std::string::npos);
    EXPECT_NE(operatorBody.find("outOperator = RenderToneMappingOperator::ReinhardExtended;"), std::string::npos);
    EXPECT_NE(operatorBody.find("outOperator = RenderToneMappingOperator::ACES;"), std::string::npos);
    EXPECT_NE(operatorBody.find("outOperator = RenderToneMappingOperator::Uncharted2;"), std::string::npos);
    EXPECT_NE(operatorBody.find("outOperator = RenderToneMappingOperator::Neutral;"), std::string::npos);

    const auto parseFloatStart = source.find("bool ParseFloat");
    ASSERT_NE(parseFloatStart, std::string::npos);
    const auto parseFloatEnd = source.find("bool ParseOptions", parseFloatStart);
    ASSERT_NE(parseFloatEnd, std::string::npos);
    const std::string parseFloatBody = source.substr(parseFloatStart, parseFloatEnd - parseFloatStart);
    EXPECT_NE(parseFloatBody.find("std::stof(text, &parsedChars)"), std::string::npos);
    EXPECT_NE(parseFloatBody.find("parsedChars != std::strlen(text)"), std::string::npos);
    EXPECT_NE(parseFloatBody.find("!std::isfinite(parsed)"), std::string::npos);

    EXPECT_NE(source.find("arg == \"--post-exposure\""), std::string::npos);
    EXPECT_NE(source.find("parsed < 0.0f || parsed > 64.0f"), std::string::npos);
    EXPECT_NE(source.find("Invalid --post-exposure value"), std::string::npos);
    EXPECT_NE(source.find("arg == \"--camera-ev100\""), std::string::npos);
    EXPECT_NE(source.find("parsed < -16.0f || parsed > 32.0f"), std::string::npos);
    EXPECT_NE(source.find("Invalid --camera-ev100 value"), std::string::npos);
    EXPECT_NE(source.find("arg == \"--exposure-compensation\""), std::string::npos);
    EXPECT_NE(source.find("parsed < -16.0f || parsed > 16.0f"), std::string::npos);
    EXPECT_NE(source.find("Invalid --exposure-compensation value"), std::string::npos);
    EXPECT_NE(source.find("options.cameraEV100Set && options.postExposureSet"), std::string::npos);
    EXPECT_NE(source.find("--camera-ev100 cannot be combined with --post-exposure"), std::string::npos);
    EXPECT_NE(source.find("options.exposureCompensationSet && !options.cameraEV100Set"), std::string::npos);
    EXPECT_NE(source.find("--exposure-compensation requires --camera-ev100"), std::string::npos);
    EXPECT_NE(source.find("arg == \"--display-gamma\""), std::string::npos);
    EXPECT_NE(source.find("parsed < 0.1f || parsed > 10.0f"), std::string::npos);
    EXPECT_NE(source.find("Invalid --display-gamma value"), std::string::npos);
    EXPECT_NE(source.find("arg == \"--bloom-intensity\""), std::string::npos);
    EXPECT_NE(source.find("parsed < 0.0f || parsed > 16.0f"), std::string::npos);
    EXPECT_NE(source.find("Invalid --bloom-intensity value"), std::string::npos);
    EXPECT_NE(source.find("arg == \"--bloom-threshold\""), std::string::npos);
    EXPECT_NE(source.find("Invalid --bloom-threshold value"), std::string::npos);
    EXPECT_NE(source.find("arg == \"--bloom-radius\""), std::string::npos);
    EXPECT_NE(source.find("Invalid --bloom-radius value"), std::string::npos);
    EXPECT_NE(source.find("RenderFrameSettings frameSettings = engine.GetRenderFrameSettings();"),
              std::string::npos);
    EXPECT_NE(source.find("frameSettings.postProcess.toneMappingOperator = toneMapping;"), std::string::npos);
    EXPECT_NE(source.find("frameSettings.postProcess.exposureSettings.mode"),
              std::string::npos);
    EXPECT_NE(source.find("frameSettings.postProcess.exposureSettings.manualEV100"),
              std::string::npos);
    EXPECT_NE(source.find("frameSettings.postProcess.exposureSettings.exposureCompensationEV ="),
              std::string::npos);
    EXPECT_NE(source.find("options.exposureCompensationSet ? options.exposureCompensationEV"),
              std::string::npos);
    EXPECT_EQ(source.find("frameSettings.postProcess.exposureMode"),
              std::string::npos);
    EXPECT_EQ(source.find("frameSettings.postProcess.cameraEV100"),
              std::string::npos);
    EXPECT_EQ(source.find("frameSettings.postProcess.exposureCompensationEV"),
              std::string::npos);
    EXPECT_EQ(source.find("RenderExposureMode::ManualMultiplier"),
              std::string::npos);
    EXPECT_EQ(source.find("frameSettings.postProcess.exposure ="),
              std::string::npos);
    EXPECT_NE(source.find("frameSettings.postProcess.gamma = options.displayGamma;"), std::string::npos);
    EXPECT_NE(source.find("frameSettings.postProcess.bloomIntensity = options.bloomIntensity;"), std::string::npos);
    EXPECT_NE(source.find("frameSettings.postProcess.bloomThreshold = options.bloomThreshold;"), std::string::npos);
    EXPECT_NE(source.find("frameSettings.postProcess.bloomRadius = options.bloomRadius;"), std::string::npos);
    EXPECT_NE(source.find("engine.SetRenderFrameSettings(frameSettings)"), std::string::npos);
    EXPECT_NE(source.find("TryGetToneMappingOperator(options.tonemapSelection, toneMapping)"),
              std::string::npos);
    EXPECT_NE(source.find("Invalid --tonemap value"), std::string::npos);
    EXPECT_EQ(source.find("options.tonemapSelection = ToneMapSelection::ACES"), std::string::npos);
    EXPECT_EQ(source.find("GetPostProcessSettings()"), std::string::npos);
    EXPECT_EQ(source.find("ApplyPostProcessSettings("), std::string::npos);
}

TEST_F(PipelineCacheValidationFixture, ModelViewerRayTracingSmokeGatesAreObservable)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const fs::path modelViewerPath = FindModelViewerSourcePath();
    if (modelViewerPath.empty())
    {
        const fs::path shaderDir = FindShaderDirectory();
        ASSERT_FALSE(shaderDir.empty());
        const fs::path repoRoot = RepositoryRootFromShaderDirectory(shaderDir);
        const std::string frameTypes = ReadTextFile(
            repoRoot / "Source" / "Runtime" / "RenderContracts" / "Include" / "RenderContracts" /
            "RenderFrameTypes.h");
        EXPECT_NE(frameTypes.find("struct RenderRayTracingSettings"),
                  std::string::npos);
        EXPECT_NE(frameTypes.find("RenderRayTracingSettings rayTracing;"),
                  std::string::npos);

        const fs::path sceneRoot = repoRoot / "Samples" / "RenderVerseSamples" /
                                   "Scenes";
        ASSERT_TRUE(fs::is_directory(sceneRoot));
        constexpr std::array<const char*, 4> forbidden = {
            "RayTracingScene",
            "RayTracedShadowPass",
            "RayTracedReflectionPass",
            "GetSceneRenderer(",
        };
        size_t sourceCount = 0;
        for (const fs::directory_entry& entry :
             fs::recursive_directory_iterator(sceneRoot))
        {
            if (!entry.is_regular_file() || entry.path().extension() != ".cpp")
            {
                continue;
            }
            ++sourceCount;
            const std::string currentSource = ReadTextFile(entry.path());
            for (const char* token : forbidden)
            {
                EXPECT_EQ(currentSource.find(token), std::string::npos)
                    << entry.path().string()
                    << " owns engine Render policy via " << token;
            }
        }
        EXPECT_GE(sourceCount, 13u);
        return;
    }
    ASSERT_FALSE(modelViewerPath.empty());
    const std::string source = ReadTextFile(modelViewerPath);

    EXPECT_NE(source.find("--ray-traced-reflections"), std::string::npos);
    EXPECT_NE(source.find("--no-rt-reflection-denoise"), std::string::npos);
    EXPECT_NE(source.find("--rt-max-rays"), std::string::npos);
    EXPECT_NE(source.find("--rt-max-denoise-taps"), std::string::npos);
    EXPECT_NE(source.find("--rt-max-resource-bytes"), std::string::npos);
    EXPECT_NE(source.find("--rt-max-gpu-ms"), std::string::npos);
    EXPECT_NE(source.find("--rt-max-shadow-gpu-ms"), std::string::npos);
    EXPECT_NE(source.find("--rt-max-reflection-gpu-ms"), std::string::npos);
    EXPECT_NE(source.find("--rt-recovery-reflection-gpu-ms"), std::string::npos);
    EXPECT_NE(source.find("--rt-gpu-adjust-frames"), std::string::npos);
    EXPECT_NE(source.find("--rt-reset-history-frame"), std::string::npos);
    EXPECT_NE(source.find("--rt-resize-frame"), std::string::npos);
    EXPECT_NE(source.find("--rt-resize-width"), std::string::npos);
    EXPECT_NE(source.find("--rt-resize-height"), std::string::npos);
    EXPECT_NE(source.find("--expect-ray-traced-shadow-ready"), std::string::npos);
    EXPECT_NE(source.find("--expect-ray-traced-shadow-history-ready"), std::string::npos);
    EXPECT_NE(source.find("--expect-ray-traced-shadow-history-reset-ready"), std::string::npos);
    EXPECT_NE(source.find("--expect-ray-traced-shadow-history-resize-ready"), std::string::npos);
    EXPECT_NE(source.find("--expect-ray-traced-reflection-ready"), std::string::npos);
    EXPECT_NE(source.find("--expect-ray-traced-reflection-history-ready"), std::string::npos);
    EXPECT_NE(source.find("--expect-ray-traced-reflection-history-reset-ready"), std::string::npos);
    EXPECT_NE(source.find("--expect-ray-traced-reflection-history-resize-ready"), std::string::npos);
    EXPECT_NE(source.find("--expect-ray-tracing-budget-applied"), std::string::npos);
    EXPECT_NE(source.find("--expect-ray-tracing-ray-budget-respected"), std::string::npos);
    EXPECT_NE(source.find("--expect-ray-tracing-resource-budget-exceeded"), std::string::npos);
    EXPECT_NE(source.find("--expect-ray-tracing-gpu-timing-ready"), std::string::npos);
    EXPECT_NE(source.find("--expect-ray-tracing-gpu-budget-applied"), std::string::npos);
    EXPECT_NE(source.find("--expect-ray-tracing-gpu-budget-recovered"), std::string::npos);
    EXPECT_NE(source.find("bool expectRayTracedShadowReady = false;"), std::string::npos);
    EXPECT_NE(source.find("bool expectRayTracedShadowHistoryReady = false;"), std::string::npos);
    EXPECT_NE(source.find("bool expectRayTracedShadowHistoryResetReady = false;"), std::string::npos);
    EXPECT_NE(source.find("bool expectRayTracedShadowHistoryResizeReady = false;"), std::string::npos);
    EXPECT_NE(source.find("bool expectRayTracedReflectionReady = false;"), std::string::npos);
    EXPECT_NE(source.find("bool expectRayTracedReflectionHistoryReady = false;"), std::string::npos);
    EXPECT_NE(source.find("bool expectRayTracedReflectionHistoryResetReady = false;"), std::string::npos);
    EXPECT_NE(source.find("bool expectRayTracedReflectionHistoryResizeReady = false;"), std::string::npos);
    EXPECT_NE(source.find("bool enableRayTracedReflections = false;"), std::string::npos);
    EXPECT_NE(source.find("bool enableRayTracedReflectionDenoise = true;"), std::string::npos);
    EXPECT_NE(source.find("uint64 rayTracingMaxRayCount = 0;"), std::string::npos);
    EXPECT_NE(source.find("uint64 rayTracingMaxDenoiseTapCount = 0;"), std::string::npos);
    EXPECT_NE(source.find("uint64 rayTracingMaxResourceBytes = 0;"), std::string::npos);
    EXPECT_NE(source.find("float rayTracingMaxGpuMs = 0.0f;"), std::string::npos);
    EXPECT_NE(source.find("float rayTracingMaxShadowGpuMs = 0.0f;"), std::string::npos);
    EXPECT_NE(source.find("float rayTracingMaxReflectionGpuMs = 0.0f;"), std::string::npos);
    EXPECT_NE(source.find("float rayTracingRecoveryMaxReflectionGpuMs = 0.0f;"), std::string::npos);
    EXPECT_NE(source.find("uint32 rayTracingGpuAdjustmentFrameCount = 0;"), std::string::npos);
    EXPECT_NE(source.find("uint32 rayTracingHistoryResetFrame = 0;"), std::string::npos);
    EXPECT_NE(source.find("uint32 rayTracingResizeFrame = 0;"), std::string::npos);
    EXPECT_NE(source.find("uint32 rayTracingResizeWidth = 0;"), std::string::npos);
    EXPECT_NE(source.find("uint32 rayTracingResizeHeight = 0;"), std::string::npos);
    EXPECT_NE(source.find("bool expectRayTracingBudgetApplied = false;"), std::string::npos);
    EXPECT_NE(source.find("bool expectRayTracingRayBudgetRespected = false;"), std::string::npos);
    EXPECT_NE(source.find("bool expectRayTracingResourceBudgetExceeded = false;"), std::string::npos);
    EXPECT_NE(source.find("bool expectRayTracingGpuTimingReady = false;"), std::string::npos);
    EXPECT_NE(source.find("bool expectRayTracingGpuBudgetApplied = false;"), std::string::npos);
    EXPECT_NE(source.find("bool expectRayTracingGpuBudgetRecovered = false;"), std::string::npos);
    EXPECT_NE(source.find("const bool dx12SmokeRequested = rayTracingSmokeRequested ||"),
              std::string::npos);
    EXPECT_NE(source.find("options.backend = dx12SmokeRequested ? RHIBackendType::DX12 : RHIBackendType::DX11;"),
              std::string::npos);
    EXPECT_NE(source.find("frameSettings.rayTracing.enableReflections ="), std::string::npos);
    EXPECT_NE(source.find("frameSettings.postProcess.enableRayTracedReflectionDenoise ="),
              std::string::npos);
    EXPECT_NE(source.find("bool IsRayTracedShadowReady(\n        const RenderFrameFeatureDiagnostics*"), std::string::npos);
    EXPECT_NE(source.find("bool IsRayTracedShadowHistoryReady(\n        const RenderFrameFeatureDiagnostics*"), std::string::npos);
    EXPECT_NE(source.find("bool IsRayTracedReflectionReady(const RenderFrameFeatureDiagnostics*"), std::string::npos);
    EXPECT_NE(source.find("const RenderRayTracingDiagnostics stats = sceneRenderer->rayTracing;"),
              std::string::npos);
    EXPECT_NE(source.find("engine.SetRenderFrameSettings(frameSettings)"), std::string::npos);
    EXPECT_NE(source.find("frameSettings.rayTracing.maxTrackedResourceBytes ="),
              std::string::npos);
    EXPECT_NE(source.find("frameSettings.rayTracing.maxMeasuredGpuMs = options.rayTracingMaxGpuMs;"), std::string::npos);
    EXPECT_NE(source.find("frameSettings.rayTracing.maxReflectionMeasuredGpuMs ="), std::string::npos);
    EXPECT_NE(source.find("frameSettings.rayTracing.gpuTimingAdjustmentFrameCount ="),
              std::string::npos);
    EXPECT_NE(source.find("DescribeRayTracingShadowHistoryReadiness"), std::string::npos);
    EXPECT_NE(source.find("DescribeRayTracingReflectionHistoryReadiness"), std::string::npos);
    EXPECT_NE(source.find("DescribeRayTracingBudgetReadiness"), std::string::npos);
    EXPECT_NE(source.find("cachedBLASCount="), std::string::npos);
    EXPECT_NE(source.find("evictedBLASCount="), std::string::npos);
    EXPECT_NE(source.find("trackedResourceBudget="), std::string::npos);
    EXPECT_NE(source.find("resourceBudgetExceeded="), std::string::npos);
    EXPECT_NE(source.find("resourceBudgetEvictedBLASCount="), std::string::npos);
    EXPECT_NE(source.find("releasedBLASScratchCount="), std::string::npos);
    EXPECT_NE(source.find("pendingBLASScratchReleaseCount="), std::string::npos);
    EXPECT_NE(source.find("releasedBLASScratchBytes="), std::string::npos);
    EXPECT_NE(source.find("resourceBudgetEvictionAttempted="), std::string::npos);
    EXPECT_NE(source.find("resourceByteAccountingOverflowed="), std::string::npos);
    EXPECT_NE(source.find("rtTrackedResourceBytes="), std::string::npos);
    EXPECT_NE(source.find("cachedBLASAccelerationStructureBytes="), std::string::npos);
    EXPECT_NE(source.find("topLevelAccelerationStructureBytes="), std::string::npos);
    EXPECT_NE(source.find("materialMetadataBufferBytes="), std::string::npos);
    EXPECT_NE(source.find("IsRayTracingResourceBudgetExceeded"), std::string::npos);
    EXPECT_NE(source.find("DescribeRayTracingGpuTimingReadiness"), std::string::npos);
    EXPECT_NE(source.find("IsRayTracingGpuTimingReady"), std::string::npos);
    EXPECT_NE(source.find("DescribeRayTracingGpuBudgetReadiness"), std::string::npos);
    EXPECT_NE(source.find("IsRayTracingGpuBudgetApplied"), std::string::npos);
    EXPECT_NE(source.find("DescribeRayTracingGpuBudgetRecoveryReadiness"), std::string::npos);
    EXPECT_NE(source.find("IsRayTracingGpuBudgetRecovered"), std::string::npos);
    EXPECT_NE(source.find("ApplyRayTracingGpuRecoveryBudgetSettings"), std::string::npos);
    EXPECT_NE(source.find("stats.shadowGpuTimingQueriesRecorded"), std::string::npos);
    EXPECT_NE(source.find("stats.reflectionGpuTimingQueriesRecorded"), std::string::npos);
    EXPECT_NE(source.find("stats.gpuTimeBudgetApplied && pathBudgetApplied"), std::string::npos);
    EXPECT_NE(source.find("stats.reflectionGpuTimeBudgetQualityScale < 0.999f"), std::string::npos);
    EXPECT_NE(source.find("stats.reflectionGpuTimeBudgetQualityScale > baselineReflectionQualityScale"),
              std::string::npos);
    EXPECT_NE(source.find("stats.reflectionResolutionScale > baselineReflectionScale"), std::string::npos);
    EXPECT_NE(source.find("stats.estimatedTotalRayCount > stats.rayBudget"), std::string::npos);
    EXPECT_NE(source.find("stats.shadowRequested && stats.shadowSupported && stats.shadowRecorded"),
              std::string::npos);
    EXPECT_NE(source.find("stats.shadowHistoryAvailable &&"), std::string::npos);
    EXPECT_NE(source.find("stats.shadowTemporalAccumulated"), std::string::npos);
    EXPECT_NE(source.find("stats.shadowHistoryReset &&"), std::string::npos);
    EXPECT_NE(source.find("stats.shadowHistoryRecreated &&"), std::string::npos);
    EXPECT_NE(source.find("stats.shadowHistoryResolutionChanged &&"), std::string::npos);
    EXPECT_NE(source.find("stats.shadowWidth == expectedWidth && stats.shadowHeight == expectedHeight"),
              std::string::npos);
    EXPECT_NE(source.find("!stats.shadowTemporalAccumulated"), std::string::npos);
    EXPECT_NE(source.find(
                  "stats.shadowHistoryReset &&\n"
                  "                           !stats.shadowHistoryAvailable &&\n"
                  "                           !stats.shadowDepthHistoryAvailable && !stats.shadowNormalHistoryAvailable &&\n"
                  "                           !stats.shadowTemporalAccumulated;"),
              std::string::npos);
    EXPECT_NE(source.find(
                  "stats.shadowHistoryResolutionChanged && !stats.shadowHistoryConfigChanged &&\n"
                  "                           !stats.shadowHistoryAvailable &&\n"
                  "                           !stats.shadowDepthHistoryAvailable && !stats.shadowNormalHistoryAvailable &&\n"
                  "                           !stats.shadowTemporalAccumulated && sizeMatches;"),
              std::string::npos);
    EXPECT_NE(source.find("stats.reflectionRequested && stats.reflectionSupported && stats.reflectionRecorded"),
              std::string::npos);
    EXPECT_NE(source.find("stats.reflectionHistoryAvailable &&"), std::string::npos);
    EXPECT_NE(source.find("stats.reflectionTemporalAccumulated"), std::string::npos);
    EXPECT_NE(source.find("stats.reflectionHistoryReset &&"), std::string::npos);
    EXPECT_NE(source.find("stats.reflectionHistoryRecreated &&"), std::string::npos);
    EXPECT_NE(source.find("stats.reflectionHistoryResolutionChanged &&"), std::string::npos);
    EXPECT_NE(source.find("stats.reflectionWidth == expectedWidth && stats.reflectionHeight == expectedHeight"),
              std::string::npos);
    EXPECT_NE(source.find("!stats.reflectionTemporalAccumulated"), std::string::npos);
    EXPECT_NE(source.find("stats.reflectionCompositeRequested &&"), std::string::npos);
    EXPECT_NE(source.find("stats.reflectionCompositeRecorded &&"), std::string::npos);
    EXPECT_NE(source.find("!stats.denoiseFallbackToRaw"), std::string::npos);
    EXPECT_NE(source.find("ModelViewer smoke ray-traced shadow ready"), std::string::npos);
    EXPECT_NE(source.find("ModelViewer smoke ray-traced shadow history ready"), std::string::npos);
    EXPECT_NE(source.find("ModelViewer smoke ray-traced shadow history reset ready"), std::string::npos);
    EXPECT_NE(source.find("ModelViewer smoke ray-traced shadow history resize ready"), std::string::npos);
    EXPECT_NE(source.find("ModelViewer smoke requested native resize on frame"),
              std::string::npos);
    EXPECT_NE(source.find("ModelViewer smoke observed native framebuffer resize on frame"),
              std::string::npos);
    EXPECT_NE(source.find("ModelViewer smoke ray-traced reflection ready"), std::string::npos);
    EXPECT_NE(source.find("ModelViewer smoke ray-traced reflection history ready"), std::string::npos);
    EXPECT_NE(source.find("ModelViewer smoke ray-traced reflection history reset ready"), std::string::npos);
    EXPECT_NE(source.find("ModelViewer smoke ray-traced reflection history resize ready"), std::string::npos);

    const fs::path testsCMakePath = FindQualificationTestsCMakePath();
    ASSERT_FALSE(testsCMakePath.empty());
    const std::string testsCMake = ReadTextFile(testsCMakePath);
    EXPECT_NE(testsCMake.find("ModelViewerRayTracedShadowSmoke"), std::string::npos);
    EXPECT_NE(testsCMake.find("ModelViewerRayTracedShadowVisualGoldenValidation"), std::string::npos);
    EXPECT_NE(testsCMake.find("ModelViewerRayTracedReflectionSmoke"), std::string::npos);
    EXPECT_NE(testsCMake.find("ModelViewerRayTracedReflectionVisualGoldenValidation"), std::string::npos);
    EXPECT_NE(testsCMake.find("ModelViewerRayTracingBudgetSmoke"), std::string::npos);
    EXPECT_NE(testsCMake.find("ModelViewerRayTracingGpuBudgetSmoke"), std::string::npos);
    EXPECT_NE(testsCMake.find("ModelViewerRayTracingGpuBudgetRecoverySmoke"), std::string::npos);
    EXPECT_NE(testsCMake.find("--expect-ray-traced-shadow-ready"), std::string::npos);
    EXPECT_NE(testsCMake.find("--expect-ray-traced-shadow-history-ready"), std::string::npos);
    EXPECT_NE(testsCMake.find("--expect-ray-traced-shadow-history-reset-ready"), std::string::npos);
    EXPECT_NE(testsCMake.find("--expect-ray-traced-shadow-history-resize-ready"), std::string::npos);
    EXPECT_NE(testsCMake.find("--rt-reset-history-frame 4"), std::string::npos);
    EXPECT_NE(testsCMake.find("--rt-resize-frame 5"), std::string::npos);
    EXPECT_NE(testsCMake.find("--rt-resize-width ${RVX_MODELVIEWER_RT_RESIZE_WIDTH}"), std::string::npos);
    EXPECT_NE(testsCMake.find("--rt-resize-height ${RVX_MODELVIEWER_RT_RESIZE_HEIGHT}"), std::string::npos);
    EXPECT_NE(testsCMake.find("RTShadow_DX12_192x108.ppm"), std::string::npos);
    EXPECT_NE(testsCMake.find("--screenshot \"${RVX_MODELVIEWER_RT_SHADOW_ACTUAL}\""), std::string::npos);
    EXPECT_NE(testsCMake.find("--expected \"${RVX_MODELVIEWER_RT_SHADOW_GOLDEN}\""), std::string::npos);
    EXPECT_NE(testsCMake.find("--ray-traced-reflections"), std::string::npos);
    EXPECT_NE(testsCMake.find("--expect-ray-traced-reflection-ready"), std::string::npos);
    EXPECT_NE(testsCMake.find("--expect-ray-traced-reflection-history-ready"), std::string::npos);
    EXPECT_NE(testsCMake.find("--expect-ray-traced-reflection-history-reset-ready"), std::string::npos);
    EXPECT_NE(testsCMake.find("--expect-ray-traced-reflection-history-resize-ready"), std::string::npos);
    EXPECT_NE(testsCMake.find("RTReflection_DX12_192x108.ppm"), std::string::npos);
    EXPECT_NE(testsCMake.find("--screenshot \"${RVX_MODELVIEWER_RT_REFLECTION_ACTUAL}\""), std::string::npos);
    EXPECT_NE(testsCMake.find("--expected \"${RVX_MODELVIEWER_RT_REFLECTION_GOLDEN}\""), std::string::npos);
    EXPECT_NE(testsCMake.find("--rt-max-rays 8000"), std::string::npos);
    EXPECT_NE(testsCMake.find("--rt-max-resource-bytes 1"), std::string::npos);
    EXPECT_NE(testsCMake.find("--expect-ray-tracing-budget-applied"), std::string::npos);
    EXPECT_NE(testsCMake.find("--expect-ray-tracing-ray-budget-respected"), std::string::npos);
    EXPECT_NE(testsCMake.find("--expect-ray-tracing-resource-budget-exceeded"), std::string::npos);
    EXPECT_NE(testsCMake.find("--expect-ray-tracing-gpu-timing-ready"), std::string::npos);
    EXPECT_NE(testsCMake.find("--rt-max-reflection-gpu-ms 0.000001"), std::string::npos);
    EXPECT_NE(testsCMake.find("--rt-gpu-adjust-frames 1"), std::string::npos);
    EXPECT_NE(testsCMake.find("--frames 6"), std::string::npos);
    EXPECT_NE(testsCMake.find("--expect-ray-tracing-gpu-budget-applied"), std::string::npos);
    EXPECT_NE(testsCMake.find("--rt-recovery-reflection-gpu-ms 1000.0"), std::string::npos);
    EXPECT_NE(testsCMake.find("--expect-ray-tracing-gpu-budget-recovered"), std::string::npos);
    EXPECT_NE(testsCMake.find("--frames 6"), std::string::npos);
    EXPECT_NE(testsCMake.find("--frames 8"), std::string::npos);

    const fs::path renderRoot = FindShaderDirectory().parent_path();
    const std::string renderSubsystem = ReadTextFile(renderRoot / "Private" / "RenderSubsystem.cpp");
    EXPECT_NE(renderSubsystem.find("if (!m_context->WaitForSurfaceGeneration())"),
              std::string::npos);
    EXPECT_NE(renderSubsystem.find("m_sceneRenderer->PrepareForSwapChainResize();"),
              std::string::npos);
    EXPECT_EQ(renderSubsystem.find("m_legacyBridge"), std::string::npos);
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

TEST_F(PipelineCacheValidationFixture, MaskedObjectVelocityAlphaTestContracts)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const fs::path renderRoot = FindShaderDirectory().parent_path();
    const std::string pipelineHeader = ReadTextFile(renderRoot / "Include" / "Render" / "PipelineCache.h");
    const std::string pipelineSource = ReadTextFile(renderRoot / "Private" / "PipelineCache.cpp");
    const std::string passHeader =
        ReadTextFile(renderRoot / "Include" / "Render" / "Passes" / "ObjectVelocityPass.h");
    const std::string recordContextHeader =
        ReadTextFile(renderRoot / "Include" / "Render" / "Passes" / "RenderPassRecordContext.h");
    const std::string materialHeader =
        ReadTextFile(renderRoot / "Include" / "Render" / "Material" / "MaterialSystem.h");
    const std::string passSource =
        ReadTextFile(renderRoot / "Private" / "Passes" / "ObjectVelocityPass.cpp");
    const std::string compositionSource =
        ReadTextFile(renderRoot / "Private" / "Features" / "DefaultRenderPassBundle.cpp");
    const std::string shaderSource = ReadTextFile(FindShaderDirectory() / "ObjectVelocity.hlsl");
    const std::string surfaceMaterialSource = ReadTextFile(
        FindShaderDirectory() / "Include" / "SurfaceMaterial.hlsli");

    EXPECT_NE(pipelineHeader.find("GetMaskedObjectVelocityPipeline()"), std::string::npos);
    EXPECT_NE(pipelineHeader.find("GetMaskedObjectVelocityPipeline(RHIFormat outputFormat)"), std::string::npos);
    EXPECT_NE(pipelineHeader.find("GetOrCreateMaskedObjectVelocityPipeline"), std::string::npos);
    EXPECT_NE(pipelineHeader.find("BuildMaskedObjectVelocityPipelineDesc"), std::string::npos);
    EXPECT_NE(pipelineHeader.find("m_maskedObjectVelocityVertexShader"), std::string::npos);
    EXPECT_NE(pipelineHeader.find("m_rigidMaskedObjectVelocityVertexShader"), std::string::npos);
    EXPECT_NE(pipelineHeader.find("m_maskedObjectVelocityPixelShader"), std::string::npos);
    EXPECT_NE(pipelineHeader.find("m_maskedObjectVelocityPipeline"), std::string::npos);
    EXPECT_NE(pipelineHeader.find("m_rigidMaskedObjectVelocityPipeline"), std::string::npos);

    EXPECT_NE(pipelineSource.find("maskedObjectVelocityVsDesc.entryPoint = \"VSMainMasked\""), std::string::npos);
    EXPECT_NE(pipelineSource.find(
                  "rigidMaskedObjectVelocityVsDesc.entryPoint = \"VSMainMaskedRigid\""),
              std::string::npos);
    EXPECT_NE(pipelineSource.find("maskedObjectVelocityPsDesc.entryPoint = \"PSMainMasked\""), std::string::npos);
    EXPECT_NE(pipelineSource.find("GetMaskedObjectVelocityPipeline(RHIFormat outputFormat)"), std::string::npos);
    EXPECT_NE(pipelineSource.find("GetOrCreateMaskedObjectVelocityPipeline"), std::string::npos);
    EXPECT_NE(pipelineSource.find("BuildMaskedObjectVelocityPipelineDesc"), std::string::npos);
    const auto rasterSource = ReadTextFile(renderRoot / "Private" / "Pipelines" / "RasterPipelines.cpp");
    EXPECT_NE(rasterSource.find("pipelineDesc.debugName = \"MaskedObjectVelocityPipeline\""), std::string::npos);
    EXPECT_NE(rasterSource.find("pipelineDesc.inputLayout.AddElementAtLocation("),
              std::string::npos);

    EXPECT_NE(passHeader.find("MaterialSystem* materialSystem"), std::string::npos);
    EXPECT_NE(passHeader.find("RenderPassRecordContext"), std::string::npos);
    EXPECT_EQ(passHeader.find("SetRenderScene"), std::string::npos);
    EXPECT_NE(recordContextHeader.find("struct ObjectVelocityPassStats"), std::string::npos);
    EXPECT_NE(recordContextHeader.find("maskedDrawItemCount"), std::string::npos);
    EXPECT_NE(recordContextHeader.find("maskedDrawCount"), std::string::npos);
    EXPECT_NE(recordContextHeader.find("skippedMissingUVCount"), std::string::npos);
    EXPECT_NE(recordContextHeader.find("skippedMaterialBindingCount"), std::string::npos);
    EXPECT_NE(materialHeader.find("std::vector<RHITextureRef> textures"), std::string::npos);

    EXPECT_NE(passSource.find("GetMaskedObjectVelocityPipeline("), std::string::npos);
    EXPECT_NE(passSource.find("DefaultLitDirectVertexInputMode::Skinned"), std::string::npos);
    EXPECT_NE(passSource.find("DefaultLitDirectVertexInputMode::Rigid"), std::string::npos);
    EXPECT_NE(passSource.find("CreateMaterialBindingSnapshot"), std::string::npos);
    EXPECT_NE(passSource.find("ObjectVelocityPassStats& stats = data.results->objectVelocityStats"),
              std::string::npos);
    EXPECT_NE(passSource.find("++stats.skippedMissingUVCount"), std::string::npos);
    EXPECT_NE(passSource.find("++stats.skippedMaterialBindingCount"), std::string::npos);
    EXPECT_NE(passSource.find("builder.ReadWrite"), std::string::npos);
    EXPECT_NE(passSource.find("RHIResourceState::DepthRead"), std::string::npos);
    EXPECT_NE(passSource.find("std::shared_ptr<const MaterialBindingSnapshot> material;"),
              std::string::npos);
    EXPECT_NE(passSource.find("RetainResource(builder, draw.material->descriptorSet.Get())"),
              std::string::npos);
    EXPECT_NE(passSource.find("RetainResource(builder, draw.material->parameterTable.Get())"),
              std::string::npos);
    EXPECT_NE(passSource.find("const RHITextureRef& texture : draw.material->textures"),
              std::string::npos);
    EXPECT_NE(passSource.find("context.GetTextureView(data.velocityViewHandle)"), std::string::npos);
    EXPECT_NE(passSource.find("context.GetTextureView(data.depthViewHandle)"), std::string::npos);
    EXPECT_NE(passSource.find("draw.buffers.uvBuffer"), std::string::npos);
    EXPECT_NE(passSource.find("++stats.maskedDrawCount"), std::string::npos);
    EXPECT_NE(passSource.find("data.results->identity != data.identity"), std::string::npos);

    const size_t objectVelocityPassConstruction =
        compositionSource.find("auto objectVelocityPass = std::make_unique<ObjectVelocityPass>();");
    const size_t objectVelocitySetResources =
        compositionSource.find("objectVelocityPass->SetResources(", objectVelocityPassConstruction);
    const size_t objectVelocityMaterialSystem =
        compositionSource.find("dependencies.materialSystem);", objectVelocitySetResources);
    const size_t objectVelocityRegistry =
        compositionSource.find("objectVelocityPass->SetResourceRegistry(dependencies.resourceRegistry);",
                               objectVelocityMaterialSystem);
    const size_t objectVelocityRegistration =
        compositionSource.find(
            "bundle->AddPass(std::move(objectVelocityPass), dependencies.device);",
            objectVelocityRegistry);
    ASSERT_NE(objectVelocityPassConstruction, std::string::npos);
    ASSERT_NE(objectVelocitySetResources, std::string::npos);
    ASSERT_NE(objectVelocityMaterialSystem, std::string::npos);
    ASSERT_NE(objectVelocityRegistry, std::string::npos);
    ASSERT_NE(objectVelocityRegistration, std::string::npos);
    EXPECT_LT(objectVelocityPassConstruction, objectVelocitySetResources);
    EXPECT_LT(objectVelocitySetResources, objectVelocityMaterialSystem);
    EXPECT_LT(objectVelocityMaterialSystem, objectVelocityRegistry);
    EXPECT_LT(objectVelocityRegistry, objectVelocityRegistration);
    EXPECT_EQ(compositionSource.find("objectVelocityPass->SetRenderScene"), std::string::npos);

    EXPECT_NE(shaderSource.find("struct VSMaskedInput"), std::string::npos);
    EXPECT_NE(shaderSource.find("VSMaskedOutput VSMainMasked(VSMaskedInput input)"), std::string::npos);
    EXPECT_NE(shaderSource.find("struct VSMaskedRigidInput"), std::string::npos);
    EXPECT_NE(shaderSource.find(
                  "VSMaskedOutput VSMainMaskedRigid(VSMaskedRigidInput input)"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("bool isFrontFace : SV_IsFrontFace"), std::string::npos);
    EXPECT_NE(shaderSource.find("Texture2D BaseColorTexture : register(t1, space2);"), std::string::npos);
    EXPECT_NE(shaderSource.find(
                  "SamplerState MaterialSampler : RVX_MATERIAL_BASE_COLOR_SAMPLER_REGISTER;"),
              std::string::npos);
    EXPECT_NE(surfaceMaterialSource.find(
                  "#define RVX_MATERIAL_BASE_COLOR_SAMPLER_REGISTER register(s14, space2)"),
              std::string::npos);
    EXPECT_NE(shaderSource.find("RVXResolveMaterialUV("), std::string::npos);
    EXPECT_NE(shaderSource.find("RVXResolveBaseColorAlpha("), std::string::npos);
    EXPECT_NE(shaderSource.find("RVXApplyAlphaMask("), std::string::npos);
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

    // Main-view and directional depth keep their configured reverse-Z
    // convention. The local atlas is an intentionally separate producer /
    // clear / receiver ABI and must remain forward-Z.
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
    EXPECT_EQ(RVX::RHICompareOp::GreaterEqual,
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

TEST_F(PipelineCacheValidationFixture, VulkanRasterizerEnablesDepthBiasForSlopeAndClamp)
{
    const fs::path shaderDir = FindShaderDirectory();
    if (shaderDir.empty())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const fs::path vulkanPipelinePath = RepositoryRootFromShaderDirectory(shaderDir) /
                                        "Source" / "Runtime" / "RHI_Vulkan" / "Private" /
                                        "VulkanPipeline.cpp";
    const std::string source = ReadTextFile(vulkanPipelinePath);
    ASSERT_FALSE(source.empty());
    EXPECT_NE(source.find("desc.rasterizerState.depthBias != 0.0f"), std::string::npos);
    EXPECT_NE(source.find("desc.rasterizerState.slopeScaledDepthBias != 0.0f"), std::string::npos);
    EXPECT_NE(source.find("desc.rasterizerState.depthBiasClamp != 0.0f"), std::string::npos);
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
       SurfaceRasterShadersShareUVAlphaAndFrontFaceContract)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const fs::path shaderDir = FindShaderDirectory();
    const std::string shared = ReadTextFile(
        shaderDir / "Include" / "SurfaceMaterial.hlsli");
    const std::array shaderNames = {
        "DefaultLit.hlsl", "DepthOnly.hlsl", "ObjectVelocity.hlsl"};
    EXPECT_NE(shared.find("RVXResolveMaterialUV"), std::string::npos);
    EXPECT_NE(shared.find("RVXResolveBaseColorAlpha"), std::string::npos);
    EXPECT_NE(shared.find("RVXApplyAlphaMask"), std::string::npos);
    EXPECT_NE(shared.find("RVXResolveFrontFaceBasis"), std::string::npos);
    EXPECT_NE(shared.find("RVXResolveTransformHandedness"),
              std::string::npos);
    EXPECT_NE(shared.find("RVXSampleNormalMap"), std::string::npos);
    EXPECT_NE(shared.find("ddx(transformedNormalUV)"), std::string::npos);
    EXPECT_NE(shared.find("ddy(transformedNormalUV)"), std::string::npos);
    EXPECT_NE(shared.find("const float determinantSign ="),
              std::string::npos);
    EXPECT_NE(shared.find("const float3 rawTangent = determinantSign *"),
              std::string::npos);
    EXPECT_NE(shared.find("float2 uv1"), std::string::npos);
    for (const char* shaderName : shaderNames)
    {
        const std::string shader = ReadTextFile(shaderDir / shaderName);
        EXPECT_NE(shader.find("Include/SurfaceMaterial.hlsli"),
                  std::string::npos)
            << shaderName;
        EXPECT_NE(shader.find("SV_IsFrontFace"), std::string::npos)
            << shaderName;
        EXPECT_NE(shader.find("RVXResolveMaterialUV"), std::string::npos)
            << shaderName;
        EXPECT_NE(shader.find("RVXApplyAlphaMask"), std::string::npos)
            << shaderName;
        EXPECT_NE(shader.find("TEXCOORD1"), std::string::npos)
            << shaderName;
    }
    const std::string defaultLit = ReadTextFile(shaderDir / "DefaultLit.hlsl");
    EXPECT_NE(defaultLit.find("surface.normal = RVXSampleNormalMap("),
              std::string::npos);
    EXPECT_NE(defaultLit.find("RVXSampleNormalMap("), std::string::npos);
    EXPECT_NE(defaultLit.find(
                  "input.Tangent.w * RVXResolveTransformHandedness"),
              std::string::npos);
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
       TypedRasterShadowOutputIsPublishedDuringSetupBeforeOpaqueRegistration)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const fs::path renderRoot = FindShaderDirectory().parent_path();
    const std::string contextHeader = ReadTextFile(
        renderRoot / "Include" / "Render" / "Passes" /
        "RenderPassRecordContext.h");
    const std::string shadowHeader = ReadTextFile(
        renderRoot / "Include" / "Render" / "Passes" / "ShadowPass.h");
    const std::string shadowSource = ReadTextFile(
        renderRoot / "Private" / "Passes" / "ShadowPass.cpp");
    const std::string rendererSource = ReadTextFile(
        renderRoot / "Private" / "Renderer" / "SceneRenderer.cpp");
    const std::string compositionSource = ReadTextFile(
        renderRoot / "Private" / "Features" / "DefaultRenderPassBundle.cpp");
    const std::string legacyForwardAdapterSource = ReadTextFile(
        renderRoot / "Private" / "Features" / "LegacyForwardFeatureAdapter.cpp");

    EXPECT_NE(contextHeader.find("struct DirectionalShadowRecordOutput"),
              std::string::npos);
    EXPECT_EQ(contextHeader.find("OpaqueDirectionalShadowRecordInputs"),
              std::string::npos);
    EXPECT_NE(contextHeader.find(
                  "DirectionalShadowRecordOutput directionalShadowOutput{};"),
              std::string::npos);
    EXPECT_NE(contextHeader.find("ShadowPassStats shadowStats{};"),
              std::string::npos);
    EXPECT_NE(shadowHeader.find(
                  "int32_t GetPriority() const override { return 200; }"),
              std::string::npos);

    const size_t setEnabled = shadowSource.find(
        "data->recorder->SetEnabled(requestedEnabled);");
    const size_t primaryLight = shadowSource.find(
        "const PrimaryDirectionalLightRecordInput primaryLight = execution.frameSnapshot");
    const size_t eligibleGate = shadowSource.find(
        "if (results != nullptr && !primaryLight.IsShadowEligible() &&");
    const size_t localShadowWorkDefinition = shadowSource.find(
        "const bool localShadowWorkRequested = localShadowRequested &&");
    const size_t localShadowGate = shadowSource.find(
        "!localShadowWorkRequested)", eligibleGate);
    const size_t setup = shadowSource.find(
        "data->recorder->Setup(");
    const size_t publishOutput = shadowSource.find(
        "MakeDirectionalShadowRecordOutput(", setup);
    ASSERT_NE(setEnabled, std::string::npos);
    ASSERT_NE(primaryLight, std::string::npos);
    ASSERT_NE(eligibleGate, std::string::npos);
    ASSERT_NE(localShadowWorkDefinition, std::string::npos);
    ASSERT_NE(localShadowGate, std::string::npos);
    ASSERT_NE(setup, std::string::npos);
    ASSERT_NE(publishOutput, std::string::npos);
    EXPECT_LT(primaryLight, setEnabled);
    EXPECT_LT(setEnabled, setup);
    EXPECT_LT(localShadowWorkDefinition, eligibleGate);
    EXPECT_LT(eligibleGate, setup);
    EXPECT_LT(localShadowGate, setup);
    EXPECT_LT(setup, publishOutput);
    EXPECT_EQ(shadowSource.find("SetDirectional" "Light("), std::string::npos);

    EXPECT_NE(rendererSource.find(
                  "passRecordContext.results->directionalShadowOutput.identity ="),
              std::string::npos);
    EXPECT_EQ(rendererSource.find("passRecordContext.directionalShadow ="),
              std::string::npos);
    EXPECT_NE(rendererSource.find(
                  "FindCompositionPass<ShadowPass>()->PublishRecordResults("),
              std::string::npos);
    EXPECT_EQ(rendererSource.find("FindCompositionPass<ShadowPass>()->GetShadowMapTextureHandle"),
              std::string::npos);
    EXPECT_EQ(rendererSource.find("FindCompositionPass<ShadowPass>()->GetCascades"),
              std::string::npos);

    const size_t shadowPassConstruction =
        compositionSource.find("auto shadowPass = std::make_unique<ShadowPass>();");
    const size_t shadowPassRegistration =
        compositionSource.find(
            "bundle->AddPass(std::move(shadowPass), dependencies.device);",
            shadowPassConstruction);
    const size_t opaquePassConstruction =
        compositionSource.find("auto opaquePass = std::make_unique<OpaquePass>();");
    const size_t opaquePassRegistration =
        compositionSource.find(
            "bundle->AddPass(std::move(opaquePass), dependencies.device);",
            opaquePassConstruction);
    ASSERT_NE(shadowPassConstruction, std::string::npos);
    ASSERT_NE(shadowPassRegistration, std::string::npos);
    ASSERT_NE(opaquePassConstruction, std::string::npos);
    ASSERT_NE(opaquePassRegistration, std::string::npos);
    EXPECT_LT(shadowPassConstruction, shadowPassRegistration);
    EXPECT_LT(shadowPassRegistration, opaquePassConstruction);
    EXPECT_LT(opaquePassConstruction, opaquePassRegistration);

    const size_t opaquePassGate = legacyForwardAdapterSource.find(
        "pass->GetPriority() >= firstLightingConsumerPriority");
    const size_t directionalShadowPropagation = legacyForwardAdapterSource.find(
        "opaqueContext.directionalShadow =\n"
        "        opaqueContext.results->directionalShadowOutput;",
        opaquePassGate);
    const size_t directionalShadowIdentityGate = legacyForwardAdapterSource.find(
        "if (opaqueContext.directionalShadow.identity != opaqueContext.identity)",
        directionalShadowPropagation);
    const size_t directionalShadowReset = legacyForwardAdapterSource.find(
        "opaqueContext.directionalShadow = {};",
        directionalShadowIdentityGate);
    ASSERT_NE(opaquePassGate, std::string::npos);
    ASSERT_NE(directionalShadowPropagation, std::string::npos);
    ASSERT_NE(directionalShadowIdentityGate, std::string::npos);
    ASSERT_NE(directionalShadowReset, std::string::npos);
    EXPECT_LT(opaquePassGate, directionalShadowPropagation);
    EXPECT_LT(directionalShadowPropagation, directionalShadowIdentityGate);
    EXPECT_LT(directionalShadowIdentityGate, directionalShadowReset);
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

TEST_F(PipelineCacheValidationFixture,
       DeferredLightingShaderContractPreservesTheInitializedViewBackground)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const std::string source = ReadTextFile(
        FindShaderDirectory() / "DeferredLighting.hlsl");
    const std::string defaultLit = ReadTextFile(
        FindShaderDirectory() / "DefaultLit.hlsl");
    const std::string shadowHeader = ReadTextFile(
        FindShaderDirectory() / "Include" / "DirectionalShadow.hlsli");
    const std::string outline = ReadTextFile(
        FindShaderDirectory() / "PostProcess" / "ScreenSpaceOutline.hlsl");
    const std::string outlineVerifier = ReadTextFile(
        FindShaderDirectory() / "PostProcess" /
        "ScreenSpaceOutlineVerifier.hlsl");
    EXPECT_NE(outline.find("register(s7, space0)"), std::string::npos);
    EXPECT_EQ(outline.find("register(s6, space0)"), std::string::npos);
    EXPECT_NE(source.find("#include \"Include/DirectionalShadow.hlsli\""),
              std::string::npos);
    EXPECT_NE(defaultLit.find("#include \"Include/DirectionalShadow.hlsli\""),
              std::string::npos);
    EXPECT_NE(std::string::npos, source.find("[numthreads(8, 8, 1)]"));
    EXPECT_NE(std::string::npos,
              source.find("[[vk::image_format(\"rgba16f\")]]"));
    EXPECT_NE(std::string::npos,
              source.find("RWTexture2D<float4> HDRSceneColor"));
    EXPECT_NE(std::string::npos, source.find("bool IsBackgroundDepth"));
    EXPECT_NE(std::string::npos,
              source.find("deviceDepth <= DepthBackgroundValue + DepthBackgroundEpsilon"));
    EXPECT_NE(std::string::npos,
              source.find("deviceDepth >= DepthBackgroundValue - DepthBackgroundEpsilon"));
    const size_t backgroundBranch =
        source.find("if (IsBackgroundDepth(deviceDepth))");
    const size_t materialLookup = source.find(
        "const uint materialTableIndex", backgroundBranch);
    ASSERT_NE(std::string::npos, backgroundBranch);
    ASSERT_NE(std::string::npos, materialLookup);
    const std::string backgroundBlock = source.substr(
        backgroundBranch, materialLookup - backgroundBranch);
    EXPECT_EQ(std::string::npos,
              backgroundBlock.find("HDRSceneColor[pixel]"));
    EXPECT_NE(std::string::npos,
              backgroundBlock.find("BaseIndirectSpecular[pixel] = 0.0f"));
    EXPECT_NE(std::string::npos,
              source.find("StructuredBuffer<MaterialParameterData> MaterialClassificationTable"));
    EXPECT_NE(std::string::npos,
              source.find(": register(t7, space0)"));
    EXPECT_NE(std::string::npos,
              source.find("MaterialClassificationTable[materialTableIndex]"));
    EXPECT_NE(std::string::npos,
              source.find("material.MaterialTableIndex != materialTableIndex"));
    EXPECT_NE(std::string::npos,
              outline.find("material.MaterialTableIndex == materialId"));
    EXPECT_NE(std::string::npos,
              outlineVerifier.find(
                  "material.MaterialTableIndex == materialId"));
    EXPECT_NE(std::string::npos,
              source.find("StructuredBuffer<RVXExposureState> ExposureStateBuffer"));
    EXPECT_NE(std::string::npos,
              source.find(": register(t21, space0)"));
    EXPECT_NE(std::string::npos,
              source.find("RVXExposureProducerScale(exposureState)"));
    EXPECT_NE(std::string::npos,
              source.find("RWTexture2D<float4> BaseIndirectSpecular : register(u24, space0)"));
    EXPECT_NE(std::string::npos,
              source.find("RWTexture2D<float4> SpecularResponse : register(u25, space0)"));
    EXPECT_NE(std::string::npos,
              source.find("RWTexture2D<float4> ReflectionGuide : register(u26, space0)"));
    EXPECT_NE(std::string::npos,
              source.find("ReflectionGuide[pixel] = float4(0.5, 0.5, 1.0, 0.0)"));
    EXPECT_NE(std::string::npos,
              source.find(
                  "(directional + local + ambient.total + emissive * clearcoatTransmission) *"));
    EXPECT_NE(std::string::npos,
              source.find("ambient.specular.selectedBaseline * preExposure"));
    EXPECT_NE(std::string::npos,
              source.find("ambient.specular.selectedResponse"));
    EXPECT_NE(std::string::npos,
              defaultLit.find(
                  "input.ReceivesShadowValue > 0.5f ? 1.0f : 0.0f"));
    EXPECT_NE(std::string::npos,
              source.find("const bool receivesShadow = emissiveReceiver.a > 0.5f"));
    EXPECT_NE(std::string::npos,
              source.find("const float shadow = receivesShadow"));
    EXPECT_NE(std::string::npos,
              source.find("? SampleDirectionalShadow(worldPos, normal)"));
    EXPECT_NE(std::string::npos,
              shadowHeader.find("RVX_DIRECTIONAL_SHADOW_POISSON_TAP_COUNT = 16"));
    EXPECT_NE(std::string::npos,
              shadowHeader.find("float SampleDirectionalShadowPCF("));
    EXPECT_NE(std::string::npos,
              shadowHeader.find("DirectionalShadowParams.w"));
    EXPECT_NE(std::string::npos,
              shadowHeader.find("DirectionalShadowCascadeFadeDistances[cascadeIndex]"));
    EXPECT_NE(std::string::npos,
              shadowHeader.find("float CompareDirectionalShadowDepth("));
    EXPECT_NE(std::string::npos,
              shadowHeader.find("float SampleDirectionalShadowCascade("));

    EXPECT_NE(std::string::npos,
              defaultLit.find(
                  "output.materialTableIndex = surface.material.MaterialTableIndex;"));
    EXPECT_NE(std::string::npos,
              defaultLit.find("RVXExposureProducerScale(exposureState)"));
    EXPECT_NE(std::string::npos,
              defaultLit.find("(baseColor.rgb + emissive) * preExposure"));
    EXPECT_NE(std::string::npos,
              defaultLit.find(
                  "Texture3D<float4> FroxelVolumetricLightingTexture : register(t18, space0)"));
    EXPECT_TRUE(SourceContainsInOrder(defaultLit, {
        "float3 RVXApplyVolumetricSurfaceExtinction(",
        "const float viewDepth = dot(worldPosition - CameraPosition,",
        "CameraForwardAndShadowCascadeCount.xyz);",
        "RVXFroxelLogSlice(viewDepth, FroxelDepthRange.xy, froxelDepth)",
        "float3(screenUV, slice)",
        "return surfaceRadiance * saturate(integrated.a);",
        "RVXApplyVolumetricSurfaceExtinction(\n"
        "            input.Position, input.WorldPos, finalColor * preExposure)",
    }));
    EXPECT_EQ(std::string::npos,
              defaultLit.find("? 0u\n        : input.MaterialParameterSlot"));
}

TEST_F(PipelineCacheValidationFixture,
       ForwardAndDeferredSpecialAdaptersBindTheResolvedHdrAtomically)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const fs::path featureDirectory =
        FindShaderDirectory().parent_path() / "Private" / "Features";
    const std::string forward = ReadTextFile(
        featureDirectory / "LegacyForwardFeatureAdapter.cpp");
    const std::string deferred = ReadTextFile(
        featureDirectory / "DeferredRecipeFeatureAdapter.cpp");
    const auto countOccurrences = [](const std::string& text,
                                     std::string_view token)
    {
        size_t count = 0;
        size_t offset = 0;
        while ((offset = text.find(token, offset)) != std::string::npos)
        {
            ++count;
            offset += token.size();
        }
        return count;
    };

    EXPECT_EQ(1u, countOccurrences(forward, "TryBindFinalHdrSceneColor("));
    EXPECT_EQ(1u, countOccurrences(deferred, "TryBindFinalHdrSceneColor("));
    EXPECT_NE(std::string::npos,
              forward.find("volumetricLighting->resolvedSceneColor"));
    EXPECT_NE(std::string::npos,
              deferred.find("volumetricLighting->resolvedSceneColor"));
}

TEST_F(PipelineCacheValidationFixture,
       DeferredLightingFeatureAdapterImportsOneStrictLightingFramePlan)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const fs::path renderRoot = FindShaderDirectory().parent_path();
    const std::string builder = ReadTextFile(
        renderRoot / "Include" / "Render" / "Features" /
        "RenderFeatureGraphBuilder.h");
    const std::string adapter = ReadTextFile(
        renderRoot / "Private" / "Features" /
        "DeferredRecipeFeatureAdapter.cpp");
    const size_t deferredLightingBegin = adapter.find(
        "void DeferredLightingFeatureAdapter::AddPasses(");
    const size_t deferredLightingEnd = adapter.find(
        "RenderFeatureExecutionReceipt\nDeferredLightingFeatureAdapter::CollectReceipt",
        deferredLightingBegin);
    ASSERT_NE(std::string::npos, deferredLightingBegin);
    ASSERT_NE(std::string::npos, deferredLightingEnd);
    const std::string_view deferredLightingAdapter(
        adapter.data() + deferredLightingBegin,
        deferredLightingEnd - deferredLightingBegin);

    EXPECT_NE(std::string::npos,
              builder.find("RGTextureHandle ImportTexture("));
    EXPECT_NE(std::string::npos,
              builder.find("m_graph->ImportTexture("));
    EXPECT_NE(std::string::npos,
              builder.find("m_graph->ImportBuffer("));
    EXPECT_NE(std::string::npos,
              builder.find("std::move(texture), initialState, metadata"));
    EXPECT_NE(std::string::npos,
              builder.find("std::move(buffer), initialState, metadata"));
    EXPECT_EQ(std::string::npos,
              builder.find("m_graph->ImportTexture(std::move(texture), initialState)"));
    EXPECT_EQ(std::string::npos,
              builder.find("m_graph->ImportBuffer(std::move(buffer), initialState)"));
    EXPECT_NE(std::string::npos,
              adapter.find("inputs.expectedLightingPlanIdentity = lightingPlanIdentity;"));
    EXPECT_NE(std::string::npos,
              adapter.find("inputs.lighting.lightingPlanIdentity = lightingPlanIdentity;"));
    EXPECT_NE(std::string::npos,
              adapter.find("inputs.lighting.frozenLightResources ="));
    EXPECT_NE(std::string::npos,
              adapter.find("inputs.lighting.lightConstants = lightingResources->lightConstants;"));
    EXPECT_NE(std::string::npos,
              adapter.find("inputs.lighting.clusterData = lightingResources->clusterData;"));
    EXPECT_NE(std::string::npos,
              adapter.find("lighting.clusteredLights = inputs.lighting.clusterData;"));
    EXPECT_NE(std::string::npos,
              adapter.find("Deferred lighting could not publish the current LightingFramePlan cluster output"));
    EXPECT_NE(std::string::npos,
              adapter.find("lightingResources->lightingPlanIdentity != lightingPlanIdentity"));
    EXPECT_NE(std::string::npos,
              adapter.find("ResolveDirectionalShadowViewData("));
    EXPECT_NE(std::string::npos,
              adapter.find("csmRequest.inputsReady != directionalShadow.enabled"));
    EXPECT_NE(std::string::npos,
              adapter.find("iblRequest.inputsReady != lightingResources->textureIBLEnabled"));
    EXPECT_EQ(std::string::npos,
              adapter.find("csmRequest.requested != directionalShadow.enabled"));
    EXPECT_EQ(std::string::npos,
              adapter.find("iblRequest.requested != lightingResources->textureIBLEnabled"));
    EXPECT_NE(std::string::npos,
              adapter.find("inputs.lighting.irradiance =\n            lightingResources->environmentIBLIrradiance;"));
    EXPECT_NE(std::string::npos,
              adapter.find("Deferred lighting texture-IBL graph resources are stale or missing"));
    EXPECT_NE(std::string::npos,
              adapter.find("HasCurrentGraphProvenance(\n            lightingResources->clusterData"));
    EXPECT_EQ(std::string::npos,
              deferredLightingAdapter.find("builder.ImportBuffer("));
    EXPECT_EQ(std::string::npos,
              deferredLightingAdapter.find("builder.ImportTexture("));
    EXPECT_EQ(std::string::npos,
              adapter.find("m_pipelineCache->UpdateFrameLightResources"));
    EXPECT_EQ(std::string::npos,
              adapter.find("m_pipelineCache->UpdateEnvironmentIBLFrameResources"));
}

TEST_F(PipelineCacheValidationFixture,
       DeferredForwardSpecialCarriesRefreshedCSMContextIntoTransparentChain)
{
    if (!HasShaderFixtures())
    {
        GTEST_SKIP() << "Source/Runtime/Render/Shaders directory not found";
    }

    const std::string adapter = ReadTextFile(
        FindShaderDirectory().parent_path() / "Private" / "Features" /
        "DeferredRecipeFeatureAdapter.cpp");
    const size_t begin = adapter.find(
        "void DeferredForwardSpecialFeatureAdapter::AddPasses(");
    const size_t end = adapter.find(
        "RenderFeatureExecutionReceipt\nDeferredForwardSpecialFeatureAdapter::CollectReceipt",
        begin);
    ASSERT_NE(std::string::npos, begin);
    ASSERT_NE(std::string::npos, end);
    const std::string_view specialAdapter(
        adapter.data() + begin, end - begin);

    EXPECT_NE(std::string::npos,
              specialAdapter.find("bool postLightingContextValid = false;"));
    EXPECT_NE(std::string::npos,
              specialAdapter.find("const RenderPassRecordContext postLightingContext = MakeOpaqueRecordContext("));
    EXPECT_NE(std::string::npos,
              specialAdapter.find(
                  "reflectionResolvedContext, postLightingContextValid"));
    EXPECT_NE(std::string::npos,
              specialAdapter.find("\"DeferredForwardSpecialOpaque\",\n            postLightingContext"));
    EXPECT_NE(std::string::npos,
               specialAdapter.find("builder,\n            postLightingContext,\n            *m_passBundle"));
    EXPECT_EQ(std::string::npos,
               specialAdapter.find("builder,\n            m_recordContext,\n            *m_passBundle"));
}
