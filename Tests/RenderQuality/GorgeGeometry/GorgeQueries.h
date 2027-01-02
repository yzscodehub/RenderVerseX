#pragma once

#include "GorgeRocks.h"

#include "RHI/RHICommandContext.h"
#include "RHI/RHIDevice.h"
#include "RHI/RHIQuery.h"
#include "Render/Graph/RenderGraph.h"
#include "Render/Passes/DirectDrawPacketBatch.h"
#include "Render/Passes/RenderPassRecordContext.h"
#include "Render/Renderer/RenderScene.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <locale>
#include <memory>
#include <sstream>
#include <string_view>
#include <vector>

namespace RVX::GorgeLab
{
    // One GBuffer pass with depth, three shadow cascades and a possible continuation.
    // All objects in this file exist only inside the isolated test executable.
    enum class Mode : uint8 { None, Stats, Time, Pass };
    inline constexpr uint32 RVX_CAPACITY = 24;
    inline constexpr uint32 RVX_PASS_COUNT = 6;

    inline Mode GetMode()
    {
        static const Mode mode = [] {
            char text[32]{};
            size_t bytes = 0;
            Check(getenv_s(&bytes, text, sizeof(text), "RVX_N0_MODE") == 0 && bytes, "Missing N0 mode");
            const std::string_view name(text);
            if (name == "stats") return Mode::Stats;
            if (name == "time") return Mode::Time;
            if (name == "pass") return Mode::Pass;
            Check(name == "none", "Unknown N0 mode");
            return Mode::None;
        }();
        return mode;
    }

    struct Pool
    {
        RHIQueryPoolRef queries;
        RHIBufferRef readback;

        void Create(IRHIDevice& device, RHIQueryType type, uint32 count)
        {
            RHIQueryPoolDesc desc;
            desc.type = type;
            desc.count = count;
            desc.queueType = RHICommandQueueType::Graphics;
            desc.debugName = "GorgeCapture";
            queries = device.CreateQueryPool(desc);
            Check(queries && queries->GetCount() == count &&
                      ValidateRHIQueryPoolMetadata(*queries, type, desc.queueType),
                  "Unavailable Gorge query type");
            RHIBufferDesc buffer;
            buffer.size = GetRHIQueryResultSizeBytes(type) * count;
            buffer.usage = RHIBufferUsage::CopyDst;
            buffer.memoryType = RHIMemoryType::Readback;
            buffer.debugName = "GorgeReadback";
            readback = device.CreateBuffer(buffer);
            Check(readback && readback->GetSize() >= buffer.size, "Unavailable Gorge readback");
        }

        void Retain(RenderGraphPassContext& context) const
        {
            Check(context.RetainSubmissionResource(Ref<RefCounted>(queries)) &&
                      context.RetainSubmissionResource(Ref<RefCounted>(readback)),
                  "Failed to retain query resources through graph submission");
        }

        void Resolve(RHICommandContext& context, uint32 count) const
        {
            if (count)
                Check(context.TryResolveQueries(queries.Get(), 0, count, readback.Get(), 0),
                      "Gorge query resolve failed");
        }

        template <typename T>
        std::vector<T> Read(uint32 count) const
        {
            std::vector<T> values(count);
            if (count)
            {
                Check(count <= queries->GetCount() && sizeof(T) == GetRHIQueryResultSizeBytes(queries->GetType()),
                      "Invalid readback range");
                const void* data = readback->Map();
                Check(data != nullptr, "Failed to map Gorge readback");
                std::memcpy(values.data(), data, count * sizeof(T));
                readback->Unmap();
            }
            return values;
        }
    };

    struct Draw
    {
        Rock rock;
        uint64 geometry, material, object;
        RenderResourceHandle meshHandle, materialHandle;
        uint32 submesh, source, ordinal;
        RenderDrawArguments args;
        uint32 query = RVX_CAPACITY;
        Mat4 world{};
        bool reverse = false;
    };

    struct Pass
    {
        Pool primary;
        Pool samples;
        std::vector<Draw> draws;
        RenderPassRecordIdentity identity{};
        RHICommandContext* commands = nullptr;
        std::atomic<bool> claimed{false};
        uint32 count = 0;
        bool resolved = false;

