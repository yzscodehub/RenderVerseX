#pragma once

/**
 * @file AnimationEcsBridge.h
 * @brief Pure ECS animation evaluation, palette publication, and root-motion bridge.
 */

#include "ECS/Entity.h"
#include "Scene/ECS/AnimationFragments.h"
#include "Scene/ECS/SceneEcsRuntime.h"

#include <functional>
#include <memory>
#include <optional>
#include <vector>

namespace RVX::AnimationSceneAdapters
{
    /** @brief Explicit registration result; no legacy-object fallback exists. */
    enum class AnimationEcsBridgeRegistrationResult : uint8
    {
        Registered = 0,
        AlreadyRegistered,
        InvalidRuntime,
        ProcessorRegistrationFailed,
    };

    /** @brief Clock and data supplied to one value-only pose evaluation. */
    struct AnimationEcsEvaluationRequest
    {
        ECS::SceneRuntimeId sceneRuntimeId;
        ECS::EntityHandle entity = ECS::EntityHandle::Invalid();
        SceneECS::AnimationSkeletonBinding skeleton;
        SceneECS::Animator animator;
        float64 deltaSeconds = 0.0;
        uint64 frameSequence = 0;
        uint64 fixedStepSequence = 0;
        uint64 nextPoseSequence = 0;
    };

    /** @brief Fully staged evaluator output. */
    struct AnimationEcsEvaluatedPose
    {
        std::vector<Mat4> skinningPalette;
    };

    /** @brief Stateless value evaluator; it receives no Scene runtime object. */
    using AnimationEcsPoseEvaluator = std::function<std::optional<AnimationEcsEvaluatedPose>(
        const AnimationEcsEvaluationRequest&)>;

    /**
     * @brief Releases evaluator-owned state for one exact Scene/entity binding.
     *
     * The bridge invokes this synchronously before a non-retained binding is
     * erased and, for retained Animation cleanup, before Scene receives the
     * Animation acknowledgement.  Returning false retains the binding and
     * leaves the Scene cleanup gate unacknowledged for a later retry.
     */
    using AnimationEcsCleanupCallback = std::function<bool(
        ECS::SceneRuntimeId sceneRuntimeId,
        ECS::EntityHandle entity)>;

    /** @brief Immutable pose/palette read copied from the bridge side table. */
    struct AnimationEcsPoseSnapshot
    {
        ECS::SceneRuntimeId sceneRuntimeId;
        ECS::EntityHandle entity = ECS::EntityHandle::Invalid();
        uint64 poseSequence = 0;
        uint64 paletteRevision = 0;
        std::vector<Mat4> skinningPalette;
    };

    /** @brief Value diagnostic for one generation-safe bridge binding. */
    struct AnimationEcsBindingDiagnostic
    {
        ECS::EntityHandle entity = ECS::EntityHandle::Invalid();
        SceneECS::AnimationBindingStatus status = SceneECS::AnimationBindingStatus::Unbound;
        uint64 poseSequence = 0;
        bool awaitingCleanupAcknowledgement = false;
    };

    /** @brief Deterministic bridge counters and bindings ordered by EntityHandle. */
    struct AnimationEcsBridgeDiagnosticsSnapshot
    {
        ECS::SceneRuntimeId sceneRuntimeId;
        AnimationEcsBridgeRegistrationResult registration =
            AnimationEcsBridgeRegistrationResult::InvalidRuntime;
        uint32 activeBindingCount = 0;
        uint32 pendingCleanupCount = 0;
        uint64 structuralContinuityLossCount = 0;
        uint64 cleanupContinuityLossCount = 0;
        uint64 authoritativeReconcileCount = 0;
        uint64 variableEvaluationCount = 0;
        uint64 fixedEvaluationCount = 0;
        uint64 rejectedEvaluationCount = 0;
        std::vector<AnimationEcsBindingDiagnostic> bindings;
    };

    /**
     * @brief Owns pure-ECS animation runtime state for exactly one Scene runtime.
     *
     * The bridge retains only EntityHandle values, value palettes, and a
     * value-only evaluator callback.  It never holds legacy scene-object or
     * resource-object pointers.
     */
    class AnimationEcsBridge
    {
    public:
        explicit AnimationEcsBridge(SceneECS::SceneEcsRuntime& runtime,
                                    AnimationEcsPoseEvaluator evaluator = {},
                                    AnimationEcsCleanupCallback cleanupCallback = {});
        ~AnimationEcsBridge();

        AnimationEcsBridge(const AnimationEcsBridge&) = delete;
        AnimationEcsBridge& operator=(const AnimationEcsBridge&) = delete;
        AnimationEcsBridge(AnimationEcsBridge&&) = delete;
        AnimationEcsBridge& operator=(AnimationEcsBridge&&) = delete;

        [[nodiscard]] AnimationEcsBridgeRegistrationResult RegisterProcessors();
        [[nodiscard]] bool IsRegistered() const;
        [[nodiscard]] ECS::SceneRuntimeId GetSceneRuntimeId() const;

        /** @brief Copy the latest atomically committed palette only for this Scene identity. */
        [[nodiscard]] std::optional<AnimationEcsPoseSnapshot> GetPoseSnapshot(
            ECS::SceneRuntimeId sceneRuntimeId,
            ECS::EntityHandle entity) const;
        [[nodiscard]] AnimationEcsBridgeDiagnosticsSnapshot GetDiagnosticsSnapshot() const;

        /** Owner only. Preserve committed work after an attempted substep
         * failed before simulation advanced. The next attempt uses a new ID. */
        void RetainUnadvancedFixedStep(uint64 fixedStepSequence) noexcept;

    private:
        struct State;
        std::shared_ptr<State> m_state;
    };
} // namespace RVX::AnimationSceneAdapters
