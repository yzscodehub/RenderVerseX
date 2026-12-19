#pragma once

#include "Render/Material/MaterialSystem.h"
#include "Render/RenderDiagnostics.h"
#include "Resources/RenderResourceRegistry.h"

#include <vector>

namespace RVX
{
    // Owned only by a validated rigid geometry template. Its object table,
    // packets, layouts and ordering are checked by RigidCommandCache::Entry.
    // The non-instanced transcript has one additional input per draw, the
    // resolved descriptor content key. No execution or readback state is kept.
    class RigidRasterTranscript
    {
    public:
        void Capture(const auto& draws, const RenderResourceRegistry& registry,
                     const RasterTranscriptDigest& digest)
        {
            m_digest = {};
            m_keys.clear();
            if (!digest.available || digest.entryCount != draws.size() || draws.empty())
                return;
            m_keys.reserve(draws.size());
            for (const auto& draw : draws)
            {
                if (!Eligible(draw))
                    return;
                m_keys.push_back(draw.materialBinding->descriptorContentKey);
            }
            m_registry = &registry;
            m_revision = registry.GetContentRevision();
            m_digest = digest;
        }

        [[nodiscard]] bool TryReuse(const auto& draws, const RenderResourceRegistry& registry,
                                    uint32 recordedDraws, bool qualification,
                                    RasterTranscriptDigest& output) const
        {
            if (qualification || draws.empty() || !m_digest.available ||
                m_digest.entryCount != draws.size() || m_registry != &registry ||
                m_revision != registry.GetContentRevision() ||
                draws.size() != m_keys.size() || recordedDraws != draws.size())
                return false;

            const MaterialBindingResult* previous = nullptr;
            for (size_t i = 0; i < draws.size(); ++i)
            {
                const auto& draw = draws[i];
                if (!Eligible(draw) || draw.materialBinding->descriptorContentKey != m_keys[i] ||
                    !registry.ResolveMesh(draw.packet.packet.geometryKey.mesh))
                    return false;
                // Release requests can precede the registry revision change.
                // Recheck live resources after recording, including dependencies.
                const auto* binding = draw.materialBinding.get();
                if (binding == previous)
                    continue;
                if (!registry.ResolveMaterial(binding->material))
                    return false;
                for (const auto& texture : binding->textureEntries)
                    if (texture.fallbackUsed || !registry.ResolveTextureObject(texture.texture))
                        return false;
                previous = binding;
            }
            output = m_digest;
            return true;
        }

    private:
        static bool Eligible(const auto& draw)
        {
            return !draw.instanced && !draw.skinned && !draw.usesMaterialParameterTable &&
                   draw.representedPacketCount == 1 && draw.packet.packet.arguments.instanceCount == 1 &&
                   draw.materialBinding && !draw.materialBinding->usedFallback &&
                   draw.materialBinding->material == draw.packet.packet.materialKey.material &&
                   draw.materialBinding->descriptorContentKey != 0;
        }

        std::vector<uint64> m_keys;
        const RenderResourceRegistry* m_registry = nullptr;
        uint64 m_revision = 0;
        RasterTranscriptDigest m_digest{};
    };
}
