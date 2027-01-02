/**
 * @file RenderQualityLabSample.cpp
 * @brief Deterministic cooked-only composition scene for graphics qualification.
 */

#include "Scenes/RenderQualityLabSample.h"

#include "Core/MathTypes.h"
#include "RenderContracts/RenderFrameTypes.h"
#include "Samples/SampleContext.h"
#include "Samples/SampleRenderQualityDiagnostics.h"
#include "Samples/SampleRenderPathPolicy.h"
#include "Scene/ECS/RenderFragments.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <string>
#include <utility>

namespace RVX
{
    namespace
    {
        constexpr const char* RenderQualityLabPrimaryAssetId =
            "post-processing-interior-v1";
        constexpr const char* RenderQualityLabEnvironmentAssetId =
            "pbr-reference-environment-cooked-v1";
        constexpr const char* RenderQualityLabTransparentAssetId =
            "transparent-materials-v1";
        constexpr const char* RenderQualityLabReceiverAssetId = "water-surface-reference-fixture-v1";
        constexpr const char* RenderQualityLabGroundAssetId = "particle-vfx-ground-caster-v1";

        const AssessmentCapability ToneMappingCapability{
            AssessmentCode("RENDER.CAPABILITY.POST_PROCESS_TONE_MAPPING"),
            "The lab presents the renderer-owned HDR-to-display tone-mapping stage.",
            true,
            "The lab requires a presentation-aligned tone-mapping receipt."};
        const AssessmentCapability TemporalAACapability{
            AssessmentCode("RENDER.CAPABILITY.TEMPORAL_AA"),
            "The lab presents a renderer-owned temporal resolve with committed history.",
            true,
            "The lab requires a presentation-aligned temporal resolve receipt."};
        const AssessmentCapability DirectionalShadowCapability{
            AssessmentCode("RENDER.CAPABILITY.DIRECTIONAL_CSM"),
            "The lab presents directional cascaded shadows on the composed scene.",
            true,
            "The lab requires completed directional shadow output and sampling."};
        const AssessmentCapability TranslucencyCapability{
            AssessmentCode("RENDER.CAPABILITY.SORTED_TRANSLUCENCY"),
            "The lab presents cooked transparent material packets through the sorted translucency path.",
            true,
            "The lab requires an ordered, snapshot-backed translucent receipt."};

        const SampleInfo RenderQualityLabInfo = []
        {
            SampleInfo info;
            info.id = "render-quality-lab";
            info.displayName = "Render Quality Lab";
            info.description = "Composes cooked PBR, transparent materials, shadows, and temporal post processing for "
                               "graphics qualification.";
            info.defaultAssetId = RenderQualityLabPrimaryAssetId;
            info.assetPolicy = SampleAssetPolicy::Fixed;
            info.defaultEnvironmentId = RenderQualityLabEnvironmentAssetId;
            info.environmentPolicy = SampleEnvironmentPolicy::Required;
            info.supportsRenderPathSelection = true;
            info.defaultRenderPath = SampleRenderPath::Auto;
            info.additionalDefaultAssetIds = {RenderQualityLabTransparentAssetId, RenderQualityLabReceiverAssetId,
                                              RenderQualityLabGroundAssetId};
            info.requiredCookedAssetIds = {RenderQualityLabPrimaryAssetId, RenderQualityLabEnvironmentAssetId,
                                           RenderQualityLabTransparentAssetId, RenderQualityLabReceiverAssetId,
                                           RenderQualityLabGroundAssetId};
            info.domain = SampleDomain::Qualification;
            info.intent = SampleIntent::Regression;
            info.visualContractId = "render-quality-lab-v4";
            info.deterministicQualification = true;
            return info;
        }();

        void PublishCapability(SampleAssessmentChannel& assessment,
                               const AssessmentCapability& capability,
                               const char* reason,
                               bool& published)
        {
            if (published)
            {
                return;
            }
            AssessmentCapabilityObservation observation;
            observation.capability = capability;
            observation.checkpoint = AssessmentCheckpoints::ScenarioStable;
            observation.value = DiagnosticValue<bool>::Available(true);
            observation.reason = reason;
            if (assessment.MarkCapabilityObservation(std::move(observation)))
            {
                published = true;
            }
        }

