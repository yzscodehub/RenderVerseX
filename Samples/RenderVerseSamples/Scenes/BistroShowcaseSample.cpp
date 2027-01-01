#include "Scenes/BistroShowcaseSample.h"

#include "Samples/SampleContext.h"
#include "Samples/SampleRenderPathPolicy.h"
#include "Samples/SampleRenderQualityDiagnostics.h"
#include "Samples/SampleShowcase.h"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <syncstream>

namespace RVX
{
    const SampleInfo& BistroShowcaseSample::GetInfo() const noexcept
    {
        static const SampleInfo info = []
        {
            SampleInfo value{
                "bistro-showcase", "Bistro at Dusk",
                "A Paris corner cafe at sunset, from the terrace to the dining room",
                "bistro-v1", SampleAssetPolicy::Fixed,
                "courtyard-environment-v1", SampleEnvironmentPolicy::Required,
                true, SampleRenderPath::Auto};
            value.requiredCookedAssetIds = {value.defaultAssetId, value.defaultEnvironmentId};
            return value;
        }();
        return info;
    }

    bool BistroShowcaseSample::Setup(SampleContext& context, std::string& outError)
    {
        m_failure.clear();
        m_mixed = {};
        m_mixed.required = context.options.internalMixedWorld;
        const SampleShowcaseDefinition* definition =
            FindSampleShowcaseDefinition(GetInfo().id, outError);
        if (definition == nullptr)
        {
            return false;
        }
        const SampleShowcaseStyle& style = GetSampleShowcaseStyle(
            *definition, context.options.showcaseProfile);
        m_renderPath = context.options.renderPath;
        if (!ApplySampleRenderPathPolicy(m_renderPath, context.renderSettings.gpuCulling, outError))
        {
            return false;
        }

        const SampleInfo& info = GetInfo();
        if (!context.models.RequestByAssetId(info.defaultAssetId, m_bistro, outError))
        {
            return false;
        }
        SampleEnvironmentLoadOptions environment;
        environment.quality = context.options.quality;
        environment.smoke = context.options.smoke;
        if (!context.environments.RequestByAssetId(info.defaultEnvironmentId, environment, m_environment, outError))
        {
            Shutdown(context);
            return false;
        }

        for (const SampleShowcaseLight& light : definition->lights)
        {
            const auto created = CreateSampleShowcaseLight(context, light);
            if (!created.IsValid())
            {
                outError = "Could not create the Bistro lighting rig";
                Shutdown(context);
                return false;
            }
            if (m_mixed.required && definition->lights.size() > 2 && &light == &definition->lights[2])
                m_mixed.lamp = created;
        }
        ApplySampleShowcaseStyle(context, style);
        return true;
    }

    namespace
    {
        uint32 MixedStep(uint32 tick) noexcept
        {
            if (tick <= 107 || tick >= 117)
                return 0;
            return tick <= 112 ? tick - 107 : 117 - tick;
        }

        bool LampEnabled(uint32 tick) noexcept
        {
            return tick < 110 || tick >= 115;
        }

        SceneECS::LocalTransform MixedPose(const SceneECS::LocalTransform& base,
                                           const Vec3& offset, uint32 step)
        {
            auto pose = base;
            pose.translation += offset * (static_cast<float>(step) / 5.0f);
            return pose;
        }

        bool NearPosition(const Vec3& actual, const Vec3& expected) noexcept
        {
            return std::abs(actual.x - expected.x) <= 1.e-6f &&
                   std::abs(actual.y - expected.y) <= 1.e-6f &&
                   std::abs(actual.z - expected.z) <= 1.e-6f;
        }

        bool IsCurrent(const SampleContext& context, SceneECS::SceneEntityRef ref)
        {
            return ref.IsValid() && ref.sceneRuntimeId == context.scene.GetSceneRuntimeId() &&
                   context.scene.GetEntityRef(ref.entity) == ref;
        }
    }

