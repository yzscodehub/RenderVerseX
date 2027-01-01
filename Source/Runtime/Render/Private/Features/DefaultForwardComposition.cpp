/**
 * @file DefaultForwardComposition.cpp
 * @brief Composition-owned Forward+, Deferred, and Hybrid RT feature wiring.
 */

#include "Core/Log.h"
#include "Features/AmbientOcclusionFeatureAdapter.h"
#include "Features/DefaultRenderComposition.h"
#include "Features/DefaultRenderPassBundle.h"
#include "Features/DeferredRecipeFeatureAdapter.h"
#include "Features/DiffuseGIFeatureAdapter.h"
#include "Features/LegacyForwardFeatureAdapter.h"
#include "Features/PostProcessPipelineFeatureAdapter.h"
#include "Features/ReflectionFeatureAdapter.h"
#include "Features/TranslucencyFeatureAdapter.h"
#include "Features/VolumetricLightingFeatureAdapter.h"
#include "Render/Passes/DeferredLightingPass.h"
#include "Render/Passes/OpaquePass.h"

#include <memory>
#include <utility>
#include <vector>

namespace RVX
{
bool DefaultRenderComposition::InitializeDefaultFeatures(
    const DefaultRenderPassBundleDependencies& dependencies)
{
    if (HasInstalledDefaultPassBundle())
    {
        return EnsureDefaultFeatures(dependencies.pipelineCache);
    }

    std::unique_ptr<DefaultRenderPassBundle> passBundle =
        CreateDefaultRenderPassBundle(dependencies);
    if (passBundle == nullptr)
    {
        RVX_RENDER_ERROR("SceneRenderer: default pass-bundle construction failed");
        return false;
    }
    InstallDefaultPassBundle(std::move(passBundle));
    ConfigureDiffuseGI(dependencies.device, dependencies.pipelineCache,
        dependencies.rayTracingScene, dependencies.resourceRegistry,
        dependencies.resourceViewCache, dependencies.submissionTracker);
    if (!EnsureDefaultFeatures(dependencies.pipelineCache))
    {
        return false;
    }
    RVX_RENDER_DEBUG("SceneRenderer: raster compositions sealed with {} feature(s)",
        GetFeatureCount());
    return true;
}

bool DefaultRenderComposition::EnsureDefaultFeatures(PipelineCache* pipelineCache)
{
    DefaultRenderPassBundle& passBundle =
        GetPassBundle();
    const bool deferredDependenciesReady =
        passBundle.FindPass<OpaquePass>() != nullptr &&
        pipelineCache != nullptr &&
        passBundle.FindPass<DeferredLightingPass>() != nullptr;
    const bool fullCompositionReady =
        GetFeatureRegistry() != nullptr &&
        FindFeature<LegacyForwardFeatureAdapter>() != nullptr &&
        FindFeature<AmbientOcclusionFeatureAdapter>() != nullptr &&
        FindFeature<ForwardLightingFeatureAdapter>() != nullptr &&
        FindFeature<DiffuseGIFeatureAdapter>() != nullptr &&
        FindFeature<ReflectionFeatureAdapter>() != nullptr &&
        FindFeature<VolumetricLightingFeatureAdapter>() != nullptr &&
        FindFeature<ForwardSpecialFeatureAdapter>() != nullptr &&
        FindFeature<TranslucencyFeatureAdapter>() != nullptr &&
        FindFeature<PostProcessPipelineFeatureAdapter>() != nullptr &&
        FindFeature<DeferredGeometryFeatureAdapter>() != nullptr &&
        FindFeature<DeferredLightingFeatureAdapter>() != nullptr &&
        FindFeature<DeferredForwardSpecialFeatureAdapter>() != nullptr;
    if (fullCompositionReady)
    {
        return true;
    }

    const bool forwardOnlyCompositionReady =
        GetFeatureRegistry() != nullptr &&
        FindFeature<LegacyForwardFeatureAdapter>() != nullptr &&
        FindFeature<AmbientOcclusionFeatureAdapter>() != nullptr &&
        FindFeature<ForwardLightingFeatureAdapter>() != nullptr &&
        FindFeature<DiffuseGIFeatureAdapter>() != nullptr &&
        FindFeature<ReflectionFeatureAdapter>() != nullptr &&
        FindFeature<VolumetricLightingFeatureAdapter>() != nullptr &&
        FindFeature<ForwardSpecialFeatureAdapter>() != nullptr &&
        FindFeature<TranslucencyFeatureAdapter>() != nullptr &&
        FindFeature<PostProcessPipelineFeatureAdapter>() != nullptr &&
        FindFeature<DeferredGeometryFeatureAdapter>() == nullptr &&
        FindFeature<DeferredLightingFeatureAdapter>() == nullptr &&
        FindFeature<DeferredForwardSpecialFeatureAdapter>() == nullptr;
    if (forwardOnlyCompositionReady)
    {
        if (!deferredDependenciesReady)
        {
            return true;
        }
        ResetFeatures();
    }

    if (GetFeatureRegistry() != nullptr)
    {
        RVX_RENDER_ERROR(
            "SceneRenderer: raster composition ownership is inconsistent");
        return false;
    }

    BeginFeatureRegistration();
    std::vector<RenderPipelineRecipe> recipes = {
        RenderPipelineRecipe::ForwardStandard};
    if (deferredDependenciesReady)
    {
        recipes.push_back(RenderPipelineRecipe::DeferredQuality);
        recipes.push_back(RenderPipelineRecipe::HybridRayTracing);
    }
    for (const RenderPipelineRecipe recipe : recipes)
    {
        const RenderFeatureRegistryCode recipeCode =
            DeclareImplementedRecipe(recipe);
        if (recipeCode != RenderFeatureRegistryCode::Success)
        {
            RVX_RENDER_ERROR(
                "SceneRenderer: failed to declare '{}' recipe: {}",
                GetRenderPipelineRecipeName(recipe),
                GetRenderFeatureRegistryCodeName(recipeCode));
            ResetFeatures();
            return false;
        }
    }

    const auto registerFeature = [this](
        std::unique_ptr<IRenderFeature> feature,
        const char* name)
    {
        const RenderFeatureRegistryCode code =
            RegisterFeature(std::move(feature));
        if (code != RenderFeatureRegistryCode::Success)
        {
            RVX_RENDER_ERROR(
                "SceneRenderer: failed to register '{}' feature: {}",
                name,
                GetRenderFeatureRegistryCodeName(code));
            return false;
        }
        return true;
    };

    if (!registerFeature(
            std::make_unique<LegacyForwardFeatureAdapter>(&passBundle),
            "ForwardStandard") ||
        !registerFeature(
            std::make_unique<AmbientOcclusionFeatureAdapter>(
                pipelineCache),
            "AmbientOcclusion") ||
        !registerFeature(
            std::make_unique<ForwardLightingFeatureAdapter>(&passBundle),
            "ForwardLighting") ||
        !registerFeature(
            std::make_unique<DiffuseGIFeatureAdapter>(
                GetDiffuseGI(), GetDiffuseGIHistory()),
            "DiffuseGI") ||
        !registerFeature(
            std::make_unique<ReflectionFeatureAdapter>(
                &passBundle, pipelineCache, GetCoatReflections()),
            "ReflectionResolve") ||
        !registerFeature(
            std::make_unique<VolumetricLightingFeatureAdapter>(
                pipelineCache),
            "VolumetricLighting") ||
        !registerFeature(
            std::make_unique<ForwardSpecialFeatureAdapter>(
                &passBundle, pipelineCache,
                GetOpaqueSceneColorHistory()),
            "ForwardSpecial") ||
        !registerFeature(
            std::make_unique<TranslucencyFeatureAdapter>(
                &passBundle, pipelineCache),
            "Translucency") ||
        !registerFeature(
            std::make_unique<PostProcessPipelineFeatureAdapter>(
                GetPostProcessStack(), GetOpaqueSceneColorHistory()),
            "PostProcessPipeline"))
    {
        ResetFeatures();
        return false;
    }

    if (deferredDependenciesReady)
    {
        if (!registerFeature(
                std::make_unique<DeferredGeometryFeatureAdapter>(
                    &passBundle, pipelineCache),
                "DeferredGeometry") ||
            !registerFeature(
                std::make_unique<DeferredLightingFeatureAdapter>(
                    &passBundle, pipelineCache),
                "DeferredLighting") ||
            !registerFeature(
                std::make_unique<DeferredForwardSpecialFeatureAdapter>(
                    &passBundle, pipelineCache,
                    GetOpaqueSceneColorHistory()),
                "DeferredForwardSpecial"))
        {
            ResetFeatures();
            return false;
        }
    }

    const RenderFeatureRegistryCode sealCode =
        SealFeatures();
    if (sealCode != RenderFeatureRegistryCode::Success)
    {
        RVX_RENDER_ERROR(
            "SceneRenderer: failed to seal raster compositions: {}",
            GetRenderFeatureRegistryCodeName(sealCode));
        ResetFeatures();
        return false;
    }
    return true;
}
} // namespace RVX
