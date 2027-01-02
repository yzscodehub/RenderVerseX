#include "Render/RayTracing/DiffuseGI.h"
#include "Core/Log.h"

#include "Graph/RenderSetupRecorder.h"
#include "RayTracing/DiffuseGICompletion.h"
#include "RayTracing/IncidentTrace.h"
#include "RayTracing/IrradianceRecovery.h"
#include "RayTracing/PointBounceDiagnostics.h"
#include "RayTracing/PointLightGI.h"
#include "RayTracing/SceneGIAdaptiveReadback.h"
#include "RayTracing/SceneGICaptureRequest.h"
#include "RayTracing/SceneGICounters.h"
#include "RayTracing/SceneGIGather.h"
#include "RayTracing/SceneGILights.h"
#include "RayTracing/SceneGIMaterial.h"
#include "RayTracing/SceneGIReplay.h"
#include "RayTracing/SceneGIScreenSlots.h"
#include "RayTracing/SceneGIScreenSurfaces.h"
#include "RayTracing/SceneGISurfaceCache.h"
#include "RayTracing/SceneGITraceBands.h"
#include "Render/Graph/ResourceViewCache.h"
#include "Render/Lighting/LightingFramePlan.h"
#include "Render/PipelineCache.h"
#include "Render/Pipelines/RayTracingPipelines.h"
#include "Render/RayTracing/RayTracingSceneManager.h"
#include "Render/RayTracing/SceneGIRequirements.h"
#include "Resources/RenderResourceRegistry.h"
#include "Resources/RenderSubmissionTracker.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <new>
#include <span>
#include <unordered_map>
#include <vector>

namespace RVX
{
    struct SceneGIStaticCache
    {
        Ref<SceneGIStaticTables> tables;
    };

    struct DiffuseGIFrame final : RefCounted, IncidentScene
    {
        uint64 sequence = 0;
        RenderPassRecordIdentity recording{};
        RenderFrameIdentity frameIdentity{};
        RenderViewIdentity viewIdentity{};
        uint64 preparationGeneration = 0;
        uint64 structuralHash = 0;
        uint64 exposureHash = 0;
        uint64 planIdentity = 0;
        bool environmentOnly = false;
        GPUCompletionToken completion{};
        bool dispatched = false;
        bool readbackRecorded = false;
        bool presented = false;
        bool abandoned = false;
        bool litReflections = false;
        bool captureLobeBounds = false;
        bool bandedTrace = false;
        PointBounce::Light pointLight{};
        PointLightGI::Snapshot pointLights{};
        SceneGILights::Snapshot sceneSelection{};
        RenderSceneGIStats sceneStats{};
        RenderSceneGISamplingSettings sampling{};
        uint32 screenEligible = 0;
        uint32 screenBlocked = 0;
        uint64 gatherRequest = 0;
        uint64 gatherTick = 0;
        std::unique_ptr<SceneGIReplay::Capture> replay;
        std::unique_ptr<SceneGIAdaptive::Observation> adaptive;
        uint32 segmentLimit = 0;
        std::array<uint32, 4> extentSamplesSeed{};

        [[nodiscard]] uint64 CounterBytes() const noexcept
        {
            if (adaptive) return SceneGIReplay::AdaptiveBytes(width, height, adaptive->request != 0u);
            if (gatherRequest) return SceneGIGather::RVX_OBSERVATION_BYTES;
            if (sceneTransport)
                return (sampling.screenTrace || sampling.gatherProbes) ? 192u : 128u;
            if (pointLights.enabled)
                return PointLightGI::RVX_COUNTER_BYTES;
            return pointLight.lightId != 0 ? sizeof(PointBounce::Counters) : PointBounce::RVX_GI_BASE_BYTES;
        }
        [[nodiscard]] uint64 ClearBytes() const noexcept
        {
            // The plan shader overwrites every map record before any trace.
            return adaptive ? SceneGIReplay::RVX_ADAPTIVE_HEADER_BYTES : CounterBytes();
        }

        IRHIDevice* device = nullptr;
        RHIPipelineRef pipeline;
        RHIShaderTableRef table;
        RHIDescriptorSetLayoutRef layout;
        RayTracingPipelineDependencies pipelineDependencies;
        RHIBufferRef constants;
        RHIBufferRef zero;
        RHIBufferRef counters;
        RHIBufferRef readback;
        RGBufferHandle constantHandle{}, zeroHandle{}, counterHandle{}, readbackHandle{};
        RGTextureHandle output{}, response{};
        RGTextureHandle pointOutput{};
    };

    namespace
    {
        bool EnvironmentOnly(const RenderPassRecordContext& context)
        {
            return !context.enableSplitPointLightGIHistory && !context.enablePointLightDiffuseGI &&
                   !context.pointBounceProbe && !context.litReflections &&
                   context.diffuseGIDiagnosticView == RenderDiffuseGIDiagnosticView::Beauty &&
                   context.lightingPlan && !context.lightingPlan->GetPrimaryDirectionalLight() &&
                   context.lightingPlan->GetLocalLights().empty();
        }

        bool RecordTrace(RenderFeatureGraphBuilder& graph, const Ref<DiffuseGIFrame>& frame,
                         const IncidentDispatch& dispatch, bool primary)
        {
            struct TraceData
            {
                Ref<DiffuseGIFrame> owner;
                Ref<IncidentTrace> trace;
                bool primary = false;
            };
            return graph.AddPass<TraceData>(dispatch.name, RenderGraphPassType::RayTracing,
                [frame, trace = MakeRef<IncidentTrace>(dispatch), primary](RenderGraphBuilder& b, TraceData& d)
                {
                    d.owner = frame;
                    d.trace = trace;
                    d.primary = primary;
                    d.trace->Declare(b, *d.owner);
                    if (primary && d.owner->replay)
                        d.owner->replay->Declare(b, *d.owner);
                },
                [](const TraceData& d, RenderGraphPassContext& c)
                {
                    if (!c.RetainSubmissionResource(Ref<RefCounted>(d.owner)))
                    {
                        c.MarkExecutionFailed("GI descriptor or submission retention failed");
                        return;
                    }
                    if (!d.trace->Execute(c, *d.owner, *d.owner->device, d.owner->sequence) || !d.primary)
                        return;
                    if (d.owner->replay &&
                        !d.owner->replay->Execute(c, *d.owner, *d.owner->device, d.owner->sequence))
                    {
                        c.MarkExecutionFailed("Scene GI same-frame replay did not record all controls");
                        return;
                    }
                    d.owner->dispatched = true;
                });
        }

        struct GIConstants
        {
            Mat4 inverseViewProjection = Mat4Identity();
            Vec4 cameraAndDistance{};
            std::array<uint32,4> extentSamplesSeed{};
            Vec4 environmentAndBias{};
            PointBounce::Constants pointBounce{};
        };
        static_assert(offsetof(GIConstants, pointBounce) == 112);
        static_assert(sizeof(GIConstants) == 224);

        RHIBufferRef Upload(IRHIDevice& device, const void* source, uint64 size,
            uint32 stride, RHIBufferUsage usage, const char* name)
        {
            RHIBufferDesc desc;
            desc.size = size; desc.stride = stride; desc.memoryType = RHIMemoryType::Upload;
            desc.usage = usage; desc.debugName = name;
            auto buffer = device.CreateBuffer(desc);
            if (!buffer) return {};
            auto* bytes = buffer->Map();
            if (!bytes) return {};
            std::memcpy(bytes, source, static_cast<size_t>(size));
            if (!buffer->CommitMappedWrite()) return {};
            return buffer;
        }

        constexpr uint32 RVX_SCREEN_TAG = 0x53434e32u;
        constexpr uint32 RVX_GATHER_TAG = 0x47415432u;
        static_assert(sizeof(PointBounce::Counters) >= SceneGIGather::RVX_OBSERVATION_BYTES);

        bool ResolveSceneSupplement(
            DiffuseGIFrame& frame, const RenderResourceRegistry& registry,
            const RayTracingSceneManager& scene, std::vector<uint64>& textureIds,
            const RenderPassRecordContext& context, const LightingOutputs& lighting,
            const SceneTextures* screenSurfaces, std::string& error)
        {
            const ScopedRenderSetupMeasurement measure("SceneGI.Supplement");
            const auto& materials = scene.GetMaterialRecords();
            const auto& geometry = scene.GetGeometryRecords();
            const auto& topology = scene.GetPreparedTLASStructuralSignature();
            if (topology.records.size() != materials.size() ||
                topology.instanceCount != materials.size() || geometry.size() != materials.size())
            {
                error = "Scene GI has no matching prepared TLAS instance order";
                return false;
            }
            std::vector<uint64> revisions;
            revisions.reserve(materials.size());
            for (size_t i = 0; i < materials.size(); ++i)
            {
                const auto& record = topology.records[i];
                const auto& row = materials[i];
                const uint64 key = (uint64{row.materialIdHigh} << 32u) | row.materialIdLow;
                if (record.materialId != key || !record.meshContentRevision ||
                    record.meshContentRevision != registry.GetContentRevision(record.mesh))
                {
                    error = "Scene GI material or geometry is stale at prepared instance " + std::to_string(i);
                    return false;
                }
                revisions.push_back(record.materialContentRevision);
            }
            textureIds = scene.GetInstanceMaterialTextureTable();
            std::vector<SceneGIMaterialRecord> extra;
            if (!BuildSceneGIMaterials(registry, materials, geometry, textureIds, extra, error, revisions))
                return false;
            for (size_t i = 0; i < extra.size(); ++i)
            {
                if ((extra[i].transport.header[1] & RVX_MATERIAL_TRANSPORT_SOLID) == 0u)
                    continue;
                const auto& record = topology.records[i];
                const auto* mesh = registry.ResolveMesh(record.mesh);
                if (!mesh || !mesh->FindSolidBox(record.submeshIndex))
                {
                    error = "Scene GI solid transport requires a verified closed submesh";
                    return false;
                }
            }
            if (screenSurfaces)
            {
                const ScopedRenderSetupMeasurement slotsTimer("SceneGI.ScreenSlots");
                std::vector<SceneGIScreen::Slot> slots;
                const uint32 count = lighting.materialParameterTableMetadata.slotCount;
                if (!SceneGIScreen::BuildSlots(context, registry, scene, extra, count, slots, error))
                    return false;
                // The material prefix may be followed by at most 256
                // min/max corner pairs for conservative transparent hazards.
                if (!count || slots.size() < count || slots.size() - count > 512u ||
                    ((slots.size() - count) & 1u) || slots[0].materialRow != RVX_SCREEN_TAG ||
                    slots[0].slot >= count || slots[0].slot > materials.size() || slots[0].generation > 1u ||
                    (slots[0].generation && (slots[0].slot || slots.size() != count)) || slots[0].eligible != count)
                {
                    error = "Screen GI material table header is invalid";
                    return false;
                }
                auto& screen = frame.screen.emplace();
                screen.baseColor = screenSurfaces->gBuffer0;
                screen.emission = screenSurfaces->gBuffer2;
                screen.identity = screenSurfaces->gBuffer3;
                screen.rowCount = static_cast<uint32>(slots.size());
                frame.screenEligible = slots[0].slot;
                frame.screenBlocked = slots[0].generation;
                screen.slots = Upload(*frame.device, slots.data(), slots.size() * sizeof(slots[0]),
                    sizeof(slots[0]), RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource,
                    "SceneGIScreenSlots");
                if (!screen.slots)
                {
                    error = "Screen GI slot allocation failed";
                    return false;
                }
            }
            frame.supplement = Upload(*frame.device, extra.data(), extra.size() * sizeof(extra[0]),
                sizeof(extra[0]), RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource, "SceneGIHitMaterials");
            if (!frame.supplement)
            {
                error = "Scene GI material supplement allocation failed";
                return false;
            }
            frame.sceneStats.materials = static_cast<uint32>(extra.size());
            frame.sceneStats.textures = static_cast<uint32>(textureIds.size());
            return true;
        }

