#include "Features/DefaultRenderComposition.h"
#include "Core/Log.h"
#include "Render/Passes/LocalShadowPass.h"
#include "Render/Passes/RayTracedReflectionPass.h"
#include "Render/Passes/RayTracedShadowPass.h"
#include "Render/PipelineCache.h"

#include "Features/AmbientOcclusionFeatureAdapter.h"
#include "Features/CoatReflections.h"
#include "Features/DeferredRecipeFeatureAdapter.h"
#include "Features/DiffuseGIFeatureAdapter.h"
#include "Features/DiffuseGIHistory.h"
#include "Features/LegacyForwardFeatureAdapter.h"
#include "Features/OpaqueSceneColorHistory.h"
#include "Features/PostProcessPipelineFeatureAdapter.h"
#include "Features/ReflectionFeatureAdapter.h"
#include "Features/TranslucencyFeatureAdapter.h"
#include "Features/VolumetricLightingFeatureAdapter.h"
#include "Render/PostProcess/Bloom.h"
#include "Render/PostProcess/ChromaticAberration.h"
#include "Render/PostProcess/ColorGrading.h"
#include "Render/PostProcess/FilmGrain.h"
#include "Render/PostProcess/FXAA.h"
#include "Render/PostProcess/PostProcessStack.h"
#include "Render/PostProcess/ScreenSpaceOutline.h"
#include "Render/PostProcess/TAA.h"
#include "Render/PostProcess/ToneMapping.h"
#include "Render/PostProcess/Vignette.h"
#include "Render/RayTracing/DiffuseGI.h"

#include <algorithm>
#include <utility>


