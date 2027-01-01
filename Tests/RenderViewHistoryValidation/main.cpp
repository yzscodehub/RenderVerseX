#include "RayTracing/CoatHistory.h"
#include "RayTracing/CoatSettings.h"
#include "RayTracing/IrradianceRecovery.h"
#include "Runtime/RenderViewHistoryCoordinator.h"
#include "RenderContracts/TemporalJitter.h"

#include <gtest/gtest.h>
#include <limits>

namespace RVX
{
namespace
{
    [[nodiscard]] RenderExtractionDiagnostics CompleteDiagnostics()
    {
        RenderExtractionDiagnostics diagnostics;
        diagnostics.complete = true;
        return diagnostics;
    }

    struct FrameOptions
    {
        uint64 sequence = 1;
        uint64 cameraCutRevision = 1;
        uint64 temporalEpoch = 1;
        uint64 surfaceGeneration = 1;
        uint64 configurationRevision = 1;
        uint64 familyId = 1;
        uint64 cameraEntityPacked = 0x0000000300000002ULL;
        uint32 width = 320;
        uint32 height = 180;
    };

    [[nodiscard]] std::unique_ptr<const RenderFramePacketV5> MakeFrame(
        const FrameOptions& options)
    {
        RenderFrameHeaderV5 header;
        header.sequence = options.sequence;
        header.requiredSceneRevision = 1;
        header.worldRevision = 1;
        header.temporalEpoch = options.temporalEpoch;
        header.viewFamilyId = options.familyId;
        header.surfaceGeneration = options.surfaceGeneration;
        header.configurationRevision = options.configurationRevision;
        header.formatRevision = 1;
        header.simulationTick = options.sequence - 1;
        header.deterministicSeed =
            0x243f6a88U ^ static_cast<uint32>(options.sequence);
        header.outputWidth = options.width;
        header.outputHeight = options.height;

        RenderViewSnapshot view;
        view.identity = {
            .sceneRuntimeId = 11,
            .cameraEntityPacked = options.cameraEntityPacked,
            .subViewIndex = 0,
            .role = ViewRole::Main,
        };
        view.cameraCutRevision = options.cameraCutRevision;
        view.viewportWidth = header.outputWidth;
        view.viewportHeight = header.outputHeight;
        view.absoluteTime = static_cast<float64>(options.sequence - 1) / 60.0;
        view.deltaTime = 1.0f / 60.0f;

        return RenderFramePacketV5::Create(
            header,
            view,
            RenderFrameSettings{},
            RenderFrameCaptureRequest{},
            CompleteDiagnostics());
    }

    [[nodiscard]] FrameOptions MakeOptions(uint64 sequence)
    {
        FrameOptions options;
        options.sequence = sequence;
        return options;
    }

    TEST(RenderViewHistoryValidation, IrradianceRecoveryFadesWithoutRearmingAtSaturation)
    {
        using Recovery = IrradianceRecovery;
        EXPECT_EQ(Recovery::NextAge(0, true), 1u);
        EXPECT_EQ(Recovery::NextAge(Recovery::RVX_STEADY, false), 1u);
        EXPECT_EQ(Recovery::NextAge(std::numeric_limits<uint32>::max(), true), Recovery::RVX_STEADY);
        uint32 age = 0;
        for (uint32 frame = 1; frame <= 32; ++frame)
        {
            const auto previous = Recovery::Steps(age);
            age = Recovery::NextAge(age, frame > 1);
            const auto steps = Recovery::Steps(age);
            EXPECT_EQ(age, frame < 17 ? frame : 17u);
            for (uint32 i = 0; i < steps.size(); ++i)
            {
                const auto& step = steps[i];
                if (frame > (16u >> i))
                {
                    EXPECT_EQ(step.spacing, 0u);
                    EXPECT_EQ(step.control, 0u);
                    EXPECT_EQ(step.name, nullptr);
                    continue;
                }
                EXPECT_EQ(step.spacing, 4u << i);
                EXPECT_EQ(step.control & 255u, 3u);
                EXPECT_GT(step.control >> 8u, 0u);
                EXPECT_TRUE(step.copyable);
                ASSERT_NE(step.name, nullptr);
                if (frame == 1)
                    EXPECT_EQ(step.control >> 8u, 255u);
                else
                    EXPECT_LT(step.control, previous[i].control);
            }
        }
    }

