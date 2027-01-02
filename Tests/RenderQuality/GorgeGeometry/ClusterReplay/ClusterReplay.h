#pragma once

#include "ClusterUpload.h"
#include "GorgeRocks.h"
#include "Render/Graph/RenderGraph.h"
#include "Render/Passes/RenderPassRecordContext.h"
#include "Render/Renderer/RenderScene.h"
#include "RenderContracts/TemporalJitter.h"

#include <cstdio>
#include <locale>
#include <string_view>

namespace RVX::GorgeLab::Cluster
{
    using IndexDetail::Box;
    using IndexDetail::evidence;
    using IndexDetail::Require;

    enum class Decision : uint8
    {
        Source = 0,
        Selected = 1,
        Control = 2,
        TransformFallback = 3,
        ProjectionFallback = 4,
        FullRange = 5
    };

    inline std::string_view Name(Decision status)
    {
        switch (status)
        {
        case Decision::Source: return "source";
        case Decision::Selected: return "selected";
        case Decision::Control: return "control";
        case Decision::TransformFallback: return "transform-fallback";
        case Decision::ProjectionFallback: return "projection-fallback";
        case Decision::FullRange: return "full-range";
        }
        return "invalid";
    }

    inline bool Replay()
    {
        static const bool replay = []()
        {
            char name[24]{};
            size_t length = 0;
            Require(getenv_s(&length, name, sizeof(name), "RVX_GORGE_CLUSTER_MODE") == 0 &&
                    (std::string_view(name) == "source" || std::string_view(name) == "replay"),
                    "Expected RVX_GORGE_CLUSTER_MODE=source or replay");
            return std::string_view(name) == "replay";
        }();
        return replay;
    }

    struct Draw
    {
        uint32 node = 0;
        uint32 mesh = 0;
        uint32 materialSlot = 0;
        uint32 meshSlot = 0;
        uint32 meshGeneration = 0;
        uint32 inputCount = 0;
        uint32 submittedCount = 0;
        uint32 firstIndex = 0;
        uint64 original = 0;
        uint64 bound = 0;
        Decision decision = Decision::Source;
        bool proofReused = false;
    };

    struct Frame
    {
        uint64 sequence = 0;
        uint64 completion = 0;
        uint32 count = 0;
        bool qualified = false;
        std::array<Draw, 24> draws{};
    };

    inline std::atomic<Frame*> active{nullptr};
    inline std::array<Frame, 8192> history{};
    inline size_t written = 0;

    class FrameGuard
    {
    public:
        explicit FrameGuard(uint64 frameSequence)
        {
            if (!adopted.load())
                return;
            Require(written < history.size() && !active.load() && frameSequence,
                    "Overlapping Gorge frames or replay exceeds capacity");
            static_cast<void>(Replay());
            m_frame = &history[written];
            *m_frame = {};
            m_frame->sequence = frameSequence;
            active.store(m_frame);
        }

        FrameGuard(const FrameGuard&) = delete;
        FrameGuard& operator=(const FrameGuard&) = delete;
        ~FrameGuard()
        {
            if (m_frame)
                active.store(nullptr);
        }

        void Presented(GPUCompletionPoint completion, bool qualified)
        {
            if (!m_frame)
                return;
            m_frame->completion = completion.value;
            m_frame->qualified = qualified && completion.domain == GPUQueueDomain::Graphics && completion.value;
            ++written;
        }

    private:
        Frame* m_frame = nullptr;
    };

    struct Raster
    {
        const ViewData& view;
        RHIBuffer* candidate = nullptr;
    };

    inline thread_local const Raster* current = nullptr;

    class RasterScope
    {
    public:
        RasterScope(const ViewData& view, RHIBuffer* candidate, bool enabled)
            : m_previous(current), m_raster{view, candidate}
        {
            if (enabled)
                current = &m_raster;
        }
        RasterScope(const RasterScope&) = delete;
        RasterScope& operator=(const RasterScope&) = delete;
        ~RasterScope() { current = m_previous; }

    private:
        const Raster* m_previous;
        Raster m_raster;
    };

    inline RGBufferHandle Import(RenderGraph& graph, bool eligible)
    {
        const auto* uploadError = IndexDetail::error.load();
        Require(!eligible || uploadError == nullptr,
                uploadError ? uploadError : "Unexpected Gorge upload rejection");
        if (!eligible || !adopted.load() || !IndexDetail::published.load(std::memory_order_acquire))
            return {};
        return graph.ImportBuffer(evidence.selected, RHIResourceState::Common);
    }

