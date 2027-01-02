#include "RenderContracts/RenderWorkBudget.h"

#include <algorithm>
#include <mutex>
#include <utility>

namespace RVX
{
    namespace
    {
        // Call only for a validated request or an already admitted charge.
        uint64 DeviceBytes(const RenderWorkBytes& bytes) noexcept
        {
            return bytes.staging + bytes.resident + bytes.retiring;
        }

        bool DeviceBytesFit(const RenderWorkBytes& bytes) noexcept
        {
            constexpr uint64 maxBytes = (std::numeric_limits<uint64>::max)();
            return bytes.resident <= maxBytes - bytes.staging &&
                   bytes.retiring <= maxBytes - bytes.staging - bytes.resident;
        }
    }

    struct RenderWorkLease::State
    {
        std::mutex mutex;
        RenderWorkBudgetSnapshot snapshot;

        // Called under mutex. No intermediate release is observable, even when
        // the replacement moves a full resident allocation into retirement.
        RenderBudgetResult Replace(RenderWorkClass kind, const RenderWorkBytes& oldBytes,
                                   const RenderWorkBytes& bytes) noexcept
        {
            const auto& limits = snapshot.limits;
            auto& used = snapshot.used;
            if (!DeviceBytesFit(bytes))
                return RenderBudgetResult::Invalid;

            const bool acquire = oldBytes == RenderWorkBytes{};
            if (acquire && snapshot.activeLeases == (std::numeric_limits<uint64>::max)())
                return RenderBudgetResult::Busy;

            RenderBudgetResult result = RenderBudgetResult::Accepted;
            const auto check = [&result](uint64 current, uint64 before, uint64 after, uint64 limit)
            {
                // A lowered ceiling only blocks growth, never repayment.
                if (after <= before)
                    return;
                if (after > limit)
                    result = RenderBudgetResult::TooLarge;
                else if (current - before > limit - after && result == RenderBudgetResult::Accepted)
                    result = RenderBudgetResult::Busy;
            };
            check(used.io, oldBytes.io, bytes.io, limits.io);
            check(used.decoded, oldBytes.decoded, bytes.decoded, limits.decoded);
            check(used.queued, oldBytes.queued, bytes.queued, limits.queued);
            check(used.staging, oldBytes.staging, bytes.staging, limits.staging);
            check(DeviceBytes(used), DeviceBytes(oldBytes), DeviceBytes(bytes), limits.device);
            if (result != RenderBudgetResult::Accepted)
                return result;

            // Each class is a subset of the checked global usage. In particular,
            // the device limit bounds each of its three individual components.
            auto& group = snapshot.byClass[static_cast<std::size_t>(kind)];
            for (const auto field : {&RenderWorkBytes::io, &RenderWorkBytes::decoded,
                                     &RenderWorkBytes::queued, &RenderWorkBytes::staging,
                                     &RenderWorkBytes::resident, &RenderWorkBytes::retiring})
            {
                used.*field = (used.*field - oldBytes.*field) + bytes.*field;
                group.*field = (group.*field - oldBytes.*field) + bytes.*field;
                snapshot.peak.*field = (std::max)(snapshot.peak.*field, used.*field);
            }
            snapshot.peakDevice = (std::max)(snapshot.peakDevice, DeviceBytes(used));
            if (acquire)
                ++snapshot.activeLeases;
            else if (bytes == RenderWorkBytes{})
                --snapshot.activeLeases;
            return RenderBudgetResult::Accepted;
        }
    };

    RenderWorkLease::~RenderWorkLease() noexcept
    {
        Reset();
    }

    RenderWorkLease::RenderWorkLease(RenderWorkLease&& other) noexcept = default;

    RenderWorkLease& RenderWorkLease::operator=(RenderWorkLease&& other) noexcept
    {
        if (this != &other)
        {
            Reset();
            m_state = std::move(other.m_state);
            m_bytes = other.m_bytes;
            m_epoch = other.m_epoch;
            m_kind = other.m_kind;
        }
        return *this;
    }

    bool RenderWorkLease::IsValid() const noexcept
    {
        if (!m_state)
            return false;
        std::lock_guard lock(m_state->mutex);
        return m_epoch == m_state->snapshot.epoch;
    }

    RenderWorkBytes RenderWorkLease::GetBytes() const noexcept
    {
        return IsValid() ? m_bytes : RenderWorkBytes{};
    }

    RenderBudgetResult RenderWorkLease::TryResize(RenderWorkBytes bytes) noexcept
    {
        // Keep the mutex alive through unlock if this is the final lease and
        // its budget owner has already been destroyed.
        const auto state = m_state;
        if (!state)
            return RenderBudgetResult::Invalid;
        std::lock_guard lock(state->mutex);
        if (m_epoch != state->snapshot.epoch)
            return RenderBudgetResult::Stale;
        const auto result = state->Replace(m_kind, m_bytes, bytes);
        if (result == RenderBudgetResult::Accepted)
        {
            m_bytes = bytes;
            if (bytes == RenderWorkBytes{})
                m_state.reset();
        }
        return result;
    }

    void RenderWorkLease::Reset() noexcept
    {
        if (m_state)
        {
            static_cast<void>(TryResize({}));
            m_state.reset(); // Also detach a stale lease.
        }
    }

    RenderWorkBudget::RenderWorkBudget(RenderWorkBudgetLimits limits)
        : m_state(std::make_shared<RenderWorkLease::State>())
    {
        m_state->snapshot.limits = limits;
    }

    RenderBudgetResult RenderWorkBudget::TryAcquire(
        RenderWorkClass kind, RenderWorkBytes bytes, RenderWorkLease& out) noexcept
    {
        if (kind >= RenderWorkClass::Count || bytes == RenderWorkBytes{} || out.m_state)
            return RenderBudgetResult::Invalid;
        std::lock_guard lock(m_state->mutex);
        if (m_state->snapshot.epoch == 0)
            return RenderBudgetResult::Stale;
        const auto result = m_state->Replace(kind, {}, bytes);
        if (result == RenderBudgetResult::Accepted)
        {
            out.m_state = m_state;
            out.m_bytes = bytes;
            out.m_epoch = m_state->snapshot.epoch;
            out.m_kind = kind;
        }
        return result;
    }

    RenderWorkBudgetSnapshot RenderWorkBudget::GetSnapshot() const noexcept
    {
        std::lock_guard lock(m_state->mutex);
        return m_state->snapshot;
    }

    void RenderWorkBudget::Invalidate() noexcept
    {
        std::lock_guard lock(m_state->mutex);
        auto& snapshot = m_state->snapshot;
        // Zero is terminal on exhaustion. Never recycle an epoch still held
        // by an old worker or retirement callback.
        const uint64 next = snapshot.epoch == 0 ? 0 : snapshot.epoch + 1;
        snapshot = RenderWorkBudgetSnapshot{.limits = snapshot.limits, .epoch = next};
    }

    void RenderWorkBudget::SetLimits(RenderWorkBudgetLimits limits) noexcept
    {
        std::lock_guard lock(m_state->mutex);
        m_state->snapshot.limits = limits;
    }
}