    bool BistroShowcaseSample::BindTarget(SampleContext& context, RigidTarget& target,
                                          const char* name, const Vec3& position, const Vec3& offset,
                                          uint32 mesh, uint32 material)
    {
        const auto& state = m_bistro.status;
        const auto& registry = context.scene.GetRegistry();
        const auto actor = state.FindUniqueEntityByExactSourceName(name);
        if (!actor || !registry.IsAlive(*actor) || !registry.IsEnabled(*actor))
            return false;
        const auto actorMapping = std::find_if(state.entityMappings.begin(), state.entityMappings.end(),
            [&](const auto& map) { return map.entity == *actor; });
        if (actorMapping == state.entityMappings.end() || !actorMapping->sourceNodeIdentity.IsValid() ||
            actorMapping->derivedPrimitiveOrdinal !=
                ResourceSceneAdapters::RVX_INVALID_PREPARED_MODEL_DERIVED_PRIMITIVE_ORDINAL)
            return false;
        target.actor = context.scene.GetEntityRef(*actor);
        const auto* local = registry.TryGet<SceneECS::LocalTransform>(*actor);
        if (!IsCurrent(context, target.actor) || !local || !NearPosition(local->translation, position) ||
            registry.TryGet<SceneECS::Mesh>(*actor))
            return false;
        target.base = *local;
        target.offset = offset;
        target.mesh = mesh;
        target.material = material;

        // Walk real ECS parent links inside this exact adoption. Author node
        // indices are not runtime entity handles. Neither shared mesh is unique.
        const auto child = [&](SceneECS::SceneEntityRef parent, const char* expected,
                               SceneECS::SceneEntityRef& result)
        {
            for (const auto& map : state.entityMappings)
            {
                const auto* link = registry.TryGet<SceneECS::ParentRelation>(map.entity);
                if (!link || link->parent != parent.entity)
                    continue;
                if (result.IsValid() || map.sourceName != expected || !map.sourceNodeIdentity.IsValid() ||
                    map.derivedPrimitiveOrdinal !=
                        ResourceSceneAdapters::RVX_INVALID_PREPARED_MODEL_DERIVED_PRIMITIVE_ORDINAL)
                    return false;
                result = context.scene.GetEntityRef(map.entity);
                if (!IsCurrent(context, result))
                    return false;
            }
            return result.IsValid();
        };
        return child(target.actor, "Merged", target.group) &&
               child(target.group, "subset_0", target.leaf) && CheckTarget(context, target, 0);
    }

    bool BistroShowcaseSample::CheckTarget(const SampleContext& context,
                                           const RigidTarget& target, uint32 step) const
    {
        if (!IsCurrent(context, target.actor) || !IsCurrent(context, target.group) ||
            !IsCurrent(context, target.leaf))
            return false;
        const auto& registry = context.scene.GetRegistry();
        const auto& metadata = m_bistro.status.modelMetadata;
        const auto* groupParent = registry.TryGet<SceneECS::ParentRelation>(target.group.entity);
        const auto* leafParent = registry.TryGet<SceneECS::ParentRelation>(target.leaf.entity);
        const auto* local = registry.TryGet<SceneECS::LocalTransform>(target.actor.entity);
        const auto* mesh = registry.TryGet<SceneECS::Mesh>(target.leaf.entity);
        const auto* slots = registry.TryGet<SceneECS::MaterialSlots>(target.leaf.entity);
        const auto* visibility = registry.TryGet<SceneECS::Visibility>(target.leaf.entity);
        const auto expected = MixedPose(target.base, target.offset, step);
        return groupParent && groupParent->parent == target.actor.entity &&
               leafParent && leafParent->parent == target.group.entity &&
               local && local->translation == expected.translation && local->rotation == target.base.rotation &&
               local->scale == target.base.scale && registry.IsEnabled(target.leaf.entity) &&
               registry.IsFragmentEnabled<SceneECS::Mesh>(target.leaf.entity) &&
               visibility && visibility->visible && visibility->castsShadow &&
               target.mesh < metadata.meshAssetIds.size() && target.material < metadata.materialAssetIds.size() &&
               mesh && mesh->submeshCount == 1 && mesh->meshAssetId.IsValid() &&
               mesh->meshAssetId == metadata.meshAssetIds[target.mesh] &&
               slots && slots->count == 1 && slots->values[0].materialMode == RenderMaterialMode::Opaque &&
               slots->values[0].materialAssetId.IsValid() &&
               slots->values[0].materialAssetId == metadata.materialAssetIds[target.material];
    }