        [[nodiscard]] Quat MakeLookRotation(const Vec3& direction,
                                             const Vec3& up)
        {
            const Vec3 forward = length(direction) < 0.001f
                                     ? Vec3(0.0f, -1.0f, 0.0f)
                                     : normalize(direction);
            Vec3 right = cross(up, forward);
            right = length(right) < 0.001f ? Vec3(1.0f, 0.0f, 0.0f)
                                            : normalize(right);
            const Vec3 correctedUp = cross(forward, right);

            Mat4 rotation(1.0f);
            rotation[0] = Vec4(right, 0.0f);
            rotation[1] = Vec4(correctedUp, 0.0f);
            rotation[2] = Vec4(-forward, 0.0f);
            return Mat4ToQuat(rotation);
        }

        [[nodiscard]] SceneECS::Light MakeDirectionalLight()
        {
            return {
                .type = SceneECS::LightType::Directional,
                .color = Vec3(1.0f, 0.94f, 0.84f),
                // The generated HDR fixture is authored around unit radiance.
                // Keep direct-light screen exposure equivalent to the former
                // 12000 lux / EV100 8.5 pairing while bringing the environment
                // into a useful qualification range: both values move by six
                // stops, so the directional contribution is unchanged.
                .intensity = 187.5f,
                .intensityUnit = SceneECS::LightIntensityUnit::Lux,
                .shadowBias = 0.0008f,
                .castsShadows = true,
            };
        }

        [[nodiscard]] std::string DescribeModelFailure(
            const ResourceSceneAdapters::EcsSceneAssetLoadStatus& status)
        {
            if (!status.diagnostic.empty())
            {
                return status.diagnostic;
            }
            if (!status.request.error.message.empty())
            {
                return status.request.error.message;
            }
            return "RenderQualityLab model request reached a terminal state";
        }

        [[nodiscard]] std::string DescribeEnvironmentFailure(
            const ResourceSceneAdapters::EcsEnvironmentLoadStatus& status)
        {
            if (!status.diagnostic.empty())
            {
                return status.diagnostic;
            }
            if (!status.request.error.message.empty())
            {
                return status.request.error.message;
            }
            return "RenderQualityLab environment request reached a terminal state";
        }
    } // namespace

    const SampleInfo& RenderQualityLabSample::GetInfo() const noexcept
    {
        return RenderQualityLabInfo;
    }

    SampleAssessmentContract RenderQualityLabSample::GetAssessmentContract() const
    {
        SampleAssessmentContract contract = MakeDefaultSampleAssessmentContract();
        contract.code = AssessmentCode("SAMPLE.RENDER_QUALITY_LAB");
        contract.revision = "1";
        contract.capabilities = {ToneMappingCapability, TemporalAACapability, DirectionalShadowCapability,
                                 TranslucencyCapability};
        return contract;
    }

