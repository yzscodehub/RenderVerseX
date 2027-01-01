#include "RenderContracts/RenderWorkBudget.h"
#include "Resources/RenderResourceRegistry.h"
#include "Resources/RenderRetirementQueue.h"
#include "Runtime/RenderResourceStatusTable.h"

#include <gtest/gtest.h>

#include <memory>
#include <utility>

namespace RVX::Tests
{
    namespace
    {
        class RenderWorkRetirementValidation : public ::testing::Test
        {
        protected:
            using State = RenderResourcePublicState;
            using Operation = RenderResourceContentOperation;

            void SetUp() override
            {
                // Deliberately unbound: attempts to retire real objects must
                // fail without surrendering registry ownership or charges.
                ASSERT_TRUE(registry.Initialize(&table, &queue));
                ASSERT_TRUE(table.CompareExchange({1, 0}, {0, State::Released},
                                                  {1, State::Reserved}, RenderStatusWriter::Update));
                ASSERT_TRUE(Transition(State::Reserved, State::UploadQueued, RenderStatusWriter::Update));
                ASSERT_TRUE(Transition(State::UploadQueued, State::Uploading, RenderStatusWriter::Render));
            }

            void TearDown() override
            {
                registry.Shutdown();
                EXPECT_EQ(budget.GetSnapshot().activeLeases, 0u);
                EXPECT_EQ(budget.GetSnapshot().used, RenderWorkBytes{});
            }

            bool Transition(State from, State to, RenderStatusWriter writer)
            {
                return table.CompareExchange(handle, {1, from}, {1, to}, writer);
            }

            std::shared_ptr<RenderWorkLease> Acquire(RenderWorkBytes bytes)
            {
                auto lease = std::make_shared<RenderWorkLease>();
                EXPECT_EQ(budget.TryAcquire(RenderWorkClass::Texture, bytes, *lease),
                          RenderBudgetResult::Accepted);
                return lease;
            }

            void BeginReplacement()
            {
                ASSERT_TRUE(registry.BeginPending(handle, RenderResourceKind::Material, {}, Operation::Create, 1));
                ASSERT_TRUE(registry.SetPendingDeviceLease(handle, Acquire({.resident = 64})));
                ASSERT_TRUE(registry.AddPendingMaterialSampler(handle, RHISamplerRef(new RHISampler())));
                ASSERT_TRUE(registry.Commit(handle));
                ASSERT_TRUE(Transition(State::Uploading, State::GPUReady, RenderStatusWriter::Render));
                ASSERT_TRUE(Transition(State::GPUReady, State::ReplacementQueued, RenderStatusWriter::Update));
                ASSERT_TRUE(Transition(State::ReplacementQueued, State::Replacing, RenderStatusWriter::Render));
                ASSERT_TRUE(registry.BeginPending(handle, RenderResourceKind::Material, {}, Operation::Replace, 2));
                ASSERT_TRUE(registry.SetPendingDeviceLease(handle, Acquire({.resident = 96})));
            }

            const RenderResourceHandle handle{1, 1};
            RenderResourceStatusTable table{1024};
            RenderRetirementQueue queue;
            RenderResourceRegistry registry;
            RenderWorkBudget budget;
        };

        TEST_F(RenderWorkRetirementValidation, OnlyOneExclusiveResidentChargeForTheExactPendingGeneration)
        {
            EXPECT_FALSE(registry.SetPendingDeviceLease(handle, Acquire({.resident = 1})));
            ASSERT_TRUE(registry.BeginPending(handle, RenderResourceKind::Mesh, {}));
            EXPECT_FALSE(registry.SetPendingDeviceLease({1, 2}, Acquire({.resident = 1})));
            EXPECT_FALSE(registry.SetPendingDeviceLease(handle, nullptr));
            EXPECT_FALSE(registry.SetPendingDeviceLease(handle, std::make_shared<RenderWorkLease>()));
            for (const auto bytes : {RenderWorkBytes{.staging = 3}, RenderWorkBytes{.retiring = 4},
                                     RenderWorkBytes{.io = 1, .resident = 8},
                                     RenderWorkBytes{.decoded = 2, .resident = 8},
                                     RenderWorkBytes{.queued = 1, .resident = 8},
                                     RenderWorkBytes{.staging = 1, .resident = 8},
                                     RenderWorkBytes{.resident = 8, .retiring = 1}})
                EXPECT_FALSE(registry.SetPendingDeviceLease(handle, Acquire(bytes)));
            EXPECT_EQ(budget.GetSnapshot().used, RenderWorkBytes{});

            auto lease = Acquire({.resident = 32});
            EXPECT_FALSE(registry.SetPendingDeviceLease(handle, lease));
            ASSERT_TRUE(registry.SetPendingDeviceLease(handle, std::move(lease)));
            EXPECT_FALSE(registry.SetPendingDeviceLease(handle, Acquire({.resident = 64})));
            EXPECT_EQ(registry.GetCommittedDeviceBytes(handle), 0u);
            EXPECT_EQ(budget.GetSnapshot().used.resident, 32u);
            ASSERT_TRUE(registry.RetirePending(handle));
            EXPECT_EQ(budget.GetSnapshot().used, RenderWorkBytes{});
            EXPECT_FALSE(registry.HasExactEntry(handle));
        }

