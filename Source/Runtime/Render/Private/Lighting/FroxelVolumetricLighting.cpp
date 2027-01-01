#include "Render/Lighting/FroxelVolumetricLighting.h"

#include "Core/Diagnostics/ContentHash.h"
#include "Render/Lighting/ClusteredLighting.h"
#include "Render/Lighting/LightManager.h"
#include "Render/Passes/RenderPassRecordContext.h"
#include "Render/Pipelines/LightingEffectPipelines.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstddef>

namespace RVX
{
    namespace
    {
        constexpr uint32 RVX_FROXEL_INJECTION_GROUP_SIZE = 4;
        constexpr uint32 RVX_FROXEL_INTEGRATION_GROUP_SIZE = 4;
        constexpr uint32 RVX_FROXEL_COMPOSITE_GROUP_SIZE = 8;

        enum class FroxelStage : uint8
        {
            Injection = 0,
            Integration,
            Temporal,
            Composite,
            Count,
        };

        struct FroxelVolumetricGPUConstants
        {
            Mat4 inverseViewProjection{1.0f};
            float cameraPositionNearPlane[4] = {0.0f, 0.0f, 0.0f, 0.1f};
            float cameraForwardFarPlane[4] = {0.0f, 0.0f, -1.0f, 128.0f};
            float outputSizeInverseOutputSize[4] = {1.0f, 1.0f, 1.0f, 1.0f};
            float gridSizeTilePixels[4] = {1.0f, 1.0f, 1.0f, 1.0f};
            float scattering[4] = {0.0f, 0.0f, 1.0f, 0.0f};
            float heightFogTemporal[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            float shadowFlags[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            FroxelDirectionalShadowConstants directional{};
        };

        static_assert(RVX_MAX_DIRECTIONAL_SHADOW_CASCADES == 4);
        static_assert(offsetof(FroxelVolumetricGPUConstants, directional) == 176);
        static_assert(offsetof(FroxelDirectionalShadowConstants, directionalViewProjections) == 0);
        static_assert(offsetof(FroxelDirectionalShadowConstants, directionalSplitDepths) == 256);
        static_assert(offsetof(FroxelDirectionalShadowConstants, directionalParams) == 272);
        static_assert(sizeof(FroxelVolumetricGPUConstants) == 464);

        [[nodiscard]] uint32 DivideRoundUp(uint32 value, uint32 divisor) noexcept
        {
            return divisor != 0 ? (value + divisor - 1) / divisor : 0;
        }

        [[nodiscard]] bool IsCanonicalHDRScene(const RHITextureDesc& desc,
                                                const RenderOutputExtent& extent) noexcept
        {
            return desc.dimension == RHITextureDimension::Texture2D &&
                   desc.width == extent.width && desc.height == extent.height &&
                   desc.depth == 1 && desc.arraySize == 1 && desc.mipLevels == 1 &&
                   desc.sampleCount == RHISampleCount::Count1 &&
                   desc.format == RHIFormat::RGBA16_FLOAT &&
                   HasFlag(desc.usage, RHITextureUsage::ShaderResource);
        }

        [[nodiscard]] bool IsCanonicalDeviceDepth(const RHITextureDesc& desc,
                                                   const RenderOutputExtent& extent) noexcept
        {
            return desc.dimension == RHITextureDimension::Texture2D &&
                   desc.width == extent.width && desc.height == extent.height &&
                   desc.depth == 1 && desc.arraySize == 1 && desc.mipLevels == 1 &&
                   desc.sampleCount == RHISampleCount::Count1 &&
                   IsDepthFormat(desc.format) &&
                   HasFlag(desc.usage, RHITextureUsage::ShaderResource);
        }

        static_assert(SceneTextures::ExposureStateStride == 48);

        [[nodiscard]] bool IsProducerState(uint64 bytes, uint32 stride, RHIBufferUsage usage) noexcept
        {
            // Reset frames use an upload bootstrap. Subsequent frames use
            // the last presented state. Both have exactly one structured row.
            return bytes == SceneTextures::ExposureStateStride &&
                   stride == SceneTextures::ExposureStateStride &&
                   HasFlag(usage, RHIBufferUsage::Structured) && HasFlag(usage, RHIBufferUsage::ShaderResource);
        }

        [[nodiscard]] bool IsCanonicalShadowTexture(const RHITextureDesc& desc) noexcept
        {
            return desc.dimension == RHITextureDimension::Texture2D &&
                   desc.width != 0 && desc.height != 0 && desc.depth == 1 &&
                   desc.arraySize != 0 && desc.mipLevels == 1 &&
                   desc.sampleCount == RHISampleCount::Count1 &&
                   HasFlag(desc.usage, RHITextureUsage::ShaderResource);
        }

        [[nodiscard]] bool IsValidProjection(const Mat4& matrix) noexcept
        {
            for (uint32 column = 0; column < 4; ++column)
                for (uint32 row = 0; row < 4; ++row)
                    if (!std::isfinite(matrix[column][row]))
                        return false;
            // A fixed epsilon would reject valid large orthographic extents.
            const double determinant = glm::determinant(glm::dmat4(matrix));
            return std::isfinite(determinant) && determinant != 0.0;
        }

        [[nodiscard]] bool CheckShadowTexture(
            const RenderGraph& graph, RGTextureHandle handle, uint32 resolution, uint32 layers,
            bool exactLayers) noexcept
        {
            const auto* desc = graph.GetTextureDesc(handle);
            return handle.IsValid() && !handle.hasSubresourceRange &&
                   handle.graphIdentity == graph.GetGraphIdentity() &&
                   handle.recordingGeneration == graph.GetRecordingGeneration() &&
                   desc && IsCanonicalShadowTexture(*desc) && IsDepthFormat(desc->format) &&
                   HasFlag(desc->usage, RHITextureUsage::DepthStencil) &&
                   desc->width == resolution && desc->height == resolution &&
                   (exactLayers ? desc->arraySize == layers :
                    desc->arraySize >= layers && desc->arraySize <= RVX_MAX_LOCAL_SHADOW_PAGES);
        }

        void HashTexture(uint64& hash, RGTextureHandle handle) noexcept
        {
            Diagnostics::MixContentHashValue(hash, handle.graphIdentity);
            Diagnostics::MixContentHashValue(hash, handle.recordingGeneration);
            Diagnostics::MixContentHashValue(hash, handle.index);
        }

        [[nodiscard]] uint64 DirectionalIdentity(const FroxelVolumetricLightingInputs& inputs) noexcept
        {
            if (!inputs.directionalShadowEnabled)
                return 0;
            uint64 hash = Diagnostics::RVX_DIAGNOSTICS_FNV1A64_OFFSET_BASIS;
            Diagnostics::MixContentHashString(hash, "RVX.VolumetricDirectionalShadow.v2");
            Diagnostics::MixContentHashValue(hash, inputs.lightingPlanIdentity);
            HashTexture(hash, inputs.directionalShadowMap);
            Diagnostics::MixContentHashValue(hash, inputs.directionalResolution);
            const auto mix = [&hash](float32 value)
            {
                Diagnostics::MixContentHashValue(hash, std::bit_cast<uint32>(value));
            };
            for (const auto& matrix : inputs.directional.directionalViewProjections)
                for (uint32 column = 0; column < 4; ++column)
                    for (uint32 row = 0; row < 4; ++row)
                        mix(matrix[column][row]);
            for (uint32 i = 0; i < 4; ++i)
            {
                mix(inputs.directional.directionalSplitDepths[i]);
                mix(inputs.directional.directionalParams[i]);
            }
            return hash ? hash : 1;
        }

        [[nodiscard]] uint64 LocalIdentity(const FroxelVolumetricLightingInputs& inputs) noexcept
        {
            if (!inputs.localShadowEnabled)
                return 0;
            uint64 hash = Diagnostics::RVX_DIAGNOSTICS_FNV1A64_OFFSET_BASIS;
            Diagnostics::MixContentHashString(hash, "RVX.VolumetricLocalShadow.v2");
            Diagnostics::MixContentHashValue(hash, inputs.lightingPlanIdentity);
            Diagnostics::MixContentHashValue(hash, inputs.localPlanIdentity);
            Diagnostics::MixContentHashValue(hash, inputs.localAtlasIdentity);
            Diagnostics::MixContentHashValue(hash, inputs.localAtlasGeneration);
            Diagnostics::MixContentHashValue(hash, inputs.localPageCount);
            Diagnostics::MixContentHashValue(hash, inputs.localResolution);
            HashTexture(hash, inputs.localShadowAtlas);
            return hash ? hash : 1;
        }

        [[nodiscard]] RGTextureViewHandle DeclareComputeSRV(
            RenderGraphBuilder& builder,
            RGTextureHandle texture,
            RHITextureAspect aspect,
            const char* debugName)
        {
            const RHITextureDesc* const desc = builder.GetTextureDesc(texture);
            if (!texture.IsValid() || desc == nullptr)
            {
                return {};
            }
            RHITextureViewDesc viewDesc;
            viewDesc.format = desc->format;
            viewDesc.dimension = desc->dimension;
            viewDesc.subresourceRange = RHISubresourceRange::All();
            viewDesc.subresourceRange.aspect = aspect;
            viewDesc.type = RHITextureViewType::ShaderResource;
            viewDesc.debugName = debugName;
            return builder.Read(
                builder.CreateTextureView(texture, viewDesc),
                MakeRGAccessDesc(RHIResourceState::ShaderResource,
                                 RHIShaderStage::Compute));
        }

        [[nodiscard]] RGTextureViewHandle DeclareComputeUAV(
            RenderGraphBuilder& builder,
            RGTextureHandle texture,
            const char* debugName)
        {
            const RHITextureDesc* const desc = builder.GetTextureDesc(texture);
            if (!texture.IsValid() || desc == nullptr)
            {
                return {};
            }
            RHITextureViewDesc viewDesc;
            viewDesc.format = desc->format;
            viewDesc.dimension = desc->dimension;
            viewDesc.subresourceRange = RHISubresourceRange::All();
            viewDesc.type = RHITextureViewType::UnorderedAccess;
            viewDesc.debugName = debugName;
            return builder.Write(
                builder.CreateTextureView(texture, viewDesc),
                MakeRGAccessDesc(RHIResourceState::UnorderedAccess,
                                 RHIShaderStage::Compute,
                                 RHIDiscardIntent::Discard));
        }

        [[nodiscard]] FroxelVolumetricGPUConstants BuildConstants(
            const ViewData& view,
            const VolumetricLightingFramePlan& plan,
            const FroxelDirectionalShadowConstants& directional,
            bool temporalHistoryUsed,
            bool reverseZ) noexcept
        {
            const FroxelGridMetadata& grid = plan.GetFroxelGrid();
            const RenderVolumetricLightingSettings& settings = plan.GetSettings();
            FroxelVolumetricGPUConstants constants;
            constants.inverseViewProjection = view.inverseJitteredViewProjectionMatrix;
            constants.cameraPositionNearPlane[0] = view.cameraPosition.x;
            constants.cameraPositionNearPlane[1] = view.cameraPosition.y;
            constants.cameraPositionNearPlane[2] = view.cameraPosition.z;
            constants.cameraPositionNearPlane[3] = std::max(view.nearPlane, 0.001f);
            constants.cameraForwardFarPlane[0] = view.cameraForward.x;
            constants.cameraForwardFarPlane[1] = view.cameraForward.y;
            constants.cameraForwardFarPlane[2] = view.cameraForward.z;
            constants.cameraForwardFarPlane[3] =
                std::max(settings.maxDistanceMeters, constants.cameraPositionNearPlane[3] + 0.001f);
            constants.outputSizeInverseOutputSize[0] =
                static_cast<float32>(grid.outputExtent.width);
            constants.outputSizeInverseOutputSize[1] =
                static_cast<float32>(grid.outputExtent.height);
            constants.outputSizeInverseOutputSize[2] =
                1.0f / constants.outputSizeInverseOutputSize[0];
            constants.outputSizeInverseOutputSize[3] =
                1.0f / constants.outputSizeInverseOutputSize[1];
            constants.gridSizeTilePixels[0] = static_cast<float32>(grid.froxelWidth);
            constants.gridSizeTilePixels[1] = static_cast<float32>(grid.froxelHeight);
            constants.gridSizeTilePixels[2] = static_cast<float32>(grid.depthSliceCount);
            constants.gridSizeTilePixels[3] = static_cast<float32>(grid.tileSizePixels);
            constants.scattering[0] = settings.density;
            constants.scattering[1] = settings.anisotropy;
            constants.scattering[2] = settings.maxDistanceMeters;
            constants.scattering[3] = settings.temporalBlend;
            constants.heightFogTemporal[0] = settings.heightFogBaseMeters;
            constants.heightFogTemporal[1] = settings.heightFogFalloffPerMeter;
            constants.heightFogTemporal[2] = static_cast<float32>(
                plan.GetFrameIdentity().frameSequence & 0xffffffffull);
            constants.heightFogTemporal[3] = temporalHistoryUsed ? 1.0f : 0.0f;
            constants.shadowFlags[0] =
                plan.GetInputReadiness().directionalShadowRequired ? 1.0f : 0.0f;
            constants.shadowFlags[1] =
                plan.GetInputReadiness().localShadowRequired ? 1.0f : 0.0f;
            constants.shadowFlags[2] = reverseZ ? 1.0f : 0.0f;
            constants.shadowFlags[3] = static_cast<float32>(
                static_cast<uint32>(plan.GetHistoryResetReasons()));
            constants.directional = directional;
            return constants;
        }

        [[nodiscard]] RGConstantRange CreateAndUploadConstants(
            const RenderGraphPassContext& context,
            IRHIDevice& device,
            const FroxelVolumetricGPUConstants& constants)
        {
            return context.UploadConstants(device, &constants, sizeof(constants), "FroxelVolumetricConstants");
        }
    } // namespace

