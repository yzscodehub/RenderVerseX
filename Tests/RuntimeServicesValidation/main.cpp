#include "Core/Event/EventBus.h"
#include "Runtime/Input/InputSubsystem.h"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <functional>
#include <memory>
#include <string_view>
#include <utility>
#include <vector>

namespace RVX
{
    struct RuntimeServicesInputTestAccess
    {
        static void AttachGamepadBackend(InputSubsystem& input,
                                         std::unique_ptr<HAL::IGamepadBackend> backend)
        {
            input.m_gamepadBackend = std::move(backend);
        }
    };

    namespace
    {
        class ScriptedGamepadBackend final : public HAL::IGamepadBackend
        {
        public:
            bool connected = true;
            bool down = false;
            float leftX = 0.0f;

            void Poll(std::array<HAL::GamepadState, HAL::MAX_GAMEPADS>& states) override
            {
                auto& pad = states[0];
                pad.prevButtons = pad.buttons;
                pad.connected = connected;
                pad.buttons[HAL::GamepadButton::A] = connected && down;
                pad.axes[HAL::GamepadAxis::LeftX] = connected ? leftX : 0.0f;
            }

            bool SupportsVibration() const override { return false; }
            void SetVibration(int, const HAL::GamepadVibration&) override {}
            void StopVibration(int) override {}
        };

        struct PadSample
        {
            bool connected;
            bool down;
            float axis;
            bool pressed;
            bool released;
        };

        template<std::size_t Count>
        void ExpectPadEdges(const std::array<PadSample, Count>& samples)
        {
            InputSubsystem input;
            auto backend = std::make_unique<ScriptedGamepadBackend>();
            auto& pad = *backend;
            RuntimeServicesInputTestAccess::AttachGamepadBackend(input, std::move(backend));

            constexpr auto button = HAL::GamepadButton::A;
            constexpr auto axis = HAL::GamepadAxis::LeftX;
            auto& actions = input.GetActionMap();
            actions.AddAction(InputAction().SetName("PadButton")
                                  .AddBinding(InputBinding::GamepadBtn(button)));
            actions.AddAction(InputAction().SetName("PadAxis").SetType(ActionType::Axis1D)
                                  .AddBinding(InputBinding::GamepadAxisBinding(axis)));

            for (std::size_t frame = 0; frame < samples.size(); ++frame)
            {
                SCOPED_TRACE(frame);
                const auto& sample = samples[frame];
                pad.connected = sample.connected;
                pad.down = sample.down;
                pad.leftX = sample.axis;
                input.Tick(1.0f / 60.0f);

                const bool expectedDown = sample.connected && sample.down;
                const float expectedAxis = sample.connected ? sample.axis : 0.0f;
                EXPECT_EQ(input.IsGamepadConnected(0), sample.connected);
                EXPECT_EQ(input.IsGamepadButtonDown(0, button), expectedDown);
                EXPECT_EQ(input.IsGamepadButtonPressed(0, button), sample.pressed);
                EXPECT_EQ(input.IsGamepadButtonReleased(0, button), sample.released);
                EXPECT_FLOAT_EQ(input.GetGamepadAxis(0, axis), expectedAxis);
                EXPECT_EQ(actions.IsActionHeld("PadButton"), expectedDown);
                EXPECT_EQ(actions.IsActionPressed("PadButton"), sample.pressed);
                EXPECT_EQ(actions.IsActionReleased("PadButton"), sample.released);
                EXPECT_FLOAT_EQ(actions.GetAxisValue("PadAxis"), expectedAxis);
            }
        }

        struct RuntimeServicesTestEvent final : Event
        {
            RVX_EVENT_TYPE_CHANNEL(RuntimeServicesTestEvent, EventChannel::User)
            bool consumeInChannel = false;
        };

        ScopedEventHandle SubscribeChannelScoped(
            EventBus& bus, EventChannel channel, std::function<void(const Event&)> callback,
            SubscriptionOptions options = {})
        {
            return ScopedEventHandle(
                bus.SubscribeToChannel(channel, std::move(callback), std::move(options)),
                [&bus](EventHandle handle) { bus.Unsubscribe(handle); });
        }
    }

