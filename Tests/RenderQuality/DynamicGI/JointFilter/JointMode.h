#pragma once

#include <cstdlib>
#include <stdexcept>

namespace RVX::JointFilter
{
    // The isolated host must be launched by the comparison driver.
    inline bool Enabled()
    {
        static const bool enabled = [] {
            char value[2]{};
            size_t count = 0;
            if (getenv_s(&count, value, sizeof(value), "RENDERVERSE_JOINT_FILTER") != 0 ||
                count != 2 || (value[0] != '0' && value[0] != '1'))
                throw std::runtime_error("Expected an explicit joint-filter arm");
            return value[0] == '1';
        }();
        return enabled;
    }
}
