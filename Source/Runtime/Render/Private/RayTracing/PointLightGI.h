#pragma once

#include "RayTracing/PointBounceDiagnostics.h"
#include "Render/Lighting/LightingFramePlan.h"
#include "Render/Passes/RenderPassRecordContext.h"

#include <array>
#include <cmath>
#include <cstddef>

namespace RVX::PointLightGI
{
    inline constexpr uint32 RVX_TAG = 0x314C4950u;
    inline constexpr uint32 RVX_MAX_LIGHTS = 2;
    inline constexpr uint32 RVX_COUNTER_BYTES = 18u * sizeof(uint32);

    // Only light semantics participate in reuse. The per-submission sequence
    // belongs to the dispatch proof and must not invalidate every frame.
    struct Snapshot
    {
        bool enabled = false;
        uint32 count = 0;
        std::array<uint64, RVX_MAX_LIGHTS> ids{};
        std::array<Vec4, RVX_MAX_LIGHTS> positionRange{Vec4(0), Vec4(0)};
        std::array<Vec4, RVX_MAX_LIGHTS> colorCandela{Vec4(0), Vec4(0)};
        bool operator==(const Snapshot&) const noexcept = default;
    };

    struct Constants
    {
        std::array<uint32, 4> header{};
        std::array<Vec4, RVX_MAX_LIGHTS> positionRange;
        std::array<Vec4, RVX_MAX_LIGHTS> colorCandela;
    };
    static_assert(offsetof(Constants, positionRange) == 16);
    static_assert(offsetof(Constants, colorCandela) == 48);
    static_assert(sizeof(Constants) == 80);

    [[nodiscard]] inline bool Select(const RenderPassRecordContext& context, Snapshot& out) noexcept
    {
        out = {};
        if (!context.enablePointLightDiffuseGI)
            return true;
        const auto& plan = context.lightingPlan;
        if (context.litReflections || context.pointBounceProbe || !plan || !plan->IsValid() ||
            context.identity.frameSequence != context.featureFrameIdentity.frameSequence ||
            plan->GetFrameIdentity() != context.featureFrameIdentity ||
            plan->GetViewIdentity() != context.featureViewIdentity || plan->GetPrimaryDirectionalLight())
            return false;

        const auto& capacity = plan->GetCapacityEvidence();
        const auto& lights = plan->GetLocalLights();
        if (capacity.overflowed || lights.size() > RVX_MAX_LIGHTS ||
            capacity.requestedLocalLightCount != lights.size() || capacity.selectedPointLightCount != lights.size())
            return false;

        Snapshot next;
        next.enabled = true;
        for (const auto& light : lights)
        {
            if (!light.lightId || light.type != RenderLightType::Point ||
                !std::isfinite(light.range) || light.range <= 1.e-4f ||
                !std::isfinite(light.normalizedIntensity) || light.normalizedIntensity < 0)
                return false;
            for (uint32 axis = 0; axis < 3; ++axis)
                if (!std::isfinite(light.position[axis]) || !std::isfinite(light.color[axis]) ||
                    light.color[axis] < 0)
                    return false;
            const uint32 slot = next.count++;
            next.ids[slot] = light.lightId;
            next.positionRange[slot] = Vec4(light.position, light.range);
            next.colorCandela[slot] = Vec4(light.color, light.normalizedIntensity);
        }
        out = next;
        return true;
    }

    [[nodiscard]] inline Constants Pack(const Snapshot& snapshot, uint64 sequence) noexcept
    {
        return {{RVX_TAG, static_cast<uint32>(sequence), static_cast<uint32>(sequence >> 32), snapshot.count},
                snapshot.positionRange, snapshot.colorCandela};
    }

    [[nodiscard]] inline bool Matches(const PointBounce::Counters& words, uint64 sequence, uint32 count) noexcept
    {
        return count <= RVX_MAX_LIGHTS && words[11] == RVX_TAG && words[12] == static_cast<uint32>(sequence) &&
               words[13] == static_cast<uint32>(sequence >> 32) && words[14] == count &&
               words[15] <= words[0] && (count != 0 || words[15] == 0) &&
               uint64(words[16]) + words[17] <= words[15];
    }
}
