#include "Lighting/StaticLocalShadowCache.h"
#include "Render/Graph/RenderGraph.h"
#include "Render/Lighting/LightingFramePlan.h"
#include "Render/Lighting/LocalShadowAtlas.h"
#include "Render/Lighting/LocalShadowFramePlan.h"
#include "Render/Passes/LocalShadowPass.h"

#include <gtest/gtest.h>

#include <memory>
#include <vector>

namespace
{
    struct Plans
    {
        RVX::LightingFramePlan lighting{};
        RVX::LocalShadowFramePlan localShadow{};
        std::shared_ptr<const RVX::LocalShadowAtlasPlan> atlas{};
    };

    RVX::LightingLightCandidate MakeLight(
        RVX::uint64 id,
        RVX::RenderLightType type)
    {
        RVX::LightingLightCandidate light;
        light.lightId = id;
        light.type = type;
        light.priority = static_cast<RVX::uint32>(id);
        light.position = RVX::Vec3(static_cast<float>(id), 2.0f, -3.0f);
        light.direction = type == RVX::RenderLightType::Spot
            ? RVX::Vec3(0.0f, -1.0f, -1.0f)
            : RVX::Vec3(0.0f);
        light.color = RVX::Vec3(1.0f);
        light.normalizedIntensity = 8.0f;
        light.range = 20.0f;
        light.innerConeRadians = type == RVX::RenderLightType::Spot ? 0.2f : 0.0f;
        light.outerConeRadians = type == RVX::RenderLightType::Spot ? 0.4f : 0.0f;
        light.castsShadows = true;
        return light;
    }

    Plans MakePlans(bool fullCapacity = false, bool point = true, bool spot = true)
    {
        RVX::LightingFramePlanRequest lightingRequest;
        lightingRequest.frameIdentity = {
            .frameSequence = 101,
            .sceneRevision = 103,
            .surfaceGeneration = 107,
            .configurationRevision = 109};
        lightingRequest.viewIdentity = {
            .sceneRuntimeId = 113,
            .cameraEntityPacked = 127,
            .subViewIndex = 0,
            .role = RVX::ViewRole::Main};
        lightingRequest.sceneLightStateHash = 131;
        lightingRequest.lightingConfigurationRevision = 137;
        lightingRequest.qualityRevision = 139;
        lightingRequest.quality = RVX::RenderQualityTier::High;
        lightingRequest.pointLightCapacity = 4;
        lightingRequest.spotLightCapacity = 4;
        lightingRequest.lightCandidates = {
            MakeLight(17, RVX::RenderLightType::Spot),
            MakeLight(19, RVX::RenderLightType::Point)};
        lightingRequest.lightCandidates[0].castsShadows = spot;
        lightingRequest.lightCandidates[1].castsShadows = point;
        const RVX::LightingFramePlanBuildResult lighting =
            RVX::LightingFramePlanBuilder{}.Build(lightingRequest);
        EXPECT_TRUE(lighting.Succeeded()) << lighting.diagnostic;

        RVX::LocalShadowFramePlanRequest localRequest;
        localRequest.atlas = {
            .pageResolution = 128,
            .pageCapacity = 8,
            .pointLightCapacity = 1,
            .spotLightCapacity = 1,
            .overflowPolicy = RVX::LocalShadowOverflowPolicy::Fail};
        localRequest.atlasGeneration = 149;
        const RVX::LocalShadowFramePlanBuildResult local =
            RVX::LocalShadowFramePlanBuilder{}.Build(lighting.plan, localRequest);
        EXPECT_TRUE(local.Succeeded()) << local.diagnostic;

        RVX::LocalShadowAtlasPlanRequest atlasRequest;
        atlasRequest.atlasGeneration = localRequest.atlasGeneration;
        atlasRequest.nearPlane = 0.1f;
        atlasRequest.fullCapacity = fullCapacity;
        const RVX::LocalShadowAtlasPlanBuildResult atlas =
            RVX::LocalShadowAtlasPlanBuilder{}.Build(
                lighting.plan, local.plan, atlasRequest);
        EXPECT_TRUE(atlas.Succeeded()) << atlas.diagnostic;

        Plans result;
        result.lighting = lighting.plan;
        result.localShadow = local.plan;
        result.atlas = std::make_shared<RVX::LocalShadowAtlasPlan>(atlas.plan);
        return result;
    }
} // namespace