    bool FroxelVolumetricLightingInputs::BindProducerExposure(
        const RenderGraph& graph, const ViewData& view, const VolumetricLightingFramePlan& plan) noexcept
    {
        exposureState = {};
        exposureMetadata = {};
        exposureStateContentHash = 0;
        if (!plan.IsValid())
            return false;
        if (plan.IsIdentityOutput())
            return true;
        exposureState = view.exposureState;
        exposureMetadata = {view.exposureStateSchemaVersion, view.exposureStateStride,
                            view.exposureStateMode, view.exposureStateConfigurationHash};
        exposureStateContentHash = view.exposureStateContentHash;
        if (MatchesProducerExposure(graph, view, plan))
            return true;
        exposureState = {};
        exposureMetadata = {};
        exposureStateContentHash = 0;
        return false;
    }

    bool FroxelVolumetricLightingInputs::MatchesProducerExposure(
        const RenderGraph& graph, const ViewData& view, const VolumetricLightingFramePlan& plan) const noexcept
    {
        if (!plan.IsValid())
            return false;
        if (plan.IsIdentityOutput())
            return !exposureState.IsValid() && !exposureStateContentHash &&
                   exposureMetadata == SceneTextures::ExposureStateMetadata{};

        const auto& source = view.exposureState;
        if (view.frameNumber != plan.GetFrameIdentity().frameSequence ||
            !source.IsValid() || source.hasRange || source.rangeOffset || source.rangeSize != RVX_WHOLE_SIZE ||
            !exposureState.IsValid() || exposureState.hasRange || exposureState.rangeOffset ||
            exposureState.rangeSize != RVX_WHOLE_SIZE || exposureState.index != source.index ||
            source.graphIdentity != graph.GetGraphIdentity() ||
            source.recordingGeneration != graph.GetRecordingGeneration() ||
            exposureState.graphIdentity != source.graphIdentity ||
            exposureState.recordingGeneration != source.recordingGeneration ||
            !exposureMetadata.IsValid() || exposureMetadata.schemaVersion != view.exposureStateSchemaVersion ||
            exposureMetadata.stride != view.exposureStateStride || exposureMetadata.mode != view.exposureStateMode ||
            exposureMetadata.configurationHash != view.exposureStateConfigurationHash ||
            !exposureStateContentHash || exposureStateContentHash != view.exposureStateContentHash)
            return false;
        for (const auto buffer : {lightConstants, pointLights, spotLights, clusterConstants, clusterData, clusterLightIndices})
            if (buffer.IsValid() && buffer.index == source.index)
                return false;
        const auto* desc = graph.GetBufferDesc(exposureState);
        return desc && IsProducerState(desc->size, desc->stride, desc->usage);
    }

