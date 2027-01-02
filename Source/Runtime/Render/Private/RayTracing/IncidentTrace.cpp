#include "RayTracing/IncidentTrace.h"

#include "Graph/RenderSetupRecorder.h"
#include "RayTracing/SceneGICaptureRequest.h"
#include "RayTracing/SceneGISurfaceCache.h"
#include "RayTracing/SceneGITraceBands.h"
#include "Render/RayTracing/SceneGIRequirements.h"

#include <algorithm>
#include <new>
#include <utility>

namespace RVX
{
    namespace
    {
        constexpr uint64 RVX_SCENE_GI_LIGHT_CONSTANT_BYTES = 2304;

        bool HasStructuredRows(const RHIBufferRef& buffer, uint32 stride)
        {
            return buffer && buffer->GetStride() == stride && buffer->GetSize() >= stride &&
                   buffer->GetSize() % stride == 0 &&
                   HasFlag(buffer->GetUsage(), RHIBufferUsage::ShaderResource);
        }

        bool HasSceneLayouts(const RayTracingPipelineDependencies& deps)
        {
            if (!deps.layout)
                return false;
            const auto& sets = deps.layout->GetDescriptorSetLayouts();
            if (sets.size() != deps.setLayouts.size())
                return false;
            for (size_t i = 0; i < sets.size(); ++i)
                if (!sets[i] || sets[i] != deps.setLayouts[i].Get())
                    return false;
            return true;
        }

        RHIDescriptorSetRef MakeSceneTextureSet(IRHIDevice& device, RHIDescriptorSetLayout* layout,
            const std::vector<RHITextureViewRef>& views, RHITextureView* padding)
        {
            RHIDescriptorSetDesc desc;
            desc.layout = layout;
            desc.debugName = "SceneGITextures";
            desc.bindings.reserve(RVX_SCENE_GI_TABLE_CAPACITY);
            for (uint32 i = 0; i < RVX_SCENE_GI_TABLE_CAPACITY; ++i)
                desc.BindTexture(0, i < views.size() ? views[i].Get() : padding, i);
            return device.CreateDescriptorSet(desc);
        }

        bool MatchesSceneImports(RenderGraphPassContext& context, const IncidentScene& scene)
        {
            if (scene.textures.size() != scene.textureHandles.size())
                return false;
            for (size_t i = 0; i < scene.textures.size(); ++i)
            {
                if (context.GetTexture(scene.textureHandles[i]) != scene.textures[i]->GetTexture())
                    return false;
            }
            for (size_t group = 0; group < scene.meshBuffers.size(); ++group)
            {
                const auto& handles = scene.meshHandles[group];
                const auto& buffers = scene.meshBuffers[group];
                if (handles.size() != buffers.size())
                    return false;
                for (size_t i = 0; i < buffers.size(); ++i)
                    if (context.GetBuffer(handles[i]) != buffers[i].Get())
                        return false;
            }
            return true;
        }
    }

    bool SceneGIStaticTables::Matches(const IRHIDevice& device, const IncidentScene& scene,
                                     const RayTracingPipelineDependencies& deps) const
    {
        return m_device == &device && m_layout == deps.layout && m_setLayouts == deps.setLayouts &&
               m_textures == scene.textures && m_meshBuffers == scene.meshBuffers &&
               m_meshSet && m_meshSet->IsReadyForBinding(m_setLayouts[2].Get()) &&
               (m_textures.empty() || (m_textureSet && m_textureSet->IsReadyForBinding(m_setLayouts[1].Get())));
    }

