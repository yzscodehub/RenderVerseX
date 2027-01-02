#pragma once

#include "RayTracing/SceneGIAdaptiveHistory.h"
#include "RayTracing/SceneGICaptureRequest.h"
#include "Render/Features/RenderFeatureGraphBuilder.h"
#include "Render/Features/RenderGraphBlackboard.h"
#include "Render/Material/MaterialGPUData.h"
#include "Render/Passes/RenderPassRecordContext.h"
#include "Render/Pipelines/RayTracingPipelines.h"
#include "RenderContracts/TemporalJitter.h"

#include <array>
#include <cstddef>
#include <cstring>
#include <limits>
#include <new>
#include <optional>
#include <string>

namespace RVX::SceneGIGather
{
    inline constexpr uint64 RVX_OBSERVATION_BYTES = 232u;
    namespace Detail
    {
        constexpr uint64 RVX_DIAGNOSTIC_BYTES = 192;

        struct Parameters
        {
            Mat4 inverseViewProjection;
            Vec4 camera;
            std::array<uint32, 4> extent;
            Vec4 jitter;
            Mat4 previousViewProjection;
            std::array<uint32, 4> previousValid;
            std::array<uint32, 16> reserved{};
        };
        static_assert(offsetof(Parameters, camera) == 64 && offsetof(Parameters, extent) == 80);
        static_assert(offsetof(Parameters, jitter) == 96 && offsetof(Parameters, previousViewProjection) == 112);
        static_assert(offsetof(Parameters, previousValid) == 176 && sizeof(Parameters) == 256);

        [[nodiscard]] inline RHIBufferRef UploadParameters(IRHIDevice& device, const ViewData& view, uint32 seed,
            RenderSceneGIAdaptiveMode mode, uint64 source)
        {
            // SetTemporalJitter clears previousTemporalJitter when there is no
            // compatible presented matrix, even if an unjittered VP exists.
            const auto& current = view.currentTemporalJitter;
            const auto& previous = view.previousTemporalJitter;
            const bool valid = view.previousViewProjectionValid && !view.resetTemporalHistory &&
                IsValidRenderTemporalJitter(previous) && previous.extent == current.extent;
            const Parameters data{
                view.inverseJitteredViewProjectionMatrix, Vec4(view.cameraPosition, 0.0f),
                {view.viewportWidth, view.viewportHeight, 4u, seed},
                Vec4(current.pixelOffset, previous.pixelOffset), view.previousJitteredViewProjectionMatrix,
                {valid ? 1u : 0u, static_cast<uint32>(mode), static_cast<uint32>(source),
                 static_cast<uint32>(source >> 32u)}};
            RHIBufferDesc desc;
            desc.debugName = "SceneGIProbeParameters";
            desc.size = sizeof(data);
            desc.usage = RHIBufferUsage::Constant;
            desc.memoryType = RHIMemoryType::Upload;
            auto buffer = device.CreateBuffer(desc);
            void* destination = buffer ? buffer->Map() : nullptr;
            if (!destination) return {};
            std::memcpy(destination, &data, sizeof(data));
            if (!buffer->CommitMappedWrite()) return {};
            return buffer;
        }

        struct Pass
        {
            IRHIDevice* device = nullptr;
            RHIPipelineRef pipeline;
            RayTracingPipelineDependencies dependencies;
            RHIBufferRef constants;
            RGBufferHandle constantHandle{}, counters{}, materialTable{};
            uint64 materialBytes = 0;
            uint64 counterBytes = 0;
            uint32 groupsX = 0, groupsY = 0;
            std::array<RGTextureHandle, 6> inputs{};
            std::array<RGTextureViewHandle, 6> views{};
            RGTextureHandle output{};
            RGTextureViewHandle target{};
            std::optional<SceneGIAdaptive::Recording> adaptive;
            RGTextureViewHandle previousGuide{}, currentGuide{};

            // The planning layout uses t5 for the classification table. The
            // gathering layout uses t5 for the exact plan read by raygen.
            [[nodiscard]] uint32 TextureCount() const { return materialTable.IsValid() ? 5u : 6u; }
        };