    bool FroxelVolumetricLightingInputs::BindShadowSources(
        const LightingFramePlan& lighting, const RenderPassRecordIdentity& identity,
        const ViewData& view, const DirectionalShadowRecordOutput& csm,
        const LocalShadowOutputs& local, VolumetricLightingFramePlanRequest& request) noexcept
    {
        directionalShadowEnabled = localShadowEnabled = false;
        directionalShadowMap = localShadowAtlas = {};
        directional = {};
        directionalResolution = localPageCount = localResolution = 0;
        localPlanIdentity = localAtlasIdentity = localAtlasGeneration = 0;
        request.directionalShadowReady = request.localShadowReady = false;
        request.directionalShadowIdentityHash = request.localShadowIdentityHash = 0;
        lightingPlanIdentity = lighting.GetIdentityHash();
        if (!lighting.IsValid() || !identity.IsValid() || !identity.Matches(*identity.graph) ||
            identity.frameSequence != request.frameIdentity.frameSequence ||
            request.frameIdentity != lighting.GetFrameIdentity() || request.viewIdentity != lighting.GetViewIdentity() ||
            (request.expectedLightingPlanIdentity && request.expectedLightingPlanIdentity != lightingPlanIdentity))
            return false;

        const auto& settings = request.settings;
        if (!settings.enabled || settings.density == 0.0f)
            return true;
        const auto* sun = lighting.GetPrimaryDirectionalLight();
        const bool needsSun = settings.enableDirectionalShadowing && sun && sun->castsShadows;
        const auto& lights = lighting.GetLocalLights();
        const bool needsLocal = settings.enableLocalShadowing &&
            std::any_of(lights.begin(), lights.end(), [](const auto& light) { return light.castsShadows; });
        FroxelDirectionalShadowConstants frozen;
        if (needsSun)
        {
            const auto& expected = lighting.GetCSMRequest();
            if (!expected.requested || !expected.inputsReady || !csm.enabled ||
                !csm.IsCompatibleWith(identity, lightingPlanIdentity) ||
                csm.cascadeViewProjections.size() != expected.cascadeCount ||
                !std::isfinite(view.nearPlane) || view.nearPlane <= 0.0f ||
                !std::isfinite(view.farPlane) || view.farPlane <= view.nearPlane ||
                !std::isfinite(csm.shadowBias) ||
                !std::isfinite(csm.cascadeBlendRatio) || csm.cascadeBlendRatio < 0.0f ||
                csm.cascadeBlendRatio > 1.0f ||
                !CheckShadowTexture(*identity.graph, csm.shadowMap, csm.shadowMapSize,
                    std::max(RVX_MIN_DIRECTIONAL_SHADOW_ARRAY_LAYERS, expected.cascadeCount), true))
                return false;
            // Share the surface path's normalized-split conversion and original
            // matrices. Never rescale the splits to the fog distance or flip Y.
            ViewData resolved{};
            resolved.nearPlane = view.nearPlane;
            resolved.farPlane = view.farPlane;
            if (!ResolveDirectionalShadowViewData(resolved, csm, identity, lightingPlanIdentity))
                return false;
            float32 previous = std::max(0.001f, view.nearPlane);
            for (uint32 i = 0; i < expected.cascadeCount; ++i)
            {
                const auto& matrix = resolved.directionalShadowViewProjections[i];
                const float32 split = resolved.directionalShadowCascadeSplits[i];
                const float32 normalized = csm.cascadeSplitDepths[i];
                if (!IsValidProjection(matrix) || !std::isfinite(split) || !(split > previous) ||
                    !(normalized > 0.0f && normalized <= 1.0f))
                    return false;
                frozen.directionalViewProjections[i] = matrix;
                frozen.directionalSplitDepths[i] = split;
                previous = split;
            }
            // RenderFrameValidation accepts finite signed biases. Match the
            // surface receiver's nonnegative value before hashing and upload.
            frozen.directionalParams = Vec4(static_cast<float32>(expected.cascadeCount),
                                             std::max(0.0f, csm.shadowBias), csm.cascadeBlendRatio, 0.0f);
        }
        if (needsLocal)
        {
            const RenderGraphBlackboardProvenance provenance{
                identity.graphIdentity, identity.graphRecordingGeneration, identity.frameSequence,
                identity.viewOrdinal, identity.recordEpoch};
            if (!local.requested || !local.IsValid() || local.provenance != provenance ||
                local.frameIdentity != request.frameIdentity || local.viewIdentity != request.viewIdentity ||
                local.lightingPlanIdentity != lightingPlanIdentity ||
                !CheckShadowTexture(*identity.graph, local.depthAtlas, local.pageResolution,
                                    std::max(2u, local.pageCount), false) ||
                (needsSun && local.depthAtlas.index == csm.shadowMap.index))
                return false;
        }
        if (needsSun)
        {
            directionalShadowEnabled = true;
            directionalShadowMap = csm.shadowMap;
            directionalResolution = csm.shadowMapSize;
            directional = frozen;
        }
        if (needsLocal)
        {
            localShadowEnabled = true;
            localShadowAtlas = local.depthAtlas;
            localPageCount = local.pageCount;
            localResolution = local.pageResolution;
            localPlanIdentity = local.localShadowPlanIdentity;
            localAtlasIdentity = local.atlasPlanIdentity;
            localAtlasGeneration = local.atlasGeneration;
        }
        request.directionalShadowReady = directionalShadowEnabled;
        request.localShadowReady = localShadowEnabled;
        request.directionalShadowIdentityHash = DirectionalIdentity(*this);
        request.localShadowIdentityHash = LocalIdentity(*this);
        return true;
    }

    bool FroxelVolumetricLightingInputs::MatchesShadowPlan(
        const RenderGraph& graph, const VolumetricLightingFramePlan& plan) const noexcept
    {
        const auto& ready = plan.GetInputReadiness();
        if (lightingPlanIdentity != plan.GetLightingPlanIdentity() ||
            directionalShadowEnabled != ready.directionalShadowRequired ||
            localShadowEnabled != ready.localShadowRequired ||
            DirectionalIdentity(*this) != ready.directionalShadowIdentityHash ||
            LocalIdentity(*this) != ready.localShadowIdentityHash)
            return false;
        const Vec4 params = directional.directionalParams;
        if (directionalShadowEnabled)
        {
            if (!(params.x >= 1.0f && params.x <= 4.0f) || params.x != std::floor(params.x) ||
                !std::isfinite(params.y) || params.y < 0.0f ||
                !(params.z >= 0.0f && params.z <= 1.0f) || params.w != 0.0f ||
                !CheckShadowTexture(graph, directionalShadowMap, directionalResolution,
                    std::max(RVX_MIN_DIRECTIONAL_SHADOW_ARRAY_LAYERS, static_cast<uint32>(params.x)), true))
                return false;
        }
        else if (directionalShadowMap.IsValid() || directionalResolution || params != Vec4(0.0f))
            return false;
        float32 previous = 0;
        for (uint32 i = 0; i < 4; ++i)
        {
            const auto& matrix = directional.directionalViewProjections[i];
            const float32 depth = directional.directionalSplitDepths[i];
            if (i < static_cast<uint32>(params.x))
            {
                if (!IsValidProjection(matrix) || !std::isfinite(depth) || depth <= previous)
                    return false;
                previous = depth;
            }
            else if (matrix != Mat4(0.0f) || depth != 0.0f)
                return false;
        }
        if (!localShadowEnabled)
            return !localShadowAtlas.IsValid() && !localPageCount && !localResolution &&
                   !localPlanIdentity && !localAtlasIdentity && !localAtlasGeneration;
        return localPlanIdentity && localAtlasIdentity && localAtlasGeneration && localPageCount &&
               (!directionalShadowEnabled || localShadowAtlas.index != directionalShadowMap.index) &&
               CheckShadowTexture(graph, localShadowAtlas, localResolution, std::max(2u, localPageCount), false);
    }

    struct FroxelVolumetricLightingExecutionState
    {
        std::atomic<uint32> completedPassCount{0};
        std::atomic<uint64> producerInstanceId{0};
        uint64 producerContentHash = 0;
        std::array<std::atomic_bool, static_cast<size_t>(FroxelStage::Count)>
            stageRecorded{};
        std::atomic_bool failed{false};
        RenderViewHistoryIdentity candidateIdentity{};
        uint64 planIdentity = 0;
    };

    namespace
    {
        struct FroxelStageGraphData
        {
            FroxelStage stage = FroxelStage::Injection;
            RGTextureHandle deviceDepth{};
            RGTextureHandle directionalShadow{};
            RGTextureHandle localShadow{};
            RGTextureHandle froxelInput{};
            RGTextureHandle froxelHistory{};
            RGTextureHandle froxelOutput{};
            RGTextureHandle hdrInput{};
            RGTextureHandle hdrOutput{};
            RGBufferHandle lightConstants{};
            RGBufferHandle pointLights{};
            RGBufferHandle spotLights{};
            RGBufferHandle clusterConstants{};
            RGBufferHandle clusterData{};
            RGBufferHandle clusterLightIndices{};
            RGBufferHandle exposureState{};
            uint64 exposureStateContentHash = 0;
            RGTextureViewHandle deviceDepthView{};
            RGTextureViewHandle directionalShadowView{};
            RGTextureViewHandle localShadowView{};
            RGTextureViewHandle froxelInputView{};
            RGTextureViewHandle froxelHistoryView{};
            RGTextureViewHandle froxelOutputView{};
            RGTextureViewHandle hdrInputView{};
            RGTextureViewHandle hdrOutputView{};
            FrozenFrameLightResources frozenLightResources{};
            RHITextureRef froxelInputOwner;
            RHITextureRef froxelHistoryOwner;
            RHITextureRef froxelOutputOwner;
            RHITextureRef neutralShadowOwner;
            RHISamplerRef sampler;
            LightingEffectPipelineBinding pipelineBinding;
            IRHIDevice* device = nullptr;
            FroxelVolumetricGPUConstants constants{};
            std::shared_ptr<FroxelVolumetricLightingExecutionState> executionState{};
            bool inputsDeclared = false;
        };

