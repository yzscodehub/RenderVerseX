#pragma once

#include "Core/Types.h"

#include <array>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string_view>

namespace RVX::Bay
{
    inline uint32 WarmupTicks()
    {
        static const uint32 count=[]
        {
            char value[12]{};
            size_t n=0;
            if (getenv_s(&n,value,sizeof(value),"RVX_G295_WARMUP") || !n)
                return RVX_INVALID_INDEX;
            const std::string_view mode(value);
            return mode=="60" ? 60u : mode=="0" ? 0u : RVX_INVALID_INDEX;
        }();
        return count;
    }

    inline bool BudgetOff()
    {
        char value[24]{};
        size_t n=0;
        return !getenv_s(&n,value,sizeof(value),"RVX_G28_VARIANT") && n &&
               std::string_view(value)=="off";
    }

    inline bool RecordTick(uint64 tick, uint64 sequence)
    {
        // Store only the exact logical/physical pair as the sample waits.
        // Flush once, after the last measured Present has already returned.
        static std::array<std::array<uint64,2>,180> pairs{};
        const uint32 warm=WarmupTicks();
        if (warm>60 || !tick || tick>warm+120u || !sequence || pairs[tick-1][0] ||
            (tick>1 && sequence!=pairs[tick-2][1]+1))
            return false;
        pairs[tick-1]={tick,sequence};
        if (tick!=warm+120u) return true;
        wchar_t value[2048]{};
        size_t n=0;
        if (_wgetenv_s(&n,value,std::size(value),L"RVX_G28_OUTPUT") || !n) return false;
        namespace fs=std::filesystem;
        const fs::path home=fs::canonical(fs::path(__FILE__).parent_path().parent_path().parent_path()
                                             .parent_path()/"build/G295");
        const fs::path dest(value);
        if (!dest.is_absolute() || fs::canonical(dest).parent_path()!=home ||
            fs::exists(dest/"ticks.bin")) return false;
        std::ofstream out(dest/"ticks.bin",std::ios::binary);
        out.write(reinterpret_cast<const char*>(pairs.data()),
                  static_cast<std::streamsize>(tick*sizeof(pairs[0])));
        out.flush();
        return bool(out);
    }
}