        bool ImportIncidentTextures(RenderFeatureGraphBuilder& graph, RenderPassRecordResults& results,
                                    const RenderResourceRegistry& registry, ResourceViewCache& views,
                                    IncidentScene& frame, std::span<const uint64> ids, std::string& error)
        {
            const auto fail = [&error](const char* message) { error = message; return false; };
            const ScopedRenderSetupMeasurement measure("Incident.TextureImports");
            if (ids.size() > (frame.sceneTransport ? RVX_SCENE_GI_TABLE_CAPACITY : 256u))
                return fail("GI texture table exceeds capacity");
            if (ids.empty()) return true;
            // The graph owns transitions. Share the first raster import and
            // publish off-screen GI reads through the same submission ledger.
            auto& accesses = results.externalTextureAccesses;
            std::unordered_map<RenderResourceHandle, RGTextureHandle, RenderResourceHandleHash> imports;
            imports.reserve(accesses.size() + ids.size());
            for (const auto& access : accesses)
                imports.try_emplace(access.resource, access.graphTexture);
            frame.textures.reserve(ids.size());
            frame.textureHandles.reserve(ids.size());
            for (const uint64 id : ids)
            {
                const RenderResourceHandle handle{static_cast<uint32>(id >> 32), static_cast<uint32>(id)};
                const auto* texture = registry.ResolveTexture(handle);
                if (!texture || !texture->texture) return fail("GI material texture is not resident");
                if (!texture->accessSnapshot.subresourceOverrides.empty())
                    return fail("GI texture has non-uniform access provenance");
                auto* view = views.GetDefaultSRV(texture->texture.Get());
                if (!view) return fail("GI material texture view is unavailable");
                const auto [item, inserted] = imports.try_emplace(handle);
                if (inserted)
                    item->second = graph.ImportTexture(texture->texture, texture->accessSnapshot);
                const auto imported = item->second;
                if (!imported.IsValid()) return fail("GI material texture import failed");
                if (inserted) accesses.push_back({handle, imported});
                graph.SetExportState(imported, RHIResourceState::ShaderResource);
                frame.textures.emplace_back(view);
                frame.textureHandles.push_back(imported);
            }
            return true;
        }

        bool ImportIncidentMeshStreams(RenderFeatureGraphBuilder& graph, const RayTracingSceneManager& scene,
                                       const RenderResourceRegistry& registry, IncidentScene& frame, std::string& error)
        {
            const auto fail = [&error](const char* message) { error = message; return false; };
            const ScopedRenderSetupMeasurement measure("Incident.MeshImports");
            const std::array<const std::vector<RHIBuffer*>*, 4> tables{
                &scene.GetInstanceAlphaIndexBufferTable(), &scene.GetInstanceAlphaUVBufferTable(),
                &scene.GetInstanceAlphaNormalBufferTable(), &scene.GetInstanceAlphaTangentBufferTable()};
            size_t count = 0;
            for (const auto* table : tables)
            {
                if (table->size() > (frame.sceneTransport ? RVX_SCENE_GI_TABLE_CAPACITY : 128u))
                    return fail("GI geometry table exceeds capacity");
                count += table->size();
            }
            std::vector<RHIBuffer*> requests;
            requests.reserve(count);
            for (const auto* table : tables)
                requests.insert(requests.end(), table->begin(), table->end());
            std::vector<RHIBufferAccessSnapshot> accesses;
            if (!registry.ResolveMeshBufferAccesses(requests, accesses))
                return fail("GI mesh access provenance unavailable");

            size_t cursor = 0;
            for (size_t i = 0; i < tables.size(); ++i)
            {
                frame.meshBuffers[i].reserve(tables[i]->size());
                frame.meshHandles[i].reserve(tables[i]->size());
                for (auto* buffer : *tables[i])
                {
                    const auto& access = accesses[cursor++];
                    frame.meshBuffers[i].emplace_back(buffer);
                    const auto imported = graph.ImportBuffer(frame.meshBuffers[i].back(), access);
                    if (!imported.IsValid()) return fail("GI mesh import failed");
                    graph.SetExportAccess(imported, access.uniformAccess);
                    frame.meshHandles[i].push_back(imported);
                }
            }
            return true;
        }

        constexpr uint32 RVX_PROBE_CLASSIFY = 4u;
        constexpr uint32 RVX_PROBE_SPATIAL = 8u;

        uint32 SamplingPhase(const RenderPassRecordContext& context) noexcept
        {
            return static_cast<uint32>(context.effectTime.simulationTick) ^
                   (context.effectTime.deterministicSeed * 0x9e3779b9u);
        }

        bool ReadSceneCounters(DiffuseGIFrame& frame, const PointBounce::Counters& counts)
        {
            const auto& lights = frame.sceneSelection;
            const uint64 pixels = uint64{frame.width} * frame.height;
            const uint32 spp = frame.extentSamplesSeed[2];
            if (frame.litReflections &&
                (frame.sampling.Flags() != 0u ||
                 !SceneGICounters::RepresentableLitTotals(frame.width, frame.height, spp,
                     frame.segmentLimit, counts[0], counts[10], counts[15])))
                return false;

            if (counts[26] != 0u)
            {
                float32 peak = 0.0f;
                std::memcpy(&peak, &counts[26], sizeof(peak));
                RVX_RENDER_INFO("Scene GI range: frame={}, incidentPeak={}, storedPeak={}",
                                frame.sequence, peak, peak * 0.0625f);
            }
            if (counts[22] > 32u || counts[23] > 32u || counts[17] || !frame.sceneStats.tablesReused)
                RVX_RENDER_INFO("Scene GI paths: frame={}, limit={}, longest={}, shadowLongest={}, "
                                "unresolved={}, endpointStops={}", frame.sequence, frame.segmentLimit,
                                counts[22], counts[23], counts[17], counts[24]);
            if (counts[17])
                RVX_RENDER_ERROR("Scene GI visibility truncated: frame={}, unresolved={}, endpointStops={}, "
                                 "limit={}, longest={}, shadowLongest={}, evaluations={}, shadows={}, visible={}",
                                 frame.sequence, counts[17], counts[24], frame.segmentLimit, counts[22],
                                 counts[23], counts[21], counts[15], counts[16]);
            const uint32 flags = frame.sampling.Flags();
            const uint32 version = flags ? RenderSceneGISamplingSettings::VersionForFlags(flags) : 0u;
            // Version four is the first to require more than eight flag bits.
            const uint32 dispatch = frame.segmentLimit | (flags << 8u) | (version << (version >= 4u ? 24u : 16u));
            if (counts[22] > frame.segmentLimit || counts[23] > frame.segmentLimit ||
                counts[24] > counts[17] || counts[25] != dispatch ||
                counts[12] != SceneGILights::RVX_TAG ||
                counts[13] != static_cast<uint32>(frame.sequence) ||
                counts[14] != static_cast<uint32>(frame.sequence >> 32u) ||
                counts[18] != lights.directionalCount || counts[19] != lights.pointCount ||
                counts[20] != lights.spotCount || counts[8] > pixels)
                return false;
            auto& evidence = frame.sceneStats;
            evidence.lightContentKey = lights.contentKey;
            evidence.directionalCount = counts[18];
            evidence.pointCount = counts[19];
            evidence.spotCount = counts[20];
            evidence.receivers = counts[8];
            evidence.lightEvaluations = counts[21];
            evidence.shadowRays = counts[15];
            evidence.shadowVisible = counts[16];
            evidence.shadowTruncated = counts[17];
            evidence.litReflections = frame.litReflections;
            if (flags)
            {
                evidence.sampling = RenderSceneGISamplingStats{
                    version, flags, frame.extentSamplesSeed[2], frame.segmentLimit, counts[27], counts[28],
                    counts[29], counts[30], counts[31]};
            }
            else if (frame.bandedTrace)
            {
                if (!SceneGITraceBands::Complete(frame.width, frame.height, counts[27], counts[28],
                                                 counts[29], counts[30], counts[31]))
                    return false;
            }
            else if (counts[27] || counts[28] || counts[29] || counts[30] || counts[31])
                return false;
            if (frame.sampling.screenTrace)
            {
                if (!frame.screen || !evidence.sampling || counts[32] != RVX_SCREEN_TAG ||
                    counts[42] != frame.screenEligible || counts[43] != frame.screenBlocked ||
                    counts[44] || counts[45] || counts[46] || counts[47])
                    return false;
                evidence.sampling->screen = RenderSceneGIScreenStats{
                    counts[33], counts[34], counts[35], counts[36], counts[37], counts[38],
                    counts[39], counts[40], counts[41], counts[42], counts[43]};
            }
            if (frame.sampling.gatherProbes)
            {
                if (frame.screen || !evidence.sampling || counts[32] != RVX_GATHER_TAG ||
                    counts[33] != frame.width || counts[34] != frame.height || counts[11] || counts[47])
                    return false;
                evidence.sampling->gather = RenderSceneGIGatherStats{
                    counts[33], counts[34], counts[35], counts[36], counts[37], counts[38],
                    counts[39], counts[40], counts[41], counts[42], counts[43], counts[44],
                    counts[45], counts[46], counts[47]};
            }
            if ((frame.sampling.CacheMode() != RenderSceneGICacheMode::Disabled) != bool(frame.surface) ||
                (frame.surface && (!evidence.sampling || frame.surface->mode != frame.sampling.CacheMode() ||
                                   frame.surface->radiance != (version == 4u) ||
                                   !frame.surface->Decode(*evidence.sampling))))
                return false;
            if ((version == 5u) != bool(frame.adaptive)) return false;
            if (frame.adaptive)
            {
                if (!evidence.sampling || !frame.adaptive->stats ||
                    frame.adaptive->mode != frame.sampling.adaptiveMode) return false;
                evidence.sampling->adaptive = frame.adaptive->stats;
            }
            if (!SceneGICounters::Consistent(evidence, counts[0], counts[2], counts[10],
                                             frame.extentSamplesSeed[2], frame.segmentLimit, counts[3]))
                return false;
            if (frame.bandedTrace && frame.captureLobeBounds)
            {
                RVX_RENDER_INFO(
                    "RVX_GI_BANDS frame={} width={} height={} spp={} count={} mask={} rows={} pixels={}",
                    frame.sequence, frame.width, frame.height, spp, counts[30], counts[27],
                    counts[28], counts[29]);
            }
            if (frame.litReflections)
            {
                const uint32 combined = SceneGILights::SegmentLimit(frame.width, frame.height, spp, true);
                if (combined < frame.segmentLimit &&
                    (frame.captureLobeBounds || counts[22] > combined || counts[23] > combined))
                {
                    RVX_RENDER_INFO(
                        "RVX_GI_LOBE_BOUNDS frame={} width={} height={} spp={} limit={} maximum={} "
                        "rays={} hits={} reflected={} shadows={} pathMax={} shadowMax={}",
                        frame.sequence, frame.width, frame.height, spp, frame.segmentLimit,
                        pixels * spp * frame.segmentLimit * 2u, counts[0], counts[2], counts[10],
                        counts[15], counts[22], counts[23]);
                }
            }
            if (frame.gatherRequest)
            {
                uint64 fallback = 0;
                for (size_t i = 48; i < 57; ++i) fallback += counts[i];
                if (counts[57] != 0x47524a31u || fallback != counts[39]) return false;
                RVX_RENDER_INFO(
                    "RVX_GI_GATHER_REJECTIONS frame={} request={} tick={} seed={} receivers={} fallback={} "
                    "partial={} surface={} masked={} material={} motion={} noAnchor={} otherSlot={} plane={} disconnected={}",
                    frame.sequence, frame.gatherRequest, frame.gatherTick, frame.extentSamplesSeed[3],
                    counts[8], counts[39], counts[48], counts[49], counts[50], counts[51], counts[52],
                    counts[53], counts[54], counts[55], counts[56]);
            }
            return true;
        }

