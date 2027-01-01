#include "Render/Lighting/LocalShadowAtlas.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <vector>

namespace
{
    struct ShadowPlans
    {
        RVX::LightingFramePlan lighting{};
        RVX::LocalShadowFramePlan localShadow{};
    };

    RVX::LightingLightCandidate MakeLocalLight(
        RVX::uint64 lightId,
        RVX::RenderLightType type,
        RVX::uint32 priority,
        bool castsShadows)
    {
        RVX::LightingLightCandidate light;
        light.lightId = lightId;
        light.type = type;
        light.priority = priority;
        light.position = RVX::Vec3(
            static_cast<float>(lightId) * 0.1f, 2.0f, -3.0f);
        light.direction = type == RVX::RenderLightType::Spot
            ? RVX::Vec3(0.0f, -1.0f, -1.0f)
            : RVX::Vec3(0.0f);
        light.color = RVX::Vec3(1.0f, 0.75f, 0.5f);
        light.normalizedIntensity = 12.0f;
        light.range = type == RVX::RenderLightType::Point ? 12.0f : 20.0f;
        light.innerConeRadians = type == RVX::RenderLightType::Spot
            ? 0.2f : 0.0f;
        light.outerConeRadians = type == RVX::RenderLightType::Spot
            ? 0.4f : 0.0f;
        light.castsShadows = castsShadows;
        return light;
    }

    RVX::LightingFramePlan BuildLightingPlan(
        std::vector<RVX::LightingLightCandidate> candidates)
    {
        RVX::LightingFramePlanRequest request;
        request.frameIdentity = {
            .frameSequence = 211,
            .sceneRevision = 223,
            .surfaceGeneration = 227,
            .configurationRevision = 229};
        request.viewIdentity = {
            .sceneRuntimeId = 233,
            .cameraEntityPacked = 239,
            .subViewIndex = 0,
            .role = RVX::ViewRole::Main};
        request.sceneLightStateHash = 241;
        request.lightingConfigurationRevision = 251;
        request.qualityRevision = 257;
        request.quality = RVX::RenderQualityTier::High;
        request.pointLightCapacity = 16;
        request.spotLightCapacity = 16;
        request.allowLocalLightTruncation = false;
        request.ibl.normalizedIntensity = 0.0f;
        request.lightCandidates = std::move(candidates);

        const RVX::LightingFramePlanBuildResult result =
            RVX::LightingFramePlanBuilder{}.Build(request);
        EXPECT_TRUE(result.Succeeded()) << result.diagnostic;
        EXPECT_TRUE(result.plan.IsValid());
        return result.plan;
    }

    RVX::LocalShadowFramePlan BuildLocalShadowPlan(
        const RVX::LightingFramePlan& lightingPlan,
        RVX::uint32 pageResolution = 256,
        RVX::uint32 pageCapacity = 16,
        RVX::uint32 pointCapacity = 1,
        RVX::uint32 spotCapacity = 1,
        RVX::uint64 atlasGeneration = 17)
    {
        RVX::LocalShadowFramePlanRequest request;
        request.atlas = {
            .pageResolution = pageResolution,
            .pageCapacity = pageCapacity,
            .pointLightCapacity = pointCapacity,
            .spotLightCapacity = spotCapacity,
            .overflowPolicy = RVX::LocalShadowOverflowPolicy::Fail};
        request.atlasGeneration = atlasGeneration;
        const RVX::LocalShadowFramePlanBuildResult result =
            RVX::LocalShadowFramePlanBuilder{}.Build(lightingPlan, request);
        EXPECT_TRUE(result.Succeeded()) << result.diagnostic;
        EXPECT_TRUE(result.plan.IsValid());
        return result.plan;
    }

    ShadowPlans BuildRepresentativePlans()
    {
        ShadowPlans plans;
        plans.lighting = BuildLightingPlan({
            MakeLocalLight(40, RVX::RenderLightType::Point, 9, true),
            MakeLocalLight(20, RVX::RenderLightType::Spot, 10, true),
            MakeLocalLight(10, RVX::RenderLightType::Spot, 20, false),
        });
        plans.localShadow = BuildLocalShadowPlan(plans.lighting);
        return plans;
    }

    RVX::LocalShadowAtlasPlanRequest MakeAtlasRequest(
        RVX::uint64 atlasGeneration = 17)
    {
        RVX::LocalShadowAtlasPlanRequest request;
        request.atlasGeneration = atlasGeneration;
        request.nearPlane = 0.1f;
        return request;
    }