    inline RGBufferHandle Declare(RenderGraphBuilder& builder, RGBufferHandle buffer)
    {
        if (!buffer.IsValid())
            return {};
        auto read = builder.Read(buffer, RHIResourceState::IndexBuffer);
        Require(read.IsValid(), "Could not import the immutable Gorge index range");
        builder.SetExportState(read, RHIResourceState::Common);
        return read;
    }

    inline bool SameTransform(const Mat4& world, const std::array<float, 12>& frozen)
    {
        for (size_t row = 0; row < 4; ++row)
        {
            for (size_t column = 0; column < 4; ++column)
            {
                const float expected = row < 3 ? frozen[4 * row + column] : (column == 3 ? 1.f : 0.f);
                const float actual = world[column][row];
                if (!std::isfinite(actual) || std::abs(actual - expected) > 1.e-6f * std::max(1.f, std::abs(expected)))
                    return false;
            }
        }
        return world[0][3] == 0.f && world[1][3] == 0.f && world[2][3] == 0.f && world[3][3] == 1.f;
    }

    struct ClipPlanes
    {
        struct Plane
        {
            std::array<double, 4> coefficient{};
            std::array<double, 4> scale{};
        };

        std::array<Plane, 6> planes{};
        bool finite = true;

        ClipPlanes(const Mat4& raster, const Mat4& world)
        {
            // Combine the actual jittered raster projection and actual world
            // transform in double. Track absolute product sums to pad for both
            // float32 matrix products used by DefaultLit VS.
            std::array<std::array<double, 4>, 4> matrix{};
            std::array<std::array<double, 4>, 4> magnitude{};
            for (size_t row = 0; row < 4; ++row)
            for (size_t column = 0; column < 4; ++column)
            for (size_t term = 0; term < 4; ++term)
            {
                const auto product = static_cast<double>(raster[term][row]) * world[column][term];
                matrix[row][column] += product;
                magnitude[row][column] += std::abs(product);
                finite &= std::isfinite(product);
            }

            constexpr std::array<std::array<int, 3>, 6> combinations{{
                {3, 0, 1}, {3, 0, -1}, {3, 1, 1}, {3, 1, -1}, {2, 2, 0}, {3, 2, -1}}};
            for (size_t p = 0; p < planes.size(); ++p)
            {
                const auto [a, b, sign] = combinations[p];
                for (size_t axis = 0; axis < 4; ++axis)
                {
                    planes[p].coefficient[axis] = matrix[a][axis] + sign * matrix[b][axis];
                    planes[p].scale[axis] = magnitude[a][axis] + std::abs(sign) * magnitude[b][axis];
                }
            }
        }

        bool Excludes(const Box& box) const
        {
            if (!finite)
                return false;
            for (const auto& plane : planes)
            {
                double farthest = plane.coefficient[3];
                double sum = plane.scale[3];
                for (size_t axis = 0; axis < 3; ++axis)
                {
                    const double c = plane.coefficient[axis];
                    farthest += c * (c >= 0.0 ? box.high[axis] : box.low[axis]);
                    sum += plane.scale[axis] * std::max(std::abs(box.low[axis]), std::abs(box.high[axis]));
                }
                const double margin = 1.e-5 + 64.0 * std::numeric_limits<float>::epsilon() * sum;
                if (farthest < -margin)
                    return true;
            }
            return false;
        }
    };

    struct Choice
    {
        RHIBuffer* buffer = nullptr;
        Draw draw{};
    };

    // Every draw still verifies source generation, ownership and world
    // transform. Cache a *positive* proof per admitted node and jitter phase
    // only while both exact matrices and both buffer identities match.
    struct VisibilityProof
    {
        Mat4 world{1.0f};
        Mat4 projection{1.0f};
        uint64 sourceBuffer = 0;
        uint64 compactBuffer = 0;
        uint64 revision = 0;
        RenderResourceHandle mesh{};
        uint32 node = 0;
    };

