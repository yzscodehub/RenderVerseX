#pragma once

#include "ClusterUpload.h"

#include <string_view>

// The stock IB remains the mesh's only committed IB. All alternate draws
// below are private graph imports; no shadow, RT or velocity owner sees them.
namespace RVX::GorgeLab::IndexDetail
{
    inline void SaveOriginal(RenderResourceHandle mesh, std::span<const uint8> indices,
                             uint32 stride, RHIBufferRef original)
    {
        Require(mesh == evidence.mesh && stride == sizeof(uint32) &&
                evidence.positions.size() == VertexCount && evidence.checkedUV &&
                original && !evidence.original && indices.size() == IndexCount * sizeof(uint32) &&
                Digest(indices) == OriginalIndexSha, "Unexpected streaming source");
        evidence.original = std::move(original);
        std::vector<Position>().swap(evidence.positions);
    }

    inline void PublishWalk(RenderResourceHandle mesh, uint64 sourceRevision, uint64 revision,
                            GPUCompletionPoint point, RHIBuffer* original) noexcept
    {
        if (error.load())
            return;
        if (published.load() || !point.value || point != evidence.completion || !revision ||
            mesh != evidence.mesh || sourceRevision != evidence.sourceRevision ||
            !original || original != evidence.original.Get() || evidence.selected ||
            !evidence.checkedUV || !evidence.positions.empty())
        {
            Reject("Unverified Gorge source upload completion");
            return;
        }
        evidence.revision = revision;
        published.store(true, std::memory_order_release);
    }
}

namespace RVX::GorgeLab::Walk
{
    using IndexDetail::AbsoluteEnvironmentPath;
    using IndexDetail::Digest;
    using IndexDetail::Require;
    using IndexDetail::Take;

    // Pin the independently verified pack, including the source identities,
    // segment table and every payload hash. Regeneration requires re-audit.
    constexpr char IndexSha[] = "46c416449232597d8092798ff15dd9069bb6304587b5a5515bce97a384ddd9a0";
    constexpr int Ticks = 2109;
    constexpr int Step = 29;
    constexpr int Pages = (Ticks + Step - 1) / Step;
    constexpr uint32 Capacity = 4u * 1024 * 1024;
    constexpr uint32 LeafTriangles = 128;

    struct Entry
    {
        uint64 offset = 0;
        uint32 bytes = 0;
        uint32 nodes = 0;
        Hash::SHA256Digest checksum{};
    };

    struct Route
    {
        std::array<Entry, Pages> entries{};
        std::filesystem::path path;
        bool stream = false;
    };

    inline Route ReadIndex()
    {
        char mode[12]{}, expected[65]{};
        size_t length = 0;
        Require(getenv_s(&length, mode, sizeof(mode), "RVX_WALK_MODE") == 0 &&
                (std::string_view(mode) == "source" || std::string_view(mode) == "stream") &&
                getenv_s(&length, expected, sizeof(expected), "RVX_WALK_SHA256") == 0 &&
                length == sizeof(expected) && std::string_view(expected) == IndexSha,
                "Unknown walk configuration");
        Route route;
        route.path = AbsoluteEnvironmentPath(L"RVX_WALK_PAGES");
        route.stream = std::string_view(mode) == "stream";
        std::array<uint8, 84 + 48 * Pages> bytes{};
        std::ifstream input(AbsoluteEnvironmentPath(L"RVX_WALK_INDEX"), std::ios::binary);
        Require(input.read(reinterpret_cast<char*>(bytes.data()), bytes.size()) &&
                input.peek() == std::char_traits<char>::eof() && !input.bad() &&
                Digest(bytes) == IndexSha && std::memcmp(bytes.data(), "RVXWALK1", 8) == 0,
                "Invalid walk index");
        auto cursor = std::span<const uint8>(bytes).subspan(8);
        Require(Hash::FormatSHA256Digest(Take<Hash::SHA256Digest>(cursor)) == IndexDetail::OriginalPositionSha &&
                Hash::FormatSHA256Digest(Take<Hash::SHA256Digest>(cursor)) == IndexDetail::OriginalIndexSha &&
                Take<uint32>(cursor) == Ticks && Take<uint32>(cursor) == Step && Take<uint32>(cursor) == Pages,
                "Mismatched walk epoch");
        uint64 offset = 0;
        for (auto& entry : route.entries)
        {
            entry.offset = Take<uint64>(cursor);
            entry.bytes = Take<uint32>(cursor);
            entry.nodes = Take<uint32>(cursor);
            entry.checksum = Take<Hash::SHA256Digest>(cursor);
            Require(entry.offset == offset && entry.bytes >= 4 && entry.bytes <= Capacity &&
                    entry.nodes <= IndexDetail::NodeCount, "Noncontiguous or oversized walk page");
            offset += entry.bytes;
        }
        Require(cursor.empty(), "Unexpected index extension");
        return route;
    }

