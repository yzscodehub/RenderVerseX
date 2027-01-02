#include "Render/Passes/RayTracedReflectionCompositePass.h"

#include "Core/Log.h"
#include "Render/Graph/ResourceViewCache.h"
#include "Render/Passes/RayTracedReflectionDenoisePass.h"
#include "Render/Passes/RayTracedReflectionPass.h"
#include "Render/PipelineCache.h"
#include "Render/Pipelines/RayTracingPipelines.h"
#include "Render/Renderer/ViewData.h"
#include "Resources/RenderSubmissionResourceBatch.h"
#include "RHI/RHIRenderPass.h"

#include <cstring>

namespace RVX
{
    namespace
    {
        constexpr uint64 RVX_RAY_TRACED_REFLECTION_COMPOSITE_CONSTANT_BUFFER_ALIGNMENT = 256;

        uint64 AlignRayTracedReflectionCompositeConstantBufferSize(uint64 size)
        {
            return (size + RVX_RAY_TRACED_REFLECTION_COMPOSITE_CONSTANT_BUFFER_ALIGNMENT - 1) &
                   ~(RVX_RAY_TRACED_REFLECTION_COMPOSITE_CONSTANT_BUFFER_ALIGNMENT - 1);
        }

        struct RayTracedReflectionCompositeGPUConstants
        {
            float intensityScale = 1.0f;
            float padding[3] = {0.0f, 0.0f, 0.0f};
        };

        struct RayTracedReflectionCompositeFrameState
        {
            RenderPassExecutionData execution{};
            bool contextValid = false;
            bool legacyAdapter = false;
        };

        void PublishRayTracedReflectionCompositeRecordStats(
            const RenderPassExecutionData& execution,
            bool legacyAdapter,
            const RayTracedReflectionCompositePassStats& stats)
        {
            // Legacy ViewData adapters are retained for test/compatibility
            // execution only and cannot contribute qualification evidence.
            if (!legacyAdapter && execution.results != nullptr &&
                execution.results->identity == execution.identity)
            {
                execution.results->rayTracedReflectionCompositeStats = stats;
            }
        }
    } // namespace

    void RayTracedReflectionCompositePass::OnAdd(IRHIDevice* device)
    {
        m_device = device;
    }

    void RayTracedReflectionCompositePass::OnRemove()
    {
        m_device = nullptr;
        m_rtPipelines = nullptr;
        m_viewCache = nullptr;
        m_reflectionPass = nullptr;
        m_denoisePass = nullptr;
        m_reflectionReadHandle = {};
        m_colorTargetHandle = {};
        m_reflectionViewHandle = {};
        m_colorTargetViewHandle = {};
        m_constantBuffer.Reset();
        m_sampler.Reset();
        m_stats = {};
        m_enabled = false;
    }

    void RayTracedReflectionCompositePass::SetResources(PipelineCache* pipelineCache,
                                                        ResourceViewCache* viewCache)
    {
        auto* pipelines = pipelineCache ? pipelineCache->GetRayTracingPipelineProvider() : nullptr;
        IRHIDevice* newDevice = pipelines ? pipelines->GetDevice() : nullptr;
        if (newDevice != m_device)
        {
            m_constantBuffer.Reset();
            m_sampler.Reset();
            m_device = newDevice;
        }

        m_rtPipelines = pipelines;
        m_viewCache = viewCache;
    }

    bool RayTracedReflectionCompositePass::IsSupported() const
    {
        if (!m_enabled)
        {
            m_unsupportedReason = "Ray traced reflection composite has not been requested";
            return false;
        }

        if (!m_reflectionPass)
        {
            m_unsupportedReason = "Ray traced reflection composite requires a reflection source pass";
            return false;
        }

        if (!m_reflectionPass->IsEnabled())
        {
            m_unsupportedReason = "Ray traced reflection source pass is not enabled";
            return false;
        }

        if (!m_rtPipelines || !m_rtPipelines->IsReady())
        {
            m_unsupportedReason = "Ray traced reflection composite requires an initialized PipelineCache";
            return false;
        }

        if (!m_viewCache || !m_viewCache->IsInitialized())
        {
            m_unsupportedReason = "Ray traced reflection composite requires an initialized ResourceViewCache";
            return false;
        }

        if (!m_rtPipelines->GetRayTracedReflectionCompositeSetLayout() ||
            !m_rtPipelines->GetRayTracedReflectionCompositePipeline())
        {
            m_unsupportedReason = "Ray traced reflection composite pipeline resources are not available";
            return false;
        }

        m_unsupportedReason.clear();
        return true;
    }

