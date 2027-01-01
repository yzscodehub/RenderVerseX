#include "RenderContracts/RenderWorkBudget.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <latch>
#include <limits>
#include <thread>
#include <type_traits>
#include <utility>

namespace RVX
{
    namespace
    {
        using Result = RenderBudgetResult;
        using Kind = RenderWorkClass;

        static_assert(!std::is_copy_constructible_v<RenderWorkBudget>);
        static_assert(!std::is_copy_constructible_v<RenderWorkLease>);
        static_assert(!std::is_copy_assignable_v<RenderWorkLease>);
        static_assert(std::is_nothrow_move_constructible_v<RenderWorkLease>);
        static_assert(std::is_nothrow_move_assignable_v<RenderWorkLease>);

        TEST(RenderWorkBudgetValidation, RejectsInvalidOrOccupiedOutputWithoutChangingItsOwner)
        {
            RenderWorkBudget first;
            RenderWorkBudget second;
            RenderWorkLease lease;
            EXPECT_FALSE(lease.IsValid());
            EXPECT_EQ(lease.TryResize({.io = 1}), Result::Invalid);
            EXPECT_EQ(first.TryAcquire(Kind::Count, {.io = 1}, lease), Result::Invalid);
            EXPECT_EQ(first.TryAcquire(static_cast<Kind>(255), {.io = 1}, lease), Result::Invalid);
            EXPECT_EQ(first.TryAcquire(Kind::Lighting, {}, lease), Result::Invalid);
            ASSERT_EQ(first.TryAcquire(Kind::Texture, {.decoded = 3}, lease), Result::Accepted);
            EXPECT_EQ(second.TryAcquire(Kind::Shadow, {.decoded = 4}, lease), Result::Invalid);
            EXPECT_EQ(lease.GetBytes().decoded, 3u);
            EXPECT_EQ(first.GetSnapshot().activeLeases, 1u);
            EXPECT_EQ(second.GetSnapshot().peak, RenderWorkBytes{});
        }

        TEST(RenderWorkBudgetValidation, DistinguishesSingleRequestLimitsFromContentionAndRollsBack)
        {
            RenderWorkBudget budget({.io = 8, .decoded = 7, .queued = 6, .staging = 5, .device = 10});
            RenderWorkLease first, second;
            const RenderWorkBytes original{.io = 4, .decoded = 4, .queued = 3, .staging = 2, .resident = 3};
            ASSERT_EQ(budget.TryAcquire(Kind::Geometry, original, first), Result::Accepted);
            for (RenderWorkBytes bytes : {RenderWorkBytes{.io = 5}, RenderWorkBytes{.decoded = 4},
                                          RenderWorkBytes{.queued = 4}, RenderWorkBytes{.staging = 4},
                                          RenderWorkBytes{.retiring = 6}})
            {
                EXPECT_EQ(budget.TryAcquire(Kind::Lighting, bytes, second), Result::Busy);
                EXPECT_FALSE(second.IsValid());
            }
            EXPECT_EQ(budget.TryAcquire(Kind::Shadow, {.io = 5, .queued = 7}, second), Result::TooLarge);
            EXPECT_EQ(budget.TryAcquire(Kind::Shadow, {.staging = 6}, second), Result::TooLarge);
            EXPECT_EQ(first.TryResize({.staging = 4, .resident = 6, .retiring = 1}), Result::TooLarge);
            EXPECT_EQ(first.GetBytes(), original);
            EXPECT_EQ(budget.GetSnapshot().peak, original);
            ASSERT_EQ(budget.TryAcquire(Kind::Shadow, {.resident = 5}, second), Result::Accepted);
            EXPECT_EQ(first.TryResize({.resident = 6}), Result::Busy);
            const auto snapshot = budget.GetSnapshot();
            EXPECT_EQ(snapshot.byClass[static_cast<std::size_t>(Kind::Geometry)], original);
            EXPECT_EQ(snapshot.byClass[static_cast<std::size_t>(Kind::Shadow)].resident, 5u);
            EXPECT_EQ(snapshot.used.resident, 8u);
            EXPECT_EQ(snapshot.used.io, 4u);
            EXPECT_EQ(snapshot.activeLeases, 2u);
        }

