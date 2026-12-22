#include "Render/RayTracing/DiffuseGI.h"
#include "Core/Log.h"

#include "RayTracing/DiffuseGICompletion.h"
#include "RayTracing/PointBounceDiagnostics.h"
#include "Render/Graph/ResourceViewCache.h"
#include "Render/Lighting/LightingFramePlan.h"
#include "Render/PipelineCache.h"
#include "Render/Pipelines/RayTracingPipelines.h"
#include "Render/RayTracing/RayTracingSceneManager.h"
#include "Resources/RenderResourceRegistry.h"
#include "Resources/RenderSubmissionTracker.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstring>

namespace RVX
{
    struct DiffuseGIFrame final : RefCounted
    {
        uint64 sequence = 0;
        GPUCompletionToken completion{};
        bool dispatched = false;
        bool readbackRecorded = false;
        bool presented = false;
        bool abandoned = false;
        bool litReflections = false;
        PointBounce::Light pointLight{};
        std::array<uint32, 4> extentSamplesSeed{};

        [[nodiscard]] uint64 CounterBytes() const noexcept
        {
            return pointLight.lightId != 0 ? sizeof(PointBounce::Counters) : PointBounce::RVX_GI_BASE_BYTES;
        }
        IRHIDevice* device = nullptr;
        RHIPipelineRef pipeline;
        RHIShaderTableRef table;
        RHIDescriptorSetLayoutRef layout;
        RayTracingPipelineDependencies pipelineDependencies;
        RHIAccelerationStructureRef accelerationStructure;
        RHISamplerRef sampler;
        RHIBufferRef constants;
        RHIBufferRef materials;
        RHIBufferRef geometry;
        RHIBufferRef zero;
        RHIBufferRef counters;
        RHIBufferRef readback;
        std::vector<RHITextureViewRef> textures;
        std::array<std::vector<RHIBufferRef>, 4> meshBuffers;
        RGBufferHandle asStorage{}, materialHandle{}, geometryHandle{}, constantHandle{}, exposure{};
        RGBufferHandle zeroHandle{}, counterHandle{}, readbackHandle{};
        RGTextureHandle output{}, depth{}, normal{}, response{}, environment{};
        RGTextureHandle reflectionGuide{}, specularResponse{};
        std::vector<RGTextureHandle> textureHandles;
        std::array<std::vector<RGBufferHandle>, 4> meshHandles;
        RGTextureViewHandle outputView{}, depthView{}, normalView{}, responseView{}, environmentView{};
        RGTextureViewHandle reflectionGuideView{}, specularResponseView{};
        RHITextureViewDesc environmentDesc{};
        uint32 width = 0, height = 0;
    };

    namespace
    {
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
        m_device=device; m_pipelines=pipelines; m_scene=scene; m_resources=resources;
        m_rtPipelines = pipelines ? pipelines->GetRayTracingPipelineProvider() : nullptr;
        m_views=views; m_submissions=submissions;
    }