    bool BistroShowcaseSample::CheckLamp(const SampleContext& context, bool enabled) const
    {
        if (!IsCurrent(context, m_mixed.lamp))
            return false;
        const auto& registry = context.scene.GetRegistry();
        const auto* pose = registry.TryGet<SceneECS::LocalTransform>(m_mixed.lamp.entity);
        const auto* light = registry.TryGet<SceneECS::Light>(m_mixed.lamp.entity);
        const auto& base = m_mixed.lampBase;
        return pose && NearPosition(pose->translation, Vec3(-5.97f, 3.0f, 11.55f)) &&
               registry.IsEnabled(m_mixed.lamp.entity) &&
               registry.IsFragmentEnabled<SceneECS::Light>(m_mixed.lamp.entity) && light &&
               light->type == SceneECS::LightType::Spot &&
               light->intensityUnit == SceneECS::LightIntensityUnit::Candela &&
               light->intensity == (enabled ? 62.0f : 0.0f) && light->castsShadows == enabled &&
               light->range == 5.2f && light->color == base.color && light->shadowBias == base.shadowBias &&
               light->innerConeRadians == base.innerConeRadians && light->outerConeRadians == base.outerConeRadians;
    }

    bool BistroShowcaseSample::BeginDeterministicEpoch(SampleContext& context, std::string& outError)
    {
        if (!m_mixed.required)
            return true;
        const auto& state = m_bistro.status;
        const auto& options = context.options;
        const auto& receipt = state.modelMetadata.contentVerificationReceipt;
        if (m_mixed.armed || !m_bistro.IsFullyResident() || !m_environment.IsValid() ||
            !m_bistro.request.IsValid() || !IsCurrent(context, m_bistro.GetRootEntityRef()) ||
            state.sceneRuntimeId != context.scene.GetSceneRuntimeId() ||
            m_bistro.request.sceneRuntimeId != state.sceneRuntimeId ||
            !receipt.IsVerified() || receipt.expected != receipt.observed ||
            receipt.observed.domain != Resource::ResourceContentIdentityDomain::CookedArtifact ||
            receipt.observed.digest != "60701be21f993a3c6846f0d2650653a06c195a484e7a8f48f7d0ed171c5a563c" ||
            !options.showcaseTour || options.fixedTimeNumerator != 1 || options.fixedTimeDenominator != 60 ||
            !IsCurrent(context, m_mixed.lamp))
        {
            outError = "Bistro mixed world requires its registered, fully resident 60 Hz scene";
            return false;
        }

        // RootNode scales by 100 and Level rotates -90 degrees about X.
        // The parents below Level have identity linear transforms, so these
        // offsets move the sign (-.2,0,-.4) m and chair (-.05,0,+.4) m in world space.
        const auto* light = context.scene.GetRegistry().TryGet<SceneECS::Light>(m_mixed.lamp.entity);
        if (!light)
        {
            outError = "Bistro mixed world has no second local spotlight";
            return false;
        }
        m_mixed.lampBase = *light;
        if (!CheckLamp(context, true) ||
            !BindTarget(context, m_mixed.sign, "Menusign_Large1", {5.35404158f, 5.34865952f, .322245181f},
                        {-.002f, .004f, 0.f}, 234, 96) ||
            !BindTarget(context, m_mixed.chair, "Paris_Bistro_Interior_Chair_55",
                        {-.00363708497f, -.00768859824f, -.00751640322f},
                        {-.0005f, -.004f, 0.f}, 396, 157) ||
            m_mixed.sign.actor == m_mixed.chair.actor || m_mixed.sign.actor == m_mixed.lamp ||
            m_mixed.chair.actor == m_mixed.lamp)
        {
            outError = "Bistro mixed world actor hierarchy, material, transform or light mismatch";
            return false;
        }
        m_mixed.request = m_bistro.request;
        m_mixed.tick = 0;
        m_mixed.armed = true;
        return true;
    }