    float EvaluateDeviceDepth(
        const RVX::LocalShadowAtlasPage& page,
        float distance)
    {
        const RVX::Vec4 clip = page.viewProjection * RVX::Vec4(
            page.lightPosition + page.forward * distance, 1.0f);
        return clip.z / clip.w;
    }
} // namespace

TEST(LocalShadowAtlasValidation,
     PublishesFullCapacityD32Texture2DArrayAndExactLayerViews)
{
    const ShadowPlans plans = BuildRepresentativePlans();
    auto control = MakeAtlasRequest();
    control.fullCapacity = true;
    const RVX::LocalShadowAtlasPlanBuildResult result =
        RVX::LocalShadowAtlasPlanBuilder{}.Build(
            plans.lighting, plans.localShadow, control);
    ASSERT_TRUE(result.Succeeded()) << result.diagnostic;
    ASSERT_TRUE(result.plan.IsValid());

    const RVX::LocalShadowAtlasTextureContract& texture =
        result.plan.GetTextureContract();
    ASSERT_TRUE(texture.textureRequired);
    ASSERT_NE(nullptr, texture.GetTextureDesc());
    const RVX::RHITextureDesc& descriptor = *texture.GetTextureDesc();
    EXPECT_EQ(256U, descriptor.width);
    EXPECT_EQ(256U, descriptor.height);
    EXPECT_EQ(1U, descriptor.depth);
    EXPECT_EQ(1U, descriptor.mipLevels);
    EXPECT_EQ(16U, descriptor.arraySize);
    EXPECT_EQ(RVX::RHITextureDimension::Texture2D, descriptor.dimension);
    EXPECT_EQ(RVX::RHIFormat::D32_FLOAT, descriptor.format);
    EXPECT_EQ(RVX::RHISampleCount::Count1, descriptor.sampleCount);
    EXPECT_TRUE(RVX::HasFlag(
        descriptor.usage, RVX::RHITextureUsage::DepthStencil));
    EXPECT_TRUE(RVX::HasFlag(
        descriptor.usage, RVX::RHITextureUsage::ShaderResource));
    EXPECT_EQ(RVX::RHIOptimizedClearValueType::DepthStencil,
              descriptor.optimizedClearValue.type);
    EXPECT_FLOAT_EQ(RVX::RVX_LOCAL_SHADOW_CLEAR_DEPTH,
                    descriptor.optimizedClearValue.depthStencil.depth);
    EXPECT_EQ(RVX::RHICompareOp::LessEqual,
              RVX::RVX_LOCAL_SHADOW_DEPTH_COMPARE);
    EXPECT_EQ(16U, RVX::GetTexturePhysicalLayerCount(descriptor));
    EXPECT_EQ(4194304U, texture.estimatedAllocationBytes);

    const auto depthView = texture.MakeDepthViewDesc(15);
    ASSERT_TRUE(depthView.has_value());
    EXPECT_EQ(RVX::RHITextureViewType::DepthStencil, depthView->type);
    EXPECT_EQ(15U, depthView->subresourceRange.baseArrayLayer);
    EXPECT_EQ(1U, depthView->subresourceRange.arrayLayerCount);
    EXPECT_EQ(RVX::RHITextureAspect::Depth,
              depthView->subresourceRange.aspect);
    EXPECT_TRUE(RVX::IsTextureViewTypeCompatible(
        descriptor.usage, descriptor.format, *depthView));
    EXPECT_FALSE(texture.MakeDepthViewDesc(16).has_value());

    const auto shaderView = texture.MakeShaderResourceViewDesc();
    ASSERT_TRUE(shaderView.has_value());
    EXPECT_EQ(RVX::RHITextureViewType::ShaderResource, shaderView->type);
    EXPECT_EQ(0U, shaderView->subresourceRange.baseArrayLayer);
    EXPECT_EQ(16U, shaderView->subresourceRange.arrayLayerCount);

    const RVX::LocalShadowAtlasExecutionEvidence& evidence =
        result.plan.GetExecutionEvidence();
    EXPECT_EQ(2U, evidence.allocationCount);
    EXPECT_EQ(7U, evidence.pageCount);
    EXPECT_EQ(16U, evidence.pageCapacity);
    EXPECT_TRUE(evidence.cpuPlanReady);
    EXPECT_FALSE(evidence.gpuResourceCreated);
    EXPECT_FALSE(evidence.gpuCommandsRecorded);
    EXPECT_FALSE(evidence.gpuExecuted);
}

