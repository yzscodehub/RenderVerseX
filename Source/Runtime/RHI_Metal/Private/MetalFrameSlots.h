#pragma once

#include <atomic>
#include <cstddef>

namespace RVX
{
    // One reference belongs to the open CPU frame. Every native completion
    // holds another. The last release returns the frame's single semaphore
    // token, whether EndFrame or a GPU completion happens last.
    class MetalFrameSlot
    {
    public:
        void TrackSubmission() noexcept
        {
            m_owners.fetch_add(1, std::memory_order_relaxed);
        }

        [[nodiscard]] bool EndFrame() noexcept { return Release(); }
        [[nodiscard]] bool CompleteSubmission() noexcept { return Release(); }

    private:
        [[nodiscard]] bool Release() noexcept
        {
            return m_owners.fetch_sub(1, std::memory_order_acq_rel) == 1;
        }

        std::atomic<std::size_t> m_owners{1};
    };
}