    bool BistroShowcaseSample::AdvanceMixedWorld(SampleContext& context, float deltaTime)
    {
        // BeginDeterministicEpoch precedes Update #1. SampleRunner suppresses
        // a second Update for a tick that it has already prepared ahead.
        if (!m_bistro.IsFullyResident() || !m_environment.IsValid() ||
            m_bistro.request != m_mixed.request || m_mixed.tick >= 120 ||
            !std::isfinite(deltaTime) || std::abs(deltaTime - 1.0f/60.0f) > 1.e-7f)
            return false;
        const uint32 tick = m_mixed.tick + 1;
        const uint32 step = MixedStep(tick);
        const uint32 previous = MixedStep(m_mixed.tick);
        const bool enabled = LampEnabled(tick);
        if (tick >= 105)
        {
            const auto check = [&](uint32 expectedStep, bool lamp)
            {
                return CheckTarget(context, m_mixed.sign, expectedStep) &&
                       CheckTarget(context, m_mixed.chair, expectedStep) && CheckLamp(context, lamp);
            };
            if (!check(previous, LampEnabled(m_mixed.tick)))
                return false;
            if (step != previous)
            {
                const auto place = [&](const RigidTarget& target)
                {
                    return context.scene.SetLocalTransform(
                        target.actor.entity, MixedPose(target.base, target.offset, step));
                };
                if (!place(m_mixed.sign) || !place(m_mixed.chair))
                    return false;
            }
            if (enabled != LampEnabled(m_mixed.tick))
            {
                auto light = m_mixed.lampBase;
                light.intensity = enabled ? m_mixed.lampBase.intensity : 0.0f;
                light.castsShadows = enabled;
                if (!context.scene.SetFragment(m_mixed.lamp.entity, light))
                    return false;
            }
            if (!check(step, enabled))
                return false;
            std::osyncstream(std::cout)
                << "RVX_MIXED_WORLD tick=" << tick << " step=" << step
                << " sign=" << m_mixed.sign.actor.entity.GetPackedValue()
                << " chair=" << m_mixed.chair.actor.entity.GetPackedValue()
                << " light=" << m_mixed.lamp.entity.GetPackedValue()
                << " enabled=" << (enabled ? 1 : 0)
                << " signMesh=" << m_mixed.sign.mesh << " chairMesh=" << m_mixed.chair.mesh << std::endl;
        }
        m_mixed.tick = tick;
        return true;
    }

    void BistroShowcaseSample::Update(SampleContext& context, float deltaTime)
    {
        if (!m_failure.empty())
        {
            return;
        }
        context.models.PollReadiness(m_bistro);
        const auto& model = m_bistro.status;
        if (model.IsTerminal())
        {
            m_failure = "Bistro model loading failed: " + model.diagnostic;
            return;
        }
        const auto environment = context.environments.UpdateReadiness(m_environment);
        if (environment.IsTerminal())
        {
            m_failure = "Bistro environment loading failed: " + environment.diagnostic;
            return;
        }
        if (m_mixed.armed && !AdvanceMixedWorld(context, deltaTime))
            m_failure = "Bistro mixed world lost actor, light or clock evidence at tick " +
                        std::to_string(m_mixed.tick + 1);
    }

    SampleReadiness BistroShowcaseSample::GetReadiness(const SampleRenderDiagnostics& diagnostics) const
    {
        if (!m_failure.empty())
        {
            return SampleReadiness::Failed(m_failure);
        }
        if (!m_bistro.IsFullyResident() || !m_environment.IsValid())
        {
            return SampleReadiness::Pending("Waiting for the complete Bistro scene and environment");
        }
        if (!HasSampleRenderQualityPresentedScene(diagnostics, 1) ||
            !IsSampleShowcaseSubmissionReady(m_renderPath, diagnostics))
        {
            return SampleReadiness::Pending("Waiting for a presented Bistro frame");
        }
        return SampleReadiness::Ready();
    }

    bool BistroShowcaseSample::ValidateResult(const SampleRenderDiagnostics& diagnostics,
                                             std::string& outError) const
    {
        const auto readiness = GetReadiness(diagnostics);
        outError = readiness.reason;
        if (readiness.IsReady() && m_mixed.required && (!m_mixed.armed || m_mixed.tick != 120))
        {
            outError = "Bistro mixed world did not complete its fixed 120 updates";
            return false;
        }
        return readiness.IsReady();
    }

    void BistroShowcaseSample::AppendReport(SampleFeatureReporter& reporter) const
    {
        if (m_bistro.IsFullyResident())
        {
            reporter.Enable("BistroFullyResident");
            const auto& metadata = m_bistro.status.modelMetadata;
            reporter.ResourceDiagnostic("bistro.source_nodes=" + std::to_string(metadata.sourceNodeCount));
            reporter.ResourceDiagnostic("bistro.materials=" + std::to_string(metadata.materialAssetIds.size()));
        }
        reporter.ResourceDiagnostic("Amazon Lumberyard Bistro, NVIDIA ORCA, CC BY 4.0; NVIDIA RTXGI glTF");
        reporter.ResourceDiagnostic("Bistro at dusk, courtyard IBL, late sun, pendant and lantern lighting, manual EV100=0.85");
        if (!m_failure.empty())
        {
            reporter.Fallback(m_failure);
        }
    }

    void BistroShowcaseSample::Shutdown(SampleContext& context)
    {
        m_mixed = {};
        static_cast<void>(context.models.Cancel(m_bistro));
        static_cast<void>(context.environments.Cancel(m_environment));
    }
}