        TEST_F(RenderWorkRetirementValidation, InvalidatedPendingCannotPublishOrDebitANewEpoch)
        {
            ASSERT_TRUE(registry.BeginPending(handle, RenderResourceKind::Texture, {}));
            auto stale = Acquire({.resident = 42});
            budget.Invalidate();
            EXPECT_FALSE(registry.SetPendingDeviceLease(handle, std::move(stale)));
            ASSERT_TRUE(registry.SetPendingDeviceLease(handle, Acquire({.resident = 64})));
            budget.Invalidate();
            auto current = Acquire({.resident = 17});
            EXPECT_FALSE(registry.Commit(handle));
            EXPECT_TRUE(registry.HasPending(handle));
            ASSERT_TRUE(registry.RetirePending(handle));
            EXPECT_EQ(budget.GetSnapshot().used.resident, 17u);
            EXPECT_TRUE(current->IsValid());
        }

        TEST_F(RenderWorkRetirementValidation, CancelBeforeAllocationPreservesCommittedGeneration)
        {
            ASSERT_NO_FATAL_FAILURE(BeginReplacement());
            const uint64 revision = registry.GetContentRevision(handle);
            EXPECT_EQ(budget.GetSnapshot().used.resident, 160u);
            EXPECT_EQ(registry.GetCommittedDeviceBytes(handle), 64u);
            EXPECT_EQ(registry.GetCommittedDeviceBytes({1, 2}), 0u);
            ASSERT_TRUE(registry.RetirePending(handle));
            EXPECT_FALSE(registry.HasPending(handle));
            EXPECT_EQ(registry.GetCommittedSourceRevision(handle), 1u);
            EXPECT_EQ(registry.GetContentRevision(handle), revision);
            EXPECT_EQ(registry.GetCommittedDeviceBytes(handle), 64u);
            EXPECT_EQ(budget.GetSnapshot().used.resident, 64u);
            EXPECT_EQ(budget.GetSnapshot().activeLeases, 1u);
        }

        TEST_F(RenderWorkRetirementValidation, RejectedEnqueuePreservesBothPayloadsAndReservations)
        {
            ASSERT_NO_FATAL_FAILURE(BeginReplacement());
            ASSERT_TRUE(registry.AddPendingMaterialSampler(handle, RHISamplerRef(new RHISampler())));
            const auto* original = registry.ResolveMaterial(handle);
            ASSERT_NE(original, nullptr);
            ASSERT_EQ(original->samplers.size(), 1u);
            const auto* sampler = original->samplers[0].Get();
            const uint64 revision = registry.GetContentRevision(handle);
            EXPECT_FALSE(registry.Commit(handle));
            EXPECT_FALSE(registry.RetirePending(handle));
            EXPECT_FALSE(registry.Release(handle));
            ASSERT_EQ(registry.ResolveMaterial(handle), original);
            EXPECT_EQ(original->samplers[0].Get(), sampler);
            EXPECT_EQ(registry.GetCommittedSourceRevision(handle), 1u);
            EXPECT_EQ(registry.GetPendingSourceRevision(handle), 2u);
            EXPECT_EQ(registry.GetContentRevision(handle), revision);
            EXPECT_EQ(registry.GetCommittedDeviceBytes(handle), 64u);
            EXPECT_EQ(budget.GetSnapshot().used.resident, 160u);
            EXPECT_EQ(budget.GetSnapshot().activeLeases, 2u);
            EXPECT_EQ(budget.GetSnapshot().peak.retiring, 0u);
        }
    }
}
