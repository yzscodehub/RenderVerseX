#pragma once

#include "Core/Types.h"

#include <array>

namespace RVX
{
    struct GISpatialStep
    {
        uint32 spacing = 0;
        uint32 control = 0;
        const char* name = nullptr;
        const char* texture = nullptr;
        bool copyable = false;
    };

    // Age describes successful, contiguous whole-view history. Per-pixel
    // rejection at an ordinary edge must not re-arm a full-frame filter.
    struct IrradianceRecovery
    {
        static constexpr uint32 RVX_STEADY = 17;

        [[nodiscard]] static constexpr uint32 NextAge(uint32 previous, bool hasHistory) noexcept
        {
            if (!hasHistory || previous == 0)
                return 1;
            return previous < RVX_STEADY ? previous + 1 : RVX_STEADY;
        }

        // Bit 0 requires matching material. Bit 1 selects reconstruction
        // after temporal resolve. The high byte is a normalized blend.
        [[nodiscard]] static constexpr uint32 Control(uint32 age, uint32 duration) noexcept
        {
            if (!age || age > duration)
                return 0;
            const uint32 blend = ((duration + 1 - age) * 255u + duration / 2u) / duration;
            return (blend << 8u) | 3u;
        }

        [[nodiscard]] static constexpr std::array<GISpatialStep,3> Steps(uint32 age) noexcept
        {
            const auto step = [age](uint32 spacing, uint32 duration, const char* name)
            {
                const auto control = Control(age,duration);
                return control ? GISpatialStep{spacing,control,name,name,true} : GISpatialStep{};
            };
            return {step(4,16,"IrradianceRecovery4"),
                    step(8,8,"IrradianceRecovery8"),
                    step(16,4,"IrradianceRecovery16")};
        }
    };
}
