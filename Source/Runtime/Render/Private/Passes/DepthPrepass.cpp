/**
 * @file DepthPrepass.cpp
 * @brief DepthPrepass implementation
 */

#include "Render/Passes/DepthPrepass.h"
#include "Render/Animation/RenderDeformationFrameResources.h"

#include "Passes/MaterialTextureGraphBindings.h"
#include "Passes/RigidObjectBatch.h"
#include "Core/Log.h"
#include "Render/GPUDriven/GPUCulling.h"
#include "Render/Graph/ResourceViewCache.h"
#include "Render/Material/MaterialSystem.h"
#include "Render/PipelineCache.h"
#include "Render/Pipelines/RasterPipelines.h"
#include "Render/Passes/RenderPassClearValues.h"
#include "Render/Renderer/RenderDrawItem.h"
#include "Render/Renderer/RenderScene.h"
#include "Render/Renderer/ViewData.h"
#include "Render/Submission/RenderSubmissionStrategy.h"
#include "Resources/RenderResourceResolver.h"
#include "Resources/RenderSubmissionResourceBatch.h"
#include "RHI/RHIRenderPass.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <limits>
#include <memory>

namespace RVX
{

namespace
{
    [[nodiscard]] bool SamePaletteMetadata(
        const RenderSkinningPaletteMetadata& left,
        const RenderSkinningPaletteMetadata& right) noexcept
    {
        return left.providerComponentId == right.providerComponentId &&
               left.sourceModelResourceId == right.sourceModelResourceId &&
               left.poseSequence == right.poseSequence &&
               left.paletteHash == right.paletteHash &&
               left.paletteCount == right.paletteCount;
    }

    [[nodiscard]] bool ResolveSkinningPaletteBinding(
        const RenderObject& object,
        const MeshGPUBuffers& buffers,
        const RenderDeformationFrameResources* resources,
        SkinningPaletteBufferBinding& outBuffers,
        SkinningPaletteSliceBinding& outSlice) noexcept
    {
        outBuffers = {};
        outSlice = {};
        if (!object.HasSkinningData())
            return true;
        if (!buffers.HasSkinningVertexData() || resources == nullptr ||
            !resources->IsComplete() || object.entityId == 0 ||
            !object.HasValidSkinningPalette())
        {
            return false;
        }
        const RenderDeformationPaletteSlice* const slice =
            resources->FindSlice(object.entityId);
        if (slice == nullptr || !slice->IsStructurallyValid() ||
            slice->matrixCount != object.skinningMatrices.size() ||
            !SamePaletteMetadata(slice->currentMetadata, object.skinningPalette) ||
            slice->currentOffset > resources->GetMatrixCount() - slice->matrixCount ||
            slice->previousOffset > resources->GetMatrixCount() - slice->matrixCount ||
            (slice->previousValid &&
             (!object.HasValidPreviousSkinningPalette() ||
              !SamePaletteMetadata(
                  slice->previousMetadata, object.previousSkinningPalette))) ||
            (!slice->previousValid &&
             (object.HasValidPreviousSkinningPalette() ||
              slice->previousMetadata.paletteCount != 0)))
        {
            return false;
        }
        outBuffers.currentPaletteBuffer = resources->GetCurrentPaletteBuffer();
        outBuffers.previousPaletteBuffer = resources->GetPreviousPaletteBuffer();
        outSlice.currentOffset = slice->currentOffset;
        outSlice.previousOffset = slice->previousOffset;
        outSlice.matrixCount = slice->matrixCount;
        outSlice.previousValid = slice->previousValid;
        return outBuffers.HasPalettes() && outSlice.IsWellFormed();
    }

    [[nodiscard]] bool HasExactDeformationBuffers(
        RenderGraphPassContext& context,
        const RenderDeformationFrameResources* resources,
        RGBufferHandle currentHandle,
        RGBufferHandle previousHandle) noexcept
    {
        return resources != nullptr && resources->IsComplete() &&
               resources->GetMatrixCount() != 0 && currentHandle.IsValid() &&
               previousHandle.IsValid() &&
               context.GetBuffer(currentHandle) ==
                   resources->GetCurrentPaletteBuffer().Get() &&
               context.GetBuffer(previousHandle) ==
                   resources->GetPreviousPaletteBuffer().Get();
    }

    bool HasDrawFlag(RenderDrawFlags flags, RenderDrawFlags flag) noexcept
    {
        return (static_cast<uint32>(flags) & static_cast<uint32>(flag)) != 0;
    }

    bool IsMaskedPacket(const RenderDrawPacket& packet) noexcept
    {
        return packet.pipelineKey.materialVariant == MaterialPipelineVariant::Masked;
    }

    bool IsSkinnedPacket(const RenderDrawPacket& packet) noexcept
    {
        return HasDrawFlag(packet.flags, RenderDrawFlags::Skinned) ||
            packet.pipelineKey.skinned;
    }

    RenderSubmissionLayout MakeExpectedDirectLayout(
        const RenderDrawPacket& packet) noexcept
    {
        RenderSubmissionLayout layout;
        layout.vertexStreams = MeshPassVertexStreams::Position;
        layout.bindings = MeshPassBindingRequirements::Frame |
            MeshPassBindingRequirements::Object |
            MeshPassBindingRequirements::Geometry;
        if (IsSkinnedPacket(packet))
        {
            layout.vertexStreams |= MeshPassVertexStreams::BoneIndices;
            layout.vertexStreams |= MeshPassVertexStreams::BoneWeights;
            layout.bindings |= MeshPassBindingRequirements::Skinning;
        }
        if (IsMaskedPacket(packet))
        {
            layout.vertexStreams |= MeshPassVertexStreams::TexCoord;
            if (packet.pipelineKey.requiresUV1)
            {
                layout.vertexStreams |= MeshPassVertexStreams::TexCoord1;
            }
            const bool missingMaterial =
                HasDrawFlag(packet.flags, RenderDrawFlags::MissingMaterial) ||
                !packet.materialKey.material.IsValid();
            layout.bindings |= missingMaterial
                ? MeshPassBindingRequirements::DefaultMaterial
                : MeshPassBindingRequirements::Material;
        }
        layout.primitiveDataBinding = PrimitiveDataBinding::PerDrawConstants;
        return layout;
    }

    bool ValidateRetainedObjectIdentityIndex(const RenderScene& scene) noexcept
    {
        for (size_t index = 0; index < scene.GetObjectCount(); ++index)
        {
            const RenderObject& object = scene.GetObject(index);
            if (object.entityId == 0 ||
                scene.FindObject(object.entityId) != &object)
            {
                return false;
            }
        }
        return true;
    }

    const RenderObject* ResolveUniqueObject(const RenderScene& scene,
                                            RenderObjectId objectId,
                                            uint32 primitiveData) noexcept
    {
        if (objectId == 0 || primitiveData >= scene.GetObjectCount())
        {
            return nullptr;
        }

        const RenderObject& indexedObject = scene.GetObject(primitiveData);
        if (indexedObject.entityId != objectId)
        {
            return nullptr;
        }

        const RenderObject* const uniqueObject = scene.FindObject(objectId);
        if (uniqueObject == nullptr || uniqueObject != &indexedObject)
        {
            return nullptr;
        }
        return uniqueObject;
    }

    bool HasMeshBufferSemantic(const RenderMeshResourceData& mesh,
                               RenderMeshBufferSemantic semantic) noexcept
    {
        return std::any_of(mesh.buffers.begin(),
                           mesh.buffers.end(),
                           [semantic](const RenderOwnedBuffer& owned)
                           {
                               return owned.semantic == semantic &&
                                   owned.buffer.Get() != nullptr;
                           });
    }

    const MeshUploadSubmesh* ResolveMeshSubmesh(
        const RenderMeshResourceData& mesh,
        uint32 submeshIndex,
        MeshUploadSubmesh& syntheticSubmesh) noexcept
    {
        if (submeshIndex < mesh.submeshes.size())
        {
            return &mesh.submeshes[submeshIndex];
        }
        if (submeshIndex == 0 && mesh.submeshes.empty() &&
            mesh.createInfo.indexCount != 0)
        {
            syntheticSubmesh.indexCount =
                static_cast<uint32>(mesh.createInfo.indexCount);
            return &syntheticSubmesh;
        }
        return nullptr;
    }

    const RenderPassExecutionPlan* FindPassExecutionPlan(
        const RenderFrameExecutionPlan* plan,
        RenderPassKind pass)
    {
        if (plan == nullptr)
        {
            return nullptr;
        }
        for (const RenderPassExecutionPlan& candidate : plan->passes)
        {
            if (candidate.pass == pass)
            {
                return &candidate;
            }
        }
        return nullptr;
    }

    bool IsGPUDrivenPassPlanned(const RenderFrameExecutionPlan* plan,
                                RenderPassKind pass)
    {
        const RenderPassExecutionPlan* passPlan =
            FindPassExecutionPlan(plan, pass);
        return passPlan != nullptr &&
               passPlan->partition.gpuDrivenPacketCount != 0;
    }