    void RayTracedReflectionCompositePass::AddToGraph(
        RenderGraph& graph,
        const ViewData& view)
    {
        AddToGraph(graph, MakeRenderPassRecordContext(graph, view));
    }

    void RayTracedReflectionCompositePass::AddToGraph(
        RenderGraph& graph,
        const RenderPassRecordContext& context)
    {
        const RenderPassExecutionData execution =
            MakeRenderPassExecutionData(context);
        const bool contextValid = context.MatchesTargetGraph(graph) &&
            execution.MatchesTargetGraph(graph);
        const bool legacyAdapter = context.legacyAdapter;

        graph.AddPass<RayTracedReflectionCompositeFrameState>(
            GetName(),
            GetPassType(),
            [this, execution, contextValid, legacyAdapter](
                RenderGraphBuilder& builder,
                RayTracedReflectionCompositeFrameState& data)
            {
                data.execution = execution;
                data.contextValid = contextValid;
                data.legacyAdapter = legacyAdapter;
                if (!data.contextValid)
                {
                    return;
                }
                Setup(builder, data.execution.view);
                PublishRayTracedReflectionCompositeRecordStats(
                    data.execution, data.legacyAdapter, m_stats);
            },
            [this](const RayTracedReflectionCompositeFrameState& data,
                   RenderGraphPassContext& graphContext)
            {
                if (!data.contextValid)
                {
                    return;
                }
                Execute(graphContext, data.execution.view);
                PublishRayTracedReflectionCompositeRecordStats(
                    data.execution, data.legacyAdapter, m_stats);
            });
    }

    void RayTracedReflectionCompositePass::Setup(RenderGraphBuilder& builder, const ViewData& view)
    {
        m_stats = {};
        m_stats.requested = m_enabled;
        m_stats.supported = IsSupported();
        m_stats.sourcePassEnabled = m_reflectionPass && m_reflectionPass->IsEnabled();
        m_stats.denoiseRequested = m_denoisePass && m_denoisePass->IsRequestedEnabled();
        m_stats.width = view.viewportWidth;
        m_stats.height = view.viewportHeight;
        m_reflectionReadHandle = {};
        m_colorTargetHandle = {};
        m_reflectionViewHandle = {};
        m_colorTargetViewHandle = {};
        m_outputFormat = RHIFormat::Unknown;

        if (!m_stats.supported ||
            !m_stats.sourcePassEnabled ||
            !view.colorTarget.IsValid())
        {
            return;
        }

        RGTextureHandle reflectionHandle;
        if (m_denoisePass && m_denoisePass->IsEnabled())
        {
            const RGTextureHandle denoisedHandle = m_denoisePass->GetDenoisedReflectionHandle();
            m_stats.denoisedSourceAvailable = denoisedHandle.IsValid();
            if (m_stats.denoisedSourceAvailable)
            {
                reflectionHandle = denoisedHandle;
                m_stats.denoisedSourceUsed = true;
                m_stats.source = RayTracedReflectionCompositeSource::DenoisedReflection;
            }
        }

        if (!reflectionHandle.IsValid())
        {
            reflectionHandle = m_reflectionPass->GetReflectionHandle();
            m_stats.rawSourceUsed = reflectionHandle.IsValid();
            m_stats.denoiseFallbackToRaw = m_stats.rawSourceUsed && m_stats.denoiseRequested;
            if (m_stats.rawSourceUsed)
            {
                m_stats.source = RayTracedReflectionCompositeSource::RawReflection;
            }
        }

        m_stats.reflectionHandleAvailable = reflectionHandle.IsValid();
        if (!m_stats.reflectionHandleAvailable)
            return;

        m_reflectionReadHandle = reflectionHandle;
        if (const RHITextureDesc* reflectionDesc =
                builder.GetTextureDesc(m_reflectionReadHandle))
        {
            RHITextureViewDesc viewDesc;
            viewDesc.format = reflectionDesc->format;
            viewDesc.dimension = reflectionDesc->dimension;
            viewDesc.subresourceRange = RHISubresourceRange::All();
            viewDesc.type = RHITextureViewType::ShaderResource;
            viewDesc.debugName = "RayTracedReflectionCompositeSRV";
            m_reflectionViewHandle = builder.CreateTextureView(
                m_reflectionReadHandle, viewDesc);
            m_reflectionViewHandle = builder.Read(
                m_reflectionViewHandle,
                MakeRGAccessDesc(
                    RHIResourceState::ShaderResource,
                    RHIShaderStage::Pixel));
        }
        m_colorTargetHandle = view.colorTarget;
        if (const RHITextureDesc* colorDesc =
                builder.GetTextureDesc(m_colorTargetHandle))
        {
            m_outputFormat = colorDesc->format;
            RHITextureViewDesc viewDesc;
            viewDesc.format = colorDesc->format;
            viewDesc.dimension = colorDesc->dimension;
            viewDesc.subresourceRange = RHISubresourceRange::All();
            viewDesc.type = RHITextureViewType::RenderTarget;
            viewDesc.debugName = "RayTracedReflectionCompositeRTV";
            m_colorTargetViewHandle = builder.CreateTextureView(
                m_colorTargetHandle, viewDesc);
            m_colorTargetViewHandle = builder.ReadWrite(
                m_colorTargetViewHandle,
                MakeRGAccessDesc(
                    RHIResourceState::RenderTarget,
                    RHIShaderStage::Pixel));
        }
        m_stats.outputDeclared = m_reflectionViewHandle.IsValid() &&
            m_colorTargetViewHandle.IsValid();
    }