    bool RenderQualityLabSample::Setup(SampleContext& context,
                                       std::string& outError)
    {
        m_models.clear();
        m_environment = {};
        m_failure.clear();
        m_environmentRequested = false;
        m_modelsPlaced = false;
        m_epochStarted = false;
        m_directionalLightCreated = false;
        m_toneMappingObserved = false;
        m_temporalAAObserved = false;
        m_shadowObserved = false;
        m_translucencyObserved = false;
        m_toneMappingCapabilityPublished = false;
        m_temporalAACapabilityPublished = false;
        m_shadowCapabilityPublished = false;
        m_translucencyCapabilityPublished = false;
        m_renderPath = context.options.renderPath;

        if (!ApplySampleRenderPathPolicy(
                m_renderPath, context.renderSettings.gpuCulling, outError))
        {
            return false;
        }
        if (context.options.deterministicSeed == 0u ||
            context.options.fixedTimeNumerator != 1u ||
            context.options.fixedTimeDenominator != 60u ||
            context.options.pipelineRecipe == SamplePipelineRecipe::Minimal ||
            context.options.pipelineRecipe == SamplePipelineRecipe::Headless)
        {
            outError =
                "render-quality-lab requires a deterministic 1/60 raster recipe";
            return false;
        }

        const std::vector<std::string> expectedModelIds = {
            RenderQualityLabPrimaryAssetId, RenderQualityLabTransparentAssetId, RenderQualityLabReceiverAssetId,
            RenderQualityLabGroundAssetId};
        if (context.options.modelAssetIds != expectedModelIds ||
            context.options.environmentAssetId != RenderQualityLabEnvironmentAssetId)
        {
            outError = "render-quality-lab requires its fixed cooked model and environment asset set";
            return false;
        }

        const float32 aspect = static_cast<float32>(context.options.width) /
            static_cast<float32>(std::max(context.options.height, 1u));
        if (!context.cameras.SetPerspective(
                context.camera, radians(44.0f), aspect, 0.05f, 160.0f) ||
            !context.cameras.SetPose(
                context.camera, {.position = Vec3(0.0f, 4.0f, 12.5f)}) ||
            !context.cameras.LookAt(context.camera,
                                    Vec3(0.0f, 1.0f, -1.0f)))
        {
            outError = "Failed to configure the RenderQualityLab camera";
            return false;
        }

        SampleEnvironmentLoadOptions environmentOptions;
        environmentOptions.quality = context.options.quality;
        environmentOptions.smoke = context.options.smoke;
        environmentOptions.exposure = 1.0f;
        if (!context.environments.RequestByAssetId(
                context.options.environmentAssetId,
                environmentOptions,
                m_environment,
                outError))
        {
            return false;
        }
        m_environmentRequested = true;

        SceneECS::RuntimeEntityDesc lightDesc;
        lightDesc.localTransform.rotation = MakeLookRotation(
            normalize(Vec3(-0.32f, -0.78f, -0.48f)),
            Vec3(0.0f, 1.0f, 0.0f));
        if (!context.sceneLifetime.CreateAndAdoptWithFragments(
                lightDesc, MakeDirectionalLight(), SceneECS::Visibility{})
                 .IsValid())
        {
            outError =
                "Failed to create the RenderQualityLab directional light";
            return false;
        }
        m_directionalLightCreated = true;

        context.renderSettings.shadows.enabled = true;
        context.renderSettings.shadows.atlasResolution =
            context.options.quality == "low" ? 1024u : 2048u;
        context.renderSettings.shadows.cascadeCount =
            context.options.quality == "low" ? 1u : 3u;
        context.renderSettings.shadows.maxDistance = 70.0f;
        context.renderSettings.shadows.shadowBias = 0.0008f;
        context.renderSettings.shadows.normalBias = 0.02f;
        context.renderSettings.shadows.filterRadiusTexels = 1.0f;

        auto& postProcess = context.renderSettings.postProcess;
        postProcess.enabled = true;
        postProcess.enableVelocityOutput = true;
        postProcess.antiAliasingMode = RenderAntiAliasingMode::TAA;
        postProcess.enableBloom = true;
        postProcess.enableColorGrading = true;
        postProcess.enableSSR = true;
        postProcess.toneMappingOperator = RenderToneMappingOperator::ACES;
        postProcess.exposureSettings.mode = RenderExposureMode::ManualEV100;
        postProcess.exposureSettings.manualEV100 = 2.5f;
        postProcess.exposureSettings.exposureCompensationEV = 0.0f;
        postProcess.bloomThreshold = 0.75f;
        postProcess.bloomIntensity = 0.28f;
        postProcess.bloomRadius = 0.55f;
        postProcess.colorGradingContrast = 1.04f;
        postProcess.colorGradingSaturation = 1.03f;

        m_models.reserve(context.options.modelAssetIds.size());
        for (const std::string& assetId : context.options.modelAssetIds)
        {
            LoadedSampleModel model;
            if (!context.models.RequestByAssetId(assetId, model, outError))
            {
                for (LoadedSampleModel& requested : m_models)
                {
                    static_cast<void>(context.models.Cancel(requested));
                }
                outError = "RenderQualityLab failed to queue model '" +
                           assetId + "': " + outError;
                return false;
            }
            m_models.push_back(std::move(model));
        }

        return true;
    }