        inline void Declare(RenderGraphBuilder& builder, Pass& data)
        {
            constexpr auto stage = RHIShaderStage::Compute;
            const auto uav = MakeRGAccessDesc(RHIResourceState::UnorderedAccess, stage);
            builder.Read(data.constantHandle, RHIResourceState::ConstantBuffer, stage);
            builder.ReadWrite(data.counters, uav);
            if (data.materialTable.IsValid())
                builder.Read(data.materialTable, RHIResourceState::ShaderResource, stage);
            for (uint32 i = 0; i < data.TextureCount(); ++i)
            {
                const auto input = data.inputs[i];
                const auto* resource = builder.GetTextureDesc(input);
                if (!resource) return;
                RHITextureViewDesc view;
                view.type = RHITextureViewType::ShaderResource;
                view.format = resource->format;
                if (i == 1) view.subresourceRange.aspect = RHITextureAspect::Depth;
                data.views[i] = builder.Read(builder.CreateTextureView(input, view),
                    MakeRGAccessDesc(RHIResourceState::ShaderResource, stage));
            }
            if (data.adaptive)
            {
                RHITextureViewDesc guide;
                guide.format = RHIFormat::RGBA32_UINT;
                guide.type = RHITextureViewType::ShaderResource;
                data.previousGuide = builder.Read(builder.CreateTextureView(data.adaptive->previous, guide),
                                                  MakeRGAccessDesc(RHIResourceState::ShaderResource, stage));
                guide.type = RHITextureViewType::UnorderedAccess;
                data.currentGuide = builder.Write(builder.CreateTextureView(data.adaptive->current, guide), uav);
            }
            const auto* output = builder.GetTextureDesc(data.output);
            if (!output) return;
            RHITextureViewDesc target;
            target.type = RHITextureViewType::UnorderedAccess;
            target.format = output->format;
            data.target = builder.Write(builder.CreateTextureView(data.output, target), uav);
        }

        inline void Execute(const Pass& data, RenderGraphPassContext& context)
        try
        {
            const auto fail = [&context](const char* message) { context.MarkExecutionFailed(message); };
            auto* counters = context.GetBuffer(data.counters);
            auto* target = context.GetTextureView(data.target);
            if (!counters || counters->GetSize() != data.counterBytes ||
                !HasFlag(counters->GetUsage(), RHIBufferUsage::UnorderedAccess) ||
                context.GetBuffer(data.constantHandle) != data.constants.Get() ||
                !target || !target->GetTexture() || context.GetTexture(data.output) != target->GetTexture())
                return fail("Scene GI probe output or frame buffers unavailable");
            if (!context.RetainSubmissionResource(Ref<RefCounted>(data.pipeline)) ||
                !data.dependencies.RetainForSubmission(context) ||
                !context.RetainSubmissionResource(Ref<RefCounted>(data.constants)) ||
                !context.RetainSubmissionResource(Ref<RefCounted>(counters)) ||
                !context.RetainSubmissionResource(Ref<RefCounted>(target)))
                return fail("Scene GI probe submission retention failed");

            RHIDescriptorSetDesc desc;
            desc.layout = data.dependencies.setLayouts[0].Get();
            desc.debugName = data.materialTable.IsValid() ? "SceneGIProbePlanBindings" : "SceneGIProbeGatherBindings";
            for (uint32 i = 0; i < data.TextureCount(); ++i)
            {
                auto* view = context.GetTextureView(data.views[i]);
                if (!view || !view->GetTexture() || view->GetTexture() == target->GetTexture() ||
                    context.GetTexture(data.inputs[i]) != view->GetTexture() ||
                    !context.RetainSubmissionResource(Ref<RefCounted>(view)))
                    return fail("Scene GI probe input view missing, aliased or unavailable for submission");
                desc.BindTexture(i, view);
            }
            if (data.materialTable.IsValid())
            {
                auto* table = context.GetBuffer(data.materialTable);
                if (!table || table == counters || table->GetSize() != data.materialBytes ||
                    table->GetStride() != sizeof(MaterialGPUConstants) ||
                    !HasFlag(table->GetUsage(), RHIBufferUsage::Structured) ||
                    !HasFlag(table->GetUsage(), RHIBufferUsage::ShaderResource) ||
                    !context.RetainSubmissionResource(Ref<RefCounted>(table)))
                    return fail("Scene GI probe material table unavailable");
                desc.BindBuffer(5, table, 0, data.materialBytes);
            }
            desc.BindBuffer(6, data.constants.Get(), 0, sizeof(Parameters))
                .BindTexture(7, target).BindBuffer(8, counters, 0, data.counterBytes);
            if (data.adaptive)
            {
                auto* previous = context.GetTextureView(data.previousGuide);
                auto* current = context.GetTextureView(data.currentGuide);
                if (!previous || !current || !data.adaptive->Matches(previous->GetTexture(), current->GetTexture()) ||
                    previous->GetTexture() != context.GetTexture(data.adaptive->previous) ||
                    current->GetTexture() != context.GetTexture(data.adaptive->current) ||
                    previous->GetTexture() == target->GetTexture() || current->GetTexture() == target->GetTexture() ||
                    !context.RetainSubmissionResource(Ref<RefCounted>(previous)) ||
                    !context.RetainSubmissionResource(Ref<RefCounted>(current)))
                    return fail("Adaptive GI requires distinct previous and current geometry guides");
                desc.BindTexture(9, previous).BindTexture(10, current);
            }
            auto set = data.device->CreateDescriptorSet(desc);
            if (!set || !set->IsReadyForBinding(desc.layout) ||
                !context.RetainSubmissionResource(Ref<RefCounted>(set)))
                return fail("Scene GI probe descriptors unavailable for submission");
            auto& commands = context.Commands();
            commands.SetPipeline(data.pipeline.Get());
            commands.SetDescriptorSet(0, set.Get());
            commands.Dispatch(data.groupsX, data.groupsY, 1);
            if (data.adaptive) data.adaptive->MarkRecorded();
        }
        catch (const std::bad_alloc&)
        {
            context.MarkExecutionFailed("Scene GI probe descriptor allocation failed");
        }