    inline bool ConfirmExclusions(const IndexDetail::Cut& cut, const ViewData& view,
                                  const Mat4& world, Draw& draw)
    {
        const bool jittered = IsValidRenderTemporalJitter(view.currentTemporalJitter);
        const auto& raster = jittered ? view.jitteredViewProjectionMatrix : view.viewProjectionMatrix;
        constexpr size_t phases = RVX_RENDER_TEMPORAL_JITTER_PHASE_COUNT + 1u;
        static thread_local std::array<VisibilityProof, phases*IndexDetail::NodeCount> cache{};
        const size_t slot = jittered ? view.currentTemporalJitter.phaseIndex : phases - 1;
        const size_t node = static_cast<size_t>(&cut - evidence.cuts.data());
        auto& entry = cache[node * phases + slot];
        const auto compact = evidence.selected->GetResourceInstanceId().value;
        if (entry.node == draw.node && entry.sourceBuffer == draw.original &&
            entry.compactBuffer == compact && entry.revision == evidence.revision &&
            entry.mesh == evidence.mesh && entry.world == world && entry.projection == raster)
        {
            draw.proofReused = true;
            return true;
        }
        const ClipPlanes proof(raster, world);
        if (!std::all_of(cut.omitted.begin(), cut.omitted.end(), [&](const Box& box) { return proof.Excludes(box); }))
            return false;
        entry = {world, raster, draw.original, compact, evidence.revision, evidence.mesh, draw.node};
        return true;
    }

    template<typename Packet>
    Choice Select(const Packet& item, RHIBuffer* original, const RenderScene& scene,
                  uint64 frameSequence, bool instanced, bool skinned)
    {
        const auto& packet = item.packet;
        const auto& args = packet.arguments;
        Choice choice;
        choice.buffer = original;
        choice.draw.inputCount = choice.draw.submittedCount = args.indexCount;
        choice.draw.firstIndex = args.firstIndex;
        Frame* const frame = active.load();
        const uint64 asset = item.geometryAssetId.value;
        if (!current || !frame || (asset != sources.wallAsset && asset != sources.controlAsset))
            return choice;

        const auto rock = sources.Find(asset, packet.objectId);
        auto& draw = choice.draw;
        draw.node = static_cast<uint32>(rock.node);
        draw.mesh = rock.index;
        draw.materialSlot = packet.materialKey.material.slot;
        draw.meshSlot = packet.geometryKey.mesh.slot;
        draw.meshGeneration = packet.geometryKey.mesh.generation;
        const auto* object = scene.FindObject(packet.objectId);
        Require(frame->sequence == frameSequence && rock.node >= 66 && rock.node <= 89 &&
                object && !instanced && !skinned && !object->HasSkinningData() && original &&
                !packet.pipelineKey.requiresUV1 &&
                packet.geometryKey.mesh == object->mesh && packet.submeshIndex == 0 &&
                packet.geometryKey.submeshIndex == 0 &&
                packet.geometryKey.indexType == MeshUploadIndexType::UInt32 &&
                packet.materialKey.material.IsValid() && packet.materialKey.materialMode == RenderMaterialMode::Opaque &&
                args.instanceCount == 1 && args.firstIndex == 0 && args.vertexOffset == 0 &&
                args.firstInstance == 0 && args.indexCount == (rock.index == 211 ? IndexDetail::IndexCount : 60522u),
                "Gorge target no longer has its validated Direct opaque shape");
        draw.original = draw.bound = original->GetResourceInstanceId().value;
        Require(draw.original != 0, "Missing original Gorge IB identity");
        if (rock.index == 212)
        {
            draw.decision = Decision::Control;
            return choice;
        }

        Require(IndexDetail::published.load(std::memory_order_acquire) && !IndexDetail::error.load() &&
                current->candidate != nullptr && current->candidate == evidence.selected.Get() &&
                original == evidence.original.Get() && packet.geometryKey.mesh == evidence.mesh &&
                object->meshContentRevision == evidence.revision,
                "Gorge draw does not use the committed original geometry and replay graph resource");
        const auto cut = std::find_if(evidence.cuts.begin(), evidence.cuts.end(),
                                      [&](const auto& entry) { return entry.node == draw.node; });
        Require(cut != evidence.cuts.end(), "Gorge draw has no admitted per-node range");
        if (!Replay())
            return choice;
        if (cut->omitted.empty())
        {
            draw.decision = Decision::FullRange;
            return choice;
        }
        if (!SameTransform(object->worldMatrix, cut->transform))
        {
            draw.decision = Decision::TransformFallback;
            return choice;
        }
        if (!ConfirmExclusions(*cut, current->view, object->worldMatrix, draw))
        {
            draw.decision = Decision::ProjectionFallback;
            return choice;
        }
        Require(uint64(cut->first + cut->count) * sizeof(uint32) <= current->candidate->GetSize() &&
                cut->count > 0 && cut->count < args.indexCount,
                "Gorge compacted draw range exceeds its bound IB");
        choice.buffer = current->candidate;
        draw.submittedCount = cut->count;
        draw.firstIndex = cut->first;
        draw.bound = choice.buffer->GetResourceInstanceId().value;
        draw.decision = Decision::Selected;
        Require(draw.bound != 0 && draw.bound != draw.original, "No distinct compacted Gorge IB identity");
        return choice;
    }

