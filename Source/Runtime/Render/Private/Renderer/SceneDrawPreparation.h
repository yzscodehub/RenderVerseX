#pragma once

#include "Render/Passes/MeshPassProcessor.h"
#include "Render/Renderer/RenderDrawPlan.h"
#include "Render/Visibility/RenderVisibility.h"
#include "RenderContracts/RenderFrameTypes.h"

#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace RVX
{
    class MaterialSystem;
    class RenderResourceRegistry;
    class RenderScene;

    namespace Detail
    {
        struct RasterProjectionIndex;
        [[nodiscard]] std::shared_ptr<const RasterProjectionIndex>
        MakeRasterProjectionIndex(const RenderViewDrawPlan& plan);

        // Inputs must be frozen for the duration of this synchronous call.
        [[nodiscard]] RenderViewDrawPlanBuildResult BuildRecordingDrawPlan(
            uint64 frameSequence, uint32 viewOrdinal,
            const RenderSceneDrawClassification& classification,
            const SceneMeshPassPreparation& preparation,
            const RenderVisibilityResult& visibility, bool parallel);

        /** Reissue the outer identity of an already frozen, unmodified draw plan. */
        [[nodiscard]] bool ReissueStaticViewDrawPlan(
            RenderViewDrawPlan& plan, uint64 sequence) noexcept;

        /** Frame-local lookup over the original classification entry order. */
        class ShadowClassificationIndex final
        {
        public:
            struct LookupResult
            {
                uint32 classificationIndex = RVX_INVALID_INDEX;
                uint32 comparisonCount = 0;
            };

            explicit ShadowClassificationIndex(
                const RenderSceneDrawClassification& classification);

            [[nodiscard]] LookupResult Find(const RenderDrawPacket& packet) const noexcept;

        private:
            std::span<const RenderSceneDrawClassificationEntry> m_entries;
            std::vector<uint32> m_objectOffsets;
            std::vector<uint32> m_entryPositions;
        };
    } // namespace Detail

    /** One owned scene/view preparation. Published snapshots are never mutated. */
    struct PreparedSceneDraws
    {
        std::vector<uint32> visibleObjectIndices{};
        std::vector<uint32> coarseCandidateObjectIndices{};
        std::vector<RenderDrawItem> opaqueDrawItems{};
        std::vector<RenderDrawItem> maskedDrawItems{};
        std::vector<RenderDrawItem> transparentDrawItems{};
        TransparentDrawListDiagnostics transparentDrawListDiagnostics{};
        std::vector<RenderDrawItem> coarseOpaqueDrawItems{};
        std::vector<RenderDrawItem> coarseMaskedDrawItems{};
        RenderSceneDrawClassification classification{};
        RenderViewDrawPlan drawPlan{};
        RenderDrawPlanBuildCode drawPlanBuildCode =
            RenderDrawPlanBuildCode::InvalidPreparation;
        RenderCandidateSet candidates{};
        RenderVisibilityResult visibility{};
        bool hasPreparedVisibility = false;
        bool reusedStaticPreparation = false;
        bool reusedCameraIndependentPackets = false;

        // A camera can see only sky, and a removal frame has no objects.
        // Neither supplies a surface on which a transport dispatch can run.
        [[nodiscard]] bool HasSceneGIReceivers() const noexcept
        {
            return !opaqueDrawItems.empty() || !maskedDrawItems.empty();
        }

        [[nodiscard]] const SceneMeshPassPreparation& GetMeshPassPreparation() const noexcept
        {
            static const SceneMeshPassPreparation empty;
            return m_meshPasses ? *m_meshPasses : empty;
        }

        // Shared identity for camera-independent packet data only. Per-view
        // depths and transparent order always come from GetMeshPassPreparation.
        [[nodiscard]] const std::shared_ptr<const SceneMeshPassPreparation>&
        GetImmutablePacketSource() const noexcept
        {
            return m_immutablePacketSource;
        }

    private:
        friend class SceneDrawPreparation;
        friend class SceneRendererTestAccess;
        friend struct RenderPassFrameSnapshot;
        // Packet streams and their finalized groups never contain a frame
        // sequence. The draw plan and visibility diagnostics above do.
        std::shared_ptr<const SceneMeshPassPreparation> m_meshPasses;
        std::shared_ptr<const SceneMeshPassPreparation> m_immutablePacketSource;
    };

    namespace Detail
    {
        /** Use the same cooked or legacy asset ordering for both projections.
         * Keep their original order when a key is missing. */
        void OrderAssetBackedRasterDraws(
            PreparedSceneDraws& state, const RenderResourceRegistry* resources);

        // Only for a fresh copy of the immutable, validated classification
        // with identical coarse membership and strictly ordered raster keys.
        [[nodiscard]] bool ProjectFrozenDraws(
            PreparedSceneDraws& state, const Vec3& eye, const Vec3& forward,
            std::span<const uint32> opaqueOrder, std::span<const uint32> maskedOrder,
            std::span<const uint32> transparentIndices);
    }

    /** Call-scoped sources; no renderer, graph or GPU-lane owner is retained. */
    struct SceneDrawPreparationInput
    {
        const RenderScene& scene;
        const RenderResourceRegistry* resources = nullptr;
        const MaterialSystem* materials = nullptr;
        Vec3 cameraPosition{0.0f};
        Vec3 cameraForward{0.0f, 0.0f, -1.0f};
        RenderVisibilityRequest visibility{};
        float32 vegetationWindBoundsPadding = 0.0f;
        uint32 natureAttributeFlags = 0;
        bool occlusionRequested = false;
    };

    class SceneDrawPreparation final
    {
    public:
        SceneDrawPreparation();
        [[nodiscard]] std::shared_ptr<const PreparedSceneDraws> Prepare(
            const SceneDrawPreparationInput& input);
        [[nodiscard]] std::shared_ptr<const PreparedSceneDraws> Clear() noexcept;
        /** Disconnect all published view pointers before accepting another frame. */
        [[nodiscard]] std::shared_ptr<const PreparedSceneDraws> BeginNextFrame() noexcept;
        [[nodiscard]] std::shared_ptr<const PreparedSceneDraws> InvalidateDrawPlan();
        [[nodiscard]] std::shared_ptr<const PreparedSceneDraws>
        SetDeferredVisibilityCandidateCount(uint32 count);
        [[nodiscard]] std::shared_ptr<const PreparedSceneDraws> GetSnapshot() const noexcept;
        [[nodiscard]] bool IsClassificationValid(
            const RenderSceneDrawClassification& classification) const noexcept;

    private:
        friend class SceneRendererTestAccess;
        struct FrozenSceneInputs;
        static void Build(const SceneDrawPreparationInput& input, PreparedSceneDraws& state,
                          const FrozenSceneInputs* frozen, const PreparedSceneDraws* prior);
        static void PrepareMeshPassPackets(
            const SceneDrawPreparationInput& input, PreparedSceneDraws& state,
            const FrozenSceneInputs* source = nullptr,
            const PreparedSceneDraws* prior = nullptr);
        // Only the frozen projection path can supply a previously validated
        // pass set. The public draw-plan builder always validates raw inputs.
        static RenderViewDrawPlanBuildResult BuildCameraDrawPlan(
            uint64 frameSequence, const RenderSceneDrawClassification& classification,
            const SceneMeshPassPreparation& preparation,
            const RenderVisibilityResult& visibility, bool parallel,
            const Detail::ValidatedDrawPasses& prior,
            const Detail::RasterProjectionIndex& projection);
        void EnsureWritable();
        struct StaticKey
        {
            const RenderScene* scene = nullptr;
            const RenderResourceRegistry* resources = nullptr;
            const MaterialSystem* materials = nullptr;
            uint64 databaseId = 0;
            uint64 appliedRevision = 0;
            uint64 resourceRevision = 0;
            uint64 surfaceGeneration = 0;
            uint64 temporalEpoch = 0;
            uint64 configurationRevision = 0;
            uint64 cameraCut = 0;
            RenderViewIdentity view{};
            Mat4 viewProjection{1.0f};
            Vec3 eye{};
            Vec3 forward{};
            Vec3 visibilityOrigin{};
            uint32 mask = 0;
            uint32 natureFlags = 0;
            float32 boundsPadding = 0;
            float32 maxDistance = 0;
            bool distanceCulling = false;
            bool occlusion = false;
            bool materialsInitialized = false;
            bool operator==(const StaticKey&) const = default;
        };
        std::optional<StaticKey> m_key;
        std::shared_ptr<const FrozenSceneInputs> m_frozen;
        std::shared_ptr<const PreparedSceneDraws> m_previous;
        std::shared_ptr<const PreparedSceneDraws> m_empty;
        std::shared_ptr<PreparedSceneDraws> m_current;
    };
} // namespace RVX