    TEST(RenderViewHistoryValidation, CoatRejectsInvalidOrDiscontinuousInputs)
    {
        const auto first = MakeFrame(MakeOptions(10));
        const auto next = MakeFrame(MakeOptions(11));
        ASSERT_NE(first,nullptr);
        ASSERT_NE(next,nullptr);
        CoatHistoryFrame a;
        a.identity = first->GetHistoryIdentity();
        a.materials = 0x314u;
        a.exposureConfiguration = 0x57u;
        a.policy = CoatSettings{}.Key();
        CoatHistoryFrame b = a;
        b.identity = next->GetHistoryIdentity();
        const auto matches = [&a](const CoatHistoryFrame& current)
        {
            return SelectCoatReprojection(a,current,true,a.jittered).valid;
        };
        ASSERT_TRUE(matches(b));
        EXPECT_FALSE(SelectCoatReprojection(a,b,false,a.jittered).valid);
        EXPECT_FALSE(SelectCoatReprojection(a,b,true,Mat4(0.0f)).valid);
        const auto reject = [&](auto mutate)
        {
            auto changed = b;
            mutate(changed);
            EXPECT_FALSE(matches(changed));
        };
        reject([](auto& v) { ++v.identity.cameraCutRevision; });
        reject([](auto& v) { ++v.identity.view.cameraEntityPacked; });
        reject([](auto& v) { ++v.identity.temporalEpoch; });
        reject([](auto& v) { ++v.identity.extent.width; });
        reject([](auto& v) { ++v.identity.previousFrame.frameSequence; });
        reject([](auto& v) { ++v.identity.previousFrame.sceneRevision; });
        reject([](auto& v) { ++v.identity.previousFrame.configurationRevision; });
        reject([](auto& v) { ++v.identity.surfaceGeneration; ++v.identity.previousFrame.surfaceGeneration; });
        reject([](auto& v) { ++v.materials; });
        reject([](auto& v) { ++v.resources; });
        reject([](auto& v) { ++v.environment; });
        reject([](auto& v) { ++v.environmentScale; });
        reject([](auto& v) { ++v.exposureConfiguration; });
        reject([](auto& v) { ++v.policy; });
        reject([](auto& v) { v.jittered = Mat4(0.0f); });
        reject([](auto& v) { v.eye.x = std::numeric_limits<float32>::infinity(); });
        reject([](auto& v) { v.depthProjection.w = std::numeric_limits<float32>::quiet_NaN(); });
        EXPECT_TRUE(matches(b));
    }

    TEST(RenderViewHistoryValidation, CoatProjectsTheSameRasterPointAndCurrentEyeIntoPriorClip)
    {
        const auto first = MakeFrame(MakeOptions(12));
        const auto second = MakeFrame(MakeOptions(13));
        ASSERT_NE(first,nullptr);
        ASSERT_NE(second,nullptr);
        CoatHistoryFrame a;
        a.identity = first->GetHistoryIdentity();
        a.materials = 23;
        a.exposureConfiguration = 17;
        a.jittered = Mat4(1.0f);
        a.jittered[2] = Vec4(-0.00032f,0.00041f,-1.0001f,-1.0f);
        a.jittered[3] = Vec4(0.0f,0.0f,-0.01f,0.0f);
        auto b = a;
        b.identity = second->GetHistoryIdentity();
        b.eye = Vec3(.125f,.25f,0.0f);
        b.jittered[2].x = .00037f;
        b.jittered[2].y = .00027f;
        b.jittered[3].x = -b.eye.x;
        b.jittered[3].y = -b.eye.y;
        const auto projected = SelectCoatReprojection(a,b,true,a.jittered);
        ASSERT_TRUE(projected.valid);
        const Vec4 p(.42f,.39f,-20.0f,1.0f);
        // The shader receives normalized raster coordinates and device Z.
        // Absolute clip-space error scales with w even for the same pixel.
        const auto current = b.jittered * p;
        const auto prior = a.jittered * p;
        const auto replay = projected.currentToPrevious * (current / current.w);
        const auto predicted = replay / replay.w;
        const auto expected = prior / prior.w;
        ASSERT_GT(replay.w,0.0f);
        EXPECT_LT(std::abs(predicted.x-expected.x)*1280.0f,1.0f/256.0f);
        EXPECT_LT(std::abs(predicted.y-expected.y)*720.0f,1.0f/256.0f);
        EXPECT_FLOAT_EQ(predicted.z,expected.z);
        for (int axis = 0; axis < 4; ++axis)
        {
            EXPECT_FLOAT_EQ(projected.previousEyeClip[axis], (a.jittered * Vec4(b.eye,1.0f))[axis]);
        }
    }