    void RayTracedReflectionCompositePass::Execute(RHICommandContext& ctx, const ViewData& view)
    {
        (void)ctx;
        (void)view;
        // Typed AddToGraph owns graph resource realization and execution.
    }

    void RayTracedReflectionCompositePass::Execute(
        RenderGraphPassContext& context,
        const ViewData& view)
    {
        RHICommandContext& ctx = context.Commands();
        if (!m_stats.outputDeclared)
        {
            m_stats.compositeRecorded = false;
            // A reflection source may be legitimately absent for this view.
            // Once a source was selected, lack of an output declaration is a
            // real graph-registration failure.
            if (!m_stats.requested || !m_stats.sourcePassEnabled ||
                !m_stats.reflectionHandleAvailable)
            {
                return;
            }
            context.MarkExecutionFailed(
                "RayTracedReflectionCompositePass did not declare its required graph output");
            return;
        }
        if (!m_rtPipelines ||
            !m_reflectionReadHandle.IsValid() ||
            !m_colorTargetHandle.IsValid())
        {
            m_stats.compositeRecorded = false;
            context.MarkExecutionFailed(
                "RayTracedReflectionCompositePass graph recording prerequisites are unavailable");
            return;
        }

        RHITexture* reflectionTexture =
            context.GetTexture(m_reflectionReadHandle);
        RHITexture* colorTarget = context.GetTexture(m_colorTargetHandle);
        if (!reflectionTexture || !colorTarget)
        {
            m_stats.compositeRecorded = false;
            context.MarkExecutionFailed(
                "RayTracedReflectionCompositePass could not realize a required graph texture");
            return;
        }

        RHITextureView* reflectionView =
            context.GetTextureView(m_reflectionViewHandle);
        RHITextureView* colorTargetView =
            context.GetTextureView(m_colorTargetViewHandle);
        if (!reflectionView || !colorTargetView)
        {
            RVX_CORE_WARN("RayTracedReflectionCompositePass: failed to resolve reflection SRV or color RTV");
            m_stats.compositeRecorded = false;
            context.MarkExecutionFailed(
                "RayTracedReflectionCompositePass could not realize a required graph texture view");
            return;
        }

        RHIPipeline* pipeline =
            m_rtPipelines->GetRayTracedReflectionCompositePipeline(
                m_outputFormat);
        RHIDescriptorSetLayout* setLayout = m_rtPipelines->GetRayTracedReflectionCompositeSetLayout();
        IRHIDevice* device = m_rtPipelines->GetDevice();
        if (!pipeline || !setLayout || !device)
        {
            RVX_CORE_WARN("RayTracedReflectionCompositePass: pipeline resources are unavailable");
            m_stats.compositeRecorded = false;
            context.MarkExecutionFailed(
                "RayTracedReflectionCompositePass pipeline resources are unavailable");
            return;
        }

        if (!EnsureRuntimeResources() || !UpdateConstants())
        {
            m_stats.compositeRecorded = false;
            context.MarkExecutionFailed(
                "RayTracedReflectionCompositePass could not prepare runtime resources or constants");
            return;
        }

        RHIDescriptorSetDesc descriptorDesc;
        descriptorDesc.layout = setLayout;
        descriptorDesc.debugName = "RayTracedReflectionCompositeDescriptorSet";
        descriptorDesc.BindBuffer(
            0,
            m_constantBuffer.Get(),
            0,
            AlignRayTracedReflectionCompositeConstantBufferSize(
                sizeof(RayTracedReflectionCompositeGPUConstants)));
        descriptorDesc.BindTexture(1, reflectionView);
        descriptorDesc.BindSampler(2, m_sampler.Get());
        descriptorDesc.BindTexture(3, reflectionView);

        RHIDescriptorSetRef descriptorSet = device->CreateDescriptorSet(descriptorDesc);
        if (!descriptorSet)
        {
            RVX_CORE_WARN("RayTracedReflectionCompositePass: failed to create descriptor set");
            m_stats.compositeRecorded = false;
            context.MarkExecutionFailed(
                "RayTracedReflectionCompositePass descriptor creation failed");
            return;
        }

        const auto pipelineDependencies = m_rtPipelines->GetDependencies(
            RayTracingPipelineKind::ReflectionComposite);
        if (!context.RetainSubmissionResource(descriptorSet) ||
            !context.RetainSubmissionResource(Ref<RefCounted>(pipeline)) ||
            !context.RetainSubmissionResource(Ref<RefCounted>(setLayout)) ||
            !pipelineDependencies.RetainForSubmission(context) ||
            !context.RetainSubmissionResource(
                Ref<RefCounted>(m_constantBuffer)) ||
            !context.RetainSubmissionResource(
                Ref<RefCounted>(m_sampler)))
        {
            RVX_CORE_WARN("RayTracedReflectionCompositePass: submission ownership rejected descriptor set");
            m_stats.compositeRecorded = false;
            context.MarkExecutionFailed(
                "RayTracedReflectionCompositePass submission resource retention failed");
            return;
        }

        RHIRenderPassDesc renderPassDesc;
        renderPassDesc.AddColorAttachment(colorTargetView, RHILoadOp::Load, RHIStoreOp::Store);
        renderPassDesc.SetRenderArea(0, 0, colorTarget->GetWidth(), colorTarget->GetHeight());

        ctx.BeginRenderPass(renderPassDesc);
        ctx.SetPipeline(pipeline);
        ctx.SetDescriptorSet(0, descriptorSet.Get());

        RHIViewport viewport;
        viewport.width = static_cast<float>(colorTarget->GetWidth());
        viewport.height = static_cast<float>(colorTarget->GetHeight());
        viewport.minDepth = 0.0f;
        viewport.maxDepth = 1.0f;
        ctx.SetViewport(viewport);

        RHIRect scissor;
        scissor.width = colorTarget->GetWidth();
        scissor.height = colorTarget->GetHeight();
        ctx.SetScissor(scissor);

        ctx.Draw(3, 1, 0, 0);
        ctx.EndRenderPass();

        m_stats.compositeRecorded = true;
    }

