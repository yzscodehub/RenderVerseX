#pragma once

#include "Core/Math/AABB.h"
#include "RenderContracts/NatureRenderSnapshot.h"
#include "Scene/ECS/SceneEcsRuntime.h"

#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace RVX::Nature
{
    /** @brief Cooked river profile in the order (center x, water y, world z, half width). */
    [[nodiscard]] bool BuildRiverCenterline(std::span<const Vec4> profile,
                                           std::vector<RiverRenderPoint>& outPoints);

    /**
     * @brief Terrain LODs progress from finest (0) to coarsest (2).
     *
     * Neighbor relaxation uses one stable row-major grid and limits the
     * level difference of edges shared by two consecutive chunks.
     */
    [[nodiscard]] bool BuildLandscapeLods(const AABB& bounds,
                                         uint32 chunksPerAxis,
                                         const Vec3& cameraPosition,
                                         bool cinematic,
                                         std::vector<uint8>& outLevels);

    struct NatureSceneDesc
    {
        uint32 seed = 1;
        AABB worldBounds;
        std::span<const Vec4> riverProfile;
        float vegetationDensity = 1.0f;
        Vec3 wind{0.0f};
        float riverSpeed = 1.0f;
        Vec3 riverTint{0.04f, 0.11f, 0.08f};
        bool cinematic = false;
    };

    /**
     * @brief Scene-owned producer with one generation-qualified ECS source.
     *
     * Use an attached instance on the Scene owner thread and destroy it before
     * the Scene runtime. Attach, Detach and destruction run outside processor
     * callbacks.
     */
    class NatureScene final
    {
    public:
        NatureScene() = default;
        ~NatureScene();

        NatureScene(const NatureScene&) = delete;
        NatureScene& operator=(const NatureScene&) = delete;

        /**
         * @brief Register publication in Feature for a live, tagged entity.
         *
         * An entity with retained Nature packets is already published.
         * To replace its configuration, retire that entity and use a fresh source.
         */
        [[nodiscard]] bool Attach(SceneECS::SceneEcsRuntime& runtime,
                                  SceneECS::SceneEntityRef source,
                                  const NatureSceneDesc& desc);

        /**
         * @brief Disable publication and unregister this producer's processors.
         *
         * The caller's entity lifetime scope owns destruction. Scene removes
         * the three retained packets when that entity enters cleanup. An
         * attachment that has yet to publish leaves the source available.
         */
        [[nodiscard]] bool Detach() noexcept;
        [[nodiscard]] bool HasPublished() const noexcept;
        [[nodiscard]] bool HasFailed() const noexcept;

    private:
        struct Publisher;
        SceneECS::SceneEcsRuntime* m_runtime = nullptr;
        std::optional<SceneECS::ProcessorRegistrationScope> m_scope;
        std::shared_ptr<Publisher> m_publisher;
    };
}