    TEST(RenderViewHistoryValidation, CoatSettingsKeepModesAndBudgetsDistinct)
    {
        for (uint32 mode=0; mode<=4; ++mode)
            for (uint32 count=0; count<=17; ++count)
                for (const bool adaptive : {false,true})
                {
                    const CoatSettings s{static_cast<CoatFilterMode>(mode),count,adaptive};
                    const bool supported = count==1 || count==2 || count==4 || count==8 || count==16;
                    EXPECT_EQ(s.IsValid(),supported && (adaptive ? mode==3 : mode<=3));
                    if (s.IsValid())
                    {
                        EXPECT_EQ(s.Key() & 255u, mode);
                        EXPECT_EQ((s.Key() >> 8u) & 255u, count);
                        EXPECT_EQ(s.Key() >> 16u, uint32(adaptive));
                    }
                }
    }

    TEST(RenderViewHistoryValidation,
         OnlyMatchingPresentedCandidateAdvancesCommittedHistory)
    {
        RenderViewHistoryCoordinator coordinator;
        const auto first = MakeFrame(MakeOptions(1));
        ASSERT_NE(first, nullptr);

        const RenderHistoryAvailability firstDecision =
            coordinator.Evaluate(*first, true);
        EXPECT_FALSE(firstDecision.available);
        EXPECT_TRUE(HasRenderHistoryResetReason(
            firstDecision.resetReasons, RenderHistoryResetReason::FirstFrame));
        EXPECT_TRUE(coordinator.CanCommitPresented(first->GetHistoryIdentity()));
        EXPECT_TRUE(coordinator.CommitPresented(first->GetHistoryIdentity()));

        FrameOptions cutOptions = MakeOptions(2);
        cutOptions.cameraCutRevision = 2;
        cutOptions.temporalEpoch = 2;
        const auto cutCandidate = MakeFrame(cutOptions);
        ASSERT_NE(cutCandidate, nullptr);
        const RenderHistoryAvailability cutDecision =
            coordinator.Evaluate(*cutCandidate, true);
        EXPECT_TRUE(HasRenderHistoryResetReason(
            cutDecision.resetReasons, RenderHistoryResetReason::CameraCut));
        RenderViewHistoryIdentity mismatched = cutCandidate->GetHistoryIdentity();
        ++mismatched.temporalEpoch;
        EXPECT_FALSE(coordinator.CanCommitPresented(mismatched));
        // A failed preflight must leave the exact candidate untouched for the
        // caller to abandon explicitly; it must not advance presentation.
        EXPECT_TRUE(coordinator.CanCommitPresented(
            cutCandidate->GetHistoryIdentity()));
        coordinator.Abandon(cutCandidate->GetHistoryIdentity());

        const auto compatible = MakeFrame(MakeOptions(3));
        ASSERT_NE(compatible, nullptr);
        const RenderHistoryAvailability compatibleDecision =
            coordinator.Evaluate(*compatible, true);
        EXPECT_FALSE(compatibleDecision.available);
        EXPECT_TRUE(HasRenderHistoryResetReason(
            compatibleDecision.resetReasons,
            RenderHistoryResetReason::SceneDiscontinuity));
        EXPECT_EQ(coordinator.GetLastPresentedIdentity()->previousFrame.frameSequence,
                  1U);
        EXPECT_TRUE(
            coordinator.CanCommitPresented(compatible->GetHistoryIdentity()));
        EXPECT_TRUE(
            coordinator.CommitPresented(compatible->GetHistoryIdentity()));
        EXPECT_EQ(coordinator.GetLastPresentedIdentity()->previousFrame.frameSequence,
                  3U);
    }

TEST(RenderViewHistoryValidation,
     PendingResetAndMissingResourceRemainFailClosedUntilPresentation)
    {
        RenderViewHistoryCoordinator coordinator;
        const auto first = MakeFrame(MakeOptions(1));
        ASSERT_NE(first, nullptr);
        EXPECT_FALSE(coordinator.Evaluate(*first, true).available);
        EXPECT_TRUE(coordinator.CommitPresented(first->GetHistoryIdentity()));

        coordinator.RequestReset(RenderHistoryResetReason::Resize);
        const auto abandoned = MakeFrame(MakeOptions(2));
        ASSERT_NE(abandoned, nullptr);
        RenderHistoryAvailability decision = coordinator.Evaluate(*abandoned, true);
        EXPECT_TRUE(HasRenderHistoryResetReason(
            decision.resetReasons, RenderHistoryResetReason::Resize));
        coordinator.Abandon(abandoned->GetHistoryIdentity());

        const auto presented = MakeFrame(MakeOptions(3));
        ASSERT_NE(presented, nullptr);
        decision = coordinator.Evaluate(*presented, true);
        EXPECT_TRUE(HasRenderHistoryResetReason(
            decision.resetReasons, RenderHistoryResetReason::Resize));
        EXPECT_TRUE(
            coordinator.CommitPresented(presented->GetHistoryIdentity()));

        const auto noResource = MakeFrame(MakeOptions(4));
        ASSERT_NE(noResource, nullptr);
        decision = coordinator.Evaluate(*noResource, false);
        EXPECT_FALSE(decision.available);
        EXPECT_TRUE(HasRenderHistoryResetReason(
            decision.resetReasons,
            RenderHistoryResetReason::HistoryUnavailable));
        EXPECT_FALSE(coordinator.CommitPresented(first->GetHistoryIdentity()));
}

TEST(RenderViewHistoryValidation,
     ResetRequestedAfterEvaluationIsNotConsumedByThatPresentation)
{
    RenderViewHistoryCoordinator coordinator;
    const auto first = MakeFrame({.sequence = 1});
    ASSERT_NE(first, nullptr);
    const RenderHistoryAvailability firstDecision =
        coordinator.Evaluate(*first, false);
    ASSERT_TRUE(coordinator.CommitPresented(firstDecision.identity));

    const auto second = MakeFrame({.sequence = 2});
    ASSERT_NE(second, nullptr);
    const RenderHistoryAvailability secondDecision =
        coordinator.Evaluate(*second, true);
    ASSERT_TRUE(secondDecision.available);

    coordinator.RequestReset(RenderHistoryResetReason::CameraCut);
    ASSERT_TRUE(coordinator.CommitPresented(secondDecision.identity));
    EXPECT_TRUE(coordinator.HasPendingReset());

    const auto third = MakeFrame({.sequence = 3});
    ASSERT_NE(third, nullptr);
    const RenderHistoryAvailability thirdDecision =
        coordinator.Evaluate(*third, true);
    EXPECT_FALSE(thirdDecision.available);
    EXPECT_TRUE(HasRenderHistoryResetReason(
        thirdDecision.resetReasons, RenderHistoryResetReason::CameraCut));
    ASSERT_TRUE(coordinator.CommitPresented(thirdDecision.identity));
    EXPECT_FALSE(coordinator.HasPendingReset());
}