    inline void Recorded(const Choice& choice, uint32 count, uint32 firstIndex)
    {
        if (!choice.draw.node)
            return;
        Frame* const frame = active.load();
        Require(frame != nullptr && frame->count < frame->draws.size() &&
                count == choice.draw.submittedCount && firstIndex == choice.draw.firstIndex &&
                std::none_of(frame->draws.begin(), frame->draws.begin() + frame->count,
                             [&](const Draw& prior) { return prior.node == choice.draw.node; }),
                "Duplicate Gorge node or changed submitted index range");
        frame->draws[frame->count++] = choice.draw;
    }

    inline void Flush(bool healthy)
    {
        if (!adopted.load())
            return;
        const auto report = IndexDetail::AbsoluteEnvironmentPath(L"RVX_GORGE_CLUSTER_REPORT");
        const auto upload = report.parent_path() / "cluster-upload.json";
        Require(!active.load() && written && !std::filesystem::exists(report) && !std::filesystem::exists(upload),
                "Gorge report requires a fresh file and a stopped frame owner");
        const auto* error = IndexDetail::error.load();
        Require(healthy && !error && IndexDetail::published.load(std::memory_order_acquire),
                error ? error : "Unsuccessful Gorge upload or shutdown");

        std::ofstream csv(report, std::ios::binary);
        csv.exceptions(std::ios::failbit | std::ios::badbit);
        csv.imbue(std::locale::classic());
        csv << "frame,completion,node,mesh,materialSlot,meshSlot,meshGeneration,inputCount,submittedCount,firstIndex,"
               "originalBuffer,boundBuffer,decision,qualified,proofReused\n";
        size_t draws = 0;
        for (size_t i = 0; i < written; ++i)
        {
            const auto& frame = history[i];
            for (size_t entry = 0; entry < frame.count; ++entry)
            {
                const auto& d = frame.draws[entry];
                csv << frame.sequence << ',' << frame.completion << ',' << d.node << ',' << d.mesh << ','
                    << d.materialSlot << ',' << d.meshSlot << ',' << d.meshGeneration << ','
                    << d.inputCount << ',' << d.submittedCount << ',' << d.firstIndex << ',' << d.original << ','
                    << d.bound << ',' << Name(d.decision) << ',' << frame.qualified << ',' << d.proofReused << '\n';
                ++draws;
            }
        }
        csv.close();

        std::ofstream json(upload, std::ios::binary);
        json.exceptions(std::ios::failbit | std::ios::badbit);
        json.imbue(std::locale::classic());
        json << "{\"schema\":\"RVX.Gorge.ClusterReplay.v1\",\"valid\":true,\"mode\":\""
             << (Replay() ? "replay" : "source") << "\",\"planSha256\":\"" << evidence.planSha
             << "\",\"bufferSha256\":\"" << evidence.bufferSha << "\",\"meshSlot\":" << evidence.mesh.slot
             << ",\"meshGeneration\":" << evidence.mesh.generation << ",\"sourceRevision\":" << evidence.sourceRevision
             << ",\"contentRevision\":" << evidence.revision
             << ",\"uploadCompletion\":" << evidence.completion.value
             << ",\"originalBuffer\":" << evidence.original->GetResourceInstanceId().value
             << ",\"selectedBuffer\":" << evidence.selected->GetResourceInstanceId().value
             << ",\"selectedBytes\":" << evidence.selected->GetSize()
             << ",\"frames\":" << written << ",\"draws\":" << draws << ",\"ranges\":[";
        for (size_t i = 0; i < evidence.cuts.size(); ++i)
        {
            const auto& cut = evidence.cuts[i];
            if (i)
                json << ',';
            json << "{\"node\":" << cut.node << ",\"firstIndex\":" << cut.first << ",\"indexCount\":" << cut.count
                 << ",\"omittedClusters\":" << cut.omitted.size() << '}';
        }
        json << "]}\n";
        json.close();
    }
}