TEST(LocalShadowPassValidation,
     RegistersOneExactDepthLayerPassForEveryImmutablePointAndSpotPage)
{
    const Plans plans = MakePlans();
    ASSERT_NE(nullptr, plans.atlas);
    ASSERT_EQ(7U, plans.atlas->GetPages().size());

    RVX::RenderGraph graph;
    RVX::LocalShadowPass pass;
    RVX::LocalShadowPassRequest request;
    request.atlasPlan = plans.atlas;
    request.expectedAtlasPlanIdentity = plans.atlas->GetIdentityHash();
    request.expectedAtlasGeneration = plans.atlas->GetAtlasGeneration();
    const RVX::LocalShadowPassOutput output = pass.AddToGraph(graph, request);

    ASSERT_TRUE(output.IsValid()) << output.diagnostic;
    EXPECT_EQ(RVX::LocalShadowPassCode::Ready, output.code);
    EXPECT_EQ(plans.atlas->GetPages().size(), output.pageDepthLayers.size());
    EXPECT_EQ(plans.atlas->GetFrameIdentity(), output.frameIdentity);
    EXPECT_EQ(plans.atlas->GetViewIdentity(), output.viewIdentity);
    EXPECT_EQ(plans.lighting.GetIdentityHash(), output.lightingPlanIdentity);
    EXPECT_EQ(plans.atlas->GetIdentityHash(), output.atlasPlanIdentity);
    EXPECT_EQ(plans.atlas->GetAtlasGeneration(), output.atlasGeneration);
    EXPECT_EQ(7U, graph.GetRecordedPassCount());

    const RVX::RHITextureDesc* const descriptor =
        graph.GetTextureDesc(output.depthAtlas);
    ASSERT_NE(nullptr, descriptor);
    EXPECT_EQ(RVX::RHIFormat::D32_FLOAT, descriptor->format);
    EXPECT_EQ(7U, descriptor->arraySize);
    EXPECT_TRUE(RVX::HasFlag(
        descriptor->usage, RVX::RHITextureUsage::DepthStencil));
    EXPECT_TRUE(RVX::HasFlag(
        descriptor->usage, RVX::RHITextureUsage::ShaderResource));
    for (RVX::uint32 pageIndex = 0;
         pageIndex < static_cast<RVX::uint32>(output.pageDepthLayers.size());
         ++pageIndex)
    {
        const RVX::RGTextureHandle& layer = output.pageDepthLayers[pageIndex];
        EXPECT_TRUE(layer.IsValid());
        EXPECT_TRUE(layer.hasSubresourceRange);
        EXPECT_EQ(pageIndex, layer.subresourceRange.baseArrayLayer);
        EXPECT_EQ(1U, layer.subresourceRange.arrayLayerCount);
        EXPECT_EQ(RVX::RHITextureAspect::Depth, layer.subresourceRange.aspect);
    }

    const RVX::LocalShadowPassExecutionEvidence pending =
        pass.GetLastExecutionEvidence();
    EXPECT_TRUE(pending.cpuPlanReady);
    EXPECT_EQ(pending.logicalPageCapacity, 8u);
    EXPECT_EQ(pending.plannedPhysicalLayers, 7u);
    EXPECT_EQ(pending.realizedPhysicalLayers, 0u);
    EXPECT_EQ(pending.atlasResourceInstanceId, 0u);
    EXPECT_EQ(pending.estimatedAllocationBytes, 7ull * 128 * 128 * 4);
    EXPECT_FALSE(pending.gpuResourceCreated);
    EXPECT_FALSE(pending.gpuCommandsRecorded);
    EXPECT_FALSE(pending.gpuExecuted);

    pass.FinalizeGraphExecution(false);
    const RVX::LocalShadowPassExecutionEvidence rejected =
        pass.GetLastExecutionEvidence();
    EXPECT_FALSE(rejected.gpuResourceCreated);
    EXPECT_FALSE(rejected.gpuCommandsRecorded);
    EXPECT_FALSE(rejected.gpuExecuted);
    EXPECT_FALSE(rejected.HasExactGpuExecution());
}