    void PublishDepthContextFailure(const RenderPassExecutionData& execution,
                                    DepthPrepassDrawStats& stats)
    {
        stats = {};
        const RenderFrameExecutionPlan* executionPlan =
            execution.GetExecutionPlan();
        stats.planRequested = executionPlan != nullptr;
        stats.failureReason = RenderPolicyReason::InconsistentFacts;
        RenderFrameExecutionReport* executionReport =
            execution.GetExecutionReport();
        if (executionReport == nullptr)
        {
            return;
        }
        RenderFrameExecutionReport& frameReport = *executionReport;
        frameReport.status = RenderExecutionStatus::Failed;
        if (frameReport.frameSequence == 0)
        {
            frameReport.frameSequence = execution.identity.frameSequence;
        }

        const RenderPassExecutionPlan* passPlan = FindPassExecutionPlan(
            executionPlan, RenderPassKind::Depth);
        const bool gpuLanePlanned = passPlan != nullptr &&
            passPlan->partition.gpuDrivenPacketCount != 0;
        const bool directLanePlanned = passPlan != nullptr &&
            passPlan->partition.directPacketCount != 0;
        const auto publishLaneFailure = [reason = stats.failureReason](
                                            RenderPassLaneExecutionReport& lane,
                                            bool planned)
        {
            lane.status = planned
                ? RenderExecutionStatus::Failed
                : RenderExecutionStatus::NotAttempted;
            lane.reason = planned ? reason : RenderPolicyReason::None;
            lane.executedCountsAvailable = planned;
            lane.executedPacketCount = 0;
            lane.executedDrawCount = 0;
        };
        for (RenderPassExecutionReport& report : frameReport.passes)
        {
            if (report.pass != RenderPassKind::Depth)
            {
                continue;
            }
            report.status = RenderExecutionStatus::Failed;
            report.reason = stats.failureReason;
            publishLaneFailure(report.gpuDrivenLane, gpuLanePlanned);
            publishLaneFailure(report.directLane, directLanePlanned);
            break;
        }
    }

} // namespace

struct DepthPrepass::PlannedDepthDraw
{
    DirectDrawPacket packet;
    MeshGPUBuffers buffers;
    SubmeshGPUInfo submesh;
    RHIPipeline* pipeline = nullptr;
    RHIDescriptorSet* frameSet = nullptr;
    ObjectConstantBinding objectBinding;
    MaterialBindingResult materialBinding;
    bool masked = false;
    bool skinned = false;
    RHIBufferRef instanceIndexBuffer;
    uint32 representedPacketCount = 1;
    bool instanced = false;
};

struct DepthPrepass::PlannedGPUDrivenDepthDraw
{
    uint32 groupIndex = 0;
    MeshGPUBuffers buffers;
    RHIPipelineRef pipeline;
};

DepthPrepass::DepthPrepass()
{
    // Depth prepass is disabled by default - enable when depth-only pipeline is ready
    SetEnabled(false);
}

void DepthPrepass::SetResources(PipelineCache* pipelineCache)
{
    m_pipelineCache = pipelineCache;
}

void DepthPrepass::InitializeGraphRecorder(
    const RenderScene* scene,
    const std::vector<RenderDrawItem>* opaqueDrawItems,
    const std::vector<RenderDrawItem>* maskedDrawItems,
    const GPUCulling* gpuCulling,
    const RenderPassGPUDrivenInputs& gpuInputs,
    bool gpuDrivenPlanned,
    std::shared_ptr<RasterInstanceStreamCache> directInstanceStreamCache,
    std::shared_ptr<const RenderDeformationFrameResources> deformationResources,
    const RenderPassRecordIdentity& recordIdentity)
{
    m_renderScene = scene;
    m_opaqueDrawItems = opaqueDrawItems;
    m_maskedDrawItems = maskedDrawItems;
    m_gpuCulling = gpuCulling;
    m_gpuCullingRecordedState = gpuInputs.recordedState;
    m_gpuDrivenInstanceHandle = gpuInputs.instances;
    m_gpuSceneCandidateHandle = gpuInputs.gpuSceneCandidates;
    m_gpuScenePrimitiveHandle = gpuInputs.gpuScenePrimitives;
    m_gpuSceneTransformHandle = gpuInputs.gpuSceneTransforms;
    m_gpuDrivenInstanceIndexHandle = gpuInputs.instanceIndices;
    m_gpuDrivenIndirectHandle = gpuInputs.indirectDraws;
    m_gpuDrivenDrawCountHandle = gpuInputs.drawCount;
    m_gpuSceneRasterBinding = gpuInputs.gpuSceneRasterBinding;
    m_gpuSceneRecordingFailure = gpuInputs.gpuSceneRecordingFailure;
    m_gpuDrivenDepthIndirectEnabled = gpuDrivenPlanned;
    m_gpuSceneRasterEnabled = gpuInputs.gpuSceneRasterEnabled;
    m_directInstanceStreamCache = std::move(directInstanceStreamCache);
    m_deformationResources = std::move(deformationResources);
    m_recordIdentity = recordIdentity;
}

void DepthPrepass::AddToGraph(
    RenderGraph& graph,
    const RenderPassRecordContext& context)
{
    struct GraphPassData
    {
        RenderPassExecutionData execution{};
        RenderPassGPUDrivenInputs gpuInputs{};
        std::shared_ptr<RasterInstanceStreamCache> directInstanceStreamCache;
        std::unique_ptr<DepthPrepass> recorder;
        bool contextValid = false;
    };

    const auto hasCurrentGraphDepthAttachment = [&graph](
                                                   const ViewData& view,
                                                   const RenderPassRecordIdentity& identity)
    {
        return view.depthTarget.IsValid() &&
               HasCurrentGraphProvenance(view.depthTarget, identity) &&
               graph.GetTextureDesc(view.depthTarget) != nullptr;
    };
    const bool sourcePlanValid = context.executionPlan != nullptr &&
        context.executionPlan->frameSequence == context.identity.frameSequence &&
        context.executionPlan->viewOrdinal == context.identity.viewOrdinal;
    const bool suppliedResultsValid = context.results != nullptr &&
        context.results->identity == context.identity &&
        (context.results->executionReport.frameSequence == 0 ||
         context.results->executionReport.frameSequence ==
             context.identity.frameSequence);
    const bool suppliedSnapshotValid = suppliedResultsValid &&
        context.frameSnapshot != nullptr &&
        context.frameSnapshot->identity == context.identity &&
        context.frameSnapshot->executionPlan.frameSequence ==
            context.identity.frameSequence &&
        context.frameSnapshot->executionPlan.viewOrdinal ==
            context.identity.viewOrdinal &&
        context.frameSnapshot->view.renderFrameExecutionPlan ==
            &context.frameSnapshot->executionPlan &&
        context.frameSnapshot->view.meshPassPreparation ==
            &context.frameSnapshot->GetMeshPassPreparation() &&
        context.frameSnapshot->view.renderVisibility ==
            &context.frameSnapshot->visibility &&
        context.frameSnapshot->view.renderFrameExecutionReport ==
            &context.results->executionReport &&
        hasCurrentGraphDepthAttachment(
            context.frameSnapshot->view, context.identity);
    const bool sourceContextValid = !context.legacyAdapter &&
        context.MatchesTargetGraph(graph) && context.IsFrameIdentityValid() &&
        sourcePlanValid && suppliedResultsValid && suppliedSnapshotValid &&
        context.view.renderFrameExecutionPlan == context.executionPlan &&
        context.view.meshPassPreparation == context.meshPassPreparation &&
        context.view.renderFrameExecutionReport == context.executionReport &&
        hasCurrentGraphDepthAttachment(context.view, context.identity);

    RenderPassExecutionData execution;
    if (sourceContextValid)
    {
        execution = MakeRenderPassExecutionData(context);
    }
    else
    {
        execution.view = context.view;
        execution.identity = context.identity;
    }
    const RenderFrameExecutionPlan* executionPlan =
        execution.GetExecutionPlan();
    const bool hasPlan = executionPlan != nullptr;
    const bool gpuPlanned = IsGPUDrivenPassPlanned(
        executionPlan, RenderPassKind::Depth);
    // Invalid sources are true no-ops: do not extend the lifetime of a
    // foreign recording's GPU state merely by registering a rejected pass.
    const RenderPassGPUDrivenInputs gpuInputs = sourceContextValid
        ? context.depthGPUDriven : RenderPassGPUDrivenInputs{};
    const GPUCullingRecordingIdentity gpuRecordingIdentity{
        execution.identity.graphIdentity,
        execution.identity.graphRecordingGeneration,
        execution.identity.frameSequence,
        execution.identity.viewOrdinal,
        execution.identity.recordEpoch};
    const bool contextValid = sourceContextValid && hasPlan &&
        execution.MatchesTargetGraph(graph) &&
        execution.IsFrameIdentityValid() &&
        execution.frameSnapshot != nullptr && execution.results != nullptr &&
        hasCurrentGraphDepthAttachment(execution.view, execution.identity) &&
        (!gpuPlanned || (gpuInputs.IsCompatibleWith(execution.identity) &&
                         gpuInputs.recordedState->Matches(gpuRecordingIdentity)));
    if (sourceContextValid && gpuPlanned &&
        gpuInputs.gpuSceneRasterEnabled && !contextValid &&
        gpuInputs.gpuSceneRecordingFailure)
    {
        gpuInputs.gpuSceneRecordingFailure->store(true);
    }
    const bool resultOwnershipValid = sourceContextValid &&
        execution.identity.Matches(graph) && execution.results != nullptr &&
        execution.results->identity == execution.identity &&
        execution.frameSnapshot != nullptr &&
        execution.frameSnapshot->identity == execution.identity;

    // Copy every service and frame reference into the graph registration
    // closure.  The callbacks below only read GraphPassData; the originating
    // pass is retained solely as a write-only diagnostics sink.
    PipelineCache* const pipelineCache = m_pipelineCache;
    MaterialSystem* const materialSystem = m_materialSystem;
    const RenderResourceRegistry* const resourceRegistry = m_resourceRegistry;
    const RenderScene* const renderScene = execution.frameSnapshot
        ? &execution.frameSnapshot->scene : nullptr;
    const std::vector<RenderDrawItem>* const opaqueDrawItems =
        execution.frameSnapshot ? &execution.frameSnapshot->opaqueDrawItems : nullptr;
    const std::vector<RenderDrawItem>* const maskedDrawItems =
        execution.frameSnapshot ? &execution.frameSnapshot->maskedDrawItems : nullptr;
    const GPUCulling* const gpuCulling = gpuInputs.recordedState != nullptr
        ? &gpuInputs.recordedState->GetCulling() : nullptr;
    const bool enabled = m_enabled;
    const std::shared_ptr<RasterInstanceStreamCache> directInstanceStreamCache =
        m_directInstanceStreamCache;
    const std::shared_ptr<RenderPassRecordResults> results =
        resultOwnershipValid ? execution.results : nullptr;

    graph.AddPass<GraphPassData>(
        GetName(),
        GetPassType(),
        [execution,
         gpuInputs,
         contextValid,
         pipelineCache,
         materialSystem,
         resourceRegistry,
         renderScene,
         opaqueDrawItems,
         maskedDrawItems,
         gpuCulling,
         gpuPlanned,
         enabled,
         directInstanceStreamCache,
         results](RenderGraphBuilder& builder, GraphPassData& data)
        {
            data.execution = execution;
            data.gpuInputs = gpuInputs;
            data.directInstanceStreamCache = directInstanceStreamCache;
            data.contextValid = contextValid;
            if (!data.contextValid || !results)
            {
                if (results)
                {
                    PublishDepthContextFailure(data.execution, results->depthStats);
                }
                return;
            }

            // The recorder is graph-owned. All frame input is copied from the
            // sealed typed context; persistent pass state is configuration only.
            data.recorder = std::make_unique<DepthPrepass>();
            data.recorder->m_recordingSnapshot = data.execution.frameSnapshot;
            data.recorder->SetResources(pipelineCache);
            data.recorder->SetMaterialSystem(materialSystem);
            data.recorder->SetResourceRegistry(resourceRegistry);
            data.recorder->SetEnabled(enabled);
            data.recorder->InitializeGraphRecorder(
                renderScene, opaqueDrawItems, maskedDrawItems, gpuCulling,
                data.gpuInputs, gpuPlanned, data.directInstanceStreamCache,
                data.execution.deformationResources, data.execution.identity);
            if (maskedDrawItems != nullptr)
            {
                for (const RenderDrawItem& item : *maskedDrawItems)
                {
                    if (!DeclareMaterialTextureGraphReads(
                            builder,
                            resourceRegistry,
                            item.material,
                            *results))
                    {
                        data.contextValid = false;
                        PublishDepthContextFailure(
                            data.execution, results->depthStats);
                        return;
                    }
                }
            }
            data.recorder->Setup(builder, data.execution.view);
        },
        [results](const GraphPassData& data,
                  RenderGraphPassContext& context)
        {
            if (!data.contextValid || !data.recorder || !results)
            {
                if (results)
                {
                    PublishDepthContextFailure(data.execution, results->depthStats);
                }
                return;
            }
            data.recorder->Execute(context, data.execution.view);
            results->depthStats = data.recorder->GetDrawStats();
        });
}

bool DepthPrepass::IsSupported() const
{
    return m_pipelineCache && m_pipelineCache->IsInitialized() &&
        m_pipelineCache->GetDepthOnlyPipeline() &&
        m_pipelineCache->GetDepthOnlyPipeline(
            DefaultLitDirectVertexInputMode::Rigid) &&
        m_pipelineCache->GetMaskedDepthOnlyPipeline() &&
        m_pipelineCache->GetMaskedDepthOnlyPipeline(
            DefaultLitDirectVertexInputMode::Rigid);
}

void DepthPrepass::Setup(RenderGraphBuilder& builder, const ViewData& view)
{
    m_depthTargetHandle = {};
    m_depthTargetViewHandle = {};
    m_directInstanceHandle = {};
    m_directInstanceIndexHandle = {};
    m_currentPaletteReadHandle = {};
    m_previousPaletteReadHandle = {};
    m_directInstancePlan = {};
    m_directInstanceStream.instanceUploadBytes = 0;
    m_directInstanceStream.indexUploadBytes = 0;
    m_directInstanceStream.instancePatchedRowCount = 0;
    m_directInstanceStream.indexPatchedRowCount = 0;
    m_directInstanceStream.activeInstanceCount = 0;
    m_directInstanceStream.activeInstanceCapacity = 0;
    m_directInstanceStream.instanceFullMaterialization = false;
    m_directInstanceStream.indexFullMaterialization = false;
    m_directInstancingPreflightFailed = false;

    if (!IsEnabled())
        return;

    const bool sceneHasSkinning = m_renderScene != nullptr &&
        std::any_of(m_renderScene->GetObjects().begin(),
                    m_renderScene->GetObjects().end(),
                    [](const RenderObject& object)
                    {
                        return object.HasSkinningData();
                    });
    if (sceneHasSkinning)
    {
        const RenderDeformationFrameIdentity deformationIdentity =
            MakeRenderDeformationFrameIdentity(m_recordIdentity);
        if (m_deformationResources == nullptr ||
            !m_deformationResources->MatchesIdentity(deformationIdentity) ||
            !m_deformationResources->MatchesGraphProvenance(*m_recordIdentity.graph) ||
            m_deformationResources->GetMatrixCount() == 0 ||
            builder.GetBufferDesc(
                m_deformationResources->GetCurrentPaletteHandle()) == nullptr ||
            builder.GetBufferDesc(
                m_deformationResources->GetPreviousPaletteHandle()) == nullptr)
        {
            return;
        }
        m_currentPaletteReadHandle = builder.Read(
            m_deformationResources->GetCurrentPaletteHandle(),
            RHIResourceState::ShaderResource,
            RHIShaderStage::Vertex);
        m_previousPaletteReadHandle = builder.Read(
            m_deformationResources->GetPreviousPaletteHandle(),
            RHIResourceState::ShaderResource,
            RHIShaderStage::Vertex);
        if (!m_currentPaletteReadHandle.IsValid() ||
            !m_previousPaletteReadHandle.IsValid())
        {
            return;
        }
    }

    // Declare depth buffer write (no color output)
    if (view.depthTarget.IsValid())
    {
        m_depthTargetHandle = view.depthTarget;
        if (const RHITextureDesc* desc =
                builder.GetTextureDesc(m_depthTargetHandle))
        {
            RHITextureViewDesc viewDesc;
            viewDesc.format = desc->format;
            viewDesc.dimension = desc->dimension;
            viewDesc.subresourceRange = RHISubresourceRange::All();
            viewDesc.subresourceRange.aspect = RHITextureAspect::Depth;
            viewDesc.type = RHITextureViewType::DepthStencil;
            viewDesc.debugName = "DepthPrepassDSV";
            m_depthTargetViewHandle = builder.CreateTextureView(
                m_depthTargetHandle, viewDesc);
            m_depthTargetViewHandle = builder.Write(
                m_depthTargetViewHandle,
                MakeRGAccessDesc(
                    RHIResourceState::DepthWrite,
                    RHIShaderStage::None));
        }
    }

    if (m_gpuDrivenDepthIndirectEnabled && m_gpuCulling)
    {
        if (m_gpuSceneRasterEnabled)
        {
            if (m_gpuSceneCandidateHandle.IsValid())
            {
                builder.Read(m_gpuSceneCandidateHandle, RHIShaderStage::Vertex);
            }
            if (m_gpuScenePrimitiveHandle.IsValid())
            {
                builder.Read(m_gpuScenePrimitiveHandle, RHIShaderStage::Vertex);
            }
            if (m_gpuSceneTransformHandle.IsValid())
            {
                builder.Read(m_gpuSceneTransformHandle, RHIShaderStage::Vertex);
            }
        }
        else if (m_gpuDrivenInstanceHandle.IsValid())
        {
            builder.Read(m_gpuDrivenInstanceHandle, RHIShaderStage::Vertex);
        }
        if (m_gpuDrivenInstanceIndexHandle.IsValid())
        {
            builder.Read(m_gpuDrivenInstanceIndexHandle,
                         RHIResourceState::VertexBuffer,
                         RHIShaderStage::Vertex);
        }
        if (m_gpuDrivenIndirectHandle.IsValid())
        {
            builder.Read(m_gpuDrivenIndirectHandle, RHIResourceState::IndirectArgument);
        }
        if (m_gpuDrivenDrawCountHandle.IsValid())
        {
            builder.Read(m_gpuDrivenDrawCountHandle, RHIResourceState::IndirectArgument);
        }
    }

    if (!PrepareDirectInstanceStream(builder, view))
    {
        m_directInstancingPreflightFailed = true;
    }
}

bool DepthPrepass::PrepareDirectInstanceStream(RenderGraphBuilder& builder,
                                               const ViewData& view)
{
    if (view.instancingMode == RenderInstancingMode::Disabled)
    {
        return true;
    }
    if (m_renderScene == nullptr || view.instanceBatchPlans == nullptr ||
        !view.instanceBatchPlans->depthValid ||
        view.renderFrameExecutionPlan == nullptr ||
        view.meshPassPreparation == nullptr ||
        m_pipelineCache == nullptr)
    {
        return false;
    }
    m_directInstancePlan = view.instanceBatchPlans->depth;
    if (m_directInstancePlan.instancedBatchCount == 0)
    {
        return true;
    }
    const auto* cached = m_recordingSnapshot
        ? m_recordingSnapshot->GetFrozenDirectBatch(RenderPassKind::Depth, view) : nullptr;
    const auto fallback = cached ? DirectDrawPacketBatchBuildResult{} :
        BuildDirectDrawPacketBatch(*view.renderFrameExecutionPlan, RenderPassKind::Depth,
                                   view.meshPassPreparation->depth, view.renderVisibility);
    const auto& direct = cached ? *cached : fallback;
    std::vector<GPUInstanceData> instances;
    std::vector<RasterInstanceStreamKey> instanceKeys;
    std::vector<RasterInstanceStreamBatch> instanceBatches;
    if (!direct.succeeded ||
        !BuildRasterInstanceData(m_directInstancePlan,
                                 direct.batch,
                                 *m_renderScene,
                                 instances,
                                 instanceKeys,
                                 instanceBatches))
    {
        return false;
    }
    IRHIDevice* device = m_pipelineCache->GetDevice();
    if (device == nullptr ||
        m_directInstanceStreamCache == nullptr ||
        !CreateRasterInstanceStream(*device,
                                    instances,
                                    instanceKeys,
                                    instanceBatches,
                                    "DepthDirectInstancing",
                                    *m_directInstanceStreamCache,
                                    m_directInstanceStream))
    {
        return false;
    }
    m_directInstanceHandle = builder.ImportBuffer(
        m_directInstanceStream.instances,
        RHIResourceState::ShaderResource);
    m_directInstanceIndexHandle = builder.ImportBuffer(
        m_directInstanceStream.instanceIndices,
        RHIResourceState::VertexBuffer);
    builder.Read(m_directInstanceHandle, RHIShaderStage::Vertex);
    builder.Read(m_directInstanceIndexHandle,
                 RHIResourceState::VertexBuffer,
                 RHIShaderStage::Vertex);
    return true;
}

bool DepthPrepass::AreGPUDrivenDepthGroupsDrawable(
    uint32 expectedPacketCount,
    uint32 expectedGroupCount,
    uint32& outDrawItemCount) const
{
    outDrawItemCount = 0;
    if (!m_renderScene ||
        m_resourceRegistry == nullptr ||
        !m_gpuCulling)
    {
        return false;
    }

    const auto& groups = m_gpuCulling->GetDrawGroups();
    if (groups.empty())
    {
        return false;
    }
    if (expectedGroupCount != 0 && groups.size() != expectedGroupCount)
    {
        return false;
    }

    uint32 sourceDrawItemCount = 0;
    const auto countDrawItems = [&sourceDrawItemCount](const std::vector<RenderDrawItem>* drawItems)
    {
        sourceDrawItemCount += drawItems ? static_cast<uint32>(drawItems->size()) : 0;
    };
    countDrawItems(m_opaqueDrawItems);
    countDrawItems(m_maskedDrawItems);

    for (const GPUCullingDrawGroup& group : groups)
    {
        outDrawItemCount += group.maxDrawCount;
        MeshGPUBuffers buffers = ResolveRenderMeshBuffers(
            m_resourceRegistry, group.mesh);
        if (!buffers.IsValid() || group.maxDrawCount == 0)
        {
            return false;
        }

        if (buffers.HasSkinningVertexData())
        {
            return false;
        }
    }

    const uint32 requiredPacketCount =
        expectedPacketCount != 0 ? expectedPacketCount : sourceDrawItemCount;
    return outDrawItemCount > 0 &&
        outDrawItemCount == requiredPacketCount &&
        m_gpuCulling->GetInstanceCount() == outDrawItemCount;
}

bool DepthPrepass::TryDrawGPUDrivenIndirect(RHICommandContext& ctx,
                                             RHIDescriptorSet* frameSet,
                                             const ObjectConstantBinding* tier1ObjectBinding,
                                             std::span<const PlannedGPUDrivenDepthDraw> plannedBatches,
                                            uint32 expectedPacketCount,
                                            uint32 expectedGroupCount)
{
    const bool usesGPUSceneRaster = m_gpuSceneRasterEnabled;
    m_drawStats.gpuDrivenRequested = m_gpuDrivenDepthIndirectEnabled && m_gpuCulling != nullptr;
    if (!m_gpuDrivenDepthIndirectEnabled ||
        !m_pipelineCache ||
        !m_gpuCulling ||
        !m_gpuCulling->GetVisibleInstanceBuffer() ||
        (!usesGPUSceneRaster && !m_gpuCulling->GetInstanceBuffer()) ||
        (usesGPUSceneRaster &&
         (!m_gpuSceneRasterBinding ||
          !m_gpuSceneRasterBinding->IsReadyForBinding() ||
          m_gpuSceneRasterBinding->leaseVersion == 0)) ||
        (!m_gpuCulling->WasGpuExecutionUsedLastCull() && !m_gpuCulling->WasCpuFallbackUsedLastCull()))
    {
        return false;
    }

    const auto& groups = m_gpuCulling->GetDrawGroups();
    if ((expectedGroupCount != 0 && groups.size() != expectedGroupCount) ||
        plannedBatches.size() != groups.size() ||
        (expectedPacketCount != 0 &&
         m_gpuCulling->GetInstanceCount() != expectedPacketCount))
    {
        return false;
    }
    m_drawStats.gpuDrivenEligible = true;

    if (!usesGPUSceneRaster &&
        (tier1ObjectBinding == nullptr || !tier1ObjectBinding->IsValid()))
    {
        return false;
    }

    if (usesGPUSceneRaster && !frameSet)
    {
        return false;
    }
    m_drawStats.gpuDrivenIndirectExecutedDrawCountAvailable =
        m_gpuCulling->WasCpuFallbackUsedLastCull();
    bool submittedAnyGroup = false;
    auto* const qualification = !usesGPUSceneRaster && m_gpuCullingRecordedState &&
        m_gpuCullingRecordedState->HasTierOneRasterCapture() && m_resourceRegistry
        ? m_gpuCullingRecordedState.get() : nullptr;
    for (const PlannedGPUDrivenDepthDraw& batch : plannedBatches)
    {
        if (!batch.pipeline)
        {
            return false;
        }
        ctx.SetPipeline(batch.pipeline.Get());
        if (frameSet)
        {
            ctx.SetDescriptorSet(0, frameSet);
        }

        if (usesGPUSceneRaster)
        {
            static constexpr std::array<uint32, 1> gpuSceneObjectOffsets{0u};
            ctx.SetDescriptorSet(1,
                                 m_gpuSceneRasterBinding->objectDescriptorSet.Get(),
                                 gpuSceneObjectOffsets);
        }
        else if (tier1ObjectBinding != nullptr)
        {
            ctx.SetDescriptorSet(1,
                                 tier1ObjectBinding->descriptorSet.Get(),
                                 tier1ObjectBinding->dynamicOffsets);
        }
        ctx.SetVertexBuffer(0, batch.buffers.positionBuffer);
        ctx.SetVertexBuffer(6, m_gpuCulling->GetVisibleInstanceBuffer());
        if (batch.buffers.boneIndicesBuffer)
        {
            ctx.SetVertexBuffer(4, batch.buffers.boneIndicesBuffer);
        }
        if (batch.buffers.boneWeightsBuffer)
        {
            ctx.SetVertexBuffer(5, batch.buffers.boneWeightsBuffer);
        }
        ctx.SetIndexBuffer(batch.buffers.indexBuffer, RHIFormat::R32_UINT);

        const GPUCullingIndexedIndirectSubmission cullingSubmission =
            m_gpuCulling->BuildIndexedIndirectGroupSubmission(batch.groupIndex);
        RenderSubmissionRequest request;
        request.kind = RenderSubmissionKind::IndexedIndirect;
        request.indexedIndirect = cullingSubmission.execution;
        request.capabilities = cullingSubmission.capabilities;
        static const IndexedIndirectRenderSubmissionStrategy strategy;
        const RenderSubmissionResult submission = strategy.Submit(ctx, request);
        if (submission.validationCode != RenderSubmissionValidationCode::Success)
        {
            return false;
        }
        if (submission.recorded)
        {
            if (qualification)
            {
                static_cast<void>(qualification->RecordTierOneDepthRasterGroup(
                    {m_recordIdentity.graphIdentity, m_recordIdentity.graphRecordingGeneration,
                     m_recordIdentity.frameSequence, m_recordIdentity.viewOrdinal, m_recordIdentity.recordEpoch},
                    batch.groupIndex, request.indexedIndirect, *m_resourceRegistry));
            }
            submittedAnyGroup = true;
            ++m_drawStats.gpuDrivenIndirectBatchCount;
            m_drawStats.gpuDrivenIndirectSubmittedDrawUpperBound +=
                submission.submittedDrawUpperBound;
            if (submission.executedDrawCountAvailable)
            {
                m_drawStats.gpuDrivenIndirectDrawCount +=
                    submission.executedDrawCount;
            }
        }
    }

    // A CPU fallback may correctly compact every planned candidate away. The
    // GPU lane was recorded successfully even though it submitted no draws.
    return submittedAnyGroup ||
        (m_gpuCulling->WasCpuFallbackUsedLastCull() &&
         m_gpuCulling->GetDrawCount() == 0);
}

bool DepthPrepass::BuildPlannedDirectBatch(
    RenderGraphPassContext& context,
    const ViewData& view,
    std::vector<PlannedDepthDraw>& outPlannedDraws)
{
    outPlannedDraws.clear();
    m_drawStats.planRequested = true;
    m_drawStats.failureReason = RenderPolicyReason::InconsistentFacts;
    if (view.renderFrameExecutionPlan == nullptr ||
        view.meshPassPreparation == nullptr ||
        m_renderScene == nullptr || m_resourceRegistry == nullptr ||
        m_pipelineCache == nullptr || m_materialSystem == nullptr)
    {
        m_drawStats.failureReason = RenderPolicyReason::UnexpectedRecordingFailure;
        return false;
    }

    const auto* cached = m_recordingSnapshot
        ? m_recordingSnapshot->GetFrozenDirectBatch(RenderPassKind::Depth, view) : nullptr;
    const auto fallback = cached ? DirectDrawPacketBatchBuildResult{} :
        BuildDirectDrawPacketBatch(*view.renderFrameExecutionPlan,
                                   RenderPassKind::Depth,
                                   view.meshPassPreparation->depth,
                                   view.renderVisibility);
    const auto& built = cached ? *cached : fallback;
    if (!built.succeeded)
    {
        m_drawStats.failureReason = RenderPolicyReason::InconsistentFacts;
        return false;
    }

    m_drawStats.planValidated = true;
    uint32 plannedPacketCount = 0;
    for (const RenderPassExecutionPlan& passPlan :
         view.renderFrameExecutionPlan->passes)
    {
        if (passPlan.pass == RenderPassKind::Depth)
        {
            plannedPacketCount = passPlan.directPackets.count;
            break;
        }
    }
    m_drawStats.plannedPacketCount = plannedPacketCount;
    m_drawStats.compiledPacketCount =
        built.batch.packets.size() > std::numeric_limits<uint32>::max()
            ? 0
            : static_cast<uint32>(built.batch.packets.size());
    if (!ValidateRetainedObjectIdentityIndex(*m_renderScene))
    {
        m_drawStats.failureReason = RenderPolicyReason::InconsistentFacts;
        return false;
    }
    outPlannedDraws.reserve(built.batch.packets.size());
    for (const DirectDrawPacket& draw : built.batch.packets)
    {
        const RenderDrawPacket& packet = draw.packet;
        if (packet.pass != RenderPassKind::Depth ||
            !packet.pipelineKey.materialPolicyValid ||
            packet.primitiveData == RVX_INVALID_PRIMITIVE_DATA_INDEX ||
            !packet.geometryKey.mesh.IsValid() ||
            packet.geometryKey.indexType != MeshUploadIndexType::UInt32 ||
            packet.pipelineKey.topology != MeshUploadPrimitiveTopology::Triangles ||
            packet.arguments.indexCount == 0 ||
            packet.arguments.instanceCount != 1 ||
            packet.arguments.firstInstance != 0)
        {
            m_drawStats.failureReason = RenderPolicyReason::InconsistentFacts;
            outPlannedDraws.clear();
            return false;
        }

        const RenderObject* const object = ResolveUniqueObject(
            *m_renderScene, packet.objectId, packet.primitiveData);
        if (object == nullptr || object->mesh != packet.geometryKey.mesh)
        {
            m_drawStats.failureReason = RenderPolicyReason::InconsistentFacts;
            outPlannedDraws.clear();
            return false;
        }

        const RenderSubmissionLayout expectedLayout =
            MakeExpectedDirectLayout(packet);
        if (draw.layout != expectedLayout ||
            draw.layout.primitiveDataBinding != PrimitiveDataBinding::PerDrawConstants ||
            (static_cast<uint32>(draw.layout.vertexStreams) &
             static_cast<uint32>(MeshPassVertexStreams::InstanceIndex)) != 0)
        {
            m_drawStats.failureReason = RenderPolicyReason::InconsistentFacts;
            outPlannedDraws.clear();
            return false;
        }

        const bool masked = IsMaskedPacket(packet);
        const bool skinned = IsSkinnedPacket(packet);
        const bool missingMaterial =
            HasDrawFlag(packet.flags, RenderDrawFlags::MissingMaterial) ||
            !packet.materialKey.material.IsValid();
        if ((masked && !HasDrawFlag(packet.flags, RenderDrawFlags::Masked)) ||
            (!masked && HasDrawFlag(packet.flags, RenderDrawFlags::Masked)) ||
            packet.pipelineKey.skinned != skinned ||
            skinned != object->HasSkinningData() ||
            (masked && packet.materialKey.materialMode != MaterialRenderMode::Masked) ||
            (!masked && packet.materialKey.materialMode != MaterialRenderMode::Opaque) ||
            missingMaterial != HasDrawFlag(packet.flags, RenderDrawFlags::MissingMaterial))
        {
            m_drawStats.failureReason = RenderPolicyReason::InconsistentFacts;
            outPlannedDraws.clear();
            return false;
        }

        const RenderMeshResourceData* const mesh =
            m_resourceRegistry->ResolveMesh(packet.geometryKey.mesh);
        const bool hasPosition = mesh != nullptr && HasMeshBufferSemantic(
            *mesh, RenderMeshBufferSemantic::Position);
        const bool hasIndex = mesh != nullptr && HasMeshBufferSemantic(
            *mesh, RenderMeshBufferSemantic::Index);
        const bool hasUV = mesh != nullptr && HasMeshBufferSemantic(
            *mesh, RenderMeshBufferSemantic::UV);
        const bool hasUV1 = mesh != nullptr && HasMeshBufferSemantic(
            *mesh, RenderMeshBufferSemantic::UV1);
        MeshUploadSubmesh syntheticSubmesh;
        const MeshUploadSubmesh* const submesh = mesh != nullptr
            ? ResolveMeshSubmesh(*mesh, packet.geometryKey.submeshIndex,
                                 syntheticSubmesh)
            : nullptr;
        if (!hasPosition || !hasIndex || submesh == nullptr)
        {
            m_drawStats.failureReason = RenderPolicyReason::UnexpectedRecordingFailure;
            outPlannedDraws.clear();
            return false;
        }
        if (packet.submeshIndex != packet.geometryKey.submeshIndex ||
            packet.arguments.indexCount != submesh->indexCount ||
            packet.arguments.firstIndex != submesh->indexOffset ||
            packet.arguments.vertexOffset != submesh->baseVertex)
        {
            m_drawStats.failureReason = RenderPolicyReason::InconsistentFacts;
            outPlannedDraws.clear();
            return false;
        }
        if (skinned &&
            (!object->HasSkinningData() ||
             !HasMeshBufferSemantic(*mesh,
                                    RenderMeshBufferSemantic::BoneIndices) ||
             !HasMeshBufferSemantic(*mesh,
                                    RenderMeshBufferSemantic::BoneWeights)))
        {
            m_drawStats.failureReason = RenderPolicyReason::UnexpectedRecordingFailure;
            outPlannedDraws.clear();
            return false;
        }
        if (masked &&
            (!hasUV || (packet.pipelineKey.requiresUV1 && !hasUV1)))
        {
            m_drawStats.failureReason = RenderPolicyReason::UnexpectedRecordingFailure;
            ++m_drawStats.skippedMissingUVCount;
            outPlannedDraws.clear();
            return false;
        }

        const bool usesDefaultMaterial =
            HasMeshPassBindingRequirement(draw.layout.bindings,
                                          MeshPassBindingRequirements::DefaultMaterial);
        const bool usesMaterial =
            HasMeshPassBindingRequirement(draw.layout.bindings,
                                          MeshPassBindingRequirements::Material);
        if (masked && (usesDefaultMaterial == usesMaterial ||
                       usesDefaultMaterial != missingMaterial))
        {
            m_drawStats.failureReason = RenderPolicyReason::InconsistentFacts;
            outPlannedDraws.clear();
            return false;
        }

        PlannedDepthDraw planned;
        planned.packet = draw;
        planned.frameSet = m_pipelineCache->GetFrameDescriptorSet();
        planned.masked = masked;
        planned.skinned = skinned;
        if (planned.frameSet == nullptr)
        {
            m_drawStats.failureReason = RenderPolicyReason::UnexpectedRecordingFailure;
            outPlannedDraws.clear();
            return false;
        }
        outPlannedDraws.push_back(std::move(planned));
    }

    ApplyDirectInstancePlan(context, view, outPlannedDraws);
    RigidObjectBatch rigidBatch(outPlannedDraws);

    // Resolve the streams and selected submesh only after instancing has
    // either compacted transactionally or left the source packet vector intact.
    for (PlannedDepthDraw& planned : outPlannedDraws)
    {
        const RenderDrawPacket& packet = planned.packet.packet;
        const RenderObject* const object = ResolveUniqueObject(
            *m_renderScene, packet.objectId, packet.primitiveData);
        SubmeshGPUInfo submesh;
        MeshGPUBuffers buffers = ResolveRenderSubmeshBuffers(
            m_resourceRegistry, packet.geometryKey.mesh, packet.geometryKey.submeshIndex, submesh);
        if (object == nullptr || object->mesh != packet.geometryKey.mesh ||
            planned.skinned != IsSkinnedPacket(packet) ||
            planned.skinned != object->HasSkinningData() ||
            !buffers.IsValid() || buffers.positionBuffer == nullptr ||
            buffers.indexBuffer == nullptr ||
            (planned.masked &&
             (!buffers.uvBuffer || !buffers.hasUVs ||
              (packet.pipelineKey.requiresUV1 &&
               !buffers.HasTextureCoordinateSet(1)))))
        {
            m_drawStats.failureReason = RenderPolicyReason::UnexpectedRecordingFailure;
            outPlannedDraws.clear();
            return false;
        }

        if (packet.submeshIndex != packet.geometryKey.submeshIndex ||
            packet.arguments.indexCount != submesh.indexCount ||
            packet.arguments.firstIndex != submesh.indexOffset ||
            packet.arguments.vertexOffset != submesh.baseVertex ||
            (planned.skinned && !buffers.HasSkinningVertexData()))
        {
            m_drawStats.failureReason = RenderPolicyReason::InconsistentFacts;
            outPlannedDraws.clear();
            return false;
        }

        planned.submesh = submesh;
        planned.buffers = std::move(buffers);
        if (rigidBatch.Includes(planned) && !rigidBatch.Append(*object, view))
        {
            m_drawStats.failureReason = RenderPolicyReason::UnexpectedRecordingFailure;
            outPlannedDraws.clear();
            return false;
        }
        if (planned.instanced)
        {
            if (planned.pipeline == nullptr)
            {
                m_drawStats.failureReason =
                    RenderPolicyReason::UnexpectedRecordingFailure;
                outPlannedDraws.clear();
                return false;
            }
            continue;
        }

        const DefaultLitDirectVertexInputMode inputMode = planned.skinned
            ? DefaultLitDirectVertexInputMode::Skinned
            : DefaultLitDirectVertexInputMode::Rigid;
        planned.pipeline = planned.masked
            ? m_pipelineCache->GetMaskedDepthOnlyPipeline(
                  inputMode,
                  packet.pipelineKey.cullMode,
                  packet.pipelineKey.reverseWinding)
            : m_pipelineCache->GetDepthOnlyPipeline(
                  inputMode,
                  packet.pipelineKey.cullMode,
                  packet.pipelineKey.reverseWinding);
        if (planned.pipeline == nullptr ||
            !m_pipelineCache->GetRasterPipelineBinding(planned.pipeline).RetainForSubmission(context))
        {
            m_drawStats.failureReason = RenderPolicyReason::UnexpectedRecordingFailure;
            outPlannedDraws.clear();
            return false;
        }
    }

    for (PlannedDepthDraw& planned : outPlannedDraws)
    {
        if (planned.masked)
        {
            MaterialBindingOptions options;
            options.allowNormalMap = false;
            planned.materialBinding = m_materialSystem->PrepareMaterialBinding(
                planned.packet.packet.materialKey.material, nullptr, options);
            if (!planned.materialBinding.IsDrawable() ||
                !context.RetainSubmissionResource(
                    Ref<RefCounted>(planned.materialBinding.constantBuffer)) ||
                !context.RetainSubmissionResource(
                    Ref<RefCounted>(planned.materialBinding.descriptorSetRef)))
            {
                m_drawStats.failureReason =
                    RenderPolicyReason::UnexpectedRecordingFailure;
                ++m_drawStats.skippedMaterialBindingCount;
                outPlannedDraws.clear();
                return false;
            }
        }

        if (planned.instanced || rigidBatch.Includes(planned))
        {
            continue;
        }
        const RenderObject* const object = ResolveUniqueObject(
            *m_renderScene,
            planned.packet.packet.objectId,
            planned.packet.packet.primitiveData);
        if (object == nullptr)
        {
            m_drawStats.failureReason = RenderPolicyReason::InconsistentFacts;
            outPlannedDraws.clear();
            return false;
        }
        SkinningPaletteBufferBinding skinningBuffers;
        SkinningPaletteSliceBinding skinningSlice;
        if (!ResolveSkinningPaletteBinding(
                *object, planned.buffers, m_deformationResources.get(),
                skinningBuffers, skinningSlice) ||
            !m_pipelineCache->CreateObjectConstantBinding(
                object->worldMatrix,
                object->normalMatrix,
                object->previousWorldMatrix,
                view.previousViewProjectionMatrix,
                object->previousWorldMatrixValid != 0 &&
                    view.previousViewProjectionValid != 0 &&
                    !view.resetTemporalHistory,
                true,
                skinningBuffers,
                skinningSlice,
                nullptr,
                planned.objectBinding) ||
            !context.RetainSubmissionResource(
                Ref<RefCounted>(planned.objectBinding.constantBuffer)) ||
            (planned.objectBinding.instanceBuffer &&
             !context.RetainSubmissionResource(
                 Ref<RefCounted>(planned.objectBinding.instanceBuffer))) ||
            !context.RetainSubmissionResource(
                Ref<RefCounted>(planned.objectBinding.descriptorSet)))
        {
            m_drawStats.failureReason =
                RenderPolicyReason::UnexpectedRecordingFailure;
            outPlannedDraws.clear();
            return false;
        }
    }
    if (!rigidBatch.Publish(*m_pipelineCache, view.previousViewProjectionMatrix,
                            context, outPlannedDraws))
    {
        m_drawStats.failureReason = RenderPolicyReason::UnexpectedRecordingFailure;
        outPlannedDraws.clear();
        return false;
    }
    return true;
}

void DepthPrepass::ApplyDirectInstancePlan(
    RenderGraphPassContext& context,
    const ViewData& view,
    std::vector<PlannedDepthDraw>& plannedDraws)
{
    if (view.instancingMode == RenderInstancingMode::Disabled ||
        m_directInstancePlan.instancedBatchCount == 0)
    {
        return;
    }
    const auto fallback = [this]()
    {
        m_drawStats.instancingFallbackBatchCount +=
            m_directInstancePlan.instancedBatchCount;
    };
    if (m_directInstancingPreflightFailed ||
        !m_directInstanceStream.IsValid() ||
        m_directInstancePlan.pass != RenderPassKind::Depth ||
        m_directInstancePlan.executedPacketCount != plannedDraws.size() ||
        m_directInstancePlan.submittedInstanceCount != plannedDraws.size() ||
        m_directInstancePlan.submittedDrawCount !=
            m_directInstancePlan.batches.size() ||
        m_directInstanceStream.batchBindings.size() !=
            m_directInstancePlan.instancedBatchCount)
    {
        fallback();
        return;
    }

    std::vector<bool> consumed(plannedDraws.size(), false);
    uint32 instancedBatchCount = 0;
    size_t batchBindingIndex = 0;
    for (const RenderInstanceBatch& batch : m_directInstancePlan.batches)
    {
        if (batch.members.empty() ||
            batch.members.size() > std::numeric_limits<uint32>::max() ||
            (batch.instanced &&
             (batch.members.size() < 2 ||
              batch.reason != RenderInstanceBatchReason::None)) ||
            (!batch.instanced && batch.members.size() != 1))
        {
            fallback();
            return;
        }

        for (const RenderInstanceBatchMember& member : batch.members)
        {
            if (member.directPacketIndex >= plannedDraws.size() ||
                consumed[member.directPacketIndex])
            {
                fallback();
                return;
            }

            const PlannedDepthDraw& planned =
                plannedDraws[member.directPacketIndex];
            if (member.packetId != planned.packet.packetId ||
                MakeRenderInstanceBatchKey(planned.packet.packet,
                                           planned.packet.layout) != batch.key)
            {
                fallback();
                return;
            }
            consumed[member.directPacketIndex] = true;
        }

        if (!batch.instanced)
        {
            continue;
        }
        if (batchBindingIndex >= m_directInstanceStream.batchBindings.size())
        {
            fallback();
            return;
        }
        const RasterInstanceStreamBatchBinding& streamBinding =
            m_directInstanceStream.batchBindings[batchBindingIndex++];
        if (streamBinding.key != batch.key ||
            streamBinding.firstInstance != batch.firstInstance ||
            streamBinding.instanceCount != batch.members.size())
        {
            fallback();
            return;
        }
        ++instancedBatchCount;
    }
    if (!std::all_of(consumed.begin(), consumed.end(),
                     [](bool value) { return value; }) ||
        instancedBatchCount != m_directInstancePlan.instancedBatchCount ||
        batchBindingIndex != m_directInstanceStream.batchBindings.size())
    {
        fallback();
        return;
    }

    std::vector<RHIPipeline*> pipelines;
    pipelines.reserve(instancedBatchCount);
    for (const RenderInstanceBatch& batch : m_directInstancePlan.batches)
    {
        if (!batch.instanced)
        {
            continue;
        }

        const uint32 leaderIndex = batch.members.front().directPacketIndex;
        const PlannedDepthDraw& leader = plannedDraws[leaderIndex];
        RHIPipeline* pipeline = m_pipelineCache->GetGPUDrivenDepthOnlyPipeline(
            leader.packet.packet.pipelineKey.cullMode,
            leader.packet.packet.pipelineKey.reverseWinding);
        if (pipeline == nullptr || leader.masked || leader.skinned ||
            !m_pipelineCache->GetRasterPipelineBinding(pipeline).RetainForSubmission(context))
        {
            fallback();
            return;
        }
        pipelines.push_back(pipeline);
    }

    // Object constants are invariant across this stream's rigid groups.
    // Keep the binding local to this recording and retain it before compaction.
    ObjectConstantBinding sharedObject;
    if (!m_pipelineCache->CreateObjectConstantBinding(
            Mat4Identity(), Mat4Identity(), Mat4Identity(),
            view.previousViewProjectionMatrix, false, true, {}, {},
            m_directInstanceStream.instances.Get(), sharedObject) ||
        !context.RetainSubmissionResource(Ref<RefCounted>(sharedObject.constantBuffer)) ||
        !context.RetainSubmissionResource(Ref<RefCounted>(sharedObject.instanceBuffer)) ||
        !context.RetainSubmissionResource(Ref<RefCounted>(sharedObject.descriptorSet)))
    {
        fallback();
        return;
    }

    std::vector<PlannedDepthDraw> batched;
    batched.reserve(m_directInstancePlan.batches.size());
    size_t bindingIndex = 0;
    size_t committedBatchBindingIndex = 0;
    for (const RenderInstanceBatch& batch : m_directInstancePlan.batches)
    {
        const uint32 leaderIndex = batch.members.front().directPacketIndex;
        if (!batch.instanced)
        {
            batched.push_back(std::move(plannedDraws[leaderIndex]));
            continue;
        }

        PlannedDepthDraw leader = std::move(plannedDraws[leaderIndex]);
        const RasterInstanceStreamBatchBinding& streamBinding =
            m_directInstanceStream.batchBindings[committedBatchBindingIndex++];
        leader.pipeline = pipelines[bindingIndex];
        leader.objectBinding = sharedObject;
        leader.instanceIndexBuffer = m_directInstanceStream.instanceIndices;
        leader.packet.packet.arguments.instanceCount =
            static_cast<uint32>(batch.members.size());
        leader.packet.packet.arguments.firstInstance = streamBinding.firstInstance;
        leader.representedPacketCount =
            static_cast<uint32>(batch.members.size());
        leader.instanced = true;
        batched.push_back(std::move(leader));
        ++bindingIndex;
    }
    plannedDraws = std::move(batched);
}

bool DepthPrepass::TryDrawPlannedDirect(
    RHICommandContext& ctx,
    std::span<const PlannedDepthDraw> plannedDraws)
{
    static const DirectRenderSubmissionStrategy strategy;
    for (const PlannedDepthDraw& planned : plannedDraws)
    {
        ctx.SetPipeline(planned.pipeline);
        ctx.SetDescriptorSet(0, planned.frameSet);
        ctx.SetDescriptorSet(1,
                             planned.objectBinding.descriptorSet.Get(),
                             planned.objectBinding.dynamicOffsets);
        ctx.SetVertexBuffer(0, planned.buffers.positionBuffer);
        if (planned.masked)
        {
            ctx.SetVertexBuffer(2, planned.buffers.uvBuffer);
            ctx.SetVertexBuffer(
                7,
                planned.packet.packet.pipelineKey.requiresUV1
                    ? planned.buffers.uv1Buffer
                    : planned.buffers.uvBuffer);
            ctx.SetDescriptorSet(2,
                                 planned.materialBinding.descriptorSet,
                                 planned.materialBinding.dynamicOffsets);
        }
        if (planned.skinned)
        {
            ctx.SetVertexBuffer(4, planned.buffers.boneIndicesBuffer);
            ctx.SetVertexBuffer(5, planned.buffers.boneWeightsBuffer);
        }
        if (planned.instanced)
        {
            ctx.SetVertexBuffer(6, planned.instanceIndexBuffer.Get());
        }
        ctx.SetIndexBuffer(planned.buffers.indexBuffer, RHIFormat::R32_UINT);
        const RenderDrawArguments& args = planned.packet.packet.arguments;
        RenderSubmissionRequest request;
        request.kind = RenderSubmissionKind::DirectIndexed;
        request.directIndexed = {
            args.indexCount,
            args.instanceCount,
            args.firstIndex,
            args.vertexOffset,
            args.firstInstance};
        const RenderSubmissionResult submission = strategy.Submit(ctx, request);
        if (submission.validationCode != RenderSubmissionValidationCode::Success)
        {
            return false;
        }
        if (submission.recorded)
        {
            ++m_drawStats.directDrawCount;
            ++m_drawStats.submittedDrawCount;
            m_drawStats.submittedInstanceCount += args.instanceCount;
            m_drawStats.executedPacketCount += planned.representedPacketCount;
            if (planned.instanced)
            {
                ++m_drawStats.instancedBatchCount;
            }
        }
    }
    m_drawStats.directPacketPathUsed = true;
    return true;
}

void DepthPrepass::Execute(RHICommandContext& ctx, const ViewData& view)
{
    (void)ctx;
    (void)view;
    // Typed AddToGraph owns graph resource realization and execution.
}

void DepthPrepass::Execute(RenderGraphPassContext& context,
                           const ViewData& view)
{
    RHICommandContext& ctx = context.Commands();
    m_drawStats = {};
    const bool sceneHasSkinning = m_renderScene != nullptr &&
        std::any_of(m_renderScene->GetObjects().begin(),
                    m_renderScene->GetObjects().end(),
                    [](const RenderObject& object)
                    {
                        return object.HasSkinningData();
                    });
    if (sceneHasSkinning && !HasExactDeformationBuffers(
            context, m_deformationResources.get(), m_currentPaletteReadHandle,
            m_previousPaletteReadHandle))
    {
        m_drawStats.failureReason = RenderPolicyReason::ResourcesUnavailable;
        context.MarkExecutionFailed(
            "DepthPrepass deformation graph resources do not match the recording snapshot");
        return;
    }
    m_drawStats.directInstanceUploadBytes =
        m_directInstanceStream.instanceUploadBytes;
    m_drawStats.directInstanceIndexUploadBytes =
        m_directInstanceStream.indexUploadBytes;
    m_drawStats.directInstancePatchedRowCount =
        m_directInstanceStream.instancePatchedRowCount;
    m_drawStats.directInstanceIndexPatchedRowCount =
        m_directInstanceStream.indexPatchedRowCount;
    m_drawStats.directInstanceActiveCount =
        m_directInstanceStream.activeInstanceCount;
    m_drawStats.directInstanceActiveCapacity =
        m_directInstanceStream.activeInstanceCapacity;
    m_drawStats.directInstanceFullMaterialization =
        m_directInstanceStream.instanceFullMaterialization;
    m_drawStats.directInstanceIndexFullMaterialization =
        m_directInstanceStream.indexFullMaterialization;
    m_drawStats.directInstanceUploadWork =
        m_directInstanceStream.instanceUploadWork;
    m_drawStats.directInstanceIndexUploadWork =
        m_directInstanceStream.indexUploadWork;
    if (m_directInstanceStreamCache)
    {
        m_drawStats.directMutationTotals =
            m_directInstanceStreamCache->mutationTotals;
        m_drawStats.directMutationTotalsSaturated =
            m_directInstanceStreamCache->mutationTotalsSaturated;
    }
    uint64 gpuLaneSubmissionCpuNanoseconds = 0;
    uint64 directLaneSubmissionCpuNanoseconds = 0;
    bool gpuLaneSubmissionTimingAvailable = false;
    bool directLaneSubmissionTimingAvailable = false;
    const auto reportGPUSceneRecordingFailure = [&]()
    {
        if (m_gpuSceneRasterEnabled && m_gpuSceneRecordingFailure)
        {
            m_gpuSceneRecordingFailure->store(true);
        }
    };

    RHITextureView* depthTargetView =
        context.GetTextureView(m_depthTargetViewHandle);

    if (!m_pipelineCache || !m_renderScene || !depthTargetView)
    {
        reportGPUSceneRecordingFailure();
        return;
    }

    if (depthTargetView->GetTexture() == nullptr)
    {
        RVX_RENDER_WARN("DepthPrepass: submission ownership rejected graph-owned depth attachment");
        reportGPUSceneRecordingFailure();
        return;
    }

    const auto updatePlanReport = [&](RenderExecutionStatus status,
                                      RenderPolicyReason reason,
                                      uint32 executedPackets,
                                      bool gpuLane,
                                      RenderVisibilityMode visibility)
    {
        if (status == RenderExecutionStatus::Failed)
        {
            reportGPUSceneRecordingFailure();
        }
        if (view.renderFrameExecutionReport == nullptr)
        {
            return;
        }
        for (RenderPassExecutionReport& report :
             view.renderFrameExecutionReport->passes)
        {
            if (report.pass != RenderPassKind::Depth)
            {
                continue;
            }
            report.status = status;
            report.executedVisibility = visibility;
            report.reason = reason;
            RenderPassLaneExecutionReport& lane =
                gpuLane ? report.gpuDrivenLane : report.directLane;
            lane.status = status;
            lane.reason = reason;
            lane.executedCountsAvailable = !gpuLane ||
                m_drawStats.gpuDrivenIndirectExecutedDrawCountAvailable;
            lane.executedPacketCount = lane.executedCountsAvailable
                ? executedPackets
                : 0;
            lane.executedDrawCount = lane.executedCountsAvailable
                ? (gpuLane ? m_drawStats.gpuDrivenIndirectDrawCount
                           : m_drawStats.directDrawCount)
                : 0;
            if (status == RenderExecutionStatus::Failed)
            {
                view.renderFrameExecutionReport->status = status;
            }
            break;
        }
        view.renderFrameExecutionReport->frameSequence =
            view.renderFrameExecutionPlan
                ? view.renderFrameExecutionPlan->frameSequence
                : 0;
    };

    if (view.renderFrameExecutionPlan != nullptr &&
        view.meshPassPreparation == nullptr)
    {
        m_drawStats.planRequested = true;
        m_drawStats.failureReason = RenderPolicyReason::InconsistentFacts;
        updatePlanReport(RenderExecutionStatus::Failed,
                         m_drawStats.failureReason,
                         0,
                         false,
                         RenderVisibilityMode::Cpu);
        return;
    }

    // A published plan is authoritative.  Build and preflight the entire
    // Direct lane before beginning the render pass, and never replay Direct
    // work when a planned GPU lane fails at recording time.
    if (view.renderFrameExecutionPlan != nullptr &&
        view.meshPassPreparation != nullptr)
    {
        m_drawStats.planRequested = true;
        const RenderPassExecutionPlan* depthPlan = nullptr;
        for (const RenderPassExecutionPlan& candidate :
             view.renderFrameExecutionPlan->passes)
        {
            if (candidate.pass == RenderPassKind::Depth)
            {
                depthPlan = &candidate;
                break;
            }
        }
        if (depthPlan == nullptr)
        {
            m_drawStats.failureReason = RenderPolicyReason::InconsistentFacts;
            updatePlanReport(RenderExecutionStatus::Failed,
                             m_drawStats.failureReason,
                             0,
                             false,
                             RenderVisibilityMode::Cpu);
            return;
        }

        const uint32 plannedGPUCount =
            depthPlan->partition.gpuDrivenPacketCount;
        const uint32 plannedDirectCount =
            depthPlan->partition.directPacketCount;
        const bool plannedGPU = plannedGPUCount != 0;
        const bool plannedDirect = plannedDirectCount != 0;
        if (plannedGPU && !ValidatePlannedGPUDrivenPacketRange(
                              *view.renderFrameExecutionPlan,
                              RenderPassKind::Depth,
                              view.meshPassPreparation->depth))
        {
            m_drawStats.failureReason = RenderPolicyReason::InconsistentFacts;
            updatePlanReport(RenderExecutionStatus::Failed,
                             m_drawStats.failureReason,
                             0,
                             true,
                             depthPlan->visibility);
            return;
        }

        // Preflight the Direct lane before attachment mutation. A Direct-only
        // or all-Skip plan still records an empty pass so the planned clear is
        // deterministic. Hybrid plans preflight both lanes before recording.
        const bool validateDirectPlan = plannedDirect || !plannedGPU;
        const bool executeDirectLane = plannedDirect ||
            (!plannedGPU && depthPlan->partition.inputPacketCount == 0);
        std::vector<PlannedDepthDraw> plannedDraws;
        if (validateDirectPlan &&
            !BuildPlannedDirectBatch(context, view, plannedDraws))
        {
            updatePlanReport(RenderExecutionStatus::Failed,
                             m_drawStats.failureReason,
                             0,
                             false,
                             depthPlan->visibility);
            return;
        }

        ObjectConstantBinding tier1ObjectBinding;
        RHIDescriptorSetRef gpuFrameDescriptorSet;
        std::vector<PlannedGPUDrivenDepthDraw> plannedGPUBatches;
        bool gpuPreflightReady = plannedGPU;
        if (plannedGPU)
        {
            const bool usesGPUSceneRaster = m_gpuSceneRasterEnabled;
            uint32 gpuDrawItemCount = 0;
            if (!m_gpuCulling || !m_pipelineCache ||
                (!usesGPUSceneRaster && !m_gpuCulling->GetInstanceBuffer()) ||
                !m_gpuCulling->GetVisibleInstanceBuffer() ||
                !AreGPUDrivenDepthGroupsDrawable(
                    plannedGPUCount,
                    depthPlan->partition.drawGroupCount,
                    gpuDrawItemCount) ||
                (usesGPUSceneRaster &&
                  (!m_gpuSceneRasterBinding ||
                   !m_gpuSceneRasterBinding->IsReadyForBinding() ||
                   !m_gpuSceneRasterBinding->depthPipeline)))
            {
                gpuPreflightReady = false;
            }
            if (gpuPreflightReady)
            {
                gpuFrameDescriptorSet = m_pipelineCache->GetFrameDescriptorSetSnapshot();
                const auto& groups = m_gpuCulling->GetDrawGroups();
                plannedGPUBatches.reserve(groups.size());
                for (uint32 groupIndex = 0;
                     groupIndex < static_cast<uint32>(groups.size());
                     ++groupIndex)
                {
                    const GPUCullingDrawGroup& group = groups[groupIndex];
                    const MeshGPUBuffers buffers = ResolveRenderMeshBuffers(
                        m_resourceRegistry, group.mesh);
                    if (!buffers.IsValid() ||
                        (usesGPUSceneRaster &&
                          group.pipelineVariant != MaterialPipelineVariant::Opaque))
                    {
                        gpuPreflightReady = false;
                        break;
                    }
                    RHIPipeline* const pipeline = usesGPUSceneRaster
                        ? m_pipelineCache->GetGPUSceneDepthOnlyPipeline(
                              group.batchKey.pipeline.cullMode,
                              group.batchKey.pipeline.reverseWinding)
                        : m_pipelineCache->GetGPUDrivenDepthOnlyPipeline(
                              group.batchKey.pipeline.cullMode,
                              group.batchKey.pipeline.reverseWinding);
                    if (pipeline == nullptr ||
                        !m_pipelineCache->GetRasterPipelineBinding(pipeline).RetainForSubmission(context))
                    {
                        gpuPreflightReady = false;
                        break;
                    }
                    PlannedGPUDrivenDepthDraw planned;
                    planned.groupIndex = groupIndex;
                    planned.buffers = buffers;
                    planned.pipeline = RHIPipelineRef(pipeline);
                    plannedGPUBatches.emplace_back(std::move(planned));
                }
            }
            if (gpuPreflightReady &&
                (!gpuFrameDescriptorSet ||
                !context.RetainSubmissionResource(
                    Ref<RefCounted>(gpuFrameDescriptorSet))))
            {
                gpuPreflightReady = false;
            }
            if (gpuPreflightReady && !usesGPUSceneRaster &&
                (!m_pipelineCache->CreateObjectConstantBinding(
                     Mat4Identity(),
                     Mat4Identity(),
                     Mat4Identity(),
                     view.previousViewProjectionMatrix,
                     false,
                     true,
                     {},
                     {},
                     m_gpuCulling->GetInstanceBuffer(),
                     tier1ObjectBinding) ||
                 !context.RetainSubmissionResource(
                     Ref<RefCounted>(tier1ObjectBinding.constantBuffer)) ||
                 (tier1ObjectBinding.instanceBuffer &&
                  !context.RetainSubmissionResource(
                      Ref<RefCounted>(tier1ObjectBinding.instanceBuffer))) ||
                 !context.RetainSubmissionResource(
                     Ref<RefCounted>(tier1ObjectBinding.descriptorSet))))
            {
                gpuPreflightReady = false;
            }
        }

        if (plannedGPU && !gpuPreflightReady && !executeDirectLane)
        {
            m_drawStats.failureReason = RenderPolicyReason::UnexpectedRecordingFailure;
            updatePlanReport(RenderExecutionStatus::Failed,
                             m_drawStats.failureReason,
                             0,
                             true,
                             depthPlan->visibility);
            return;
        }

        m_drawStats.planValidated = true;
        m_drawStats.plannedPacketCount =
            plannedGPUCount + plannedDirectCount;
        m_drawStats.compiledPacketCount = plannedGPUCount +
            static_cast<uint32>(plannedDraws.size());

        const RenderViewClearActions clearActions =
            ResolveRenderViewClearActions(view.clearPolicy, view.clearColor);
        RHIRenderPassDesc rpDesc;
        rpDesc.SetDepthStencil(depthTargetView,
                               clearActions.depthLoadOp,
                               RHIStoreOp::Store,
                               m_pipelineCache->GetDepthClearValue(),
                               0);
        ctx.BeginRenderPass(rpDesc);
        ctx.SetViewport(view.GetRHIViewport());
        ctx.SetScissor(view.GetRHIScissor());

        bool gpuRecorded = true;
        bool directRecorded = true;
        if (plannedGPU)
        {
            const auto laneStart = std::chrono::steady_clock::now();
            gpuRecorded = gpuPreflightReady && TryDrawGPUDrivenIndirect(
                ctx,
                gpuFrameDescriptorSet.Get(),
                m_gpuSceneRasterEnabled ? nullptr : &tier1ObjectBinding,
                plannedGPUBatches,
                plannedGPUCount,
                depthPlan->partition.drawGroupCount);
            if (!gpuRecorded && m_gpuSceneRasterEnabled &&
                m_gpuSceneRecordingFailure)
            {
                m_gpuSceneRecordingFailure->store(true);
            }
            gpuLaneSubmissionCpuNanoseconds = static_cast<uint64>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - laneStart).count());
            gpuLaneSubmissionTimingAvailable = true;
        }
        if (executeDirectLane)
        {
            const auto laneStart = std::chrono::steady_clock::now();
            directRecorded = TryDrawPlannedDirect(ctx, plannedDraws);
            directLaneSubmissionCpuNanoseconds = static_cast<uint64>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - laneStart).count());
            directLaneSubmissionTimingAvailable = true;
        }
        ctx.EndRenderPass();

        const bool passRecorded = gpuRecorded && directRecorded;
        if (!passRecorded)
        {
            reportGPUSceneRecordingFailure();
        }
        m_drawStats.failureReason = passRecorded
            ? RenderPolicyReason::None
            : RenderPolicyReason::UnexpectedRecordingFailure;
        if (view.renderFrameExecutionReport != nullptr)
        {
            for (RenderPassExecutionReport& report :
                 view.renderFrameExecutionReport->passes)
            {
                if (report.pass != RenderPassKind::Depth)
                {
                    continue;
                }
                report.status = passRecorded
                    ? RenderExecutionStatus::Completed
                    : RenderExecutionStatus::Failed;
                report.executedVisibility = depthPlan->visibility;
                report.reason = passRecorded
                    ? depthPlan->reason
                    : m_drawStats.failureReason;
                report.skippedPacketCount =
                    depthPlan->partition.skippedPacketCount;
                report.gpuDrivenLane.status = plannedGPU
                    ? (gpuRecorded ? RenderExecutionStatus::Completed
                                   : RenderExecutionStatus::Failed)
                    : RenderExecutionStatus::NotAttempted;
                report.gpuDrivenLane.reason = plannedGPU && !gpuRecorded
                    ? RenderPolicyReason::UnexpectedRecordingFailure
                    : RenderPolicyReason::None;
                report.gpuDrivenLane.executedCountsAvailable = plannedGPU &&
                    m_drawStats.gpuDrivenIndirectExecutedDrawCountAvailable;
                // A late group failure does not erase commands already
                // recorded by earlier groups. Report the actual submitted
                // prefix while marking the lane failed; never claim zero or
                // replay that prefix through Direct.
                report.gpuDrivenLane.executedPacketCount =
                    report.gpuDrivenLane.executedCountsAvailable
                    ? m_drawStats.gpuDrivenIndirectDrawCount
                    : 0;
                report.gpuDrivenLane.executedDrawCount =
                    report.gpuDrivenLane.executedCountsAvailable
                    ? m_drawStats.gpuDrivenIndirectDrawCount
                    : 0;
                report.gpuDrivenLane.submissionCpuNanoseconds =
                    gpuLaneSubmissionCpuNanoseconds;
                report.gpuDrivenLane.submissionCpuTimingAvailable =
                    gpuLaneSubmissionTimingAvailable;
                report.directLane.status = executeDirectLane
                    ? (directRecorded ? RenderExecutionStatus::Completed
                                      : RenderExecutionStatus::Failed)
                    : RenderExecutionStatus::NotAttempted;
                report.directLane.reason = executeDirectLane && !directRecorded
                    ? RenderPolicyReason::UnexpectedRecordingFailure
                    : RenderPolicyReason::None;
                report.directLane.executedCountsAvailable = executeDirectLane;
                report.directLane.executedPacketCount =
                    m_drawStats.executedPacketCount;
                report.directLane.executedDrawCount =
                    m_drawStats.directDrawCount;
                report.directLane.submissionCpuNanoseconds =
                    directLaneSubmissionCpuNanoseconds;
                report.directLane.submissionCpuTimingAvailable =
                    directLaneSubmissionTimingAvailable;
                if (!passRecorded)
                {
                    view.renderFrameExecutionReport->status =
                        RenderExecutionStatus::Failed;
                }
                break;
            }
            view.renderFrameExecutionReport->frameSequence =
                view.renderFrameExecutionPlan->frameSequence;
        }
        return;
    }

    m_drawStats.planRequested = true;
    m_drawStats.failureReason = RenderPolicyReason::InconsistentFacts;
}

} // namespace RVX
