#pragma once

#include "ExecutionProof.h"
#include "Features/CoatReflections.h"
#include "Render/PipelineCache.h"

#include <charconv>
#include <cstdlib>
#include <utility>

namespace RVX::CoatStudy
{
    inline bool ReadSetting(const char* name, uint32& value)
    {
        char data[8]{};
        size_t length = 0;
        if (getenv_s(&length,data,sizeof(data),name)!=0 || length < 2 ||
            length > sizeof(data) || (length > 2 && *data == '0'))
            return false;
        const char* end = data+length-1;
        const auto parsed = std::from_chars(data,end,value);
        return parsed.ec == std::errc{} && parsed.ptr == end;
    }

    inline bool Install(std::unique_ptr<CoatReflections>& target, const DiffuseGI& scene,
                        PipelineCache* cache, std::shared_ptr<IIncidentObserver> observer)
    {
        auto* provider = cache ? cache->GetRayTracingPipelineProvider() : nullptr;
        uint32 mode = 0, samples = 0, adaptive = 0;
        if (!provider || target || !ReadSetting("RVX_COAT_MODE",mode) ||
            !ReadSetting("RVX_COAT_SPP",samples) || !ReadSetting("RVX_COAT_ADAPTIVE",adaptive) || adaptive > 1)
            return false;
        const CoatSettings settings{static_cast<CoatFilterMode>(mode),samples,adaptive!=0};
        if (!settings.IsValid())
            return false;
        if (!observer)
            observer = std::make_shared<ExecutionProof>(settings);
        target = std::make_unique<CoatReflections>(scene,*provider,settings,std::move(observer));
        return true;
    }
}
