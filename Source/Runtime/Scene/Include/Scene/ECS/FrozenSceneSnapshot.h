#pragma once

/**
 * @file FrozenSceneSnapshot.h
 * @brief Immutable-by-construction value snapshot of one Scene ECS render boundary.
 */

#include "ECS/Registry.h"
#include "RenderContracts/NatureRenderSnapshot.h"
#include "RenderContracts/ParticleRenderSnapshot.h"
#include "RenderContracts/RenderChannel.h"
#include "RenderContracts/TerrainRenderSnapshot.h"
#include "RenderContracts/WaterRenderSnapshot.h"
#include "Scene/ECS/AnimationFragments.h"
#include "Scene/ECS/Fragments.h"
#include "Scene/ECS/RenderFragments.h"

#include <array>
#include <cstddef>
#include <memory>
#include <optional>
#include <vector>

namespace RVX::SceneECS
{
    /** @brief Explicit source category used to derive a stable frozen-object identity. */
    enum class FrozenSceneObjectType : uint8
    {
        Invalid = 0,
        Camera,
        Mesh,
        MaterialSlot,
        Light,
        Skybox,
        Particle,
        Water,
        Terrain,
        Decal,
        Probe,
        /** @brief Palette provider identity derived from its mesh source identity. */
        SkinningPalette,
        Landscape,
        Vegetation,
        River,
    };

    /**
     * @brief Generation-qualified identity for one source value in a frozen Scene.
     *
     * A material binding has its own identity through MaterialSlot plus its
     * explicit slot index. IDs are never derived from fragment addresses.
     */
    struct FrozenSceneObjectId
    {
        ECS::SceneRuntimeId sceneRuntimeId;
        ECS::EntityHandle entity = ECS::EntityHandle::Invalid();
        FrozenSceneObjectType type = FrozenSceneObjectType::Invalid;
        uint32 slot = 0;

        [[nodiscard]] bool IsValid() const
        {
            return sceneRuntimeId.IsValid() && entity.IsValid() &&
                   type != FrozenSceneObjectType::Invalid;
        }

        bool operator==(const FrozenSceneObjectId&) const = default;
    };

    /** @brief Construct an identity from the only permitted source identity inputs. */
    [[nodiscard]] FrozenSceneObjectId MakeFrozenSceneObjectId(
        ECS::SceneRuntimeId sceneRuntimeId,
        ECS::EntityHandle entity,
        FrozenSceneObjectType type,
        uint32 slot = 0);

    /** @brief Snapshot value for one camera and its render-resolved transform source. */
    struct FrozenSceneCamera
    {
        FrozenSceneObjectId id;
        Camera source;
        Mat4 worldTransform{1.0f};
        uint64 transformSourceRevision = 0;
    };

    /** @brief Snapshot value for one material binding within a frozen mesh source. */
    struct FrozenSceneMaterialSlot
    {
        FrozenSceneObjectId id;
        MaterialSlot source;
    };

    /** @brief Frozen value palette owned by its mesh's skinning snapshot entry. */
    struct FrozenSceneSkinningPalette
    {
        FrozenSceneObjectId id;
        ECS::EntityHandle poseEntity = ECS::EntityHandle::Invalid();
        uint64 sourceModelAssetValue = 0;
        int32 sourceSkinIndex = -1;
        uint64 poseSequence = 0;
        uint64 paletteRevision = 0;
        uint32 paletteBoneCount = 0;
        std::vector<Mat4> matrices;
    };

    /** @brief Snapshot value for one visible mesh source and every copied slot. */
    struct FrozenSceneMesh
    {
        FrozenSceneObjectId id;
        /**
         * @brief Explicit generation-qualified source retained for downstream
         * presentation proof. It must match `id.entity` when supplied.
         */
        ECS::EntityHandle sourceEntity = ECS::EntityHandle::Invalid();
        Mesh source;
        MaterialSlots materialSlotsSource;
        Visibility visibility;
        /** @brief Entity-local Visibility write version captured with `visibility`. */
        uint64 visibilityWriteVersion = 0;
        Bounds bounds;
        Mat4 worldTransform{1.0f};
        Mat4 previousSimulationWorldTransform{1.0f};
        uint64 transformSourceRevision = 0;
        uint64 previousSimulationSourceRevision = 0;
        std::vector<FrozenSceneMaterialSlot> materialSlots;
        /** @brief Exact source relation expected by the stored value palette. */
        std::optional<SkinnedMeshBinding> skinningBinding;
        /** @brief Complete copied palette; absent only when this mesh is not skinned. */
        std::optional<FrozenSceneSkinningPalette> skinningPalette;
    };