        [[nodiscard]] bool AreExactFrozenBuffers(
            const FroxelStageGraphData& data,
            RenderGraphPassContext& context) noexcept
        {
            return context.GetBuffer(data.lightConstants) ==
                       data.frozenLightResources.lightConstantsBuffer.Get() &&
                   context.GetBuffer(data.pointLights) ==
                       data.frozenLightResources.pointLightsBuffer.Get() &&
                   context.GetBuffer(data.spotLights) ==
                       data.frozenLightResources.spotLightsBuffer.Get() &&
                   context.GetBuffer(data.clusterConstants) ==
                       data.frozenLightResources.clusterConstantsBuffer.Get() &&
                   context.GetBuffer(data.clusterData) ==
                       data.frozenLightResources.clusterBuffer.Get() &&
                   context.GetBuffer(data.clusterLightIndices) ==
                       data.frozenLightResources.clusterLightIndexBuffer.Get();
        }

        void MarkStageFailed(const FroxelStageGraphData& data,
                             RenderGraphPassContext& context,
                             const char* diagnostic)
        {
            if (data.executionState)
            {
                data.executionState->failed.store(true, std::memory_order_relaxed);
            }
            context.MarkExecutionFailed(diagnostic);
        }

        void RecordFroxelStage(const FroxelStageGraphData& data,
                               RenderGraphPassContext& context)
        {
            if (!data.inputsDeclared || !data.executionState || !data.device ||
                !data.pipelineBinding.IsComplete() || !data.sampler ||
                !AreExactFrozenBuffers(data, context))
            {
                MarkStageFailed(data, context,
                                "Froxel volumetric stage lost sealed graph dependencies");
                return;
            }

            RHIBuffer* const producer = context.GetBuffer(data.exposureState);
            if (!producer || !data.exposureStateContentHash ||
                data.exposureStateContentHash != data.executionState->producerContentHash ||
                !IsProducerState(producer->GetSize(), producer->GetStride(), producer->GetUsage()))
            {
                MarkStageFailed(data, context, "Froxel stage lost the sealed HDR producer exposure");
                return;
            }
            // The four closed descriptor sets must all resolve the same physical
            // producer, even if the callbacks record on different workers.
            const uint64 instance = producer->GetResourceInstanceId().value;
            uint64 seen = 0;
            if (!instance || (!data.executionState->producerInstanceId.compare_exchange_strong(
                    seen, instance, std::memory_order_relaxed) && seen != instance))
            {
                MarkStageFailed(data, context, "Froxel stages disagree on the exposure buffer");
                return;
            }

            RHITextureView* const depth = context.GetTextureView(data.deviceDepthView);
            RHITextureView* const directionalShadow =
                context.GetTextureView(data.directionalShadowView);
            RHITextureView* const localShadow = context.GetTextureView(data.localShadowView);
            RHITextureView* const froxelInput = context.GetTextureView(data.froxelInputView);
            RHITextureView* const froxelHistory = context.GetTextureView(data.froxelHistoryView);
            RHITextureView* const froxelOutput = context.GetTextureView(data.froxelOutputView);
            RHITextureView* const hdrInput = context.GetTextureView(data.hdrInputView);
            RHITextureView* const hdrOutput = context.GetTextureView(data.hdrOutputView);
            if (depth == nullptr || directionalShadow == nullptr ||
                localShadow == nullptr || froxelInput == nullptr ||
                froxelHistory == nullptr || froxelOutput == nullptr ||
                hdrInput == nullptr || hdrOutput == nullptr ||
                !data.froxelHistoryOwner || !data.neutralShadowOwner)
            {
                MarkStageFailed(data, context,
                                "Froxel volumetric stage could not resolve required RHI views");
                return;
            }

            const RGConstantRange constants = CreateAndUploadConstants(context, *data.device, data.constants);
            if (!constants)
            {
                MarkStageFailed(data, context,
                                "Froxel volumetric stage could not upload constants");
                return;
            }

            RHIDescriptorSetDesc descriptorDesc;
            descriptorDesc.layout = data.pipelineBinding.setLayout.Get();
            descriptorDesc.debugName = "FroxelVolumetricLightingDescriptorSet";
            descriptorDesc.BindBuffer(0, constants.buffer, constants.offset, constants.size);
            descriptorDesc.BindTexture(1, depth);
            descriptorDesc.BindTexture(2, directionalShadow);
            descriptorDesc.BindTexture(3, localShadow);
            descriptorDesc.BindBuffer(4,
                                      data.frozenLightResources.lightConstantsBuffer.Get());
            descriptorDesc.BindBuffer(5,
                                      data.frozenLightResources.pointLightsBuffer.Get());
            descriptorDesc.BindBuffer(6,
                                      data.frozenLightResources.spotLightsBuffer.Get());
            descriptorDesc.BindBuffer(7,
                                      data.frozenLightResources.clusterConstantsBuffer.Get());
            descriptorDesc.BindBuffer(8,
                                      data.frozenLightResources.clusterBuffer.Get());
            descriptorDesc.BindBuffer(9,
                                      data.frozenLightResources.clusterLightIndexBuffer.Get());
            descriptorDesc.BindTexture(10, froxelInput);
            descriptorDesc.BindTexture(11, froxelHistory);
            descriptorDesc.BindTexture(12, froxelOutput);
            descriptorDesc.BindTexture(13, hdrOutput);
            descriptorDesc.BindTexture(14, hdrInput);
            descriptorDesc.BindSampler(15, data.sampler.Get());
            // Only the composite shader consumes t16. Integration and history
            // stay scene-linear, with the same fully populated layout.
            descriptorDesc.BindBuffer(16, producer);
            RHIDescriptorSetRef descriptorSet =
                data.device->CreateDescriptorSet(descriptorDesc);
            const auto retainOptional = [&context](const Ref<RefCounted>& resource)
            {
                return !resource || context.RetainSubmissionResource(resource);
            };
            if (!descriptorSet || !descriptorSet->IsReadyForBinding(data.pipelineBinding.setLayout.Get()) ||
                !context.RetainSubmissionResource(Ref<RefCounted>(descriptorSet)) ||
                !context.RetainSubmissionResource(Ref<RefCounted>(producer)) ||
                !data.pipelineBinding.RetainForSubmission(context) ||
                !context.RetainSubmissionResource(Ref<RefCounted>(data.sampler)) ||
                !retainOptional(Ref<RefCounted>(data.froxelInputOwner)) ||
                !context.RetainSubmissionResource(Ref<RefCounted>(data.froxelHistoryOwner)) ||
                !retainOptional(Ref<RefCounted>(data.froxelOutputOwner)) ||
                !context.RetainSubmissionResource(Ref<RefCounted>(data.neutralShadowOwner)) ||
                !context.RetainSubmissionResource(
                    Ref<RefCounted>(data.frozenLightResources.lightConstantsBuffer)) ||
                !context.RetainSubmissionResource(
                    Ref<RefCounted>(data.frozenLightResources.pointLightsBuffer)) ||
                !context.RetainSubmissionResource(
                    Ref<RefCounted>(data.frozenLightResources.spotLightsBuffer)) ||
                !context.RetainSubmissionResource(
                    Ref<RefCounted>(data.frozenLightResources.clusterConstantsBuffer)) ||
                !context.RetainSubmissionResource(
                    Ref<RefCounted>(data.frozenLightResources.clusterBuffer)) ||
                !context.RetainSubmissionResource(
                    Ref<RefCounted>(data.frozenLightResources.clusterLightIndexBuffer)))
            {
                MarkStageFailed(data, context,
                                "Froxel volumetric stage could not retain recording resources");
                return;
            }

            uint32 groupsX = 0;
            uint32 groupsY = 0;
            uint32 groupsZ = 0;
            const uint32 froxelWidth = static_cast<uint32>(data.constants.gridSizeTilePixels[0]);
            const uint32 froxelHeight = static_cast<uint32>(data.constants.gridSizeTilePixels[1]);
            const uint32 froxelDepth = static_cast<uint32>(data.constants.gridSizeTilePixels[2]);
            if (data.stage == FroxelStage::Integration)
            {
                groupsX = DivideRoundUp(froxelWidth, RVX_FROXEL_INTEGRATION_GROUP_SIZE);
                groupsY = DivideRoundUp(froxelHeight, RVX_FROXEL_INTEGRATION_GROUP_SIZE);
                groupsZ = 1;
            }
            else if (data.stage == FroxelStage::Composite)
            {
                groupsX = DivideRoundUp(
                    static_cast<uint32>(data.constants.outputSizeInverseOutputSize[0]),
                    RVX_FROXEL_COMPOSITE_GROUP_SIZE);
                groupsY = DivideRoundUp(
                    static_cast<uint32>(data.constants.outputSizeInverseOutputSize[1]),
                    RVX_FROXEL_COMPOSITE_GROUP_SIZE);
                groupsZ = 1;
            }
            else
            {
                groupsX = DivideRoundUp(froxelWidth, RVX_FROXEL_INJECTION_GROUP_SIZE);
                groupsY = DivideRoundUp(froxelHeight, RVX_FROXEL_INJECTION_GROUP_SIZE);
                groupsZ = DivideRoundUp(froxelDepth, RVX_FROXEL_INJECTION_GROUP_SIZE);
            }
            if (groupsX == 0 || groupsY == 0 || groupsZ == 0)
            {
                MarkStageFailed(data, context,
                                "Froxel volumetric stage computed an empty dispatch");
                return;
            }

            RHICommandContext& commands = context.Commands();
            commands.SetPipeline(data.pipelineBinding.pipeline.Get());
            commands.SetDescriptorSet(0, descriptorSet.Get());
            commands.Dispatch(groupsX, groupsY, groupsZ);
            data.executionState->stageRecorded[static_cast<size_t>(data.stage)].store(
                true, std::memory_order_relaxed);
            data.executionState->completedPassCount.fetch_add(1,
                                                               std::memory_order_relaxed);
        }
    } // namespace