TEST(LocalShadowAtlasValidation, RightSizesMixedFacesWithoutRenumberingTheLightRowsOrHandles)
{
    const ShadowPlans plans = BuildRepresentativePlans();
    RVX::LocalShadowAtlasPlanBuilder builder;
    auto request = MakeAtlasRequest();
    const auto compact = builder.Build(plans.lighting, plans.localShadow, request);
    ASSERT_TRUE(compact.Succeeded()) << compact.diagnostic;
    request.fullCapacity = true;
    const auto control = builder.Build(plans.lighting, plans.localShadow, request);
    ASSERT_TRUE(control.Succeeded()) << control.diagnostic;
    EXPECT_EQ(plans.localShadow.GetAtlasConfig().pageCapacity, 16u);
    EXPECT_EQ(compact.evidence.pageCapacity, 16u);
    EXPECT_EQ(compact.evidence.pageCount, 7u);
    EXPECT_EQ(compact.evidence.physicalLayerCount, 7u);
    EXPECT_EQ(control.evidence.physicalLayerCount, 16u);
    EXPECT_EQ(compact.evidence.estimatedAllocationBytes, 7ull * 256 * 256 * 4);
    EXPECT_NE(compact.plan.GetIdentityHash(), control.plan.GetIdentityHash());
    EXPECT_EQ(compact.plan.GetAtlasGeneration(), control.plan.GetAtlasGeneration());
    ASSERT_EQ(compact.plan.GetPages().size(), control.plan.GetPages().size());
    ASSERT_EQ(compact.plan.GetPages().size(), 7u);
    // The highest-priority spot consumes a light row but casts no shadow.
    EXPECT_EQ(compact.plan.GetPages()[0].lightBufferIndex, 1u);
    const auto& texture = compact.plan.GetTextureContract();
    ASSERT_TRUE(texture.MakeShaderResourceViewDesc());
    EXPECT_EQ(texture.MakeShaderResourceViewDesc()->subresourceRange.arrayLayerCount, 7u);
    EXPECT_FALSE(texture.MakeDepthViewDesc(7));
    for (RVX::uint32 i = 0; i < 7; ++i)
    {
        const auto& page = compact.plan.GetPages()[i];
        const auto& old = control.plan.GetPages()[i];
        EXPECT_EQ(page.pageIndex, i);
        EXPECT_EQ(page.lightId, old.lightId);
        EXPECT_EQ(page.lightBufferIndex, old.lightBufferIndex);
        EXPECT_EQ(page.allocationHandle, old.allocationHandle);
        EXPECT_EQ(page.projection, old.projection);
        EXPECT_EQ(page.viewProjection, old.viewProjection);
        ASSERT_TRUE(texture.MakeDepthViewDesc(i));
        EXPECT_EQ(texture.MakeDepthViewDesc(i)->subresourceRange.baseArrayLayer, i);
    }
    request.expectedIdentityHash = compact.plan.GetIdentityHash();
    EXPECT_EQ(builder.Build(plans.lighting, plans.localShadow, request).code,
              RVX::LocalShadowAtlasPlanCode::IdentityMismatch);
    auto invalid = texture;
    invalid.descriptor.arraySize = 16;
    EXPECT_FALSE(invalid.IsValid());
    EXPECT_FALSE(invalid.MakeShaderResourceViewDesc());
}