        RGTextureViewHandle ReadTexture(RenderGraphBuilder& builder, RGTextureHandle texture,
            RHITextureViewDesc desc = {}, RHIShaderStage stage = RHIShaderStage::AllRayTracing)
        {
            const auto* resource = builder.GetTextureDesc(texture);
            if (!resource) return {};
            desc.type = RHITextureViewType::ShaderResource;
            desc.format = resource->format; desc.dimension = resource->dimension;
            auto view = builder.CreateTextureView(texture, desc);
            return builder.Read(view, MakeRGAccessDesc(RHIResourceState::ShaderResource,
                stage));
        }
    }

    DiffuseGI::DiffuseGI() = default;
    DiffuseGI::~DiffuseGI() = default;
    void DiffuseGI::Initialize(IRHIDevice* device, PipelineCache* pipelines,
        RayTracingSceneManager* scene, RenderResourceRegistry* resources,
        ResourceViewCache* views, RenderSubmissionTracker* submissions)
    {
        ReleaseSceneTables();
        m_surfaceCache.reset();
        m_adaptiveHistory.reset();
        m_device=device; m_pipelines=pipelines; m_scene=scene; m_resources=resources;
        m_rtPipelines = pipelines ? pipelines->GetRayTracingPipelineProvider() : nullptr;
        m_views=views; m_submissions=submissions;
    }

    uint64 DiffuseGI::GetResourceContentRevision() const noexcept
    {
        return m_resources ? m_resources->GetContentRevision() : 0;
    }

    static bool RecordSpatial(IRHIDevice* device, IRayTracingPipelineProvider* pipelines,
        RenderFeatureGraphBuilder& graph, const RenderPassRecordContext& context, const LightingOutputs& lighting,
        RGTextureHandle input, RGTextureHandle& output, std::string& error, std::span<const GISpatialStep> steps,
        SceneGIReplay::Capture* repeatPlan = nullptr);

