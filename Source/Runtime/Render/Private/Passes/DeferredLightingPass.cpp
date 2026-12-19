#include "Render/Passes/DeferredLightingPass.h"

#include "Render/Passes/RenderPassRecordContext.h"

#include "Render/Lighting/ClusteredLighting.h"
#include "Render/Lighting/LightManager.h"
#include "Render/Material/MaterialSystem.h"
#include "Render/PipelineCache.h"
#include "Render/Pipelines/DeferredLightingPipelines.h"
#include "Render/Renderer/ViewData.h"

#include <algorithm>
#include <array>
#include <atomic>

namespace RVX
{
    struct DeferredLightingDispatchRecord
    {
        uint64 graphIdentity = 0;
        uint64 graphRecordingGeneration = 0;
        std::atomic<bool> dispatched{false};
    };

    namespace
    {
        constexpr uint64 RVX_DEFERRED_LIGHTING_CONSTANT_BUFFER_ALIGNMENT = 256;
        constexpr uint32 RVX_DEFERRED_LIGHTING_THREAD_GROUP_SIZE = 8;

        [[nodiscard]] bool IsLocalIrradianceExtent(uint32 width, uint32 height) noexcept
        {
            // Eight texels per X probe, with a header row above the Y-Z slices.
            return width >= 16 && width <= 8 * 64 && width % 8 == 0 &&
                   height >= 5 && height <= 1 + 64 * 64;
        }

        [[nodiscard]] bool IsLocalIrradianceView(
            const RHITexture* texture, const RHITextureView* view) noexcept
        {
            if (!texture || !view || view->GetTexture() != texture ||
                view->GetFormat() != RHIFormat::RGBA16_FLOAT ||
                texture->GetFormat() != RHIFormat::RGBA16_FLOAT ||
                texture->GetDimension() != RHITextureDimension::Texture2D ||
                texture->GetDepth() != 1 || texture->GetArraySize() != 1 ||
                texture->GetMipLevels() != 1 ||
                texture->GetSampleCount() != RHISampleCount::Count1 ||
                !HasFlag(texture->GetUsage(), RHITextureUsage::ShaderResource) ||
                !IsLocalIrradianceExtent(texture->GetWidth(), texture->GetHeight()))
            {
                return false;
            }
            const auto& range = view->GetSubresourceRange();
            return range.aspect == RHITextureAspect::Color &&
                   range.baseMipLevel == 0 && range.baseArrayLayer == 0 &&
                   (range.mipLevelCount == 1 || range.mipLevelCount == RVX_ALL_MIPS) &&
                   (range.arrayLayerCount == 1 || range.arrayLayerCount == RVX_ALL_LAYERS);
        }

        [[nodiscard]] bool IsCanonicalDeferredMaterialTableDesc(
            const RHIBufferDesc& desc,
            const PostProcessMaterialTableMetadata& metadata) noexcept
        {
            return metadata.IsValid() &&
                   metadata.stride == sizeof(MaterialGPUConstants) &&
                   desc.size == static_cast<uint64>(metadata.slotCount) *
                       metadata.stride &&
                   desc.stride == metadata.stride &&
                   desc.memoryType == RHIMemoryType::Upload &&
                   HasFlag(desc.usage, RHIBufferUsage::Structured) &&
                   HasFlag(desc.usage, RHIBufferUsage::ShaderResource);
        }

        [[nodiscard]] bool IsCanonicalDeferredMaterialTable(
            const RHIBuffer& buffer,
            const PostProcessMaterialTableMetadata& metadata) noexcept
        {
            return metadata.IsValid() &&
                   metadata.stride == sizeof(MaterialGPUConstants) &&
                   buffer.GetSize() ==
                       static_cast<uint64>(metadata.slotCount) *
                           metadata.stride &&
                   buffer.GetStride() == metadata.stride &&
                   buffer.GetMemoryType() == RHIMemoryType::Upload &&
                   HasFlag(buffer.GetUsage(), RHIBufferUsage::Structured) &&
                   HasFlag(buffer.GetUsage(), RHIBufferUsage::ShaderResource);
        }

        class RequiredPassExecutionGuard final
        {
        public:
            RequiredPassExecutionGuard(
                RenderGraphPassContext& context,
                std::string& failureDiagnostic,
                const char* defaultFailureDiagnostic) noexcept
                : m_context(context)
                , m_failureDiagnostic(failureDiagnostic)
                , m_defaultFailureDiagnostic(defaultFailureDiagnostic)
            {
            }

            ~RequiredPassExecutionGuard()
            {
                if (!m_succeeded)
                {
                    m_context.MarkExecutionFailed(
                        m_failureDiagnostic.empty()
                            ? m_defaultFailureDiagnostic
                            : m_failureDiagnostic.c_str());
                }
            }

            void MarkSucceeded() noexcept
            {
                m_succeeded = true;
            }

        private:
            RenderGraphPassContext& m_context;
            std::string& m_failureDiagnostic;
            const char* m_defaultFailureDiagnostic = nullptr;
            bool m_succeeded = false;
        };

        uint64 AlignDeferredLightingConstantBufferSize(uint64 size)
        {
            return (size + RVX_DEFERRED_LIGHTING_CONSTANT_BUFFER_ALIGNMENT - 1) &
                   ~(RVX_DEFERRED_LIGHTING_CONSTANT_BUFFER_ALIGNMENT - 1);
        }

        struct DeferredLightingGPUConstants
        {
            Mat4 inverseViewProjection{1.0f};
            float outputSizeInvSize[4] = {1.0f, 1.0f, 1.0f, 1.0f};
            // x = clear depth, y = comparison epsilon, z = reverse-Z, w = local irradiance.
            float depthBackgroundRule[4] = {1.0f, 0.000001f, 0.0f, 0.0f};
        };

        static_assert(sizeof(DeferredLightingGPUConstants) == 96);

        struct DeferredLightingGraphPassStats
        {
            bool inputsDeclared = false;
            bool resourceViewsDeclared = false;
            bool descriptorSetCreated = false;
            bool constantsUploaded = false;
            bool dispatchRecorded = false;
            uint32 dispatchGroupCountX = 0;
            uint32 dispatchGroupCountY = 0;
            uint64 dispatchPixelCount = 0;
        };

        /**
         * @brief Immutable native recording dependencies sealed before graph registration.
         *
         * The graph callback must not return to DeferredLightingPass once
         * recording starts: another frame may otherwise replace the pass's
         * cache/device pointers or diagnostic while this graph is executing.
         * The sealed binding holds every pipeline dependency until submission
         * takes its own references. The engine owns the device and cache.
         */
        struct DeferredLightingExecutionResources
        {
            PipelineCache* pipelineCache = nullptr;
            IRHIDevice* device = nullptr;
            DeferredLightingPipelineBinding pipelineBinding;
            std::shared_ptr<DeferredLightingDispatchRecord> localDispatch;
            float depthClearValue = 1.0f;
            bool reverseZ = false;
            ViewData view{};

            [[nodiscard]] bool IsComplete() const noexcept
            {
                return pipelineCache != nullptr && device != nullptr &&
                       pipelineBinding.IsComplete();
            }
        };

        struct DeferredLightingGraphPassData
        {
            RGTextureHandle gBuffer0{};
            RGTextureHandle gBuffer1{};
            RGTextureHandle gBuffer2{};
            RGTextureHandle gBuffer3{};
            RGTextureHandle deviceDepth{};
            RGTextureHandle hdrSceneColor{};
            RGTextureHandle baseIndirectSpecular{};
            RGTextureHandle specularResponse{};
            RGTextureHandle reflectionGuide{};
            RGTextureHandle baseIndirectDiffuse{};
            RGTextureHandle diffuseResponse{};
            RGTextureViewHandle baseIndirectDiffuseView{};
            RGTextureViewHandle diffuseResponseView{};
            RGBufferHandle materialTable{};
            PostProcessMaterialTableMetadata materialTableMetadata{};
            RGBufferHandle exposureState{};
            AmbientOcclusionRecordInput ambientOcclusion{};
            DeferredLightingFrameResources lighting{};
            RGTextureViewHandle gBuffer0View{};
            RGTextureViewHandle gBuffer1View{};
            RGTextureViewHandle gBuffer2View{};
            RGTextureViewHandle gBuffer3View{};
            RGTextureViewHandle deviceDepthView{};
            RGTextureViewHandle hdrSceneColorView{};
            RGTextureViewHandle baseIndirectSpecularView{};
            RGTextureViewHandle specularResponseView{};
            RGTextureViewHandle reflectionGuideView{};
            RGTextureViewHandle ambientOcclusionView{};
            RGTextureViewHandle directionalShadowView{};
            RGTextureViewHandle localShadowAtlasView{};
            RGTextureViewHandle irradianceView{};
            RGTextureViewHandle prefilteredEnvironmentView{};
            RGTextureViewHandle brdfLUTView{};
            RGTextureViewHandle localIrradianceView{};
            DeferredLightingExecutionResources execution{};
            // Execution receives const pass data. Keeping these mutable makes
            // diagnostics and evidence belong to this graph pass instance,
            // never to the feature object that may already be recording a
            // later frame.
            mutable DeferredLightingGraphPassStats stats{};
            mutable std::string executionDiagnostic{};
            bool inputsValid = false;
        };