        TEST(RenderWorkBudgetValidation, ZeroLimitsRejectEveryNonemptyCharge)
        {
            RenderWorkBudget budget({0, 0, 0, 0, 0});
            RenderWorkLease lease;
            for (RenderWorkBytes bytes : {RenderWorkBytes{.io = 1}, RenderWorkBytes{.decoded = 1},
                                          RenderWorkBytes{.queued = 1}, RenderWorkBytes{.staging = 1},
                                          RenderWorkBytes{.resident = 1}, RenderWorkBytes{.retiring = 1}})
                EXPECT_EQ(budget.TryAcquire(Kind::Texture, bytes, lease), Result::TooLarge);
            EXPECT_EQ(budget.GetSnapshot().activeLeases, 0u);
        }

        TEST(RenderWorkBudgetValidation, CannotWrapIndividualOrAggregateCharges)
        {
            constexpr uint64 maxBytes = (std::numeric_limits<uint64>::max)();
            RenderWorkBudget budget;
            RenderWorkLease first, second;
            EXPECT_EQ(budget.TryAcquire(Kind::Geometry, {.staging = maxBytes, .resident = 1}, first),
                      Result::Invalid);
            ASSERT_EQ(budget.TryAcquire(Kind::Lighting, {.io = maxBytes, .staging = 1, .resident = maxBytes - 1},
                                        first), Result::Accepted);
            EXPECT_EQ(first.TryResize({.resident = maxBytes, .retiring = 1}), Result::Invalid);
            EXPECT_EQ(budget.TryAcquire(Kind::Texture, {.io = 1}, second), Result::Busy);
            EXPECT_EQ(budget.TryAcquire(Kind::Shadow, {.retiring = 1}, second), Result::Busy);
            ASSERT_EQ(first.TryResize({.retiring = maxBytes}), Result::Accepted);
            EXPECT_EQ(budget.GetSnapshot().peakDevice, maxBytes);
            EXPECT_EQ(budget.GetSnapshot().used.retiring, maxBytes);
            first.Reset();
            EXPECT_EQ(budget.GetSnapshot().used, RenderWorkBytes{});
        }

        TEST(RenderWorkBudgetValidation, TighteningAllowsShrinkAndEqualCostRetirement)
        {
            RenderWorkBudget budget({.device = 12});
            RenderWorkLease lease, waiting;
            ASSERT_EQ(budget.TryAcquire(Kind::Geometry, {.staging = 4, .resident = 8}, lease), Result::Accepted);
            budget.SetLimits({.staging = 0, .device = 6});
            ASSERT_EQ(lease.TryResize({.resident = 8}), Result::Accepted);
            ASSERT_EQ(lease.TryResize({.retiring = 8}), Result::Accepted);
            EXPECT_EQ(lease.TryResize({.retiring = 9}), Result::TooLarge);
            EXPECT_EQ(budget.TryAcquire(Kind::Shadow, {.resident = 1}, waiting), Result::Busy);
            ASSERT_EQ(lease.TryResize({.retiring = 5}), Result::Accepted);
            ASSERT_EQ(budget.TryAcquire(Kind::Shadow, {.resident = 1}, waiting), Result::Accepted);
            const auto snapshot = budget.GetSnapshot();
            EXPECT_EQ(snapshot.peakDevice, 12u);
            EXPECT_EQ(snapshot.peak.staging, 4u);
            EXPECT_EQ(snapshot.peak.resident, 8u);
            EXPECT_EQ(snapshot.peak.retiring, 8u);
            EXPECT_EQ(snapshot.byClass[static_cast<std::size_t>(Kind::Geometry)].retiring, 5u);
            EXPECT_EQ(snapshot.used.resident, 1u);
            EXPECT_EQ(lease.TryResize({}), Result::Accepted);
            EXPECT_FALSE(lease.IsValid());
            EXPECT_EQ(budget.GetSnapshot().activeLeases, 1u);
        }