    bool DiffuseGI::Record(RenderFeatureGraphBuilder& graph,
        const RenderPassRecordContext& context, const LightingOutputs& lighting,
        RGTextureHandle& irradiance, std::string& error, RGTextureHandle* pointIrradiance,
        const SceneTextures* screenSurfaces, uint64 previousSurfacePresentation)
    {
        irradiance={}; Poll();
        const auto fail = [&error](const char* message) { error=message; return false; };
        const bool split = context.enableSplitPointLightGIHistory;
        if (pointIrradiance)
            *pointIrradiance = {};
        if (split != (pointIrradiance != nullptr) || pointIrradiance == &irradiance ||
            (split && (!context.enablePointLightDiffuseGI || context.pointBounceProbe || context.litReflections ||
                (context.diffuseGIDiagnosticView != RenderDiffuseGIDiagnosticView::Beauty &&
                 context.diffuseGIDiagnosticView != RenderDiffuseGIDiagnosticView::TemporalDiffuse))))
            return fail("Separate GI requires two distinct outputs and the diffuse point-light domain");
        if (!m_device || !m_rtPipelines || !m_scene || !m_resources || !m_views || !m_submissions ||
            !m_device->GetCapabilities().supportsRaytracingPipeline || !context.MatchesTargetGraph(graph.GetGraph()) ||
            lighting.frameIdentity != context.featureFrameIdentity || lighting.viewIdentity != context.featureViewIdentity ||
            context.identity.viewOrdinal != 0 ||
            !context.rayTracingScene.IsCompatibleWith(context.identity) ||
            !context.rayTracingScene.topLevelAS || !context.lightingResources || !context.results ||
            !context.lightingResources->textureIBLEnabled ||
            !lighting.baseIndirectDiffuse.IsValid() || !lighting.diffuseResponse.IsValid() ||
            !lighting.worldNormal.IsValid() || !lighting.exposureState.IsValid())
            return fail("Required GI scene, diffuse surface, exposure or environment input is unavailable");
        if (m_completed.invalidSamples != 0)
        {
            error="GI GPU transport failed: frame="+std::to_string(m_completed.frameSequence)+
                ", rays="+std::to_string(m_completed.rays)+", invalid="+std::to_string(m_completed.invalidSamples);
            return false;
        }
        if (!context.HasValidSceneGISampling())
            return fail("Experimental Scene GI sampling requires one-sample diffuse beauty");
        if (context.enableSceneGI && (!SupportsSceneGI(m_device->GetCapabilities()) ||
            split || context.enablePointLightDiffuseGI || context.pointBounceProbe))
            return fail("Scene GI requires a standalone supported trace layout");
        if (context.sceneGISampling.screenTrace != (screenSurfaces != nullptr))
            return fail("Screen GI surfaces do not match the requested trace variant");
        const bool gather = context.sceneGISampling.gatherProbes;
        const bool adaptive = context.sceneGISampling.adaptiveMode != RenderSceneGIAdaptiveMode::Disabled;
        if (adaptive && (!gather || !SupportsAdaptiveSceneGI(m_device->GetCapabilities())))
            return fail("Adaptive scene GI requires the extended probe planning layout");
        if (!adaptive && m_adaptiveHistory) m_adaptiveHistory->Invalidate();
        const bool captureSurface = context.sceneGISampling.surfaceMode != RenderSceneGISurfaceMode::Disabled;
        const bool captureRadiance = context.sceneGISampling.radianceMode != RenderSceneGIRadianceMode::Disabled;
        if (captureRadiance && (!gather || !SupportsRadianceSceneGI(m_device->GetCapabilities())))
            return fail("Radiance GI requires compact tracing and the extended frame layout");
        if (captureSurface && (!gather || !SupportsSurfaceSceneGI(m_device->GetCapabilities())))
            return fail("Surface GI requires compact tracing and the extended frame layout");
        if (!captureSurface && !captureRadiance && m_surfaceCache) m_surfaceCache->Invalidate();
        if (screenSurfaces || gather)
        {
            const auto& prepared = context.rayTracingScene;
            if (gather && !SupportsSceneGIProbe8(m_device->GetCapabilities()))
                return fail("Probe gather requires the compute and whole-scene ray tracing layouts");
            if (screenSurfaces && (!SupportsScreenSceneGI(m_device->GetCapabilities()) ||
                !MatchesSceneGIScreenSurfaces(graph, context, lighting, *screenSurfaces)))
                return fail("Screen GI requires current deferred surfaces and the extended scene layout");
            if (!prepared.required || !m_scene->GetStats().prepared ||
                m_scene->GetTopLevelAS() != prepared.topLevelAS.Get() ||
                m_scene->GetStats().preparationGeneration != prepared.preparationGeneration ||
                m_scene->GetPreparedTLASStructuralSignature().hash != prepared.structuralHash)
                return fail("Scene GI material rows require this exact TLAS preparation");
        }
        if (!context.enableSceneGI)
            ReleaseSceneTables();
        if(!context.enableSceneGI && context.litReflections && (!context.lightingPlan ||
            context.lightingPlan->GetPrimaryDirectionalLight()!=nullptr ||
            !context.lightingPlan->GetLocalLights().empty()))
            return fail("Incident-lit reflection transport currently admits environment/emissive scenes only");
        if (m_pending.size()>=8)
        {
            error="GI completion backlog: oldest="+std::to_string(m_pending.front()->sequence)+
                ", tokenCount="+std::to_string(m_pending.front()->completion.count);
            return false;
        }
        if (std::any_of(m_pending.begin(),m_pending.end(),
            [&context](const auto& frame){return frame->sequence==context.identity.frameSequence;}))
            return fail("GI duplicate frame recording identity");
        auto frame=MakeRef<DiffuseGIFrame>();
        frame->device=m_device;
        frame->sequence=context.identity.frameSequence;
        frame->recording = context.identity;
        frame->frameIdentity = lighting.frameIdentity;
        frame->viewIdentity = lighting.viewIdentity;
        frame->preparationGeneration = context.rayTracingScene.preparationGeneration;
        frame->structuralHash = context.rayTracingScene.structuralHash;
        frame->exposureHash = lighting.exposureStateContentHash;
        frame->planIdentity = lighting.lightingPlanIdentity;
        frame->sceneTransport = context.enableSceneGI;
        frame->sampling = context.sceneGISampling;
        frame->environmentOnly = !frame->sceneTransport && EnvironmentOnly(context);
        if (frame->sceneTransport && !SceneGILights::Select(context, frame->sceneSelection, error))
            return false;
        if (!PointLightGI::Select(context, frame->pointLights) ||
            (frame->pointLights.enabled &&
             context.lightingPlan->GetIdentityHash() != context.lightingResources->lightingPlanIdentity))
            return fail("Point-light diffuse GI requires a matching plan with at most two point lights");
        if (context.pointBounceProbe)
        {
            frame->pointLight = PointBounce::SelectLight(context);
            if (m_device->GetBackendType() != RHIBackendType::DX12 || frame->pointLight.lightId == 0 ||
                context.lightingPlan->GetIdentityHash() != context.lightingResources->lightingPlanIdentity)
            {
                return fail("Raw point bounce requires a matching DX12 plan with one unshadowed point");
            }
        }
        frame->width=context.view.viewportWidth; frame->height=context.view.viewportHeight;
        frame->gatherRequest = SceneGIReplay::GatherRequest(context, frame->width, frame->height);
        if (frame->gatherRequest) frame->gatherTick = context.effectTime.simulationTick;
        if (adaptive)
        {
            frame->pipeline = RHIPipelineRef(m_rtPipelines->GetAdaptiveDiffuseGIPipeline());
            frame->table = RHIShaderTableRef(m_rtPipelines->GetAdaptiveDiffuseGIShaderTable());
            frame->layout = RHIDescriptorSetLayoutRef(m_rtPipelines->GetAdaptiveDiffuseGISetLayout(0));
            frame->pipelineDependencies = m_rtPipelines->GetDependencies(RayTracingPipelineKind::AdaptiveDiffuseGI);
            frame->adaptive.reset(new (std::nothrow) SceneGIAdaptive::Observation());
            if (!m_adaptiveHistory) m_adaptiveHistory.reset(new (std::nothrow) SceneGIAdaptive::History());
            if (!frame->adaptive || !m_adaptiveHistory) return fail("Adaptive GI history allocation failed");
            frame->adaptive->mode = frame->sampling.adaptiveMode;
            frame->adaptive->request = SceneGIReplay::ColorRequest(context, frame->width, frame->height);
            frame->adaptive->tick = context.effectTime.simulationTick;
        }
        else if (captureRadiance)
        {
            frame->pipeline = RHIPipelineRef(m_rtPipelines->GetRadianceDiffuseGIPipeline());
            frame->table = RHIShaderTableRef(m_rtPipelines->GetRadianceDiffuseGIShaderTable());
            frame->layout = RHIDescriptorSetLayoutRef(m_rtPipelines->GetRadianceDiffuseGISetLayout(0));
            frame->pipelineDependencies = m_rtPipelines->GetDependencies(RayTracingPipelineKind::RadianceDiffuseGI);
        }
        else if (captureSurface)
        {
            frame->pipeline = RHIPipelineRef(m_rtPipelines->GetSurfaceDiffuseGIPipeline());
            frame->table = RHIShaderTableRef(m_rtPipelines->GetSurfaceDiffuseGIShaderTable());
            frame->layout = RHIDescriptorSetLayoutRef(m_rtPipelines->GetSurfaceDiffuseGISetLayout(0));
            frame->pipelineDependencies = m_rtPipelines->GetDependencies(RayTracingPipelineKind::SurfaceDiffuseGI);
        }
        else if (gather)
        {
            frame->pipeline = RHIPipelineRef(m_rtPipelines->GetGatherDiffuseGIPipeline());
            frame->table = RHIShaderTableRef(m_rtPipelines->GetGatherDiffuseGIShaderTable());
            frame->layout = RHIDescriptorSetLayoutRef(m_rtPipelines->GetGatherDiffuseGISetLayout(0));
            frame->pipelineDependencies = m_rtPipelines->GetDependencies(RayTracingPipelineKind::GatherDiffuseGI);
        }
        else if (screenSurfaces)
        {
            frame->pipeline = RHIPipelineRef(m_rtPipelines->GetScreenDiffuseGIPipeline());
            frame->table = RHIShaderTableRef(m_rtPipelines->GetScreenDiffuseGIShaderTable());
            frame->layout = RHIDescriptorSetLayoutRef(m_rtPipelines->GetScreenDiffuseGISetLayout(0));
            frame->pipelineDependencies = m_rtPipelines->GetDependencies(RayTracingPipelineKind::ScreenDiffuseGI);
        }
        else if (frame->sceneTransport)
        {
            frame->pipeline = RHIPipelineRef(m_rtPipelines->GetSceneDiffuseGIPipeline());
            frame->table = RHIShaderTableRef(m_rtPipelines->GetSceneDiffuseGIShaderTable());
            frame->layout = RHIDescriptorSetLayoutRef(m_rtPipelines->GetSceneDiffuseGISetLayout(0));
            frame->pipelineDependencies = m_rtPipelines->GetDependencies(RayTracingPipelineKind::SceneDiffuseGI);
        }
        else
        {
            frame->pipeline=RHIPipelineRef(split ? m_rtPipelines->GetLayeredDiffuseGIPipeline()
                                                 : m_rtPipelines->GetDiffuseGIPipeline());
            frame->table=RHIShaderTableRef(split ? m_rtPipelines->GetLayeredDiffuseGIShaderTable()
                                                 : m_rtPipelines->GetDiffuseGIShaderTable());
            frame->layout=RHIDescriptorSetLayoutRef(split ? m_rtPipelines->GetLayeredDiffuseGISetLayout()
                                                          : m_rtPipelines->GetDiffuseGISetLayout());
            frame->pipelineDependencies = m_rtPipelines->GetDependencies(split
                ? RayTracingPipelineKind::LayeredDiffuseGI : RayTracingPipelineKind::DiffuseGI);
        }
        frame->sampler=m_pipelines->GetEnvironmentIBLSamplerRef();
        frame->accelerationStructure=context.rayTracingScene.topLevelAS;
        if (!frame->pipeline || !frame->table || !frame->layout || !frame->sampler)
            return fail("Required cooked GI pipeline family is unavailable");
        const auto& materials=m_scene->GetMaterialRecords();
        const auto& geometry=m_scene->GetGeometryRecords();
        if (materials.empty() || materials.size()!=geometry.size()) return fail("GI material/geometry table mismatch");
        std::vector<uint64> sceneTextureIds;
        if (frame->sceneTransport)
        {
            if (!ResolveSceneSupplement(*frame, *m_resources, *m_scene, sceneTextureIds,
                                        context, lighting, screenSurfaces, error))
                return false;
            if (captureSurface || captureRadiance)
            {
                if (!m_surfaceCache) m_surfaceCache.reset(new (std::nothrow) SceneGISurface::Cache());
                frame->surface.reset(new (std::nothrow) SceneGISurface::Recording());
                if (!m_surfaceCache || !frame->surface) return fail("GI surface recording OOM");
                frame->surface->radiance = captureRadiance;
            }
        }
        else
        {
            for (const auto& material : materials)
                if (material.sourceMaterialValid!=1 || (material.sourceTextureFlags & ~31u)!=0 ||
                    material.shadingModel==1 || material.shadingModel>3)
                    return fail("GI material is missing or uses unsupported texture/shading extensions");
        }
        frame->materials=Upload(*m_device,materials.data(),materials.size()*sizeof(materials[0]),sizeof(materials[0]),
            RHIBufferUsage::Structured|RHIBufferUsage::ShaderResource,"GIMaterialSnapshot");
        frame->geometry=Upload(*m_device,geometry.data(),geometry.size()*sizeof(geometry[0]),sizeof(geometry[0]),
            RHIBufferUsage::Structured|RHIBufferUsage::ShaderResource,"GIGeometrySnapshot");
        std::array<uint8,256> constantsBytes{};
        GIConstants constants;
        constants.inverseViewProjection=context.view.inverseJitteredViewProjectionMatrix;
        constants.cameraAndDistance=Vec4(context.view.cameraPosition,1000.0f);
        if(frame->width==0 || frame->height==0 || context.diffuseGISamplesPerPixel==0 ||
            context.diffuseGISamplesPerPixel>16 ||
            (frame->sceneTransport && context.diffuseGISamplesPerPixel > 8u) ||
            uint64(frame->width)*frame->height > 0xffffffffu / (context.diffuseGISamplesPerPixel *
                (frame->sceneTransport && context.litReflections ? 128u : 64u)))
            return fail("GI extent/sample count exceeds the bounded diagnostic contract");
        constants.extentSamplesSeed={frame->width,frame->height,context.diffuseGISamplesPerPixel,
            SamplingPhase(context)};
        if (context.pointBounceProbe)
        {
            // For a world-space point p, clip.x > clip.w is exactly
            // dot(rightPlane, float4(p,1)) > 0 for this jittered DX12 view.
            const Mat4 rows = glm::transpose(context.view.jitteredViewProjectionMatrix);
            const Vec4 plane = rows[0] - rows[3];
            const float32 length = glm::length(Vec3(plane));
            if (!(length > 0.0f) || !std::isfinite(length) || !std::isfinite(plane.w))
                return fail("Point bounce requires a finite camera right plane");
            frame->extentSamplesSeed = constants.extentSamplesSeed;
            constants.pointBounce = PointBounce::MakeConstants(
                frame->pointLight, frame->sequence, *context.pointBounceProbe, plane / length);
        }
        frame->litReflections=context.litReflections;
        constants.environmentAndBias=Vec4(context.view.textureIBLIntensity,0.002f,0.001f,context.litReflections?1.0f:0.0f);
        std::memcpy(constantsBytes.data(),&constants,sizeof(constants));
        if (frame->sceneTransport)
        {
            constexpr size_t offset = offsetof(GIConstants, pointBounce);
            frame->extentSamplesSeed = constants.extentSamplesSeed;
            const auto packed = SceneGILights::Pack(frame->sceneSelection, frame->sequence);
            std::memcpy(constantsBytes.data() + offset, &packed, sizeof(packed));
            frame->segmentLimit = SceneGILights::TransportSegmentLimit(
                frame->width, frame->height, context.diffuseGISamplesPerPixel, frame->litReflections);
            frame->captureLobeBounds = frame->litReflections &&
                SceneGIReplay::ColorRequest(context, frame->width, frame->height) != 0u;
            if (!frame->segmentLimit)
                return fail("Scene GI cannot bound the requested per-pixel ray counts");
            static_assert(offset + sizeof(packed) == 176);
            const uint32 flags = frame->sampling.Flags();
            frame->bandedTrace = SceneGITraceBands::Required(
                m_device->GetBackendType(), frame->width, frame->height,
                context.diffuseGISamplesPerPixel, frame->litReflections, flags);
            const std::array<uint32, 4> launch{frame->segmentLimit, flags,
                flags ? RenderSceneGISamplingSettings::VersionForFlags(flags) : 0u,
                screenSurfaces ? RVX_SCREEN_TAG : (gather ? RVX_GATHER_TAG :
                    (frame->bandedTrace ? SceneGITraceBands::RVX_TAG : 0u))};
            std::memcpy(constantsBytes.data() + offset + sizeof(packed), launch.data(), sizeof(launch));
            if (screenSurfaces)
            {
                constexpr size_t projectionOffset = offset + sizeof(packed) + sizeof(launch);
                static_assert(projectionOffset == 192u && projectionOffset + sizeof(Mat4) == 256u);
                std::memcpy(constantsBytes.data() + projectionOffset,
                            &context.view.jitteredViewProjectionMatrix, sizeof(Mat4));
            }
        }
        else if (frame->pointLights.enabled)
        {
            // b6 has a mutually exclusive diagnostic tail. Keep the existing
            // point probe ABI and the ordinary zero-initialized path intact.
            static_assert(sizeof(PointLightGI::Constants) <= sizeof(PointBounce::Constants));
            const auto packed = PointLightGI::Pack(frame->pointLights, frame->sequence);
            std::memcpy(constantsBytes.data() + offsetof(GIConstants, pointBounce), &packed, sizeof(packed));
        }
        constexpr std::array<uint8, SceneGIReplay::RVX_ADAPTIVE_HEADER_BYTES> zero{};
        static_assert(sizeof(PointBounce::Counters) <= zero.size());
        if (frame->ClearBytes() > zero.size() || frame->CounterBytes() > 0xffffffffu)
            return fail("GI counter buffer exceeds the diagnostic address limit");
        frame->zero = Upload(*m_device, zero.data(), frame->ClearBytes(), 0,
                             RHIBufferUsage::CopySrc, "GICounterZero");
        RHIBufferDesc counters;
        counters.size = frame->CounterBytes();
        counters.usage = RHIBufferUsage::UnorderedAccess | RHIBufferUsage::CopyDst | RHIBufferUsage::CopySrc;
        counters.debugName="GICounters";
        frame->counters=m_device->CreateBuffer(counters);
        counters.memoryType=RHIMemoryType::Readback; counters.usage=RHIBufferUsage::CopyDst;
        counters.debugName="GICounterReadback";
        frame->readback=m_device->CreateBuffer(counters);
        if (!frame->materials || !frame->geometry || !frame->zero || !frame->counters || !frame->readback)
            return fail("GI immutable upload or diagnostic allocation failed");
        auto& raw=graph;
        frame->asStorage=context.rayTracingScene.topLevelASStorage;
        frame->materialHandle=raw.ImportBuffer(frame->materials,RHIResourceState::ShaderResource);
        frame->geometryHandle=raw.ImportBuffer(frame->geometry,RHIResourceState::ShaderResource);
        frame->zeroHandle=raw.ImportBuffer(frame->zero,RHIResourceState::CopySource);
        frame->counterHandle=raw.ImportBuffer(frame->counters,RHIResourceState::Common);
        frame->readbackHandle=raw.ImportBuffer(frame->readback,RHIResourceState::CopyDest);
        raw.SetExportState(frame->readbackHandle,RHIResourceState::CopyDest);
        frame->depth=context.view.depthTarget; frame->normal=lighting.worldNormal;
        frame->response=lighting.diffuseResponse; frame->exposure=lighting.exposureState;
        frame->reflectionGuide=lighting.reflectionGuide;
        frame->specularResponse=lighting.specularResponse;
        if(!frame->reflectionGuide.IsValid() || !frame->specularResponse.IsValid())
            return fail("Scene transport requires the exact selected-lobe guide and response");
        frame->environment=context.lightingResources->environmentIBLPrefiltered;
        auto environmentView=context.lightingResources->environmentIBLPrefilteredView;
        if (!environmentView) return fail("GI environment view is unavailable");
        frame->environmentDesc.subresourceRange=environmentView->GetSubresourceRange();
        if (frame->sceneTransport)
        {
            const auto& lights = *context.lightingResources;
            frame->sceneLights = lights.frozenLightResources;
            frame->lightConstantHandle = lights.lightConstants;
            frame->pointLightHandle = lights.pointLights;
            frame->spotLightHandle = lights.spotLights;
            frame->supplementHandle = raw.ImportBuffer(frame->supplement, RHIResourceState::ShaderResource);
            if (!frame->supplementHandle.IsValid())
                return fail("Scene GI supplementary material import failed");
            if (frame->screen)
            {
                auto& screen = *frame->screen;
                screen.slotHandle = raw.ImportBuffer(screen.slots, RHIResourceState::ShaderResource);
                if (!screen.slotHandle.IsValid())
                    return fail("Screen GI material slot import failed");
            }
        }
        const auto& ids = frame->sceneTransport ? sceneTextureIds : m_scene->GetInstanceMaterialTextureTable();
        try
        {
            if (!ImportIncidentTextures(graph, *context.results, *m_resources, *m_views, *frame, ids, error) ||
                !ImportIncidentMeshStreams(graph, *m_scene, *m_resources, *frame, error))
                return false;
        }
        catch (const std::bad_alloc&)
        {
            return fail("GI import OOM");
        }
        if (frame->sceneTransport)
        {
            auto& stats = frame->sceneStats;
            stats.indexBuffers = static_cast<uint32>(frame->meshBuffers[0].size());
            stats.uvBuffers = static_cast<uint32>(frame->meshBuffers[1].size());
            stats.normalBuffers = static_cast<uint32>(frame->meshBuffers[2].size());
            stats.tangentBuffers = static_cast<uint32>(frame->meshBuffers[3].size());
            for (const auto& row : geometry)
            {
                if (row.indexBufferTableIndex >= stats.indexBuffers ||
                    row.normalBufferTableIndex >= stats.normalBuffers ||
                    (row.uvBufferTableIndex != RVX_INVALID_INDEX && row.uvBufferTableIndex >= stats.uvBuffers) ||
                    (row.tangentBufferTableIndex != RVX_INVALID_INDEX &&
                     row.tangentBufferTableIndex >= stats.tangentBuffers))
                    return fail("Scene GI geometry references a missing physical buffer");
            }
            if (!m_sceneTables)
                m_sceneTables = std::make_unique<SceneGIStaticCache>();
            if (!PrepareSceneGITables(*m_device, *frame, frame->pipelineDependencies,
                                      GetResourceContentRevision(), m_sceneTables->tables, stats.tablesReused, error))
                return false;
            if (frame->adaptive)
            {
                auto& observation = *frame->adaptive;
                if (!m_adaptiveHistory->Prepare(observation.guide, *m_device, graph, context,
                                                previousSurfacePresentation, GetResourceContentRevision(), error))
                    return false;
                const auto control = observation.Constants();
                static_assert(sizeof(control) == 16u);
                std::memcpy(constantsBytes.data() + 192u, control.data(), sizeof(control));
            }
            if (frame->surface)
            {
                // Only the resolved material and mesh tables identify every
                // physical offscreen input, including supplemental textures.
                const ScopedRenderSetupMeasurement timer("SceneGI.CacheInputs");
                if (!m_surfaceCache->Prepare(*frame->surface, *m_device, graph, context, *m_resources, *m_scene,
                                             frame->sceneTables, previousSurfacePresentation, error))
                    return false;
                constexpr size_t controlOffset = offsetof(GIConstants, pointBounce) + sizeof(SceneGILights::Constants)
                                               + sizeof(std::array<uint32, 4>);
                const auto control = frame->surface->Constants();
                static_assert(controlOffset == 192u && controlOffset + sizeof(control) == 224u);
                std::memcpy(constantsBytes.data() + controlOffset, control.data(), sizeof(control));
            }
        }
        frame->constants = Upload(*m_device, constantsBytes.data(), 256, 0, RHIBufferUsage::Constant, "GIConstants");
        if (!frame->constants) return fail("GI constant upload failed");
        frame->constantHandle = raw.ImportBuffer(frame->constants, RHIResourceState::ConstantBuffer);
        if (!frame->constantHandle.IsValid()) return fail("GI constant import failed");
        auto desc=RHITextureDesc::Texture2D(frame->width,frame->height,RHIFormat::RGBA16_FLOAT,
            RHITextureUsage::ShaderResource|RHITextureUsage::UnorderedAccess);
        // Extra native copies require an explicit mask audit on this color
        // request. Ordinary traces, pixel probes and timed frames skip them.
        const uint64 replayRequest = SceneGIReplay::CaptureRequest(context, frame->width, frame->height);
        if (replayRequest) desc.usage = desc.usage | RHITextureUsage::CopySrc;
        desc.debugName="DiffuseGIPreExposedIrradiance";
        std::optional<IncidentDispatch::ProbeGrid> probeGrid;
        if (gather)
        {
            const uint64 columns = (uint64{frame->width} + 7u) / 8u;
            const uint64 rows = (uint64{frame->height} + 7u) / 8u;
            if (!columns || !rows || columns * rows * 4u > 0xffffffffu)
                return fail("Invalid probe grid or launch extent");
            const uint64 atlasHeight = frame->height + (columns * rows * 4u + frame->width - 1u) / frame->width;
            if (atlasHeight > 0xffffffffu / frame->width)
                return fail("Probe atlas would exceed the shader address range");
            probeGrid = IncidentDispatch::ProbeGrid{static_cast<uint32>(4u * columns),
                static_cast<uint32>(rows), static_cast<uint32>(atlasHeight), frame->CounterBytes(), adaptive};
            desc.height = probeGrid->atlasHeight;
            desc.debugName = "DiffuseGIDirectionalAtlas";
        }
        frame->output = graph.CreateTexture(desc, RenderWorkClass::Lighting);
        if(!frame->output.IsValid()) return fail("GI output allocation failed");
        if (split)
        {
            desc.debugName = "DiffuseGIPointIrradiance";
            frame->pointOutput = graph.CreateTexture(desc, RenderWorkClass::Lighting);
            if (!frame->pointOutput.IsValid())
                return fail("Point irradiance output allocation failed");
        }
        const IncidentDispatch primary{
            .name = "RayTracedDiffuseGI",
            .pipeline = frame->pipeline,
            .table = frame->table,
            .layout = frame->layout,
            .dependencies = frame->pipelineDependencies,
            .constants = frame->constants,
            .counters = frame->counters,
            .constantHandle = frame->constantHandle,
            .counterHandle = frame->counterHandle,
            .response = frame->response,
            .output = frame->output,
            .pointOutput = frame->pointOutput,
            .observer = {},
            .probeGrid = probeGrid};
        if (replayRequest)
        {
            static_assert(offsetof(GIConstants, pointBounce) + sizeof(SceneGILights::Constants) + sizeof(uint32) == 180u);
            frame->replay.reset(new (std::nothrow) SceneGIReplay::Capture());
            if (!frame->replay) return fail("GI replay OOM");
            const auto upload = [this](const auto& bytes)
            {
                return Upload(*m_device, bytes.data(), bytes.size(), 0,
                              RHIBufferUsage::Constant, "SceneGIReplayConstants");
            };
            if (!frame->replay->Prepare(*m_device, graph, primary, constantsBytes, replayRequest,
                    context.effectTime.simulationTick, frame->extentSamplesSeed[3],
                    frame->sampling, {frame->depth, frame->normal, lighting.materialIdentity, frame->response},
                    upload))
                return fail("Scene GI captured replay resources unavailable");
        }
        struct PassData { Ref<DiffuseGIFrame> frame; };
        if(!graph.AddPass<PassData>("DiffuseGICounterClear",RenderGraphPassType::Copy,
            [frame](RenderGraphBuilder& b,PassData& d)
            {
                d.frame = frame;
                b.Read(frame->zeroHandle, RHIResourceState::CopySource);
                b.Write(frame->counterHandle, RHIResourceState::CopyDest);
                if (frame->surface) frame->surface->DeclareClear(b);
                if (frame->replay) frame->replay->DeclareClear(b);
            },
            [](const PassData& d,RenderGraphPassContext& c)
            {
                c.Commands().CopyBuffer(d.frame->zero.Get(), d.frame->counters.Get(),
                                        0, 0, d.frame->ClearBytes());
                if (d.frame->surface && !d.frame->surface->Clear(c))
                    c.MarkExecutionFailed("Incomplete GI surface table clear");
                if (d.frame->replay) d.frame->replay->Clear(c, d.frame->zero.Get());
            })) return fail("GI counter clear could not be registered");
        if (frame->sampling.shareReceivers)
        {
            // Only diffuse, non-materialized irradiance may reuse the t12 guide.
            // The plan is built from the current jittered G-buffer. The graph
            // owns the compute UAV -> raygen SRV dependency between the passes.
            const std::array<GISpatialStep, 1> plan{{
                {1u, RVX_PROBE_CLASSIFY, "DiffuseGIProbeSelection", "GISceneProbePlan", replayRequest != 0u}}};
            RGTextureHandle tiles;
            if (!RecordSpatial(m_device, m_rtPipelines, graph, context, lighting,
                               frame->response, tiles, error, plan,
                               frame->sampling.compareOpacity ? nullptr : frame->replay.get()))
                return false;
            if (frame->replay && !frame->replay->AttachPlan(*m_device, graph, tiles))
                return fail("Scene GI replay plan readback unavailable");
            frame->reflectionGuide = tiles;
        }
        if (gather)
        {
            RGTextureHandle plan;
            if (!SceneGIGather::RecordPlan(*m_device, *m_rtPipelines, graph, context, lighting,
                                           frame->counterHandle, frame->extentSamplesSeed[3], plan, error,
                                           frame->adaptive ? &frame->adaptive->guide : nullptr))
                return false;
            // Only the independent diffuse gather variant binds uint plan
            // and material identities in the two directional guide slots.
            frame->reflectionGuide = plan;
            frame->specularResponse = lighting.materialIdentity;
        }
        if (frame->bandedTrace)
        {
            // Keep one TLAS, full camera extent, counter clear and final
            // history update. The immutable b6 for each pass differs only
            // in the previously unused fourth word of GISceneLimits.
            if (frame->replay || gather || frame->screen || frame->surface || frame->adaptive ||
                frame->sampling.Flags() || !frame->litReflections)
                return fail("Full-density GI bands cannot mix with sampled or replay layouts");
            constexpr size_t tagOffset = offsetof(GIConstants, pointBounce) +
                sizeof(SceneGILights::Constants) + 3u * sizeof(uint32);
            static_assert(tagOffset == 188u);
            for (uint32 i = 0; i < SceneGITraceBands::RVX_COUNT; ++i)
            {
                IncidentDispatch band = primary;
                band.name = SceneGITraceBands::RVX_NAMES[i];
                band.bandIndex = i;
                if (i)
                {
                    const uint32 tag = SceneGITraceBands::RVX_TAG | i;
                    std::memcpy(constantsBytes.data() + tagOffset, &tag, sizeof(tag));
                    band.constants = Upload(*m_device, constantsBytes.data(), constantsBytes.size(),
                                            0, RHIBufferUsage::Constant, "GITraceBandConstants");
                    if (!band.constants)
                        return fail("GI band constant upload failed");
                    band.constantHandle = raw.ImportBuffer(band.constants, RHIResourceState::ConstantBuffer);
                    if (!band.constantHandle.IsValid())
                        return fail("GI band constant import failed");
                }
                if (!RecordTrace(graph, frame, band, i + 1u == SceneGITraceBands::RVX_COUNT))
                    return fail("GI trace band could not be registered");
            }
        }
        else if (!RecordTrace(graph, frame, primary, true))
            return fail("GI trace could not be registered");
        if (gather)
        {
            RGTextureHandle resolved;
            if (!SceneGIGather::RecordGather(*m_device, *m_rtPipelines, graph, context, lighting,
                                             frame->counterHandle, frame->extentSamplesSeed[3],
                                             frame->reflectionGuide, primary.output, resolved, error))
                return false;
            if (frame->surface && frame->surface->request &&
                !frame->surface->observation.Allocate(*m_device, graph, resolved))
                return fail("GI surface prefilter copy unavailable");
            if (frame->adaptive && frame->adaptive->request &&
                !frame->adaptive->image.Allocate(*m_device, graph, resolved))
                return fail("Adaptive GI prefilter readback unavailable");
            frame->output = resolved;
        }
        if (pointIrradiance)
            *pointIrradiance = frame->pointOutput;
        irradiance=frame->output; m_pending.push_back(frame); error.clear(); return true;
    }