    bool PrepareSceneGITables(IRHIDevice& device, IncidentScene& scene,
        const RayTracingPipelineDependencies& deps, uint64 revision,
        Ref<SceneGIStaticTables>& cached, bool& reused, std::string& error)
    try
    {
        reused = false;
        error.clear();
        const ScopedRenderSetupMeasurement measure("SceneGI.StaticTables");
        scene.sceneTables.Reset();
        const auto fail = [&error](const char* reason)
        {
            error = reason;
            return false;
        };
        if (!scene.sceneTransport || !revision || device.GetCapabilities().backendType != device.GetBackendType() ||
            !SupportsSceneGI(device.GetCapabilities()) ||
            (scene.screen && !SupportsScreenSceneGI(device.GetCapabilities())) ||
            (scene.surface && (scene.surface->radiance ? !SupportsRadianceSceneGI(device.GetCapabilities())
                                                       : !SupportsSurfaceSceneGI(device.GetCapabilities()))) ||
            !HasSceneLayouts(deps))
            return fail("Scene GI requires explicit transport, supported device, revision and three matching layouts");
        if (cached && cached->m_revision == revision && cached->Matches(device, scene, deps))
        {
            scene.sceneTables = cached;
            reused = true;
            return true;
        }

        if (scene.textures.size() > RVX_SCENE_GI_TABLE_CAPACITY ||
            std::any_of(scene.textures.begin(), scene.textures.end(),
                        [](const auto& view) { return !view || !view->GetTexture(); }))
            return fail("Scene GI texture table exceeds capacity or has a missing view");
        RHIBuffer* padding = nullptr;
        for (const auto& group : scene.meshBuffers)
        {
            if (group.size() > RVX_SCENE_GI_TABLE_CAPACITY)
                return fail("Scene GI mesh table exceeds capacity");
            for (const auto& buffer : group)
            {
                if (!buffer || !buffer->GetSize() || !HasFlag(buffer->GetUsage(), RHIBufferUsage::ShaderResource))
                    return fail("Scene GI mesh table requires resident shader-readable buffers");
                if (!padding)
                    padding = buffer.Get();
            }
        }
        if (!padding)
            return fail("Scene GI requires a real mesh buffer for descriptor padding");

        auto candidate = MakeRef<SceneGIStaticTables>();
        candidate->m_device = &device;
        candidate->m_revision = revision;
        candidate->m_layout = deps.layout;
        candidate->m_setLayouts = deps.setLayouts;
        candidate->m_textures = scene.textures;
        candidate->m_meshBuffers = scene.meshBuffers;
        if (!scene.textures.empty())
        {
            candidate->m_textureSet = MakeSceneTextureSet(device, deps.setLayouts[1].Get(),
                scene.textures, scene.textures.front().Get());
            if (!candidate->m_textureSet || !candidate->m_textureSet->IsReadyForBinding(deps.setLayouts[1].Get()))
                return fail("Scene GI material texture set creation failed");
        }
        RHIDescriptorSetDesc desc;
        desc.layout = deps.setLayouts[2].Get();
        desc.debugName = "SceneGIMeshBuffers";
        desc.bindings.reserve(scene.meshBuffers.size() * RVX_SCENE_GI_TABLE_CAPACITY);
        for (uint32 group = 0; group < scene.meshBuffers.size(); ++group)
        {
            const auto& buffers = scene.meshBuffers[group];
            for (uint32 i = 0; i < RVX_SCENE_GI_TABLE_CAPACITY; ++i)
                desc.BindBuffer(group * RVX_SCENE_GI_TABLE_CAPACITY,
                    i < buffers.size() ? buffers[i].Get() : padding, 0, RVX_WHOLE_SIZE, i);
        }
        candidate->m_meshSet = device.CreateDescriptorSet(desc);
        if (!candidate->m_meshSet || !candidate->m_meshSet->IsReadyForBinding(desc.layout))
            return fail("Scene GI mesh buffer set creation failed");

        // Publish the pair together. In-flight recordings keep their previous owners.
        cached = std::move(candidate);
        scene.sceneTables = cached;
        return true;
    }
    catch (const std::bad_alloc&)
    {
        error = "Scene GI descriptor allocation failed";
        return false;
    }

    IncidentTrace::IncidentTrace(const IncidentDispatch& dispatch)
        : m_dispatch(dispatch)
    {
        // RenderGraph copies the pass name at registration. Do not borrow
        // a possibly stack-allocated string during deferred execution.
        m_dispatch.name = nullptr;
    }

