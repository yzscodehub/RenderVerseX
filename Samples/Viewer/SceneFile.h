#pragma once

/** @file SceneFile.h @brief Reads a scene description and turns its shapes into a glTF model. */

#include "Core/MathTypes.h"
#include "Particle/ParticleEmitter.h"
#include "RenderContracts/RenderFrameTypes.h"
#include "Scene/ECS/RenderFragments.h"
#include "Water/River.h"
#include "Water/WaterSurface.h"

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace RVX::Viewer
{
    struct SceneLight
    {
        SceneECS::Light light;
        Vec3 position{0.0f};
        Vec3 direction{0.0f, -1.0f, 0.0f};
    };

    struct SceneCamera
    {
        Vec3 position{0.0f, 2.0f, 6.0f};
        Vec3 target{0.0f};
        float32 fovDegrees = 45.0f;
        float32 nearPlane = 0.1f;
        float32 farPlane = 500.0f;
        /** The camera moves here in a straight line after loading. Zero frames keep it in place. */
        Vec3 endPosition{0.0f};
        Vec3 endTarget{0.0f};
        uint32 moveFrames = 0;
    };

    struct SceneModel
    {
        std::filesystem::path file;
        Vec3 position{0.0f};
        Quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
        Vec3 scale{1.0f};
        /** Clip that a skinned model plays. Empty selects the first one by name. */
        std::string animation;
        /** The model moves here in a straight line after loading. Zero frames keep it in place. */
        Vec3 endPosition{0.0f};
        uint32 moveFrames = 0;
    };

    struct SceneWater
    {
        Vec3 position{0.0f};
        Water::WaterSurface surface;
    };

    struct SceneRiver
    {
        Vec3 position{0.0f};
        /** Around y, in degrees. */
        float32 yaw = 0.0f;
        Water::River river;
    };

    struct SceneParticles
    {
        Vec3 position{0.0f};
        Quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
        Particle::ParticleEmitter emitter;
    };

    /** @brief Everything the viewer needs to show one scene. The format is described in Samples/Scenes/README.md. */
    struct SceneFile
    {
        std::string title;
        SceneCamera camera;
        std::vector<SceneLight> lights;
        std::vector<SceneWater> water;
        std::vector<SceneRiver> rivers;
        std::vector<SceneParticles> particles;
        /** Models to load. The first one holds the shapes of the scene file, if it has any. */
        std::vector<SceneModel> models;
        /** HDR image that lights the scene. Empty when @ref sky is used instead. */
        std::filesystem::path environment;
        /** Limits the sun inside the HDR image, because the scene has its own. Zero keeps it. */
        float32 environmentMaxBrightness = 0.0f;
        std::optional<SceneECS::Skybox> sky;
        RenderPostProcessSettings postProcess;
        RenderShadowSettings shadows;
        RenderWindSettings wind;
        /** Frames between the end of loading and the captured picture. */
        uint32 captureFrame = 60;
        uint32 objectCount = 0;
    };

    /** @brief Read a scene file. Generated models are written to @p cacheFolder. */
    [[nodiscard]] bool LoadSceneFile(const std::filesystem::path& file, const std::filesystem::path& cacheFolder,
                                     SceneFile& scene, std::string& error);
} // namespace RVX::Viewer
