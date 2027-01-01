// Included inside namespace RVX, after the private GI upload helper.
namespace GorgePack
{
    struct Copy
    {
        RHIBufferRef source;
        RGBufferHandle handle{};
        uint64 offset = 0;
        uint64 bytes = 0;
    };

    struct Batch final : RefCounted
    {
        std::array<std::vector<Copy>,4> copies;
        std::array<RHIBufferRef,4> targets;
        RHIBufferRef metadata;
        RGBufferHandle inputMetadata{},outputMetadata{};
        std::array<RGBufferHandle,4> targetHandles{}, readHandles{};
        std::shared_ptr<Readback> proof;
    };

    struct Pass { Ref<Batch> data; };

    inline bool Assemble(RenderFeatureGraphBuilder& graph, const RenderPassRecordContext& context,
                         const Ref<DiffuseGIFrame>& frame, const Plan& plan, RenderResourceRegistry& registry,
                         const RayTracingSceneManager& manager)
    {
        auto batch = MakeRef<Batch>();
        auto& device = *frame->device;
        const auto& retained = frame->packUse.hit;
        const auto restored = MakeRHIBufferAccessSnapshot(RHIResourceState::ShaderResource,
            RHIShaderStage::AllRayTracing,GPUQueueDomain::Graphics,RHIContentValidity::Valid);
        if (current)
        {
            if (current->frame!=frame->sequence || current->readback || !context.identity.Matches(graph.GetGraph()))
                return false;
            batch->proof = std::make_shared<Readback>();
            if (!context.identity.graph->ObserveExecution(batch->proof))
                return false;
            current->readback = batch->proof;
            frame->packProof = batch->proof;
            batch->proof->expected=plan.geometry;
            batch->metadata=frame->geometry;
            batch->inputMetadata=frame->geometryHandle;
            RHIBufferDesc readback;
            readback.memoryType=RHIMemoryType::Readback;
            readback.usage=RHIBufferUsage::CopyDst;
            readback.size=plan.geometry.size()*sizeof(plan.geometry[0]);
            readback.debugName="GorgeMaterialAddresses";
            batch->proof->metadata=device.CreateBuffer(readback);
            if (!batch->proof->metadata || frame->geometry->GetSize()!=readback.size) return false;
            batch->outputMetadata=graph.ImportBuffer(batch->proof->metadata,RHIResourceState::CopyDest);
            if (!batch->outputMetadata.IsValid()) return false;
            graph.SetExportState(batch->outputMetadata,RHIResourceState::CopyDest);
            for (size_t i=0; i<plan.geometry.size(); ++i)
            {
                const auto& source=manager.GetGeometryRecords()[i];
                const auto& record=manager.GetPreparedTLASStructuralSignature().records[i];
                batch->proof->originals.push_back({record.entityId,source.indexBufferTableIndex,source.flags});
            }
        }
        for (size_t t=0; t<4; ++t)
        {
            if (plan.parts[t].empty() || !plan.bytes[t] || plan.bytes[t]>(64ull<<20))
                return false;
            uint64 cursor = 0;
            for (const auto& piece : plan.parts[t])
            {
                if (piece.offset!=cursor || !piece.size || piece.size>plan.bytes[t]-cursor ||
                    ((piece.size|piece.offset)&3u)!=0)
                    return false;
                cursor += piece.size;
                if (batch->proof)
                    batch->proof->ranges[t].push_back({piece.offset,piece.size,!piece.source});
                if (retained) continue;
                Copy copy;
                copy.bytes = piece.size;
                copy.offset = piece.offset;
                if (piece.source)
                {
                    RHIBufferAccessSnapshot access;
                    if (piece.source->GetSize()!=piece.size || !HasFlag(piece.source->GetUsage(),RHIBufferUsage::CopySrc) ||
                        !registry.ResolveMeshBufferAccess(piece.source,access))
                        return false;
                    copy.source = RHIBufferRef(piece.source);
                    copy.handle = graph.ImportBuffer(copy.source,access);
                    if (!copy.handle.IsValid()) return false;
                    graph.SetExportAccess(copy.handle,access.uniformAccess);
                }
                else
                {
                    if (t!=3) return false;
                    const std::vector<uint8> zeros(piece.size,0);
                    copy.source = Upload(device,zeros.data(),piece.size,0,RHIBufferUsage::CopySrc,"EmptyTangentBytes");
                    if (!copy.source) return false;
                    copy.handle = graph.ImportBuffer(copy.source,RHIResourceState::CopySource);
                    if (!copy.handle.IsValid()) return false;
                }
                batch->copies[t].push_back(std::move(copy));
            }
            if (cursor!=plan.bytes[t]) return false;
            RHIBufferDesc desc;
            desc.size = plan.bytes[t];
            desc.usage = RHIBufferUsage::CopyDst|RHIBufferUsage::CopySrc|RHIBufferUsage::ShaderResource;
            desc.memoryType = RHIMemoryType::Default;
            desc.debugName = "GorgeGIStream";
            batch->targets[t] = retained ? retained->targets[t] : device.CreateBuffer(desc);
            if (!batch->targets[t]) return false;
            batch->targetHandles[t] = retained ? graph.ImportBuffer(batch->targets[t],restored) :
                                                graph.ImportBuffer(batch->targets[t],RHIResourceState::Common);
            if (!batch->targetHandles[t].IsValid()) return false;
            if (frame->packUse.mode>0)
                graph.SetExportAccess(batch->targetHandles[t],restored.uniformAccess);
            if (frame->packUse.pending) frame->packUse.pending->targets[t]=batch->targets[t];
            frame->meshBuffers[t].push_back(batch->targets[t]);
            frame->meshHandles[t].push_back(batch->targetHandles[t]);
            if (batch->proof)
            {
                desc.usage = RHIBufferUsage::CopyDst;
                desc.memoryType = RHIMemoryType::Readback;
                desc.debugName = "GorgeGIReadback";
                batch->proof->output[t] = device.CreateBuffer(desc);
                if (!batch->proof->output[t]) return false;
                batch->readHandles[t] = graph.ImportBuffer(batch->proof->output[t],RHIResourceState::CopyDest);
                if (!batch->readHandles[t].IsValid()) return false;
                graph.SetExportState(batch->readHandles[t],RHIResourceState::CopyDest);
            }
        }
        if (retained && batch->proof) batch->proof->assembled=true;
        if (!retained && !graph.AddPass<Pass>("GorgePackStreams",RenderGraphPassType::Copy,
            [batch](RenderGraphBuilder& b, Pass& d)
            {
                d.data=batch;
                for (size_t t=0; t<4; ++t)
                {
                    for (const auto& part : batch->copies[t])
                        b.Read(part.handle,RHIResourceState::CopySource);
                    b.Write(batch->targetHandles[t],RHIResourceState::CopyDest);
                }
            },
            [](const Pass& d,RenderGraphPassContext& c)
            {
                const auto& work=*d.data;
                if (!c.RetainSubmissionResource(Ref<RefCounted>(d.data)))
                { c.MarkExecutionFailed("Unretained Gorge pack"); return; }
                for (size_t t=0; t<4; ++t)
                {
                    auto* destination=c.GetBuffer(work.targetHandles[t]);
                    if (!destination || destination!=work.targets[t].Get())
                    { c.MarkExecutionFailed("Missing Gorge pack output"); return; }
                    for (const auto& part : work.copies[t])
                    {
                        auto* source=c.GetBuffer(part.handle);
                        if (!source || source!=part.source.Get() || source==destination)
                        { c.MarkExecutionFailed("Missing Gorge pack input"); return; }
                        c.Commands().CopyBuffer(source,destination,0,part.offset,part.bytes);
                    }
                }
                if (work.proof) work.proof->assembled=true;
            })) return false;

        // A sibling consumer of the exact four buffers used by ray generation.
        // On normal frames no host readback or hashing is performed.
        if (!batch->proof) return true;
        return graph.AddPass<Pass>("GorgePackReadback",RenderGraphPassType::Copy,
            [batch](RenderGraphBuilder& b,Pass& d)
            {
                d.data=batch;
                b.Read(batch->inputMetadata,RHIResourceState::CopySource);
                b.Write(batch->outputMetadata,RHIResourceState::CopyDest);
                for (size_t t=0; t<4; ++t)
                {
                    b.Read(batch->targetHandles[t],RHIResourceState::CopySource);
                    b.Write(batch->readHandles[t],RHIResourceState::CopyDest);
                }
            },
            [](const Pass& d,RenderGraphPassContext& c)
            {
                const auto& work=*d.data;
                if (!c.RetainSubmissionResource(Ref<RefCounted>(d.data)))
                { c.MarkExecutionFailed("Unretained Gorge proof"); return; }
                if (c.GetBuffer(work.inputMetadata)!=work.metadata.Get() ||
                    c.GetBuffer(work.outputMetadata)!=work.proof->metadata.Get())
                { c.MarkExecutionFailed("Unbound Gorge metadata"); return; }
                c.Commands().CopyBuffer(work.metadata.Get(),work.proof->metadata.Get(),0,0,work.metadata->GetSize());
                for (size_t t=0; t<4; ++t)
                {
                    auto* src=c.GetBuffer(work.targetHandles[t]);
                    auto* dst=c.GetBuffer(work.readHandles[t]);
                    if (!src || !dst || src!=work.targets[t].Get() || dst!=work.proof->output[t].Get() ||
                        src->GetSize()!=dst->GetSize())
                    { c.MarkExecutionFailed("Unbound Gorge proof"); return; }
                    c.Commands().CopyBuffer(src,dst,0,0,src->GetSize());
                }
                work.proof->copied=true;
            });
    }
}