    bool DiffuseGI::RecordSecondary(RenderFeatureGraphBuilder& graph, const RenderPassRecordContext& context,
                                    const LightingOutputs& lighting, const IncidentDispatch& dispatch) const
    {
        const auto& identity = context.identity;
        const auto& scene = context.rayTracingScene;
        if (!m_device || !graph.IsValid() || !context.MatchesTargetGraph(graph.GetGraph()) ||
            !EnvironmentOnly(context) || !scene.IsCompatibleWith(identity) || !context.lightingResources ||
            !context.lightingResources->textureIBLEnabled || identity.viewOrdinal != 0 ||
            !lighting.frameIdentity.IsValid() || !lighting.viewIdentity.IsValid() ||
            lighting.viewIdentity.role != ViewRole::Main || lighting.viewIdentity.subViewIndex != 0 ||
            lighting.frameIdentity.frameSequence != identity.frameSequence ||
            lighting.frameIdentity != context.featureFrameIdentity || lighting.viewIdentity != context.featureViewIdentity ||
            lighting.provenance != graph.GetProvenance() ||
            !lighting.IsCompatibleWithLightingPlan(context.lightingPlan->GetIdentityHash()) ||
            !dispatch.name || !*dispatch.name || !dispatch.pipeline || !dispatch.table || !dispatch.layout ||
            !dispatch.dependencies.layout || !dispatch.constants || !dispatch.counters || dispatch.pointOutput.IsValid())
            return false;

        Ref<DiffuseGIFrame> frame;
        for (const auto& pending : m_pending)
        {
            if (pending->sequence != identity.frameSequence)
                continue;
            if (frame || pending->completion.count || pending->abandoned || pending->presented ||
                pending->dispatched || pending->readbackRecorded || !pending->environmentOnly ||
                pending->pointOutput.IsValid() || pending->pointLights.enabled || pending->pointLight.lightId ||
                pending->litReflections || pending->recording != identity ||
                pending->frameIdentity != lighting.frameIdentity || pending->viewIdentity != lighting.viewIdentity)
                return false;
            frame = pending;
        }

        const auto sameBuffer = [](RGBufferHandle a, RGBufferHandle b)
        {
            return a.index == b.index && a.graphIdentity == b.graphIdentity &&
                   a.recordingGeneration == b.recordingGeneration && a.hasRange == b.hasRange &&
                   (!a.hasRange || (a.rangeOffset == b.rangeOffset && a.rangeSize == b.rangeSize));
        };
        if (!frame || frame->device != m_device || frame->width != context.view.viewportWidth ||
            frame->height != context.view.viewportHeight || frame->planIdentity != lighting.lightingPlanIdentity ||
            frame->exposureHash != lighting.exposureStateContentHash ||
            frame->preparationGeneration != scene.preparationGeneration || frame->structuralHash != scene.structuralHash ||
            frame->accelerationStructure != scene.topLevelAS || !sameBuffer(frame->asStorage, scene.topLevelASStorage) ||
            !sameBuffer(frame->exposure, lighting.exposureState) ||
            !AreSameGraphTextureHandle(frame->depth, context.view.depthTarget) ||
            !AreSameGraphTextureHandle(frame->normal, lighting.worldNormal) ||
            !AreSameGraphTextureHandle(frame->response, lighting.diffuseResponse) ||
            !AreSameGraphTextureHandle(frame->reflectionGuide, lighting.reflectionGuide) ||
            !AreSameGraphTextureHandle(frame->specularResponse, lighting.specularResponse) ||
            !AreSameGraphTextureHandle(frame->environment, context.lightingResources->environmentIBLPrefiltered))
            return false;

        const auto texture = [&](RGTextureHandle h, RHIFormat format, RHITextureUsage usage)
        {
            if (!h.IsValid() || h.hasSubresourceRange || !HasCurrentGraphProvenance(h, identity))
                return false;
            const auto* desc = graph.GetGraph().GetTextureDesc(h);
            return desc && desc->format == format && desc->dimension == RHITextureDimension::Texture2D &&
                   desc->width == frame->width && desc->height == frame->height && desc->depth == 1 &&
                   desc->arraySize == 1 && desc->sampleCount == RHISampleCount::Count1 && HasFlag(desc->usage, usage);
        };
        const auto buffer = [&](RGBufferHandle h, const RHIBufferRef& resource, RHIBufferUsage usage)
        {
            if (!h.IsValid() || h.hasRange || !HasCurrentGraphProvenance(h, identity))
                return false;
            const auto* desc = graph.GetGraph().GetBufferDesc(h);
            return desc && desc->size == resource->GetSize() && desc->size >= 256 && HasFlag(desc->usage, usage);
        };
        if (!texture(dispatch.response, RHIFormat::R8_UNORM, RHITextureUsage::ShaderResource) ||
            !texture(dispatch.output, RHIFormat::RGBA16_FLOAT, RHITextureUsage::UnorderedAccess) ||
            !buffer(dispatch.constantHandle, dispatch.constants, RHIBufferUsage::Constant) ||
            !buffer(dispatch.counterHandle, dispatch.counters, RHIBufferUsage::UnorderedAccess) ||
            dispatch.constants == dispatch.counters || dispatch.constantHandle.index == dispatch.counterHandle.index ||
            dispatch.constants == frame->constants || dispatch.counters == frame->counters ||
            dispatch.constantHandle.index == frame->constantHandle.index ||
            dispatch.counterHandle.index == frame->counterHandle.index)
            return false;
        for (auto input : {frame->output, frame->depth, frame->normal, frame->response, frame->reflectionGuide,
                           frame->specularResponse, frame->environment, lighting.hdrSceneColor,
                           lighting.baseIndirectDiffuse, lighting.baseIndirectSpecular, lighting.materialIdentity})
            if (dispatch.output.index == input.index)
                return false;
        for (auto textureHandle : frame->textureHandles)
            if (dispatch.output.index == textureHandle.index)
                return false;
        return RecordTrace(graph, frame, dispatch, false);
    }