    bool RenderQualityLabSample::PlaceModels(SampleContext& context,
                                             std::string& outError)
    {
        std::vector<Vec3> slots;
        if (!BuildDeterministicModelSlots(m_models.size(), slots))
        {
            outError = "RenderQualityLab model slot plan is invalid";
            return false;
        }

        constexpr std::array<float32, 4> TargetExtents{
            9.0f, // interior backdrop
            3.0f, // transparent material gallery
            3.2f, // shadow receiver
            3.2f  // ground and caster
        };
        for (size_t index = 0; index < m_models.size(); ++index)
        {
            LoadedSampleModel& model = m_models[index];
            if (!model.IsCPUReady())
            {
                outError = "RenderQualityLab model is not CPU-ready";
                return false;
            }
            const SceneECS::SceneEntityRef root = model.GetRootEntityRef();
            if (!root.IsValid() ||
                root.sceneRuntimeId != context.scene.GetSceneRuntimeId() ||
                !context.scene.GetEntityRef(root.entity).IsValid())
            {
                outError = "RenderQualityLab model root handle is stale";
                return false;
            }

            const SceneECS::LocalTransform* const localTransform =
                context.scene.GetRegistry().TryGet<SceneECS::LocalTransform>(
                    root.entity);
            AABB bounds;
            if (localTransform == nullptr ||
                !TryComputeSampleModelRenderableWorldBounds(
                    model, context.scene, bounds))
            {
                outError = "RenderQualityLab model has invalid bounds";
                return false;
            }
            const Vec3 size = bounds.GetSize();
            const float32 maximumDimension =
                std::max({size.x, size.y, size.z});
            if (!std::isfinite(maximumDimension) || maximumDimension <= 0.00001f)
            {
                outError = "RenderQualityLab model has degenerate bounds";
                return false;
            }

            const float32 scale = TargetExtents[index] / maximumDimension;
            SceneECS::LocalTransform placed = *localTransform;
            placed.scale = Vec3(scale);
            placed.translation = Vec3(
                slots[index].x - bounds.GetCenter().x * scale,
                -bounds.GetMin().y * scale,
                slots[index].z - bounds.GetCenter().z * scale);
            if (!context.scene.SetLocalTransform(root.entity, placed))
            {
                outError = "RenderQualityLab could not author a model transform";
                return false;
            }
        }
        m_modelsPlaced = true;
        return true;
    }

    bool RenderQualityLabSample::BeginDeterministicEpoch(
        SampleContext& context,
        std::string& outError)
    {
        if (context.options.fixedTimeNumerator != 1u ||
            context.options.fixedTimeDenominator != 60u ||
            context.options.deterministicSeed == 0u)
        {
            outError = "render-quality-lab requires the manifest's fixed 1/60 epoch";
            return false;
        }
        m_epochStarted = true;
        return true;
    }

    void RenderQualityLabSample::Update(SampleContext& context,
                                        float deltaTime)
    {
        static_cast<void>(deltaTime);
        if (!m_failure.empty())
        {
            return;
        }

        bool allModelsCPUReady = !m_models.empty();
        for (LoadedSampleModel& model : m_models)
        {
            const ResourceSceneAdapters::EcsSceneAssetLoadStatus status =
                context.models.UpdateReadiness(model);
            if (status.IsTerminal() && !model.IsCPUReady())
            {
                m_failure = DescribeModelFailure(status);
                return;
            }
            allModelsCPUReady &= model.IsCPUReady();
        }

        const ResourceSceneAdapters::EcsEnvironmentLoadStatus environmentStatus =
            context.environments.UpdateReadiness(m_environment);
        if (environmentStatus.IsTerminal() && !m_environment.IsValid())
        {
            m_failure = DescribeEnvironmentFailure(environmentStatus);
            return;
        }

        if (!m_modelsPlaced && allModelsCPUReady)
        {
            std::string error;
            if (!PlaceModels(context, error))
            {
                m_failure = error.empty() ? "RenderQualityLab model placement failed"
                                          : std::move(error);
                return;
            }
        }
    }