        void Create(IRHIDevice& device)
        {
            draws.reserve(512);
            if (GetMode() == Mode::Stats)
            {
                primary.Create(device, RHIQueryType::PipelineStatistics, RVX_CAPACITY);
                samples.Create(device, RHIQueryType::Occlusion, RVX_CAPACITY);
            }
            else
            {
                primary.Create(device, RHIQueryType::Timestamp, 2 * (RVX_CAPACITY + 1));
                Check(primary.queries->GetTimestampFrequency() == device.GetCapabilities().timestampFrequency &&
                          primary.queries->GetTimestampFrequency() != 0, "Invalid Graphics timer");
            }
        }

        void Stamp(uint32 index) const
        {
            Check(commands->TryWriteTimestamp(primary.queries.Get(), index), "Gorge timestamp failed");
        }

        void Begin(RenderGraphPassContext& context, const RenderPassRecordIdentity& record)
        {
            Check(!claimed.exchange(true) && record.IsValid() &&
                      context.Commands().GetQueueType() == RHICommandQueueType::Graphics,
                  "Gorge pass repeated or recorded on a different queue");
            identity = record;
            commands = &context.Commands();
            primary.Retain(context);
            if (GetMode() == Mode::Stats)
                samples.Retain(context);
            else
                Stamp(0);
        }

        void BeginDraw(RHICommandContext& ctx, const DirectDrawPacket& packet, const RenderScene& scene,
                       uint32 submittedCount, uint32 submittedFirst = RVX_INVALID_INDEX)
        {
            const auto& p = packet.packet;
            const Rock rock = sources.Find(packet.geometryAssetId.value, p.objectId);
            Check(commands == &ctx && !resolved && p.arguments.instanceCount == 1,
                  "Unexpected command list or grouped Gorge draw");
            Draw& draw = draws.emplace_back(Draw{
                rock, packet.geometryAssetId.value, packet.materialAssetId.value, p.objectId,
                p.geometryKey.mesh, p.materialKey.material, p.submeshIndex,
                packet.sourcePacketIndex, packet.sourceOrdinal, p.arguments});
            Check(submittedCount == p.arguments.indexCount ||
                      (rock.index == 211 && submittedCount && submittedCount % 3 == 0 &&
                       submittedCount < p.arguments.indexCount),
                  "Unexpected submitted index range");
            draw.args.indexCount = submittedCount;
            if (submittedFirst != RVX_INVALID_INDEX)
                draw.args.firstIndex = submittedFirst;
            if (!rock.index)
                return;
            Check(p.primitiveData < scene.GetObjectCount(), "Invalid rock primitive index");
            const auto& object = scene.GetObject(p.primitiveData);
            Check(object.entityId == p.objectId && object.mesh == draw.meshHandle &&
                      p.submeshIndex == 0 && p.arguments.indexCount == (rock.index == 211 ? 460416U : 60522U),
                  "Rock mesh or submesh changed");
            draw.reverse = p.pipelineKey.reverseWinding;
            draw.world = object.worldMatrix;
            if (GetMode() == Mode::Pass)
                return;
            Check(count < RVX_CAPACITY, "Too many Gorge draw samples");
            draw.query = count++;
            if (GetMode() == Mode::Stats)
            {
                ctx.BeginQuery(primary.queries.Get(), draw.query);
                ctx.BeginQuery(samples.queries.Get(), draw.query);
            }
            else
                Stamp(1 + 2 * draw.query);
        }

        void EndDraw(RHICommandContext& ctx, bool recorded)
        {
            const uint32 slot = draws.back().query;
            if (slot != RVX_CAPACITY)
            {
                if (GetMode() == Mode::Stats)
                {
                    ctx.EndQuery(samples.queries.Get(), slot);
                    ctx.EndQuery(primary.queries.Get(), slot);
                }
                else
                    Stamp(2 + 2 * slot);
            }
            Check(recorded && commands == &ctx, "Incomplete Direct recording");
        }