    static bool RecordSpatial(IRHIDevice* device, IRayTracingPipelineProvider* pipelines,
        RenderFeatureGraphBuilder& graph, const RenderPassRecordContext& context, const LightingOutputs& lighting,
        RGTextureHandle input, RGTextureHandle& output, std::string& error, std::span<const GISpatialStep> steps,
        SceneGIReplay::Capture* repeatPlan)
    {
        output={};
        if (!device || !pipelines || steps.empty() || !steps.front().spacing)
        {
            error = "GI filter dependencies unavailable";
            return false;
        }
        struct GISpatialData
        {
            IRHIDevice* device=nullptr;
            RHIPipelineRef pipeline;
            RHIDescriptorSetLayoutRef layout;
            RayTracingPipelineDependencies pipelineDependencies;
            RHIBufferRef constants;
            std::array<RGTextureHandle,4> inputs;
            std::array<RGTextureViewHandle,4> views;
            std::array<RGTextureViewHandle, SceneGIReplay::RVX_SELECTION_COUNT> outputs{};
            size_t outputCount = 1u;
            uint64 selectionFrame = 0;
            uint64 selectionRequest = 0;
            uint32 width=0,height=0;
        };
        GISpatialData resources;
        resources.device=device;
        resources.pipeline=RHIPipelineRef(pipelines->GetDiffuseGISpatialPipeline());
        resources.layout=RHIDescriptorSetLayoutRef(pipelines->GetDiffuseGISpatialSetLayout());
        resources.pipelineDependencies = pipelines->GetDependencies(RayTracingPipelineKind::DiffuseGISpatial);
        resources.width=lighting.hdrSceneColorMetadata.extent.width;
        resources.height=lighting.hdrSceneColorMetadata.extent.height;
        if(!resources.pipeline || !resources.layout) {error="Required cooked GI spatial pipeline unavailable";return false;}
        const auto* source=graph.GetGraph().GetTextureDesc(input);
        if(!source || source->width!=resources.width || source->height!=resources.height ||
            source->format!=RHIFormat::RGBA16_FLOAT) {error="GI filter extent/format mismatch";return false;}
        const auto p=context.view.projectionMatrix;
        struct Parameters
        {
            Vec4 projection;
            std::array<uint32,4> extent;
            Mat4 inverseViewProjection;
            Vec4 camera;
        };
        static_assert(offsetof(Parameters, inverseViewProjection) == 32);
        static_assert(offsetof(Parameters, camera) == 96 && sizeof(Parameters) == 112);
        for (const auto& pass : steps)
        {
            if (!pass.spacing) break;
            const bool classify = pass.control == RVX_PROBE_CLASSIFY;
            const uint32 step = classify ? SamplingPhase(context) : pass.spacing;
            Parameters parameters{Vec4(p[2][2],p[3][2],p[2][3],p[3][3]),
                {resources.width,resources.height,step,pass.control},
                classify ? context.view.inverseJitteredViewProjectionMatrix : Mat4Identity(),
                classify ? Vec4(context.view.cameraPosition, 0.0f) : Vec4(0.0f)};
            std::array<uint8,256> bytes{};std::memcpy(bytes.data(),&parameters,sizeof(parameters));
            resources.constants=Upload(*device,bytes.data(),256,0,RHIBufferUsage::Constant,"GISpatialParameters");
            if(!resources.constants){error="GI filter immutable constants unavailable";return false;}
            resources.inputs={input,context.view.depthTarget,lighting.worldNormal,lighting.materialIdentity};
            if(!lighting.materialIdentity.IsValid()) {error="Indirect filter material identity unavailable";return false;}
            // The classifier still dispatches a lane per input pixel.
            const uint32 outWidth = classify ? (resources.width + 3u) / 4u : resources.width;
            const uint32 outHeight = classify ? (resources.height + 3u) / 4u : resources.height;
            auto desc=RHITextureDesc::Texture2D(outWidth,outHeight,RHIFormat::RGBA16_FLOAT,
                RHITextureUsage::ShaderResource|RHITextureUsage::UnorderedAccess);
            if (pass.copyable) desc.usage = desc.usage | RHITextureUsage::CopySrc;
            desc.debugName = pass.texture;
            output = graph.CreateTexture(desc, RenderWorkClass::Lighting);
            if(!output.IsValid()) {error="GI filter output unavailable";return false;}
            SceneGIReplay::SelectionImages images{output};
            if (repeatPlan)
            {
                if (!classify || steps.size() != 1 || !pass.copyable ||
                    !repeatPlan->PrepareSelections(*device, graph, desc, bytes, images))
                {
                    error = "GI classifier replay allocation failed";
                    return false;
                }
                resources.outputCount = images.size();
                resources.selectionFrame = context.identity.frameSequence;
                resources.selectionRequest = SceneGIReplay::CaptureRequest(context, resources.width, resources.height);
            }
            if(!graph.AddPass<GISpatialData>(pass.name,RenderGraphPassType::Compute,
                [resources,images](RenderGraphBuilder& b,GISpatialData& d)
                {
                    d=resources;
                    for(uint32 i=0;i<4;++i)
                    {
                        RHITextureViewDesc view;if(i==1)view.subresourceRange.aspect=RHITextureAspect::Depth;
                        d.views[i]=ReadTexture(b,d.inputs[i],view,RHIShaderStage::Compute);
                    }
                    RHITextureViewDesc view;view.type=RHITextureViewType::UnorderedAccess;view.format=RHIFormat::RGBA16_FLOAT;
                    for (size_t i = 0; i < d.outputCount; ++i)
                        d.outputs[i] = b.Write(b.CreateTextureView(images[i], view),
                            MakeRGAccessDesc(RHIResourceState::UnorderedAccess, RHIShaderStage::Compute));
                },
                [](const GISpatialData& d,RenderGraphPassContext& c)
                {
                    std::array<RHITextureView*, 4> guides{};
                    for (size_t i = 0; i < guides.size(); ++i)
                    {
                        guides[i] = c.GetTextureView(d.views[i]);
                        if (!guides[i]) { c.MarkExecutionFailed("GI filter guide missing"); return; }
                    }
                    if (!c.RetainSubmissionResource(Ref<RefCounted>(d.pipeline)) ||
                        !c.RetainSubmissionResource(Ref<RefCounted>(d.layout)) ||
                        !c.RetainSubmissionResource(Ref<RefCounted>(d.constants)) ||
                        !d.pipelineDependencies.RetainForSubmission(c))
                    { c.MarkExecutionFailed("GI filter retention failed"); return; }
                    c.Commands().SetPipeline(d.pipeline.Get());
                    if (d.selectionRequest)
                        RVX_RENDER_INFO("RVX_SCENE_GI_SELECTION_QUEUE frame={} request={} queue={}",
                                        d.selectionFrame, d.selectionRequest,
                                        static_cast<uint32>(c.Commands().GetQueueType()));
                    std::array<RHITexture*, SceneGIReplay::RVX_SELECTION_COUNT> targets{};
                    for (size_t i = 0; i < d.outputCount; ++i)
                    {
                        auto* outputView = c.GetTextureView(d.outputs[i]);
                        targets[i] = outputView ? outputView->GetTexture() : nullptr;
                        if (!targets[i])
                        { c.MarkExecutionFailed("GI filter output missing"); return; }
                        for (size_t j = 0; j < i; ++j)
                            if (targets[i] == targets[j])
                            { c.MarkExecutionFailed("GI plan repeats alias one output"); return; }
                        RHIDescriptorSetDesc desc;
                        desc.layout = d.layout.Get();
                        for (uint32 k = 0; k < guides.size(); ++k)
                            desc.BindTexture(k == 3 ? 5 : k, guides[k]);
                        desc.BindTexture(3, outputView).BindBuffer(4, d.constants.Get(), 0, 256);
                        auto set = d.device->CreateDescriptorSet(desc);
                        if (!set || !c.RetainSubmissionResource(Ref<RefCounted>(set)))
                        { c.MarkExecutionFailed("GI filter descriptor retention failed"); return; }
                        c.Commands().SetDescriptorSet(0, set.Get());
                        c.Commands().Dispatch((d.width + 7) / 8, (d.height + 7) / 8, 1);
                    }
                })) {error="GI filter graph registration failed";return false;}
            input=output;
        }
        return true;
    }

