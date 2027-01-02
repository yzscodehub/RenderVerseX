#include "RayTracing/IncidentTrace.h"

#include "Render/RayTracing/SceneGIRequirements.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace
{
    using namespace RVX;
    constexpr uint32 RVX_TABLE_SIZE = RVX_SCENE_GI_TABLE_CAPACITY;
    static_assert(RVX_TABLE_SIZE == 640);

    class TableBuffer final : public RHIBuffer
    {
    public:
        uint64 GetSize() const override { return 64; }
        uint32 GetStride() const override { return 0; }
        RHIBufferUsage GetUsage() const override { return RHIBufferUsage::ShaderResource; }
        RHIMemoryType GetMemoryType() const override { return RHIMemoryType::Default; }
        void* Map() override { ADD_FAILURE() << "Unexpected mesh readback"; return nullptr; }
        void Unmap() override { ADD_FAILURE() << "Unexpected mesh write"; }
    };

    class TableTexture final : public RHITexture
    {
    public:
        uint32 GetWidth() const override { return 4; }
        uint32 GetHeight() const override { return 4; }
        uint32 GetDepth() const override { return 1; }
        uint32 GetMipLevels() const override { return 1; }
        uint32 GetArraySize() const override { return 1; }
        RHIFormat GetFormat() const override { return RHIFormat::RGBA8_UNORM; }
        RHITextureUsage GetUsage() const override { return RHITextureUsage::ShaderResource; }
        RHITextureDimension GetDimension() const override { return RHITextureDimension::Texture2D; }
        RHISampleCount GetSampleCount() const override { return RHISampleCount::Count1; }
    };

    class TableView final : public RHITextureView
    {
    public:
        explicit TableView(RHITextureRef source) : RHITextureView(std::move(source)) {}
        RHIFormat GetFormat() const override { return GetTexture()->GetFormat(); }
        const RHISubresourceRange& GetSubresourceRange() const override { return m_range; }

    private:
        RHISubresourceRange m_range = RHISubresourceRange::All();
    };

    class TableLayout final : public RHIDescriptorSetLayout
    {
    public:
        explicit TableLayout(const RHIDescriptorSetLayoutDesc& desc) : m_entries(desc.entries) {}
        const std::vector<RHIBindingLayoutEntry>& GetEntries() const override { return m_entries; }

    private:
        std::vector<RHIBindingLayoutEntry> m_entries;
    };

    // Observe live descriptor sets without taking a reference to them or their inputs.
    class TableSet final : public RHIDescriptorSet
    {
    public:
        TableSet(const RHIDescriptorSetDesc& desc, std::vector<TableSet*>& live)
            : RHIDescriptorSet(desc), m_live(live)
        {
            m_live.push_back(this);
        }
        ~TableSet() override { std::erase(m_live, this); }

    private:
        std::vector<TableSet*>& m_live;
    };

    class TableDevice final : public IRHIDevice
    {
    public:
        TableDevice()
        {
            caps.backendType = RHIBackendType::DX12;
            caps.supportsRaytracing = caps.supportsRaytracingPipeline = true;
            caps.supportsDescriptorSets = true;
            caps.maxDescriptorSets = 3;
            caps.dx12.resourceBindingTier = 2;
            caps.dx12.maxResourceDescriptors = 3215;
            caps.dx12.maxSamplers = 1;
            caps.dx12.maxUnorderedAccessViews = 2;
            caps.dx12.maxUniformBuffers = 2;
        }

        const RHICapabilities& GetCapabilities() const override { return caps; }
        RHIBackendType GetBackendType() const override { return RHIBackendType::DX12; }
        RHIDescriptorSetRef CreateDescriptorSet(const RHIDescriptorSetDesc& desc) override
        {
            ++attempts;
            if (desc.layout == rejectLayout)
                return {};
            return MakeRef<TableSet>(desc, live);
        }

        RHICapabilities caps;
        uint32 attempts = 0;
        RHIDescriptorSetLayout* rejectLayout = nullptr;
        std::vector<TableSet*> live;

        RHIBufferRef CreateBuffer(const RHIBufferDesc&) override { return {}; }
        RHITextureRef CreateTexture(const RHITextureDesc&) override { return {}; }
        RHITextureViewRef CreateTextureView(RHITexture*, const RHITextureViewDesc&) override { return {}; }
        RHISamplerRef CreateSampler(const RHISamplerDesc&) override { return {}; }
        RHIShaderRef CreateShader(const RHIShaderDesc&) override { return {}; }
        RHIHeapRef CreateHeap(const RHIHeapDesc&) override { return {}; }
        RHITextureRef CreatePlacedTexture(RHIHeap*, uint64, const RHITextureDesc&) override { return {}; }
        RHIBufferRef CreatePlacedBuffer(RHIHeap*, uint64, const RHIBufferDesc&) override { return {}; }
        MemoryRequirements GetTextureMemoryRequirements(const RHITextureDesc&) override { return {}; }
        MemoryRequirements GetBufferMemoryRequirements(const RHIBufferDesc&) override { return {}; }
        RHIDescriptorSetLayoutRef CreateDescriptorSetLayout(const RHIDescriptorSetLayoutDesc&) override { return {}; }
        RHIPipelineLayoutRef CreatePipelineLayout(const RHIPipelineLayoutDesc&) override { return {}; }
        RHIPipelineRef CreateGraphicsPipeline(const RHIGraphicsPipelineDesc&) override { return {}; }
        RHIPipelineRef CreateComputePipeline(const RHIComputePipelineDesc&) override { return {}; }
        RHIQueryPoolRef CreateQueryPool(const RHIQueryPoolDesc&) override { return {}; }
        RHICommandContextRef CreateCommandContext(RHICommandQueueType) override { return {}; }
        uint64 SubmitCommandContext(RHICommandContext*, RHIFence*) override { return 0; }
        uint64 SubmitCommandContexts(std::span<RHICommandContext* const>, RHIFence*) override { return 0; }
        RHISwapChainRef CreateSwapChain(const RHISwapChainDesc&) override { return {}; }
        RHIFenceRef CreateFence(uint64) override { return {}; }
        void WaitForFence(RHIFence*, uint64) override {}
        void WaitIdle() override { ADD_FAILURE() << "Table preparation must not wait"; }
        void BeginFrame() override {}
        void EndFrame() override {}
        uint32 GetCurrentFrameIndex() const override { return 0; }
        RHIStagingBufferRef CreateStagingBuffer(const RHIStagingBufferDesc&) override { return {}; }
        RHIRingBufferRef CreateRingBuffer(const RHIRingBufferDesc&) override { return {}; }
        RHIMemoryStats GetMemoryStats() const override { return {}; }
        void BeginResourceGroup(const char*) override {}
        void EndResourceGroup() override {}
    };

    class SceneGITableValidation : public testing::Test
    {
    protected:
        void SetUp() override
        {
            scene.sceneTransport = true;
            scene.textures = {MakeRef<TableView>(MakeRef<TableTexture>()),
                              MakeRef<TableView>(MakeRef<TableTexture>())};
            scene.meshBuffers[0] = {MakeRef<TableBuffer>(), MakeRef<TableBuffer>()};
            scene.meshBuffers[1] = {MakeRef<TableBuffer>()};
            scene.meshBuffers[2] = {MakeRef<TableBuffer>()};
            // Set 0 is created at dispatch. This test exercises the physical
            // identity of that layout and complete RHI validation of sets 1/2.
            deps.setLayouts[0] = MakeRef<TableLayout>(RHIDescriptorSetLayoutDesc{});
            RHIDescriptorSetLayoutDesc textures;
            textures.AddBinding(0, RHIBindingType::SampledTexture, RHIShaderStage::AllRayTracing, RVX_TABLE_SIZE);
            deps.setLayouts[1] = MakeRef<TableLayout>(textures);
            RHIDescriptorSetLayoutDesc mesh;
            for (uint32 i = 0; i < 4; ++i)
                mesh.AddBinding(i * RVX_TABLE_SIZE, RHIBindingType::ShaderResourceBuffer,
                                RHIShaderStage::AllRayTracing, RVX_TABLE_SIZE);
            deps.setLayouts[2] = MakeRef<TableLayout>(mesh);
            ReplacePipelineLayout();
        }

        void ReplacePipelineLayout()
        {
            RHIPipelineLayoutDesc desc;
            for (const auto& layout : deps.setLayouts)
                desc.setLayouts.push_back(layout.Get());
            deps.layout = MakeRef<RHIPipelineLayout>(desc);
        }

        bool Prepare(uint64 revision = 1)
        {
            return PrepareSceneGITables(device, scene, deps, revision, cache, reused, error);
        }

        void ExpectReplacement(uint64 revision = 1)
        {
            const auto previous = cache;
            const auto attempts = device.attempts;
            ASSERT_TRUE(Prepare(revision)) << error;
            EXPECT_FALSE(reused);
            EXPECT_NE(cache.Get(), previous.Get());
            EXPECT_EQ(cache, scene.sceneTables);
            EXPECT_EQ(device.attempts, attempts + 2);
        }

        TableDevice device;
        TableDevice other;
        RayTracingPipelineDependencies deps;
        IncidentScene scene;
        Ref<SceneGIStaticTables> cache;
        bool reused = false;
        std::string error;
    };

    TEST_F(SceneGITableValidation, ReusesOnlyExactOrderedViewsAndMeshOwners)
    {
        ExpectReplacement();
        ASSERT_EQ(device.live.size(), 2u);
        const auto* first = device.live.front();
        const auto* second = device.live.back();
        ASSERT_TRUE(first->IsReadyForBinding(deps.setLayouts[1].Get()));
        ASSERT_TRUE(second->IsReadyForBinding(deps.setLayouts[2].Get()));
        const auto& textures = first->GetDescriptorSnapshot();
        const auto& buffers = second->GetDescriptorSnapshot();
        ASSERT_EQ(textures.size(), 640u);
        ASSERT_EQ(buffers.size(), 2560u);
        EXPECT_EQ(textures[1].textureView, scene.textures[1].Get());
        EXPECT_EQ(textures.back().textureView, scene.textures.front().Get());
        EXPECT_EQ(buffers[1].buffer, scene.meshBuffers[0][1].Get());
        EXPECT_EQ(buffers[640].buffer, scene.meshBuffers[1][0].Get());
        EXPECT_EQ(buffers[1280].buffer, scene.meshBuffers[2][0].Get());
        EXPECT_EQ(buffers.back().binding, 1920u);
        EXPECT_EQ(buffers.back().arrayElement, 639u);
        EXPECT_EQ(buffers.back().buffer, scene.meshBuffers[0][0].Get());

        // A different recording gets the same physical tables, not stale graph handles.
        scene.sceneTables.Reset();
        scene.textureHandles.resize(2);
        scene.textureHandles[0].recordingGeneration = 42;
        ASSERT_TRUE(Prepare()) << error;
        EXPECT_TRUE(reused);
        EXPECT_EQ(device.attempts, 2u);
        EXPECT_EQ(device.live[0], first);
        EXPECT_EQ(device.live[1], second);
        std::swap(scene.textures[0], scene.textures[1]);
        ExpectReplacement();
        EXPECT_EQ(device.live.front()->GetDescriptorSnapshot()[0].textureView, scene.textures[0].Get());
        std::swap(scene.meshBuffers[0][0], scene.meshBuffers[0][1]);
        ExpectReplacement();
        EXPECT_EQ(device.live.back()->GetDescriptorSnapshot()[0].buffer, scene.meshBuffers[0][0].Get());
        // A new view of exactly the same texture is still a new physical binding.
        scene.textures[0] = MakeRef<TableView>(scene.textures[0]->GetTextureRef());
        ExpectReplacement();
        scene.meshBuffers[1][0] = MakeRef<TableBuffer>();
        ExpectReplacement();
        std::swap(scene.meshBuffers[1], scene.meshBuffers[3]);
        ExpectReplacement();
    }

    TEST_F(SceneGITableValidation, LayoutRevisionAndDeviceIdentityArePartOfTheKey)
    {
        ExpectReplacement();
        ExpectReplacement(2);
        ReplacePipelineLayout();
        ExpectReplacement(2);
        const auto previous = cache;
        RHIDescriptorSetLayoutDesc replacement;
        replacement.entries = deps.setLayouts[1]->GetEntries();
        deps.setLayouts[1] = MakeRef<TableLayout>(replacement);
        EXPECT_FALSE(Prepare(2));
        EXPECT_FALSE(reused);
        EXPECT_FALSE(scene.sceneTables);
        EXPECT_EQ(cache, previous);
        ReplacePipelineLayout();
        ExpectReplacement(2);
        ASSERT_TRUE(PrepareSceneGITables(other, scene, deps, 2, cache, reused, error)) << error;
        EXPECT_FALSE(reused);
        EXPECT_EQ(other.attempts, 2u);
        EXPECT_EQ(other.live.size(), 2u);
    }

    TEST_F(SceneGITableValidation, FailedMeshReplacementKeepsOldPairAndDropsCandidate)
    {
        ExpectReplacement();
        const auto earlierRecording = scene.sceneTables;
        const auto oldPair = device.live;
        const auto original = scene.meshBuffers[0][0];
        scene.meshBuffers[0][0] = MakeRef<TableBuffer>();
        device.rejectLayout = deps.setLayouts[2].Get();
        ASSERT_FALSE(Prepare());
        EXPECT_NE(error.find("mesh buffer set"), std::string::npos);
        EXPECT_FALSE(reused);
        EXPECT_FALSE(scene.sceneTables);
        EXPECT_EQ(cache, earlierRecording);
        EXPECT_EQ(device.attempts, 4u);
        EXPECT_EQ(device.live, oldPair);
        scene.meshBuffers[0][0] = original;
        device.rejectLayout = nullptr;
        ASSERT_TRUE(Prepare()) << error;
        EXPECT_TRUE(reused);
        EXPECT_TRUE(error.empty());
        EXPECT_EQ(device.attempts, 4u);
        EXPECT_EQ(scene.sceneTables, earlierRecording);
        ExpectReplacement(2);
        EXPECT_EQ(device.live.size(), 4u);
        EXPECT_EQ(oldPair.back()->GetDescriptorSnapshot().front().buffer, original.Get());
    }

    TEST_F(SceneGITableValidation, UntexturedSceneCachesOnlyTheMeshSet)
    {
        scene.textures.clear();
        ASSERT_TRUE(Prepare()) << error;
        EXPECT_FALSE(reused);
        ASSERT_EQ(device.live.size(), 1u);
        EXPECT_TRUE(device.live[0]->IsReadyForBinding(deps.setLayouts[2].Get()));
        ASSERT_TRUE(Prepare()) << error;
        EXPECT_TRUE(reused);
        EXPECT_EQ(device.attempts, 1u);
        scene.textures.push_back(MakeRef<TableView>(MakeRef<TableTexture>()));
        ExpectReplacement();
        EXPECT_EQ(device.live.size(), 2u);
    }

    TEST_F(SceneGITableValidation, AcceptsLastSlotButNeverTruncatesOrReplacesOnInvalidInput)
    {
        const auto lastTexture = scene.textures.back();
        const auto lastBuffer = scene.meshBuffers[0].back();
        scene.textures.resize(RVX_TABLE_SIZE, scene.textures.front());
        scene.meshBuffers[0].resize(RVX_TABLE_SIZE, scene.meshBuffers[0].front());
        scene.textures.back() = lastTexture;
        scene.meshBuffers[0].back() = lastBuffer;
        ExpectReplacement();
        ASSERT_EQ(device.live.size(), 2u);
        EXPECT_EQ(device.live.front()->GetDescriptorSnapshot().back().textureView, lastTexture.Get());
        EXPECT_EQ(device.live.back()->GetDescriptorSnapshot()[639].buffer, lastBuffer.Get());
        const auto original = cache;
        const auto reject = [&](uint64 revision = 1)
        {
            reused = true;
            EXPECT_FALSE(Prepare(revision));
            EXPECT_FALSE(reused);
            EXPECT_FALSE(error.empty());
            EXPECT_FALSE(scene.sceneTables);
            EXPECT_EQ(cache, original);
            EXPECT_EQ(device.attempts, 2u);
        };
        scene.textures.push_back(lastTexture);
        reject();
        scene.textures.pop_back();
        scene.meshBuffers[3].resize(641, lastBuffer);
        reject();
        scene.meshBuffers[3].clear();
        reject(0);
        scene.sceneTransport = false;
        reject();
        scene.sceneTransport = true;
        device.caps.backendType = RHIBackendType::Vulkan;
        reject();
        device.caps.backendType = RHIBackendType::DX12;
        device.caps.dx12.resourceBindingTier = 1;
        reject();
        device.caps.dx12.resourceBindingTier = 2;
        scene.textures[0].Reset();
        reject();
        scene.textures[0] = lastTexture;
        scene.meshBuffers[0][0].Reset();
        reject();
        scene.meshBuffers = {};
        reject();
    }

    TEST_F(SceneGITableValidation, LastRecordingReleasesAllPhysicalOwners)
    {
        auto view = scene.textures[0];
        const auto source = view->GetTextureRef();
        const auto mesh = scene.meshBuffers[0][0];
        const auto layout = deps.layout;
        const auto sets = deps.setLayouts;
        ExpectReplacement();
        auto recording = scene.sceneTables;
        scene = {};
        deps = {};
        cache.Reset();
        ASSERT_EQ(device.live.size(), 2u);
        EXPECT_EQ(source->GetRefCount(), 2u);
        EXPECT_EQ(view->GetRefCount(), 2u);
        EXPECT_EQ(mesh->GetRefCount(), 2u);
        EXPECT_EQ(layout->GetRefCount(), 2u);
        for (const auto& set : sets)
            EXPECT_EQ(set->GetRefCount(), 2u);
        recording.Reset();
        EXPECT_TRUE(device.live.empty());
        EXPECT_EQ(source->GetRefCount(), 2u); // Test view still owns the source.
        EXPECT_EQ(view->GetRefCount(), 1u);
        view.Reset();
        EXPECT_EQ(source->GetRefCount(), 1u);
        EXPECT_EQ(mesh->GetRefCount(), 1u);
        EXPECT_EQ(layout->GetRefCount(), 1u);
        for (const auto& set : sets)
            EXPECT_EQ(set->GetRefCount(), 1u);
    }
}