    struct Payload
    {
        int page = -1;
        std::vector<IndexDetail::Cut> cuts;
        std::vector<uint8> buffer;
        std::string digest;
    };

    // This worker has no access to the device, renderer, or frame memory.
    inline Payload ReadPage(const std::filesystem::path& path, Entry entry, int page)
    {
        std::vector<uint8> bytes(entry.bytes);
        std::ifstream input(path, std::ios::binary);
        Require(input.seekg(static_cast<std::streamoff>(entry.offset)) &&
                input.read(reinterpret_cast<char*>(bytes.data()), entry.bytes) &&
                Hash::ComputeSHA256(bytes.data(), bytes.size()) == entry.checksum,
                "Missing, truncated, or corrupt walk page");
        auto cursor = std::span<const uint8>(bytes);
        Require(Take<uint32>(cursor) == entry.nodes, "Invalid node count");
        Payload result;
        result.page = page;
        result.buffer.reserve(entry.bytes);
        for (uint32 i = 0; i < entry.nodes; ++i)
        {
            IndexDetail::Cut cut;
            cut.node = Take<uint32>(cursor);
            const auto& valid = IndexDetail::NodeIds;
            Require(std::find(valid.begin(), valid.end(), cut.node) != valid.end() &&
                    std::none_of(result.cuts.begin(), result.cuts.end(),
                                 [&](const auto& prior) { return prior.node == cut.node; }), "Invalid walk node");
            cut.transform = Take<decltype(cut.transform)>(cursor);
            const uint32 missing = Take<uint32>(cursor);
            cut.first = static_cast<uint32>(result.buffer.size() / sizeof(uint32));
            cut.count = Take<uint32>(cursor);
            Require(missing && missing < IndexDetail::TriangleCount / LeafTriangles &&
                    cut.count == IndexDetail::IndexCount - missing * LeafTriangles * 3u &&
                    std::all_of(cut.transform.begin(), cut.transform.end(),
                                [](float x) { return std::isfinite(x); }), "Invalid walk reduction");
            for (uint32 boxIndex = 0; boxIndex < missing; ++boxIndex)
            {
                auto& box = cut.omitted.emplace_back();
                box.low = Take<IndexDetail::Position>(cursor);
                box.high = Take<IndexDetail::Position>(cursor);
                for (size_t axis = 0; axis < 3; ++axis)
                    Require(std::isfinite(box.low[axis]) && std::isfinite(box.high[axis]) &&
                            box.low[axis] <= box.high[axis], "Invalid walk bounds");
            }
            const size_t size = cut.count * sizeof(uint32);
            Require(size <= cursor.size() && result.buffer.size() <= Capacity - size, "Truncated walk indices");
            result.buffer.insert(result.buffer.end(), cursor.begin(), cursor.begin() + size);
            auto indices = cursor.first(size);
            while (!indices.empty())
                Require(Take<uint32>(indices) < IndexDetail::VertexCount, "Walk vertex out of range");
            cursor = cursor.subspan(size);
            result.cuts.push_back(std::move(cut));
        }
        Require(cursor.empty(), "Unexpected page extension");
        result.digest = Digest(result.buffer);
        return result;
    }
}