    bool DiffuseGI::FilterForDisplay(RenderFeatureGraphBuilder& graph, const RenderPassRecordContext& context,
        const LightingOutputs& lighting, RGTextureHandle input, uint32 age, RGTextureHandle& output, std::string& error)
    {
        output = {};
        if (!input.IsValid() || !age || age > IrradianceRecovery::RVX_STEADY)
        {
            error = "Missing resolved irradiance or invalid history age";
            return false;
        }
        if (age == IrradianceRecovery::RVX_STEADY || !EnvironmentOnly(context))
        {
            output = input;
            return true;
        }
        return RecordSpatial(m_device, m_rtPipelines, graph, context, lighting, input, output, error,
                             IrradianceRecovery::Steps(age));
    }

    bool DiffuseGI::Filter(RenderFeatureGraphBuilder& graph, const RenderPassRecordContext& context,
        const LightingOutputs& lighting, RGTextureHandle input, RGTextureHandle& output, std::string& error, bool pointLayer)
    {
        if (!context.HasValidSceneGISampling())
        {
            output = {};
            error = "Invalid scene sampling mode for indirect light filtering";
            return false;
        }
        if (pointLayer && !context.enableSplitPointLightGIHistory)
        {
            output = {};
            error = "Separate point filter requested for single-layer GI";
            return false;
        }
        const uint32 control = (context.sceneGISampling.shareReceivers || context.sceneGISampling.gatherProbes)
            ? RVX_PROBE_SPATIAL :
            context.litReflections ? 1u : 0u;
        const std::array<GISpatialStep,2> steps{{
            {1u, control, pointLayer ? "DiffuseGIPointSpatial1" : "DiffuseGISpatial1",
                          pointLayer ? "GIPointSpatialOne" : "GISpatialOne"},
            {2u, control, pointLayer ? "DiffuseGIPointSpatial2" : "DiffuseGISpatial2",
                          pointLayer ? "GIPointSpatialTwo" : "GISpatialTwo"},
        }};
        return RecordSpatial(m_device, m_rtPipelines, graph, context, lighting, input, output, error, steps);
    }

    bool DiffuseGI::Composite(RenderFeatureGraphBuilder& graph, const RenderPassRecordContext& context, const LightingOutputs& lighting,
        RGTextureHandle filteredIrradiance, RGTextureHandle& output, std::string& error, RGTextureHandle filteredPoint)
    {
        output={};
        struct GICompositeData
        {
            Ref<DiffuseGIFrame> frame;
            IRHIDevice* device=nullptr;
            RHIPipelineRef pipeline;
            RHIDescriptorSetLayoutRef layout;
            RayTracingPipelineDependencies pipelineDependencies;
            RHISamplerRef sampler;
            RHIBufferRef parameters;
            std::array<RGTextureHandle, 6> inputs{};
            std::array<RGTextureViewHandle, 6> views{};
            uint32 inputCount = 5;
            RGTextureViewHandle outputView;
            uint32 width=0,height=0;
        };
        GICompositeData resources;
        const auto pending=std::find_if(m_pending.begin(),m_pending.end(),[&lighting](const auto& frame)
            {return frame->sequence==lighting.frameIdentity.frameSequence && frame->completion.count==0;});
        if(pending==m_pending.end()) {error="GI replacement has no matching trace record"; return false;}
        resources.frame=*pending;
        const bool split = context.enableSplitPointLightGIHistory;
        if (split != resources.frame->pointOutput.IsValid() || split != filteredPoint.IsValid() ||
            (split && (filteredPoint.index == filteredIrradiance.index || context.litReflections)))
        {
            error = "Mismatched or aliased GI history layers";
            return false;
        }
        if (resources.frame->litReflections != context.litReflections ||
            resources.frame->sampling != context.sceneGISampling)
        {error="Indirect transport output domain differs from its composite";return false;}
        resources.device=m_device;
        if (m_rtPipelines)
        {
            resources.pipeline = RHIPipelineRef(split ? m_rtPipelines->GetLayeredDiffuseGICompositePipeline()
                                                       : m_rtPipelines->GetDiffuseGICompositePipeline());
            resources.layout = RHIDescriptorSetLayoutRef(split ? m_rtPipelines->GetLayeredDiffuseGICompositeSetLayout()
                                                               : m_rtPipelines->GetDiffuseGICompositeSetLayout());
            resources.pipelineDependencies = m_rtPipelines->GetDependencies(split
                ? RayTracingPipelineKind::LayeredDiffuseGIComposite : RayTracingPipelineKind::DiffuseGIComposite);
        }
        resources.inputs = {lighting.hdrSceneColor, lighting.baseIndirectDiffuse, lighting.diffuseResponse,
                            filteredIrradiance, lighting.baseIndirectSpecular, filteredPoint};
        resources.inputCount = split ? 6u : 5u;
        if(!resources.pipeline || !resources.layout || !m_device)
        { error="Required GI replacement pipeline unavailable"; return false; }
        for(uint32 i = 0; i < resources.inputCount; ++i)
        {
            const auto* desc=graph.GetGraph().GetTextureDesc(resources.inputs[i]);
            if(!desc || desc->format!=RHIFormat::RGBA16_FLOAT || desc->sampleCount!=RHISampleCount::Count1 ||
                desc->width!=lighting.hdrSceneColorMetadata.extent.width ||
                desc->height!=lighting.hdrSceneColorMetadata.extent.height)
            { error="GI replacement input format or extent mismatch"; return false; }
        }
        resources.width=lighting.hdrSceneColorMetadata.extent.width;
        resources.height=lighting.hdrSceneColorMetadata.extent.height;
        resources.sampler=m_pipelines->GetEnvironmentIBLSamplerRef();
        std::array<uint8,256> parameterBytes{};
        const auto jitter=context.view.currentTemporalJitter.pixelOffset;
        struct Parameters { Vec4 raster; std::array<uint32,4> diagnostic; };
        const Parameters parameters{Vec4(-jitter.x,jitter.y,1.0f/resources.width,1.0f/resources.height),
            {static_cast<uint32>(context.diffuseGIDiagnosticView), context.litReflections ? 1u : 0u,
             context.enableSceneGI ? 1u : 0u, 0}};
        std::memcpy(parameterBytes.data(),&parameters,sizeof(parameters));
        resources.parameters=Upload(*m_device,parameterBytes.data(),256,0,RHIBufferUsage::Constant,"GICompositeParameters");
        if(!resources.sampler || !resources.parameters){error="GI jitter-aligned replacement inputs unavailable";return false;}
        auto desc=RHITextureDesc::Texture2D(resources.width,resources.height,RHIFormat::RGBA16_FLOAT,
            RHITextureUsage::ShaderResource|RHITextureUsage::UnorderedAccess|RHITextureUsage::RenderTarget);
        desc.debugName="DiffuseGIResolvedScene";
        output = graph.CreateTexture(desc, RenderWorkClass::Lighting);
        if(!output.IsValid()) {error="GI replacement output allocation failed"; return false;}
        const bool composed=graph.AddPass<GICompositeData>("DiffuseGIReplacement",RenderGraphPassType::Compute,
            [resources,output](RenderGraphBuilder& b,GICompositeData& d)
            {
                d=resources;
                b.ReadWrite(d.frame->counterHandle,MakeRGAccessDesc(RHIResourceState::UnorderedAccess,RHIShaderStage::Compute));
                for(uint32 i=0;i<d.inputCount;++i) d.views[i]=ReadTexture(b,d.inputs[i],{},RHIShaderStage::Compute);
                RHITextureViewDesc view; view.type=RHITextureViewType::UnorderedAccess; view.format=RHIFormat::RGBA16_FLOAT;
                d.outputView=b.Write(b.CreateTextureView(output,view),MakeRGAccessDesc(RHIResourceState::UnorderedAccess,RHIShaderStage::Compute));
            },
            [](const GICompositeData& d,RenderGraphPassContext& c)
            {
                RHIDescriptorSetDesc bindings; bindings.layout=d.layout.Get();
                constexpr std::array<uint32, 6> slots{0, 1, 2, 3, 8, 9};
                for(uint32 i=0;i<d.inputCount;++i)
                {
                    auto* view=c.GetTextureView(d.views[i]);
                    if(!view){c.MarkExecutionFailed("GI replacement input view missing");return;}
                    bindings.BindTexture(slots[i],view);
                }
                auto* outputView=c.GetTextureView(d.outputView);
                if(!outputView){c.MarkExecutionFailed("GI replacement output view missing");return;}
                bindings.BindTexture(4,outputView);
                bindings.BindBuffer(5,d.frame->counters.Get());
                bindings.BindSampler(6,d.sampler.Get()).BindBuffer(7,d.parameters.Get(),0,256);
                auto descriptor=d.device->CreateDescriptorSet(bindings);
                if(!descriptor || !c.RetainSubmissionResource(Ref<RefCounted>(descriptor)) ||
                    !c.RetainSubmissionResource(Ref<RefCounted>(d.pipeline)) ||
                    !c.RetainSubmissionResource(Ref<RefCounted>(d.layout)) ||
                    !c.RetainSubmissionResource(Ref<RefCounted>(d.sampler)) ||
                    !c.RetainSubmissionResource(Ref<RefCounted>(d.parameters)) ||
                    !d.pipelineDependencies.RetainForSubmission(c))
                {c.MarkExecutionFailed("GI replacement descriptor retention failed");return;}
                c.Commands().SetPipeline(d.pipeline.Get());c.Commands().SetDescriptorSet(0,descriptor.Get());
                c.Commands().Dispatch((d.width+7)/8,(d.height+7)/8,1);
            });
        if(!composed) {error="GI replacement could not be registered";return false;}
        struct ReadbackData { Ref<DiffuseGIFrame> frame; };
        const auto setup = [frame = resources.frame](RenderGraphBuilder& builder, ReadbackData& data)
        {
            data.frame = frame;
            builder.Read(frame->counterHandle, RHIResourceState::CopySource);
            builder.Write(frame->readbackHandle, RHIResourceState::CopyDest);
            if (frame->adaptive && frame->adaptive->request) frame->adaptive->image.DeclareCopy(builder);
            if (frame->surface) frame->surface->DeclareCopy(builder);
            if (frame->replay) frame->replay->DeclareCopy(builder);
        };
        const auto copy = [](const ReadbackData& data, RenderGraphPassContext& ctx)
        {
            const auto& frame = data.frame;
            ctx.Commands().CopyBuffer(frame->counters.Get(), frame->readback.Get(),
                                      0, 0, frame->CounterBytes());
            if (frame->adaptive && frame->adaptive->request && !frame->adaptive->image.Copy(ctx))
            {
                ctx.MarkExecutionFailed("Incomplete adaptive GI irradiance readback");
                return;
            }
            if (frame->surface && !frame->surface->Copy(ctx))
            {
                ctx.MarkExecutionFailed("Incomplete GI surface diagnostic readback");
                return;
            }
            if (frame->replay && !frame->replay->Copy(ctx))
            {
                ctx.MarkExecutionFailed("Incomplete Scene GI replay readback");
                return;
            }
            frame->readbackRecorded = true;
        };
        constexpr auto name = "DiffuseGIDiagnosticReadback";
        if (!resources.frame->replay || resources.frame->sampling.compareOpacity)
            return graph.AddPass<ReadbackData>(name, RenderGraphPassType::Copy, setup, copy);

        // D32 copies need a graphics-capable queue. Keep ordinary counter
        // copies and the color-only replay on their original queue policy.
        return graph.AddGraphCallback(name, context, [setup, copy, name](RenderGraph& target)
        {
            target.AddPass<ReadbackData>(name, RenderGraphPassType::Copy,
                RenderGraphQueueAffinity::Graphics, setup, copy);
        });
    }