    TEST(RenderViewHistoryValidation,
         SubmissionWithoutPresentationAndAbandonedCandidatesDoNotAdvanceHistory)
    {
        RenderViewHistoryCoordinator coordinator;
        const auto submittedOnly = MakeFrame(MakeOptions(1));
        ASSERT_NE(submittedOnly, nullptr);
        EXPECT_FALSE(coordinator.Evaluate(*submittedOnly, true).available);

        // Submission does not have a coordinator API. Until the presentation
        // boundary calls CommitPresented(), the next candidate remains a first
        // frame and cannot borrow the submitted-only candidate's identity.
        const auto replacement = MakeFrame(MakeOptions(2));
        ASSERT_NE(replacement, nullptr);
        const RenderHistoryAvailability replacementDecision =
            coordinator.Evaluate(*replacement, true);
        EXPECT_FALSE(replacementDecision.available);
        EXPECT_TRUE(HasRenderHistoryResetReason(
            replacementDecision.resetReasons, RenderHistoryResetReason::FirstFrame));
        EXPECT_FALSE(
            coordinator.CommitPresented(submittedOnly->GetHistoryIdentity()));
        EXPECT_TRUE(
            coordinator.CommitPresented(replacement->GetHistoryIdentity()));

        const auto abandoned = MakeFrame(MakeOptions(3));
        ASSERT_NE(abandoned, nullptr);
        EXPECT_TRUE(coordinator.Evaluate(*abandoned, true).available);
        coordinator.Abandon(abandoned->GetHistoryIdentity());

        const auto successor = MakeFrame(MakeOptions(4));
        ASSERT_NE(successor, nullptr);
        const RenderHistoryAvailability successorDecision =
            coordinator.Evaluate(*successor, true);
        EXPECT_FALSE(successorDecision.available);
        EXPECT_TRUE(HasRenderHistoryResetReason(
            successorDecision.resetReasons,
            RenderHistoryResetReason::SceneDiscontinuity));
        EXPECT_TRUE(
            coordinator.CommitPresented(successor->GetHistoryIdentity()));
    }

