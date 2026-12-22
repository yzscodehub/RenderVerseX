/**
 * @file RenderDrawPlan.cpp
 * @brief Strategy-neutral per-view draw-plan construction and validation.
 */

#include "Render/Renderer/RenderDrawPlan.h"
#include "Render/Policy/RenderFramePlanCompiler.h"
#include "Renderer/SceneDrawPreparation.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <future>
#include <limits>
#include <numeric>
#include <utility>

namespace RVX
{
namespace
{
    constexpr uint64 FNV_OFFSET = 14695981039346656037ULL;
    constexpr uint64 FNV_PRIME = 1099511628211ULL;
    constexpr std::array<RenderPassKind, 4> CANONICAL_PASSES = {
        RenderPassKind::Depth,
        RenderPassKind::Opaque,
        RenderPassKind::Shadow,
        RenderPassKind::Transparent,
    };

    void HashByte(uint64& hash, uint8 value) noexcept
    {
        hash ^= value;
        hash *= FNV_PRIME;
    }

    template <typename TValue>
    void HashValue(uint64& hash, TValue value) noexcept
    {
        for (uint32 shift = 0; shift < sizeof(TValue) * 8U; shift += 8U)
        {
            HashByte(hash, static_cast<uint8>(value >> shift));
        }
    }

    void HashHandle(uint64& hash, RenderResourceHandle handle) noexcept
    {
        HashValue(hash, handle.slot);
        HashValue(hash, handle.generation);
    }

    struct PacketKeyHashes
    {
        explicit PacketKeyHashes(const std::array<uint64, 4>& keys) noexcept
            : pipeline(keys[0]), geometry(keys[1]), material(keys[2]) {}

        explicit PacketKeyHashes(const RenderDrawPacket& packet) noexcept
            : pipeline(GetStableHash(packet.pipelineKey)),
              geometry(GetStableHash(packet.geometryKey)),
              material(GetStableHash(packet.materialKey))
        {
        }
        uint64 pipeline;
        uint64 geometry;
        uint64 material;
    };

    void HashPacketIdentity(uint64& hash, const RenderDrawPacket& packet,
                            const PacketKeyHashes& keys) noexcept
    {
        HashValue(hash, static_cast<uint8>(packet.pass));
        HashValue(hash, packet.objectId);
        HashValue(hash, packet.primitiveData);
        HashValue(hash, packet.submeshIndex);
        HashValue(hash, keys.pipeline);
        HashValue(hash, keys.geometry);
        HashValue(hash, keys.material);
        HashValue(hash, packet.materialInstanceKey.textureBindingHash);
        HashValue(hash,
                  static_cast<uint8>(
                      packet.materialInstanceKey.parameterTableCompatible));
        HashValue(hash, packet.arguments.indexCount);
        HashValue(hash, packet.arguments.instanceCount);
        HashValue(hash, packet.arguments.firstIndex);
        HashValue(hash, static_cast<uint32>(packet.arguments.vertexOffset));
        HashValue(hash, packet.arguments.firstInstance);
        HashValue(hash, static_cast<uint32>(packet.flags));
    }

    void HashEntry(uint64& hash, const RenderPassDrawPlanEntry& entry,
                   const PacketKeyHashes& keys, uint64 groupHash) noexcept
    {
        HashValue(hash, entry.sourcePacketIndex);
        HashValue(hash, entry.sourceOrdinal);
        HashValue(hash, entry.classificationIndex);
        HashPacketIdentity(hash, entry.packet, keys);
        HashValue(hash, static_cast<uint32>(entry.packet.translucencySortPriority));
        HashValue(hash, groupHash);
        HashValue(hash, std::bit_cast<uint32>(entry.viewDepth));
        HashValue(hash, static_cast<uint8>(entry.passRelevant));
        HashValue(hash, static_cast<uint8>(entry.cpuVisible));
    }

    [[nodiscard]] uint64 FinishPassIntegrityHash(
        uint64 hash, const RenderPassDrawPlan& plan) noexcept
    {
        HashValue(hash, plan.stats.inputPacketCount);
        HashValue(hash, plan.stats.semanticPacketCount);
        HashValue(hash, plan.stats.viewCandidatePacketCount);
        HashValue(hash, plan.stats.visiblePacketCount);
        HashValue(hash, plan.stats.candidatePrimitiveCount);
        HashValue(hash, plan.stats.visiblePrimitiveCount);
        HashValue(hash, plan.stats.materialBindingCount);
        HashValue(hash, plan.stats.uniqueMaterialCount);
        HashValue(hash, plan.stats.semanticDrawGroupCount);
        HashValue(hash, plan.stats.candidateIdentityHash);
        HashValue(hash, plan.stats.visibleIdentityHash);
        HashValue(hash, plan.stats.materialIdentityHash);
        HashValue(hash, plan.stats.semanticGroupHash);
        return hash;
    }