    TEST(RuntimeServicesValidation, ConnectedPadEdgesSurvivePoll)
    {
        ExpectPadEdges(std::array{
            PadSample{true, false, 0.0f, false, false},
            PadSample{true, true, 0.75f, true, false},
            PadSample{true, true, -0.25f, false, false},
            PadSample{true, false, 0.375f, false, true},
            PadSample{true, false, 0.375f, false, false},
        });
    }

    TEST(RuntimeServicesValidation, DisconnectedPadReleasesOnceAndReconnectUsesNeutralBaseline)
    {
        ExpectPadEdges(std::array{
            PadSample{true, true, 0.5f, true, false},
            PadSample{false, true, 0.5f, false, true},
            PadSample{false, true, 0.5f, false, false},
            PadSample{true, true, -0.75f, true, false},
            PadSample{true, true, -0.75f, false, false},
        });
    }

    TEST(RuntimeServicesValidation, HandledChannelStopsTypedDispatch)
    {
        auto& bus = EventBus::Get();
        std::vector<std::string_view> calls;
        const auto typedLow = bus.SubscribeScoped<RuntimeServicesTestEvent>(
            [&](const auto&) { calls.push_back("typed low"); });
        const auto typed = bus.SubscribeScoped<RuntimeServicesTestEvent>(
            [&](const auto&) { calls.push_back("typed matched"); },
            SubscriptionOptions::WithPriority(EventPriority::High));
        auto unmatched = SubscriptionOptions::WithPriority(EventPriority::Highest);
        unmatched.filter.sourceId = 101;
        const auto skippedType = bus.SubscribeScoped<RuntimeServicesTestEvent>(
            [&](const auto&) { calls.push_back("typed skipped"); }, unmatched);
        const auto low = SubscribeChannelScoped(
            bus, EventChannel::User, [&](const auto&) { calls.push_back("channel low"); });
        const auto wrongChannel = SubscribeChannelScoped(
            bus, EventChannel::Input, [&](const auto&) { calls.push_back("wrong channel"); });
        const auto all = SubscribeChannelScoped(
            bus, EventChannel::All, [&](const auto&) { calls.push_back("channel all"); },
            SubscriptionOptions::WithPriority(EventPriority::Highest));
        const auto consumer = SubscribeChannelScoped(
            bus, EventChannel::User,
            [&](const Event& event)
            {
                calls.push_back("channel high");
                event.handled = static_cast<const RuntimeServicesTestEvent&>(event).consumeInChannel;
            },
            SubscriptionOptions::WithPriority(EventPriority::High));

        RuntimeServicesTestEvent handled;
        handled.consumeInChannel = true;
        bus.Publish(handled);
        EXPECT_TRUE(handled.handled);
        EXPECT_EQ(calls, (std::vector<std::string_view>{"channel all", "channel high"}));

        calls.clear();
        bus.Publish(RuntimeServicesTestEvent{});
        EXPECT_EQ(calls, (std::vector<std::string_view>{
            "channel all", "channel high", "channel low", "typed matched", "typed low"}));
    }

    TEST(RuntimeServicesValidation, EventCallbacksUseSnapshotsWhenSubscriptionsChange)
    {
        auto& bus = EventBus::Get();
        std::vector<std::string_view> calls;
        auto typed = bus.SubscribeScoped<RuntimeServicesTestEvent>(
            [&](const auto&) { calls.push_back("old type"); });
        auto channel = SubscribeChannelScoped(
            bus, EventChannel::User, [&](const auto&) { calls.push_back("old channel"); });
        bool replaced = false;
        const auto replace = SubscribeChannelScoped(
            bus, EventChannel::User,
            [&](const auto&)
            {
                calls.push_back("replace");
                if (replaced)
                {
                    return;
                }
                replaced = true;
                typed = bus.SubscribeScoped<RuntimeServicesTestEvent>(
                    [&](const auto&) { calls.push_back("new type"); });
                channel = SubscribeChannelScoped(
                    bus, EventChannel::User, [&](const auto&) { calls.push_back("new channel"); });
            },
            SubscriptionOptions::WithPriority(EventPriority::High));

        bus.Publish(RuntimeServicesTestEvent{});
        EXPECT_EQ(calls, (std::vector<std::string_view>{"replace", "old channel", "old type"}));

        calls.clear();
        bus.Publish(RuntimeServicesTestEvent{});
        EXPECT_EQ(calls, (std::vector<std::string_view>{"replace", "new channel", "new type"}));
    }
} // namespace RVX