    FroxelVolumetricLighting::~FroxelVolumetricLighting()
    {
        Shutdown();
    }

    void FroxelVolumetricLighting::SetPipelineCache(PipelineCache* pipelineCache) noexcept
    {
        const IRHIDevice* const nextDevice =
            pipelineCache != nullptr ? pipelineCache->GetDevice() : nullptr;
        if (m_device != nextDevice)
        {
            ResetHistory();
            m_historyTextures[0].Reset();
            m_historyTextures[1].Reset();
            m_neutralShadowTexture.Reset();
            m_linearClampSampler.Reset();
            m_historyWidth = 0;
            m_historyHeight = 0;
            m_historyDepth = 0;
            m_device = const_cast<IRHIDevice*>(nextDevice);
        }
        m_pipelineCache = pipelineCache;
    }

    bool FroxelVolumetricLighting::EnsurePipelineResources()
    {
        if (m_pipelineCache == nullptr || !m_pipelineCache->IsInitialized() ||
            m_pipelineCache->GetDevice() == nullptr)
        {
            RecordFailure("Froxel volumetric lighting requires an initialized PipelineCache");
            return false;
        }
        m_device = m_pipelineCache->GetDevice();
        if (!m_device->GetCapabilities().supportsComputePipeline)
        {
            RecordFailure("Froxel volumetric lighting requires native compute-pipeline support");
            return false;
        }
        auto* pipelines = m_pipelineCache->GetLightingEffectPipelines();
        if (pipelines == nullptr ||
            pipelines->AcquireFroxelPipeline(FroxelPipelineStage::Injection) == nullptr ||
            !pipelines->IsFroxelReady())
        {
            RecordFailure(m_pipelineCache->GetLastError().empty()
                              ? "Froxel volumetric cooked compute programs are unavailable"
                              : m_pipelineCache->GetLastError().c_str());
            return false;
        }
        if (!m_linearClampSampler)
        {
            RHISamplerDesc samplerDesc = RHISamplerDesc::LinearClamp();
            samplerDesc.debugName = "FroxelVolumetricLinearClamp";
            m_linearClampSampler = m_device->CreateSampler(samplerDesc);
            if (!m_linearClampSampler)
            {
                RecordFailure("Froxel volumetric lighting could not create its 3D sampler");
                return false;
            }
        }
        if (!m_neutralShadowTexture)
        {
            RHITextureDesc shadowDesc = RHITextureDesc::Texture2D(
                1, 1, RHIFormat::R32_FLOAT, RHITextureUsage::ShaderResource);
            // Keep an array-shaped resource so disabled branches satisfy the
            // Texture2DArray descriptor type without sampling a 2D alias.
            shadowDesc.arraySize = 2;
            shadowDesc.debugName = "FroxelVolumetricNeutralShadowArray";
            m_neutralShadowTexture = m_device->CreateTexture(shadowDesc);
            m_neutralShadowAccess = {};
            if (!m_neutralShadowTexture)
            {
                RecordFailure("Froxel volumetric lighting could not create neutral shadow fallback");
                return false;
            }
        }
        m_unsupportedReason.clear();
        return true;
    }

    bool FroxelVolumetricLighting::EnsureHistoryResources(
        const FroxelGridMetadata& grid)
    {
        if (m_device == nullptr || !grid.IsValid())
        {
            return false;
        }
        const bool matches = m_historyTextures[0] && m_historyTextures[1] &&
            m_historyWidth == grid.froxelWidth &&
            m_historyHeight == grid.froxelHeight &&
            m_historyDepth == grid.depthSliceCount;
        if (matches)
        {
            return true;
        }

        ResetHistory();
        m_historyAccess = {};
        m_historyTextures[0].Reset();
        m_historyTextures[1].Reset();
        RHITextureDesc desc = RHITextureDesc::Texture2D(
            grid.froxelWidth, grid.froxelHeight, RHIFormat::RGBA16_FLOAT,
            RHITextureUsage::ShaderResource | RHITextureUsage::UnorderedAccess);
        desc.dimension = RHITextureDimension::Texture3D;
        desc.depth = grid.depthSliceCount;
        desc.arraySize = 1;
        desc.mipLevels = 1;
        desc.debugName = "FroxelVolumetricHistory0";
        m_historyTextures[0] = m_device->CreateTexture(desc);
        desc.debugName = "FroxelVolumetricHistory1";
        m_historyTextures[1] = m_device->CreateTexture(desc);
        if (!m_historyTextures[0] || !m_historyTextures[1])
        {
            m_historyTextures[0].Reset();
            m_historyTextures[1].Reset();
            return false;
        }
        m_historyWidth = grid.froxelWidth;
        m_historyHeight = grid.froxelHeight;
        m_historyDepth = grid.depthSliceCount;
        return true;
    }

    bool FroxelVolumetricLighting::IsCandidateIdentityCompatible(
        const VolumetricLightingFramePlan& plan,
        const RenderViewHistoryIdentity& candidate) const noexcept
    {
        return candidate.IsValid() && candidate.previousFrame == plan.GetFrameIdentity() &&
               candidate.view == plan.GetViewIdentity() &&
               candidate.extent == plan.GetFroxelGrid().outputExtent;
    }

    uint64 FroxelVolumetricLighting::HistoryPolicy(const VolumetricLightingFramePlan& plan) noexcept
    {
        // Graph handles and plan identities are per-frame, unlike the settings
        // and effective shadow branches which must match the committed medium.
        uint64 hash = plan.GetSettingsHash();
        Diagnostics::MixContentHashValue(hash, static_cast<uint64>(plan.GetQuality()));
        Diagnostics::MixContentHashValue(hash, plan.GetInputReadiness().directionalShadowRequired);
        Diagnostics::MixContentHashValue(hash, plan.GetInputReadiness().localShadowRequired);
        return hash ? hash : 1;
    }

    bool FroxelVolumetricLighting::HasCompatibleHistoryPolicy(
        const VolumetricLightingFramePlan& plan) const noexcept
    {
        return m_historyValid && !plan.IsIdentityOutput() && plan.IsValid() &&
               m_committedHistoryPolicy == HistoryPolicy(plan);
    }

    bool FroxelVolumetricLighting::IsCommittedHistoryCompatible(
        const VolumetricLightingFramePlan& plan,
        const FroxelVolumetricLightingInputs& inputs) const noexcept
    {
        if (!plan.UsesTemporalHistory())
        {
            return !inputs.historyAvailable;
        }
        return inputs.historyAvailable && HasCompatibleHistoryPolicy(plan) &&
               m_committedHistoryIdentity == plan.GetHistoryIdentity() &&
               plan.GetHistoryResetReasons() == RenderHistoryResetReason::None;
    }

