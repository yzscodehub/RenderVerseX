#pragma once

#include "Core/Types.h"

namespace RVX
{
    /** Call-scoped pacing hook for a fixed tick with a ready render candidate.
     * Runs synchronously on the ticking thread after extraction and proof
     * observation, before either scene or frame ownership enters transport.
     * Implementations may wait for prior work, must bound the wait, and must
     * never reenter engine ticking, publication, or shutdown. Catch failures
     * locally and return false to reject the candidate. A rejection leaves
     * simulation advanced and does not acknowledge a rendered frame.
     */
    class IFramePublicationGate
    {
    public:
        virtual ~IFramePublicationGate() = default;
        [[nodiscard]] virtual bool BeforePublish(uint64 candidateSequence) noexcept = 0;
    };
} // namespace RVX
