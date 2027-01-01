#pragma once

#include "Render/RayTracing/RayTracingSceneManager.h"
#include "Resources/RenderResourceRegistry.h"
#include "Resources/RenderSubmissionTracker.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <span>
#include <vector>

// Compiled only into the isolated diagnostic host. No shared renderer header
// or layout changes. The first 48 bytes still belong to the production GI ABI.
namespace RVX::SurfaceDemand
{
    inline constexpr uint64 FileMagic = 0x3154524434585652ull;
    inline constexpr uint32 ShaderMagic = 0x31443447u;
    inline constexpr uint64 HeaderBytes = 64;
    inline constexpr uint64 Stride = 112;
    inline constexpr uint64 Capacity = 65536;
    // All paired runs allocate and transfer exactly the same byte range.
    // The final word is immutable during dispatch and is never a record.
    inline constexpr uint64 Bytes = HeaderBytes + Stride * Capacity + sizeof(uint32);
    inline constexpr uint64 FirstTick = 118;
    inline constexpr uint64 LastTick = 119;
    inline constexpr uint64 LinearBytes = 2560ull * 1440ull * 8;
    static_assert(std::endian::native == std::endian::little);

    struct Capture
    {
        // frame, simulation tick, scene/surface, graph/recording/epoch, RT
        // prepare, structure, registry, exposure, seed, size, source stamp.
        std::array<uint64, 16> identity{};
        std::vector<std::array<uint64, 26>> instances;
        std::vector<std::array<uint64, 3>> textures;
        uint32 writeSamples = 1;
        RHIBufferRef irradiance;
        RGBufferHandle irradianceHandle{};

        [[nodiscard]] bool Enabled() const noexcept { return identity[0] != 0; }

        [[nodiscard]] bool PrepareReadback(IRHIDevice& device, RenderFeatureGraphBuilder& graph)
        {
            // Sample ticks 119 and 120 correspond to simulation ticks 118 and 119.
            if (!Enabled())
                return true;
            if (identity[12] != 2560 || identity[13] != 1440)
                return false;
            RHIBufferDesc desc;
            desc.size = LinearBytes;
            desc.usage = RHIBufferUsage::CopyDst;
            desc.memoryType = RHIMemoryType::Readback;
            desc.debugName = "SurfaceDemandLinearIrradiance";
            irradiance = device.CreateBuffer(desc);
            if (!irradiance)
                return false;
            irradianceHandle = graph.ImportBuffer(irradiance, RHIResourceState::CopyDest);
            if (!irradianceHandle.IsValid())
                return false;
            graph.SetExportState(irradianceHandle, RHIResourceState::CopyDest);
            return true;
        }

        [[nodiscard]] bool SaveIrradiance() const
        {
            if (!irradiance)
                return !Enabled();
            const auto name = std::filesystem::path("raw-" + std::to_string(identity[0]) + ".rgba16f");
            std::error_code ec;
            if (std::filesystem::exists(name, ec) || ec)
                return false;
            std::ofstream out(name, std::ios::binary);
            if (!out)
                return false;
            const void* data = irradiance->Map();
            if (!data)
                return false;
            out.write(static_cast<const char*>(data), LinearBytes);
            irradiance->Unmap();
            out.close();
            return static_cast<bool>(out);
        }