    /** @brief Snapshot value for one light source and its render-resolved transform source. */
    struct FrozenSceneLight
    {
        FrozenSceneObjectId id;
        ECS::EntityHandle sourceEntity = ECS::EntityHandle::Invalid();
        Light source;
        Visibility visibility;
        Mat4 worldTransform{1.0f};
        uint64 transformSourceRevision = 0;
    };

    /** @brief Snapshot value for one sky source. */
    struct FrozenSceneSkybox
    {
        FrozenSceneObjectId id;
        ECS::EntityHandle sourceEntity = ECS::EntityHandle::Invalid();
        Skybox source;
        /** @brief Entity-local Skybox fragment write version captured with source. */
        uint64 skyboxWriteVersion = 0;
    };

    /** @brief Snapshot value for one local reflection-probe source. */
    struct FrozenSceneReflectionProbe
    {
        FrozenSceneObjectId id;
        ECS::EntityHandle sourceEntity = ECS::EntityHandle::Invalid();
        ReflectionProbe source;
        Visibility visibility;
        Mat4 worldTransform{1.0f};
        uint64 transformSourceRevision = 0;
        uint64 visibilityWriteVersion = 0;
    };

    /** @brief Immutable value contribution from one particle feature source. */
    struct FrozenSceneParticle
    {
        FrozenSceneObjectId id;
        ECS::EntityHandle sourceEntity = ECS::EntityHandle::Invalid();
        /** @brief Typed envelope; header.source must exactly match sourceEntity. */
        ParticleRenderSnapshotItem state;
        /** @brief Compatibility mirror of state.header.configurationRevision. */
        uint64 payloadRevision = 0;

        [[nodiscard]] const RenderFeatureChannelHeader& GetChannelHeader() const noexcept
        {
            return state.header;
        }
    };

    /** @brief Immutable value contribution from one water feature source. */
    struct FrozenSceneWater
    {
        FrozenSceneObjectId id;
        ECS::EntityHandle sourceEntity = ECS::EntityHandle::Invalid();
        /** @brief Typed envelope; header.source must exactly match sourceEntity. */
        WaterRenderSnapshotItem state;
        /** @brief Compatibility mirror of state.header.configurationRevision. */
        uint64 payloadRevision = 0;

        [[nodiscard]] const RenderFeatureChannelHeader& GetChannelHeader() const noexcept
        {
            return state.header;
        }
    };

    /** @brief Immutable value contribution from one terrain feature source. */
    struct FrozenSceneTerrain
    {
        FrozenSceneObjectId id;
        ECS::EntityHandle sourceEntity = ECS::EntityHandle::Invalid();
        /** @brief Typed envelope; header.source must exactly match sourceEntity. */
        TerrainRenderSnapshotItem state;
        /** @brief Compatibility mirror of state.header.configurationRevision. */
        uint64 payloadRevision = 0;

        [[nodiscard]] const RenderFeatureChannelHeader& GetChannelHeader() const noexcept
        {
            return state.header;
        }
    };

    /** @brief Immutable value contribution from one landscape feature source. */
    struct FrozenSceneLandscape
    {
        FrozenSceneObjectId id;
        ECS::EntityHandle sourceEntity = ECS::EntityHandle::Invalid();
        /** @brief Typed envelope; header.source must exactly match sourceEntity. */
        LandscapeRenderSnapshotItem state;
        /** @brief Compatibility mirror of state.header.configurationRevision. */
        uint64 payloadRevision = 0;

        [[nodiscard]] const RenderFeatureChannelHeader& GetChannelHeader() const noexcept
        {
            return state.header;
        }
    };

    /** @brief Immutable value contribution from one vegetation feature source. */
    struct FrozenSceneVegetation
    {
        FrozenSceneObjectId id;
        ECS::EntityHandle sourceEntity = ECS::EntityHandle::Invalid();
        /** @brief Typed envelope; header.source must exactly match sourceEntity. */
        VegetationRenderSnapshotItem state;
        /** @brief Compatibility mirror of state.header.configurationRevision. */
        uint64 payloadRevision = 0;

        [[nodiscard]] const RenderFeatureChannelHeader& GetChannelHeader() const noexcept
        {
            return state.header;
        }
    };