        TEST(RenderWorkBudgetValidation, MoveAssignmentRepaysDestinationAndLastLeaseOutlivesOwner)
        {
            RenderWorkBudget destination;
            RenderWorkLease lease;
            ASSERT_EQ(destination.TryAcquire(Kind::Lighting, {.resident = 9}, lease), Result::Accepted);
            {
                RenderWorkBudget source({.io = 10});
                RenderWorkLease original;
                ASSERT_EQ(source.TryAcquire(Kind::Texture, {.io = 10}, original), Result::Accepted);
                RenderWorkLease moved(std::move(original));
                EXPECT_FALSE(original.IsValid());
                lease = std::move(moved);
                EXPECT_FALSE(moved.IsValid());
                EXPECT_EQ(source.GetSnapshot().activeLeases, 1u);
                EXPECT_EQ(destination.GetSnapshot().activeLeases, 0u);
            }
            ASSERT_TRUE(lease.IsValid());
            EXPECT_EQ(lease.TryResize({.io = 11}), Result::TooLarge);
            EXPECT_EQ(lease.TryResize({.io = 4}), Result::Accepted);
            lease.Reset();
            lease.Reset();
            EXPECT_FALSE(lease.IsValid());
            EXPECT_EQ(lease.GetBytes(), RenderWorkBytes{});
        }

        TEST(RenderWorkBudgetValidation, LateWorkerCannotDebitOrResizeTheNewEpoch)
        {
            RenderWorkBudget budget({.device = 8});
            RenderWorkLease old, current;
            ASSERT_EQ(budget.TryAcquire(Kind::Geometry, {.resident = 8}, old), Result::Accepted);
            std::latch resume(1);
            Result result = Result::Invalid;
            bool valid = true;
            RenderWorkBytes bytes{};
            std::jthread worker([&, previous = std::move(old)]() mutable
            {
                resume.wait();
                valid = previous.IsValid();
                bytes = previous.GetBytes();
                result = previous.TryResize({.retiring = 8});
                previous.Reset();
            });
            budget.Invalidate();
            const auto reset = budget.GetSnapshot();
            const auto acquired = budget.TryAcquire(Kind::Geometry, {.resident = 3}, current);
            resume.count_down();
            worker.join();
            EXPECT_EQ(reset.epoch, 2u);
            EXPECT_EQ(reset.limits.device, 8u);
            EXPECT_EQ(reset.peak, RenderWorkBytes{});
            EXPECT_EQ(reset.peakDevice, 0u);
            EXPECT_FALSE(valid);
            EXPECT_EQ(bytes, RenderWorkBytes{});
            EXPECT_EQ(result, Result::Stale);
            EXPECT_EQ(acquired, Result::Accepted);
            EXPECT_EQ(budget.GetSnapshot().used.resident, 3u);
            EXPECT_EQ(budget.GetSnapshot().activeLeases, 1u);
        }

        TEST(RenderWorkBudgetValidation, ConcurrentClassesCompeteForOneRemainingReservation)
        {
            RenderWorkBudget budget({.device = 16});
            RenderWorkLease retained;
            ASSERT_EQ(budget.TryAcquire(Kind::Lighting, {.retiring = 12}, retained), Result::Accepted);
            constexpr std::size_t count = 8;
            std::array<RenderWorkLease, count> leases;
            std::array<Result, count> results{};
            std::latch start(count);
            {
                std::array<std::jthread, count> workers;
                for (std::size_t i = 0; i < count; ++i)
                    workers[i] = std::jthread([&, i]
                    {
                        start.arrive_and_wait();
                        const auto kind = static_cast<Kind>(i % static_cast<std::size_t>(Kind::Count));
                        results[i] = budget.TryAcquire(kind, {.staging = 1, .resident = 3}, leases[i]);
                    });
            }
            EXPECT_EQ(std::count(results.begin(), results.end(), Result::Accepted), 1);
            EXPECT_EQ(std::count(results.begin(), results.end(), Result::Busy), 7);
            EXPECT_EQ(budget.GetSnapshot().peakDevice, 16u);
            EXPECT_EQ(budget.GetSnapshot().activeLeases, 2u);
            for (auto& lease : leases)
                lease.Reset();
            EXPECT_EQ(budget.GetSnapshot().used, retained.GetBytes());
        }
    }
}
