#pragma once

#include "Render/Lighting/LightingFramePlan.h"
#include "Render/Passes/RenderPassRecordContext.h"

#include <array>
#include <bit>
#include <cmath>
#include <optional>

namespace RVX::PointBounce
{
    // b6 and u778 are shared with the ordinary GI path. Only a requested
    // reference allocates the tail or requires the dedicated shader variant.
    // Never enable a 58-word writer when paired with the old 50-word
    // reader (0x31425047), or accept its shorter counter record.
    inline constexpr uint32 RVX_POINT_BOUNCE_TAG = 0x33425047u;
    inline constexpr uint32 RVX_POINT_CONE_TAG = 0x32425047u;
    inline constexpr uint32 RVX_POINT_BOUNCE_SCALE = 32768u;
    inline constexpr uint32 RVX_GI_BASE_BYTES = 12u * sizeof(uint32);
    using Counters = std::array<uint32, 58>;

    struct Constants
    {
        std::array<uint32, 4> header{};
        Vec4 positionRange{0.0f};
        Vec4 colorCandela{0.0f};
        Vec4 center{0.0f};
        Vec4 halfExtent{0.0f};
        Vec4 normalCos{0.0f};
        Vec4 rightPlane{0.0f};
    };
    static_assert(sizeof(Constants) == 112);

    struct Light
    {
        uint64 lightId = 0;
        Vec4 positionRange{0.0f};
        Vec4 colorCandela{0.0f};
        bool sampleLightCone = false;
        [[nodiscard]] uint32 ShaderTag() const noexcept
        {
            return sampleLightCone ? RVX_POINT_CONE_TAG : RVX_POINT_BOUNCE_TAG;
        }
        bool operator==(const Light&) const noexcept = default;
    };

    [[nodiscard]] inline Light SelectLight(const RenderPassRecordContext& context) noexcept
    {
        const auto& plan = context.lightingPlan;
        if (!context.pointBounceProbe || context.litReflections ||
            context.diffuseGIDiagnosticView != RenderDiffuseGIDiagnosticView::RawDiffuse ||
            !plan || !plan->IsValid() || plan->GetFrameIdentity() != context.featureFrameIdentity ||
            plan->GetViewIdentity() != context.featureViewIdentity ||
            context.identity.frameSequence != context.featureFrameIdentity.frameSequence ||
            plan->GetPrimaryDirectionalLight() || plan->GetLocalLights().size() != 1)
        {
            return {};
        }
        const auto& capacity = plan->GetCapacityEvidence();
        const auto& light = plan->GetLocalLights().front();
        if (capacity.overflowed || capacity.requestedLocalLightCount != 1 ||
            capacity.selectedPointLightCount != 1 || light.type != RenderLightType::Point ||
            light.castsShadows)
        {
            return {};
        }
        return {light.lightId, Vec4(light.position, light.range),
                Vec4(light.color, light.normalizedIntensity), context.pointBounceProbe->sampleLightCone};
    }

    [[nodiscard]] inline Constants MakeConstants(
        const Light& light, uint64 sequence, const RenderPointBounceProbe& probe,
        const Vec4& rightPlane) noexcept
    {
        return {
            {light.ShaderTag(), static_cast<uint32>(sequence),
             static_cast<uint32>(sequence >> 32), RVX_POINT_BOUNCE_SCALE},
            light.positionRange, light.colorCandela,
            Vec4(probe.center, 0.0f), Vec4(probe.halfExtent, 0.0f), Vec4(probe.normal, 0.995f), rightPlane,
        };
    }

    // These lanes mirror the ROI and frame counters at words 50 and 54.
    // Each lamp segment must originate from a real, opaque first hit.
    struct FirstHitCounts
    {
        uint32 cone;
        uint32 reused;
        uint32 zero;
        uint32 diffuse;

        [[nodiscard]] bool Fits(uint64 samples, uint32 segments) const noexcept
        {
            const uint64 traced = uint64{cone} + reused;
            return traced + zero == samples && segments <= diffuse && diffuse <= traced;
        }
    };

    [[nodiscard]] inline bool ValidFirstHits(const Counters& words, uint32 spp, bool cone) noexcept
    {
        const FirstHitCounts region{words[50], words[51], words[52], words[53]};
        const FirstHitCounts total{words[54], words[55], words[56], words[57]};
        // Reuse is selected once per receiver, never per ray.
        if (spp == 0 || region.reused % spp || total.reused % spp ||
            (!cone && (total.cone || total.zero)) ||
            !region.Fits(words[17], words[18]) || !total.Fits(uint64{words[8]} * spp, words[28]) ||
            region.cone > total.cone || region.reused > total.reused ||
            region.zero > total.zero || region.diffuse > total.diffuse ||
            words[18] > words[28] || words[17] > uint64{words[8]} * spp ||
            words[3] > words[2])
        {
            return false;
        }

        const FirstHitCounts outside{total.cone - region.cone, total.reused - region.reused,
                                     total.zero - region.zero, total.diffuse - region.diffuse};
        // Spare cone traces in one region cannot explain opaque first hits
        // in another. Every remaining hit must come from the base transport.
        const auto requiredBaseHits = [](const FirstHitCounts& part) {
            return part.diffuse > part.cone ? part.diffuse - part.cone : 0u;
        };
        return outside.Fits(uint64{words[8]} * spp - words[17], words[28] - words[18]) &&
               uint64{requiredBaseHits(region)} + requiredBaseHits(outside) <= words[2] - words[3];
    }

