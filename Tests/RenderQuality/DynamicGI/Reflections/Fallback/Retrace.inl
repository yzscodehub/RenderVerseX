// Inserted inside namespace RVX in the private DiffuseGI.cpp only.
// Reuse source handles and immutable inputs, never the GI output, counters,
// readback or history. The primary dispatch owns its own graph view handles.
namespace
{
    struct RetraceResources final : RefCounted
    {
        Ref<DiffuseGIFrame> source;
        RHIPipelineRef pipeline;
        RHIShaderTableRef table;
        RHIDescriptorSetLayoutRef layout;
        RayTracingPipelineDependencies dependencies;
        RHIBufferRef constants, zero, counters;
        RGBufferHandle constantHandle{}, zeroHandle{}, counterHandle{}, readbackHandle{};
        RGTextureViewHandle depth{}, normal{}, mask{}, environment{}, guide{}, response{}, scene{}, baseline{}, output{};
        std::shared_ptr<RoomRetrace::Evidence> evidence;
    };

    struct RetraceData
    {
        Ref<RetraceResources> resources;
    };

    void ExecuteRetrace(const RetraceData& data, RenderGraphPassContext& c)
    {
        auto& r = *data.resources;
        auto& f = *r.source;
        auto* depth = c.GetTextureView(r.depth);
        auto* normal = c.GetTextureView(r.normal);
        auto* mask = c.GetTextureView(r.mask);
        auto* environment = c.GetTextureView(r.environment);
        auto* guide = c.GetTextureView(r.guide);
        auto* response = c.GetTextureView(r.response);
        auto* scene = c.GetTextureView(r.scene);
        auto* baseline = c.GetTextureView(r.baseline);
        auto* output = c.GetTextureView(r.output);
        auto* exposure = c.GetBuffer(f.exposure);
        if (!depth || !normal || !mask || !environment || !guide || !response || !scene || !baseline ||
            !output || !exposure || c.GetBuffer(r.constantHandle) != r.constants.Get() ||
            c.GetBuffer(r.counterHandle) != r.counters.Get() || f.textures.size() > 254)
        {
            c.MarkExecutionFailed("Room retrace graph bindings are incomplete");
            return;
        }
        RHIDescriptorSetDesc desc;
        desc.layout = r.layout.Get();
        desc.debugName = "RoomRetraceBindings";
        desc.BindAccelerationStructure(0,f.accelerationStructure.Get()).BindTexture(1,output)
            .BindTexture(2,depth).BindTexture(3,normal).BindTexture(4,environment)
            .BindSampler(5,f.sampler.Get()).BindBuffer(6,r.constants.Get(),0,256)
            .BindBuffer(7,exposure).BindBuffer(8,f.materials.Get()).BindBuffer(9,f.geometry.Get())
            .BindBuffer(778,r.counters.Get()).BindTexture(779,mask)
            .BindTexture(780,guide).BindTexture(781,response);
        for (uint32 i=0; i<254; ++i)
            desc.BindTexture(10,i < f.textures.size() ? f.textures[i].Get() : normal,i);
        desc.BindTexture(10,scene,254).BindTexture(10,baseline,255);
        constexpr std::array<uint32,4> slots{266,394,522,650};
        for (uint32 t=0; t<4; ++t)
            for (uint32 i=0; i<128; ++i)
                desc.BindBuffer(slots[t],i < f.meshBuffers[t].size() ? f.meshBuffers[t][i].Get() : f.geometry.Get(),
                                0,RVX_WHOLE_SIZE,i);
        auto set = f.device->CreateDescriptorSet(desc);
        if (!set || !set->IsReadyForBinding(r.layout.Get()) ||
            !c.RetainSubmissionResource(Ref<RefCounted>(data.resources)) ||
            !c.RetainSubmissionResource(Ref<RefCounted>(set)) ||
            !r.dependencies.RetainForSubmission(c))
        {
            c.MarkExecutionFailed("Room retrace descriptor or resource retention failed");
            return;
        }
        c.Commands().SetPipeline(r.pipeline.Get());
        c.Commands().SetDescriptorSet(0,set.Get());
        c.Commands().DispatchRays({r.table.Get(),f.width,f.height,1});
        r.evidence->dispatched = true;
    }

