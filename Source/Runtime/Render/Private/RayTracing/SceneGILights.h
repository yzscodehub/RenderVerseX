#pragma once

#include "Core/Diagnostics/ContentHash.h"
#include "Render/Lighting/LightManager.h"
#include "Render/Lighting/LightingFramePlan.h"
#include "Render/Passes/RenderPassRecordContext.h"

#include <array>
#include <bit>
#include <cstddef>
#include <string>

namespace RVX::SceneGILights
{
    inline constexpr uint32 RVX_TAG = 0x53474C31u;
    static_assert(LightManager::MaxPointLights == 256 && LightManager::MaxSpotLights == 128);

    // Values stay in the raster owner's frozen buffers. Only light semantics
    // participate in history reuse, never buffer addresses or frame sequence.
    struct Snapshot
    {
        uint64 contentKey = 0;
        uint32 directionalCount = 0;
        uint32 pointCount = 0;
        uint32 spotCount = 0;
        bool directionalCastsShadows = false;
        std::array<uint32, 8> pointMask{};
        std::array<uint32, 4> spotMask{};
        bool operator==(const Snapshot&) const noexcept = default;
    };

    struct Constants
    {
        std::array<uint32, 4> header{};
        std::array<uint32, 8> pointMask{};
        std::array<uint32, 4> spotMask{};
    };
    static_assert(offsetof(Constants, header) == 0);
    static_assert(offsetof(Constants, pointMask) == 16);
    static_assert(offsetof(Constants, spotMask) == 48);
    static_assert(sizeof(Constants) == 64);

    // Reserve equal bounds for transport and first-bounce visibility.
    // Divide before multiplying sample/lobe counts to reject overlarge inputs
    // without overflowing a host intermediate or the GPU diagnostic words.
    [[nodiscard]] inline constexpr uint32 SegmentLimit(
        uint32 width, uint32 height, uint32 spp, bool reflections) noexcept
    {
        if (!width || !height || !spp || spp > 8u)
            return 0u;
        const uint64 perSegment = 0xffffffffull / width / height / spp / (reflections ? 4u : 2u);
        return perSegment < 32u ? 0u : perSegment > 64u ? 64u : static_cast<uint32>(perSegment);
    }

    // Keep SegmentLimit as the conservative admission rule. At least
    // 32 segments under its four-way bound imply that 64 transport plus
    // 64 visibility segments fit in a single lobe's 32-bit counter.
    // The two-lobe sum is accepted only after RepresentableLitTotals.
    [[nodiscard]] inline constexpr uint32 TransportSegmentLimit(
        uint32 width, uint32 height, uint32 spp, bool reflections) noexcept
    {
        const uint32 combined = SegmentLimit(width, height, spp, reflections);
        if (!reflections || !combined)
            return combined;

        return uint64{width} * height <= 0xffffffffull / (128u * spp) ? 64u : 0u;
    }

    namespace Detail
    {
        inline void MixLight(uint64& hash, const LightingLightCandidate& light)
        {
            using Diagnostics::MixContentHashValue;
            MixContentHashValue(hash, light.lightId);
            MixContentHashValue(hash, static_cast<uint64>(light.type));
            MixContentHashValue(hash, light.priority);
            MixContentHashValue(hash, light.layerMask);
            MixContentHashValue(hash, light.castsShadows ? 1u : 0u);
            // LightingFrameOwner has already applied color temperature and
            // the builder has canonicalized directions and signed zeros.
            for (const Vec3& vector : {light.position, light.direction, light.color})
                for (int axis = 0; axis < 3; ++axis)
                    MixContentHashValue(hash, std::bit_cast<uint32>(vector[axis]));
            for (float32 value : {light.normalizedIntensity, light.range,
                                  light.innerConeRadians, light.outerConeRadians})
                MixContentHashValue(hash, std::bit_cast<uint32>(value));
        }

        [[nodiscard]] inline bool MatchesBuffer(
            const RenderGraph& graph, RGBufferHandle handle, const RHIBufferRef& buffer,
            uint64 minBytes, uint32 stride)
        {
            const auto* desc = graph.GetBufferDesc(handle);
            if (!desc || !buffer || desc->size < minBytes || desc->stride != stride ||
                desc->size != buffer->GetSize() || desc->stride != buffer->GetStride() ||
                desc->usage != buffer->GetUsage() || desc->memoryType != buffer->GetMemoryType())
                return false;
            return stride == 0 ? HasFlag(desc->usage, RHIBufferUsage::Constant)
                               : HasFlag(desc->usage, RHIBufferUsage::Structured) &&
                                 HasFlag(desc->usage, RHIBufferUsage::ShaderResource);
        }
    }

