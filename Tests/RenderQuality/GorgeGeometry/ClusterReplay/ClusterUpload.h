#pragma once

#include "Core/Hash/SHA256.h"
#include "RHI/RHIBuffer.h"
#include "RHI/RHIQueueTopology.h"
#include "RenderContracts/RenderIdentity.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

namespace RVX::GorgeLab::IndexDetail
{
    inline constexpr uint64 Asset = 8982253321145511132ULL;
    inline constexpr uint32 VertexCount = 80238;
    inline constexpr uint32 TriangleCount = 153472;
    inline constexpr uint32 IndexCount = 3 * TriangleCount;
    inline constexpr size_t NodeCount = 9;
    inline constexpr std::array<uint32, NodeCount> NodeIds{66, 68, 70, 72, 74, 76, 78, 80, 82};
    inline constexpr size_t MaxPlanBytes = 8 * 1024 * 1024;
    inline constexpr char OriginalPositionSha[] = "3d710e882eef96a35557b5456ae5ad658b49570b8e17c2235bb53b5f7f6edf66";
    inline constexpr char OriginalIndexSha[] = "b3281d2e230602d3e150b3aedc6968660ae301ff0f6da18932fd077ada94847d";

    using Position = std::array<float, 3>;
    struct Box
    {
        Position low;
        Position high;

        Box()
        {
            low.fill((std::numeric_limits<float>::max)());
            high.fill((std::numeric_limits<float>::lowest)());
        }

        void Include(const Position& point)
        {
            for (size_t axis = 0; axis < 3; ++axis)
            {
                low[axis] = std::min(low[axis], point[axis]);
                high[axis] = std::max(high[axis], point[axis]);
            }
        }
    };

    struct Cut
    {
        uint32 node = 0;
        std::array<float, 12> transform{};
        std::vector<Box> omitted;
        uint32 first = 0;
        uint32 count = 0;
    };

    struct Evidence
    {
        RenderResourceHandle mesh{};
        uint64 sourceRevision = 0;
        uint64 revision = 0;
        GPUCompletionPoint completion{};
        RHIBufferRef original;
        RHIBufferRef selected;
        std::array<Cut, NodeCount> cuts{};
        std::vector<Position> positions;
        bool checkedUV = false;
        std::string planSha;
        std::string bufferSha;
    };

    inline Evidence evidence;
    inline std::atomic<const void*> owner{nullptr};
    inline std::atomic<bool> published{false};
    inline std::atomic<const char*> error{nullptr};
    inline thread_local bool recording = false;

    inline void Require(bool valid, const char* errorMessage)
    {
        if (!valid)
            throw std::runtime_error(errorMessage);
    }

    inline void Reject(const char* reason) noexcept
    {
        const char* first = nullptr;
        error.compare_exchange_strong(first, reason);
    }

    inline std::filesystem::path AbsoluteEnvironmentPath(const wchar_t* name)
    {
        size_t length = 0;
        Require(_wgetenv_s(&length, nullptr, 0, name) == 0 && length > 1 && length <= 4096,
                "Missing cluster replay path");
        std::wstring value(length, L'\0');
        size_t written = 0;
        Require(_wgetenv_s(&written, value.data(), value.size(), name) == 0 && written == length,
                "Cluster replay path changed during read");
        value.pop_back();
        const std::filesystem::path path(value);
        Require(path.is_absolute(), "Cluster replay paths must be absolute");
        return path;
    }

    class UploadScope
    {
    public:
        UploadScope(const void* processor, uint64 asset, RenderResourceHandle mesh,
                    uint64 sourceRevision, bool eligible) noexcept
            : m_previous(recording)
        {
            recording = false;
            if (asset != Asset)
                return;

            const void* unclaimed = nullptr;
            if (!eligible || !mesh.IsValid() ||
                !owner.compare_exchange_strong(unclaimed, processor))
            {
                Reject("Unexpected Gorge mesh upload operation or generation");
                return;
            }
            evidence.mesh = mesh;
            evidence.sourceRevision = sourceRevision;
            recording = true;
        }