    bool RayTracedReflectionCompositePass::EnsureRuntimeResources()
    {
        IRHIDevice* device = m_rtPipelines ? m_rtPipelines->GetDevice() : m_device;
        if (!device)
            return false;

        if (!m_constantBuffer)
        {
            RHIBufferDesc bufferDesc;
            bufferDesc.size = AlignRayTracedReflectionCompositeConstantBufferSize(
                sizeof(RayTracedReflectionCompositeGPUConstants));
            bufferDesc.usage = RHIBufferUsage::Constant;
            bufferDesc.memoryType = RHIMemoryType::Upload;
            bufferDesc.debugName = "RayTracedReflectionCompositeConstants";

            m_constantBuffer = device->CreateBuffer(bufferDesc);
            if (!m_constantBuffer)
                return false;
        }

        if (!m_sampler)
        {
            RHISamplerDesc samplerDesc = RHISamplerDesc::LinearClamp();
            samplerDesc.debugName = "RayTracedReflectionCompositeLinearClampSampler";
            m_sampler = device->CreateSampler(samplerDesc);
            if (!m_sampler)
                return false;
        }

        return true;
    }

    bool RayTracedReflectionCompositePass::UpdateConstants()
    {
        if (!m_constantBuffer)
            return false;

        RayTracedReflectionCompositeGPUConstants constants;
        constants.intensityScale = 1.0f;

        void* mapped = m_constantBuffer->Map();
        if (!mapped)
            return false;

        std::memcpy(mapped, &constants, sizeof(constants));
        if (!m_constantBuffer->CommitMappedWrite())
            return false;
        m_stats.constantsUploaded = true;
        return true;
    }

} // namespace RVX