TEST(LocalShadowAtlasValidation, SpotDemandUsesArrayCompatibleStorageAndNeverAllocatesForNoWork)
{
    for (RVX::uint32 count = 0; count <= 3; ++count)
    {
        std::vector<RVX::LightingLightCandidate> lights;
        for (RVX::uint32 i = 0; i < 3; ++i)
            lights.push_back(MakeLocalLight(10 + i, RVX::RenderLightType::Spot, 3 - i, i < count));
        const auto lighting = BuildLightingPlan(std::move(lights));
        const auto local = BuildLocalShadowPlan(lighting, 1024, 32, 4, 8);
        const auto atlas = RVX::LocalShadowAtlasPlanBuilder{}.Build(lighting, local, MakeAtlasRequest());
        ASSERT_TRUE(atlas.Succeeded()) << atlas.diagnostic;
        const auto& texture = atlas.plan.GetTextureContract();
        const RVX::uint32 layers = count == 1 ? 2u : count;
        EXPECT_EQ(atlas.evidence.pageCapacity, 32u);
        EXPECT_EQ(atlas.evidence.pageCount, count);
        EXPECT_EQ(atlas.evidence.physicalLayerCount, layers);
        EXPECT_EQ(texture.pageCapacity, layers);
        EXPECT_EQ(texture.estimatedAllocationBytes, layers * 4ull * 1024 * 1024);
        EXPECT_EQ(texture.textureRequired, count != 0);
        EXPECT_EQ(texture.GetTextureDesc() != nullptr, count != 0);
        EXPECT_EQ(texture.MakeShaderResourceViewDesc().has_value(), count != 0);
        EXPECT_EQ(atlas.plan.FindPage(count), nullptr);
        if (count)
        {
            ASSERT_NE(texture.GetTextureDesc(), nullptr);
            EXPECT_EQ(texture.GetTextureDesc()->arraySize, layers);
            ASSERT_TRUE(texture.MakeShaderResourceViewDesc());
            EXPECT_EQ(texture.MakeShaderResourceViewDesc()->subresourceRange.arrayLayerCount, layers);
        }
    }
}

TEST(LocalShadowAtlasValidation, SizingUsesLastReferencedSliceAndRejectsInvalidRanges)
{
    using Contract = RVX::LocalShadowAtlasTextureContract;
    std::array<RVX::LocalShadowAllocation, 2> ranges{};
    ranges[0].type = RVX::RenderLightType::Spot;
    ranges[0].firstPage = 2;
    ranges[0].pageCount = 1;
    ranges[1].type = RVX::RenderLightType::Point;
    ranges[1].firstPage = 9;
    ranges[1].pageCount = 6;
    EXPECT_EQ(Contract::ComputeLayerCount(ranges, 32), 15u);
    EXPECT_EQ(Contract::ComputeLayerCount(ranges, 32, true), 32u);
    EXPECT_FALSE(Contract::ComputeLayerCount(ranges, 14));
    ranges[1].firstPage = 2;
    EXPECT_FALSE(Contract::ComputeLayerCount(ranges, 32));
    ranges[1].firstPage = std::numeric_limits<RVX::uint32>::max() - 3u;
    EXPECT_FALSE(Contract::ComputeLayerCount(ranges, std::numeric_limits<RVX::uint32>::max()));
    ranges[1].firstPage = 3;
    ranges[1].pageCount = 5;
    EXPECT_FALSE(Contract::ComputeLayerCount(ranges, 32));
    ranges[1].type = RVX::RenderLightType::Directional;
    ranges[1].pageCount = 1;
    EXPECT_FALSE(Contract::ComputeLayerCount(ranges, 32));
}

TEST(LocalShadowAtlasValidation, OneLayerBudgetDoesNotAdmitAnotherLightThroughPadding)
{
    const auto lighting = BuildLightingPlan({
        MakeLocalLight(1, RVX::RenderLightType::Spot, 3, true),
        MakeLocalLight(2, RVX::RenderLightType::Spot, 2, true)});
    RVX::LocalShadowFramePlanRequest request;
    request.atlas = {.pageResolution = 256, .pageCapacity = 1, .pointLightCapacity = 0,
                     .spotLightCapacity = 2,
                     .overflowPolicy = RVX::LocalShadowOverflowPolicy::StableUnshadowedFallback};
    request.atlasGeneration = 17;
    const auto local = RVX::LocalShadowFramePlanBuilder{}.Build(lighting, request);
    ASSERT_TRUE(local.Succeeded()) << local.diagnostic;
    EXPECT_EQ(local.evidence.overflowPageCount, 1u);
    const auto atlas = RVX::LocalShadowAtlasPlanBuilder{}.Build(lighting, local.plan, MakeAtlasRequest());
    ASSERT_TRUE(atlas.Succeeded()) << atlas.diagnostic;
    EXPECT_EQ(atlas.evidence.pageCapacity, 1u);
    EXPECT_EQ(atlas.evidence.physicalLayerCount, 2u);
    EXPECT_EQ(atlas.evidence.pageCount, 1u);
    EXPECT_EQ(atlas.plan.FindPage(1), nullptr);
    EXPECT_EQ(local.plan.FindAllocation(2), nullptr);
}

