#pragma once

#include "Core/Types.h"

#include <array>
#include <cstddef>
#include <limits>
#include <memory>

namespace RVX
{
    enum class RenderWorkClass : uint8
    {
        Geometry,
        Lighting,
        Shadow,
        Texture,
        Count
    };

    enum class RenderBudgetResult : uint8
    {
        Accepted,
        Busy,       // Other work currently holds the required capacity.
        TooLarge,   // Even an otherwise empty budget cannot admit the request.
        Invalid,    // Invalid class, lease, empty acquisition or overflowing request.
        Stale       // The lease belongs to an invalidated epoch.
    };

    struct RenderWorkBytes
    {
        uint64 io = 0;
        uint64 decoded = 0;
        uint64 queued = 0;
        uint64 staging = 0;
        uint64 resident = 0;
        uint64 retiring = 0;

        bool operator==(const RenderWorkBytes&) const = default;
    };

    struct RenderWorkBudgetLimits
    {
        uint64 io = (std::numeric_limits<uint64>::max)();
        uint64 decoded = (std::numeric_limits<uint64>::max)();
        uint64 queued = (std::numeric_limits<uint64>::max)();
        uint64 staging = (std::numeric_limits<uint64>::max)();
        // Staging, resident and retiring bytes all count against device capacity.
        uint64 device = (std::numeric_limits<uint64>::max)();

        bool operator==(const RenderWorkBudgetLimits&) const = default;
    };

    struct RenderWorkBudgetSnapshot
    {
        RenderWorkBudgetLimits limits{};
        RenderWorkBytes used{};
        RenderWorkBytes peak{}; // Independent high-water marks for this epoch.
        uint64 epoch = 1;
        uint64 peakDevice = 0; // Maximum simultaneous device charge.
        std::array<RenderWorkBytes, static_cast<std::size_t>(RenderWorkClass::Count)> byClass{};
        uint64 activeLeases = 0;
    };

    /** One owner at a time. A lease can cross threads and outlive its budget. */
    class RenderWorkLease final
    {
    public:
        RenderWorkLease() noexcept = default;
        ~RenderWorkLease() noexcept;
        RenderWorkLease(const RenderWorkLease&) = delete;
        RenderWorkLease& operator=(const RenderWorkLease&) = delete;
        RenderWorkLease(RenderWorkLease&& other) noexcept;
        RenderWorkLease& operator=(RenderWorkLease&& other) noexcept;

        [[nodiscard]] bool IsValid() const noexcept;
        /** Returns zero for an empty or invalidated lease. */
        [[nodiscard]] RenderWorkBytes GetBytes() const noexcept;
        /** Replace the whole charge atomically. A zero charge releases this lease. */
        [[nodiscard]] RenderBudgetResult TryResize(RenderWorkBytes bytes) noexcept;
        void Reset() noexcept;

    private:
        friend class RenderWorkBudget;
        struct State;
        std::shared_ptr<State> m_state;
        RenderWorkBytes m_bytes{};
        uint64 m_epoch = 0;
        RenderWorkClass m_kind = RenderWorkClass::Count;
    };

    /** Thread-safe admission. Only construction allocates storage. */
    class RenderWorkBudget final
    {
    public:
        explicit RenderWorkBudget(RenderWorkBudgetLimits limits = {});
        RenderWorkBudget(const RenderWorkBudget&) = delete;
        RenderWorkBudget& operator=(const RenderWorkBudget&) = delete;

        /** Requires an empty output lease. Failures leave all charges unchanged. */
        [[nodiscard]] RenderBudgetResult TryAcquire(
            RenderWorkClass kind, RenderWorkBytes bytes, RenderWorkLease& out) noexcept;
        [[nodiscard]] RenderWorkBudgetSnapshot GetSnapshot() const noexcept;
        /** Begin a new accounting epoch after teardown. Old CPU copies can
         * outlive it, so this is not a way to evict live data under pressure. */
        void Invalidate() noexcept;
        /** Existing reservations may still shrink or transfer resident bytes to retirement. */
        void SetLimits(RenderWorkBudgetLimits limits) noexcept;

    private:
        std::shared_ptr<RenderWorkLease::State> m_state;
    };
}