    TEST(RenderViewHistoryValidation,
         ForwardSequenceGapResetsHistoryOnlyAtGapBoundary)
    {
        RenderViewHistoryCoordinator coordinator;
        const auto first = MakeFrame(MakeOptions(1));
        ASSERT_NE(first, nullptr);
        ASSERT_TRUE(coordinator.CommitPresented(
            coordinator.Evaluate(*first, true).identity));

        const RenderOutputExtent extent{320, 180};
        EXPECT_EQ(MakeRenderTemporalJitter(1, extent),
                  MakeRenderTemporalJitter(9, extent));

        const auto skipped = MakeFrame(MakeOptions(9));
        ASSERT_NE(skipped, nullptr);
        const RenderHistoryAvailability skippedDecision =
            coordinator.Evaluate(*skipped, true);
        EXPECT_FALSE(skippedDecision.available);
        EXPECT_TRUE(HasRenderHistoryResetReason(
            skippedDecision.resetReasons,
            RenderHistoryResetReason::SceneDiscontinuity));
        ASSERT_TRUE(coordinator.CommitPresented(skippedDecision.identity));

        const auto contiguous = MakeFrame(MakeOptions(10));
        ASSERT_NE(contiguous, nullptr);
        const RenderHistoryAvailability contiguousDecision =
            coordinator.Evaluate(*contiguous, true);
        EXPECT_TRUE(contiguousDecision.available);
        EXPECT_EQ(contiguousDecision.resetReasons,
                  RenderHistoryResetReason::None);
    }

    TEST(RenderViewHistoryValidation,
         PresentedHistoryRejectsCameraSurfaceResizeAndConfigurationChanges)
    {
        const auto assertReason = [](FrameOptions candidateOptions,
                                     RenderHistoryResetReason expectedReason)
        {
            RenderViewHistoryCoordinator coordinator;
            const auto baseline = MakeFrame(MakeOptions(1));
            ASSERT_NE(baseline, nullptr);
            ASSERT_TRUE(coordinator.CommitPresented(
                coordinator.Evaluate(*baseline, true).identity));

            const auto candidate = MakeFrame(candidateOptions);
            ASSERT_NE(candidate, nullptr);
            const RenderHistoryAvailability decision =
                coordinator.Evaluate(*candidate, true);
            EXPECT_FALSE(decision.available);
            EXPECT_TRUE(HasRenderHistoryResetReason(
                decision.resetReasons, expectedReason));
        };

        FrameOptions cameraCut = MakeOptions(2);
        cameraCut.cameraCutRevision = 2;
        assertReason(cameraCut, RenderHistoryResetReason::CameraCut);

        FrameOptions resized = MakeOptions(2);
        resized.width = 640;
        assertReason(resized, RenderHistoryResetReason::Resize);

        FrameOptions surfaceChanged = MakeOptions(2);
        surfaceChanged.surfaceGeneration = 2;
        assertReason(surfaceChanged, RenderHistoryResetReason::SurfaceChanged);

        FrameOptions configurationChanged = MakeOptions(2);
        configurationChanged.configurationRevision = 2;
        assertReason(configurationChanged,
                     RenderHistoryResetReason::ConfigurationChanged);
    }

    TEST(RenderViewHistoryValidation,
         HistoryCannotCrossViewOrViewFamilyBoundaries)
    {
        const auto assertReason = [](FrameOptions candidateOptions,
                                     RenderHistoryResetReason expectedReason)
        {
            RenderViewHistoryCoordinator coordinator;
            const auto baseline = MakeFrame(MakeOptions(1));
            ASSERT_NE(baseline, nullptr);
            ASSERT_TRUE(coordinator.CommitPresented(
                coordinator.Evaluate(*baseline, true).identity));

            const auto candidate = MakeFrame(candidateOptions);
            ASSERT_NE(candidate, nullptr);
            const RenderHistoryAvailability decision =
                coordinator.Evaluate(*candidate, true);
            EXPECT_FALSE(decision.available);
            EXPECT_TRUE(HasRenderHistoryResetReason(
                decision.resetReasons, expectedReason));
        };

        FrameOptions differentView = MakeOptions(2);
        differentView.cameraEntityPacked = 0x0000000500000004ULL;
        assertReason(differentView, RenderHistoryResetReason::ViewChanged);

        FrameOptions differentFamily = MakeOptions(2);
        differentFamily.familyId = 2;
        assertReason(differentFamily,
                     RenderHistoryResetReason::ViewFamilyChanged);
    }
} // namespace
} // namespace RVX
