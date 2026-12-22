#pragma once

#include "Render/Material/MaterialSystem.h"

namespace RVX
{
    /** Only transparent recordings opt into sharing immutable GPU bindings. */
    struct TransparentMaterialBindingSnapshot final : MaterialBindingSnapshot
    {
        [[nodiscard]] bool Prepare(MaterialSystem& system,
                                   RenderResourceHandle material,
                                   MaterialBindingOptions options = {})
        {
            return system.BuildMaterialBindingSnapshot(
                material, nullptr, options, *this, true);
        }
    };
} // namespace RVX