        ~UploadScope() { recording = m_previous; }
        UploadScope(const UploadScope&) = delete;
        UploadScope& operator=(const UploadScope&) = delete;

    private:
        bool m_previous;
    };

    template<typename T>
    T Take(std::span<const uint8>& bytes)
    {
        static_assert(std::endian::native == std::endian::little && std::is_trivially_copyable_v<T>);
        Require(bytes.size() >= sizeof(T), "Truncated Gorge cluster plan");
        T value{};
        std::memcpy(&value, bytes.data(), sizeof(T));
        bytes = bytes.subspan(sizeof(T));
        return value;
    }

    inline std::string Digest(std::span<const uint8> data)
    {
        return Hash::FormatSHA256Digest(Hash::ComputeSHA256(data.data(), data.size()));
    }

    inline void ReadPositions(RenderResourceHandle mesh, std::span<const uint8> source, uint32 stride)
    {
        static_assert(sizeof(Position) == 3 * sizeof(float));
        Require(evidence.positions.empty() && mesh == evidence.mesh && stride == sizeof(Position) &&
                source.size() == VertexCount * sizeof(Position) && Digest(source) == OriginalPositionSha,
                "Unexpected Gorge source vertex stream");
        evidence.positions.resize(VertexCount);
        std::memcpy(evidence.positions.data(), source.data(), source.size());
        for (const auto& p : evidence.positions)
            Require(std::all_of(p.begin(), p.end(), [](float x) { return std::isfinite(x); }),
                    "Gorge source position is non-finite");
    }

    inline void CheckUV(RenderResourceHandle mesh, std::span<const uint8> source, uint32 stride)
    {
        Require(mesh == evidence.mesh && !evidence.checkedUV && stride == 2 * sizeof(float) &&
                source.size() == VertexCount * stride, "Unexpected Gorge UV stream");
        while (!source.empty())
        {
            const auto uv = Take<std::array<float, 2>>(source);
            Require(std::isfinite(uv[0]) && std::isfinite(uv[1]) && uv[0] != -32768.f,
                    "Gorge UV contains a non-finite value or vegetation wind marker");
        }
        evidence.checkedUV = true;
    }