        void Resolve(RHICommandContext& ctx)
        {
            Check(&ctx == commands && !resolved, "Gorge pass context changed");
            if (GetMode() == Mode::Stats)
            {
                primary.Resolve(ctx, count);
                samples.Resolve(ctx, count);
            }
            else
            {
                Stamp(1 + 2 * count);
                primary.Resolve(ctx, 2 + 2 * count);
            }
            commands = nullptr;
            resolved = true;
        }

        void Write(std::ostream& out, const std::string& prefix, uint32 layer) const
        {
            Check(claimed.load() && resolved && !commands && !draws.empty(), "Missing Gorge pass");
            const bool stats = GetMode() == Mode::Stats;
            const auto counters = primary.Read<RHIPipelineStatistics>(stats ? count : 0);
            const auto coverage = samples.Read<uint64>(stats ? count : 0);
            const auto ticks = primary.Read<uint64>(stats ? 0 : 2 * count + 2);
            const uint64 frequency = stats ? 0 : primary.queries->GetTimestampFrequency();
            const auto elapsed = [&](uint32 a, uint32 b) {
                return CalculateRHITimestampElapsedDelta(ticks[a], ticks[b], primary.queries->GetTimestampValidBits());
            };
            const uint64 passTicks = stats ? 0 : elapsed(0, 2 * count + 1);
            Check(stats || passTicks != 0, "Empty Gorge Graphics pass interval");
            uint32 number = 0;
            for (const Draw& d : draws)
            {
                out << prefix << ',' << identity.graphIdentity << ',' << identity.graphRecordingGeneration
                    << ',' << identity.recordEpoch << ',' << identity.viewOrdinal << ',' << layer
                    << ',' << number++ << ',' << draws.size() << ',' << d.geometry << ',' << d.material
                    << ',' << d.object << ',' << d.meshHandle.slot << ',' << d.meshHandle.generation
                    << ',' << d.materialHandle.slot << ',' << d.materialHandle.generation << ',' << d.submesh
                    << ',' << d.source << ',' << d.ordinal << ',' << d.args.indexCount << ',' << d.args.instanceCount
                    << ',' << d.args.firstIndex << ',' << d.args.vertexOffset << ',' << d.args.firstInstance
                    << ',' << d.rock.index << ',' << d.rock.node << ',' << frequency << ',' << passTicks;
                if (d.query == RVX_CAPACITY)
                    out << ",,,,,,,,,,,";
                else if (stats)
                {
                    const auto& c = counters[d.query];
                    Check(c.inputAssemblerVertices == d.args.indexCount &&
                              c.inputAssemblerPrimitives == d.args.indexCount / 3 && c.vertexShaderInvocations != 0,
                          "Gorge pipeline statistics do not match the indexed Direct draw");
                    out << ',' << d.query << ',' << c.inputAssemblerVertices << ',' << c.inputAssemblerPrimitives
                        << ',' << c.vertexShaderInvocations << ',' << c.clippingInvocations << ',' << c.clippingPrimitives
                        << ',' << c.pixelShaderInvocations << ',' << coverage[d.query] << ",,,";
                }
                else
                {
                    const uint32 start = 1 + 2 * d.query;
                    const uint64 delta = elapsed(start, start + 1);
                    Check(delta <= passTicks && elapsed(0, start) <= passTicks &&
                              elapsed(0, start + 1) <= passTicks, "Unordered Gorge timestamps");
                    out << ',' << d.query << ",,,,,,,," << ticks[start] << ',' << ticks[start + 1] << ',' << delta;
                }
                if (d.rock.index)
                {
                    out << ',' << d.reverse;
                    for (int row = 0; row < 4; ++row)
                        for (int column = 0; column < 4; ++column)
                            out << ',' << d.world[column][row];
                }
                else
                    out << ",,,,,,,,,,,,,,,,,";
                out << '\n';
            }
        }
    };

    struct Frame;
    inline bool failed = false;
    inline std::atomic<Frame*> current{nullptr};

    // Construct on the Render owner before graph recording. Consumers run only
    // within this frame's joined graph execution. On failure the graph still
    // owns its own reference to every pool and readback used for a command.
    struct Frame
    {
        std::array<Pass, RVX_PASS_COUNT> passes;
        uint64 sequence;
        uint64 request;

