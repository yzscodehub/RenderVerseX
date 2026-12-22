#pragma once

#include "ShaderContracts/ShaderProgramProvider.h"

#include <limits>
#include <span>
#include <string>
#include <string_view>

namespace RVX::ShaderDetail
{
    // FXC can report a sampled texture array as N distinct "name[i]"
    // registers. Preserve that raw evidence in caches and cooked artifacts.
    // Both consumers must agree on the single logical descriptor range.
    [[nodiscard]] inline uint32 DenseTextureCount(
        std::span<const ShaderReflection::ResourceBinding> resources, size_t first)
    {
        const auto& base = resources[first];
        if (base.type != RHIBindingType::SampledTexture || base.count != 1 ||
            base.name.size() <= 3 || !base.name.ends_with("[0]"))
            return 1;

        const std::string_view prefix(base.name.data(), base.name.size() - 2);
        uint32 count = 0;
        for (size_t i = 0; i < resources.size(); ++i)
        {
            const auto& item = resources[i];
            const std::string_view name(item.name);
            if (!name.starts_with(prefix))
                continue;
            if (i != first + count || item.type != base.type || item.count != 1 ||
                item.set != base.set || uint64{base.binding} + count != item.binding ||
                name.substr(prefix.size()) != std::to_string(count) + "]" ||
                count == std::numeric_limits<uint32>::max())
                return 1;
            ++count;
        }
        return count;
    }

    template<typename Visit>
    void ForEachBindingRange(const ShaderReflection& source, Visit&& visit)
    {
        const auto& resources = source.resources;
        for (size_t i = 0; i < resources.size();)
        {
            const auto& resource = resources[i];
            const uint32 span = DenseTextureCount(resources, i);
            visit(RHIShaderInterfaceBinding{
                resource.set, resource.binding, resource.type,
                span == 1 ? resource.count : span});
            i += span;
        }
    }
}