    void FroxelVolumetricLighting::RecordFailure(const char* diagnostic) noexcept
    {
        m_unsupportedReason = diagnostic != nullptr ? diagnostic : "Unknown froxel volumetric failure";
        m_lastStats.failureDiagnostic = m_unsupportedReason;
    }

    void FroxelVolumetricLighting::ExportPersistentTextures(
        RenderGraphBuilder& builder, RGTextureHandle historyRead, RGTextureHandle historyWrite,
        RGTextureHandle neutralShadow, bool usesNeutralShadow)
    {
        // The next frame may need a graphics-only plan for its first TLAS.
        // Export both histories, including an abandoned read generation. An
        // imported neutral image participates even when its shadow is disabled.
        // RenderGraph owns the actual release and terminal Graphics acquire.
        builder.SetExportState(historyRead, RHIResourceState::ShaderResource);
        builder.SetExportState(historyWrite, RHIResourceState::ShaderResource);
        if (usesNeutralShadow)
            builder.SetExportState(neutralShadow, RHIResourceState::ShaderResource);
    }

    FroxelVolumetricLightingOutput FroxelVolumetricLighting::AddToGraph(
        RenderFeatureGraphBuilder& featureBuilder,
        const ViewData& view,
        const VolumetricLightingFramePlan& plan,
        const FroxelVolumetricLightingInputs& inputs)
    {
        m_lastStats = {};
        m_lastStats.requested = plan.IsValid() && !plan.IsIdentityOutput();
        m_lastStats.identityRoute = plan.IsIdentityOutput();
        m_lastStats.volumetricPlanIdentity = plan.GetIdentityHash();
        m_lastStats.lightingPlanIdentity = plan.GetLightingPlanIdentity();
        m_lastStats.historyCandidate = inputs.historyCandidate;

        FroxelVolumetricLightingOutput output;
        output.sourceSceneColor = inputs.sourceSceneColor;
        output.resolvedSceneColor = inputs.sourceSceneColor;
        output.froxelGrid = plan.GetFroxelGrid();
        output.historyCandidate = inputs.historyCandidate;
        output.volumetricPlanIdentity = plan.GetIdentityHash();
        output.lightingPlanIdentity = plan.GetLightingPlanIdentity();
        output.identityRoute = plan.IsIdentityOutput();

        // An exact identity plan is intentionally handled before all pipeline,
        // fallback, history, or graph-resource allocation.  The caller may
        // publish only the original HDR surface for this route.
        if (!plan.IsValid() || plan.IsIdentityOutput())
        {
            if (!plan.IsValid() || !featureBuilder.IsValid() ||
                inputs.directionalShadowEnabled || inputs.directionalShadowMap.IsValid() ||
                inputs.localShadowEnabled || inputs.localShadowAtlas.IsValid() ||
                !inputs.sourceSceneColor.IsValid() ||
                !IsCandidateIdentityCompatible(plan, inputs.historyCandidate))
            {
                RecordFailure("Froxel volumetric identity route received invalid frame or candidate identity");
            }
            return output;
        }

        if (!featureBuilder.IsValid() || m_hasPendingHistory ||
            m_pendingExecutionState || HasPendingResourceSubmission() ||
            !inputs.HasCompleteLightingResources() ||
            inputs.lightingPlanIdentity != plan.GetLightingPlanIdentity() ||
            !IsCandidateIdentityCompatible(plan, inputs.historyCandidate) ||
            !IsCommittedHistoryCompatible(plan, inputs))
        {
            RecordFailure("Froxel volumetric lighting rejected stale, incomplete, or overlapping frame inputs");
            return output;
        }
        if (!inputs.MatchesProducerExposure(featureBuilder.GetGraph(), view, plan))
        {
            RecordFailure("Froxel volume requires this frame's complete HDR producer exposure");
            return output;
        }
        if (!inputs.MatchesShadowPlan(featureBuilder.GetGraph(), plan))
        {
            RecordFailure("Froxel volumetric shadow inputs disagree with the sealed frame plan");
            return output;
        }
        if (!EnsurePipelineResources() || !EnsureHistoryResources(plan.GetFroxelGrid()))
        {
            if (m_unsupportedReason.empty())
            {
                RecordFailure("Froxel volumetric lighting could not allocate its persistent Texture3D history");
            }
            return output;
        }

        const RenderGraph& graph = featureBuilder.GetGraph();
        const RHITextureDesc* const sourceDesc =
            graph.GetTextureDesc(inputs.sourceSceneColor);
        const RHITextureDesc* const depthDesc = graph.GetTextureDesc(inputs.deviceDepth);
        if (sourceDesc == nullptr || depthDesc == nullptr ||
            !IsCanonicalHDRScene(*sourceDesc, plan.GetFroxelGrid().outputExtent) ||
            !IsCanonicalDeviceDepth(*depthDesc, plan.GetFroxelGrid().outputExtent))
        {
            RecordFailure("Froxel volumetric lighting requires matching RGBA16F HDR and single-sample device-depth inputs");
            return output;
        }
        RHITextureDesc froxelDesc = RHITextureDesc::Texture2D(
            plan.GetFroxelGrid().froxelWidth, plan.GetFroxelGrid().froxelHeight,
            RHIFormat::RGBA16_FLOAT,
            RHITextureUsage::ShaderResource | RHITextureUsage::UnorderedAccess);
        froxelDesc.dimension = RHITextureDimension::Texture3D;
        froxelDesc.depth = plan.GetFroxelGrid().depthSliceCount;
        froxelDesc.arraySize = 1;
        froxelDesc.mipLevels = 1;
        froxelDesc.debugName = "FroxelVolumetricInjected";
        const RGTextureHandle injected = featureBuilder.CreateTexture(froxelDesc);
        froxelDesc.debugName = "FroxelVolumetricIntegrated";
        const RGTextureHandle integrated = featureBuilder.CreateTexture(froxelDesc);
        RHITextureDesc resolvedDesc = *sourceDesc;
        // The volumetric composite becomes the canonical late HDR surface.
        // Preserve every legal downstream role of the source while adding
        // UAV access for this compute write; WBOIT and sorted transparency
        // must still be able to bind the result as an in-place render target.
        resolvedDesc.usage = sourceDesc->usage |
                             RHITextureUsage::RenderTarget |
                             RHITextureUsage::ShaderResource |
                             RHITextureUsage::UnorderedAccess;
        resolvedDesc.debugName = "FroxelVolumetricOpaqueComposite";
        const RGTextureHandle resolved = featureBuilder.CreateTexture(resolvedDesc);
        const uint32 readIndex = m_committedHistoryIndex;
        const uint32 writeIndex = 1u - readIndex;
        const RGTextureHandle historyRead = featureBuilder.ImportTexture(
            RHITextureRef(m_historyTextures[readIndex]),
            m_historyAccess[readIndex],
            {"FroxelVolumetricHistoryRead", RGImportedResourceClass::History});
        const RGTextureHandle historyWrite = featureBuilder.ImportTexture(
            RHITextureRef(m_historyTextures[writeIndex]),
            m_historyAccess[writeIndex],
            {"FroxelVolumetricHistoryWrite", RGImportedResourceClass::History});
        const RGTextureHandle neutralShadow = featureBuilder.ImportTexture(
            RHITextureRef(m_neutralShadowTexture),
            m_neutralShadowAccess,
            {"FroxelVolumetricNeutralShadow", RGImportedResourceClass::Persistent});
        if (!injected.IsValid() || !integrated.IsValid() || !resolved.IsValid() ||
            !historyRead.IsValid() || !historyWrite.IsValid() ||
            !neutralShadow.IsValid())
        {
            RecordFailure("Froxel volumetric lighting could not declare required graph resources");
            return output;
        }

        const bool temporalHistoryUsed = plan.UsesTemporalHistory();
        const FroxelVolumetricGPUConstants constants = BuildConstants(
            view, plan, inputs.directional, temporalHistoryUsed, m_pipelineCache->IsReverseZ());
        const auto& pipelines = *m_pipelineCache->GetLightingEffectPipelines();
        const LightingEffectPipelineBinding injectionPipeline =
            pipelines.GetFroxelBinding(FroxelPipelineStage::Injection);
        const LightingEffectPipelineBinding integrationPipeline =
            pipelines.GetFroxelBinding(FroxelPipelineStage::Integration);
        const LightingEffectPipelineBinding temporalPipeline =
            pipelines.GetFroxelBinding(FroxelPipelineStage::Temporal);
        const LightingEffectPipelineBinding compositePipeline =
            pipelines.GetFroxelBinding(FroxelPipelineStage::Composite);
        if (!injectionPipeline.IsComplete() || !integrationPipeline.IsComplete() ||
            !temporalPipeline.IsComplete() || !compositePipeline.IsComplete())
        {
            RecordFailure("Froxel volumetric lighting lost native pipeline ownership before graph registration");
            return output;
        }

        const std::shared_ptr<FroxelVolumetricLightingExecutionState> executionState =
            std::make_shared<FroxelVolumetricLightingExecutionState>();
        executionState->candidateIdentity = inputs.historyCandidate;
        executionState->planIdentity = plan.GetIdentityHash();
        executionState->producerContentHash = inputs.exposureStateContentHash;
        const RGTextureHandle directionalShadow = inputs.directionalShadowEnabled
            ? inputs.directionalShadowMap : neutralShadow;
        const RGTextureHandle localShadow = inputs.localShadowEnabled
            ? inputs.localShadowAtlas : neutralShadow;

        // Seal the input value before registering callbacks.  The graph may
        // execute after this call returns, so no setup callback may borrow the
        // caller's frame-input object.
        const FroxelVolumetricLightingInputs sealedInputs = inputs;
        const auto addStage = [&featureBuilder, sealedInputs, executionState, constants,
                               directionalShadow, localShadow, neutralShadow, historyRead, historyWrite,
                               injected, integrated, resolved, source = sealedInputs.sourceSceneColor,
                               device = m_device, sampler = m_linearClampSampler,
                               neutralShadowOwner = m_neutralShadowTexture,
                               readOwner = m_historyTextures[readIndex],
                               writeOwner = m_historyTextures[writeIndex]](
                                  FroxelStage stage,
                                  const char* name,
                                  const LightingEffectPipelineBinding& pipelineBinding,
                                  RGTextureHandle froxelInput,
                                  RGTextureHandle froxelOutput,
                                  RHITextureRef froxelInputOwner,
                                  RHITextureRef froxelOutputOwner,
                                  bool exportOutput) -> bool
        {
            return featureBuilder.AddPass<FroxelStageGraphData>(
                name, RenderGraphPassType::Compute,
                [=](RenderGraphBuilder& builder, FroxelStageGraphData& data)
                {
                    data.stage = stage;
                    data.deviceDepth = sealedInputs.deviceDepth;
                    data.directionalShadow = directionalShadow;
                    data.localShadow = localShadow;
                    data.froxelInput = froxelInput;
                    data.froxelHistory = historyRead;
                    data.froxelOutput = froxelOutput;
                    data.hdrInput = source;
                    data.hdrOutput = resolved;
                    data.lightConstants = sealedInputs.lightConstants;
                    data.pointLights = sealedInputs.pointLights;
                    data.spotLights = sealedInputs.spotLights;
                    data.clusterConstants = sealedInputs.clusterConstants;
                    data.clusterData = sealedInputs.clusterData;
                    data.clusterLightIndices = sealedInputs.clusterLightIndices;
                    data.frozenLightResources = sealedInputs.frozenLightResources;
                    data.froxelInputOwner = froxelInputOwner;
                    data.froxelHistoryOwner = readOwner;
                    data.froxelOutputOwner = froxelOutputOwner;
                    data.neutralShadowOwner = neutralShadowOwner;
                    data.sampler = sampler;
                    data.pipelineBinding = pipelineBinding;
                    data.device = device;
                    data.constants = constants;
                    data.executionState = executionState;
                    data.deviceDepthView = DeclareComputeSRV(
                        builder, data.deviceDepth, RHITextureAspect::Depth,
                        "FroxelVolumetricDepthSRV");
                    const RHITextureDesc* const directionalDesc =
                        builder.GetTextureDesc(data.directionalShadow);
                    const RHITextureDesc* const localDesc =
                        builder.GetTextureDesc(data.localShadow);
                    data.directionalShadowView = DeclareComputeSRV(
                        builder, data.directionalShadow,
                        directionalDesc != nullptr && IsDepthFormat(directionalDesc->format)
                            ? RHITextureAspect::Depth : RHITextureAspect::Color,
                        "FroxelVolumetricDirectionalShadowSRV");
                    data.localShadowView = DeclareComputeSRV(
                        builder, data.localShadow,
                        localDesc != nullptr && IsDepthFormat(localDesc->format)
                            ? RHITextureAspect::Depth : RHITextureAspect::Color,
                        "FroxelVolumetricLocalShadowSRV");
                    data.froxelInputView = DeclareComputeSRV(
                        builder, data.froxelInput, RHITextureAspect::Color,
                        "FroxelVolumetricInputSRV");
                    data.froxelHistoryView = DeclareComputeSRV(
                        builder, data.froxelHistory, RHITextureAspect::Color,
                        "FroxelVolumetricHistorySRV");
                    data.froxelOutputView = DeclareComputeUAV(
                        builder, data.froxelOutput, "FroxelVolumetricOutputUAV");
                    data.hdrInputView = DeclareComputeSRV(
                        builder, data.hdrInput, RHITextureAspect::Color,
                        "FroxelVolumetricHDRInputSRV");
                    data.hdrOutputView = DeclareComputeUAV(
                        builder, data.hdrOutput, "FroxelVolumetricHDROutputUAV");
                    data.lightConstants = builder.Read(
                        data.lightConstants, MakeRGAccessDesc(
                            RHIResourceState::ConstantBuffer, RHIShaderStage::Compute));
                    data.pointLights = builder.Read(
                        data.pointLights, MakeRGAccessDesc(
                            RHIResourceState::ShaderResource, RHIShaderStage::Compute));
                    data.spotLights = builder.Read(
                        data.spotLights, MakeRGAccessDesc(
                            RHIResourceState::ShaderResource, RHIShaderStage::Compute));
                    data.clusterConstants = builder.Read(
                        data.clusterConstants, MakeRGAccessDesc(
                            RHIResourceState::ConstantBuffer, RHIShaderStage::Compute));
                    data.clusterData = builder.Read(
                        data.clusterData, MakeRGAccessDesc(
                            RHIResourceState::ShaderResource, RHIShaderStage::Compute));
                    data.clusterLightIndices = builder.Read(
                        data.clusterLightIndices, MakeRGAccessDesc(
                            RHIResourceState::ShaderResource, RHIShaderStage::Compute));
                    data.exposureState = builder.Read(
                        sealedInputs.exposureState, MakeRGAccessDesc(
                            RHIResourceState::ShaderResource, RHIShaderStage::Compute));
                    data.exposureStateContentHash = sealedInputs.exposureStateContentHash;
                    if (exportOutput)
                    {
                        ExportPersistentTextures(builder, data.froxelHistory, data.froxelOutput,
                            neutralShadow, !sealedInputs.directionalShadowEnabled || !sealedInputs.localShadowEnabled);
                    }
                    if (stage == FroxelStage::Composite)
                    {
                        // This is the graph-local HDR surface. Later passes
                        // declare their own reads, and the next frame's
                        // compute discard requires a Graphics/Common lease.
                        // Persistent inputs above must remain shader-readable.
                        builder.SetExportState(data.hdrOutput,
                                               RHIResourceState::Common);
                    }
                    data.inputsDeclared = data.deviceDepthView.IsValid() &&
                        data.directionalShadowView.IsValid() &&
                        data.localShadowView.IsValid() && data.froxelInputView.IsValid() &&
                        data.froxelHistoryView.IsValid() && data.froxelOutputView.IsValid() &&
                        data.hdrInputView.IsValid() && data.hdrOutputView.IsValid() &&
                        data.lightConstants.IsValid() && data.pointLights.IsValid() &&
                        data.spotLights.IsValid() && data.clusterConstants.IsValid() &&
                        data.clusterData.IsValid() && data.clusterLightIndices.IsValid() &&
                        data.exposureState.IsValid() && data.exposureStateContentHash != 0;
                },
                [](const FroxelStageGraphData& data, RenderGraphPassContext& context)
                {
                    RecordFroxelStage(data, context);
                });
        };

        const bool registered =
            addStage(FroxelStage::Injection, "FroxelVolumetricInjection",
                     injectionPipeline, historyRead, injected,
                     RHITextureRef(m_historyTextures[readIndex]), {}, false) &&
            addStage(FroxelStage::Integration, "FroxelVolumetricZIntegration",
                     integrationPipeline, injected, integrated, {}, {}, false) &&
            addStage(FroxelStage::Temporal, "FroxelVolumetricTemporalResolve",
                     temporalPipeline, integrated, historyWrite, {},
                     RHITextureRef(m_historyTextures[writeIndex]), true) &&
            addStage(FroxelStage::Composite, "FroxelVolumetricOpaqueComposite",
                     compositePipeline, historyWrite, injected,
                     RHITextureRef(m_historyTextures[writeIndex]), {}, false);
        if (!registered)
        {
            RecordFailure("Froxel volumetric lighting could not register all required graph passes");
            return output;
        }

        m_pendingExecutionState = executionState;
        m_pendingImports.graph = &graph;
        m_pendingImports.identity = inputs.historyCandidate;
        m_pendingImports.planIdentity = plan.GetIdentityHash();
        m_pendingImports.history[readIndex] = historyRead;
        m_pendingImports.history[writeIndex] = historyWrite;
        m_pendingImports.neutralShadow = neutralShadow;
        m_pendingHistoryIndex = writeIndex;
        m_pendingHistoryIdentity = inputs.historyCandidate;
        m_pendingVolumetricPlanIdentity = plan.GetIdentityHash();
        m_pendingHistoryPolicy = HistoryPolicy(plan);
        m_hasPendingHistory = false;
        m_pendingHistorySubmissionAccepted = false;
        output.resolvedSceneColor = resolved;
        output.integratedScatteringTransmittance = historyWrite;
        output.identityRoute = false;
        output.temporalHistoryUsed = temporalHistoryUsed;
        m_lastStats.pipelineReady = true;
        m_lastStats.inputsReady = true;
        m_lastStats.identityRoute = false;
        m_lastStats.temporalHistorySampled = temporalHistoryUsed;
        return output;
    }