    void IncidentTrace::Declare(RenderGraphBuilder& builder, const IncidentScene& scene)
    {
        const ScopedRenderSetupMeasurement measure("Incident.Declare");
        constexpr auto stage = RHIShaderStage::AllRayTracing;
        const auto& dispatch = m_dispatch;
        m_sceneTransport = scene.sceneTransport;
        if (m_sceneTransport)
        {
            m_recordedTables = scene.sceneTables;
            builder.Read(scene.lightConstantHandle, RHIResourceState::ConstantBuffer, stage);
            for (auto h : {scene.pointLightHandle, scene.spotLightHandle, scene.supplementHandle})
                builder.Read(h, RHIResourceState::ShaderResource, stage);
        }
        builder.Read(scene.asStorage, RHIResourceState::AccelerationStructureRead, stage);
        for (auto h : {scene.materialHandle, scene.geometryHandle, scene.exposure})
            builder.Read(h, RHIResourceState::ShaderResource, stage);
        builder.Read(dispatch.constantHandle, RHIResourceState::ConstantBuffer, stage);
        builder.ReadWrite(dispatch.counterHandle, MakeRGAccessDesc(RHIResourceState::UnorderedAccess, stage));
        for (auto h : scene.textureHandles)
            builder.Read(h, RHIResourceState::ShaderResource, stage);
        for (const auto& table : scene.meshHandles)
            for (auto h : table)
                builder.Read(h, RHIResourceState::ShaderResource, stage);

        const auto read = [&builder](RGTextureHandle texture, RHITextureViewDesc desc = {})
        {
            const auto* resource = builder.GetTextureDesc(texture);
            if (!resource)
                return RGTextureViewHandle{};
            desc.type = RHITextureViewType::ShaderResource;
            desc.format = resource->format;
            desc.dimension = resource->dimension;
            return builder.Read(builder.CreateTextureView(texture, desc),
                MakeRGAccessDesc(RHIResourceState::ShaderResource, stage));
        };
        RHITextureViewDesc depth;
        depth.subresourceRange.aspect = RHITextureAspect::Depth;
        m_surface = scene.surface;
        if (m_surface) m_surface->DeclareTrace(builder);
        m_screenTrace = scene.screen.has_value();
        if (scene.screen)
        {
            const auto& screen = *scene.screen;
            m_screenViews = {read(screen.baseColor), read(screen.emission), read(screen.identity)};
            builder.Read(screen.slotHandle, RHIResourceState::ShaderResource, stage);
        }
        m_depth = read(scene.depth, depth);
        m_normal = read(scene.normal);
        m_response = read(dispatch.response);
        m_guide = read(scene.reflectionGuide);
        m_specular = read(scene.specularResponse);
        m_environment = read(scene.environment, scene.environmentDesc);
        RHITextureViewDesc output;
        output.type = RHITextureViewType::UnorderedAccess;
        output.format = RHIFormat::RGBA16_FLOAT;
        const auto access = MakeRGAccessDesc(RHIResourceState::UnorderedAccess, stage);
        const auto outputView = builder.CreateTextureView(dispatch.output, output);
        // Preserve previous rows. The output and the shared counters both
        // carry a dependency from each trace to the next and on to the filter.
        m_output = dispatch.bandIndex.value_or(0u) != 0u
            ? builder.ReadWrite(outputView, access) : builder.Write(outputView, access);
        if (!m_sceneTransport && dispatch.pointOutput.IsValid())
            m_pointOutput = builder.Write(builder.CreateTextureView(dispatch.pointOutput, output), access);
    }