namespace RVX
{
DefaultRenderComposition::DefaultRenderComposition()
    : m_passBundle(std::make_unique<DefaultRenderPassBundle>())
    , m_opaqueSceneColorHistory(std::make_unique<OpaqueSceneColorHistory>())
    , m_diffuseGI(std::make_unique<DiffuseGI>())
    , m_diffuseGIHistory(std::make_unique<DiffuseGIHistory>())
{
}

DefaultRenderComposition::~DefaultRenderComposition()
{
    Shutdown();
}

DefaultRenderPassBundle&
DefaultRenderComposition::GetPassBundle() noexcept
{
    return *m_passBundle;
}

const DefaultRenderPassBundle&
DefaultRenderComposition::GetPassBundle() const noexcept
{
    return *m_passBundle;
}

void DefaultRenderComposition::InstallDefaultPassBundle(
    std::unique_ptr<DefaultRenderPassBundle> passBundle)
{
    if (passBundle == nullptr)
    {
        return;
    }
    if (m_defaultPassBundleInstalled)
    {
        // The incoming set has already received OnAdd during construction.
        // Rejecting a duplicate installation must still balance that lifecycle.
        passBundle->Clear();
        return;
    }

    ResetFeatures();
    if (m_passBundle != nullptr)
    {
        passBundle->PrependOwnedPassesFrom(*m_passBundle);
    }
    m_passBundle = std::move(passBundle);
    m_defaultPassBundleInstalled = true;
}

void DefaultRenderComposition::BeginFeatureRegistration()
{
    ResetFeatures();
    m_featureRegistry = std::make_unique<RenderFeatureRegistry>();
}

RenderFeatureRegistryCode DefaultRenderComposition::DeclareImplementedRecipe(
    RenderPipelineRecipe recipe)
{
    return m_featureRegistry != nullptr
        ? m_featureRegistry->DeclareImplementedRecipe(recipe)
        : RenderFeatureRegistryCode::RegistryNotSealed;
}

RenderFeatureRegistryCode DefaultRenderComposition::RegisterFeature(
    std::unique_ptr<IRenderFeature> feature)
{
    if (m_featureRegistry == nullptr || feature == nullptr)
    {
        return RenderFeatureRegistryCode::InvalidFeature;
    }

    IRenderFeature* const borrowed = feature.get();
    const RenderFeatureRegistryCode code =
        m_featureRegistry->Register(std::move(feature));
    if (code == RenderFeatureRegistryCode::Success)
    {
        m_featureIndex.push_back(borrowed);
    }
    return code;
}

RenderFeatureRegistryCode DefaultRenderComposition::SealFeatures()
{
    return m_featureRegistry != nullptr
        ? m_featureRegistry->Seal()
        : RenderFeatureRegistryCode::RegistryNotSealed;
}

void DefaultRenderComposition::ResetFeatures() noexcept
{
    m_featureIndex.clear();
    m_featureRegistry.reset();
}

RenderFeatureRegistry*
DefaultRenderComposition::GetFeatureRegistry() noexcept
{
    return m_featureRegistry.get();
}

const RenderFeatureRegistry*
DefaultRenderComposition::GetFeatureRegistry() const noexcept
{
    return m_featureRegistry.get();
}

size_t DefaultRenderComposition::GetFeatureCount() const noexcept
{
    return m_featureRegistry != nullptr
        ? m_featureRegistry->GetFeatureCount()
        : 0u;
}

bool DefaultRenderComposition::InitializePostProcess(
    IRHIDevice* device,
    PipelineCache* pipelineCache,
    ResourceViewCache* resourceViewCache)
{
    if (device == nullptr)
    {
        return false;
    }

    if (m_postProcessStack != nullptr)
    {
        m_postProcessStack->Shutdown();
    }
    m_postProcessStack = std::make_unique<PostProcessStack>();
    m_postProcessStack->Initialize(device);
    m_postProcessStack->SetExposureResources(pipelineCache);
    m_opaqueSceneColorHistory->Shutdown();
    m_opaqueSceneColorHistory->SetResources(pipelineCache, resourceViewCache);
    if (m_coat) m_coat->Shutdown();
    m_diffuseGIHistory->ReleaseResources();
    m_diffuseGIHistory->SetResources(pipelineCache, resourceViewCache);

    BloomPass* const bloom = m_postProcessStack->AddEffect<BloomPass>();
    ToneMappingPass* const toneMapping =
        m_postProcessStack->AddEffect<ToneMappingPass>();
    ColorGradingPass* const colorGrading =
        m_postProcessStack->AddEffect<ColorGradingPass>();
    ChromaticAberrationPass* const chromaticAberration =
        m_postProcessStack->AddEffect<ChromaticAberrationPass>();
    VignettePass* const vignette =
        m_postProcessStack->AddEffect<VignettePass>();
    FilmGrainPass* const filmGrain =
        m_postProcessStack->AddEffect<FilmGrainPass>();
    FXAAPass* const fxaa = m_postProcessStack->AddEffect<FXAAPass>();
    TAA* const taa = m_postProcessStack->AddEffect<TAA>();
    ScreenSpaceOutlinePass* const outline =
        m_postProcessStack->AddEffect<ScreenSpaceOutlinePass>();

    if (bloom != nullptr)
    {
        bloom->SetResources(device,
            pipelineCache ? pipelineCache->GetToneBloomPipelines() : nullptr,
            resourceViewCache);
    }
    if (toneMapping != nullptr)
    {
        toneMapping->SetResources(device,
            pipelineCache ? pipelineCache->GetToneBloomPipelines() : nullptr,
            resourceViewCache);
    }
    if (colorGrading != nullptr)
    {
        colorGrading->SetResources(pipelineCache, resourceViewCache);
    }
    if (chromaticAberration != nullptr)
    {
        chromaticAberration->SetResources(pipelineCache, resourceViewCache);
    }
    if (vignette != nullptr)
    {
        vignette->SetResources(pipelineCache, resourceViewCache);
    }
    if (filmGrain != nullptr)
    {
        filmGrain->SetResources(pipelineCache, resourceViewCache);
    }
    if (fxaa != nullptr)
    {
        fxaa->SetResources(pipelineCache, resourceViewCache);
    }
    if (taa != nullptr)
    {
        taa->SetResources(pipelineCache, resourceViewCache);
    }
    if (outline != nullptr)
    {
        outline->SetResources(pipelineCache, resourceViewCache);
    }
    return true;
}

PostProcessStack* DefaultRenderComposition::GetPostProcessStack() noexcept
{
    return m_postProcessStack.get();
}

const PostProcessStack*
DefaultRenderComposition::GetPostProcessStack() const noexcept
{
    return m_postProcessStack.get();
}

void DefaultRenderComposition::Shutdown() noexcept
{
    ResetFeatures();
    if (m_coat) m_coat->Shutdown();
    m_coat.reset();
    m_diffuseGI->Shutdown();
    m_diffuseGIHistory->Shutdown();
    m_opaqueSceneColorHistory->Shutdown();
    if (m_postProcessStack != nullptr)
    {
        m_postProcessStack->Shutdown();
        m_postProcessStack.reset();
    }
    if (m_passBundle != nullptr)
    {
        m_passBundle->Clear();
    }
    m_defaultPassBundleInstalled = false;
}
void DefaultRenderComposition::ConfigureDiffuseGI(IRHIDevice* device, PipelineCache* pipelines,
    RayTracingSceneManager* scene, RenderResourceRegistry* resources,
    ResourceViewCache* views, RenderSubmissionTracker* submissions)
{
    m_diffuseGI->Initialize(device,pipelines,scene,resources,views,submissions);
    m_diffuseGIHistory->SetResources(pipelines,views);
    m_diffuseGIHistory->SetTransport(m_diffuseGI.get());
}
bool DefaultRenderComposition::NotifyDiffuseGISubmission(uint64 sequence,const GPUCompletionToken& completion)
{
    return !m_diffuseGI->HasUnsubmittedFrame(sequence) || m_diffuseGI->NotifySubmission(sequence,completion);
}
std::shared_ptr<LocalShadowPass> DefaultRenderComposition::BeginLocalShadowRecording()
{
    m_localShadowRecording = std::make_shared<LocalShadowPass>();
    return m_localShadowRecording;
}

void DefaultRenderComposition::AbandonDiffuseGIRecording()
{
    m_diffuseGI->AbandonUnsubmitted();
}

bool DefaultRenderComposition::HasRecipeComposition(RenderPipelineRecipe recipe) const noexcept
{
    return m_featureRegistry != nullptr &&
        FindFeature<LegacyForwardFeatureAdapter>() != nullptr &&
        FindFeature<AmbientOcclusionFeatureAdapter>() != nullptr &&
        FindFeature<ForwardLightingFeatureAdapter>() != nullptr &&
        FindFeature<DiffuseGIFeatureAdapter>() != nullptr &&
        FindFeature<ReflectionFeatureAdapter>() != nullptr &&
        FindFeature<VolumetricLightingFeatureAdapter>() != nullptr &&
        FindFeature<ForwardSpecialFeatureAdapter>() != nullptr &&
        FindFeature<TranslucencyFeatureAdapter>() != nullptr &&
        FindFeature<PostProcessPipelineFeatureAdapter>() != nullptr &&
        (!UsesDeferredOpaquePath(recipe) ||
         (FindFeature<DeferredGeometryFeatureAdapter>() != nullptr &&
          FindFeature<DeferredLightingFeatureAdapter>() != nullptr &&
          FindFeature<DeferredForwardSpecialFeatureAdapter>() != nullptr));
}

bool DefaultRenderComposition::HasFeatureRegistry() const noexcept
{
    return m_featureRegistry != nullptr;
}

void DefaultRenderComposition::SetFrameRecordInputs(RenderCompositionFrameInputs inputs)
{
    // Share the frozen view and exposure inputs, independent of whether the
    // composition installs a post-process adapter.
    m_diffuseGIHistory->Prepare(inputs.postProcess.frameIdentity,
        inputs.postProcess.viewIdentity, inputs.postProcess.frameInputs);
    if (m_coat)
        m_coat->Prepare(inputs.postProcess.frameInputs);

    // Each adapter copies its exact record. No mutable facade input is retained.
    const auto setPassInput = [&inputs](auto* feature)
    {
        if (feature != nullptr)
        {
            feature->SetRecordContext(inputs.pass);
        }
    };
    setPassInput(FindFeature<LegacyForwardFeatureAdapter>());
    setPassInput(FindFeature<ForwardLightingFeatureAdapter>());
    setPassInput(FindFeature<DiffuseGIFeatureAdapter>());

    if (auto* feature = FindFeature<ReflectionFeatureAdapter>())
    {
        ReflectionFeatureRecordContext context;
        context.pass = inputs.pass;
        context.plan = std::move(inputs.reflection.plan);
        context.probeTextures = inputs.reflection.probeTextures;
        context.probeReady = inputs.reflection.probeReady;
        context.ssrQualityPolicy = inputs.reflection.ssrQualityPolicy;
        context.ssrConfigurationIdentity = inputs.reflection.ssrConfigurationIdentity;
        context.ssrPipelineIdentity = inputs.reflection.ssrPipelineIdentity;
        context.hybridRayTracingPlan = std::move(inputs.reflection.hybridRayTracingPlan);
        feature->SetRecordContext(std::move(context));
    }
    if (auto* feature = FindFeature<VolumetricLightingFeatureAdapter>())
    {
        VolumetricLightingFeatureRecordContext context;
        context.passRecordContext = inputs.pass;
        context.settings = inputs.volumetricLighting.settings;
        context.historyCandidate = inputs.volumetricLighting.historyCandidate;
        context.historySource = inputs.volumetricLighting.historySource;
        context.historyResetReasons = inputs.volumetricLighting.historyResetReasons;
        context.historyAvailable = inputs.volumetricLighting.historyAvailable;
        feature->SetRecordContext(std::move(context));
    }
    setPassInput(FindFeature<ForwardSpecialFeatureAdapter>());
    setPassInput(FindFeature<TranslucencyFeatureAdapter>());
    if (auto* feature = FindFeature<AmbientOcclusionFeatureAdapter>())
    {
        AmbientOcclusionFeatureRecordContext context;
        context.passRecordContext = inputs.pass;
        context.settings = inputs.ambientOcclusion.settings;
        context.historyIdentity = inputs.ambientOcclusion.historyIdentity;
        context.historyResetReasons = inputs.ambientOcclusion.historyResetReasons;
        context.historyAvailable = inputs.ambientOcclusion.historyAvailable;
        feature->SetRecordContext(std::move(context));
    }
    setPassInput(FindFeature<DeferredGeometryFeatureAdapter>());
    setPassInput(FindFeature<DeferredLightingFeatureAdapter>());
    setPassInput(FindFeature<DeferredForwardSpecialFeatureAdapter>());
    if (auto* feature = FindFeature<PostProcessPipelineFeatureAdapter>())
    {
        PostProcessPipelineRecordContext context;
        context.frameIdentity = inputs.postProcess.frameIdentity;
        context.viewIdentity = inputs.postProcess.viewIdentity;
        context.presentableColor = inputs.postProcess.presentableColor;
        context.presentableColorMetadata = inputs.postProcess.presentableColorMetadata;
        context.frameInputs = inputs.postProcess.frameInputs;
        context.passRecordContext = inputs.pass;
        feature->SetRecordContext(std::move(context));
    }
}

RenderFeatureFramePrepareResult DefaultRenderComposition::PrepareFrame(RenderFeatureContext context)
{
    return m_featureRegistry != nullptr
        ? m_featureRegistry->PrepareFrame(std::move(context))
        : RenderFeatureFramePrepareResult{};
}

RenderFeatureRegistryCode DefaultRenderComposition::AddPasses(
    RenderFeatureGraphBuilder& builder, RenderGraphBlackboard& blackboard)
{
    return m_featureRegistry != nullptr
        ? m_featureRegistry->AddPasses(builder, blackboard)
        : RenderFeatureRegistryCode::RegistryNotSealed;
}

RenderFeatureRegistryCode DefaultRenderComposition::FinalizeGraphExecution(const RenderGraph& graph)
{
    return m_featureRegistry != nullptr
        ? m_featureRegistry->FinalizeGraphExecution(graph)
        : RenderFeatureRegistryCode::RegistryNotSealed;
}

RenderExecutionReceipt DefaultRenderComposition::CollectExecutionReceipt(
    const RenderExecutionBuildIdentity& identity) const
{
    return m_featureRegistry != nullptr
        ? m_featureRegistry->CollectExecutionReceipt(identity)
        : RenderExecutionReceipt{};
}

RenderCompositionPassChainSnapshot DefaultRenderComposition::CollectPassChainSnapshot(
    RenderPipelineRecipe recipe) const
{
    if (!HasRecipeComposition(recipe))
    {
        return {};
    }
    RenderCompositionPassChainSnapshot passChain;
    const TranslucencyFeaturePassChainStats translucencyChain =
        FindFeature<TranslucencyFeatureAdapter>()->GetPassChainStats();
    if (UsesDeferredOpaquePath(recipe))
    {
        const DeferredRecipeFeaturePassChainStats geometryChain =
            FindFeature<DeferredGeometryFeatureAdapter>()->GetPassChainStatsSnapshot();
        const DeferredRecipeFeaturePassChainStats postLightingChain =
            FindFeature<DeferredForwardSpecialFeatureAdapter>()->GetPassChainStatsSnapshot();
        passChain.frameSequence = geometryChain.frameSequence != 0
            ? geometryChain.frameSequence
            : (postLightingChain.frameSequence != 0
                ? postLightingChain.frameSequence
                : translucencyChain.frameSequence);
        passChain.registeredPassCount = geometryChain.registeredPassCount;
        passChain.graphPassCount = geometryChain.graphPassCount +
            postLightingChain.graphPassCount +
            translucencyChain.graphPassCount + 1U;
        passChain.skippedDisabledPassCount =
            geometryChain.skippedDisabledPassCount +
            postLightingChain.skippedDisabledPassCount +
            translucencyChain.skippedDisabledPassCount;
        passChain.skippedUnsupportedPassCount =
            geometryChain.skippedUnsupportedPassCount +
            postLightingChain.skippedUnsupportedPassCount +
            translucencyChain.skippedUnsupportedPassCount;
        passChain.passStatuses = geometryChain.passStatuses;
        passChain.graphPassNames = geometryChain.graphPassNames;
        passChain.graphPassNames.emplace_back("DeferredLightingPass");
        passChain.graphPassNames.insert(
            passChain.graphPassNames.end(),
            postLightingChain.graphPassNames.begin(),
            postLightingChain.graphPassNames.end());
        passChain.graphPassNames.insert(
            passChain.graphPassNames.end(),
            translucencyChain.graphPassNames.begin(),
            translucencyChain.graphPassNames.end());
        passChain.unsupportedPassNames = geometryChain.unsupportedPassNames;
        passChain.unsupportedPassNames.insert(
            passChain.unsupportedPassNames.end(),
            postLightingChain.unsupportedPassNames.begin(),
            postLightingChain.unsupportedPassNames.end());
        passChain.unsupportedPassNames.insert(
            passChain.unsupportedPassNames.end(),
            translucencyChain.unsupportedPassNames.begin(),
            translucencyChain.unsupportedPassNames.end());
    }
    else
    {
        const LegacyForwardFeaturePassChainStats surfaceChain =
            FindFeature<LegacyForwardFeatureAdapter>()->GetPassChainStatsSnapshot();
        const LegacyForwardFeaturePassChainStats lightingChain =
            FindFeature<ForwardLightingFeatureAdapter>()->GetPassChainStatsSnapshot();
        const LegacyForwardFeaturePassChainStats specialChain =
            FindFeature<ForwardSpecialFeatureAdapter>()->GetPassChainStatsSnapshot();
        passChain.frameSequence = surfaceChain.frameSequence != 0
            ? surfaceChain.frameSequence
            : (lightingChain.frameSequence != 0
                ? lightingChain.frameSequence : specialChain.frameSequence);
        passChain.registeredPassCount = surfaceChain.registeredPassCount != 0
            ? surfaceChain.registeredPassCount
            : (lightingChain.registeredPassCount != 0
                ? lightingChain.registeredPassCount
                : specialChain.registeredPassCount);
        passChain.graphPassCount = surfaceChain.graphPassCount +
            lightingChain.graphPassCount + specialChain.graphPassCount +
            translucencyChain.graphPassCount;
        passChain.skippedDisabledPassCount =
            surfaceChain.skippedDisabledPassCount +
            lightingChain.skippedDisabledPassCount +
            specialChain.skippedDisabledPassCount +
            translucencyChain.skippedDisabledPassCount;
        passChain.skippedUnsupportedPassCount =
            surfaceChain.skippedUnsupportedPassCount +
            lightingChain.skippedUnsupportedPassCount +
            specialChain.skippedUnsupportedPassCount +
            translucencyChain.skippedUnsupportedPassCount;
        passChain.passStatuses = surfaceChain.passStatuses.empty()
            ? lightingChain.passStatuses : surfaceChain.passStatuses;
        passChain.graphPassNames = surfaceChain.graphPassNames;
        passChain.graphPassNames.insert(
            passChain.graphPassNames.end(),
            lightingChain.graphPassNames.begin(),
            lightingChain.graphPassNames.end());
        passChain.graphPassNames.insert(
            passChain.graphPassNames.end(),
            specialChain.graphPassNames.begin(),
            specialChain.graphPassNames.end());
        passChain.graphPassNames.insert(
            passChain.graphPassNames.end(),
            translucencyChain.graphPassNames.begin(),
            translucencyChain.graphPassNames.end());
        passChain.unsupportedPassNames = surfaceChain.unsupportedPassNames;
        passChain.unsupportedPassNames.insert(
            passChain.unsupportedPassNames.end(),
            lightingChain.unsupportedPassNames.begin(),
            lightingChain.unsupportedPassNames.end());
        passChain.unsupportedPassNames.insert(
            passChain.unsupportedPassNames.end(),
            specialChain.unsupportedPassNames.begin(),
            specialChain.unsupportedPassNames.end());
        passChain.unsupportedPassNames.insert(
            passChain.unsupportedPassNames.end(),
            translucencyChain.unsupportedPassNames.begin(),
            translucencyChain.unsupportedPassNames.end());
    }
    return passChain;
}

std::string DefaultRenderComposition::GetCompositionFailureDiagnostic(
    RenderPipelineRecipe recipe, RenderFeatureRegistryCode code) const
{
    if (!HasRecipeComposition(recipe))
    {
        return "Raster render feature composition is unavailable";
    }
    std::vector<RenderFeatureReadiness> readinessCandidates;
    if (UsesDeferredOpaquePath(recipe))
    {
        readinessCandidates = {
            FindFeature<DeferredGeometryFeatureAdapter>()->ResolveReadiness(),
            FindFeature<AmbientOcclusionFeatureAdapter>()->ResolveReadiness(),
            FindFeature<DeferredLightingFeatureAdapter>()->ResolveReadiness(),
            FindFeature<DiffuseGIFeatureAdapter>()->ResolveReadiness(),
            FindFeature<ReflectionFeatureAdapter>()->ResolveReadiness(),
            FindFeature<VolumetricLightingFeatureAdapter>()->ResolveReadiness(),
            FindFeature<DeferredForwardSpecialFeatureAdapter>()->ResolveReadiness(),
            FindFeature<TranslucencyFeatureAdapter>()->ResolveReadiness(),
            FindFeature<PostProcessPipelineFeatureAdapter>()->ResolveReadiness()};
    }
    else
    {
        readinessCandidates.push_back(
            FindFeature<LegacyForwardFeatureAdapter>()->ResolveReadiness());
        readinessCandidates.push_back(
            FindFeature<AmbientOcclusionFeatureAdapter>()->ResolveReadiness());
        readinessCandidates.push_back(
            FindFeature<ForwardLightingFeatureAdapter>()->ResolveReadiness());
        readinessCandidates.push_back(
            FindFeature<DiffuseGIFeatureAdapter>()->ResolveReadiness());
        readinessCandidates.push_back(
            FindFeature<ReflectionFeatureAdapter>()->ResolveReadiness());
        readinessCandidates.push_back(
            FindFeature<VolumetricLightingFeatureAdapter>()->ResolveReadiness());
        readinessCandidates.push_back(
            FindFeature<ForwardSpecialFeatureAdapter>()->ResolveReadiness());
        readinessCandidates.push_back(
            FindFeature<TranslucencyFeatureAdapter>()->ResolveReadiness());
        readinessCandidates.push_back(
            FindFeature<PostProcessPipelineFeatureAdapter>()->ResolveReadiness());
    }
    const auto failedReadiness = std::find_if(
        readinessCandidates.begin(), readinessCandidates.end(),
        [](const RenderFeatureReadiness& readiness)
        {
            return !readiness.IsReadyToExecute() &&
                   !readiness.diagnostic.empty();
        });
    if (failedReadiness != readinessCandidates.end())
    {
        return failedReadiness->diagnostic;
    }
    return GetRenderFeatureRegistryCodeName(code);
}

bool DefaultRenderComposition::HasAmbientOcclusion() const noexcept
{
    return FindFeature<AmbientOcclusionFeatureAdapter>() != nullptr;
}

bool DefaultRenderComposition::HasVolumetricLighting() const noexcept
{
    return FindFeature<VolumetricLightingFeatureAdapter>() != nullptr;
}

bool DefaultRenderComposition::HasPostProcessPipeline() const noexcept
{
    return FindFeature<PostProcessPipelineFeatureAdapter>() != nullptr;
}

bool DefaultRenderComposition::HasReflection() const noexcept
{
    return FindFeature<ReflectionFeatureAdapter>() != nullptr;
}

void DefaultRenderComposition::AmbientOcclusionAbandonHistoryCandidate() noexcept
{
    auto* feature = FindFeature<AmbientOcclusionFeatureAdapter>();
    if (feature != nullptr)
    {
        feature->AbandonHistoryCandidate();
    }
}

void DefaultRenderComposition::AmbientOcclusionResetHistory() noexcept
{
    auto* feature = FindFeature<AmbientOcclusionFeatureAdapter>();
    if (feature != nullptr)
    {
        feature->ResetHistory();
    }
}

void DefaultRenderComposition::AmbientOcclusionShutdown() noexcept
{
    auto* feature = FindFeature<AmbientOcclusionFeatureAdapter>();
    if (feature != nullptr)
    {
        feature->Shutdown();
    }
}

bool DefaultRenderComposition::AmbientOcclusionRequiresHistoryCommit() const noexcept
{
    const auto* feature = FindFeature<AmbientOcclusionFeatureAdapter>();
    return feature != nullptr ? feature->RequiresHistoryCommit() : false;
}

bool DefaultRenderComposition::AmbientOcclusionNotifyHistorySubmission(
    const RenderViewHistoryIdentity& identity) noexcept
{
    auto* feature = FindFeature<AmbientOcclusionFeatureAdapter>();
    return feature != nullptr ? feature->NotifyHistorySubmission(identity) : false;
}

bool DefaultRenderComposition::AmbientOcclusionCanCommitHistoryAfterPresent(
    const RenderViewHistoryIdentity& identity) const noexcept
{
    const auto* feature = FindFeature<AmbientOcclusionFeatureAdapter>();
    return feature != nullptr ? feature->CanCommitHistoryAfterPresent(identity) : false;
}

bool DefaultRenderComposition::AmbientOcclusionCommitHistoryAfterPresent(
    const RenderViewHistoryIdentity& identity) noexcept
{
    auto* feature = FindFeature<AmbientOcclusionFeatureAdapter>();
    return feature != nullptr ? feature->CommitHistoryAfterPresent(identity) : false;
}

void DefaultRenderComposition::VolumetricLightingAbandonHistoryCandidate() noexcept
{
    auto* feature = FindFeature<VolumetricLightingFeatureAdapter>();
    if (feature != nullptr)
    {
        feature->AbandonHistoryCandidate();
    }
}

void DefaultRenderComposition::VolumetricLightingResetHistory() noexcept
{
    auto* feature = FindFeature<VolumetricLightingFeatureAdapter>();
    if (feature != nullptr)
    {
        feature->ResetHistory();
    }
}

void DefaultRenderComposition::VolumetricLightingShutdown() noexcept
{
    auto* feature = FindFeature<VolumetricLightingFeatureAdapter>();
    if (feature != nullptr)
    {
        feature->Shutdown();
    }
}

bool DefaultRenderComposition::VolumetricLightingRequiresHistoryCommit() const noexcept
{
    const auto* feature = FindFeature<VolumetricLightingFeatureAdapter>();
    return feature != nullptr ? feature->RequiresHistoryCommit() : false;
}

bool DefaultRenderComposition::VolumetricLightingNotifyHistorySubmission(
    const RenderViewHistoryIdentity& identity) noexcept
{
    auto* feature = FindFeature<VolumetricLightingFeatureAdapter>();
    return feature != nullptr ? feature->NotifyHistorySubmission(identity) : false;
}

bool DefaultRenderComposition::VolumetricLightingCanCommitHistoryAfterPresent(
    const RenderViewHistoryIdentity& identity) const noexcept
{
    const auto* feature = FindFeature<VolumetricLightingFeatureAdapter>();
    return feature != nullptr ? feature->CanCommitHistoryAfterPresent(identity) : false;
}

bool DefaultRenderComposition::VolumetricLightingCommitHistoryAfterPresent(
    const RenderViewHistoryIdentity& identity) noexcept
{
    auto* feature = FindFeature<VolumetricLightingFeatureAdapter>();
    return feature != nullptr ? feature->CommitHistoryAfterPresent(identity) : false;
}

void DefaultRenderComposition::AmbientOcclusionAbandonQualificationProbe() noexcept
{
    auto* feature = FindFeature<AmbientOcclusionFeatureAdapter>();
    if (feature != nullptr)
    {
        feature->AbandonQualificationProbe();
    }
}

bool DefaultRenderComposition::AmbientOcclusionRequestQualificationProbe() noexcept
{
    auto* feature = FindFeature<AmbientOcclusionFeatureAdapter>();
    return feature != nullptr ? feature->RequestQualificationProbe() : false;
}

bool DefaultRenderComposition::AmbientOcclusionHasPendingQualificationProbe() const noexcept
{
    const auto* feature = FindFeature<AmbientOcclusionFeatureAdapter>();
    return feature != nullptr ? feature->HasPendingQualificationProbe() : false;
}

bool DefaultRenderComposition::AmbientOcclusionCompleteQualificationProbe(
    const RenderSubmissionTracker& tracker,
    RenderAmbientOcclusionExecutionReceipt& receipt) noexcept
{
    auto* feature = FindFeature<AmbientOcclusionFeatureAdapter>();
    return feature != nullptr ? feature->CompleteQualificationProbe(tracker, receipt) : false;
}

bool DefaultRenderComposition::AmbientOcclusionNotifyQualificationProbeSubmission(
    const RenderViewHistoryIdentity& identity,
    const GPUCompletionToken& completion,
    const RenderSubmissionTracker& tracker) noexcept
{
    auto* feature = FindFeature<AmbientOcclusionFeatureAdapter>();
    return feature != nullptr ? feature->NotifyQualificationProbeSubmission(identity, completion, tracker) : false;
}

const RenderAmbientOcclusionExecutionReceipt& DefaultRenderComposition::AmbientOcclusionGetLastExecutionReceipt() const noexcept
{
    const auto* feature = FindFeature<AmbientOcclusionFeatureAdapter>();
    static const RenderAmbientOcclusionExecutionReceipt empty{};
    return feature != nullptr ? feature->GetLastExecutionReceipt() : empty;
}

void DefaultRenderComposition::PostProcessAbandonTemporalHistoryCandidate() noexcept
{
    auto* feature = FindFeature<PostProcessPipelineFeatureAdapter>();
    if (feature != nullptr)
    {
        feature->AbandonTemporalHistoryCandidate();
    }
}

void DefaultRenderComposition::PostProcessSetStack(PostProcessStack* stack) noexcept
{
    auto* feature = FindFeature<PostProcessPipelineFeatureAdapter>();
    if (feature != nullptr)
    {
        feature->SetStack(stack);
    }
}

bool DefaultRenderComposition::PostProcessRequestExposureQualificationProbe() noexcept
{
    auto* feature = FindFeature<PostProcessPipelineFeatureAdapter>();
    return feature != nullptr ? feature->RequestExposureQualificationProbe() : false;
}

bool DefaultRenderComposition::PostProcessRequiresTemporalHistoryCommit() const noexcept
{
    const auto* feature = FindFeature<PostProcessPipelineFeatureAdapter>();
    return feature != nullptr ? feature->RequiresTemporalHistoryCommit() : false;
}

bool DefaultRenderComposition::PostProcessCanCommitTemporalHistoryAfterPresent(
    const RenderViewHistoryIdentity& identity) noexcept
{
    auto* feature = FindFeature<PostProcessPipelineFeatureAdapter>();
    return feature != nullptr ? feature->CanCommitTemporalHistoryAfterPresent(identity) : false;
}

bool DefaultRenderComposition::PostProcessCommitTemporalHistoryAfterPresent(
    const RenderViewHistoryIdentity& identity) noexcept
{
    auto* feature = FindFeature<PostProcessPipelineFeatureAdapter>();
    return feature != nullptr ? feature->CommitTemporalHistoryAfterPresent(identity) : false;
}

bool DefaultRenderComposition::PostProcessCompleteExposureQualificationProbe(
    const RenderViewHistoryIdentity& identity,
    RenderPostProcessExecutionReceipt& receipt) noexcept
{
    auto* feature = FindFeature<PostProcessPipelineFeatureAdapter>();
    return feature != nullptr ? feature->CompleteExposureQualificationProbe(identity, receipt) : false;
}

const RenderPostProcessExecutionReceipt& DefaultRenderComposition::PostProcessGetLastExecutionReceipt() const noexcept
{
    const auto* feature = FindFeature<PostProcessPipelineFeatureAdapter>();
    static const RenderPostProcessExecutionReceipt empty{};
    return feature != nullptr ? feature->GetLastExecutionReceipt() : empty;
}

const RenderToonOutlineExecutionReceipt& DefaultRenderComposition::PostProcessGetLastToonOutlineExecutionReceipt() const noexcept
{
    const auto* feature = FindFeature<PostProcessPipelineFeatureAdapter>();
    static const RenderToonOutlineExecutionReceipt empty{};
    return feature != nullptr ? feature->GetLastToonOutlineExecutionReceipt() : empty;
}

const PostProcessStackExecuteStats& DefaultRenderComposition::PostProcessGetLastPlanStats() const noexcept
{
    const auto* feature = FindFeature<PostProcessPipelineFeatureAdapter>();
    static const PostProcessStackExecuteStats empty{};
    return feature != nullptr ? feature->GetLastPlanStats() : empty;
}

void DefaultRenderComposition::ReflectionAbandonSSRQualificationProbe() noexcept
{
    auto* feature = FindFeature<ReflectionFeatureAdapter>();
    if (feature != nullptr)
    {
        feature->AbandonSSRQualificationProbe();
    }
}

bool DefaultRenderComposition::ReflectionArmSSRQualificationProbe() noexcept
{
    auto* feature = FindFeature<ReflectionFeatureAdapter>();
    return feature != nullptr ? feature->ArmSSRQualificationProbe() : false;
}

bool DefaultRenderComposition::ReflectionHasPendingSSRQualificationProbe() const noexcept
{
    const auto* feature = FindFeature<ReflectionFeatureAdapter>();
    return feature != nullptr ? feature->HasPendingSSRQualificationProbe() : false;
}

bool DefaultRenderComposition::ReflectionHasFinalizedSSRComputeStats() const noexcept
{
    const auto* feature = FindFeature<ReflectionFeatureAdapter>();
    return feature != nullptr ? feature->HasFinalizedSSRComputeStats() : false;
}

std::optional<SSRQualificationProbeIdentity> DefaultRenderComposition::ReflectionGetPendingSSRQualificationProbeIdentity() const noexcept
{
    const auto* feature = FindFeature<ReflectionFeatureAdapter>();
    return feature != nullptr ? feature->GetPendingSSRQualificationProbeIdentity() : std::nullopt;
}

bool DefaultRenderComposition::ReflectionNotifySSRQualificationProbeSubmission(
    const SSRQualificationProbeIdentity& identity,
    const GPUCompletionToken& completion,
    const RenderSubmissionTracker& tracker) noexcept
{
    auto* feature = FindFeature<ReflectionFeatureAdapter>();
    return feature != nullptr ? feature->NotifySSRQualificationProbeSubmission(identity, completion, tracker) : false;
}

bool DefaultRenderComposition::ReflectionMarkSSRQualificationProbePresented(
    const SSRQualificationProbeIdentity& identity) noexcept
{
    auto* feature = FindFeature<ReflectionFeatureAdapter>();
    return feature != nullptr ? feature->MarkSSRQualificationProbePresented(identity) : false;
}

bool DefaultRenderComposition::ReflectionPollSSRQualificationProbe(
    const RenderSubmissionTracker& tracker,
    SSRQualificationProbeStats& stats) noexcept
{
    auto* feature = FindFeature<ReflectionFeatureAdapter>();
    return feature != nullptr ? feature->PollSSRQualificationProbe(tracker, stats) : false;
}

const SSRComputeStats& DefaultRenderComposition::ReflectionGetFinalizedSSRComputeStats() const noexcept
{
    const auto* feature = FindFeature<ReflectionFeatureAdapter>();
    static const SSRComputeStats empty{};
    return feature != nullptr ? feature->GetFinalizedSSRComputeStats() : empty;
}
bool RenderHistoryParticipants::MatchesIndirectWork(const RenderExecutionReceipt& receipt) const noexcept
{
    const auto find = [&receipt](RenderFeatureId id)
    {
        return std::find_if(receipt.features.begin(), receipt.features.end(),
            [id](const auto& feature) { return feature.featureId == id; });
    };
    const auto matches = [](const RenderFeatureExecutionReceipt& feature,
                            RenderFeaturePhase phase, bool physical)
    {
        return feature.phase == phase && feature.featureSchemaVersion == 1 &&
               feature.requirement == RenderFeatureRequirement::Required &&
               feature.selected && !feature.fallbackUsed && feature.diagnostic.empty() &&
               feature.readiness.executed && feature.readiness.IsReadyToExecute() &&
               feature.executedGraphPassCount == feature.graphPassCount &&
               feature.contractCompletedWithoutGraphWork == !physical &&
               (feature.graphPassCount != 0) == physical;
    };
    const auto gi = find(BuiltinRenderFeatureIds::DiffuseGI);
    if (gi == receipt.features.end())
        return !diffuseGI && !coat; // A standalone reflection or legacy receipt.
    if (!matches(*gi, RenderFeaturePhase::Lighting, diffuseGI))
        return false;
    if (!coat)
        return true;
    const auto reflection = find(BuiltinRenderFeatureIds::ReflectionResolve);
    return diffuseGI && reflection != receipt.features.end() &&
           matches(*reflection, RenderFeaturePhase::Reflection, true);
}

RenderHistoryParticipants DefaultRenderComposition::GetHistoryParticipants(
    bool rayTracedReflectionRequired) const
{
    return {
        .postProcess = HasPostProcessPipeline() && PostProcessRequiresTemporalHistoryCommit(),
        .ambientOcclusion = HasAmbientOcclusion() && AmbientOcclusionRequiresHistoryCommit(),
        .volumetricLighting = HasVolumetricLighting() && VolumetricLightingRequiresHistoryCommit(),
        .rayTracedReflection = rayTracedReflectionRequired,
        .diffuseGI = m_diffuseGIHistory->RequiresCommit(),
        .coat = m_coat && m_coat->RequiresCommit()};
}

bool DefaultRenderComposition::CanCommitPresentedHistory(
    const RenderHistoryParticipants& required,
    const RenderViewHistoryIdentity& identity)
{
    const auto* reflection = FindPass<RayTracedReflectionPass>();
    const bool postProcessReady = !required.postProcess ||
        (HasPostProcessPipeline() && PostProcessCanCommitTemporalHistoryAfterPresent(identity));
    const bool ambientOcclusionReady = !required.ambientOcclusion ||
        (HasAmbientOcclusion() && AmbientOcclusionCanCommitHistoryAfterPresent(identity));
    const bool volumetricLightingReady = !required.volumetricLighting ||
        (HasVolumetricLighting() && VolumetricLightingCanCommitHistoryAfterPresent(identity));
    const bool rayTracedReflectionReady = !required.rayTracedReflection ||
        (reflection && reflection->RequiresHistoryCommit() &&
         reflection->CanCommitHistoryAfterPresent(identity));
    const bool diffuseGIReady = !required.diffuseGI ||
        (m_diffuseGIHistory->RequiresCommit() && m_diffuseGIHistory->CanCommit(identity));
    const bool coatReady = !required.coat ||
        (m_coat && m_coat->RequiresCommit() && m_coat->CanCommit(identity));
    return postProcessReady && ambientOcclusionReady &&
           volumetricLightingReady && rayTracedReflectionReady &&
           diffuseGIReady && coatReady;
}

bool DefaultRenderComposition::ProjectPresentedHistory(
    const RenderHistoryParticipants& required,
    const RenderViewHistoryIdentity& identity,
    RenderExecutionReceipt& receipt)
{
    // Every nonempty presentation plan produces exposure history. Older
    // receipts with neither a plan nor a participant remain valid.
    auto post = receipt.postProcess;
    if (required.postProcess)
    {
        const auto* feature = FindFeature<PostProcessPipelineFeatureAdapter>();
        if (!feature || !feature->ProjectTemporalHistoryAfterPresent(identity, post))
            return false;
    }
    else if (!post.IsEmpty())
    {
        return false;
    }

    const auto& pending = receipt.ambientOcclusion;
    const auto& owner = AmbientOcclusionGetLastExecutionReceipt();
    if (required.ambientOcclusion != pending.executed ||
        pending.executed != owner.executed ||
        pending.requested != owner.requested ||
        pending.planContentHash != owner.planContentHash ||
        pending.settingsHash != owner.settingsHash ||
        pending.aoFieldContentHash != owner.aoFieldContentHash ||
        pending.velocityFieldIdentity != owner.velocityFieldIdentity ||
        pending.historyCommitted || pending.historyAbandoned ||
        !pending.IsStructurallyValid())
    {
        return false;
    }
    if (required.ambientOcclusion)
    {
        const auto* feature = FindFeature<AmbientOcclusionFeatureAdapter>();
        if (!feature || !feature->RequiresHistoryCommit() ||
            !feature->CanCommitHistoryAfterPresent(identity) ||
            !owner.historyCandidateProduced || owner.historyCommitted || owner.historyAbandoned)
        {
            return false;
        }
        // GTAO only updates historyCommitted. Its plan hash excludes that
        // bit, and lighting evidence belongs to the consuming pass.
        auto projected = owner;
        projected.lightingConsumerExecuted = pending.lightingConsumerExecuted;
        projected.lightingAOFieldContentHash = pending.lightingAOFieldContentHash;
        projected.historyCommitted = true;
        receipt.ambientOcclusion = std::move(projected);
    }
    receipt.postProcess = post;
    return true;
}

void DefaultRenderComposition::CommitPresentedHistory(
    RenderHistoryParticipants& pending, const RenderViewHistoryIdentity& identity)
{
    if (pending.postProcess)
    {
        pending.postProcess = !PostProcessCommitTemporalHistoryAfterPresent(identity);
        if (pending.postProcess)
            return;
    }
    if (pending.ambientOcclusion)
    {
        pending.ambientOcclusion = !AmbientOcclusionCommitHistoryAfterPresent(identity);
        if (pending.ambientOcclusion)
            return;
    }
    if (pending.volumetricLighting)
    {
        pending.volumetricLighting = !VolumetricLightingCommitHistoryAfterPresent(identity);
        if (pending.volumetricLighting)
            return;
    }
    if (pending.rayTracedReflection)
    {
        auto* reflection = FindPass<RayTracedReflectionPass>();
        pending.rayTracedReflection =
            !reflection || !reflection->CommitHistoryAfterPresent(identity);
        if (pending.rayTracedReflection)
            return;
    }
    // The indirect owners notify their observers on commit. All owners have
    // passed preflight, and no earlier failure may publish either observation.
    if (pending.diffuseGI)
    {
        pending.diffuseGI = !m_diffuseGIHistory->Commit(identity);
        if (pending.diffuseGI)
            return;
    }
    if (pending.coat)
        pending.coat = !m_coat || !m_coat->Commit(identity);
}

void DefaultRenderComposition::AbandonPresentedHistory(
    const RenderHistoryParticipants& pending, const RenderViewHistoryIdentity* identity)
{
    if (pending.postProcess && HasPostProcessPipeline())
    {
        PostProcessAbandonTemporalHistoryCandidate();
    }
    if (pending.ambientOcclusion && HasAmbientOcclusion())
    {
        AmbientOcclusionAbandonHistoryCandidate();
    }
    if (pending.volumetricLighting && HasVolumetricLighting())
    {
        VolumetricLightingAbandonHistoryCandidate();
    }
    if (pending.rayTracedReflection && identity)
    {
        if (auto* reflection = FindPass<RayTracedReflectionPass>())
        {
            reflection->AbandonSubmittedHistory(*identity);
        }
    }
    if (pending.diffuseGI)
        m_diffuseGIHistory->Abandon();
    if (pending.coat && m_coat)
        m_coat->Abandon();
}

void DefaultRenderComposition::AbandonIndirectHistoryCandidates() noexcept
{
    m_diffuseGIHistory->Abandon();
    if (m_coat)
        m_coat->Abandon();
}

bool DefaultRenderComposition::NotifyLightingHistorySubmission(
    const RenderViewHistoryIdentity* identity)
{
    // Track every resource submitted to the GPU even if another owner
    // rejects semantic history for this view.
    bool accepted = true;
    if (HasAmbientOcclusion() && AmbientOcclusionRequiresHistoryCommit() &&
        (!identity || !AmbientOcclusionNotifyHistorySubmission(*identity)))
    {
        RVX_RENDER_ERROR(
            "SceneRenderer: ambient-occlusion history did not bind the exact submitted view");
        accepted = false;
    }
    if (HasVolumetricLighting() &&
        (identity ? !VolumetricLightingNotifyHistorySubmission(*identity)
                  : VolumetricLightingRequiresHistoryCommit()))
    {
        RVX_RENDER_ERROR(
            "SceneRenderer: volumetric-lighting history did not bind the exact submitted view");
        accepted = false;
    }
    return accepted;
}

bool DefaultRenderComposition::NotifyRayTracingPassSubmission(
    const RenderPassRecordIdentity& recordIdentity, const GPUCompletionToken& completion,
    const RenderViewHistoryIdentity* historyIdentity, bool hasHybridPlan,
    bool hybridReflectionRecorded, bool& submissionAccepted)
{
    if (auto* shadow = FindPass<RayTracedShadowPass>())
    {
        shadow->NotifySubmission(recordIdentity, completion);
    }

    bool historyAccepted = !hasHybridPlan;
    if (auto* reflection = FindPass<RayTracedReflectionPass>())
    {
        if (hybridReflectionRecorded)
        {
            historyAccepted = historyIdentity &&
                reflection->NotifySubmission(recordIdentity, *historyIdentity, completion);
            if (!historyAccepted)
            {
                RVX_RENDER_ERROR(
                    "SceneRenderer: ray-traced reflection history did not bind the exact submitted view");
                submissionAccepted = false;
            }
        }
        else
        {
            reflection->NotifySubmission(recordIdentity, completion);
        }
    }
    return historyAccepted;
}

} // namespace RVX