    void FroxelVolumetricLighting::FinalizeGraphExecution(bool executionAccepted) noexcept
    {
        const std::shared_ptr<FroxelVolumetricLightingExecutionState> state =
            std::move(m_pendingExecutionState);
        if (!state)
        {
            return;
        }
        const bool allStagesRecorded =
            state->completedPassCount.load(std::memory_order_relaxed) ==
                static_cast<uint32>(FroxelStage::Count) &&
            std::all_of(state->stageRecorded.begin(), state->stageRecorded.end(),
                        [](const std::atomic_bool& recorded)
                        {
                            return recorded.load(std::memory_order_relaxed);
                        });
        m_lastStats.injectionRecorded = state->stageRecorded[
            static_cast<size_t>(FroxelStage::Injection)].load(std::memory_order_relaxed);
        m_lastStats.integrationRecorded = state->stageRecorded[
            static_cast<size_t>(FroxelStage::Integration)].load(std::memory_order_relaxed);
        m_lastStats.temporalResolveRecorded = state->stageRecorded[
            static_cast<size_t>(FroxelStage::Temporal)].load(std::memory_order_relaxed);
        m_lastStats.opaqueCompositeRecorded = state->stageRecorded[
            static_cast<size_t>(FroxelStage::Composite)].load(std::memory_order_relaxed);
        m_lastStats.injectionDispatchCount = m_lastStats.injectionRecorded ? 1u : 0u;
        m_lastStats.integrationDispatchCount = m_lastStats.integrationRecorded ? 1u : 0u;
        m_lastStats.temporalDispatchCount = m_lastStats.temporalResolveRecorded ? 1u : 0u;
        m_lastStats.compositeDispatchCount = m_lastStats.opaqueCompositeRecorded ? 1u : 0u;
        if (!executionAccepted || state->failed.load(std::memory_order_relaxed) ||
            !allStagesRecorded)
        {
            m_hasPendingHistory = false;
            m_pendingHistorySubmissionAccepted = false;
            m_pendingHistoryIdentity = {};
            m_pendingVolumetricPlanIdentity = 0;
            m_pendingHistoryPolicy = 0;
            m_lastStats.failureDiagnostic =
                "Froxel volumetric graph execution did not record all four required GPU stages";
            return;
        }
        m_hasPendingHistory = true;
        m_pendingHistorySubmissionAccepted = false;
        m_lastStats.historyCandidatePrepared = true;
    }