        RGConstantRange UploadDeferredLightingConstants(
            const RenderGraphPassContext& recording, IRHIDevice& device,
            const ViewData& view,
            float depthClearValue,
            bool reverseZ,
            bool localIrradianceBound,
            uint32 width,
            uint32 height)
        {
            const float outputWidth = static_cast<float>(std::max(1u, width));
            const float outputHeight = static_cast<float>(std::max(1u, height));
            DeferredLightingGPUConstants constants;
            constants.inverseViewProjection =
                view.inverseJitteredViewProjectionMatrix;
            constants.outputSizeInvSize[0] = outputWidth;
            constants.outputSizeInvSize[1] = outputHeight;
            constants.outputSizeInvSize[2] = 1.0f / outputWidth;
            constants.outputSizeInvSize[3] = 1.0f / outputHeight;
            constants.depthBackgroundRule[0] = depthClearValue;
            constants.depthBackgroundRule[1] = 0.000001f;
            constants.depthBackgroundRule[2] = reverseZ ? 1.0f : 0.0f;
            constants.depthBackgroundRule[3] = localIrradianceBound ? 1.0f : 0.0f;

            return recording.UploadConstants(
                device, &constants, sizeof(constants), "DeferredLightingFrameConstants");
        }

        bool MatchesExtentAndSamples(const RHITextureDesc& candidate,
                                     const RHITextureDesc& reference) noexcept
        {
            return candidate.width == reference.width &&
                   candidate.height == reference.height &&
                   candidate.depth == reference.depth &&
                   candidate.sampleCount == reference.sampleCount;
        }

        RGTextureViewHandle DeclareComputeSRV(RenderGraphBuilder& builder,
                                              RGTextureHandle texture,
                                              RHITextureAspect aspect,
                                              const char* debugName)
        {
            const RHITextureDesc* desc = builder.GetTextureDesc(texture);
            if (desc == nullptr)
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
                MakeRGAccessDesc(
                    RHIResourceState::ShaderResource,
                    RHIShaderStage::Compute));
        }

        RGTextureViewHandle DeclareExactComputeIBLSRV(
            RenderGraphBuilder& builder,
            RGTextureHandle texture,
            const RHITextureViewRef& retainedView,
            const char* debugName)
        {
            const RHITextureDesc* const textureDesc =
                builder.GetTextureDesc(texture);
            if (!texture.IsValid() || textureDesc == nullptr || !retainedView ||
                retainedView->GetTexture() == nullptr)
            {
                return {};
            }

            RHITextureViewDesc viewDesc;
            viewDesc.format = retainedView->GetFormat();
            viewDesc.dimension = textureDesc->dimension;
            viewDesc.subresourceRange = retainedView->GetSubresourceRange();
            viewDesc.type = RHITextureViewType::ShaderResource;
            viewDesc.debugName = debugName;
            return builder.Read(
                builder.CreateTextureView(texture, viewDesc),
                MakeRGAccessDesc(
                    RHIResourceState::ShaderResource,
                    RHIShaderStage::Compute));
        }

