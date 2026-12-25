#pragma once

#include "ProbeDevice.h"

namespace RVX::Test
{
    void RunExtendedProbes(ProbeDevice& device, std::span<const std::array<float32, 3>> room);
}