    bool FroxelVolumetricLighting::CanCommitHistoryAfterPresent(
        const RenderViewHistoryIdentity& candidateIdentity,
        uint64 volumetricPlanIdentity) const noexcept
    {
        return m_hasPendingHistory && m_pendingHistorySubmissionAccepted &&
               candidateIdentity.IsValid() &&
               candidateIdentity == m_pendingHistoryIdentity &&
               volumetricPlanIdentity != 0 &&
               volumetricPlanIdentity == m_pendingVolumetricPlanIdentity;
    }

    bool FroxelVolumetricLighting::NotifyHistorySubmission(
        const RenderViewHistoryIdentity& candidateIdentity,
        uint64 volumetricPlanIdentity) noexcept
    {
        if (!HasPendingResourceSubmission() || !candidateIdentity.IsValid() ||
            candidateIdentity != m_pendingImports.identity ||
            volumetricPlanIdentity == 0 ||
            volumetricPlanIdentity != m_pendingImports.planIdentity)
        {
            return false;
        }
        // The exact submission owns the physical transitions independently
        // of whether the resulting image can become a Presented history.
        const RenderGraph& graph = *m_pendingImports.graph;
        if (graph.GetGraphIdentity() != m_pendingImports.history[0].graphIdentity ||
            graph.GetRecordingGeneration() != m_pendingImports.history[0].recordingGeneration)
        {
            return false;
        }
        m_historyAccess[0] = graph.GetRealizedAccess(m_pendingImports.history[0]);
        m_historyAccess[1] = graph.GetRealizedAccess(m_pendingImports.history[1]);
        m_neutralShadowAccess = graph.GetRealizedAccess(m_pendingImports.neutralShadow);
        m_pendingImports = {};
        if (!m_hasPendingHistory)
        {
            return true;
        }
        m_pendingHistorySubmissionAccepted = true;
        m_lastStats.historySubmissionAccepted = true;
        return true;
    }

    bool FroxelVolumetricLighting::CommitHistoryAfterPresent(
        const RenderViewHistoryIdentity& candidateIdentity,
        uint64 volumetricPlanIdentity) noexcept
    {
        if (!CanCommitHistoryAfterPresent(candidateIdentity, volumetricPlanIdentity))
        {
            return false;
        }
        m_committedHistoryIndex = m_pendingHistoryIndex;
        m_committedHistoryIdentity = m_pendingHistoryIdentity;
        m_committedVolumetricPlanIdentity = m_pendingVolumetricPlanIdentity;
        m_committedHistoryPolicy = m_pendingHistoryPolicy;
        m_historyValid = true;
        m_hasPendingHistory = false;
        m_pendingHistorySubmissionAccepted = false;
        m_pendingHistoryIdentity = {};
        m_pendingVolumetricPlanIdentity = 0;
        m_pendingHistoryPolicy = 0;
        m_lastStats.historyCommitted = true;
        return true;
    }

    bool FroxelVolumetricLighting::AbandonPendingHistory(
        const RenderViewHistoryIdentity& candidateIdentity,
        uint64 volumetricPlanIdentity) noexcept
    {
        if (candidateIdentity == m_pendingImports.identity &&
            volumetricPlanIdentity != 0 &&
            volumetricPlanIdentity == m_pendingImports.planIdentity)
        {
            m_pendingImports = {};
        }
        if (!m_hasPendingHistory || candidateIdentity != m_pendingHistoryIdentity ||
            volumetricPlanIdentity == 0 ||
            volumetricPlanIdentity != m_pendingVolumetricPlanIdentity)
        {
            return false;
        }
        m_hasPendingHistory = false;
        m_pendingHistorySubmissionAccepted = false;
        m_pendingHistoryIdentity = {};
        m_pendingVolumetricPlanIdentity = 0;
        m_pendingHistoryPolicy = 0;
        m_lastStats.historyAbandoned = true;
        return true;
    }

    void FroxelVolumetricLighting::ResetHistory() noexcept
    {
        m_historyValid = false;
        m_pendingImports = {};
        m_committedHistoryIndex = 0;
        m_pendingHistoryIndex = 0;
        m_hasPendingHistory = false;
        m_pendingHistorySubmissionAccepted = false;
        m_committedHistoryIdentity = {};
        m_pendingHistoryIdentity = {};
        m_committedVolumetricPlanIdentity = 0;
        m_committedHistoryPolicy = 0;
        m_pendingVolumetricPlanIdentity = 0;
        m_pendingHistoryPolicy = 0;
        m_pendingExecutionState.reset();
    }

    void FroxelVolumetricLighting::Shutdown() noexcept
    {
        ResetHistory();
        m_historyTextures[0].Reset();
        m_historyTextures[1].Reset();
        m_neutralShadowTexture.Reset();
        m_neutralShadowAccess = {};
        m_historyAccess = {};
        m_linearClampSampler.Reset();
        m_historyWidth = 0;
        m_historyHeight = 0;
        m_historyDepth = 0;
        m_device = nullptr;
        m_pipelineCache = nullptr;
        m_unsupportedReason.clear();
    }
} // namespace RVX
