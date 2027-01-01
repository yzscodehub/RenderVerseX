#pragma once

#include "ClusterReplay.h"
#include "LiveData.h"
#include "WalkSource.h"

namespace RVX::GorgeLab::Live
{
    struct Visible
    {
        uint32 node = 0;
        Mat4 world{1.f};
    };

    struct Request
    {
        int generation = 0;
        uint64 sequence = 0;
        uint64 tick = 0;
        uint64 epoch = 0;
        Mat4 projection{1.f};
        std::vector<Visible> visible;
    };

    struct Result
    {
        Walk::Payload payload;
        std::vector<std::string> omissions;
        std::vector<uint32> demand;
        std::vector<uint32> reads;
        std::vector<uint32> hits;
        std::vector<uint32> failed;
        uint64 readBytes = 0;
        uint64 cacheBytes = 0;
    };
}