TEST(LocalShadowAtlasValidation,
     PointPagesUseFixedSixFaceOrderAndRightHandedZeroToOneDepth)
{
    const ShadowPlans plans = BuildRepresentativePlans();
    const RVX::LocalShadowAtlasPlanBuildResult result =
        RVX::LocalShadowAtlasPlanBuilder{}.Build(
            plans.lighting, plans.localShadow, MakeAtlasRequest());
    ASSERT_TRUE(result.Succeeded()) << result.diagnostic;

    const RVX::LocalShadowAllocation* const pointAllocation =
        plans.localShadow.FindAllocation(40);
    ASSERT_NE(nullptr, pointAllocation);
    ASSERT_EQ(1U, pointAllocation->firstPage);
    const std::array<RVX::Vec3, 6> expectedForward = {
        RVX::Vec3(1.0f, 0.0f, 0.0f),
        RVX::Vec3(-1.0f, 0.0f, 0.0f),
        RVX::Vec3(0.0f, 1.0f, 0.0f),
        RVX::Vec3(0.0f, -1.0f, 0.0f),
        RVX::Vec3(0.0f, 0.0f, 1.0f),
        RVX::Vec3(0.0f, 0.0f, -1.0f),
    };

    for (RVX::uint32 face = 0;
         face < RVX::RVX_LOCAL_SHADOW_POINT_PAGE_COUNT;
         ++face)
    {
        const RVX::LocalShadowAtlasPage* const page =
            result.plan.ResolvePage(
                pointAllocation->handle, face,
                result.plan.GetIdentityHash(),
                result.plan.GetAtlasGeneration());
        ASSERT_NE(nullptr, page);
        EXPECT_EQ(pointAllocation->firstPage + face, page->pageIndex);
        EXPECT_EQ(static_cast<RVX::LocalShadowPageProjection>(face),
                  page->projection);
        EXPECT_NEAR(0.0f,
                    RVX::length(page->forward - expectedForward[face]),
                    1.0e-6f);
        EXPECT_NEAR(0.0f,
                    EvaluateDeviceDepth(*page, page->nearPlane),
                    2.0e-4f);
        EXPECT_NEAR(1.0f,
                    EvaluateDeviceDepth(*page, page->farPlane),
                    2.0e-4f);

        const RVX::Vec4 origin =
            page->view * RVX::Vec4(page->lightPosition, 1.0f);
        const RVX::Vec4 forward = page->view * RVX::Vec4(
            page->lightPosition + page->forward, 1.0f);
        EXPECT_NEAR(0.0f, RVX::length(RVX::Vec3(origin)), 1.0e-4f);
        EXPECT_LT(forward.z, 0.0f);
    }
}

TEST(LocalShadowAtlasValidation,
     SpotPageUsesCanonicalBasisConeAndTheSameDepthContract)
{
    const ShadowPlans plans = BuildRepresentativePlans();
    const RVX::LocalShadowAtlasPlanBuildResult result =
        RVX::LocalShadowAtlasPlanBuilder{}.Build(
            plans.lighting, plans.localShadow, MakeAtlasRequest());
    ASSERT_TRUE(result.Succeeded()) << result.diagnostic;

    const RVX::LocalShadowAllocation* const spotAllocation =
        plans.localShadow.FindAllocation(20);
    ASSERT_NE(nullptr, spotAllocation);
    const RVX::LocalShadowAtlasPage* const page = result.plan.ResolvePage(
        spotAllocation->handle, 0, result.plan.GetIdentityHash(),
        result.plan.GetAtlasGeneration());
    ASSERT_NE(nullptr, page);
    EXPECT_EQ(RVX::LocalShadowPageProjection::Spot, page->projection);
    EXPECT_NEAR(0.8f, page->fieldOfViewRadians, 1.0e-6f);
    EXPECT_NEAR(1.0f, RVX::length(page->forward), 1.0e-5f);
    EXPECT_NEAR(1.0f, RVX::length(page->up), 1.0e-5f);
    EXPECT_NEAR(0.0f, RVX::dot(page->forward, page->up), 1.0e-5f);
    EXPECT_NEAR(0.0f,
                EvaluateDeviceDepth(*page, page->nearPlane), 2.0e-4f);
    EXPECT_NEAR(1.0f,
                EvaluateDeviceDepth(*page, page->farPlane), 2.0e-4f);
    EXPECT_EQ(RVX::LocalShadowCoordinateSystem::RightHandedYUp,
              result.plan.GetCoordinateSystem());
    EXPECT_EQ(RVX::LocalShadowDepthConvention::ForwardZeroToOne,
              result.plan.GetDepthConvention());
}