        [[nodiscard]] bool Prepare(const RenderPassRecordContext& context,
                                   const RayTracingSceneManager& scene,
                                   const RenderResourceRegistry& resources,
                                   size_t geometryCount)
        {
            char setting[2]{};
            size_t length = 0;
            if (getenv_s(&length, setting, sizeof(setting), "RENDERVERSE_G4_WRITE_SAMPLES") != 0 ||
                (length != 0 && (length != 2 || (setting[0] != '0' && setting[0] != '1'))))
                return false;
            writeSamples = setting[0] == '0' ? 0u : 1u;
            if (!context.frameSnapshot ||
                context.frameSnapshot->identity != context.identity ||
                context.featureFrameIdentity.frameSequence != context.identity.frameSequence ||
                context.view.exposureStateContentHash == 0 ||
                !context.rayTracingScene.IsCompatibleWith(context.identity))
                return false;
            const auto& signature = scene.GetPreparedTLASStructuralSignature();
            if (signature.instanceCount != signature.records.size() ||
                signature.records.size() != geometryCount ||
                signature.hash != context.rayTracingScene.structuralHash)
                return false;
            const auto& frozen = context.frameSnapshot->scene;
            for (const auto& item : signature.records)
            {
                const auto* object = frozen.FindObject(item.entityId);
                if (!object || !item.mesh.IsValid() || item.meshContentRevision == 0 ||
                    item.materialContentRevision == 0)
                    return false;
                std::array<uint64, 26> entry{
                    item.mesh.slot, item.mesh.generation, item.meshContentRevision, item.submeshIndex,
                    item.entityId, item.materialId, item.materialContentRevision, static_cast<uint64>(item.renderMode),
                    item.materialFlags, static_cast<uint64>(item.geometryClassification)};
                for (uint32 row = 0; row < 4; ++row)
                    for (uint32 column = 0; column < 4; ++column)
                        entry[10 + row * 4 + column] = std::bit_cast<uint32>(object->worldMatrix[column][row]);
                instances.push_back(entry);
            }
            for (const auto packed : scene.GetInstanceMaterialTextureTable())
            {
                const RenderResourceHandle handle{static_cast<uint32>(packed >> 32), static_cast<uint32>(packed)};
                const auto* resource = resources.ResolveTexture(handle);
                const auto revision = resources.GetContentRevision(handle);
                if (!resource || !resource->texture || revision == 0) return false;
                textures.push_back({packed, revision, resource->texture->GetResourceInstanceId().value});
            }
            const auto tick = context.effectTime.simulationTick;
            const auto seed = context.effectTime.deterministicSeed;
            identity = {
                context.identity.frameSequence, tick, context.featureFrameIdentity.sceneRevision,
                context.featureFrameIdentity.surfaceGeneration, context.identity.graphIdentity,
                context.identity.graphRecordingGeneration, context.identity.recordEpoch,
                context.rayTracingScene.preparationGeneration, signature.hash,
                resources.GetContentRevision(), context.view.exposureStateContentHash,
                seed, context.view.viewportWidth, context.view.viewportHeight,
                static_cast<uint32>(tick) ^ (seed * 0x9e3779b9u),
                context.featureFrameIdentity.configurationRevision};
            return true;
        }

        [[nodiscard]] bool Write(const void* mapped, const GPUCompletionToken& completion) const
        {
            if (!Enabled() || !mapped || completion.count == 0)
                return false;
            const auto* bytes = static_cast<const uint8*>(mapped);
            std::array<uint32, 4> shader{};
            std::memcpy(shader.data(), bytes + 48, sizeof(shader));
            const uint64 count = shader[1];
            uint32 writeEcho = 0;
            std::memcpy(&writeEcho, bytes + Bytes - sizeof(writeEcho), sizeof(writeEcho));
            if (writeEcho != writeSamples || (writeSamples == 0 && count != 0))
                return false;
            const uint64 kept = (std::min)(count, Capacity);
            if (shader[0] != ShaderMagic || shader[2] != count - kept || shader[3] != identity[14])
                return false;
            const std::array<uint64, 7> header{FileMagic, HeaderBytes, Stride, Capacity,
                                              instances.size(), textures.size(), completion.count};
            const auto path = std::filesystem::path("surface-" + std::to_string(identity[0]) + ".bin");
            std::error_code ec;
            if (std::filesystem::exists(path, ec) || ec) return false;
            std::ofstream out(path, std::ios::binary);
            if (!out) return false;
            const auto write = [&out](auto values)
            {
                out.write(reinterpret_cast<const char*>(values.data()),
                          static_cast<std::streamsize>(values.size_bytes()));
            };
            write(std::span{header});
            write(std::span{identity});
            for (uint32 i = 0; i < completion.count; ++i)
            {
                const auto& point = completion.points[i];
                const std::array<uint64, 2> record{static_cast<uint64>(point.domain), point.value};
                write(std::span{record});
            }
            write(std::span{instances});
            write(std::span{textures});
            write(std::span{bytes, static_cast<size_t>(HeaderBytes + kept * Stride)});
            out.close();
            return static_cast<bool>(out) && SaveIrradiance();
        }
    };
}