    [[nodiscard]] uint64 ComputeViewPlanSemanticHash(
        const RenderViewDrawPlan& plan) noexcept
    {
        uint64 hash = FNV_OFFSET;
        HashValue(hash, plan.frameSequence);
        HashValue(hash, plan.viewOrdinal);
        HashValue(hash, plan.sceneClassificationHash);
        for (const RenderPassDrawPlan& pass : plan.passes)
        {
            HashValue(hash, static_cast<uint8>(pass.pass));
            HashValue(hash, pass.stats.integrityHash);
        }
        return hash;
    }

    [[nodiscard]] const MeshPassPacketStream* GetStream(
        const SceneMeshPassPreparation& preparation,
        RenderPassKind pass) noexcept
    {
        switch (pass)
        {
            case RenderPassKind::Depth: return &preparation.depth;
            case RenderPassKind::Opaque: return &preparation.opaque;
            case RenderPassKind::Shadow: return &preparation.shadow;
            case RenderPassKind::Transparent: return &preparation.transparent;
            default: return nullptr;
        }
    }

    [[nodiscard]] bool ClassificationMatches(
        const RenderSceneDrawClassification& classification,
        const MeshPassProcessorResult& source,
        RenderPassKind pass) noexcept
    {
        if (source.classificationIndex == RVX_INVALID_INDEX ||
            source.classificationIndex >= classification.entries.size())
        {
            return false;
        }
        const RenderSceneDrawClassificationEntry& classificationEntry =
            classification.entries[source.classificationIndex];
        RenderDrawPacket expected = classificationEntry.draw.packet;
        expected.pass = pass;
        if (pass == RenderPassKind::Shadow)
        {
            const auto setFlag = [](RenderDrawFlags flags,
                                    RenderDrawFlags flag,
                                    bool enabled) noexcept
            {
                const uint32 bits = static_cast<uint32>(flags);
                const uint32 flagBits = static_cast<uint32>(flag);
                return static_cast<RenderDrawFlags>(
                    enabled ? bits | flagBits : bits & ~flagBits);
            };
            expected.flags = setFlag(expected.flags,
                                     RenderDrawFlags::CastsShadow,
                                     classificationEntry.castsShadow);
            expected.flags = setFlag(expected.flags,
                                     RenderDrawFlags::Skinned,
                                     classificationEntry.skinned);
            expected.pipelineKey.skinned = classificationEntry.skinned;
        }
        return expected == source.packet;
    }

    [[nodiscard]] bool IsVisibleSource(
        const RenderVisibilityResult& visibility,
        RenderPassKind pass,
        uint32 sourcePacketIndex,
        bool& outVisible) noexcept
    {
        if (pass == RenderPassKind::Shadow)
        {
            outVisible = true;
            return true;
        }
        if (!visibility.HasDirectPacketSource(pass, sourcePacketIndex))
        {
            return false;
        }
        outVisible = visibility.IsDirectPacketVisible(pass, sourcePacketIndex);
        return true;
    }

    [[nodiscard]] bool IsClassificationExpectedInPass(
        const RenderSceneDrawClassificationEntry& entry,
        RenderPassKind pass,
        const RenderVisibilityResult& visibility) noexcept
    {
        if (pass == RenderPassKind::Shadow)
        {
            // Preserve one explicit outcome per classified surface. A surface
            // that does not cast shadows remains a skipped shadow input.
            return true;
        }

        if (!entry.sceneVisible || !entry.drawable ||
            !IsRenderLayerVisible(entry.layerMask,
                                  visibility.evaluatedCullingMask))
        {
            return false;
        }

        const bool transparent =
            entry.draw.renderMode == MaterialRenderMode::Transparent;
        const std::vector<uint8>& objectMask = transparent
            ? visibility.cpuVisibleObjectMask
            : visibility.coarseVisibleObjectMask;
        const uint32 objectIndex = entry.draw.objectIndex;
        if (objectIndex >= objectMask.size() || objectMask[objectIndex] == 0)
        {
            return false;
        }

        if (pass == RenderPassKind::Transparent)
        {
            return transparent;
        }
        return (pass == RenderPassKind::Depth ||
                pass == RenderPassKind::Opaque) && !transparent;
    }

