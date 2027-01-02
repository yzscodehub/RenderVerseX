#pragma once

#include "Core/Types.h"

#include <array>
#include <atomic>
#include <stdexcept>

namespace RVX::GorgeLab
{
    inline void Check(bool condition, const char* what)
    {
        if (!condition)
            throw std::runtime_error(what);
    }

    struct Rock
    {
        uint64 asset = 0;
        uint64 object = 0;
        uint64 node = 0;
        uint32 index = 0;
    };

    // Published once after adoption. The Render owner only acquires the table
    // on the three requested color frames, after the sample reached Ready.
    struct Rocks
    {
        std::array<Rock, 24> instances{};
        uint32 count = 0;
        uint64 wallAsset = 0;
        uint64 controlAsset = 0;

        void Add(Rock row)
        {
            Check(row.asset && row.object && row.node && count < instances.size(),
                  "Invalid Gorge rock source identity");
            for (uint32 i = 0; i < count; ++i)
                Check(instances[i].node != row.node && instances[i].object != row.object &&
                          ((instances[i].asset == row.asset) == (instances[i].index == row.index)),
                      "Ambiguous Gorge rock source identity");
            instances[count++] = row;
        }

        [[nodiscard]] Rock Find(uint64 asset, uint64 object) const
        {
            if (asset != wallAsset && asset != controlAsset)
            {
                Check(asset != 0, "Missing Direct geometry asset");
                return {};
            }
            for (const Rock& row : instances)
                if (row.asset == asset && row.object == object)
                    return row;
            throw std::runtime_error("An unbound instance uses a target rock asset");
        }

        void Validate()
        {
            uint32 walls = 0;
            for (const Rock& row : instances)
            {
                walls += row.index == 211;
                if (row.index == 211)
                    wallAsset = row.asset;
                if (row.index == 212)
                    controlAsset = row.asset;
            }
            Check(count == instances.size() && walls == 9 && wallAsset && controlAsset,
                  "Unexpected rock population");
        }
    };

    inline Rocks sources;
    inline std::atomic<bool> adopted{false};
}