        RGTextureViewHandle DeclareComputeUAV(RenderGraphBuilder& builder,
                                              RGTextureHandle texture,
                                              const char* debugName,
                                              bool preserveContents = false)
        {
            const RHITextureDesc* desc = builder.GetTextureDesc(texture);
            if (desc == nullptr)
            {
                return {};
            }

            RHITextureViewDesc viewDesc;
            viewDesc.format = desc->format;
            viewDesc.dimension = desc->dimension;
            viewDesc.subresourceRange = RHISubresourceRange::All();
            viewDesc.type = RHITextureViewType::UnorderedAccess;
            viewDesc.debugName = debugName;
            const RGTextureViewHandle view =
                builder.CreateTextureView(texture, viewDesc);
            const RGAccessDesc access = MakeRGAccessDesc(
                RHIResourceState::UnorderedAccess,
                RHIShaderStage::Compute);
            return preserveContents
                ? builder.ReadWrite(view, access)
                : builder.Write(
                      view,
                      MakeRGAccessDesc(
                          RHIResourceState::UnorderedAccess,
                          RHIShaderStage::Compute,
                          RHIDiscardIntent::Discard));
        }
    } // namespace

    DeferredLightingPassStats DeferredLightingPass::GetStats() const noexcept
    {
        if (!m_dispatchRecord || !m_dispatchRecord->dispatched.load(std::memory_order_acquire))
        {
            return {};
        }
        return {true, m_dispatchRecord->graphIdentity,
                m_dispatchRecord->graphRecordingGeneration};
    }

    void DeferredLightingPass::SetPipelineCache(PipelineCache* pipelineCache)
    {
        IRHIDevice* device = pipelineCache ? pipelineCache->GetDevice() : nullptr;
        if (m_device != device)
        {
            m_device = device;
        }
        m_pipelineCache = pipelineCache;
    }

    bool DeferredLightingPass::EnsurePipelineReady()
    {
        if (m_pipelineCache == nullptr || !m_pipelineCache->IsInitialized())
        {
            m_unsupportedReason =
                "Deferred lighting requires an initialized PipelineCache";
            return false;
        }

        m_device = m_pipelineCache->GetDevice();
        if (m_device == nullptr)
        {
            m_unsupportedReason = "Deferred lighting requires an RHI device";
            return false;
        }

        const RHIBackendType backend = m_device->GetBackendType();
        if (backend != RHIBackendType::DX12 && backend != RHIBackendType::Vulkan &&
            backend != RHIBackendType::Metal)
        {
            m_unsupportedReason =
                "Deferred lighting is unsupported on this compatibility backend";
            return false;
        }
        if (!m_device->GetCapabilities().supportsComputePipeline)
        {
            m_unsupportedReason =
                "Deferred lighting requires native compute-pipeline support";
            return false;
        }

        IDeferredLightingPipelineProvider* const pipelines =
            m_pipelineCache->GetDeferredLightingPipelines();
        if (pipelines == nullptr ||
            !pipelines->Acquire(DeferredLightingVariant::Base).IsComplete())
        {
            m_unsupportedReason = m_pipelineCache->GetLastError();
            if (m_unsupportedReason.empty())
            {
                m_unsupportedReason =
                    "Deferred-lighting compute pipeline resources are unavailable";
            }
            return false;
        }

        m_unsupportedReason.clear();
        return true;
    }

    bool DeferredLightingPass::IsSupported() const
    {
        const IDeferredLightingPipelineProvider* const pipelines = m_pipelineCache
            ? m_pipelineCache->GetDeferredLightingPipelines() : nullptr;
        return pipelines != nullptr && pipelines->IsBaseReady() &&
            m_unsupportedReason.empty();
    }

    bool DeferredLightingPass::AddToGraph(
        RenderFeatureGraphBuilder& featureBuilder,
        const ViewData& view,
        const DeferredLightingInputs& inputs)
    {
        m_dispatchRecord.reset();
        if (!featureBuilder.IsValid() || !inputs.IsComplete())
        {
            m_unsupportedReason =
                "Deferred lighting requires a valid graph and complete frame inputs";
            return false;
        }
        const RenderGraphBlackboardProvenance& graphProvenance =
            featureBuilder.GetProvenance();
        const RGTextureHandle localTable = view.localIrradianceTexture;
        if (localTable.IsValid())
        {
            const auto* desc = featureBuilder.GetGraph().GetTextureDesc(localTable);
            if (!inputs.lighting.textureIBLEnabled || !view.textureIBLEnabled ||
                localTable.graphIdentity != featureBuilder.GetGraphIdentity() ||
                localTable.recordingGeneration != featureBuilder.GetRecordingGeneration() ||
                localTable.graphIdentity != graphProvenance.graphIdentity ||
                localTable.recordingGeneration != graphProvenance.recordingGeneration ||
                localTable.hasSubresourceRange || !desc ||
                desc->dimension != RHITextureDimension::Texture2D ||
                desc->format != RHIFormat::RGBA16_FLOAT || desc->depth != 1 ||
                desc->arraySize != 1 || desc->mipLevels != 1 ||
                desc->sampleCount != RHISampleCount::Count1 ||
                !HasFlag(desc->usage, RHITextureUsage::ShaderResource) ||
                !IsLocalIrradianceExtent(desc->width, desc->height) ||
                localTable.index == inputs.lighting.brdfLUT.index ||
                localTable.index == inputs.gBuffer2.index ||
                localTable.index == inputs.hdrSceneColor.index ||
                localTable.index == inputs.baseIndirectSpecular.index ||
                localTable.index == inputs.specularResponse.index ||
                localTable.index == inputs.reflectionGuide.index ||
                localTable.index == inputs.baseIndirectDiffuse.index ||
                localTable.index == inputs.diffuseResponse.index)
            {
                m_unsupportedReason =
                    "Local irradiance requires texture IBL and a distinct current RGBA16F 2D probe table";
                return false;
            }
        }
        // Validate the indivisible replacement bundle before registering work.
        // A stale or aliased guide must never reach the native descriptor set.
        const std::array<RGTextureHandle, 3> reflectionSurfaces{
            inputs.baseIndirectSpecular, inputs.specularResponse,
            inputs.reflectionGuide};
        const RHITextureDesc* const sceneColorDesc =
            featureBuilder.GetGraph().GetTextureDesc(inputs.hdrSceneColor);
        for (size_t index = 0; index < reflectionSurfaces.size(); ++index)
        {
            const RGTextureHandle handle = reflectionSurfaces[index];
            const RHITextureDesc* const desc =
                featureBuilder.GetGraph().GetTextureDesc(handle);
            bool aliasesAnotherSurface = handle.index == inputs.hdrSceneColor.index ||
                handle.index == inputs.gBuffer1.index;
            for (size_t prior = 0; prior < index; ++prior)
            {
                aliasesAnotherSurface = aliasesAnotherSurface ||
                    handle.index == reflectionSurfaces[prior].index;
            }
            if (desc == nullptr || sceneColorDesc == nullptr ||
                handle.hasSubresourceRange ||
                aliasesAnotherSurface ||
                desc->format != RHIFormat::RGBA16_FLOAT ||
                desc->dimension != RHITextureDimension::Texture2D ||
                desc->depth != 1 || desc->arraySize != 1 || desc->mipLevels != 1 ||
                desc->sampleCount != RHISampleCount::Count1 ||
                desc->width != sceneColorDesc->width ||
                desc->height != sceneColorDesc->height ||
                !HasFlag(desc->usage, RHITextureUsage::UnorderedAccess) ||
                !HasFlag(desc->usage, RHITextureUsage::ShaderResource))
            {
                m_unsupportedReason =
                    "Deferred lighting requires distinct current full-resolution RGBA16F selected-lobe surfaces";
                return false;
            }
        }
        if (!inputs.ambientOcclusion.IsCompatibleWith(
                inputs.ambientOcclusion.identity) ||
            inputs.ambientOcclusion.identity.graphIdentity !=
                graphProvenance.graphIdentity ||
            inputs.ambientOcclusion.identity.graphRecordingGeneration !=
                graphProvenance.recordingGeneration ||
            inputs.ambientOcclusion.identity.frameSequence !=
                graphProvenance.frameSequence ||
            inputs.ambientOcclusion.identity.viewOrdinal !=
                graphProvenance.viewOrdinal ||
            inputs.ambientOcclusion.identity.recordEpoch !=
                graphProvenance.recordEpoch)
        {
            m_unsupportedReason =
                "Deferred lighting requires the exact current R8 GTAO visibility field";
            return false;
        }
        if (inputs.baseIndirectDiffuse.IsValid())
        {
            const std::array<RGTextureHandle, 2> diffuseSurfaces{
                inputs.baseIndirectDiffuse, inputs.diffuseResponse};
            for (const auto handle : diffuseSurfaces)
            {
                const auto* desc = featureBuilder.GetGraph().GetTextureDesc(handle);
                if (!desc || !sceneColorDesc || handle.hasSubresourceRange ||
                    desc->format != RHIFormat::RGBA16_FLOAT ||
                    desc->dimension != RHITextureDimension::Texture2D ||
                    desc->width != sceneColorDesc->width || desc->height != sceneColorDesc->height ||
                    desc->depth != 1 || desc->mipLevels != 1 || desc->arraySize != 1 ||
                    desc->sampleCount != RHISampleCount::Count1 ||
                    !HasFlag(desc->usage, RHITextureUsage::ShaderResource) ||
                    !HasFlag(desc->usage, RHITextureUsage::UnorderedAccess) ||
                    handle.index == inputs.hdrSceneColor.index ||
                    handle.index == inputs.gBuffer0.index || handle.index == inputs.gBuffer1.index ||
                    handle.index == inputs.gBuffer2.index || handle.index == inputs.gBuffer3.index ||
                    handle.index == inputs.deviceDepth.index ||
                    handle.index == inputs.baseIndirectSpecular.index ||
                    handle.index == inputs.specularResponse.index || handle.index == inputs.reflectionGuide.index ||
                    inputs.baseIndirectDiffuse.index == inputs.diffuseResponse.index)
                {
                    m_unsupportedReason = "Diffuse replacement requires distinct current full-resolution RGBA16F surfaces";
                    return false;
                }
            }
        }
        if (!EnsurePipelineReady())
        {
            return false;
        }
        if ((view.directionalShadowEnabled != 0) !=
                inputs.lighting.directionalShadowEnabled ||
            (view.textureIBLEnabled != 0) != inputs.lighting.textureIBLEnabled ||
            !view.exposureState.IsValid() ||
            inputs.exposureState.index != view.exposureState.index ||
            inputs.exposureState.hasRange != view.exposureState.hasRange ||
            inputs.exposureState.rangeOffset != view.exposureState.rangeOffset ||
            inputs.exposureState.rangeSize != view.exposureState.rangeSize ||
            inputs.exposureState.graphIdentity != view.exposureState.graphIdentity ||
            inputs.exposureState.recordingGeneration !=
                view.exposureState.recordingGeneration)
        {
            m_unsupportedReason =
                "Deferred lighting frame-resource or exposure-state readiness disagrees with ViewData";
            return false;
        }

        // Seal every mutable pass dependency before graph registration. The
        // execution callback below deliberately captures nothing and only
        // consumes this value-owned record state.
        DeferredLightingExecutionResources execution;
        execution.pipelineCache = m_pipelineCache;
        execution.device = m_device;
        const DeferredLightingVariant variant = inputs.baseIndirectDiffuse.IsValid()
            ? DeferredLightingVariant::DiffuseSurface
            : DeferredLightingVariant::Base;
        execution.pipelineBinding =
            m_pipelineCache->GetDeferredLightingPipelines()->Acquire(variant);
        execution.depthClearValue = m_pipelineCache->GetDepthClearValue();
        execution.reverseZ = m_pipelineCache->IsReverseZ();
        execution.view = view;
        if (!execution.IsComplete())
        {
            m_unsupportedReason =
                "Deferred lighting could not seal its native recording dependencies";
            return false;
        }

        if (localTable.IsValid())
        {
            execution.localDispatch = std::make_shared<DeferredLightingDispatchRecord>();
            execution.localDispatch->graphIdentity = featureBuilder.GetGraphIdentity();
            execution.localDispatch->graphRecordingGeneration = featureBuilder.GetRecordingGeneration();
        }

        const bool registered = featureBuilder.AddPass<DeferredLightingGraphPassData>(
            "DeferredLightingPass",
            RenderGraphPassType::Compute,
            [inputs, execution](RenderGraphBuilder& builder,
                                DeferredLightingGraphPassData& data)
            {
                data.gBuffer0 = inputs.gBuffer0;
                data.gBuffer1 = inputs.gBuffer1;
                data.gBuffer2 = inputs.gBuffer2;
                data.gBuffer3 = inputs.gBuffer3;
                data.deviceDepth = inputs.deviceDepth;
                data.hdrSceneColor = inputs.hdrSceneColor;
                data.baseIndirectSpecular = inputs.baseIndirectSpecular;
                data.specularResponse = inputs.specularResponse;
                data.reflectionGuide = inputs.reflectionGuide;
                data.baseIndirectDiffuse = inputs.baseIndirectDiffuse;
                data.diffuseResponse = inputs.diffuseResponse;
                data.materialTable = inputs.materialTable;
                data.materialTableMetadata = inputs.materialTableMetadata;
                data.exposureState = inputs.exposureState;
                data.ambientOcclusion = inputs.ambientOcclusion;
                data.lighting = inputs.lighting;
                data.execution = execution;

                const RHITextureDesc* gBuffer0Desc =
                    builder.GetTextureDesc(data.gBuffer0);
                const RHITextureDesc* gBuffer1Desc =
                    builder.GetTextureDesc(data.gBuffer1);
                const RHITextureDesc* gBuffer2Desc =
                    builder.GetTextureDesc(data.gBuffer2);
                const RHITextureDesc* gBuffer3Desc =
                    builder.GetTextureDesc(data.gBuffer3);
                const RHITextureDesc* depthDesc =
                    builder.GetTextureDesc(data.deviceDepth);
                const RHITextureDesc* hdrDesc =
                    builder.GetTextureDesc(data.hdrSceneColor);
                const RHITextureDesc* baseIndirectSpecularDesc =
                    builder.GetTextureDesc(data.baseIndirectSpecular);
                const RHITextureDesc* specularResponseDesc =
                    builder.GetTextureDesc(data.specularResponse);
                const RHITextureDesc* reflectionGuideDesc =
                    builder.GetTextureDesc(data.reflectionGuide);
                const RHIBufferDesc* materialTableDesc =
                    builder.GetBufferDesc(data.materialTable);
                const RHIBufferDesc* exposureStateDesc =
                    builder.GetBufferDesc(data.exposureState);
                const RHITextureDesc* ambientOcclusionDesc =
                    builder.GetTextureDesc(
                        data.ambientOcclusion.filteredOcclusion);
                const RHITextureDesc* localShadowAtlasDesc =
                    data.lighting.localShadowEnabled
                        ? builder.GetTextureDesc(data.lighting.localShadowAtlas)
                        : nullptr;
                if (gBuffer0Desc == nullptr || gBuffer1Desc == nullptr ||
                    gBuffer2Desc == nullptr || gBuffer3Desc == nullptr ||
                    depthDesc == nullptr || hdrDesc == nullptr ||
                    baseIndirectSpecularDesc == nullptr ||
                    specularResponseDesc == nullptr ||
                    reflectionGuideDesc == nullptr ||
                    ambientOcclusionDesc == nullptr ||
                    exposureStateDesc == nullptr ||
                    gBuffer0Desc->format != RHIFormat::RGBA8_UNORM_SRGB ||
                    gBuffer1Desc->format != RHIFormat::RGBA8_UNORM ||
                    gBuffer2Desc->format != RHIFormat::RGBA16_FLOAT ||
                    gBuffer3Desc->format != RHIFormat::R32_UINT ||
                    depthDesc->format != RHIFormat::D32_FLOAT ||
                    hdrDesc->format != RHIFormat::RGBA16_FLOAT ||
                    baseIndirectSpecularDesc->format != RHIFormat::RGBA16_FLOAT ||
                    specularResponseDesc->format != RHIFormat::RGBA16_FLOAT ||
                    reflectionGuideDesc->format != RHIFormat::RGBA16_FLOAT ||
                    ambientOcclusionDesc->format != RHIFormat::R8_UNORM ||
                    !HasFlag(hdrDesc->usage, RHITextureUsage::UnorderedAccess) ||
                    !HasFlag(baseIndirectSpecularDesc->usage,
                             RHITextureUsage::UnorderedAccess) ||
                    !HasFlag(specularResponseDesc->usage,
                             RHITextureUsage::UnorderedAccess) ||
                    !HasFlag(reflectionGuideDesc->usage,
                             RHITextureUsage::UnorderedAccess) ||
                    !HasFlag(reflectionGuideDesc->usage,
                             RHITextureUsage::ShaderResource) ||
                    data.reflectionGuide.index == data.baseIndirectSpecular.index ||
                    data.reflectionGuide.index == data.specularResponse.index ||
                    data.reflectionGuide.index == data.hdrSceneColor.index ||
                    data.reflectionGuide.index == data.gBuffer1.index ||
                    data.baseIndirectSpecular.index == data.specularResponse.index ||
                    data.baseIndirectSpecular.index == data.hdrSceneColor.index ||
                    data.specularResponse.index == data.hdrSceneColor.index ||
                    !HasFlag(ambientOcclusionDesc->usage,
                             RHITextureUsage::ShaderResource) ||
                    !MatchesExtentAndSamples(*gBuffer1Desc, *gBuffer0Desc) ||
                    !MatchesExtentAndSamples(*gBuffer2Desc, *gBuffer0Desc) ||
                    !MatchesExtentAndSamples(*gBuffer3Desc, *gBuffer0Desc) ||
                    !MatchesExtentAndSamples(*depthDesc, *gBuffer0Desc) ||
                    !MatchesExtentAndSamples(*hdrDesc, *gBuffer0Desc) ||
                    !MatchesExtentAndSamples(
                        *baseIndirectSpecularDesc, *gBuffer0Desc) ||
                    !MatchesExtentAndSamples(
                        *specularResponseDesc, *gBuffer0Desc) ||
                    !MatchesExtentAndSamples(
                        *reflectionGuideDesc, *gBuffer0Desc) ||
                    reflectionGuideDesc->dimension !=
                        RHITextureDimension::Texture2D ||
                    reflectionGuideDesc->depth != 1 ||
                    reflectionGuideDesc->mipLevels != 1 ||
                    reflectionGuideDesc->arraySize != 1 ||
                    !MatchesExtentAndSamples(
                        *ambientOcclusionDesc, *gBuffer0Desc) ||
                    ambientOcclusionDesc->dimension !=
                        RHITextureDimension::Texture2D ||
                    ambientOcclusionDesc->depth != 1 ||
                    ambientOcclusionDesc->mipLevels != 1 ||
                    ambientOcclusionDesc->arraySize != 1 ||
                    (data.lighting.localShadowEnabled &&
                     (localShadowAtlasDesc == nullptr ||
                      localShadowAtlasDesc->format != RHIFormat::D32_FLOAT ||
                      localShadowAtlasDesc->dimension !=
                          RHITextureDimension::Texture2D ||
                      localShadowAtlasDesc->width !=
                          data.lighting.localShadowPageResolution ||
                      localShadowAtlasDesc->height !=
                          data.lighting.localShadowPageResolution ||
                      localShadowAtlasDesc->depth != 1 ||
                      localShadowAtlasDesc->mipLevels != 1 ||
                      localShadowAtlasDesc->arraySize !=
                          data.lighting.localShadowPageCapacity ||
                      localShadowAtlasDesc->sampleCount !=
                          RHISampleCount::Count1 ||
                      data.lighting.localShadowPageCount == 0 ||
                      data.lighting.localShadowPageCount >
                          localShadowAtlasDesc->arraySize ||
                      !HasFlag(localShadowAtlasDesc->usage,
                               RHITextureUsage::DepthStencil) ||
                      !HasFlag(localShadowAtlasDesc->usage,
                               RHITextureUsage::ShaderResource))) ||
                    data.ambientOcclusion.extent != RenderOutputExtent{
                        gBuffer0Desc->width, gBuffer0Desc->height} ||
                    gBuffer0Desc->sampleCount != RHISampleCount::Count1)
                {
                    return;
                }

                data.gBuffer0View = DeclareComputeSRV(
                    builder, data.gBuffer0, RHITextureAspect::Color,
                    "DeferredLightingGBuffer0SRV");
                data.gBuffer1View = DeclareComputeSRV(
                    builder, data.gBuffer1, RHITextureAspect::Color,
                    "DeferredLightingGBuffer1SRV");
                data.gBuffer2View = DeclareComputeSRV(
                    builder, data.gBuffer2, RHITextureAspect::Color,
                    "DeferredLightingGBuffer2SRV");
                data.gBuffer3View = DeclareComputeSRV(
                    builder, data.gBuffer3, RHITextureAspect::Color,
                    "DeferredLightingGBuffer3SRV");
                data.deviceDepthView = DeclareComputeSRV(
                    builder, data.deviceDepth, RHITextureAspect::Depth,
                    "DeferredLightingDepthSRV");
                data.hdrSceneColorView = DeclareComputeUAV(
                    builder, data.hdrSceneColor,
                    "DeferredLightingHDRSceneColorUAV", true);
                data.baseIndirectSpecularView = DeclareComputeUAV(
                    builder, data.baseIndirectSpecular,
                    "DeferredLightingBaseIndirectSpecularUAV");
                data.specularResponseView = DeclareComputeUAV(
                    builder, data.specularResponse,
                    "DeferredLightingSpecularResponseUAV");
                data.reflectionGuideView = DeclareComputeUAV(
                    builder, data.reflectionGuide,
                    "DeferredLightingReflectionGuideUAV");
                if (data.baseIndirectDiffuse.IsValid())
                {
                    data.baseIndirectDiffuseView = DeclareComputeUAV(builder,
                        data.baseIndirectDiffuse, "DeferredIndirectDiffuseUAV");
                    data.diffuseResponseView = DeclareComputeUAV(builder,
                        data.diffuseResponse, "DeferredDiffuseResponseUAV");
                    if (!data.baseIndirectDiffuseView.IsValid() || !data.diffuseResponseView.IsValid())
                    {
                        data.executionDiagnostic = "Diffuse replacement views could not be declared";
                        return;
                    }
                }
                data.ambientOcclusionView = DeclareComputeSRV(
                    builder, data.ambientOcclusion.filteredOcclusion,
                    RHITextureAspect::Color,
                    "DeferredLightingAmbientOcclusionSRV");
                data.lighting.lightConstants = builder.Read(
                    data.lighting.lightConstants,
                    MakeRGAccessDesc(
                        RHIResourceState::ConstantBuffer,
                        RHIShaderStage::Compute));
                data.lighting.pointLights = builder.Read(
                    data.lighting.pointLights,
                    MakeRGAccessDesc(
                        RHIResourceState::ShaderResource,
                        RHIShaderStage::Compute));
                data.lighting.spotLights = builder.Read(
                    data.lighting.spotLights,
                    MakeRGAccessDesc(
                        RHIResourceState::ShaderResource,
                        RHIShaderStage::Compute));
                data.lighting.clusterConstants = builder.Read(
                    data.lighting.clusterConstants,
                    MakeRGAccessDesc(
                        RHIResourceState::ConstantBuffer,
                        RHIShaderStage::Compute));
                data.lighting.clusterData = builder.Read(
                    data.lighting.clusterData,
                    MakeRGAccessDesc(
                        RHIResourceState::ShaderResource,
                        RHIShaderStage::Compute));
                data.lighting.clusterLightIndices = builder.Read(
                    data.lighting.clusterLightIndices,
                    MakeRGAccessDesc(
                        RHIResourceState::ShaderResource,
                        RHIShaderStage::Compute));
                data.exposureState = builder.Read(
                    data.exposureState,
                    MakeRGAccessDesc(
                        RHIResourceState::ShaderResource,
                        RHIShaderStage::Compute));
                if (data.lighting.directionalShadowEnabled)
                {
                    data.directionalShadowView = DeclareComputeSRV(
                        builder, data.lighting.directionalShadowMap,
                        RHITextureAspect::Depth,
                        "DeferredLightingDirectionalShadowSRV");
                }
                if (data.lighting.localShadowEnabled)
                {
                    data.localShadowAtlasView = DeclareComputeSRV(
                        builder, data.lighting.localShadowAtlas,
                        RHITextureAspect::Depth,
                        "DeferredLightingLocalShadowAtlasSRV");
                }
                if (data.lighting.textureIBLEnabled)
                {
                    data.irradianceView = DeclareExactComputeIBLSRV(
                        builder, data.lighting.irradiance,
                        data.lighting.expectedIrradianceView,
                        "DeferredLightingIrradianceSRV");
                    data.prefilteredEnvironmentView = DeclareExactComputeIBLSRV(
                        builder, data.lighting.prefilteredEnvironment,
                        data.lighting.expectedPrefilteredEnvironmentView,
                        "DeferredLightingPrefilteredEnvironmentSRV");
                    data.brdfLUTView = DeclareExactComputeIBLSRV(
                        builder, data.lighting.brdfLUT,
                        data.lighting.expectedBRDFLUTView,
                        "DeferredLightingBRDFLUTSRV");
                }
                if (data.execution.view.localIrradianceTexture.IsValid())
                {
                    data.localIrradianceView = DeclareComputeSRV(
                        builder, data.execution.view.localIrradianceTexture,
                        RHITextureAspect::Color, "DeferredLightingLocalIrradianceSRV");
                }
                if (materialTableDesc != nullptr &&
                    IsCanonicalDeferredMaterialTableDesc(
                        *materialTableDesc, data.materialTableMetadata))
                {
                    data.materialTable = builder.Read(
                        data.materialTable,
                        MakeRGAccessDesc(
                            RHIResourceState::ShaderResource,
                            RHIShaderStage::Compute));
                }
                data.inputsValid = data.gBuffer0View.IsValid() &&
                    data.gBuffer1View.IsValid() && data.gBuffer2View.IsValid() &&
                    data.gBuffer3View.IsValid() && data.deviceDepthView.IsValid() &&
                    data.hdrSceneColorView.IsValid() &&
                    data.baseIndirectSpecularView.IsValid() &&
                    data.specularResponseView.IsValid() &&
                    data.reflectionGuideView.IsValid() &&
                    data.ambientOcclusionView.IsValid() &&
                    data.materialTable.IsValid() &&
                    data.exposureState.IsValid() &&
                    data.lighting.lightConstants.IsValid() &&
                    data.lighting.pointLights.IsValid() &&
                    data.lighting.spotLights.IsValid() &&
                    data.lighting.clusterConstants.IsValid() &&
                    data.lighting.clusterData.IsValid() &&
                    data.lighting.clusterLightIndices.IsValid() &&
                    (!data.lighting.directionalShadowEnabled ||
                     data.directionalShadowView.IsValid()) &&
                    (!data.lighting.localShadowEnabled ||
                     data.localShadowAtlasView.IsValid()) &&
                    (!data.execution.view.localIrradianceTexture.IsValid() ||
                     data.localIrradianceView.IsValid()) &&
                    (!data.lighting.textureIBLEnabled ||
                     (data.irradianceView.IsValid() &&
                      data.prefilteredEnvironmentView.IsValid() &&
                      data.brdfLUTView.IsValid())) &&
                    materialTableDesc != nullptr &&
                    IsCanonicalDeferredMaterialTableDesc(
                        *materialTableDesc, data.materialTableMetadata);
            },
            [](const DeferredLightingGraphPassData& data,
               RenderGraphPassContext& context)
            {
                if (data.execution.localDispatch)
                {
                    data.execution.localDispatch->dispatched.store(false, std::memory_order_release);
                }
                RequiredPassExecutionGuard executionGuard(
                    context,
                    data.executionDiagnostic,
                    "DeferredLighting did not record its required compute dispatch");
                data.stats.inputsDeclared = data.inputsValid;
                data.stats.resourceViewsDeclared = data.gBuffer0View.IsValid() &&
                    data.gBuffer1View.IsValid() && data.gBuffer2View.IsValid() &&
                    data.gBuffer3View.IsValid() && data.deviceDepthView.IsValid() &&
                    data.hdrSceneColorView.IsValid() &&
                    data.baseIndirectSpecularView.IsValid() &&
                    data.specularResponseView.IsValid() &&
                    data.reflectionGuideView.IsValid() &&
                    data.ambientOcclusionView.IsValid() &&
                    data.materialTable.IsValid() &&
                    data.exposureState.IsValid() &&
                    data.lighting.lightConstants.IsValid() &&
                    data.lighting.pointLights.IsValid() &&
                    data.lighting.spotLights.IsValid() &&
                    data.lighting.clusterConstants.IsValid() &&
                    data.lighting.clusterData.IsValid() &&
                    data.lighting.clusterLightIndices.IsValid() &&
                    (!data.lighting.directionalShadowEnabled ||
                     data.directionalShadowView.IsValid()) &&
                    (!data.lighting.localShadowEnabled ||
                     data.localShadowAtlasView.IsValid()) &&
                    (!data.execution.view.localIrradianceTexture.IsValid() ||
                     data.localIrradianceView.IsValid()) &&
                    (!data.lighting.textureIBLEnabled ||
                     (data.irradianceView.IsValid() &&
                      data.prefilteredEnvironmentView.IsValid() &&
                      data.brdfLUTView.IsValid()));

                if (!data.inputsValid || !data.execution.IsComplete())
                {
                    data.executionDiagnostic =
                        "Deferred lighting graph inputs or sealed native dependencies are invalid";
                    return;
                }

                RHITexture* gBuffer0 = context.GetTexture(data.gBuffer0);
                RHITexture* gBuffer1 = context.GetTexture(data.gBuffer1);
                RHITexture* gBuffer2 = context.GetTexture(data.gBuffer2);
                RHITexture* gBuffer3 = context.GetTexture(data.gBuffer3);
                RHITexture* depth = context.GetTexture(data.deviceDepth);
                RHITexture* hdrSceneColor = context.GetTexture(data.hdrSceneColor);
                RHITexture* baseIndirectSpecular = context.GetTexture(
                    data.baseIndirectSpecular);
                RHITexture* specularResponse = context.GetTexture(
                    data.specularResponse);
                RHITexture* reflectionGuide = context.GetTexture(
                    data.reflectionGuide);
                RHITexture* ambientOcclusion = context.GetTexture(
                    data.ambientOcclusion.filteredOcclusion);
                RHITexture* localShadowAtlas =
                    data.lighting.localShadowEnabled
                        ? context.GetTexture(data.lighting.localShadowAtlas)
                        : nullptr;
                RHIBuffer* materialTable = context.GetBuffer(data.materialTable);
                RHIBuffer* exposureState = context.GetBuffer(data.exposureState);
                RHIBuffer* lightConstants =
                    context.GetBuffer(data.lighting.lightConstants);
                RHIBuffer* pointLights = context.GetBuffer(data.lighting.pointLights);
                RHIBuffer* spotLights = context.GetBuffer(data.lighting.spotLights);
                RHIBuffer* clusterConstants =
                    context.GetBuffer(data.lighting.clusterConstants);
                RHIBuffer* clusterData = context.GetBuffer(data.lighting.clusterData);
                RHIBuffer* clusterLightIndices =
                    context.GetBuffer(data.lighting.clusterLightIndices);
                if (gBuffer0 == nullptr || gBuffer1 == nullptr ||
                    gBuffer2 == nullptr || gBuffer3 == nullptr ||
                    depth == nullptr || hdrSceneColor == nullptr ||
                    baseIndirectSpecular == nullptr ||
                    specularResponse == nullptr ||
                    reflectionGuide == nullptr ||
                    ambientOcclusion == nullptr ||
                    exposureState == nullptr ||
                    lightConstants == nullptr || pointLights == nullptr ||
                    spotLights == nullptr || clusterConstants == nullptr ||
                    clusterData == nullptr || clusterLightIndices == nullptr)
                {
                    data.executionDiagnostic =
                        "Deferred lighting could not resolve graph-owned resources";
                    return;
                }
                const FrameLightResources frozenLightResources =
                    data.lighting.frozenLightResources.Borrow();
                if (lightConstants != frozenLightResources.lightConstantsBuffer ||
                    pointLights != frozenLightResources.pointLightsBuffer ||
                    spotLights != frozenLightResources.spotLightsBuffer ||
                    clusterConstants != frozenLightResources.clusterConstantsBuffer ||
                    clusterData != frozenLightResources.clusterBuffer ||
                    clusterLightIndices !=
                        frozenLightResources.clusterLightIndexBuffer)
                {
                    data.executionDiagnostic =
                        "Deferred lighting graph imports do not match its frozen LightingFramePlan buffers";
                    return;
                }
                if (materialTable == nullptr ||
                    !IsCanonicalDeferredMaterialTable(
                        *materialTable, data.materialTableMetadata))
                {
                    data.executionDiagnostic =
                        "Deferred lighting received an invalid material parameter table";
                    return;
                }

                RHITextureView* gBuffer0View =
                    context.GetTextureView(data.gBuffer0View);
                RHITextureView* gBuffer1View =
                    context.GetTextureView(data.gBuffer1View);
                RHITextureView* gBuffer2View =
                    context.GetTextureView(data.gBuffer2View);
                RHITextureView* gBuffer3View =
                    context.GetTextureView(data.gBuffer3View);
                RHITextureView* depthView =
                    context.GetTextureView(data.deviceDepthView);
                RHITextureView* hdrSceneColorView =
                    context.GetTextureView(data.hdrSceneColorView);
                RHITextureView* baseIndirectSpecularView =
                    context.GetTextureView(data.baseIndirectSpecularView);
                RHITextureView* specularResponseView =
                    context.GetTextureView(data.specularResponseView);
                RHITextureView* reflectionGuideView =
                    context.GetTextureView(data.reflectionGuideView);
                RHITextureView* ambientOcclusionView =
                    context.GetTextureView(data.ambientOcclusionView);
                RHITextureView* directionalShadowView =
                    data.lighting.directionalShadowEnabled
                        ? context.GetTextureView(data.directionalShadowView)
                        : nullptr;
                RHITextureView* localShadowAtlasView =
                    data.lighting.localShadowEnabled
                        ? context.GetTextureView(data.localShadowAtlasView)
                        : nullptr;
                RHITextureView* irradianceView =
                    data.lighting.textureIBLEnabled
                        ? context.GetTextureView(data.irradianceView)
                        : nullptr;
                RHITextureView* prefilteredEnvironmentView =
                    data.lighting.textureIBLEnabled
                        ? context.GetTextureView(data.prefilteredEnvironmentView)
                        : nullptr;
                RHITextureView* brdfLUTView =
                    data.lighting.textureIBLEnabled
                        ? context.GetTextureView(data.brdfLUTView)
                        : nullptr;
                if (gBuffer0View == nullptr || gBuffer1View == nullptr ||
                    gBuffer2View == nullptr || gBuffer3View == nullptr ||
                    depthView == nullptr || hdrSceneColorView == nullptr ||
                    baseIndirectSpecularView == nullptr ||
                    specularResponseView == nullptr ||
                    reflectionGuideView == nullptr ||
                    ambientOcclusionView == nullptr ||
                    reflectionGuide == baseIndirectSpecular ||
                    reflectionGuide == specularResponse ||
                    reflectionGuide == hdrSceneColor ||
                    reflectionGuide == gBuffer1 ||
                    baseIndirectSpecular == specularResponse ||
                    baseIndirectSpecular == hdrSceneColor ||
                    specularResponse == hdrSceneColor ||
                    baseIndirectSpecularView->GetTexture() !=
                        baseIndirectSpecular ||
                    specularResponseView->GetTexture() != specularResponse ||
                    reflectionGuideView->GetTexture() != reflectionGuide ||
                    baseIndirectSpecularView->GetFormat() !=
                        RHIFormat::RGBA16_FLOAT ||
                    specularResponseView->GetFormat() !=
                        RHIFormat::RGBA16_FLOAT ||
                    reflectionGuideView->GetFormat() !=
                        RHIFormat::RGBA16_FLOAT ||
                    baseIndirectSpecular->GetWidth() !=
                        hdrSceneColor->GetWidth() ||
                    baseIndirectSpecular->GetHeight() !=
                        hdrSceneColor->GetHeight() ||
                    specularResponse->GetWidth() != hdrSceneColor->GetWidth() ||
                    specularResponse->GetHeight() != hdrSceneColor->GetHeight() ||
                    reflectionGuide->GetWidth() != hdrSceneColor->GetWidth() ||
                    reflectionGuide->GetHeight() != hdrSceneColor->GetHeight() ||
                    ambientOcclusionView->GetTexture() != ambientOcclusion ||
                    ambientOcclusionView->GetFormat() != RHIFormat::R8_UNORM ||
                    ambientOcclusion->GetWidth() != hdrSceneColor->GetWidth() ||
                    ambientOcclusion->GetHeight() != hdrSceneColor->GetHeight())
                {
                    data.executionDiagnostic =
                        "Deferred lighting could not resolve graph-owned texture views";
                    return;
                }
                if ((data.lighting.directionalShadowEnabled &&
                     directionalShadowView == nullptr) ||
                    (data.lighting.localShadowEnabled &&
                     (localShadowAtlas == nullptr ||
                      localShadowAtlasView == nullptr ||
                      localShadowAtlasView->GetTexture() != localShadowAtlas ||
                      localShadowAtlasView->GetFormat() !=
                          RHIFormat::D32_FLOAT ||
                      localShadowAtlas->GetDimension() !=
                          RHITextureDimension::Texture2D ||
                      localShadowAtlasView->GetSubresourceRange().baseMipLevel != 0 ||
                      (localShadowAtlasView->GetSubresourceRange().mipLevelCount != 1 &&
                       localShadowAtlasView->GetSubresourceRange().mipLevelCount !=
                           RVX_ALL_MIPS) ||
                      localShadowAtlasView->GetSubresourceRange().baseArrayLayer != 0 ||
                      (localShadowAtlasView->GetSubresourceRange().arrayLayerCount !=
                           data.lighting.localShadowPageCapacity &&
                       localShadowAtlasView->GetSubresourceRange().arrayLayerCount !=
                           RVX_ALL_LAYERS) ||
                      localShadowAtlasView->GetSubresourceRange().aspect !=
                          RHITextureAspect::Depth)) ||
                    (data.lighting.textureIBLEnabled &&
                     (irradianceView == nullptr ||
                      prefilteredEnvironmentView == nullptr ||
                      brdfLUTView == nullptr)))
                {
                    data.executionDiagnostic =
                        "Deferred lighting could not resolve required LightingFramePlan views";
                    return;
                }

                const auto isExactIBLView = [](
                    RHITextureView* graphView,
                    const RHITextureViewRef& expectedView) noexcept
                {
                    if (graphView == nullptr || !expectedView ||
                        graphView->GetTexture() != expectedView->GetTexture() ||
                        graphView->GetFormat() != expectedView->GetFormat())
                    {
                        return false;
                    }
                    const RHISubresourceRange& graphRange =
                        graphView->GetSubresourceRange();
                    const RHISubresourceRange& expectedRange =
                        expectedView->GetSubresourceRange();
                    return graphRange.baseMipLevel == expectedRange.baseMipLevel &&
                        graphRange.mipLevelCount == expectedRange.mipLevelCount &&
                        graphRange.baseArrayLayer == expectedRange.baseArrayLayer &&
                        graphRange.arrayLayerCount == expectedRange.arrayLayerCount &&
                        graphRange.aspect == expectedRange.aspect;
                };
                const bool exactIBLViews = !data.lighting.textureIBLEnabled ||
                    (isExactIBLView(
                         irradianceView,
                         data.lighting.expectedIrradianceView) &&
                     isExactIBLView(
                         prefilteredEnvironmentView,
                         data.lighting.expectedPrefilteredEnvironmentView) &&
                     isExactIBLView(
                         brdfLUTView,
                         data.lighting.expectedBRDFLUTView));
                if (!exactIBLViews)
                {
                    data.executionDiagnostic =
                        "Deferred lighting graph IBL views do not match its retained LightingFramePlan allocations";
                    return;
                }

                LightingBindingSnapshotRequest snapshotRequest;
                snapshotRequest.lightingPlanIdentity =
                    data.lighting.lightingPlanIdentity;
                snapshotRequest.frozenLightResources =
                    data.lighting.frozenLightResources;
                snapshotRequest.directionalShadow.enabled =
                    data.lighting.directionalShadowEnabled;
                snapshotRequest.directionalShadow.shadowMapView =
                    directionalShadowView;
                // GFX08 deferred lighting does not consume RT shadow masks.
                // It must therefore only be selected for views that do not
                // request that optional path; no fallback can hide a mismatch.
                snapshotRequest.rayTracedShadow.enabled = false;
                snapshotRequest.localShadow.enabled =
                    data.lighting.localShadowEnabled;
                snapshotRequest.localShadow.depthAtlasView =
                    localShadowAtlasView;
                if (data.lighting.localShadowEnabled)
                {
                    snapshotRequest.localShadow.localShadowPlanIdentity =
                        data.lighting.localShadowPlanIdentity;
                    snapshotRequest.localShadow.atlasPlanIdentity =
                        data.lighting.localShadowAtlasPlanIdentity;
                    snapshotRequest.localShadow.atlasGeneration =
                        data.lighting.localShadowAtlasGeneration;
                    snapshotRequest.localShadow.pageCount =
                        data.lighting.localShadowPageCount;
                    snapshotRequest.localShadow.pageResolution =
                        data.lighting.localShadowPageResolution;
                    snapshotRequest.localShadow.pageCapacity =
                        data.lighting.localShadowPageCapacity;
                }
                snapshotRequest.environmentIBL.enabled =
                    data.lighting.textureIBLEnabled;
                snapshotRequest.environmentIBL.irradianceView = irradianceView;
                snapshotRequest.environmentIBL.prefilteredEnvironmentView =
                    prefilteredEnvironmentView;
                snapshotRequest.environmentIBL.brdfLUTView = brdfLUTView;
                snapshotRequest.exposureStateBuffer = RHIBufferRef(exposureState);
                snapshotRequest.ambientOcclusionView =
                    RHITextureViewRef(ambientOcclusionView);
                snapshotRequest.ambientOcclusionFieldHash =
                    data.ambientOcclusion.fieldContentHash;

                LightingBindingSnapshot lightingSnapshot;
                if (data.execution.view.rayTracedShadowEnabled != 0 ||
                    !data.execution.pipelineCache->CreateLightingBindingSnapshot(
                        data.execution.view, snapshotRequest, lightingSnapshot, &context) ||
                    !lightingSnapshot.IsValid() ||
                    !lightingSnapshot.MatchesLightingPlan(
                        data.lighting.lightingPlanIdentity))
                {
                    data.executionDiagnostic =
                        "Deferred lighting could not seal its record-owned LightingFramePlan snapshot";
                    return;
                }

                if (!data.execution.pipelineBinding.IsComplete())
                {
                    data.executionDiagnostic =
                        "Deferred lighting lost its sealed native pipeline or descriptor layout";
                    return;
                }

                RHITextureView* localView = nullptr;
                if (data.execution.view.localIrradianceTexture.IsValid())
                {
                    localView = context.GetTextureView(data.localIrradianceView);
                    RHITexture* const texture =
                        context.GetTexture(data.execution.view.localIrradianceTexture);
                    if (!data.execution.localDispatch ||
                        !IsLocalIrradianceView(texture, localView) ||
                        lightingSnapshot.environmentIBLIrradianceView.Get() != irradianceView ||
                        lightingSnapshot.environmentIBLPrefilteredView.Get() != prefilteredEnvironmentView ||
                        lightingSnapshot.environmentIBLBRDFLUTView.Get() != brdfLUTView ||
                        texture == brdfLUTView->GetTexture() ||
                        !context.RetainSubmissionResource(Ref<RefCounted>(localView)))
                    {
                        data.executionDiagnostic =
                            "Deferred lighting could not seal the requested local irradiance table";
                        return;
                    }
                }

                const RGConstantRange frameConstants = UploadDeferredLightingConstants(
                    context, *data.execution.device, data.execution.view,
                    data.execution.depthClearValue, data.execution.reverseZ,
                    localView != nullptr, hdrSceneColor->GetWidth(), hdrSceneColor->GetHeight());
                if (!frameConstants)
                {
                    data.executionDiagnostic = "Deferred lighting could not publish its graph frame constants";
                    return;
                }
                data.stats.constantsUploaded = true;

                RHIDescriptorSetDesc descriptorSetDesc;
                descriptorSetDesc.layout = data.execution.pipelineBinding.setLayout.Get();
                descriptorSetDesc.debugName = "DeferredLightingDescriptorSet";
                descriptorSetDesc.BindBuffer(
                    0, frameConstants.buffer, frameConstants.offset, frameConstants.size);
                descriptorSetDesc.BindTexture(1, gBuffer0View);
                descriptorSetDesc.BindTexture(2, gBuffer1View);
                descriptorSetDesc.BindTexture(3, gBuffer2View);
                descriptorSetDesc.BindTexture(4, gBuffer3View);
                descriptorSetDesc.BindTexture(5, depthView);
                descriptorSetDesc.BindTexture(6, hdrSceneColorView);
                descriptorSetDesc.BindBuffer(
                    7, materialTable, 0, materialTable->GetSize());
                descriptorSetDesc.BindTexture(
                    8, lightingSnapshot.directionalShadowView.Get());
                descriptorSetDesc.BindSampler(
                    9, lightingSnapshot.directionalShadowSampler.Get());
                descriptorSetDesc.BindBuffer(
                    10, lightingSnapshot.lightConstantsBuffer.Get(), 0,
                    AlignDeferredLightingConstantBufferSize(sizeof(LightConstants)));
                descriptorSetDesc.BindBuffer(
                    11, lightingSnapshot.pointLightsBuffer.Get());
                descriptorSetDesc.BindBuffer(
                    12, lightingSnapshot.spotLightsBuffer.Get());
                descriptorSetDesc.BindBuffer(
                    13, lightingSnapshot.clusterConstantsBuffer.Get(), 0,
                    AlignDeferredLightingConstantBufferSize(sizeof(GPUClusterConstants)));
                descriptorSetDesc.BindBuffer(
                    14, lightingSnapshot.clusterBuffer.Get());
                descriptorSetDesc.BindBuffer(
                    15, lightingSnapshot.clusterLightIndexBuffer.Get());
                descriptorSetDesc.BindTexture(
                    16, lightingSnapshot.environmentIBLIrradianceView.Get());
                descriptorSetDesc.BindTexture(
                    17, lightingSnapshot.environmentIBLPrefilteredView.Get());
                descriptorSetDesc.BindTexture(
                    18, lightingSnapshot.environmentIBLBRDFLUTView.Get());
                descriptorSetDesc.BindSampler(
                    19, lightingSnapshot.environmentIBLSampler.Get());
                descriptorSetDesc.BindBuffer(
                    20, lightingSnapshot.viewConstantBuffer.Get(),
                    lightingSnapshot.viewConstantOffset, lightingSnapshot.viewConstantSize);
                descriptorSetDesc.BindBuffer(
                    RVX_DEFERRED_LIGHTING_EXPOSURE_STATE_BINDING,
                    exposureState);
                descriptorSetDesc.BindTexture(
                    RVX_DEFERRED_LIGHTING_AMBIENT_OCCLUSION_BINDING,
                    ambientOcclusionView);
                descriptorSetDesc.BindTexture(
                    RVX_DEFERRED_LIGHTING_LOCAL_SHADOW_ATLAS_BINDING,
                    lightingSnapshot.localShadowAtlasView.Get());
                descriptorSetDesc.BindTexture(
                    RVX_DEFERRED_LIGHTING_BASE_INDIRECT_SPECULAR_BINDING,
                    baseIndirectSpecularView);
                descriptorSetDesc.BindTexture(
                    RVX_DEFERRED_LIGHTING_SPECULAR_RESPONSE_BINDING,
                    specularResponseView);
                descriptorSetDesc.BindTexture(
                    RVX_DEFERRED_LIGHTING_REFLECTION_GUIDE_BINDING,
                    reflectionGuideView);
                if (data.baseIndirectDiffuse.IsValid())
                {
                    auto* baseline = context.GetTextureView(data.baseIndirectDiffuseView);
                    auto* response = context.GetTextureView(data.diffuseResponseView);
                    if (!baseline || !response ||
                        baseline->GetTexture() != context.GetTexture(data.baseIndirectDiffuse) ||
                        response->GetTexture() != context.GetTexture(data.diffuseResponse) ||
                        baseline->GetTexture() == response->GetTexture() ||
                        !context.RetainSubmissionResource(Ref<RefCounted>(baseline)) ||
                        !context.RetainSubmissionResource(Ref<RefCounted>(response)))
                    {
                        data.executionDiagnostic = "Diffuse replacement resources could not be sealed";
                        return;
                    }
                    descriptorSetDesc.BindTexture(27, baseline);
                    descriptorSetDesc.BindTexture(28, response);
                }

                descriptorSetDesc.BindTexture(
                    RVX_DEFERRED_LIGHTING_LOCAL_IRRADIANCE_BINDING,
                    localView ? localView : lightingSnapshot.environmentIBLBRDFLUTView.Get());

                RHIDescriptorSetRef descriptorSet =
                    data.execution.device->CreateDescriptorSet(descriptorSetDesc);
                if (!descriptorSet)
                {
                    data.executionDiagnostic =
                        "Deferred lighting could not create its record-owned descriptor set";
                    return;
                }
                data.stats.descriptorSetCreated = true;

                if (!context.RetainSubmissionResource(descriptorSet) ||
                    !data.execution.pipelineBinding.RetainForSubmission(context) ||
                    !context.RetainSubmissionResource(
                        Ref<RefCounted>(lightingSnapshot.frameDescriptorSet)) ||
                    !context.RetainSubmissionResource(
                        Ref<RefCounted>(lightingSnapshot.frameSetLayout)) ||
                    !context.RetainSubmissionResource(
                        Ref<RefCounted>(lightingSnapshot.viewConstantBuffer)) ||
                    !context.RetainSubmissionResource(
                        Ref<RefCounted>(lightingSnapshot.directionalShadowView)) ||
                    !context.RetainSubmissionResource(
                        Ref<RefCounted>(lightingSnapshot.directionalShadowSampler)) ||
                    !context.RetainSubmissionResource(
                        Ref<RefCounted>(lightingSnapshot.localShadowAtlasView)) ||
                    !context.RetainSubmissionResource(
                        Ref<RefCounted>(lightingSnapshot.lightConstantsBuffer)) ||
                    !context.RetainSubmissionResource(
                        Ref<RefCounted>(lightingSnapshot.pointLightsBuffer)) ||
                    !context.RetainSubmissionResource(
                        Ref<RefCounted>(lightingSnapshot.spotLightsBuffer)) ||
                    !context.RetainSubmissionResource(
                        Ref<RefCounted>(lightingSnapshot.clusterConstantsBuffer)) ||
                    !context.RetainSubmissionResource(
                        Ref<RefCounted>(lightingSnapshot.clusterBuffer)) ||
                    !context.RetainSubmissionResource(
                        Ref<RefCounted>(lightingSnapshot.clusterLightIndexBuffer)) ||
                    !context.RetainSubmissionResource(
                        Ref<RefCounted>(lightingSnapshot.environmentIBLIrradianceView)) ||
                    !context.RetainSubmissionResource(
                        Ref<RefCounted>(lightingSnapshot.environmentIBLPrefilteredView)) ||
                    !context.RetainSubmissionResource(
                        Ref<RefCounted>(lightingSnapshot.environmentIBLBRDFLUTView)) ||
                    !context.RetainSubmissionResource(
                        Ref<RefCounted>(lightingSnapshot.environmentIBLSampler)) ||
                    !context.RetainSubmissionResource(
                        Ref<RefCounted>(lightingSnapshot.ambientOcclusionView)) ||
                    !context.RetainSubmissionResource(
                        Ref<RefCounted>(lightingSnapshot.exposureStateBuffer)) ||
                    !context.RetainSubmissionResource(
                        Ref<RefCounted>(exposureState)))
                {
                    data.executionDiagnostic =
                        "Deferred lighting submission ownership rejected record-local resources";
                    return;
                }

                const uint32 width = hdrSceneColor->GetWidth();
                const uint32 height = hdrSceneColor->GetHeight();
                const uint32 groupsX =
                    (width + RVX_DEFERRED_LIGHTING_THREAD_GROUP_SIZE - 1) /
                    RVX_DEFERRED_LIGHTING_THREAD_GROUP_SIZE;
                const uint32 groupsY =
                    (height + RVX_DEFERRED_LIGHTING_THREAD_GROUP_SIZE - 1) /
                    RVX_DEFERRED_LIGHTING_THREAD_GROUP_SIZE;

                RHICommandContext& commands = context.Commands();
                commands.SetPipeline(data.execution.pipelineBinding.pipeline.Get());
                commands.SetDescriptorSet(0, descriptorSet.Get());
                commands.Dispatch(groupsX, groupsY, 1);

                data.stats.dispatchGroupCountX = groupsX;
                data.stats.dispatchGroupCountY = groupsY;
                data.stats.dispatchPixelCount =
                    static_cast<uint64>(width) * static_cast<uint64>(height);
                data.stats.dispatchRecorded = true;
                if (data.lighting.recordResults != nullptr)
                {
                    RenderLightingSurfaceExecutionEvidence evidence;
                    evidence.lightingPlanIdentity =
                        data.lighting.lightingPlanIdentity;
                    evidence.route =
                        RenderLightingSurfaceRoute::DeferredOpaque;
                    evidence.frozenBufferMask = 0x3fu;
                    evidence.directionalShadowBound =
                        data.lighting.directionalShadowEnabled;
                    evidence.localShadowBound =
                        data.lighting.localShadowEnabled;
                    if (data.lighting.localShadowEnabled)
                    {
                        evidence.localShadowPlanIdentity =
                            data.lighting.localShadowPlanIdentity;
                        evidence.localShadowAtlasPlanIdentity =
                            data.lighting.localShadowAtlasPlanIdentity;
                        evidence.localShadowAtlasGeneration =
                            data.lighting.localShadowAtlasGeneration;
                        evidence.localShadowPageCount =
                            data.lighting.localShadowPageCount;
                    }
                    evidence.textureIBLBound =
                        data.lighting.textureIBLEnabled;
                    evidence.exactIBLViews = exactIBLViews;
                    evidence.ambientOcclusionFieldContentHash =
                        data.ambientOcclusion.fieldContentHash;
                    evidence.workCount = data.stats.dispatchPixelCount;
                    evidence.executed = true;
                    if (!data.lighting.recordResults
                             ->RecordLightingSurfaceExecution(evidence))
                    {
                        data.executionDiagnostic =
                            "Deferred lighting could not publish its exact execution evidence";
                        return;
                    }
                }
                if (localView)
                {
                    data.execution.localDispatch->dispatched.store(true, std::memory_order_release);
                }
                executionGuard.MarkSucceeded();
            });
        if (!registered)
        {
            m_unsupportedReason =
                "Deferred lighting could not register its feature graph pass";
        }
        else
        {
            m_dispatchRecord = execution.localDispatch;
        }
        return registered;
    }

} // namespace RVX