    /** Decode only after the owning submission completed and presented. The
     * shader must echo the actual frame, dispatch, seed and lamp that it used. */
    [[nodiscard]] inline std::optional<RenderPointBounceStats> Decode(
        const Counters& words, uint64 sequence, const Light& light,
        const std::array<uint32, 4>& extentSamplesSeed) noexcept
    {
        const uint32 spp = extentSamplesSeed[2];
        const uint64 pixels = uint64{extentSamplesSeed[0]} * extentSamplesSeed[1];
        if (sequence == 0 || light.lightId == 0 || spp == 0 || spp > 16 ||
            pixels == 0 || pixels > 0xffffffffu / (spp * 64u) ||
            words[48] > words[18] || !std::isfinite(std::bit_cast<float32>(words[49])) ||
            words[1] != 0 || words[4] != 0 || words[10] != 0 ||
            words[12] != light.ShaderTag() || words[13] != static_cast<uint32>(sequence) ||
            words[14] != static_cast<uint32>(sequence >> 32) || words[15] != spp)
        {
            return std::nullopt;
        }
        for (uint32 i = 0; i < 4; ++i)
        {
            if (words[36 + i] != std::bit_cast<uint32>(light.positionRange[i]) ||
                words[40 + i] != std::bit_cast<uint32>(light.colorCandela[i]) ||
                words[44 + i] != extentSamplesSeed[i])
            {
                return std::nullopt;
            }
        }

        const uint64 receivers = words[8];
        const uint64 region = words[16];
        if (region > receivers || receivers > pixels ||
            words[0] < receivers * spp || words[0] > receivers * spp * 32u ||
            words[2] > words[0] || words[3] > words[2] ||
            !ValidFirstHits(words, spp, light.sampleLightCone) ||
            words[17] != region * spp || words[27] > region ||
            words[18] > words[17] || words[28] > receivers * spp ||
            uint64{words[19]} + words[20] > words[18] ||
            uint64{words[29]} + words[30] > words[28] ||
            words[18] > words[28] || words[19] > words[29] || words[20] > words[30] ||
            words[31] > receivers || words[35] > region || words[35] > words[31] ||
            words[35] > words[18] - words[19] - words[20] ||
            words[31] > words[28] - words[29] - words[30])
        {
            return std::nullopt;
        }

        // The counters above are ordered before subtraction. Hits and lit
        // pixels outside the receiver must fit their own sampling budget.
        const uint32 visible = words[28] - words[29] - words[30];
        const uint32 visibleInRegion = words[18] - words[19] - words[20];
        const uint64 outside = receivers - region;
        if (visibleInRegion > visible || words[28] - words[18] > outside * spp ||
            words[31] - words[35] > outside ||
            words[31] - words[35] > visible - visibleInRegion)
        {
            return std::nullopt;
        }

        // The deterministic camera is applied after GI has warmed up.
        // Empty support is a valid dispatch, never a capture measurement.
        if (region == 0)
        {
            for (uint32 i = 16; i <= 27; ++i)
                if (words[i] != 0)
                    return std::nullopt;
            for (uint32 i = 32; i <= 35; ++i)
                if (words[i] != 0)
                    return std::nullopt;
            if (light.colorCandela.w == 0.0f && words[31] != 0)
                return std::nullopt;
            return RenderPointBounceStats{};
        }

        const auto mean = [&](uint32 first) {
            return Vec3(words[first], words[first + 1], words[first + 2]) /
                   (static_cast<float32>(region) * RVX_POINT_BOUNCE_SCALE);
        };
        if ((words[27] == 0 && mean(24) != Vec3(0.0f)) ||
            (words[35] == 0 && mean(21) != Vec3(0.0f)) ||
            (light.colorCandela.w == 0.0f && (words[31] != 0 || mean(24) != Vec3(0.0f))))
        {
            return std::nullopt;
        }
        return RenderPointBounceStats{
            .frameSequence = sequence,
            .lightId = light.lightId,
            .lightPosition = Vec3(light.positionRange),
            .lightColor = Vec3(light.colorCandela),
            .range = light.positionRange.w,
            .candela = light.colorCandela.w,
            .samplesPerPixel = spp,
            .receiverPixels = words[16],
            .primaryRays = words[17],
            .visibilityRays = words[18],
            .blockedRays = words[19],
            .unsupportedRays = words[20],
            .directRays = words[27],
            .outsideRightRays = words[48],
            .lightRightDistance = std::bit_cast<float32>(words[49]),
            .globalVisibilityRays = words[28],
            .globalBlockedRays = words[29],
            .globalUnsupportedRays = words[30],
            .litSurfacePixels = words[31],
            .receiverLitPixels = words[35],
            .sampleLightCone = light.sampleLightCone,
            .globalReceiverPixels = words[8],
            .coneRays = words[50],
            .reusedRays = words[51],
            .zeroSamples = words[52],
            .diffuseFirstHits = words[53],
            .globalConeRays = words[54],
            .globalReusedRays = words[55],
            .globalZeroSamples = words[56],
            .globalDiffuseFirstHits = words[57],
            .meanDirectRadiance = mean(24),
            .meanIndirectRadiance = mean(21),
            .meanTotalRadiance = mean(32),
        };
    }
}