    /** @brief Immutable value contribution from one rivers feature source. */
    struct FrozenSceneRiver
    {
        FrozenSceneObjectId id;
        ECS::EntityHandle sourceEntity = ECS::EntityHandle::Invalid();
        /** @brief Typed envelope; header.source must exactly match sourceEntity. */
        RiverRenderSnapshotItem state;
        /** @brief Compatibility mirror of state.header.configurationRevision. */
        uint64 payloadRevision = 0;

        [[nodiscard]] const RenderFeatureChannelHeader& GetChannelHeader() const noexcept
        {
            return state.header;
        }
    };

    /**
     * @brief Complete immutable extraction input for one ECS scene boundary.
     *
     * The snapshot owns every value and vector it exposes. It intentionally has
     * no Registry, fragment, Resource, RHI, or Actor pointer/reference member.
     */
    struct FrozenSceneSnapshot
    {
        ECS::SceneRuntimeId sceneRuntimeId;
        uint64 revision = 0;
        uint64 structuralJournalSequence = 0;
        uint64 renderWorldTransformWriteVersion = 0;
        std::vector<FrozenSceneCamera> cameras;
        std::vector<FrozenSceneMesh> meshes;
        std::vector<FrozenSceneLight> lights;
        std::vector<FrozenSceneSkybox> skyboxes;
        std::vector<FrozenSceneReflectionProbe> reflectionProbes;
        std::vector<FrozenSceneParticle> particles;
        std::vector<FrozenSceneWater> water;
        std::vector<FrozenSceneTerrain> terrain;
        std::vector<FrozenSceneLandscape> landscape;
        std::vector<FrozenSceneVegetation> vegetation;
        std::vector<FrozenSceneRiver> rivers;
        /** What the modules published. */
        RenderChannelSet channels;
        std::optional<FrozenSceneObjectId> selectedCamera;
    };

    /**
     * @brief Owner-thread service that copies a Registry at the render extraction boundary.
     *
     * Call Build only after the owning Scene has completed its selected command
     * barrier and transform synchronization. Registry mutation is not allowed
     * concurrently with Build; the resulting FrozenSceneSnapshot itself is
     * independent of any later Registry changes.
     */
    class SceneSnapshotBuilder
    {
    public:
        struct ProjectionStats
        {
            uint32 rebuiltCategories = 0;
            uint32 reusedCategories = 0;
        };

        SceneSnapshotBuilder() = default;

        [[nodiscard]] FrozenSceneSnapshot Build(ECS::Registry& registry);
        [[nodiscard]] uint64 GetLastRevision() const { return m_lastRevision; }
        [[nodiscard]] ProjectionStats GetLastProjectionStats() const
        {
            return m_lastProjectionStats;
        }

    private:
        friend class SceneEcsRuntime;

        struct MeshReturnSlot;
        struct PendingPublication
        {
            FrozenSceneSnapshot snapshot;
            std::weak_ptr<MeshReturnSlot> destination;
            bool reusedMeshes = false;

            [[nodiscard]] std::shared_ptr<const FrozenSceneSnapshot> Publish() &&;
        };

        [[nodiscard]] PendingPublication BuildPending(ECS::Registry& registry, bool allowReturn);
        std::shared_ptr<MeshReturnSlot> m_meshReturnSlot;

        template<typename Value, std::size_t VersionCount>
        struct ProjectionCache
        {
            std::optional<std::array<uint64, VersionCount>> lastVersions;
            std::optional<std::vector<Value>> stableValues;
        };

        template<typename Value, std::size_t VersionCount, typename Project>
        void BuildCategory(ProjectionCache<Value, VersionCount>& cache,
                           const std::array<uint64, VersionCount>& versions,
                           std::vector<Value>& out,
                           Project&& project);

        // Keys include Registry identity, structure, lifecycle and every
        // fragment read by the category. Feature and skinning publication
        // remain outside this Registry projection.
        ProjectionCache<FrozenSceneCamera, 5> m_cameras;
        ProjectionCache<FrozenSceneMesh, 10> m_meshes;
        ProjectionCache<FrozenSceneLight, 6> m_lights;
        ProjectionCache<FrozenSceneSkybox, 4> m_skyboxes;
        ProjectionCache<FrozenSceneReflectionProbe, 6> m_reflectionProbes;
        ProjectionStats m_lastProjectionStats{};
        uint64 m_lastRevision = 0;
    };
} // namespace RVX::SceneECS