    bool AddRetrace(RenderFeatureGraphBuilder& graph, const Ref<DiffuseGIFrame>& frame,
                    const RenderPassRecordIdentity& identity, GIConstants constants,
                    RGTextureHandle scene, RGTextureHandle mask, RGTextureHandle baseline,
                    RGTextureHandle& resolved, IRayTracingPipelineProvider* provider)
    {
        auto* owner = RoomRetrace::current;
        if (!owner || owner->sequence != frame->sequence || owner->evidence || !graph.IsValid() ||
            !identity.Matches(graph.GetGraph()) || identity.frameSequence != frame->sequence ||
            frame->width != 2560 || frame->height != 1440 ||
            frame->textures.size() > 254 || frame->pointOutput.IsValid() || frame->litReflections ||
            frame->pointLights.enabled || frame->pointLight.lightId || frame->completion.count)
            return false;

        const auto valid = [&](RGTextureHandle handle, RHIFormat format) {
            if (!handle.IsValid() || !HasCurrentGraphProvenance(handle,identity))
                return false;
            const auto* desc = graph.GetGraph().GetTextureDesc(handle);
            return desc && desc->width == frame->width && desc->height == frame->height &&
                   desc->format == format && desc->dimension == RHITextureDimension::Texture2D &&
                   desc->sampleCount == RHISampleCount::Count1 && desc->depth == 1 && desc->arraySize == 1 &&
                   HasFlag(desc->usage,RHITextureUsage::ShaderResource);
        };
        if (!valid(scene,RHIFormat::RGBA16_FLOAT) || !valid(mask,RHIFormat::R8_UNORM) ||
            !valid(baseline,RHIFormat::RGBA16_FLOAT) || scene.index == baseline.index)
            return false;

        auto r = MakeRef<RetraceResources>();
        r->source = frame;
#if defined(RVX_SEPARATE_RETRACE_PIPELINE)
        if (!provider || constants.extentSamplesSeed[2]!=4)
            return false;
        r->pipeline = RHIPipelineRef(provider->GetLayeredDiffuseGIPipeline());
        r->table = RHIShaderTableRef(provider->GetLayeredDiffuseGIShaderTable());
        r->layout = RHIDescriptorSetLayoutRef(provider->GetLayeredDiffuseGISetLayout());
        r->dependencies = provider->GetDependencies(RayTracingPipelineKind::LayeredDiffuseGI);
        if (!r->pipeline || !r->table || !r->layout || r->pipeline.Get() == frame->pipeline.Get() ||
            r->table.Get() == frame->table.Get())
            return false;
#else
        (void)provider;
        r->pipeline = frame->pipeline;
        r->table = frame->table;
        r->layout = frame->layout;
        r->dependencies = frame->pipelineDependencies;
#endif
        r->evidence = std::make_shared<RoomRetrace::Evidence>();
        auto& device = *frame->device;
        constants.environmentAndBias.w = static_cast<float>(RoomRetrace::Mode());
        std::array<uint8,256> cb{};
        std::memcpy(cb.data(),&constants,sizeof(constants));
        r->constants = Upload(device,cb.data(),cb.size(),0,RHIBufferUsage::Constant,"RoomRetraceConstants");
        const uint64 bytes = RoomRetrace::CounterBytes + (owner->request ? RoomRetrace::MaskBytes : 0);
        const std::vector<uint8> zero(bytes,0);
        r->zero = Upload(device,zero.data(),bytes,0,RHIBufferUsage::CopySrc,"RoomRetraceZero");
        RHIBufferDesc desc;
        desc.size = bytes;
        desc.usage = RHIBufferUsage::UnorderedAccess | RHIBufferUsage::CopyDst | RHIBufferUsage::CopySrc;
        desc.debugName = "RoomRetraceCounters";
        r->counters = device.CreateBuffer(desc);
        desc.usage = RHIBufferUsage::CopyDst;
        desc.memoryType = RHIMemoryType::Readback;
        desc.debugName = "RoomRetraceReadback";
        r->evidence->readback = device.CreateBuffer(desc);
        if (!r->constants || !r->zero || !r->counters || !r->evidence->readback)
            return false;
        r->constantHandle = graph.ImportBuffer(r->constants,RHIResourceState::ConstantBuffer);
        r->zeroHandle = graph.ImportBuffer(r->zero,RHIResourceState::CopySource);
        r->counterHandle = graph.ImportBuffer(r->counters,RHIResourceState::Common);
        r->readbackHandle = graph.ImportBuffer(r->evidence->readback,RHIResourceState::CopyDest);
        if (!r->constantHandle.IsValid() || !r->zeroHandle.IsValid() || !r->counterHandle.IsValid() ||
            !r->readbackHandle.IsValid())
            return false;
        graph.SetExportState(r->readbackHandle,RHIResourceState::CopyDest);
        auto texture = RHITextureDesc::Texture2D(frame->width,frame->height,RHIFormat::RGBA16_FLOAT,
            RHITextureUsage::ShaderResource | RHITextureUsage::UnorderedAccess | RHITextureUsage::RenderTarget);
        texture.debugName = "RoomRetraceResolved";
        const auto target = graph.CreateTexture(texture);
        if (!target.IsValid() || (owner->request && !identity.graph->ObserveExecution(r->evidence)))
            return false;

        if (!graph.AddPass<RetraceData>("RoomRetraceClear",RenderGraphPassType::Copy,
            [r](RenderGraphBuilder& b, RetraceData& d)
            {
                d.resources = r;
                b.Read(r->zeroHandle,RHIResourceState::CopySource);
                b.Write(r->counterHandle,RHIResourceState::CopyDest);
            },
            [](const RetraceData& d, RenderGraphPassContext& c)
            {
                const auto& resources = *d.resources;
                if (!c.RetainSubmissionResource(Ref<RefCounted>(d.resources)) ||
                    c.GetBuffer(resources.zeroHandle) != resources.zero.Get() ||
                    c.GetBuffer(resources.counterHandle) != resources.counters.Get())
                {
                    c.MarkExecutionFailed("Invalid room retrace counter clear");
                    return;
                }
                c.Commands().CopyBuffer(resources.zero.Get(),resources.counters.Get(),0,0,resources.counters->GetSize());
            }))
            return false;

        if (!graph.AddPass<RetraceData>("RoomRetrace",RenderGraphPassType::RayTracing,
            [r,scene,mask,baseline,target](RenderGraphBuilder& b, RetraceData& d)
            {
                d.resources = r;
                auto& f = *r->source;
                constexpr auto rt = RHIShaderStage::AllRayTracing;
                b.Read(f.asStorage,RHIResourceState::AccelerationStructureRead,rt);
                for (auto h : {f.materialHandle,f.geometryHandle,f.exposure})
                    b.Read(h,RHIResourceState::ShaderResource,rt);
                for (auto h : f.textureHandles)
                    b.Read(h,RHIResourceState::ShaderResource,rt);
                for (const auto& table : f.meshHandles)
                    for (auto h : table)
                        b.Read(h,RHIResourceState::ShaderResource,rt);
                b.Read(r->constantHandle,RHIResourceState::ConstantBuffer,rt);
                b.ReadWrite(r->counterHandle,MakeRGAccessDesc(RHIResourceState::UnorderedAccess,rt));
                RHITextureViewDesc depth;
                depth.subresourceRange.aspect = RHITextureAspect::Depth;
                r->depth = ReadTexture(b,f.depth,depth);
                r->normal = ReadTexture(b,f.normal);
                r->mask = ReadTexture(b,mask);
                r->guide = ReadTexture(b,f.reflectionGuide);
                r->response = ReadTexture(b,f.specularResponse);
                r->environment = ReadTexture(b,f.environment,f.environmentDesc);
                r->scene = ReadTexture(b,scene);
                r->baseline = ReadTexture(b,baseline);
                RHITextureViewDesc uav;
                uav.type = RHITextureViewType::UnorderedAccess;
                uav.format = RHIFormat::RGBA16_FLOAT;
                r->output = b.Write(b.CreateTextureView(target,uav),
                    MakeRGAccessDesc(RHIResourceState::UnorderedAccess,rt));
            },ExecuteRetrace))
            return false;

        if (!graph.AddPass<RetraceData>("RoomRetraceReadback",RenderGraphPassType::Copy,
            [r](RenderGraphBuilder& b, RetraceData& d)
            {
                d.resources = r;
                b.Read(r->counterHandle,RHIResourceState::CopySource);
                b.Write(r->readbackHandle,RHIResourceState::CopyDest);
            },
            [](const RetraceData& d, RenderGraphPassContext& c)
            {
                auto& resources = *d.resources;
                auto& e = *resources.evidence;
                if (c.GetBuffer(resources.counterHandle) != resources.counters.Get() ||
                    c.GetBuffer(resources.readbackHandle) != e.readback.Get() ||
                    !c.RetainSubmissionResource(Ref<RefCounted>(d.resources)))
                {
                    c.MarkExecutionFailed("Invalid room retrace readback");
                    return;
                }
                c.Commands().CopyBuffer(resources.counters.Get(),e.readback.Get(),0,0,resources.counters->GetSize());
                e.copied = true;
            }))
            return false;
        owner->evidence = r->evidence;
        resolved = target;
        return true;
    }
}