    bool IncidentTrace::Execute(RenderGraphPassContext& context, const IncidentScene& scene,
                                IRHIDevice& device, uint64 sequence)
    try
    {
        const ScopedRenderSetupMeasurement measure("Incident.Execute");
        const auto fail = [&context](const char* message)
        {
            context.MarkExecutionFailed(message);
            return false;
        };
        const auto& dispatch = m_dispatch;
        if (scene.screen.has_value() != m_screenTrace || (m_screenTrace && !scene.sceneTransport))
            return fail("Screen GI cannot switch frame bindings after graph declaration");
        if (m_surface != scene.surface ||
            (m_surface && (!scene.sceneTransport || m_screenTrace || !dispatch.probeGrid ||
                           dispatch.probeGrid->counterBytes != 192u ||
                           (m_surface->radiance ? !SupportsRadianceSceneGI(device.GetCapabilities())
                                                : !SupportsSurfaceSceneGI(device.GetCapabilities())))))
            return fail("GI cache requires the recorded compact scene layout");
        if (scene.sceneTransport != m_sceneTransport)
            return fail("GI transport changed after graph declaration");
        if (m_sceneTransport)
        {
            const auto& deps = dispatch.dependencies;
            if (dispatch.pointOutput.IsValid() || !dispatch.pipeline || !dispatch.table ||
                !dispatch.constants || !dispatch.counters || !scene.accelerationStructure || !scene.sampler ||
                dispatch.table->GetRayTracingPipeline() != dispatch.pipeline.Get() ||
                !HasSceneLayouts(deps) || deps.setLayouts[0] != dispatch.layout ||
                !m_recordedTables || m_recordedTables != scene.sceneTables ||
                !m_recordedTables->Matches(device, scene, deps))
                return fail("Scene GI dispatch, layout or table generation mismatch");
            if ((m_screenTrace || dispatch.probeGrid) && (!scene.accelerationStructure->GetStorageBuffer() ||
                context.GetBuffer(scene.asStorage) != scene.accelerationStructure->GetStorageBuffer()))
                return fail("Scene GI top-level storage does not match the bound acceleration structure");
            if (!MatchesSceneImports(context, scene))
                return fail("Scene GI graph imports do not match the recorded texture and mesh tables");
            const auto& lights = scene.sceneLights;
            if (!lights.lightConstantsBuffer || !HasStructuredRows(lights.pointLightsBuffer, 48) ||
                !HasStructuredRows(lights.spotLightsBuffer, 64) ||
                context.GetBuffer(scene.lightConstantHandle) != lights.lightConstantsBuffer.Get() ||
                context.GetBuffer(scene.pointLightHandle) != lights.pointLightsBuffer.Get() ||
                context.GetBuffer(scene.spotLightHandle) != lights.spotLightsBuffer.Get() ||
                lights.lightConstantsBuffer->GetSize() < RVX_SCENE_GI_LIGHT_CONSTANT_BYTES ||
                !HasFlag(lights.lightConstantsBuffer->GetUsage(), RHIBufferUsage::Constant))
                return fail("Scene GI requires the declared frozen light buffers");
            if (!HasStructuredRows(scene.supplement, 400) || !HasStructuredRows(scene.materials, 288) ||
                !HasStructuredRows(scene.geometry, 80) ||
                context.GetBuffer(scene.supplementHandle) != scene.supplement.Get() ||
                context.GetBuffer(scene.materialHandle) != scene.materials.Get() ||
                context.GetBuffer(scene.geometryHandle) != scene.geometry.Get() ||
                scene.supplement->GetSize() / 400 != scene.materials->GetSize() / 288 ||
                scene.supplement->GetSize() / 400 != scene.geometry->GetSize() / 80)
                return fail("Scene GI requires matching material, geometry and supplementary rows");
        }
        auto* depth = context.GetTextureView(m_depth);
        auto* normal = context.GetTextureView(m_normal);
        auto* response = context.GetTextureView(m_response);
        auto* environment = context.GetTextureView(m_environment);
        auto* output = context.GetTextureView(m_output);
        auto* exposure = context.GetBuffer(scene.exposure);
        auto* guide = context.GetTextureView(m_guide);
        auto* specular = context.GetTextureView(m_specular);
        if (!depth || !normal || !response || !environment || !output || !exposure || !guide || !specular ||
            context.GetBuffer(dispatch.constantHandle) != dispatch.constants.Get() ||
            context.GetBuffer(dispatch.counterHandle) != dispatch.counters.Get())
            return fail("GI graph view realization failed");

        uint32 rayWidth = scene.width;
        uint32 rayHeight = scene.height;
        if (dispatch.bandIndex)
        {
            rayHeight = SceneGITraceBands::Rows(scene.height, *dispatch.bandIndex);
            if (!rayHeight || !rayWidth || !m_sceneTransport || dispatch.probeGrid || m_screenTrace ||
                m_surface || dispatch.observer || device.GetBackendType() != RHIBackendType::Vulkan)
                return fail("Invalid full-density GI trace band");
        }
        if (dispatch.probeGrid)
        {
            const auto& dims = *dispatch.probeGrid;
            const uint64 columns = (uint64{scene.width} + 7u) / 8u;
            const uint64 rows = (uint64{scene.height} + 7u) / 8u;
            const auto exact = [](RHITextureView* view, RHIFormat format, uint64 width, uint64 height)
            {
                const auto* texture = view->GetTexture();
                return texture && texture->GetFormat() == format && texture->GetWidth() == width &&
                       texture->GetHeight() == height && texture->GetSampleCount() == RHISampleCount::Count1;
            };
            if (!m_sceneTransport || m_screenTrace || !scene.width || !scene.height ||
                dims.width != 4u * columns || dims.height != rows ||
                dims.atlasHeight != scene.height + (columns * rows * 4u + scene.width - 1u) / scene.width ||
                (dims.adaptive ? (!SupportsAdaptiveSceneGI(device.GetCapabilities()) ||
                    (dims.counterBytes != SceneGIReplay::RVX_ADAPTIVE_HEADER_BYTES &&
                     dims.counterBytes != SceneGIReplay::AdaptiveBytes(scene.width, scene.height, true))) :
                    (dims.counterBytes != 192u && dims.counterBytes != 232u)) ||
                dispatch.counters->GetSize() != dims.counterBytes ||
                !exact(guide, RHIFormat::RGBA32_UINT, columns, rows * (dims.adaptive ? 2u : 1u)) ||
                !exact(specular, RHIFormat::R32_UINT, scene.width, scene.height) ||
                !exact(output, RHIFormat::RGBA16_FLOAT, scene.width, dims.atlasHeight) ||
                !exact(response, RHIFormat::RGBA16_FLOAT, scene.width, scene.height))
                return fail("Compact probe input, dispatch or atlas dimensions do not match the recorded view");
            rayWidth = dims.width;
            rayHeight = dims.height;
        }

        RHIDescriptorSetDesc desc;
        RHIDescriptorSetRef textures;
        desc.layout = dispatch.layout.Get();
        desc.debugName = m_sceneTransport ? "SceneGIFrameBindings" : "DiffuseGIImmutableBindings";
        desc.BindAccelerationStructure(0, scene.accelerationStructure.Get()).BindTexture(1, output)
            .BindTexture(2, depth).BindTexture(3, normal).BindTexture(4, environment)
            .BindSampler(5, scene.sampler.Get()).BindBuffer(6, dispatch.constants.Get(), 0, 256)
            .BindBuffer(7, exposure).BindBuffer(8, scene.materials.Get()).BindBuffer(9, scene.geometry.Get());
        if (m_sceneTransport)
        {
            const auto& lights = scene.sceneLights;
            desc.BindBuffer(10, dispatch.counters.Get()).BindTexture(11, response)
                .BindTexture(12, guide).BindTexture(13, specular)
                .BindBuffer(14, lights.lightConstantsBuffer.Get(), 0, RVX_SCENE_GI_LIGHT_CONSTANT_BYTES)
                .BindBuffer(15, lights.pointLightsBuffer.Get())
                .BindBuffer(16, lights.spotLightsBuffer.Get())
                .BindBuffer(17, scene.supplement.Get());

            if (scene.screen)
            {
                const auto& screen = *scene.screen;
                if (!screen.rowCount || !HasStructuredRows(screen.slots, 16u) ||
                    screen.slots->GetSize() != uint64{screen.rowCount} * 16u ||
                    context.GetBuffer(screen.slotHandle) != screen.slots.Get() ||
                    !context.RetainSubmissionResource(Ref<RefCounted>(screen.slots)))
                    return fail("Screen GI material association is missing or stale");
                const std::array sources{screen.baseColor, screen.emission, screen.identity};
                constexpr std::array formats{RHIFormat::RGBA8_UNORM_SRGB, RHIFormat::RGBA16_FLOAT,
                                             RHIFormat::R32_UINT};
                for (uint32 i = 0; i < sources.size(); ++i)
                {
                    auto* view = context.GetTextureView(m_screenViews[i]);
                    auto* source = context.GetTexture(sources[i]);
                    if (!view || !source || view->GetTexture() != source ||
                        source->GetFormat() != formats[i] || source->GetWidth() != scene.width ||
                        source->GetHeight() != scene.height || source->GetSampleCount() != RHISampleCount::Count1 ||
                        !context.RetainSubmissionResource(Ref<RefCounted>(view)))
                        return fail("Screen GI surface does not match the declared view");
                    desc.BindTexture(18u + i, view);
                }
                desc.BindBuffer(21u, screen.slots.Get(), 0u, screen.slots->GetSize());
            }

            if (m_surface && !m_surface->Bind(context, desc, sequence, dispatch.counters.Get()))
                return fail("Surface GI source or capture table does not match the recorded frame");
            textures = m_recordedTables->m_textureSet;
            if (scene.textures.empty())
            {
                // The normal SRV is already declared for this pass. It is a
                // transient filler only and must never enter the static cache.
                textures = MakeSceneTextureSet(device, dispatch.dependencies.setLayouts[1].Get(),
                                               scene.textures, normal);
                if (!textures || !textures->IsReadyForBinding(dispatch.dependencies.setLayouts[1].Get()) ||
                    !context.RetainSubmissionResource(Ref<RefCounted>(normal)) ||
                    !context.RetainSubmissionResource(Ref<RefCounted>(textures)))
                    return fail("Scene GI temporary texture table creation or retention failed");
            }
            // The recorded table snapshot owns both persistent sets and all
            // referenced views and buffers until the last queue completes.
            if (!context.RetainSubmissionResource(Ref<RefCounted>(m_recordedTables)) ||
                !context.RetainSubmissionResource(Ref<RefCounted>(lights.lightConstantsBuffer)) ||
                !context.RetainSubmissionResource(Ref<RefCounted>(lights.pointLightsBuffer)) ||
                !context.RetainSubmissionResource(Ref<RefCounted>(lights.spotLightsBuffer)) ||
                !context.RetainSubmissionResource(Ref<RefCounted>(scene.supplement)))
                return fail("Scene GI table or frozen input retention failed");
        }
        else
        {
            desc.BindBuffer(778, dispatch.counters.Get()).BindTexture(779, response)
                .BindTexture(780, guide).BindTexture(781, specular);
            if (dispatch.pointOutput.IsValid())
            {
                auto* point = context.GetTextureView(m_pointOutput);
                if (!point || point == output)
                    return fail("Missing or aliased point irradiance output");
                desc.BindTexture(782, point);
            }
            // All 256 slots belong to the material table, including its last entries.
            for (uint32 i = 0; i < 256; ++i)
                desc.BindTexture(10, i < scene.textures.size() ? scene.textures[i].Get() : normal, i);
            constexpr std::array<uint32, 4> slots{266, 394, 522, 650};
            for (uint32 t = 0; t < slots.size(); ++t)
            {
                const auto& buffers = scene.meshBuffers[t];
                for (uint32 i = 0; i < 128; ++i)
                    desc.BindBuffer(slots[t], i < buffers.size() ? buffers[i].Get() : scene.geometry.Get(),
                                    0, RVX_WHOLE_SIZE, i);
            }
        }
        auto set = device.CreateDescriptorSet(desc);
        if (!set || !set->IsReadyForBinding(dispatch.layout.Get()) ||
            !context.RetainSubmissionResource(Ref<RefCounted>(this)) ||
            !context.RetainSubmissionResource(Ref<RefCounted>(set)) ||
            !dispatch.dependencies.RetainForSubmission(context))
            return fail("GI descriptor or submission retention failed");

        auto& commands = context.Commands();
        commands.SetPipeline(dispatch.pipeline.Get());
        commands.SetDescriptorSet(0, set.Get());
        if (m_sceneTransport)
        {
            commands.SetDescriptorSet(1, textures.Get());
            commands.SetDescriptorSet(2, m_recordedTables->m_meshSet.Get());
        }
        const auto& observer = dispatch.observer;
        if (observer && !observer->Begin(commands, sequence, IncidentStage::Trace))
            return fail("Incident trace observer begin failed");
        commands.DispatchRays({dispatch.table.Get(), rayWidth, rayHeight, 1});
        // A fresh TLAS must remain local to this logical recording. The
        // executor closes the pass before splitting its native commands.
        if (dispatch.bandIndex.has_value())
            context.RequireSubmissionSegment();
        if (observer && !observer->End(commands, sequence, IncidentStage::Trace))
            return fail("Incident trace observer end failed");
        return true;
    }
    catch (const std::bad_alloc&)
    {
        if (!m_sceneTransport)
            throw;
        context.MarkExecutionFailed("Scene GI submission resource allocation failed");
        return false;
    }
}