    void RenderQualityLabSample::OnInput(SampleContext& context)
    {
        static_cast<void>(context);
    }

    void RenderQualityLabSample::AppendReport(
        SampleFeatureReporter& reporter) const
    {
        const bool stable = m_modelsPlaced && m_toneMappingObserved && m_temporalAAObserved && m_shadowObserved &&
            m_translucencyObserved;
        reporter.SetScenarioContractRevision(1);
        reporter.SetScenarioPhase(stable ? "stable"
                                         : m_failure.empty() ? "pending"
                                                             : "failed");
        reporter.Enable("RenderQualityLabComposition");
        reporter.Enable("CookedOnlyRenderQualityLabAssets");
        reporter.Enable("FiveAssetQualificationSet");
        reporter.Enable("Fixed60HzQualificationEpoch");
        // These are scenario declarations, not execution evidence.  The host
        // qualification producer publishes the corresponding completion-owned
        // artifacts separately and must not infer success from these flags.
        reporter.Enable("Warmup60FramesAnd300SamplePolicyDeclared");
        reporter.Enable("SevenSemanticAttachmentPolicyDeclared");
        reporter.Enable("ForwardPlusDeferredComparisonPolicyDeclared");
        AppendSampleRenderPathPolicyReport(m_renderPath, reporter);
        reporter.ResourceDiagnostic("RenderQualityLab composes the cooked interior, transparent material, receiver, "
                                    "and PBR environment identities; source import and runtime cooking are forbidden.");
        if (m_environmentRequested && m_environment.IsValid())
        {
            reporter.Enable("CookedPbrEnvironmentResident");
        }
        if (m_modelsPlaced)
        {
            reporter.Enable("DeterministicModelSlotsPlaced");
        }
        if (m_toneMappingObserved)
        {
            reporter.Enable("ToneMappingExecutionObserved");
        }
        if (m_temporalAAObserved)
        {
            reporter.Enable("TemporalAAExecutionObserved");
        }
        if (m_shadowObserved)
        {
            reporter.Enable("DirectionalShadowExecutionObserved");
        }
        if (m_translucencyObserved)
        {
            reporter.Enable("SortedTranslucencyExecutionObserved");
        }
    }

    void RenderQualityLabSample::ObserveDiagnostics(
        const SampleRenderDiagnostics& diagnostics,
        SampleAssessmentChannel& assessment)
    {
        if (!IsSampleRenderQualityFrameAvailable(diagnostics))
        {
            return;
        }

        const bool completeSameFrameComposition =
            HasSampleRenderQualityCompositionExecution(diagnostics);
        if (completeSameFrameComposition)
        {
            m_toneMappingObserved = true;
            m_temporalAAObserved = true;
            m_shadowObserved = true;
            m_translucencyObserved = true;
        }

        if (m_toneMappingObserved)
        {
            PublishCapability(
                assessment,
                ToneMappingCapability,
                "The presented RenderQualityLab frame completed the renderer-owned tone-mapping contract.",
                m_toneMappingCapabilityPublished);
        }
        if (m_temporalAAObserved)
        {
            PublishCapability(
                assessment,
                TemporalAACapability,
                "The presented RenderQualityLab frame completed temporal resolve and committed its history.",
                m_temporalAACapabilityPublished);
        }
        if (m_shadowObserved)
        {
            PublishCapability(
                assessment,
                DirectionalShadowCapability,
                "The presented RenderQualityLab frame resolved and sampled all requested directional shadow cascades.",
                m_shadowCapabilityPublished);
        }
        if (m_translucencyObserved)
        {
            PublishCapability(
                assessment,
                TranslucencyCapability,
                "The presented RenderQualityLab frame executed ordered cooked translucent material packets without fallback.",
                m_translucencyCapabilityPublished);
        }
    }