    bool DiffuseGI::NotifySubmission(uint64 sequence,const GPUCompletionToken& completion)
    {
        for(auto& frame:m_pending)
            if(frame->sequence==sequence && frame->dispatched && frame->readbackRecorded && frame->completion.count==0 && completion.count!=0)
            { frame->completion=completion; return true; }
        return false;
    }
    bool DiffuseGI::HasUnsubmittedFrame(uint64 sequence) const noexcept
    {
        return std::any_of(m_pending.begin(),m_pending.end(),[sequence](const auto& frame)
            {return frame->sequence==sequence && frame->completion.count==0;});
    }
    void DiffuseGI::AbandonUnsubmitted()
    {
        std::erase_if(m_pending, [this](const auto& frame)
        {
            if (frame->completion.count) return false;
            if (frame->surface && m_surfaceCache) m_surfaceCache->Reject(*frame->surface);
            if (frame->adaptive && m_adaptiveHistory) m_adaptiveHistory->Reject(frame->adaptive->guide);
            return true;
        });
    }
    void DiffuseGI::NotifyPresented(uint64 sequence) noexcept
    {
        for(auto& frame:m_pending) if(frame->sequence==sequence && frame->completion.count!=0)
            frame->presented=true;
    }
    void DiffuseGI::NotifySurfacePresented(uint64 sequence, RenderViewIdentity view, bool qualified) noexcept
    {
        if (!m_surfaceCache && !m_adaptiveHistory) return;
        for (const auto& frame : m_pending)
        {
            if (frame->sequence != sequence || frame->abandoned) continue;
            const bool accepted = qualified && frame->presented && frame->completion.count && frame->viewIdentity == view;
            if (frame->adaptive && !frame->adaptive->presentationResolved && m_adaptiveHistory)
            {
                frame->adaptive->presented = m_adaptiveHistory->Presented(
                    frame->adaptive->guide, accepted, frame->completion);
                frame->adaptive->presentationResolved = true;
            }
            else if (frame->surface && !frame->surface->presentationResolved && m_surfaceCache)
                m_surfaceCache->Presented(*frame->surface, accepted);
            else
                continue;
            if (!accepted) frame->abandoned = true;
        }
    }
    void DiffuseGI::AbandonPresentedCandidate(uint64 sequence) noexcept
    {
        for (const auto& frame : m_pending)
        {
            if (frame->sequence != sequence || frame->presented) continue;
            frame->abandoned = true;
            if (frame->surface && m_surfaceCache) m_surfaceCache->Presented(*frame->surface, false);
            if (frame->adaptive && m_adaptiveHistory) m_adaptiveHistory->Reject(frame->adaptive->guide);
        }
    }
    void DiffuseGI::Poll()
    {
        if(!m_submissions) return;
        std::erase_if(m_pending,[this](const auto& frame)
        {
            if(frame->completion.count==0) return false;
            const auto status=m_submissions->Query(frame->completion);
            if (status == GPUCompletionStatus::Lost)
            {
                if (frame->surface && m_surfaceCache) m_surfaceCache->Reject(*frame->surface);
                if (frame->adaptive && m_adaptiveHistory) m_adaptiveHistory->Reject(frame->adaptive->guide);
                DiffuseGICompletion::Lost(m_completed, frame->sequence);
                return true;
            }
            if(status!=GPUCompletionStatus::Completed) return false;
            if(frame->abandoned) return true;
            if (!frame->presented || (frame->surface && !frame->surface->presentationResolved) ||
                (frame->adaptive && !frame->adaptive->presentationResolved)) return false;
            PointBounce::Counters counts{};
            const auto* bytes = frame->readback->Map();
            if (bytes)
            {
                const uint64 size = frame->CounterBytes();
                const size_t core = frame->adaptive ? 192u : static_cast<size_t>(size);
                if (frame->readback->GetSize() == size && core <= sizeof(counts))
                    std::memcpy(counts.data(), bytes, core);
                else
                    counts[1] = 1u;
                if (frame->adaptive && (!m_adaptiveHistory || frame->readback->GetSize() != size ||
                    !frame->adaptive->Decode(static_cast<const uint8*>(bytes), size, frame->sequence)))
                    counts[1] = 1u;
                frame->readback->Unmap();
            }
            else
            {
                counts[1] = 1;
            }
            std::optional<RenderPointBounceStats> pointBounce;
            if (frame->sceneTransport && (!bytes || !ReadSceneCounters(*frame, counts) ||
                (frame->replay && !frame->replay->Inspect(frame->sequence, frame->sceneStats, counts))))
            {
                if (frame->sampling.gatherProbes)
                {
                    RVX_RENDER_ERROR(
                        "Scene GI probe evidence: frame={}, mapped={}, request={}, tag={}, view={}x{}, dispatch={}x{}, "
                        "planned={}/{}/{}, traced={}/{}/{}, resolved={}/{}, invalidPlans={}, "
                        "receivers={}, tracedReceivers={}, shared={}, rays={}/{}, light={}, shadows={}/{}, flags={}, firstGatherReason={}, firstGatherPixel={}",
                        frame->sequence, bytes != nullptr, frame->gatherRequest, counts[32], counts[33],
                        counts[34], counts[35], counts[36], counts[45], counts[46], counts[40], counts[37],
                        counts[38], counts[39], counts[41], counts[42], counts[47], counts[8], counts[27],
                        counts[28], counts[43], counts[44], counts[21], counts[15], counts[16], counts[25],
                        counts[11] >> 28u, counts[11] ? 1u + (counts[11] & 0x0fffffffu) : 0u);
                }
                if (!counts[1])
                    counts[1] = 1;
                counts[4] |= SceneGICounters::RVX_INVALID_READBACK;
            }
            if (frame->pointLights.enabled &&
                !PointLightGI::Matches(counts, frame->sequence, frame->pointLights.count))
            {
                counts[1] = 1;
                counts[4] |= 0x80000u;
            }
            if (frame->pointLight.lightId != 0 && counts[1] == 0)
            {
                pointBounce = PointBounce::Decode(
                    counts, frame->sequence, frame->pointLight, frame->extentSamplesSeed);
                if (!pointBounce)
                {
                    counts[1] = 1;
                    counts[4] |= 0x20000u;
                    RVX_RENDER_ERROR("GI point bounce readback mismatch: frame={}, tag={}, expected={}, ROI={}, rays={}",
                                     frame->sequence, counts[12], frame->pointLight.ShaderTag(), counts[16], counts[18]);
                }
            }
            float invalidValue=0; std::memcpy(&invalidValue,&counts[7],sizeof(invalidValue));
            if(!m_completed.completed || frame->sequence%64==0)
                RVX_RENDER_INFO("GI receiver normals: frame={}, receivers={}, backfacing={}",frame->sequence,counts[8],counts[9]);
            // In the compact variant the packed hardware invocation may
            // cover several fallback pixels. Never label it as a raster hit.
            if(counts[1]!=0) RVX_RENDER_ERROR("GI GPU validation: frame={}, rays={}, invalid={}, hits={}, transmission={}, categoryMask={}, {}={}, instance={}, value={:.9g}",
                frame->sequence, counts[0], counts[1], counts[2], counts[3], counts[4],
                frame->sampling.gatherProbes ? "firstDispatch" : "firstPixel", counts[5], counts[6], invalidValue);
            RenderDiffuseGIStats result{
                frame->sequence, counts[0], counts[1], counts[2], counts[3], true, counts[4],
                frame->sampling.gatherProbes ? 0u : counts[5]};
            result.reflectedRays = counts[10];
            if (frame->sceneTransport && !counts[1] && !counts[4])
                result.sceneGI = frame->sceneStats;
            if (frame->pointLights.enabled && !counts[1] && !counts[4])
            {
                result.pointLightsEnabled = true;
                result.pointLightCount = frame->pointLights.count;
                result.pointLightRays = counts[15];
                result.pointLightVisible = counts[16];
                result.pointLightTruncated = counts[17];
            }
            if (pointBounce && pointBounce->receiverPixels)
                result.pointBounce = pointBounce;
            if (frame->adaptive)
            {
                if ((!DiffuseGICompletion::HasSceneWork(result) && !DiffuseGICompletion::EmptySurfaceFrame(result)) ||
                    !frame->adaptive->Report(frame->sequence, frame->extentSamplesSeed[3], frame->sceneStats.receivers))
                {
                    if (m_adaptiveHistory) m_adaptiveHistory->Reject(frame->adaptive->guide);
                    RVX_RENDER_ERROR("Adaptive GI validation failed for frame {}", frame->sequence);
                    if (!result.invalidSamples) result.invalidSamples = 1;
                    result.failureMask |= SceneGICounters::RVX_INVALID_READBACK;
                    result.sceneGI.reset();
                }
                else if (!frame->sceneStats.receivers)
                {
                    if (m_adaptiveHistory) m_adaptiveHistory->Reject(frame->adaptive->guide);
                    result.sceneGI.reset();
                }
            }
            if (frame->surface)
            {
                // A history participant may have committed before another one
                // failed. Never promote on that early signal or on a fence alone.
                const bool empty = DiffuseGICompletion::EmptySurfaceFrame(result);
                if (!m_surfaceCache || (!empty && !DiffuseGICompletion::HasSceneWork(result)) ||
                    frame->sceneStats.shadowTruncated ||
                    !frame->surface->Observe(frame->sceneStats.receivers, frame->extentSamplesSeed[3]))
                {
                    if (m_surfaceCache) m_surfaceCache->Reject(*frame->surface);
                    RVX_RENDER_ERROR("GI cache validation failed for frame {}, version {}", frame->sequence,
                                     RenderSceneGISamplingSettings::VersionForFlags(frame->sampling.Flags()));
                    if (!result.invalidSamples) result.invalidSamples = 1;
                    result.failureMask |= SceneGICounters::RVX_INVALID_READBACK;
                    result.sceneGI.reset();
                }
                else if (empty)
                {
                    m_surfaceCache->Reject(*frame->surface);
                    result.sceneGI.reset();
                }
                else if (!m_completed.invalidSamples)
                    m_surfaceCache->Publish(*frame->surface);
            }
            DiffuseGICompletion::Accept(m_completed, result);
            return true;
        });
    }
    void DiffuseGI::ReleaseSceneTables() noexcept
    {
        if (m_surfaceCache) m_surfaceCache->Invalidate();
        if (m_adaptiveHistory) m_adaptiveHistory->Invalidate();
        m_sceneTables.reset();
    }

    void DiffuseGI::Shutdown()
    {
        ReleaseSceneTables();
        m_surfaceCache.reset();
        m_adaptiveHistory.reset();
        m_pending.clear();
        m_completed = {};
        m_device = nullptr;
        m_pipelines = nullptr;
        m_rtPipelines = nullptr;
        m_scene = nullptr;
        m_resources = nullptr;
        m_views = nullptr;
        m_submissions = nullptr;
    }
}