    [[nodiscard]] inline bool Select(
        const RenderPassRecordContext& context, Snapshot& out, std::string& error)
    {
        out = {};
        error.clear();
        if (!context.enableSceneGI)
            return true;
        const auto reject = [&error](const char* message)
        {
            error = message;
            return false;
        };
        if (context.enablePointLightDiffuseGI || context.enableSplitPointLightGIHistory || context.pointBounceProbe)
            return reject("Scene GI cannot share a legacy point-light dispatch");

        const auto& plan = context.lightingPlan;
        const auto& resources = context.lightingResources;
        const auto& identity = context.identity;
        if (!plan || !plan->IsValid() || !identity.IsValid() || !identity.Matches(*identity.graph) ||
            identity.frameSequence != context.featureFrameIdentity.frameSequence ||
            plan->GetFrameIdentity() != context.featureFrameIdentity ||
            plan->GetViewIdentity() != context.featureViewIdentity ||
            (context.frameSnapshot && (context.frameSnapshot->identity != identity ||
                                       context.frameSnapshot->lightingPlan != plan ||
                                       context.frameSnapshot->lightingResources != resources)))
            return reject("Scene GI requires the selected plan for this exact frame, view and recording");
        if (!resources || !resources->IsComplete() || !resources->HasCurrentGraphResources(identity) ||
            resources->lightingPlanIdentity != plan->GetIdentityHash())
            return reject("Scene GI requires the current frozen lighting resources for the selected plan");

        const auto& capacity = plan->GetCapacityEvidence();
        const auto& locals = plan->GetLocalLights();
        if (capacity.overflowed || capacity.overflowLocalLightCount || capacity.overflowPointLightCount ||
            capacity.overflowSpotLightCount || capacity.requestedLocalLightCount != locals.size() ||
            capacity.selectedPointLightCount != capacity.requestedPointLightCount ||
            capacity.selectedSpotLightCount != capacity.requestedSpotLightCount ||
            capacity.selectedPointLightCount > LightManager::MaxPointLights ||
            capacity.selectedSpotLightCount > LightManager::MaxSpotLights)
            return reject("Scene GI cannot truncate the selected light set or exceed the light buffer ABI");

        // Import identity is checked here. The recording must also match the
        // realized graph buffer to this exact frozen owner at dispatch time.
        const auto& frozen = resources->frozenLightResources;
        constexpr uint64 constantsBytes = (sizeof(LightConstants) + 255u) & ~uint64{255};
        // Empty arrays still need a valid descriptor. A compact freeze may
        // omit all unused tail records from a nonempty structured buffer.
        const uint32 points = capacity.selectedPointLightCount ? capacity.selectedPointLightCount : 1u;
        const uint32 spots = capacity.selectedSpotLightCount ? capacity.selectedSpotLightCount : 1u;
        const auto& graph = *identity.graph;
        if (!Detail::MatchesBuffer(graph, resources->lightConstants, frozen.lightConstantsBuffer,
                                   constantsBytes, 0) ||
            !Detail::MatchesBuffer(graph, resources->pointLights, frozen.pointLightsBuffer,
                                   sizeof(GPUPointLight) * points, sizeof(GPUPointLight)) ||
            !Detail::MatchesBuffer(graph, resources->spotLights, frozen.spotLightsBuffer,
                                   sizeof(GPUSpotLight) * spots, sizeof(GPUSpotLight)))
            return reject("Scene GI light buffer descriptor does not match the frozen lighting ABI");

        Snapshot selected;
        uint64 hash = Diagnostics::RVX_DIAGNOSTICS_FNV1A64_OFFSET_BASIS;
        Diagnostics::MixContentHashValue(hash, RVX_TAG);
        if (const auto* sun = plan->GetPrimaryDirectionalLight())
        {
            selected.directionalCount = 1;
            selected.directionalCastsShadows = sun->castsShadows;
            Detail::MixLight(hash, *sun);
        }
        // Match LightManager: the plan is priority ordered across types, but
        // each structured buffer advances its own index. Atlas slots are not
        // an indication of whether the author requested shadow visibility.
        for (const auto& light : locals)
        {
            if (light.type == RenderLightType::Point && selected.pointCount < LightManager::MaxPointLights)
            {
                const uint32 index = selected.pointCount++;
                if (light.castsShadows)
                    selected.pointMask[index / 32u] |= 1u << (index % 32u);
            }
            else if (light.type == RenderLightType::Spot && selected.spotCount < LightManager::MaxSpotLights)
            {
                const uint32 index = selected.spotCount++;
                if (light.castsShadows)
                    selected.spotMask[index / 32u] |= 1u << (index % 32u);
            }
            else
                return reject("Scene GI encountered an invalid local light type or buffer index");
            Detail::MixLight(hash, light);
        }
        if (selected.pointCount != capacity.selectedPointLightCount ||
            selected.spotCount != capacity.selectedSpotLightCount)
            return reject("Scene GI per-type counts do not match the selected plan");
        Diagnostics::MixContentHashValue(hash, selected.directionalCount);
        Diagnostics::MixContentHashValue(hash, selected.pointCount);
        Diagnostics::MixContentHashValue(hash, selected.spotCount);
        selected.contentKey = hash ? hash : 1;
        out = selected;
        return true;
    }

    [[nodiscard]] inline Constants Pack(const Snapshot& snapshot, uint64 sequence) noexcept
    {
        if (!snapshot.contentKey || !sequence)
            return {};
        const uint32 flags = (snapshot.directionalCount ? 1u : 0u) |
                             (snapshot.directionalCastsShadows ? 2u : 0u);
        return {{RVX_TAG, static_cast<uint32>(sequence), static_cast<uint32>(sequence >> 32), flags},
                snapshot.pointMask, snapshot.spotMask};
    }
}
