#pragma once

#include "RayTracing/SceneGILights.h"
#include "RayTracing/SceneGITables.h"
#include "Render/Passes/RenderPassRecordContext.h"
#include "Render/RayTracing/RayTracingSceneManager.h"
#include "Render/Renderer/RenderScene.h"
#include "RenderContracts/RenderSceneUpdate.h"
#include "Resources/RenderResourceRegistry.h"
#include "RHI/RHIDevice.h"

#include <array>
#include <bit>
#include <cmath>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace RVX::SceneGISurface
{
    struct Stream
    {
        RHIResourceInstanceId instance{};
        uint64 bytes = 0;
        uint32 stride = 0;
        bool operator==(const Stream&) const = default;
    };

    struct Instance
    {
        // The two dense, fully initialized GPU records are compared bit for bit.
        // Their slot indices only have meaning with the ordered physical tables.
        std::array<uint32, 80 / 4> geometry{};
        std::array<uint32, 288 / 4> material{};
        std::array<uint32, 16> world{};
        Stream position{}; // Radiance also depends on actual geometric visibility.
        uint64 vertexCount = 0;
        uint32 indexCount = 0;
        bool operator==(const Instance&) const = default;
    };

    struct WorldLight
    {
        LightingLightCandidate value;

        bool operator==(const WorldLight& other) const noexcept
        {
            const auto& a = value;
            const auto& b = other.value;
            return a.lightId == b.lightId && a.type == b.type && a.priority == b.priority &&
                   a.position == b.position && a.direction == b.direction && a.color == b.color &&
                   a.normalizedIntensity == b.normalizedIntensity && a.range == b.range &&
                   a.innerConeRadians == b.innerConeRadians && a.outerConeRadians == b.outerConeRadians &&
                   a.layerMask == b.layerMask && a.castsShadows == b.castsShadows;
        }
    };

    struct WorldTexture
    {
        RHIResourceInstanceId instance{};
        uint64 revision = 0;
        RHIFormat format = RHIFormat::Unknown;
        RHISubresourceRange range{};

        bool operator==(const WorldTexture& other) const noexcept
        {
            const auto& b = other.range;
            return instance == other.instance && revision == other.revision && format == other.format &&
                   range.baseMipLevel == b.baseMipLevel && range.mipLevelCount == b.mipLevelCount &&
                   range.baseArrayLayer == b.baseArrayLayer && range.arrayLayerCount == b.arrayLayerCount &&
                   range.aspect == b.aspect;
        }
    };

    struct RadianceInputs
    {
        // Retain the immutable owner, so an allocator cannot recycle its address
        // while this generation is readable. It owns all four mesh-stream tables
        // and the complete material texture views, including supplemental maps.
        Ref<SceneGIStaticTables> tables;
        uint64 database = 0, world = 0, epoch = 0, cut = 0;
        uint32 seed = 0;
        RenderSkySnapshot sky{};
        RenderEnvironmentSnapshot environment{};
        WorldTexture background, irradiance, prefiltered, lut, local;
        std::optional<WorldLight> directional;
        std::vector<WorldLight> locals;

        bool operator==(const RadianceInputs& b) const noexcept
        {
            return tables == b.tables && database == b.database && world == b.world && epoch == b.epoch &&
                   cut == b.cut && seed == b.seed && AreRenderSkySnapshotsEqual(sky, b.sky) &&
                   AreRenderEnvironmentSnapshotsEqual(environment, b.environment) &&
                   background == b.background && irradiance == b.irradiance && prefiltered == b.prefiltered &&
                   lut == b.lut && local == b.local && directional == b.directional && locals == b.locals;
        }
    };

    struct Signature
    {
        const IRHIDevice* device = nullptr;
        const RenderResourceRegistry* registry = nullptr;
        uint64 resourceRevision = 0;
        uint64 sceneRevision = 0;
        RenderViewIdentity view{};
        RenderOutputExtent extent{};
        uint64 surfaceGeneration = 0;
        uint64 configurationRevision = 0;
        RenderSceneGISamplingSettings sampling{};
        RayTracingTLASStructuralSignature topology;
        std::vector<Stream> indices, uvs;
        std::vector<Instance> instances;
        std::optional<RadianceInputs> radiance;

        // Structural equality compares count and ordered records, never just
        // the diagnostic hash. The camera pose and jitter can advance without
        // changing any triangle's local index or UV data.
        bool operator==(const Signature&) const = default;
    };

    namespace Detail
    {
        using Table = std::span<RHIBuffer* const>;

        inline bool CaptureTexture(const RenderResourceRegistry& registry, RenderResourceHandle handle,
                                   const RHITextureView* view, WorldTexture& output)
        {
            const auto* texture = registry.ResolveTextureObject(handle);
            const auto revision = registry.GetContentRevision(handle);
            if (!texture || !revision || !texture->GetResourceInstanceId().IsValid() ||
                (view && view->GetTexture() != texture))
                return false;
            output = {texture->GetResourceInstanceId(), revision, view ? view->GetFormat() : texture->GetFormat(),
                      view ? view->GetSubresourceRange() : RHISubresourceRange::All()};
            return true;
        }

        // Check the staged receipt against this frame, including on cold start.
        // Frame-local IDs are not part of the across-frame radiance comparison.
        inline bool CaptureWorld(const Signature& key, const RenderFrameHeaderV5& header,
                                 const RenderPresentedSceneReceipt& receipt, const RenderViewSnapshot& view,
                                 const RenderFrameIdentity& frame, RadianceInputs& result)
        {
            if (!frame.IsValid() || !receipt.IsStructurallyValid() || header.sequence != frame.frameSequence ||
                receipt.completedPresentedFrameSequence != frame.frameSequence ||
                receipt.requiredSceneRevision != frame.sceneRevision || receipt.appliedSceneRevision != frame.sceneRevision ||
                header.requiredSceneRevision != frame.sceneRevision || key.sceneRevision != frame.sceneRevision ||
                header.surfaceGeneration != frame.surfaceGeneration || key.surfaceGeneration != frame.surfaceGeneration ||
                header.configurationRevision != frame.configurationRevision ||
                key.configurationRevision != frame.configurationRevision || view.identity != key.view ||
                !header.worldRevision || !header.temporalEpoch || !view.cameraCutRevision || !header.deterministicSeed ||
                header.outputWidth != key.extent.width || header.outputHeight != key.extent.height)
                return false;
            result.database = receipt.databaseInstanceId;
            result.world = header.worldRevision;
            result.epoch = header.temporalEpoch;
            result.cut = view.cameraCutRevision;
            result.seed = header.deterministicSeed;
            return true;
        }

        inline bool Snapshot(Table buffers, std::vector<Stream>& output)
        {
            output.reserve(buffers.size());
            for (const auto* buffer : buffers)
            {
                if (!buffer || !buffer->GetResourceInstanceId().IsValid() || !buffer->GetSize() ||
                    !HasFlag(buffer->GetUsage(), RHIBufferUsage::ShaderResource))
                    return false;
                output.push_back({buffer->GetResourceInstanceId(), buffer->GetSize(), buffer->GetStride()});
            }
            return true;
        }

        // The entire prepared TLAS participates, including non-rasterized and
        // offscreen instances. Draw-list order cannot establish InstanceID().
        [[nodiscard]] inline bool Capture(const RenderPassRecordContext& context,
            const RenderResourceRegistry& registry, const RayTracingTLASStructuralSignature& topology,
            std::span<const RayTracingInstanceMaterialMetadata> materials,
            std::span<const RayTracingInstanceAlphaMetadata> geometry, Table indices, Table uvs,
            Signature& output, std::string& error)
        try
        {
            const auto fail = [&](const char* reason) { error = reason; return false; };
            const auto& frame = context.featureFrameIdentity;
            const auto& mode = context.sceneGISampling;
            const RenderOutputExtent extent{context.view.viewportWidth, context.view.viewportHeight};
            if (!context.renderScene || !frame.IsValid() || !context.featureViewIdentity.IsValid() ||
                !extent.IsValid() || mode.CacheMode() == RenderSceneGICacheMode::Disabled ||
                !mode.HasValidCacheModes() || !topology.instanceCount ||
                topology.instanceCount != topology.records.size() || topology.instanceCount != geometry.size() ||
                topology.instanceCount != materials.size())
                return fail("Surface GI requires a current view and complete instance records");
            Signature next;
            next.registry = &registry;
            next.resourceRevision = registry.GetContentRevision();
            next.sceneRevision = frame.sceneRevision;
            next.view = context.featureViewIdentity;
            next.extent = extent;
            next.surfaceGeneration = frame.surfaceGeneration;
            next.configurationRevision = frame.configurationRevision;
            next.sampling = mode;
            next.topology = topology;
            if (!next.resourceRevision || !Snapshot(indices, next.indices) || !Snapshot(uvs, next.uvs))
                return fail("Surface GI requires resident index and UV tables");
            next.instances.reserve(topology.instanceCount);
            for (size_t i = 0; i < topology.records.size(); ++i)
            {
                const auto& row = topology.records[i];
                const auto& g = geometry[i];
                const auto& m = materials[i];
                const auto* object = context.renderScene->FindObject(row.entityId);
                const auto* mesh = registry.ResolveMesh(row.mesh);
                const RenderResourceHandle material{m.materialIdHigh, m.materialIdLow};
                if (!object || !mesh || !object->drawable || object->mesh != row.mesh ||
                    !row.meshContentRevision || object->meshContentRevision != row.meshContentRevision ||
                    registry.GetContentRevision(row.mesh) != row.meshContentRevision ||
                    !material.IsValid() || !registry.ResolveMaterial(material) ||
                    row.materialId != ((uint64{material.slot} << 32u) | material.generation) ||
                    !row.materialContentRevision || registry.GetContentRevision(material) != row.materialContentRevision ||
                    row.materialFlags != m.flags || row.materialWorkflow != m.workflow || m.sourceMaterialValid != 1u ||
                    row.baseColorUVSet != g.baseColorUVSet || g.baseColorUVSet > 1u)
                    return fail("Surface GI has stale instance, mesh or material metadata");

                SubmeshGPUInfo part;
                const auto streams = registry.ResolveSubmeshBuffers(row.mesh, row.submeshIndex, part);
                using Flag = RayTracingInstanceAlphaMetadataFlags;
                const auto flags = static_cast<Flag>(g.flags);
                const bool wide = mesh->createInfo.indexType == MeshUploadIndexType::UInt32;
                const uint64 end = uint64{part.indexOffset} + part.indexCount;
                if (!streams.IsValid() || !part.indexCount || part.indexCount % 3u ||
                    part.baseVertex < 0 || g.baseVertex != static_cast<uint32>(part.baseVertex) ||
                    g.baseVertex >= mesh->createInfo.vertexCount || g.indexElementOffset != part.indexOffset ||
                    (!wide && mesh->createInfo.indexType != MeshUploadIndexType::UInt16) ||
                    !HasFlag(flags, Flag::HasIndexBuffer) || HasFlag(flags, Flag::IndexFormatUInt32) != wide ||
                    HasFlag(flags, Flag::IndexFormatUInt16) == wide || g.indexBufferTableIndex >= indices.size() ||
                    indices[g.indexBufferTableIndex] != streams.indexBuffer || end > mesh->createInfo.indexCount ||
                    end > streams.indexBuffer->GetSize() / (wide ? 4u : 2u))
                    return fail("Surface GI index stream does not match the committed submesh");
                if (HasFlag(flags, Flag::HasUVBuffer))
                {
                    const auto* uv = g.baseColorUVSet == 0u ? streams.uvBuffer : streams.uv1Buffer;
                    if (!streams.HasTextureCoordinateSet(g.baseColorUVSet) || g.uvBufferTableIndex >= uvs.size() ||
                        uvs[g.uvBufferTableIndex] != uv || uv->GetSize() / sizeof(Vec2) < mesh->createInfo.vertexCount)
                        return fail("Surface GI UV stream does not match the committed mesh");
                }
                else if (g.uvBufferTableIndex != RVX_INVALID_INDEX || m.sourceTextureFlags)
                    return fail("Surface GI has an unresolved UV stream");

                auto& item = next.instances.emplace_back();
                if (mode.radianceMode != RenderSceneGIRadianceMode::Disabled)
                {
                    // RayTracingScene uses tightly packed float3 when the RHI
                    // reports no vertex stride. Bound the final position too.
                    const auto* positions = streams.positionBuffer;
                    const uint64 stride = positions->GetStride() ? positions->GetStride() : sizeof(Vec3);
                    if (!positions->GetResourceInstanceId().IsValid() || stride < sizeof(Vec3) ||
                        positions->GetSize() < sizeof(Vec3) ||
                        mesh->createInfo.vertexCount - 1u > (positions->GetSize() - sizeof(Vec3)) / stride)
                        return fail("Radiance GI requires a complete position stream");
                    item.position = {positions->GetResourceInstanceId(), positions->GetSize(), positions->GetStride()};
                }
                item.geometry = std::bit_cast<decltype(item.geometry)>(g);
                item.material = std::bit_cast<decltype(item.material)>(m);
                item.vertexCount = mesh->createInfo.vertexCount;
                item.indexCount = part.indexCount;
                for (int column = 0; column < 4; ++column)
                    for (int axis = 0; axis < 4; ++axis)
                    {
                        const float value = object->worldMatrix[column][axis];
                        if (!std::isfinite(value)) return fail("Surface GI has a non-finite instance transform");
                        item.world[column * 4 + axis] = std::bit_cast<uint32>(value);
                    }
            }
            if (next.resourceRevision != registry.GetContentRevision())
                return fail("Surface GI resources changed during capture");
            output = std::move(next);
            error.clear();
            return true;
        }
        catch (const std::bad_alloc&)
        {
            error = "Surface GI signature allocation failed";
            return false;
        }
        catch (const std::length_error&)
        {
            error = "Surface GI signature exceeds table limits";
            return false;
        }
    }

    [[nodiscard]] inline bool BuildSignature(const RenderPassRecordContext& context,
        const RenderResourceRegistry& registry, const RayTracingSceneManager& scene, IRHIDevice& device,
        Signature& output, std::string& error)
    {
        const auto& prepared = context.rayTracingScene;
        const auto& topology = scene.GetPreparedTLASStructuralSignature();
        if (!context.HasValidSceneGISampling() || !prepared.required ||
            !prepared.IsCompatibleWith(context.identity) ||
            context.identity.frameSequence != context.featureFrameIdentity.frameSequence ||
            !scene.GetStats().prepared || scene.GetTopLevelAS() != prepared.topLevelAS.Get() ||
            scene.GetStats().preparationGeneration != prepared.preparationGeneration ||
            topology.hash != prepared.structuralHash || scene.GetTopLevelBuildDesc().GetInstanceCount() != topology.instanceCount)
        {
            error = "Surface GI requires the current prepared TLAS and recording";
            return false;
        }
        if (!Detail::Capture(context, registry, topology, scene.GetMaterialRecords(), scene.GetGeometryRecords(),
                             scene.GetInstanceAlphaIndexBufferTable(), scene.GetInstanceAlphaUVBufferTable(), output, error))
            return false;
        output.device = &device;
        return true;
    }

    [[nodiscard]] inline bool AttachRadianceInputs(Signature& key, const RenderPassRecordContext& context,
        const Ref<SceneGIStaticTables>& tables, std::string& error)
    try
    {
        const auto fail = [&](const char* reason) { error = reason; return false; };
        const auto& frame = context.featureFrameIdentity;
        const auto& scene = context.renderScene;
        const auto& resources = context.lightingResources;
        if (!scene || !tables || !key.registry || !key.device || key.radiance ||
            key.sampling.radianceMode == RenderSceneGIRadianceMode::Disabled ||
            key.sampling != context.sceneGISampling || !context.HasValidSceneGISampling() ||
            key.view != context.featureViewIdentity || key.resourceRevision != key.registry->GetContentRevision())
            return fail("Radiance GI requires matching geometry, world and resource tables");
        RadianceInputs next;
        if (!Detail::CaptureWorld(key, scene->GetAcceptedHeader(), scene->GetPendingPresentedSceneReceipt(),
                                  scene->GetView(), frame, next) || next.seed != context.effectTime.deterministicSeed)
            return fail("Radiance GI scene receipt does not match the current recording");

        // Select validates the graph and frame-local plan identity. Only the
        // actual ordered, canonical lights enter the cross-frame signature.
        SceneGILights::Snapshot selected;
        if (!SceneGILights::Select(context, selected, error)) return false;
        if (!resources || !resources->textureIBLEnabled || !resources->MatchesEnvironmentGraphHandles(context.view))
            return fail("Radiance GI requires the current environment bindings");
        const auto& plan = *context.lightingPlan;
        if (const auto* light = plan.GetPrimaryDirectionalLight())
            next.directional = WorldLight{*light};
        next.locals.reserve(plan.GetLocalLights().size());
        for (const auto& light : plan.GetLocalLights())
            next.locals.push_back({light});

        next.tables = tables;
        next.sky = scene->GetSky();
        next.environment = scene->GetEnvironment();
        const auto& env = next.environment;
        const auto& ibl = plan.GetIBLRequest();
        const auto& registry = *key.registry;
        if (!ibl.requested || !ibl.inputsReady || !std::isfinite(env.intensity) ||
            ibl.normalizedIntensity != env.intensity || context.view.textureIBLIntensity != env.intensity ||
            !Detail::CaptureTexture(registry, env.irradianceTexture,
                                    resources->environmentIBLIrradianceView.Get(), next.irradiance) ||
            !Detail::CaptureTexture(registry, env.prefilteredTexture,
                                    resources->environmentIBLPrefilteredView.Get(), next.prefiltered) ||
            !Detail::CaptureTexture(registry, env.brdfLutTexture,
                                    resources->environmentIBLBRDFLUTView.Get(), next.lut) ||
            (env.localIrradianceTexture.IsValid() &&
             !Detail::CaptureTexture(registry, env.localIrradianceTexture, nullptr, next.local)) ||
            (next.sky.skyTexture.IsValid() &&
             !Detail::CaptureTexture(registry, next.sky.skyTexture, nullptr, next.background)) ||
            registry.GetContentRevision() != key.resourceRevision)
            return fail("Radiance GI requires the exact committed sky and IBL inputs");
        key.radiance.emplace(std::move(next));
        error.clear();
        return true;
    }
    catch (const std::bad_alloc&)
    {
        error = "Radiance GI signature allocation failed";
        return false;
    }

    // One serial presentation decision per Begin. GPU completion may lag or
    // arrive out of order. Only contiguous accepted frames form a generation.
    class Timeline
    {
    public:
        [[nodiscard]] uint64 Begin(Signature&& key, uint64 sequence, uint64 previousPresentedSequence) noexcept
        {
            if (!m_key || m_pending || !sequence || !previousPresentedSequence ||
                previousPresentedSequence != m_presented || sequence - 1u != m_presented || *m_key != key)
            {
                Invalidate();
                if (++m_generation == 0) ++m_generation;
                m_key.emplace(std::move(key));
                m_first = sequence;
            }
            m_pending = sequence;
            return m_generation;
        }

        void Presented(uint64 generation, uint64 sequence, bool qualified) noexcept
        {
            if (!m_key || generation != m_generation || !sequence || sequence != m_pending) return;
            if (!qualified)
            {
                Invalidate();
                return;
            }
            m_pending = 0;
            m_presented = sequence;
        }

        void Invalidate() noexcept
        {
            m_key.reset();
            m_first = m_pending = m_presented = m_published = 0;
        }

        [[nodiscard]] bool Publish(uint64 generation, uint64 sequence) noexcept
        {
            if (!m_key || generation != m_generation || !sequence || sequence < m_first ||
                sequence > m_presented || sequence <= m_published ||
                (m_pending ? m_pending : m_presented) - sequence > 8u ||
                !m_key->sampling.HasValidCacheModes() || m_key->sampling.CacheMode() < RenderSceneGICacheMode::Fill ||
                (m_key->sampling.radianceMode != RenderSceneGIRadianceMode::Disabled &&
                 (!m_key->radiance || !m_key->radiance->tables)))
                return false;
            m_published = sequence;
            return true;
        }

        [[nodiscard]] uint64 Readable(uint64 currentSequence) const noexcept
        {
            if (!m_key || !m_published || currentSequence <= m_published ||
                currentSequence < (m_pending ? m_pending : m_presented) || currentSequence - m_published > 8u)
                return 0;
            const auto mode = m_key->sampling.CacheMode();
            return mode == RenderSceneGICacheMode::Verify || mode == RenderSceneGICacheMode::Reuse ? m_published : 0;
        }

    private:
        std::optional<Signature> m_key;
        uint64 m_generation = 0;
        uint64 m_first = 0;
        uint64 m_pending = 0;
        uint64 m_presented = 0;
        uint64 m_published = 0;
    };
}