TEST(LocalShadowPassValidation, OneSpotUsesOnePassAndTwoPhysicalLayersThenNoWorkClearsEvidence)
{
    const auto one = MakePlans(false, false, true);
    const auto empty = MakePlans(false, false, false);
    RVX::LocalShadowPass pass;
    RVX::RenderGraph graph;
    RVX::LocalShadowPassRequest request;
    request.atlasPlan = one.atlas;
    const auto output = pass.AddToGraph(graph, request);
    ASSERT_TRUE(output.IsValid()) << output.diagnostic;
    ASSERT_EQ(output.pageDepthLayers.size(), 1u);
    EXPECT_EQ(output.pageDepthLayers[0].subresourceRange.baseArrayLayer, 0u);
    ASSERT_NE(graph.GetTextureDesc(output.depthAtlas), nullptr);
    EXPECT_EQ(graph.GetTextureDesc(output.depthAtlas)->arraySize, 2u);
    EXPECT_EQ(graph.GetRecordedPassCount(), 1u);
    pass.FinalizeGraphExecution(false);
    EXPECT_FALSE(pass.GetLastExecutionEvidence().HasExactGpuExecution());

    RVX::RenderGraph next;
    request.atlasPlan = empty.atlas;
    const auto noWork = pass.AddToGraph(next, request);
    EXPECT_EQ(noWork.code, RVX::LocalShadowPassCode::NoWork);
    EXPECT_FALSE(noWork.depthAtlas.IsValid());
    EXPECT_EQ(next.GetRecordedPassCount(), 0u);
    const auto evidence = pass.GetLastExecutionEvidence();
    EXPECT_EQ(evidence.logicalPageCapacity, 8u);
    EXPECT_EQ(evidence.plannedPhysicalLayers, 0u);
    EXPECT_EQ(evidence.realizedPhysicalLayers, 0u);
    EXPECT_EQ(evidence.atlasResourceInstanceId, 0u);
    EXPECT_FALSE(evidence.HasExactGpuExecution());
}

TEST(LocalShadowPassValidation, FullCapacityControlCannotAuthorizeCompactResources)
{
    const auto control = MakePlans(true);
    const auto trial = MakePlans();
    ASSERT_NE(control.atlas, nullptr);
    ASSERT_NE(trial.atlas, nullptr);
    RVX::RenderGraph graph;
    RVX::LocalShadowPass pass;
    RVX::LocalShadowPassRequest request;
    request.atlasPlan = trial.atlas;
    request.expectedAtlasPlanIdentity = control.atlas->GetIdentityHash();
    request.expectedAtlasGeneration = control.atlas->GetAtlasGeneration();
    EXPECT_EQ(pass.AddToGraph(graph, request).code, RVX::LocalShadowPassCode::StaleAtlasPlan);
    EXPECT_EQ(graph.GetRecordedPassCount(), 0u);
    request.atlasPlan = control.atlas;
    const auto output = pass.AddToGraph(graph, request);
    ASSERT_TRUE(output.IsValid()) << output.diagnostic;
    ASSERT_NE(graph.GetTextureDesc(output.depthAtlas), nullptr);
    EXPECT_EQ(graph.GetTextureDesc(output.depthAtlas)->arraySize, 8u);
    EXPECT_EQ(graph.GetRecordedPassCount(), 7u);
}