    [[nodiscard]] bool HasValidStructure(const RenderPassDrawPlan& plan) noexcept
    {
        const auto& stats = plan.stats;
        if (!plan.structurallyValid || plan.pass == RenderPassKind::None ||
            plan.entries.size() != stats.inputPacketCount ||
            stats.visiblePacketCount > stats.viewCandidatePacketCount ||
            stats.viewCandidatePacketCount != stats.semanticPacketCount ||
            stats.candidatePrimitiveCount > stats.semanticPacketCount ||
            stats.visiblePrimitiveCount > stats.visiblePacketCount ||
            stats.materialBindingCount != stats.visiblePacketCount ||
            stats.uniqueMaterialCount > stats.materialBindingCount ||
            stats.semanticDrawGroupCount > stats.visiblePacketCount ||
            stats.integrityHash == 0)
        {
            return false;
        }
        for (uint32 index = 0; index < stats.inputPacketCount; ++index)
        {
            const auto& entry = plan.entries[index];
            if (entry.sourcePacketIndex != index || entry.packet.pass != plan.pass ||
                (entry.cpuVisible && !entry.passRelevant))
            {
                return false;
            }
        }
        return true;
    }

    [[nodiscard]] bool BuildPassPlan(
        RenderPassKind pass,
        const MeshPassPacketStream& stream,
        const RenderSceneDrawClassification& classification,
        const RenderVisibilityResult& visibility,
        RenderPassDrawPlan& outPlan,
        RenderDrawPlanBuildCode& outFailure)
    {
        outPlan = {};
        outPlan.pass = pass;
        if (!ValidateMeshPassPacketStream(stream) ||
            stream.packets.size() > std::numeric_limits<uint32>::max())
        {
            outFailure = RenderDrawPlanBuildCode::InvalidPreparation;
            return false;
        }

        outPlan.entries.reserve(stream.packets.size());
        std::vector<uint32> candidatePrimitives;
        std::vector<uint32> visiblePrimitives;
        std::vector<RenderResourceHandle> materials;
        // entries reserves the entire stream above. Its keys stay at stable
        // addresses while we sort compact references by their full values.
        struct GroupRef
        {
            const RenderDrawGroupKey* key;
            uint64 hash;
        };
        std::vector<GroupRef> semanticGroups;
        const size_t candidates = stream.stats.relevantPacketCount;
        candidatePrimitives.reserve(candidates);
        visiblePrimitives.reserve(candidates);
        materials.reserve(candidates);
        semanticGroups.reserve(candidates);
        std::vector<uint8> classificationCoverage(
            classification.entries.size(), 0);
        uint64 candidateHash = FNV_OFFSET;
        uint64 visibleHash = FNV_OFFSET;
        uint64 materialHash = FNV_OFFSET;
        uint64 groupHash = FNV_OFFSET;
        uint64 integrityHash = FNV_OFFSET;
        HashValue(integrityHash, static_cast<uint8>(pass));

        for (uint32 sourcePacketIndex = 0;
             sourcePacketIndex < static_cast<uint32>(stream.packets.size());
             ++sourcePacketIndex)
        {
            const MeshPassProcessorResult& source =
                stream.packets[sourcePacketIndex];
            if (!ClassificationMatches(classification, source, pass))
            {
                outFailure = RenderDrawPlanBuildCode::ClassificationMismatch;
                return false;
            }
            if (classificationCoverage[source.classificationIndex] != 0)
            {
                outFailure =
                    RenderDrawPlanBuildCode::ClassificationCoverageMismatch;
                return false;
            }
            classificationCoverage[source.classificationIndex] = 1;

            auto& entry = outPlan.entries.emplace_back();
            entry.sourcePacketIndex = sourcePacketIndex;
            entry.sourceOrdinal = source.sourceOrdinal;
            entry.classificationIndex = source.classificationIndex;
            entry.packet = source.packet;
            // Normalize to one lane-independent grouping contract. The source
            // key contains Direct/GPU submission layout choices and therefore
            // cannot participate in semantic DrawPlan identity.
            entry.semanticGroup = MakeRenderInstanceBatchKey(
                entry.packet, RenderSubmissionLayout{});
            entry.viewDepth = source.viewDepth;
            entry.passRelevant = source.IsRelevant();
            if (!IsVisibleSource(
                    visibility, pass, sourcePacketIndex, entry.cpuVisible))
            {
                outFailure = RenderDrawPlanBuildCode::MissingVisibility;
                return false;
            }
            if (!entry.passRelevant)
            {
                entry.cpuVisible = false;
            }
            const PacketKeyHashes keys(entry.packet);
            const uint64 entryGroupHash = GetStableHash(entry.semanticGroup);
            HashEntry(integrityHash, entry, keys, entryGroupHash);

            if (!entry.passRelevant)
            {
                continue;
            }
            ++outPlan.stats.semanticPacketCount;
            ++outPlan.stats.viewCandidatePacketCount;
            candidatePrimitives.push_back(entry.packet.primitiveData);
            HashValue(candidateHash, entry.sourcePacketIndex);
            HashValue(candidateHash, entry.sourceOrdinal);
            HashPacketIdentity(candidateHash, entry.packet, keys);
            if (!entry.cpuVisible)
            {
                continue;
            }
            ++outPlan.stats.visiblePacketCount;
            ++outPlan.stats.materialBindingCount;
            visiblePrimitives.push_back(entry.packet.primitiveData);
            materials.push_back(entry.packet.materialKey.material);
            semanticGroups.push_back({&entry.semanticGroup, entryGroupHash});
            HashValue(visibleHash, entry.sourcePacketIndex);
            HashPacketIdentity(visibleHash, entry.packet, keys);
        }

        for (uint32 classificationIndex = 0;
             classificationIndex <
                 static_cast<uint32>(classification.entries.size());
             ++classificationIndex)
        {
            const bool expected = IsClassificationExpectedInPass(
                classification.entries[classificationIndex],
                pass,
                visibility);
            if ((classificationCoverage[classificationIndex] != 0) != expected)
            {
                outFailure =
                    RenderDrawPlanBuildCode::ClassificationCoverageMismatch;
                return false;
            }
        }

        const auto sortUnique = [](auto& values)
        {
            std::sort(values.begin(), values.end());
            values.erase(std::unique(values.begin(), values.end()), values.end());
        };
        sortUnique(candidatePrimitives);
        sortUnique(visiblePrimitives);
        sortUnique(materials);
        std::sort(semanticGroups.begin(), semanticGroups.end(),
                  [](GroupRef a, GroupRef b)
                  {
                      return RenderDrawGroupKeyLess{}(*a.key, *b.key);
                  });
        semanticGroups.erase(
            std::unique(semanticGroups.begin(), semanticGroups.end(),
                        [](GroupRef a, GroupRef b) { return *a.key == *b.key; }),
            semanticGroups.end());

        outPlan.stats.inputPacketCount =
            static_cast<uint32>(outPlan.entries.size());
        outPlan.stats.candidatePrimitiveCount =
            static_cast<uint32>(candidatePrimitives.size());
        outPlan.stats.visiblePrimitiveCount =
            static_cast<uint32>(visiblePrimitives.size());
        outPlan.stats.uniqueMaterialCount =
            static_cast<uint32>(materials.size());
        outPlan.stats.semanticDrawGroupCount =
            static_cast<uint32>(semanticGroups.size());
        for (RenderResourceHandle material : materials)
        {
            HashHandle(materialHash, material);
        }
        for (const GroupRef& group : semanticGroups)
        {
            HashValue(groupHash, group.hash);
        }
        outPlan.stats.candidateIdentityHash = candidateHash;
        outPlan.stats.visibleIdentityHash = visibleHash;
        outPlan.stats.materialIdentityHash = materialHash;
        outPlan.stats.semanticGroupHash = groupHash;
        outPlan.stats.integrityHash = FinishPassIntegrityHash(integrityHash, outPlan);
        outPlan.structurallyValid = true;
        // Entries were hashed in place after their last write. Check every
        // structural invariant here and rehash only at external validation.
        if (!HasValidStructure(outPlan))
        {
            outFailure = RenderDrawPlanBuildCode::InvalidPreparation;
            return false;
        }
        return true;
    }
} // namespace

bool RenderPassDrawPlan::IsValid() const noexcept
{
    if (!HasValidStructure(*this))
    {
        return false;
    }
    uint64 hash = FNV_OFFSET;
    HashValue(hash, static_cast<uint8>(pass));
    for (const auto& entry : entries)
    {
        HashEntry(hash, entry, PacketKeyHashes(entry.packet), GetStableHash(entry.semanticGroup));
    }
    return stats.integrityHash == FinishPassIntegrityHash(hash, *this);
}

const RenderPassDrawPlan* RenderViewDrawPlan::FindPass(
    RenderPassKind pass) const noexcept
{
    const auto found = std::find_if(
        passes.begin(), passes.end(),
        [pass](const RenderPassDrawPlan& candidate)
        {
            return candidate.pass == pass;
        });
    return found == passes.end() ? nullptr : &*found;
}

// A camera re-projection can only change depth, visibility and derived
// statistics. Keep an independent, immutable source for every other field.
// A lane references its source directly, never a chain of earlier views.
struct Detail::ValidatedDrawPasses
{
    struct ViewRow
    {
        uint32 depthBits;
        bool visible;
    };