TEST(LocalShadowAtlasValidation,
     ReorderedSourceCandidatesProduceTheSameAtlasAndMatrixIdentity)
{
    std::vector<RVX::LightingLightCandidate> candidates = {
        MakeLocalLight(40, RVX::RenderLightType::Point, 9, true),
        MakeLocalLight(20, RVX::RenderLightType::Spot, 10, true),
        MakeLocalLight(10, RVX::RenderLightType::Spot, 20, false),
    };
    const RVX::LightingFramePlan firstLighting =
        BuildLightingPlan(candidates);
    std::reverse(candidates.begin(), candidates.end());
    const RVX::LightingFramePlan reorderedLighting =
        BuildLightingPlan(candidates);
    const RVX::LocalShadowFramePlan firstLocal =
        BuildLocalShadowPlan(firstLighting);
    const RVX::LocalShadowFramePlan reorderedLocal =
        BuildLocalShadowPlan(reorderedLighting);
    ASSERT_EQ(firstLighting.GetIdentityHash(),
              reorderedLighting.GetIdentityHash());
    ASSERT_EQ(firstLocal.GetIdentityHash(), reorderedLocal.GetIdentityHash());

    const RVX::LocalShadowAtlasPlanBuildResult first =
        RVX::LocalShadowAtlasPlanBuilder{}.Build(
            firstLighting, firstLocal, MakeAtlasRequest());
    const RVX::LocalShadowAtlasPlanBuildResult reordered =
        RVX::LocalShadowAtlasPlanBuilder{}.Build(
            reorderedLighting, reorderedLocal, MakeAtlasRequest());
    ASSERT_TRUE(first.Succeeded()) << first.diagnostic;
    ASSERT_TRUE(reordered.Succeeded()) << reordered.diagnostic;
    EXPECT_EQ(first.plan.GetIdentityHash(), reordered.plan.GetIdentityHash());

    RVX::LocalShadowAtlasPlanRequest pinned = MakeAtlasRequest();
    pinned.expectedIdentityHash = first.plan.GetIdentityHash();
    EXPECT_TRUE(RVX::LocalShadowAtlasPlanBuilder{}
                    .Build(firstLighting, firstLocal, pinned)
                    .Succeeded());
    pinned.nearPlane = 0.2f;
    EXPECT_EQ(RVX::LocalShadowAtlasPlanCode::IdentityMismatch,
              RVX::LocalShadowAtlasPlanBuilder{}
                  .Build(firstLighting, firstLocal, pinned)
                  .code);
}

TEST(LocalShadowAtlasValidation,
     GenerationPlanIdentityAndPageOffsetRejectStaleResolution)
{
    const ShadowPlans plans = BuildRepresentativePlans();
    RVX::LocalShadowAtlasPlanRequest request = MakeAtlasRequest();
    const RVX::LocalShadowAtlasPlanBuildResult result =
        RVX::LocalShadowAtlasPlanBuilder{}.Build(
            plans.lighting, plans.localShadow, request);
    ASSERT_TRUE(result.Succeeded()) << result.diagnostic;

    request.atlasGeneration++;
    EXPECT_EQ(RVX::LocalShadowAtlasPlanCode::AtlasGenerationMismatch,
              RVX::LocalShadowAtlasPlanBuilder{}
                  .Build(plans.lighting, plans.localShadow, request)
                  .code);
    request = MakeAtlasRequest();
    request.expectedLocalShadowPlanIdentity =
        plans.localShadow.GetIdentityHash() + 1;
    EXPECT_EQ(
        RVX::LocalShadowAtlasPlanCode::LocalShadowPlanIdentityMismatch,
        RVX::LocalShadowAtlasPlanBuilder{}
            .Build(plans.lighting, plans.localShadow, request)
            .code);

    const RVX::LocalShadowAllocation* const pointAllocation =
        plans.localShadow.FindAllocation(40);
    ASSERT_NE(nullptr, pointAllocation);
    EXPECT_EQ(nullptr,
              result.plan.ResolvePage(
                  pointAllocation->handle, 0,
                  result.plan.GetIdentityHash() + 1,
                  result.plan.GetAtlasGeneration()));
    EXPECT_EQ(nullptr,
              result.plan.ResolvePage(
                  pointAllocation->handle, 0,
                  result.plan.GetIdentityHash(),
                  result.plan.GetAtlasGeneration() + 1));
    EXPECT_EQ(nullptr,
              result.plan.ResolvePage(
                  pointAllocation->handle,
                  RVX::RVX_LOCAL_SHADOW_POINT_PAGE_COUNT,
                  result.plan.GetIdentityHash(),
                  result.plan.GetAtlasGeneration()));
}