TEST(LocalShadowPassValidation,
     RejectsStaleIdentityOrGenerationWithoutMutatingTheGraph)
{
    const Plans plans = MakePlans();
    ASSERT_NE(nullptr, plans.atlas);

    RVX::RenderGraph graph;
    RVX::LocalShadowPass pass;
    RVX::LocalShadowPassRequest request;
    request.atlasPlan = plans.atlas;
    request.expectedAtlasPlanIdentity = plans.atlas->GetIdentityHash() + 1U;
    EXPECT_EQ(RVX::LocalShadowPassCode::StaleAtlasPlan,
              pass.AddToGraph(graph, request).code);
    EXPECT_EQ(0U, graph.GetRecordedPassCount());

    request.expectedAtlasPlanIdentity = plans.atlas->GetIdentityHash();
    request.expectedAtlasGeneration = plans.atlas->GetAtlasGeneration() + 1U;
    EXPECT_EQ(RVX::LocalShadowPassCode::StaleAtlasPlan,
              pass.AddToGraph(graph, request).code);
    EXPECT_EQ(0U, graph.GetRecordedPassCount());
}

TEST(LocalShadowPassValidation,
     CasterRecorderIsExplicitAndDoesNotImplyExecutionAtRegistrationTime)
{
    const Plans plans = MakePlans();
    RVX::RenderGraph graph;
    RVX::LocalShadowPass pass;
    RVX::LocalShadowPassRequest request;
    request.atlasPlan = plans.atlas;
    RVX::uint32 callbackCount = 0;
    request.recordCasters = [&callbackCount](
        RVX::RHICommandContext&,
        const RVX::LocalShadowAtlasPage&,
        RVX::uint32& outDrawCount,
        std::string&)
    {
        ++callbackCount;
        outDrawCount = 3;
        return true;
    };
    ASSERT_TRUE(pass.AddToGraph(graph, request).IsValid());
    EXPECT_EQ(0U, callbackCount)
        << "Caster recording must only occur inside RenderGraph execution";
    const RVX::LocalShadowPassExecutionEvidence evidence =
        pass.GetLastExecutionEvidence();
    EXPECT_FALSE(evidence.gpuExecuted);
    EXPECT_EQ(0U, evidence.casterDrawCount);
}

TEST(LocalShadowPassValidation,
     EveryPageDeclaresCasterTextureReadDuringGraphSetup)
{
    const Plans plans = MakePlans();
    RVX::RenderGraph graph;
    RVX::LocalShadowPass pass;
    RVX::LocalShadowPassRequest request;
    request.atlasPlan = plans.atlas;
    const auto casterTexture = graph.CreateTexture(RVX::RHITextureDesc::Texture2D(
        16, 16, RVX::RHIFormat::RGBA8_UNORM, RVX::RHITextureUsage::ShaderResource));
    ASSERT_TRUE(casterTexture.IsValid());

    std::vector<RVX::uint32> declaredPages;
    request.declareCasterReads = [&](RVX::RenderGraphBuilder& builder,
                                     const RVX::LocalShadowAtlasPage& page)
    {
        declaredPages.push_back(page.pageIndex);
        return builder.Read(
            casterTexture, RVX::MakeRGAccessDesc(
                RVX::RHIResourceState::ShaderResource, RVX::RHIShaderStage::Pixel)).IsValid();
    };

    ASSERT_TRUE(pass.AddToGraph(graph, request).IsValid());
    ASSERT_EQ(plans.atlas->GetPages().size(), declaredPages.size());
    for (size_t i = 0; i < declaredPages.size(); ++i)
        EXPECT_EQ(plans.atlas->GetPages()[i].pageIndex, declaredPages[i]);
}