        [[nodiscard]] inline bool Record(IRHIDevice& device, IRayTracingPipelineProvider& pipelines,
            RenderFeatureGraphBuilder& graph, const RenderPassRecordContext& context, const LightingOutputs& lighting,
            RGBufferHandle counters, uint32 seed, bool planning, RGTextureHandle plan, RGTextureHandle atlas,
            RGTextureHandle& output, std::string& error, const SceneGIAdaptive::Recording* history = nullptr)
        try
        {
            output = {};
            error.clear();
            const auto fail = [&](const char* message) { error = message; return false; };
            const auto& view = context.view;
            const RenderOutputExtent extent{view.viewportWidth, view.viewportHeight};
            const auto& id = context.identity;
            const RenderGraphBlackboardProvenance expected{
                id.graphIdentity, id.graphRecordingGeneration, id.frameSequence, id.viewOrdinal, id.recordEpoch};
            if (!graph.IsValid() || !context.MatchesTargetGraph(graph.GetGraph()) || !expected.IsValid() ||
                graph.GetProvenance() != expected || lighting.provenance != expected ||
                !lighting.frameIdentity.IsValid() || !lighting.viewIdentity.IsValid() ||
                lighting.frameIdentity.frameSequence != id.frameSequence ||
                lighting.frameIdentity != context.featureFrameIdentity || lighting.viewIdentity != context.featureViewIdentity ||
                !context.sceneGISampling.gatherProbes || !context.HasValidSceneGISampling() ||
                !extent.IsValid() || extent != lighting.hdrSceneColorMetadata.extent ||
                !IsValidRenderTemporalJitter(view.currentTemporalJitter) || view.currentTemporalJitter.extent != extent)
                return fail("Scene GI probe recording requires the current jittered view and lighting inputs");

            const auto& raw = graph.GetGraph();
            const uint32 w = extent.width, h = extent.height;
            const uint64 tilesX = (uint64{w} + 7u) / 8u, tilesY = (uint64{h} + 7u) / 8u;
            const uint64 atlasHeight = h + (4u * tilesX * tilesY + w - 1u) / w;
            if (atlasHeight > (std::numeric_limits<uint32>::max)() / w)
                return fail("Scene GI probe atlas exceeds the shader address range");
            const auto texture = [&](RGTextureHandle handle, RHIFormat format, uint64 width, uint64 height)
            {
                const auto* desc = raw.GetTextureDesc(handle);
                return desc && !handle.hasSubresourceRange && desc->dimension == RHITextureDimension::Texture2D &&
                    desc->format == format && desc->width == width && desc->height == height && desc->depth == 1 &&
                    desc->arraySize == 1 && desc->mipLevels == 1 && desc->sampleCount == RHISampleCount::Count1 &&
                    HasFlag(desc->usage, RHITextureUsage::ShaderResource);
            };
            if (!texture(view.depthTarget, RHIFormat::D32_FLOAT, w, h) ||
                !texture(lighting.worldNormal, RHIFormat::RGBA8_UNORM, w, h) ||
                !texture(lighting.materialIdentity, RHIFormat::R32_UINT, w, h) ||
                !texture(lighting.diffuseResponse, RHIFormat::RGBA16_FLOAT, w, h) ||
                !texture(view.velocityTarget, RHIFormat::RG16_FLOAT, w, h))
                return fail("Scene GI probe guides or velocity missing or incompatible");
            const auto mode = context.sceneGISampling.adaptiveMode;
            const bool adaptive = mode != RenderSceneGIAdaptiveMode::Disabled;
            if ((planning && adaptive) != bool(history) ||
                (history && (!texture(history->previous, RHIFormat::RGBA32_UINT, (w+1u)/2u, (h+1u)/2u) ||
                             !texture(history->current, RHIFormat::RGBA32_UINT, (w+1u)/2u, (h+1u)/2u) ||
                             history->previous.index == history->current.index ||
                             (history->sourceFrame && history->sourceFrame != id.frameSequence - 1u))))
                return fail("Adaptive GI guide or source does not match the current plan");
            if (!planning && (!texture(plan, RHIFormat::RGBA32_UINT, tilesX, tilesY * (adaptive ? 2u : 1u)) ||
                              !texture(atlas, RHIFormat::RGBA16_FLOAT, w, atlasHeight)))
                return fail("Scene GI probe gathering requires the tile plan and native fallback atlas");
            const auto* counter = raw.GetBufferDesc(counters);
            const bool observeAdaptive = adaptive && SceneGIReplay::ColorRequest(context, w, h);
            const uint64 expectedBytes = adaptive ? SceneGIReplay::AdaptiveBytes(w, h, observeAdaptive) :
                (SceneGIReplay::GatherRequest(context, w, h) ? RVX_OBSERVATION_BYTES : RVX_DIAGNOSTIC_BYTES);
            if (!counter || counters.hasRange || counter->size != expectedBytes ||
                !HasFlag(counter->usage, RHIBufferUsage::UnorderedAccess))
                return fail("Scene GI probe diagnostics buffer missing or incompatible");
            const auto& rows = lighting.materialParameterTableMetadata;
            const auto* table = raw.GetBufferDesc(lighting.materialParameterTable);
            if (!table || lighting.materialParameterTable.hasRange || counters.index == lighting.materialParameterTable.index ||
                !rows.IsValid() || rows.sourceExtent != extent || rows.stride != sizeof(MaterialGPUConstants) ||
                table->size != uint64{rows.slotCount} * rows.stride || table->stride != rows.stride ||
                table->memoryType != RHIMemoryType::Upload ||
                !HasFlag(table->usage, RHIBufferUsage::Structured) || !HasFlag(table->usage, RHIBufferUsage::ShaderResource))
                return fail("Scene GI probe recording requires the matching deferred material table");

            Pass data;
            data.device = &device;
            if (!pipelines.IsReady() || pipelines.GetDevice() != &device)
                return fail("Scene GI probe pipeline provider is not ready on this device");
            if (history) data.adaptive = *history;
            data.pipeline = RHIPipelineRef(history ? pipelines.GetSceneGIAdaptivePlan8Pipeline() :
                (planning ? pipelines.GetSceneGIProbePlan8Pipeline() : pipelines.GetSceneGIProbeGather8Pipeline()));
            auto* layout = history ? pipelines.GetSceneGIAdaptivePlan8SetLayout() :
                (planning ? pipelines.GetSceneGIProbePlan8SetLayout() : pipelines.GetSceneGIProbeGather8SetLayout());
            data.dependencies = pipelines.GetDependencies(history ? RayTracingPipelineKind::SceneGIAdaptivePlan8 :
                (planning ? RayTracingPipelineKind::SceneGIProbePlan8 : RayTracingPipelineKind::SceneGIProbeGather8));
            if (!data.pipeline || !data.pipeline->IsCompute() || !layout || !data.dependencies.layout ||
                !data.dependencies.shaders[0] || data.dependencies.setLayouts[0].Get() != layout ||
                data.dependencies.layout->GetDescriptorSetLayouts().size() != 1 ||
                data.dependencies.layout->GetDescriptorSetLayouts().front() != layout)
                return fail("Scene GI probe compute pipeline or layout dependencies unavailable");
            data.groupsX = static_cast<uint32>(tilesX);
            data.groupsY = static_cast<uint32>(tilesY);
            data.inputs = {planning ? lighting.diffuseResponse : atlas, view.depthTarget, lighting.worldNormal,
                           lighting.materialIdentity, planning ? view.velocityTarget : lighting.diffuseResponse, plan};
            if (planning)
            {
                data.materialTable = lighting.materialParameterTable;
                data.materialBytes = table->size;
            }
            data.counters = counters;
            data.counterBytes = expectedBytes;
            data.constants = UploadParameters(device, view, seed, mode, history ? history->sourceFrame : 0u);
            data.constantHandle = graph.ImportBuffer(data.constants, RHIResourceState::ConstantBuffer);
            if (!data.constantHandle.IsValid()) return fail("Scene GI probe constant upload failed");
            auto desc = RHITextureDesc::Texture2D(planning ? data.groupsX : w, planning ? data.groupsY : h,
                planning ? RHIFormat::RGBA32_UINT : RHIFormat::RGBA16_FLOAT,
                RHITextureUsage::ShaderResource | RHITextureUsage::UnorderedAccess);
            if (history) desc.height *= 2u;
            if (!planning && (observeAdaptive || SceneGIReplay::SurfaceRequest(context, w, h)))
                desc.usage = desc.usage | RHITextureUsage::CopySrc;
            desc.debugName = planning ? "SceneGIProbePlan8" : "SceneGIProbeGather8";
            data.output = graph.CreateTexture(desc, RenderWorkClass::Lighting);
            if (!data.output.IsValid()) return fail("Scene GI probe output allocation failed");
            const char* name = planning ? "DiffuseGIProbePlan8" : "DiffuseGIProbeGather8";
            if (!graph.AddPass<Pass>(name, RenderGraphPassType::Compute,
                [data](RenderGraphBuilder& builder, Pass& pass)
                {
                    pass = data;
                    Declare(builder, pass);
                }, Execute))
                return fail("Scene GI probe graph registration failed");
            output = data.output;
            return true;
        }
        catch (const std::bad_alloc&)
        {
            error = "Scene GI probe allocation failed";
            return false;
        }
    }

    [[nodiscard]] inline bool RecordPlan(IRHIDevice& device, IRayTracingPipelineProvider& pipelines,
        RenderFeatureGraphBuilder& graph, const RenderPassRecordContext& context, const LightingOutputs& lighting,
        RGBufferHandle counters, uint32 seed, RGTextureHandle& plan, std::string& error,
        const SceneGIAdaptive::Recording* history = nullptr)
    {
        return Detail::Record(device, pipelines, graph, context, lighting, counters, seed, true, {}, {}, plan, error, history);
    }

    [[nodiscard]] inline bool RecordGather(IRHIDevice& device, IRayTracingPipelineProvider& pipelines,
        RenderFeatureGraphBuilder& graph, const RenderPassRecordContext& context, const LightingOutputs& lighting,
        RGBufferHandle counters, uint32 seed, RGTextureHandle plan, RGTextureHandle atlas,
        RGTextureHandle& output, std::string& error)
    {
        return Detail::Record(device, pipelines, graph, context, lighting, counters, seed, false, plan, atlas, output, error);
    }
}
