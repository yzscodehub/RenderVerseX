#include "AI/AISubsystem.h"
#include "AI/BehaviorTree/BTTask.h"
#include "AI/BehaviorTree/BehaviorTree.h"
#include "Core/Log.h"

#include <gtest/gtest.h>

#include <memory>

namespace RVX::AI
{
    namespace
    {
        class BehaviorTreeValidation : public ::testing::Test
        {
        protected:
            static void SetUpTestSuite() { Log::Initialize(); }
            static void TearDownTestSuite() { Log::Shutdown(); }
        };
    }

    TEST_F(BehaviorTreeValidation, TemplateCloneReportsUnsupported)
    {
        BehaviorTree tree("Patrol");
        const auto root = std::make_shared<BTSuccessTask>();
        tree.SetRoot(root);
        tree.GetBlackboard()->SetValue<int32>("Signal", 19);

        EXPECT_EQ(tree.Clone(), nullptr);
        EXPECT_EQ(tree.GetRoot(), root.get());
        EXPECT_EQ(tree.FindNode(root->GetNodeId()), root.get());
        EXPECT_EQ(tree.GetBlackboard()->GetValue<int32>("Signal").value_or(-1), 19);
        EXPECT_EQ(tree.Tick(1, 0.1f), BTStatus::Success);
    }

    TEST_F(BehaviorTreeValidation, BehaviorTemplateNeverReportsEmptySuccess)
    {
        AISubsystem ai;
        const auto patrol = std::make_shared<BehaviorTree>("Patrol");
        patrol->SetRoot(std::make_shared<BTSuccessTask>());
        ai.RegisterBehaviorTree("Patrol", patrol);
        ai.RegisterBehaviorTree("Empty", std::make_shared<BehaviorTree>("Empty"));

        EXPECT_EQ(ai.CreateBehaviorTreeInstance(101, "Patrol"), nullptr);
        EXPECT_EQ(ai.CreateBehaviorTreeInstance(202, "Patrol"), nullptr);
        EXPECT_EQ(ai.CreateBehaviorTreeInstance(303, "Empty"), nullptr);
        EXPECT_EQ(ai.CreateBehaviorTreeInstance(404, "Unknown"), nullptr);
        EXPECT_EQ(ai.GetBehaviorTree(101), nullptr);
        EXPECT_EQ(ai.GetBehaviorTree(202), nullptr);
        EXPECT_EQ(ai.GetBehaviorTree(303), nullptr);
        EXPECT_EQ(ai.GetBehaviorTree(404), nullptr);
        EXPECT_EQ(patrol->Tick(101, 0.1f), BTStatus::Success);
    }

    TEST_F(BehaviorTreeValidation, IndependentTreesRetainTheirOwnState)
    {
        BehaviorTree first("First");
        BehaviorTree second("Second");
        first.SetRoot(std::make_shared<BTWaitTask>(0.25f));
        second.SetRoot(std::make_shared<BTWaitTask>(0.25f));
        first.GetBlackboard()->SetValue<int32>("Signal", 10);
        second.GetBlackboard()->SetValue<int32>("Signal", 20);

        EXPECT_EQ(first.Tick(101, 0.125f), BTStatus::Running);
        EXPECT_FALSE(second.IsRunning());
        EXPECT_EQ(second.Tick(202, 0.125f), BTStatus::Running);
        EXPECT_EQ(first.Tick(101, 0.125f), BTStatus::Success);
        EXPECT_TRUE(second.IsRunning());
        EXPECT_EQ(second.Tick(202, 0.125f), BTStatus::Success);
        EXPECT_EQ(first.GetBlackboard()->GetValue<int32>("Signal").value_or(-1), 10);
        EXPECT_EQ(second.GetBlackboard()->GetValue<int32>("Signal").value_or(-1), 20);
    }
} // namespace RVX::AI