TEST(LocalShadowPassValidation, RejectsFailedCasterTextureDeclaration)
{
    const Plans plans = MakePlans();
    RVX::RenderGraph graph;
    RVX::LocalShadowPass pass;
    RVX::LocalShadowPassRequest request;
    request.atlasPlan = plans.atlas;
    request.declareCasterReads =
        [](RVX::RenderGraphBuilder&, const RVX::LocalShadowAtlasPage&) { return false; };
    const RVX::LocalShadowPassOutput output = pass.AddToGraph(graph, request);
    EXPECT_EQ(RVX::LocalShadowPassCode::GraphResourceCreationFailed, output.code);
    EXPECT_FALSE(output.IsValid());
    EXPECT_FALSE(output.diagnostic.empty());
}

namespace
{
    class RetainedAtlasTexture final : public RVX::RHITexture
    {
    public:
        explicit RetainedAtlasTexture(const RVX::RHITextureDesc& desc) : m_desc(desc) {}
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

    RVX::StaticLocalShadowBinding ImportAtlas(
        RVX::RenderGraph& graph, const RVX::LocalShadowAtlasPlan& plan, bool reused,
        const RVX::RHITextureDesc& desc)
    {
        RVX::RHITextureRef texture(new RetainedAtlasTexture(desc));
        RVX::StaticLocalShadowBinding binding;
        binding.frameSequence = plan.GetFrameIdentity().frameSequence;
        binding.atlasPlanIdentity = plan.GetIdentityHash();
        binding.atlasGeneration = plan.GetAtlasGeneration();
        binding.instanceId = texture->GetResourceInstanceId().value;
        binding.layers = plan.GetTextureContract().pageCapacity;
        binding.reservedBytes = plan.GetTextureContract().estimatedAllocationBytes;
        binding.sourceFrame = reused ? binding.frameSequence - 3u : 0;
        binding.reused = reused;
        const auto access = RVX::MakeRHITextureAccessSnapshot(reused
            ? RVX::RHIResourceState::ShaderResource : RVX::RHIResourceState::Undefined);
        binding.atlas = graph.ImportTexture(texture, access);
        graph.SetExportAccess(binding.atlas, RVX::MakeRHIAccessSnapshot(RVX::RHIResourceState::ShaderResource));
        return binding;
    }
}

TEST(LocalShadowPassValidation, RetainedMissRecordsEveryPageAgainstTheImportedArray)
{
    const auto plans = MakePlans();
    ASSERT_NE(plans.atlas, nullptr);
    RVX::RenderGraph graph;
    RVX::LocalShadowPass pass;
    RVX::LocalShadowPassRequest request;
    request.atlasPlan = plans.atlas;
    const auto binding = ImportAtlas(graph, *plans.atlas, false, plans.atlas->GetTextureContract().descriptor);
    request.retainedAtlas = std::make_shared<const RVX::StaticLocalShadowBinding>(binding);
    RVX::uint32 declarations = 0;
    request.declareCasterReads = [&](RVX::RenderGraphBuilder&, const RVX::LocalShadowAtlasPage& page)
    {
        return page.pageIndex == declarations++;
    };
    const auto output = pass.AddToGraph(graph, request);
    ASSERT_TRUE(output.IsValid()) << output.diagnostic;
    EXPECT_EQ(graph.GetImportedTextureInstanceId(output.depthAtlas).value, binding.instanceId);
    EXPECT_EQ(output.depthAtlas.index, binding.atlas.index);
    ASSERT_EQ(output.pageDepthLayers.size(), 7u);
    EXPECT_EQ(declarations, 7u);
    ASSERT_EQ(graph.GetRecordedPassCount(), 7u);
    for (size_t i = 0; i < 7; ++i)
        EXPECT_EQ(graph.GetRecordedPassName(i), "LocalShadowAtlasPage");
    // Registering passes is not equivalent to running them.
    pass.FinalizeGraphExecution(true);
    const auto evidence = pass.GetLastExecutionEvidence();
    EXPECT_EQ(evidence.retainedBytes, binding.reservedBytes);
    EXPECT_FALSE(evidence.HasExactGpuReuse());
    EXPECT_FALSE(evidence.HasExactGpuExecution());
}

TEST(LocalShadowPassValidation, RetainedHitRebuildsCurrentRangesWithoutCasterOrClearPasses)
{
    // A spot-only plan has a padding layer. It must never inflate reusedPageCount.
    for (bool withPoint : {false, true})
    {
        const auto plans = MakePlans(false, withPoint, true);
        ASSERT_NE(plans.atlas, nullptr);
        RVX::RenderGraph graph;
        RVX::LocalShadowPass pass;
        RVX::LocalShadowPassRequest request;
        request.atlasPlan = plans.atlas;
        auto binding = ImportAtlas(graph, *plans.atlas, true, plans.atlas->GetTextureContract().descriptor);
        binding.reservedBytes += 4096u;
        request.retainedAtlas = std::make_shared<const RVX::StaticLocalShadowBinding>(binding);
        RVX::uint32 touched = 0;
        request.declareCasterReads = [&](RVX::RenderGraphBuilder&, const RVX::LocalShadowAtlasPage&)
        {
            ++touched;
            return false;
        };
        request.recordCasters = [&](RVX::RHICommandContext&, const RVX::LocalShadowAtlasPage&,
                                    RVX::uint32&, std::string&)
        {
            ++touched;
            return false;
        };
        const auto output = pass.AddToGraph(graph, request);
        ASSERT_TRUE(output.IsValid()) << output.diagnostic;
        EXPECT_EQ(touched, 0u);
        EXPECT_EQ(graph.GetRecordedPassCount(), 0u);
        EXPECT_EQ(output.depthAtlas.index, binding.atlas.index);
        ASSERT_EQ(output.pageDepthLayers.size(), withPoint ? 7u : 1u);
        for (size_t i = 0; i < output.pageDepthLayers.size(); ++i)
        {
            const auto& layer = output.pageDepthLayers[i];
            EXPECT_EQ(layer.graphIdentity, graph.GetGraphIdentity());
            EXPECT_EQ(layer.recordingGeneration, graph.GetRecordingGeneration());
            EXPECT_EQ(layer.index, binding.atlas.index);
            EXPECT_TRUE(layer.hasSubresourceRange);
            EXPECT_EQ(layer.subresourceRange.baseArrayLayer, i);
            EXPECT_EQ(layer.subresourceRange.arrayLayerCount, 1u);
            EXPECT_EQ(layer.subresourceRange.aspect, RVX::RHITextureAspect::Depth);
        }
        EXPECT_FALSE(pass.GetLastExecutionEvidence().HasExactGpuReuse());
        // Simulate the owner verdict only. Actual sampling needs device evidence.
        pass.FinalizeGraphExecution(false);
        const auto rejected = pass.GetLastExecutionEvidence();
        EXPECT_FALSE(rejected.HasExactGpuReuse());
        EXPECT_EQ(rejected.reusedPageCount, 0u);
        EXPECT_EQ(rejected.reuseSourceFrame, 0u);
        EXPECT_FALSE(rejected.diagnostic.empty());
        ASSERT_TRUE(pass.AddToGraph(graph, request).IsValid());
        pass.FinalizeGraphExecution(true);
        const auto accepted = pass.GetLastExecutionEvidence();
        EXPECT_TRUE(accepted.HasExactGpuReuse()) << accepted.diagnostic;
        EXPECT_FALSE(accepted.HasExactGpuExecution());
        EXPECT_EQ(accepted.atlasResourceInstanceId, binding.instanceId);
        EXPECT_EQ(accepted.plannedPhysicalLayers, binding.layers);
        EXPECT_EQ(accepted.realizedPhysicalLayers, binding.layers);
        EXPECT_EQ(accepted.reusedPageCount, output.pageCount);
        EXPECT_EQ(accepted.reuseSourceFrame, binding.sourceFrame);
        EXPECT_EQ(accepted.retainedBytes, binding.reservedBytes);
        EXPECT_EQ(accepted.realizedPageCount, 0u);
        EXPECT_EQ(accepted.recordedPageCount, 0u);
        EXPECT_EQ(accepted.casterDrawCount, 0u);
        EXPECT_FALSE(accepted.gpuExecuted);
        EXPECT_EQ(touched, 0u);
        EXPECT_EQ(graph.GetRecordedPassCount(), 0u);
    }
}

TEST(LocalShadowPassValidation, RejectsForeignStaleAliasedAndUnfundedRetainedBindingsBeforeRecording)
{
    const auto plans = MakePlans();
    ASSERT_NE(plans.atlas, nullptr);
    RVX::RenderGraph graph;
    RVX::RenderGraph other;
    RVX::LocalShadowPass pass;
    RVX::LocalShadowPassRequest request;
    request.atlasPlan = plans.atlas;
    const auto desc = plans.atlas->GetTextureContract().descriptor;
    const auto hit = ImportAtlas(graph, *plans.atlas, true, desc);
    const auto miss = ImportAtlas(graph, *plans.atlas, false, desc);
    const auto reject = [&](RVX::StaticLocalShadowBinding bad)
    {
        request.retainedAtlas = std::make_shared<const RVX::StaticLocalShadowBinding>(bad);
        EXPECT_FALSE(pass.AddToGraph(graph, request).IsValid());
        pass.FinalizeGraphExecution(true);
        const auto evidence = pass.GetLastExecutionEvidence();
        EXPECT_FALSE(evidence.HasExactGpuReuse());
        EXPECT_FALSE(evidence.HasExactGpuExecution());
        EXPECT_EQ(evidence.reusedPageCount, 0u);
        EXPECT_EQ(graph.GetRecordedPassCount(), 0u);
    };
    for (const auto& binding : {hit, miss})
    {
        auto bad = binding;
        ++bad.frameSequence;
        reject(bad);
        bad = binding;
        ++bad.atlasPlanIdentity;
        reject(bad);
        bad = binding;
        ++bad.atlasGeneration;
        reject(bad);
        bad = binding;
        ++bad.atlas.recordingGeneration;
        reject(bad);
        bad = binding;
        bad.atlas = binding.atlas.Subresource(0, 0);
        reject(bad);
        bad = binding;
        bad.atlas = graph.CreateTexture(desc);
        reject(bad);
        bad = binding;
        bad.instanceId = binding.reused ? miss.instanceId : hit.instanceId;
        reject(bad);
        bad = binding;
        --bad.layers;
        reject(bad);
        bad = binding;
        --bad.reservedBytes;
        reject(bad);
        bad = binding;
        bad.sourceFrame = binding.reused ? 0u : 1u;
        reject(bad);
        bad = binding;
        bad.sourceFrame = binding.frameSequence;
        reject(bad);
        reject(ImportAtlas(other, *plans.atlas, binding.reused, desc));
        auto wrong = desc;
        ++wrong.arraySize;
        reject(ImportAtlas(graph, *plans.atlas, binding.reused, wrong));
        wrong = desc;
        ++wrong.width;
        reject(ImportAtlas(graph, *plans.atlas, binding.reused, wrong));
        wrong = desc;
        wrong.usage = RVX::RHITextureUsage::DepthStencil;
        reject(ImportAtlas(graph, *plans.atlas, binding.reused, wrong));
    }
    auto wrongAccess = miss;
    wrongAccess.reused = true;
    wrongAccess.sourceFrame = hit.sourceFrame;
    reject(wrongAccess);
    wrongAccess = hit;
    wrongAccess.reused = false;
    wrongAccess.sourceFrame = 0;
    reject(wrongAccess);
    request.atlasPlan = MakePlans(false, false, false).atlas;
    reject(hit);
}