        Frame(IRHIDevice& device, uint64 frame, uint64 capture)
            : sequence(frame), request(capture)
        {
            Check(adopted.load() && request && sequence && device.GetBackendType() == RHIBackendType::DX12,
                  "Gorge capture requires one Ready DX12 frame");
            for (uint32 i = 1; i < RVX_PASS_COUNT; ++i)
                passes[i].Create(device);
            Frame* empty = nullptr;
            Check(current.compare_exchange_strong(empty, this), "Overlapping Gorge frame recording");
        }

        bool accepted = false;
        ~Frame()
        {
            current.store(nullptr);
            // A failed graph may be retried by the product. Never collect that retry.
            failed = !accepted;
        }
        Frame(const Frame&) = delete;
        Frame& operator=(const Frame&) = delete;

        template <typename Phases>
        void Complete(uint64 completion, const Phases& cpu)
        {
            Check(current.load() == this && completion, "Missing graphics completion");
            char file[4096]{};
            size_t bytes = 0;
            Check(getenv_s(&bytes, file, sizeof(file), "RVX_N0_OUTPUT") == 0 && bytes && *file, "Missing Gorge output");
            std::ofstream out;
            out.exceptions(std::ios::failbit | std::ios::badbit);
            out.imbue(std::locale::classic());
            out.open(file, std::ios::binary | std::ios::app);
            // MSVC opens app streams with the initial put position at zero.
            out.seekp(0, std::ios::end);
            if (out.tellp() == 0)
            {
                out << "sequence,request,completion,visibilityNs,prepareNs,graphBuildNs,graphCompileNs,recordNs,"
                       "submitNs,presentNs,graph,generation,epoch,view,layer,draw,drawCount,geometryAsset,"
                       "materialAsset,object,meshSlot,meshGeneration,materialSlot,materialGeneration,submesh,"
                       "source,ordinal,indexCount,instances,firstIndex,vertexOffset,firstInstance,mesh,node,"
                       "frequency,passTicks,query,iaVertices,iaPrimitives,vs,clipIn,clipOut,ps,samples,"
                       "start,end,drawTicks,reverse";
                for (uint32 i = 0; i < 16; ++i)
                    out << ",m" << i;
                out << '\n';
            }
            std::ostringstream prefix;
            prefix.imbue(std::locale::classic());
            prefix << sequence << ',' << request << ',' << completion << ',' << cpu.visibilityAndDrawPlanning
                   << ',' << cpu.renderPrepare << ',' << cpu.graphBuild << ',' << cpu.graphCompile
                   << ',' << cpu.graphRealizeRecord << ',' << cpu.frameEndSubmit << ',' << cpu.present;
            out << std::setprecision(9);
            Check(!passes[0].claimed, "Unexpected separate depth prepass on Deferred");
            for (uint32 layer = 1; layer < RVX_PASS_COUNT; ++layer)
            {
                const auto& pass = passes[layer];
                if (layer == 5 && pass.draws.empty())
                {
                    Check(!pass.claimed || pass.resolved, "Unresolved ForwardSpecial pass");
                    continue;
                }
                pass.Write(out, prefix.str(), layer);
            }
            out.close();
            accepted = true;
        }
    };

    // The two Direct loops are called synchronously inside their graph
    // callbacks. Each recording thread uses its own in-pass cursor.
    inline thread_local Pass* active = nullptr;

    struct Recording
    {
        Recording(RenderGraphPassContext& context, const RenderPassRecordIdentity& identity, uint32 layer)
        {
            Check(!active, "Nested Gorge pass recording");
            if (Frame* frame = current.load())
            {
                Check(layer != 0, "Unexpected separate depth prepass on Deferred");
                Check(layer < RVX_PASS_COUNT, "Unsupported Gorge surface route or cascade");
                Check(frame->sequence == identity.frameSequence, "Render graph and capture sequences differ");
                auto& pass = frame->passes[layer];
                pass.Begin(context, identity);
                active = &pass;
            }
        }
        ~Recording() { active = nullptr; }
        Recording(const Recording&) = delete;
        Recording& operator=(const Recording&) = delete;
    };
}