    bool RenderQualityLabSample::HasRequiredPresentation(
        const SampleRenderDiagnostics& diagnostics) const noexcept
    {
        return HasSampleRenderQualityPresentedScene(
                   diagnostics,
                   static_cast<uint32>(m_models.size())) &&
               IsSampleRenderPathExecutionQualified(m_renderPath, diagnostics);
    }

    SampleReadiness RenderQualityLabSample::GetReadiness(
        const SampleRenderDiagnostics& diagnostics) const
    {
        if (!m_failure.empty())
        {
            return SampleReadiness::Failed(m_failure);
        }
        if (!m_environmentRequested || !m_environment.IsValid())
        {
            return SampleReadiness::Pending(
                "render-quality-lab is waiting for its cooked PBR environment");
        }
        if (!m_modelsPlaced)
        {
            return SampleReadiness::Pending(
                "render-quality-lab is waiting for deterministic model placement");
        }
        for (const LoadedSampleModel& model : m_models)
        {
            if (!model.IsFullyResident())
            {
                return SampleReadiness::Pending(
                    "render-quality-lab is waiting for all cooked models to become resident");
            }
        }
        if (!m_epochStarted)
        {
            return SampleReadiness::Ready();
        }
        if (!HasRequiredPresentation(diagnostics))
        {
            return SampleReadiness::Pending(
                "render-quality-lab is waiting for a presented composed render frame");
        }
        if (!m_toneMappingObserved || !m_temporalAAObserved || !m_shadowObserved || !m_translucencyObserved)
        {
            return SampleReadiness::Pending(
                "render-quality-lab is waiting for all required composed feature receipts");
        }
        return SampleReadiness::Ready();
    }

    bool RenderQualityLabSample::ValidateResult(
        const SampleRenderDiagnostics& diagnostics,
        std::string& outError) const
    {
        const SampleReadiness readiness = GetReadiness(diagnostics);
        outError = readiness.reason;
        return readiness.IsReady();
    }

    bool RenderQualityLabSample::BuildDeterministicModelSlots(
        const std::size_t modelCount,
        std::vector<Vec3>& outSlots) noexcept
    {
        constexpr std::size_t MaximumSlots = 4u;
        if (modelCount == 0u || modelCount > MaximumSlots)
        {
            outSlots.clear();
            return false;
        }

        // Roles remain fixed by the sample's cooked-asset contract. The
        // interior owns the background volume, the material gallery stays
        // central, and the two receiver fixtures stand on either side.
        const std::array<Vec3, MaximumSlots> roleSlots{
            Vec3(0.0f, 0.0f, -5.0f),
            Vec3(0.0f, 0.0f, -1.0f),
            Vec3(2.7f, 0.0f, -2.3f),
            Vec3(-2.7f, 0.0f, -2.3f)};
        outSlots.assign(roleSlots.begin(), roleSlots.begin() + modelCount);
        return true;
    }

    void RenderQualityLabSample::Shutdown(SampleContext& context)
    {
        for (LoadedSampleModel& model : m_models)
        {
            static_cast<void>(context.models.Cancel(model));
        }
        static_cast<void>(context.environments.Cancel(m_environment));
        m_models.clear();
        m_environment = {};
        m_environmentRequested = false;
        m_modelsPlaced = false;
        m_epochStarted = false;
        m_directionalLightCreated = false;
        m_toneMappingObserved = false;
        m_temporalAAObserved = false;
        m_shadowObserved = false;
        m_translucencyObserved = false;
        m_toneMappingCapabilityPublished = false;
        m_temporalAACapabilityPublished = false;
        m_shadowCapabilityPublished = false;
        m_translucencyCapabilityPublished = false;
        m_renderPath = SampleRenderPath::Auto;
        m_failure.clear();
    }
} // namespace RVX