    inline std::vector<uint8> LoadPlan()
    {
        const auto path = AbsoluteEnvironmentPath(L"RVX_GORGE_CLUSTER_PLAN");
        Require(std::filesystem::is_regular_file(path), "Missing Gorge cluster plan file");
        const auto size = std::filesystem::file_size(path);
        Require(size >= 8 + sizeof(uint32) + 64 && size <= MaxPlanBytes, "Gorge plan size is out of range");
        std::vector<uint8> bytes(static_cast<size_t>(size));
        std::ifstream input(path, std::ios::binary);
        Require(input.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size())) &&
                input.peek() == std::char_traits<char>::eof() && !input.bad(), "Failed to read the entire Gorge plan");
        char expected[65]{};
        size_t length = 0;
        Require(getenv_s(&length, expected, sizeof(expected), "RVX_GORGE_CLUSTER_SHA256") == 0 &&
                length == sizeof(expected), "Missing expected Gorge plan digest");
        evidence.planSha = Digest(bytes);
        Require(evidence.planSha == expected, "Gorge cluster plan SHA-256 mismatch");
        return bytes;
    }

    inline std::vector<uint8> ReadCandidate(RenderResourceHandle mesh, std::span<const uint8> source, uint32 stride)
    {
        Require(mesh == evidence.mesh && stride == sizeof(uint32) && evidence.positions.size() == VertexCount &&
                evidence.checkedUV &&
                source.size() == IndexCount * sizeof(uint32) && Digest(source) == OriginalIndexSha,
                "Unexpected original Gorge index stream");

        const auto plan = LoadPlan();
        Require(std::memcmp(plan.data(), "RVXGCUT1", 8) == 0, "Invalid Gorge plan magic");
        auto cursor = std::span<const uint8>(plan).subspan(8);
        Require(Take<uint32>(cursor) == NodeCount &&
                Hash::FormatSHA256Digest(Take<Hash::SHA256Digest>(cursor)) == OriginalPositionSha &&
                Hash::FormatSHA256Digest(Take<Hash::SHA256Digest>(cursor)) == OriginalIndexSha,
                "Wrong Gorge position, index or node inventory");

        std::vector<uint32> original(IndexCount);
        std::memcpy(original.data(), source.data(), source.size());
        Require(std::all_of(original.begin(), original.end(), [](uint32 i) { return i < VertexCount; }),
                "Gorge original index exceeds source vertex count");

        std::vector<uint32> compact;
        compact.reserve(NodeCount * IndexCount);
        uint32 omissions = 0;
        for (auto& cut : evidence.cuts)
        {
            cut.node = Take<uint32>(cursor);
            Require(std::find(NodeIds.begin(), NodeIds.end(), cut.node) != NodeIds.end() &&
                    std::none_of(evidence.cuts.data(), &cut, [&](const Cut& item) { return item.node == cut.node; }),
                    "Unknown or duplicate Gorge plan node");
            const auto groups = Take<uint32>(cursor);
            Require(groups <= (TriangleCount + 127) / 128, "Too many omitted Gorge clusters");
            cut.transform = Take<decltype(cut.transform)>(cursor);
            Require(std::all_of(cut.transform.begin(), cut.transform.end(), [](float x) { return std::isfinite(x); }),
                    "Non-finite frozen transform");
            std::vector<uint8> omitted(TriangleCount);
            cut.omitted.reserve(groups);
            uint32 missing = 0;
            for (uint32 group = 0; group < groups; ++group)
            {
                const uint32 count = Take<uint32>(cursor);
                Require(count > 0 && count <= 128 && count < TriangleCount - missing, "Wrong omitted cluster size");
                auto& box = cut.omitted.emplace_back();
                for (uint32 t = 0; t < count; ++t)
                {
                    const uint32 ordinal = Take<uint32>(cursor);
                    Require(ordinal < omitted.size() && !omitted[ordinal], "Duplicate or out-of-range omitted triangle");
                    omitted[ordinal] = 1;
                    for (uint32 corner = 0; corner < 3; ++corner)
                        box.Include(evidence.positions[original[3 * ordinal + corner]]);
                }
                missing += count;
            }
            omissions += missing;
            if (!missing)
                continue;
            cut.first = static_cast<uint32>(compact.size());
            for (uint32 ordinal = 0; ordinal < TriangleCount; ++ordinal)
            {
                if (!omitted[ordinal])
                {
                    const auto first = original.begin() + 3 * ordinal;
                    compact.insert(compact.end(), first, first + 3);
                }
            }
            cut.count = static_cast<uint32>(compact.size()) - cut.first;
            Require(cut.count > 0 && cut.count == IndexCount - 3 * missing, "Wrong compacted Gorge index count");
        }
        Require(cursor.empty() && omissions != 0 && !compact.empty(), "Empty reduction or trailing bytes in Gorge plan");
        std::vector<Position>().swap(evidence.positions);
        std::vector<uint8> bytes(compact.size() * sizeof(uint32));
        std::memcpy(bytes.data(), compact.data(), bytes.size());
        evidence.bufferSha = Digest(bytes);
        return bytes;
    }

    inline void Publish(RenderResourceHandle mesh, uint64 sourceRevision, uint64 revision,
                        GPUCompletionPoint point, RHIBuffer* original) noexcept
    {
        if (error.load())
            return;
        if (published.load() || !point.value || point != evidence.completion || !revision ||
            mesh != evidence.mesh || sourceRevision != evidence.sourceRevision ||
            !original || original != evidence.original.Get() || !evidence.selected ||
            original == evidence.selected.Get() || !evidence.checkedUV || !evidence.positions.empty())
        {
            Reject("Committed Gorge index upload disagrees with its completion");
            return;
        }
        evidence.revision = revision;
        published.store(true, std::memory_order_release);
    }

    inline void DiscardIfOwned(const void* processor) noexcept
    {
        if (owner.load() != processor)
            return;
        published.store(false, std::memory_order_release);
        evidence = {};
        owner.store(nullptr);
    }
}