TEST(LocalShadowAtlasValidation,
     RejectsInvalidProjectionInputsUnsupportedConeAndDimensionOverflow)
{
    const ShadowPlans plans = BuildRepresentativePlans();
    RVX::LocalShadowAtlasPlanRequest request = MakeAtlasRequest();
    request.schemaVersion++;
    EXPECT_EQ(RVX::LocalShadowAtlasPlanCode::InvalidSchema,
              RVX::LocalShadowAtlasPlanBuilder{}
                  .Build(plans.lighting, plans.localShadow, request)
                  .code);

    request = MakeAtlasRequest();
    request.nearPlane = 0.0f;
    EXPECT_EQ(
        RVX::LocalShadowAtlasPlanCode::InvalidProjectionConfiguration,
        RVX::LocalShadowAtlasPlanBuilder{}
            .Build(plans.lighting, plans.localShadow, request)
            .code);
    request.nearPlane = 21.0f;
    EXPECT_EQ(RVX::LocalShadowAtlasPlanCode::InvalidClipRange,
              RVX::LocalShadowAtlasPlanBuilder{}
                  .Build(plans.lighting, plans.localShadow, request)
                  .code);

    RVX::LightingLightCandidate wideSpot =
        MakeLocalLight(20, RVX::RenderLightType::Spot, 10, true);
    wideSpot.innerConeRadians = 1.0f;
    wideSpot.outerConeRadians = 2.0f;
    const RVX::LightingFramePlan wideLighting =
        BuildLightingPlan({wideSpot});
    const RVX::LocalShadowFramePlan wideLocal =
        BuildLocalShadowPlan(wideLighting, 256, 1, 1, 1);
    EXPECT_EQ(RVX::LocalShadowAtlasPlanCode::UnsupportedSpotCone,
              RVX::LocalShadowAtlasPlanBuilder{}
                  .Build(wideLighting, wideLocal, MakeAtlasRequest())
                  .code);

    const RVX::LocalShadowFramePlan hugeLocal = BuildLocalShadowPlan(
        plans.lighting,
        std::numeric_limits<RVX::uint32>::max(),
        std::numeric_limits<RVX::uint32>::max(),
        1,
        1);
    EXPECT_EQ(RVX::LocalShadowAtlasPlanCode::ArithmeticOverflow,
              RVX::LocalShadowAtlasPlanBuilder{}
                  .Build(plans.lighting, hugeLocal, MakeAtlasRequest())
                  .code);
}

TEST(LocalShadowAtlasValidation,
     ZeroWorkPlanHasNoTextureAndNeverClaimsGpuExecution)
{
    const RVX::LightingFramePlan lighting = BuildLightingPlan({
        MakeLocalLight(1, RVX::RenderLightType::Point, 1, false),
        MakeLocalLight(2, RVX::RenderLightType::Spot, 1, false),
    });
    const RVX::LocalShadowFramePlan local =
        BuildLocalShadowPlan(lighting, 256, 0, 0, 0);
    const RVX::LocalShadowAtlasPlanBuildResult result =
        RVX::LocalShadowAtlasPlanBuilder{}.Build(
            lighting, local, MakeAtlasRequest());
    ASSERT_TRUE(result.Succeeded()) << result.diagnostic;
    EXPECT_TRUE(result.plan.IsValid());
    EXPECT_TRUE(result.plan.GetPages().empty());
    EXPECT_FALSE(result.plan.GetTextureContract().textureRequired);
    EXPECT_EQ(nullptr, result.plan.GetTextureContract().GetTextureDesc());
    EXPECT_FALSE(result.plan.GetTextureContract()
                     .MakeShaderResourceViewDesc()
                     .has_value());

    const RVX::LocalShadowAtlasExecutionEvidence& evidence =
        result.plan.GetExecutionEvidence();
    EXPECT_TRUE(evidence.cpuPlanReady);
    EXPECT_FALSE(evidence.gpuResourceCreated);
    EXPECT_FALSE(evidence.gpuCommandsRecorded);
    EXPECT_FALSE(evidence.gpuExecuted);
}