    struct Lane
    {
        std::shared_ptr<const RenderPassDrawPlan> source;
        std::vector<ViewRow> view;
        RenderPassDrawPlanStats stats;

        void Capture(const RenderPassDrawPlan& pass)
        {
            source = std::make_shared<const RenderPassDrawPlan>(pass);
            stats = pass.stats;
        }
    };

    std::array<Lane, 4> lanes;
};

void RenderDrawPlanPassWitness::CaptureIfAbsent(
    const std::array<RenderPassDrawPlan, 4>& passes)
{
    if (m_passes)
    {
        return;
    }
    // Private to SceneDrawPreparation. Each caller just completed a validated
    // build or checked the prior value in ReissueStaticViewDrawPlan.
    auto snapshot = std::make_shared<Detail::ValidatedDrawPasses>();
    for (size_t i = 0; i < passes.size(); ++i)
        snapshot->lanes[i].Capture(passes[i]);
    m_passes = std::move(snapshot);
}

bool RenderDrawPlanPassWitness::Matches(
    const std::array<RenderPassDrawPlan, 4>& passes) const noexcept
{
    if (!m_passes)
    {
        return false;
    }
    for (size_t index = 0; index < passes.size(); ++index)
    {
        const auto& current = passes[index];
        const auto& lane = m_passes->lanes[index];
        const auto& validated = *lane.source;
        if (current.pass != validated.pass ||
            current.structurallyValid != validated.structurallyValid ||
            current.stats != lane.stats ||
            current.entries.size() != validated.entries.size())
        {
            return false;
        }
        for (size_t row = 0; row < current.entries.size(); ++row)
        {
            const auto& a = current.entries[row];
            const auto& b = validated.entries[row];
            // Integrity hashes distinguish +0 and -0 even though operator== does not.
            const uint32 depthBits = std::bit_cast<uint32>(a.viewDepth);
            if (lane.view.empty())
            {
                if (depthBits != std::bit_cast<uint32>(b.viewDepth) || a != b)
                    return false;
            }
            else if (depthBits != lane.view[row].depthBits ||
                     a.cpuVisible != lane.view[row].visible ||
                     a.sourcePacketIndex != b.sourcePacketIndex ||
                     a.sourceOrdinal != b.sourceOrdinal ||
                     a.classificationIndex != b.classificationIndex ||
                     a.passRelevant != b.passRelevant ||
                     a.packet != b.packet || a.semanticGroup != b.semanticGroup)
            {
                return false;
            }
        }
    }
    return true;
}

bool RenderViewDrawPlan::IsValid() const noexcept
{
    if (!structurallyValid || frameSequence == 0 ||
        sceneClassificationHash == 0 || semanticHash == 0)
    {
        return false;
    }
    for (size_t index = 0; index < passes.size(); ++index)
    {
        if (passes[index].pass != CANONICAL_PASSES[index])
        {
            return false;
        }
    }
    return semanticHash == ComputeViewPlanSemanticHash(*this) &&
           (passWitness.Matches(passes) ||
            std::all_of(passes.begin(), passes.end(),
                        [](const RenderPassDrawPlan& pass) { return pass.IsValid(); }));
}

bool Detail::ReissueStaticViewDrawPlan(RenderViewDrawPlan& plan, uint64 sequence) noexcept
{
    if (!sequence || plan.frameSequence != sequence - 1 || !plan.IsValid())
    {
        return false;
    }
    plan.frameSequence = sequence;
    // Pass contents and their validated integrity hashes are unchanged.
    plan.semanticHash = ComputeViewPlanSemanticHash(plan);
    return plan.semanticHash != 0;
}

RenderViewDrawPlanBuildResult BuildRenderViewDrawPlan(
    uint64 frameSequence,
    uint32 viewOrdinal,
    const RenderSceneDrawClassification& classification,
    const SceneMeshPassPreparation& preparation,
    const RenderVisibilityResult& visibility)
{
    return Detail::BuildRecordingDrawPlan(frameSequence, viewOrdinal, classification,
                                           preparation, visibility, false);
}

// Only the pass-independent ordering is cached. Current visibility selects
// a subset of that ordering, including when a material loses its first draw.
struct Detail::RasterProjectionIndex
{
    struct Lane
    {
        std::vector<std::array<uint64, 4>> hashes;
        std::vector<uint32> primitiveOrder;
        std::vector<uint32> materialOrder;
        std::vector<uint32> groupOrder;
    };
    std::array<Lane, 2> lanes;
};

std::shared_ptr<const Detail::RasterProjectionIndex> Detail::MakeRasterProjectionIndex(
    const RenderViewDrawPlan& plan)
{
    auto index = std::make_shared<RasterProjectionIndex>();
    for (size_t i = 0; i < index->lanes.size(); ++i)
    {
        auto& lane = index->lanes[i];
        const auto& entries = plan.passes[i].entries;
        lane.hashes.reserve(entries.size());
        for (const auto& entry : entries)
        {
            const PacketKeyHashes keys(entry.packet);
            lane.hashes.push_back({keys.pipeline, keys.geometry, keys.material,
                                   GetStableHash(entry.semanticGroup)});
        }
        lane.primitiveOrder.resize(entries.size());
        std::iota(lane.primitiveOrder.begin(), lane.primitiveOrder.end(), 0u);
        lane.materialOrder = lane.groupOrder = lane.primitiveOrder;
        const auto sortRows = [&](auto& rows, auto less)
        {
            std::sort(rows.begin(), rows.end(), [&](uint32 a, uint32 b)
                      { return less(entries[a], entries[b]); });
        };
        sortRows(lane.primitiveOrder, [](const auto& a, const auto& b)
                 { return a.packet.primitiveData < b.packet.primitiveData; });
        sortRows(lane.materialOrder, [](const auto& a, const auto& b)
                 { return a.packet.materialKey.material < b.packet.materialKey.material; });
        sortRows(lane.groupOrder, [](const auto& a, const auto& b)
                 { return RenderDrawGroupKeyLess{}(a.semanticGroup, b.semanticGroup); });
    }
    return index;
}

static void RefreshVisibleStats(const Detail::RasterProjectionIndex::Lane& lane,
                                RenderPassDrawPlan& pass)
{
    auto& stats = pass.stats;
    const auto& entries = pass.entries;
    stats.visiblePacketCount = 0;
    uint64 visible = FNV_OFFSET;
    for (const auto& entry : entries)
    {
        if (!entry.cpuVisible)
            continue;
        ++stats.visiblePacketCount;
        HashValue(visible, entry.sourcePacketIndex);
        HashPacketIdentity(visible, entry.packet, PacketKeyHashes(lane.hashes[entry.sourcePacketIndex]));
    }
    stats.materialBindingCount = stats.visiblePacketCount;
    stats.visibleIdentityHash = visible;
    const auto visitUnique = [&](const auto& order, auto key, auto visit)
    {
        uint32 previous = RVX_INVALID_INDEX;
        uint32 count = 0;
        for (uint32 i : order)
        {
            if (!entries[i].cpuVisible ||
                (previous != RVX_INVALID_INDEX && key(entries[i]) == key(entries[previous])))
                continue;
            visit(i);
            previous = i;
            ++count;
        }
        return count;
    };
    stats.visiblePrimitiveCount = visitUnique(lane.primitiveOrder,
        [](const auto& e) { return e.packet.primitiveData; }, [](uint32) {});
    stats.materialIdentityHash = FNV_OFFSET;
    stats.uniqueMaterialCount = visitUnique(lane.materialOrder,
        [](const auto& e) { return e.packet.materialKey.material; },
        [&](uint32 i) { HashHandle(stats.materialIdentityHash, entries[i].packet.materialKey.material); });
    stats.semanticGroupHash = FNV_OFFSET;
    stats.semanticDrawGroupCount = visitUnique(lane.groupOrder,
        [](const auto& e) -> const auto& { return e.semanticGroup; },
        [&](uint32 i) { HashValue(stats.semanticGroupHash, lane.hashes[i][3]); });
}

static bool ReprojectPass(const Detail::ValidatedDrawPasses::Lane& previous,
                          const MeshPassPacketStream& stream,
                          const RenderVisibilityResult& visibility,
                          const Detail::RasterProjectionIndex::Lane* lane,
                          RenderPassDrawPlan& output,
                          Detail::ValidatedDrawPasses::Lane& captured)
{
    const auto& prior = *previous.source;
    if (prior.entries.size() != stream.packets.size() ||
        (lane && lane->hashes.size() != prior.entries.size()))
        return false;
    output = prior;
    output.stats = previous.stats;
    std::vector<Detail::ValidatedDrawPasses::ViewRow> view;
    if (lane)
        view.resize(output.entries.size());
    bool visibilityChanged = false;
    uint64 hash = FNV_OFFSET;
    HashValue(hash, static_cast<uint8>(prior.pass));
    for (uint32 i = 0; i < output.entries.size(); ++i)
    {
        const auto& source = stream.packets[i];
        auto& entry = output.entries[i];
        bool visible = false;
        if (!std::isfinite(source.viewDepth) ||
            source.packet != entry.packet || source.sourceOrdinal != entry.sourceOrdinal ||
            source.classificationIndex != entry.classificationIndex ||
            source.IsRelevant() != entry.passRelevant ||
            !IsVisibleSource(visibility, prior.pass, i, visible))
            return false;
        if (lane)
        {
            const bool selected = entry.passRelevant && visible;
            // Compare with the last validated view, whose statistics were
            // copied above. The shared source may be many camera steps older.
            const bool wasVisible = previous.view.empty()
                ? entry.cpuVisible : previous.view[i].visible;
            visibilityChanged |= wasVisible != selected;
            entry.cpuVisible = selected;
            entry.viewDepth = source.viewDepth;
            view[i] = {std::bit_cast<uint32>(source.viewDepth), selected};
            HashEntry(hash, entry, PacketKeyHashes(lane->hashes[i]), lane->hashes[i][3]);
        }
    }
    // The shadow stream is copied verbatim and has no camera mask.
    if (lane)
    {
        if (visibilityChanged)
            RefreshVisibleStats(*lane, output);
        output.stats.integrityHash = FinishPassIntegrityHash(hash, output);
    }
    if (output.stats.integrityHash == 0)
        return false;
    captured.source = previous.source;
    captured.stats = output.stats;
    captured.view = std::move(view);
    return true;
}

static RenderViewDrawPlanBuildResult BuildViewPlan(
    uint64 frameSequence, uint32 viewOrdinal,
    const RenderSceneDrawClassification& classification,
    const SceneMeshPassPreparation& preparation,
    const RenderVisibilityResult& visibility, bool parallel,
    const Detail::ValidatedDrawPasses* prior,
    const Detail::RasterProjectionIndex* projection,
    Detail::ValidatedDrawPasses* witness)
{
    RenderViewDrawPlanBuildResult result;
    if (frameSequence == 0)
    {
        result.code = RenderDrawPlanBuildCode::InvalidIdentity;
        return result;
    }
    if (!prior && !classification.IsValid())
    {
        result.code = RenderDrawPlanBuildCode::InvalidClassification;
        return result;
    }
    if (!visibility.structurallyValid)
    {
        result.code = RenderDrawPlanBuildCode::MissingVisibility;
        return result;
    }

    result.plan.frameSequence = frameSequence;
    result.plan.viewOrdinal = viewOrdinal;
    result.plan.sceneClassificationHash = classification.stats.semanticHash;
    // Each task owns one pass, including its scratch arrays and error code.
    // No graph, material owner, registry or command context enters a worker.
    const auto buildPass = [&](size_t index)
    {
        const auto pass = CANONICAL_PASSES[index];
        const auto* stream = GetStream(preparation, pass);
        auto code = RenderDrawPlanBuildCode::InvalidPreparation;
        if (prior && witness && stream && pass != RenderPassKind::Transparent &&
            prior->lanes[index].source->pass == pass && projection)
        {
            const auto* lane = index < projection->lanes.size()
                ? &projection->lanes[index] : nullptr;
            if (ReprojectPass(prior->lanes[index], *stream, visibility, lane,
                              result.plan.passes[index], witness->lanes[index]))
                return RenderDrawPlanBuildCode::Built;
        }
        if (stream && BuildPassPlan(pass, *stream, classification, visibility,
                                   result.plan.passes[index], code))
            return RenderDrawPlanBuildCode::Built;
        return code;
    };
    const auto build = [&](size_t index)
    {
        const auto code = buildPass(index);
        // Transparent order and cold fallbacks always get independent rows.
        if (witness && code == RenderDrawPlanBuildCode::Built &&
            !witness->lanes[index].source)
            witness->lanes[index].Capture(result.plan.passes[index]);
        return code;
    };
    if (parallel)
    {
        // The futures join before any move of result, including on unwind.
        // Deferred execution is a legal fallback where threads are scarce.
        auto depth = std::async(std::launch::async | std::launch::deferred, build, 0u);
        auto opaque = std::async(std::launch::async | std::launch::deferred, build, 1u);
        const auto shadow = build(2u);
        const auto transparent = build(3u);
        const std::array codes{depth.get(), opaque.get(), shadow, transparent};
        for (const auto code : codes)
        {
            if (code != RenderDrawPlanBuildCode::Built)
            {
                result.plan = {};
                result.code = code;
                return result;
            }
        }
    }
    else
    {
        for (size_t i = 0; i < CANONICAL_PASSES.size(); ++i)
        {
            result.code = build(i);
            if (result.code != RenderDrawPlanBuildCode::Built)
            {
                result.plan = {};
                return result;
            }
        }
    }
    result.plan.semanticHash = ComputeViewPlanSemanticHash(result.plan);
    result.plan.structurallyValid = true;
    // BuildPassPlan verified every pass, in the fixed canonical order.
    if (!result.plan.sceneClassificationHash || !result.plan.semanticHash)
    {
        result.plan = {};
        result.code = RenderDrawPlanBuildCode::InvalidPreparation;
        return result;
    }
    result.code = RenderDrawPlanBuildCode::Built;
    return result;
}

RenderViewDrawPlanBuildResult Detail::BuildRecordingDrawPlan(
    uint64 frameSequence, uint32 viewOrdinal,
    const RenderSceneDrawClassification& classification,
    const SceneMeshPassPreparation& preparation,
    const RenderVisibilityResult& visibility, bool parallel)
{
    return BuildViewPlan(frameSequence, viewOrdinal, classification, preparation,
                         visibility, parallel, nullptr, nullptr, nullptr);
}

RenderViewDrawPlanBuildResult SceneDrawPreparation::BuildCameraDrawPlan(
    uint64 frameSequence, const RenderSceneDrawClassification& classification,
    const SceneMeshPassPreparation& preparation,
    const RenderVisibilityResult& visibility, bool parallel,
    const Detail::ValidatedDrawPasses& prior,
    const Detail::RasterProjectionIndex& projection)
{
    auto witness = std::make_shared<Detail::ValidatedDrawPasses>();
    auto result = BuildViewPlan(frameSequence, 0, classification, preparation,
                                visibility, parallel, &prior, &projection, witness.get());
    // Publish only after every worker has joined and the view hash is valid.
    if (result.code == RenderDrawPlanBuildCode::Built)
        result.plan.passWitness.m_passes = std::move(witness);
    return result;
}

bool ValidateRenderFrameExecutionPlanDrawParity(
    const RenderFrameExecutionPlan& executionPlan,
    const RenderViewDrawPlan& drawPlan) noexcept
{
    if (!drawPlan.IsValid() ||
        !ValidateRenderFrameExecutionPlan(executionPlan) ||
        executionPlan.frameSequence != drawPlan.frameSequence ||
        executionPlan.viewOrdinal != drawPlan.viewOrdinal ||
        executionPlan.passes.size() != drawPlan.passes.size())
    {
        return false;
    }
    for (const RenderPassExecutionPlan& executionPass : executionPlan.passes)
    {
        const RenderPassDrawPlan* drawPass = drawPlan.FindPass(executionPass.pass);
        if (drawPass == nullptr ||
            executionPass.partition.inputPacketCount !=
                drawPass->stats.inputPacketCount ||
            executionPass.partition.relevantPacketCount !=
                drawPass->stats.semanticPacketCount ||
            !executionPass.identityAccounting.IsExactlyOnce())
        {
            return false;
        }
        const std::array<DrawPacketRange, 3> ranges = {
            executionPass.gpuEligiblePackets,
            executionPass.directPackets,
            executionPass.skippedPackets,
        };
        std::vector<uint8> seen(drawPass->entries.size(), 0);
        for (DrawPacketRange range : ranges)
        {
            const uint64 end = static_cast<uint64>(range.first) + range.count;
            if (end > executionPlan.packetReferences.size())
            {
                return false;
            }
            for (uint64 index = range.first; index < end; ++index)
            {
                const RenderDrawPacketReference& reference =
                    executionPlan.packetReferences[static_cast<size_t>(index)];
                if (reference.pass != executionPass.pass ||
                    reference.sourcePacketIndex >= drawPass->entries.size() ||
                    seen[reference.sourcePacketIndex] != 0)
                {
                    return false;
                }
                const RenderPassDrawPlanEntry& drawEntry =
                    drawPass->entries[reference.sourcePacketIndex];
                if (reference.sourceOrdinal != drawEntry.sourceOrdinal ||
                    reference.sourceSignature.packet != drawEntry.packet ||
                    reference.sourceSignature.viewDepth != drawEntry.viewDepth ||
                    reference.sourceSignature.classificationIndex !=
                        drawEntry.classificationIndex)
                {
                    return false;
                }
                seen[reference.sourcePacketIndex] = 1;
            }
        }
        if (std::find(seen.begin(), seen.end(), 0) != seen.end())
        {
            return false;
        }
    }
    return true;
}
} // namespace RVX