    bool DiffuseGI::Record(RenderFeatureGraphBuilder& graph,
        const RenderPassRecordContext& context, const LightingOutputs& lighting,
        RGTextureHandle& irradiance, std::string& error)
    {
        irradiance={}; Poll();
        const auto fail = [&error](const char* message) { error=message; return false; };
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
        if(context.litReflections && (!context.lightingPlan ||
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
        frame->pipeline=RHIPipelineRef(m_rtPipelines->GetDiffuseGIPipeline());
        frame->table=RHIShaderTableRef(m_rtPipelines->GetDiffuseGIShaderTable());
        frame->layout=RHIDescriptorSetLayoutRef(m_rtPipelines->GetDiffuseGISetLayout());
        frame->pipelineDependencies = m_rtPipelines->GetDependencies(RayTracingPipelineKind::DiffuseGI);
        frame->sampler=m_pipelines->GetEnvironmentIBLSamplerRef();
        frame->accelerationStructure=context.rayTracingScene.topLevelAS;
        if (!frame->pipeline || !frame->table || !frame->layout || !frame->sampler)
            return fail("Required cooked GI pipeline family is unavailable");
        const auto& materials=m_scene->GetMaterialRecords();
        const auto& geometry=m_scene->GetGeometryRecords();
        if (materials.empty() || materials.size()!=geometry.size()) return fail("GI material/geometry table mismatch");
        for (const auto& material : materials)
            if (material.sourceMaterialValid!=1 || (material.sourceTextureFlags & ~31u)!=0 ||
                material.shadingModel==1 || material.shadingModel>3)
                return fail("GI material is missing or uses unsupported texture/shading extensions");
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
            uint64(frame->width)*frame->height > 0xffffffffu / (context.diffuseGISamplesPerPixel * 64u))
            return fail("GI extent/sample count exceeds the bounded diagnostic contract");
        constants.extentSamplesSeed={frame->width,frame->height,context.diffuseGISamplesPerPixel,
            static_cast<uint32>(context.effectTime.simulationTick) ^ (context.effectTime.deterministicSeed*0x9e3779b9u)};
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
        frame->constants=Upload(*m_device,constantsBytes.data(),256,0,RHIBufferUsage::Constant,"GIConstants");
        constexpr PointBounce::Counters zero{};
        frame->zero = Upload(*m_device, zero.data(), frame->CounterBytes(), 0,
                             RHIBufferUsage::CopySrc, "GICounterZero");
        RHIBufferDesc counters;
        counters.size = frame->CounterBytes();
        counters.usage = RHIBufferUsage::UnorderedAccess | RHIBufferUsage::CopyDst | RHIBufferUsage::CopySrc;
        counters.debugName="GICounters";
        frame->counters=m_device->CreateBuffer(counters);
        counters.memoryType=RHIMemoryType::Readback; counters.usage=RHIBufferUsage::CopyDst;
        counters.debugName="GICounterReadback";
        frame->readback=m_device->CreateBuffer(counters);
        if (!frame->materials || !frame->geometry || !frame->constants || !frame->zero || !frame->counters || !frame->readback)
            return fail("GI immutable upload or diagnostic allocation failed");
        auto& raw=graph;
        frame->asStorage=context.rayTracingScene.topLevelASStorage;
        frame->materialHandle=raw.ImportBuffer(frame->materials,RHIResourceState::ShaderResource);
        frame->geometryHandle=raw.ImportBuffer(frame->geometry,RHIResourceState::ShaderResource);
        frame->constantHandle=raw.ImportBuffer(frame->constants,RHIResourceState::ConstantBuffer);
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
        const auto& ids=m_scene->GetInstanceMaterialTextureTable();
        if(ids.size()>256) return fail("GI texture table exceeds capacity");
        for (uint64 id : ids)
        {
            const RenderResourceHandle handle{static_cast<uint32>(id>>32),static_cast<uint32>(id)};
            const auto* texture=m_resources->ResolveTexture(handle);
            if(!texture || !texture->texture) return fail("GI material texture is not resident");
            if(!texture->accessSnapshot.subresourceOverrides.empty()) return fail("GI texture has non-uniform access provenance");
            auto* view=m_views->GetDefaultSRV(texture->texture.Get());
            if(!view) return fail("GI material texture view is unavailable");
            frame->textures.push_back(RHITextureViewRef(view));
            auto& accesses=context.results->externalTextureAccesses;
            const auto existing=std::find_if(accesses.begin(),accesses.end(),[handle](const auto& item)
                {return item.resource==handle;});
            const auto imported=existing!=accesses.end() ? existing->graphTexture :
                raw.ImportTexture(texture->texture,texture->accessSnapshot);
            if(existing==accesses.end()) accesses.push_back({handle,imported});
            // Share the raster import and publish its realized final access
            // through the existing submission/rollback ledger. Off-screen
            // textures sampled only by GI need this handoff too.
            raw.SetExportState(imported,RHIResourceState::ShaderResource);
            frame->textureHandles.push_back(imported);
        }
        const std::array<const std::vector<RHIBuffer*>*,4> tables{
            &m_scene->GetInstanceAlphaIndexBufferTable(),&m_scene->GetInstanceAlphaUVBufferTable(),
            &m_scene->GetInstanceAlphaNormalBufferTable(),&m_scene->GetInstanceAlphaTangentBufferTable()};
        for(size_t table=0;table<4;++table)
        {
            if(tables[table]->size()>128) return fail("GI geometry table exceeds capacity");
            for(auto* buffer:*tables[table])
            {
                RHIBufferAccessSnapshot access;
                if(!m_resources->ResolveMeshBufferAccess(buffer,access)) return fail("GI mesh access provenance unavailable");
                frame->meshBuffers[table].push_back(RHIBufferRef(buffer));
                const auto imported=raw.ImportBuffer(RHIBufferRef(buffer),access);
                raw.SetExportAccess(imported,access.uniformAccess);
                frame->meshHandles[table].push_back(imported);
            }
        }
        auto desc=RHITextureDesc::Texture2D(frame->width,frame->height,RHIFormat::RGBA16_FLOAT,
            RHITextureUsage::ShaderResource|RHITextureUsage::UnorderedAccess);
        desc.debugName="DiffuseGIPreExposedIrradiance";
        frame->output=graph.CreateTexture(desc);
        if(!frame->output.IsValid()) return fail("GI output allocation failed");
        struct PassData { Ref<DiffuseGIFrame> frame; };
        if(!graph.AddPass<PassData>("DiffuseGICounterClear",RenderGraphPassType::Copy,
            [frame](RenderGraphBuilder& b,PassData& d)
            { d.frame=frame; b.Read(frame->zeroHandle,RHIResourceState::CopySource); b.Write(frame->counterHandle,RHIResourceState::CopyDest); },
            [](const PassData& d,RenderGraphPassContext& c)
            {
                c.Commands().CopyBuffer(d.frame->zero.Get(), d.frame->counters.Get(),
                                        0, 0, d.frame->CounterBytes());
            })) return fail("GI counter clear could not be registered");
        if(!graph.AddPass<PassData>("RayTracedDiffuseGI",RenderGraphPassType::RayTracing,
            [frame](RenderGraphBuilder& b,PassData& d)
            {
                d.frame=frame;
                b.Read(frame->asStorage,RHIResourceState::AccelerationStructureRead,RHIShaderStage::AllRayTracing);
                for(auto h:{frame->materialHandle,frame->geometryHandle,frame->exposure})
                    b.Read(h,RHIResourceState::ShaderResource,RHIShaderStage::AllRayTracing);
                b.Read(frame->constantHandle,RHIResourceState::ConstantBuffer,RHIShaderStage::AllRayTracing);
                b.ReadWrite(frame->counterHandle,MakeRGAccessDesc(RHIResourceState::UnorderedAccess,RHIShaderStage::AllRayTracing));
                for(auto h:frame->textureHandles) b.Read(h,RHIResourceState::ShaderResource,RHIShaderStage::AllRayTracing);
                for(const auto& table:frame->meshHandles) for(auto h:table)
                    b.Read(h,RHIResourceState::ShaderResource,RHIShaderStage::AllRayTracing);
                RHITextureViewDesc depth; depth.subresourceRange.aspect=RHITextureAspect::Depth;
                frame->depthView=ReadTexture(b,frame->depth,depth);
                frame->normalView=ReadTexture(b,frame->normal);
                frame->responseView=ReadTexture(b,frame->response);
                frame->reflectionGuideView=ReadTexture(b,frame->reflectionGuide);
                frame->specularResponseView=ReadTexture(b,frame->specularResponse);
                frame->environmentView=ReadTexture(b,frame->environment,frame->environmentDesc);
                RHITextureViewDesc output; output.type=RHITextureViewType::UnorderedAccess;
                output.format=RHIFormat::RGBA16_FLOAT;
                frame->outputView=b.Write(b.CreateTextureView(frame->output,output),
                    MakeRGAccessDesc(RHIResourceState::UnorderedAccess,RHIShaderStage::AllRayTracing));
            },
            [](const PassData& d,RenderGraphPassContext& c)
            {
                auto& f=*d.frame;
                auto* depth=c.GetTextureView(f.depthView); auto* normal=c.GetTextureView(f.normalView);
                auto* response=c.GetTextureView(f.responseView); auto* environment=c.GetTextureView(f.environmentView);
                auto* output=c.GetTextureView(f.outputView); auto* exposure=c.GetBuffer(f.exposure);
                auto* guide=c.GetTextureView(f.reflectionGuideView);
                auto* specular=c.GetTextureView(f.specularResponseView);
                if(!depth||!normal||!response||!environment||!output||!exposure||!guide||!specular)
                { c.MarkExecutionFailed("GI graph view realization failed"); return; }
                RHIDescriptorSetDesc desc;
                desc.layout=f.layout.Get(); desc.debugName="DiffuseGIImmutableBindings";
                desc.BindAccelerationStructure(0,f.accelerationStructure.Get()).BindTexture(1,output)
                    .BindTexture(2,depth).BindTexture(3,normal).BindTexture(4,environment)
                    .BindSampler(5,f.sampler.Get()).BindBuffer(6,f.constants.Get(),0,256)
                    .BindBuffer(7,exposure).BindBuffer(8,f.materials.Get()).BindBuffer(9,f.geometry.Get())
                    .BindBuffer(778,f.counters.Get()).BindTexture(779,response)
                    .BindTexture(780,guide).BindTexture(781,specular);
                for(uint32 i=0;i<256;++i) desc.BindTexture(10,i<f.textures.size()?f.textures[i].Get():normal,i);
                constexpr std::array<uint32,4> slots{266,394,522,650};
                for(uint32 t=0;t<4;++t) for(uint32 i=0;i<128;++i)
                    desc.BindBuffer(slots[t],i<f.meshBuffers[t].size()?f.meshBuffers[t][i].Get():f.geometry.Get(),0,RVX_WHOLE_SIZE,i);
                auto set=f.device->CreateDescriptorSet(desc);
                if(!set || !c.RetainSubmissionResource(Ref<RefCounted>(d.frame)) ||
                    !c.RetainSubmissionResource(Ref<RefCounted>(set)) ||
                    !f.pipelineDependencies.RetainForSubmission(c))
                { c.MarkExecutionFailed("GI descriptor or submission retention failed"); return; }
                c.Commands().SetPipeline(f.pipeline.Get()); c.Commands().SetDescriptorSet(0,set.Get());
                c.Commands().DispatchRays({f.table.Get(),f.width,f.height,1}); f.dispatched=true;
            })) return fail("GI trace could not be registered");
        irradiance=frame->output; m_pending.push_back(frame); error.clear(); return true;
    }

    bool DiffuseGI::Filter(RenderFeatureGraphBuilder& graph, const RenderPassRecordContext& context,
        const LightingOutputs& lighting, RGTextureHandle input, RGTextureHandle& output, std::string& error)
    {
        output={};
        if(!m_device || !m_rtPipelines) {error="GI filter dependencies unavailable";return false;}
        struct GISpatialData
        {
            IRHIDevice* device=nullptr;
            RHIPipelineRef pipeline;
            RHIDescriptorSetLayoutRef layout;
            RayTracingPipelineDependencies pipelineDependencies;
            RHIBufferRef constants;
            std::array<RGTextureHandle,4> inputs;
            std::array<RGTextureViewHandle,4> views;
            RGTextureViewHandle outputView;
            uint32 width=0,height=0;
        };
        GISpatialData resources;
        resources.device=m_device;
        resources.pipeline=RHIPipelineRef(m_rtPipelines->GetDiffuseGISpatialPipeline());
        resources.layout=RHIDescriptorSetLayoutRef(m_rtPipelines->GetDiffuseGISpatialSetLayout());
        resources.pipelineDependencies = m_rtPipelines->GetDependencies(RayTracingPipelineKind::DiffuseGISpatial);
        resources.width=lighting.hdrSceneColorMetadata.extent.width;
        resources.height=lighting.hdrSceneColorMetadata.extent.height;
        if(!resources.pipeline || !resources.layout) {error="Required cooked GI spatial pipeline unavailable";return false;}
        const auto* source=graph.GetGraph().GetTextureDesc(input);
        if(!source || source->width!=resources.width || source->height!=resources.height ||
            source->format!=RHIFormat::RGBA16_FLOAT) {error="GI filter extent/format mismatch";return false;}
        const auto p=context.view.projectionMatrix;
        struct Parameters { Vec4 projection; std::array<uint32,4> extent; };
        for(uint32 step : {1u,2u})
        {
            Parameters parameters{Vec4(p[2][2],p[3][2],p[2][3],p[3][3]),
                {resources.width,resources.height,step,context.litReflections?1u:0u}};
            std::array<uint8,256> bytes{};std::memcpy(bytes.data(),&parameters,sizeof(parameters));
            resources.constants=Upload(*m_device,bytes.data(),256,0,RHIBufferUsage::Constant,"GISpatialParameters");
            if(!resources.constants){error="GI filter immutable constants unavailable";return false;}
            resources.inputs={input,context.view.depthTarget,lighting.worldNormal,lighting.materialIdentity};
            if(!lighting.materialIdentity.IsValid()) {error="Indirect filter material identity unavailable";return false;}
            auto desc=RHITextureDesc::Texture2D(resources.width,resources.height,RHIFormat::RGBA16_FLOAT,
                RHITextureUsage::ShaderResource|RHITextureUsage::UnorderedAccess);
            desc.debugName=step==1?"GISpatialOne":"GISpatialTwo";
            output=graph.CreateTexture(desc);
            if(!output.IsValid()) {error="GI filter output unavailable";return false;}
            if(!graph.AddPass<GISpatialData>(step==1?"DiffuseGISpatial1":"DiffuseGISpatial2",RenderGraphPassType::Compute,
                [resources,output](RenderGraphBuilder& b,GISpatialData& d)
                {
                    d=resources;
                    for(uint32 i=0;i<4;++i)
                    {
                        RHITextureViewDesc view;if(i==1)view.subresourceRange.aspect=RHITextureAspect::Depth;
                        d.views[i]=ReadTexture(b,d.inputs[i],view,RHIShaderStage::Compute);
                    }
                    RHITextureViewDesc view;view.type=RHITextureViewType::UnorderedAccess;view.format=RHIFormat::RGBA16_FLOAT;
                    d.outputView=b.Write(b.CreateTextureView(output,view),MakeRGAccessDesc(RHIResourceState::UnorderedAccess,RHIShaderStage::Compute));
                },
                [](const GISpatialData& d,RenderGraphPassContext& c)
                {
                    RHIDescriptorSetDesc desc;desc.layout=d.layout.Get();
                    for(uint32 i=0;i<4;++i)
                    {
                        auto* view=c.GetTextureView(d.views[i]);
                        if(!view){c.MarkExecutionFailed("GI filter guide missing");return;}
                        desc.BindTexture(i==3?5:i,view);
                    }
                    auto* outputView=c.GetTextureView(d.outputView);
                    if(!outputView){c.MarkExecutionFailed("GI filter output missing");return;}
                    desc.BindTexture(3,outputView).BindBuffer(4,d.constants.Get(),0,256);
                    auto set=d.device->CreateDescriptorSet(desc);
                    if(!set || !c.RetainSubmissionResource(Ref<RefCounted>(set)) ||
                        !c.RetainSubmissionResource(Ref<RefCounted>(d.pipeline)) ||
                        !c.RetainSubmissionResource(Ref<RefCounted>(d.layout)) ||
                        !c.RetainSubmissionResource(Ref<RefCounted>(d.constants)) ||
                        !d.pipelineDependencies.RetainForSubmission(c))
                    {c.MarkExecutionFailed("GI filter retention failed");return;}
                    c.Commands().SetPipeline(d.pipeline.Get());c.Commands().SetDescriptorSet(0,set.Get());
                    c.Commands().Dispatch((d.width+7)/8,(d.height+7)/8,1);
                })) {error="GI filter graph registration failed";return false;}
            input=output;
        }
        return true;
    }

    bool DiffuseGI::Composite(RenderFeatureGraphBuilder& graph, const RenderPassRecordContext& context, const LightingOutputs& lighting,
        RGTextureHandle filteredIrradiance, RGTextureHandle& output, std::string& error)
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
            std::array<RGTextureHandle,5> inputs;
            std::array<RGTextureViewHandle,5> views;
            RGTextureViewHandle outputView;
            uint32 width=0,height=0;
        };
        GICompositeData resources;
        const auto pending=std::find_if(m_pending.begin(),m_pending.end(),[&lighting](const auto& frame)
            {return frame->sequence==lighting.frameIdentity.frameSequence && frame->completion.count==0;});
        if(pending==m_pending.end()) {error="GI replacement has no matching trace record"; return false;}
        resources.frame=*pending;
        if(resources.frame->litReflections!=context.litReflections)
        {error="Indirect transport output domain differs from its composite";return false;}
        resources.device=m_device;
        resources.pipeline=RHIPipelineRef(m_rtPipelines?m_rtPipelines->GetDiffuseGICompositePipeline():nullptr);
        resources.layout=RHIDescriptorSetLayoutRef(m_rtPipelines?m_rtPipelines->GetDiffuseGICompositeSetLayout():nullptr);
        if (m_rtPipelines)
        {
            resources.pipelineDependencies = m_rtPipelines->GetDependencies(RayTracingPipelineKind::DiffuseGIComposite);
        }
        resources.inputs={lighting.hdrSceneColor,lighting.baseIndirectDiffuse,lighting.diffuseResponse,filteredIrradiance,lighting.baseIndirectSpecular};
        if(!resources.pipeline || !resources.layout || !m_device)
        { error="Required GI replacement pipeline unavailable"; return false; }
        for(auto handle:resources.inputs)
        {
            const auto* desc=graph.GetGraph().GetTextureDesc(handle);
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
            {static_cast<uint32>(context.diffuseGIDiagnosticView),context.litReflections?1u:0u,0,0}};
        std::memcpy(parameterBytes.data(),&parameters,sizeof(parameters));
        resources.parameters=Upload(*m_device,parameterBytes.data(),256,0,RHIBufferUsage::Constant,"GICompositeParameters");
        if(!resources.sampler || !resources.parameters){error="GI jitter-aligned replacement inputs unavailable";return false;}
        auto desc=RHITextureDesc::Texture2D(resources.width,resources.height,RHIFormat::RGBA16_FLOAT,
            RHITextureUsage::ShaderResource|RHITextureUsage::UnorderedAccess|RHITextureUsage::RenderTarget);
        desc.debugName="DiffuseGIResolvedScene";
        output=graph.CreateTexture(desc);
        if(!output.IsValid()) {error="GI replacement output allocation failed"; return false;}
        const bool composed=graph.AddPass<GICompositeData>("DiffuseGIReplacement",RenderGraphPassType::Compute,
            [resources,output](RenderGraphBuilder& b,GICompositeData& d)
            {
                d=resources;
                b.ReadWrite(d.frame->counterHandle,MakeRGAccessDesc(RHIResourceState::UnorderedAccess,RHIShaderStage::Compute));
                for(size_t i=0;i<5;++i) d.views[i]=ReadTexture(b,d.inputs[i],{},RHIShaderStage::Compute);
                RHITextureViewDesc view; view.type=RHITextureViewType::UnorderedAccess; view.format=RHIFormat::RGBA16_FLOAT;
                d.outputView=b.Write(b.CreateTextureView(output,view),MakeRGAccessDesc(RHIResourceState::UnorderedAccess,RHIShaderStage::Compute));
            },
            [](const GICompositeData& d,RenderGraphPassContext& c)
            {
                RHIDescriptorSetDesc bindings; bindings.layout=d.layout.Get();
                for(uint32 i=0;i<5;++i)
                {
                    auto* view=c.GetTextureView(d.views[i]);
                    if(!view){c.MarkExecutionFailed("GI replacement input view missing");return;}
                    bindings.BindTexture(i==4 ? 8 : i,view);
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
        return graph.AddPass<ReadbackData>("DiffuseGIDiagnosticReadback",RenderGraphPassType::Copy,
            [frame=resources.frame](RenderGraphBuilder& b,ReadbackData& d)
            { d.frame=frame; b.Read(frame->counterHandle,RHIResourceState::CopySource); b.Write(frame->readbackHandle,RHIResourceState::CopyDest); },
            [](const ReadbackData& d,RenderGraphPassContext& c)
            {
                c.Commands().CopyBuffer(d.frame->counters.Get(), d.frame->readback.Get(),
                                        0, 0, d.frame->CounterBytes());
                d.frame->readbackRecorded = true;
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
    { std::erase_if(m_pending,[](const auto& frame){return frame->completion.count==0;}); }
    void DiffuseGI::NotifyPresented(uint64 sequence) noexcept
    {
        for(auto& frame:m_pending) if(frame->sequence==sequence && frame->completion.count!=0)
            frame->presented=true;
    }
    void DiffuseGI::AbandonPresentedCandidate(uint64 sequence) noexcept
    {
        for(auto& frame:m_pending) if(frame->sequence==sequence && !frame->presented)
            frame->abandoned=true;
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
                DiffuseGICompletion::Lost(m_completed, frame->sequence);
                return true;
            }
            if(status!=GPUCompletionStatus::Completed) return false;
            if(frame->abandoned) return true;
            if(!frame->presented) return false;
            PointBounce::Counters counts{};
            const auto* bytes = frame->readback->Map();
            if (bytes)
            {
                std::memcpy(counts.data(), bytes, static_cast<size_t>(frame->CounterBytes()));
                frame->readback->Unmap();
            }
            else
            {
                counts[1] = 1;
            }
            std::optional<RenderPointBounceStats> pointBounce;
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
            if(counts[1]!=0) RVX_RENDER_ERROR("GI GPU validation: frame={}, rays={}, invalid={}, hits={}, transmission={}, categoryMask={}, firstPixel={}, instance={}, value={:.9g}",
                frame->sequence,counts[0],counts[1],counts[2],counts[3],counts[4],counts[5],counts[6],invalidValue);
            RenderDiffuseGIStats result{
                frame->sequence, counts[0], counts[1], counts[2], counts[3], true, counts[4], counts[5]};
            result.reflectedRays = counts[10];
            if (pointBounce && pointBounce->receiverPixels)
                result.pointBounce = pointBounce;
            DiffuseGICompletion::Accept(m_completed, result);
            return true;
        });
    }
    void DiffuseGI::Shutdown()
    { m_pending.clear(); m_completed={}; m_device=nullptr; m_rtPipelines=nullptr; m_submissions=nullptr; }
}
