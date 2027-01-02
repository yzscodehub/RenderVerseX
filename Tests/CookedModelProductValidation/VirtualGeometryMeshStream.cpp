#include "Core/Hash/SHA256.h"
#include "Core/Job/JobSystem.h"
#include "Resource/Cooked/VirtualGeometryMeshStream.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace
{
    using namespace RVX;
    using namespace RVX::Resource;
    namespace Format = VirtualGeometryPageFormat;
    using State = VirtualGeometryMeshState;
    using Status = VirtualGeometryPageStatus;
    using Bytes = std::vector<uint8>;

    constexpr uint64 RVX_OUTPUT_BYTES =
        4 * sizeof(VirtualGeometryUploadLeaf) + 6 * sizeof(VirtualGeometryUploadTriangle);

    class Pool final
    {
    public:
        Pool()
        {
            if (!JobSystem::Get().IsInitialized())
            {
                JobSystem::Get().Initialize(2);
                m_owner = true;
            }
        }

        ~Pool()
        {
            if (m_owner)
                JobSystem::Get().Shutdown();
        }

    private:
        bool m_owner = false;
    };

    enum class Layout : uint8 { Normal, Duplicate, TwoSections, BadPayload };

    void Word(Bytes& bytes, size_t at, uint32 value)
    {
        for (unsigned i = 0; i < 4; ++i)
            bytes.at(at + i) = static_cast<uint8>(value >> (8u * i));
    }

    // A valid tiny V2 directory with one unrelated mesh followed by three
    // pages of mesh 1. The second page starts at global cluster 3, local leaf 2.
    class ArchiveFixture final
    {
    public:
        VirtualGeometryStreamDesc desc;
        std::shared_ptr<RenderWorkBudget> budget = std::make_shared<RenderWorkBudget>();
        std::string error;

        ~ArchiveFixture()
        {
            std::error_code ignored;
            if (!m_root.empty())
            {
                std::filesystem::remove(desc.path, ignored);
                std::filesystem::remove(m_root, ignored);
            }
        }

        bool Write(Layout layout = Layout::Normal)
        {
            if (m_root.empty())
            {
                const auto root = std::filesystem::temp_directory_path() /
                    ("rvx_mesh_stream_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
                if (!std::filesystem::create_directory(root))
                    return false;
                m_root = root;
                desc.path = root / "geometry.rvpages";
            }
            desc.source = {Hash::ComputeSHA256("model"), Hash::ComputeSHA256("mesh"), 1};
            desc.maxResidentPages = 1;
            desc.maxInFlight = 3;
            constexpr uint32 table = Format::RVX_HEADER_BYTES;
            constexpr uint32 leaves = table + 4u * Format::RVX_PAGE_RECORD_BYTES;
            constexpr uint32 data = leaves + 5u * Format::RVX_CLUSTER_BYTES;
            constexpr uint32 size = data + 7u * Format::RVX_TRIANGLE_BYTES;
            Bytes bytes(size);
            std::copy(Format::RVX_MAGIC.begin(), Format::RVX_MAGIC.end(), bytes.begin());
            Word(bytes, 8, Format::RVX_VERSION);
            Word(bytes, 12, table);
            Word(bytes, 16, Format::RVX_MAX_PAGE_BYTES);
            Word(bytes, 20, 128);
            Word(bytes, 24, 4);
            Word(bytes, 28, 5);
            Word(bytes, 32, 7);
            Word(bytes, 36, 2);
            Word(bytes, 40, data);
            Word(bytes, 48, size);
            std::copy(desc.source.meshDigest.begin(), desc.source.meshDigest.end(), bytes.begin() + 56);

            constexpr std::array<uint32, 5> firstLeaf{0, 1, 3, 4, 5};
            constexpr std::array<uint32, 6> firstTriangle{0, 1, 2, 4, 5, 7};
            std::array<uint32, 7> order{0, 5, 1, 3, 0, 4, 2};
            if (layout == Layout::Duplicate)
                order[4] = 1; // Valid within its own page, repeated across pages.
            if (layout == Layout::TwoSections)
                order = {0, 0, 1, 2, 3, 4, 5};
            for (uint32 i = 0; i < 4; ++i)
            {
                const uint32 page = table + i * Format::RVX_PAGE_RECORD_BYTES;
                const uint32 mesh = i ? 1u : 0u;
                const uint32 section = layout == Layout::TwoSections && i == 3 ? 1u : 0u;
                const uint32 count = i == 0 ? 1u : layout == Layout::TwoSections ? (section ? 2u : 4u) : 6u;
                const uint32 begin = firstTriangle[firstLeaf[i]];
                const uint32 end = firstTriangle[firstLeaf[i + 1]];
                const uint32 offset = data + begin * Format::RVX_TRIANGLE_BYTES;
                const uint32 length = (end - begin) * Format::RVX_TRIANGLE_BYTES;
                Word(bytes, page, mesh);
                Word(bytes, page + 4, section);
                Word(bytes, page + 8, 7);
                Word(bytes, page + 12, firstLeaf[i]);
                Word(bytes, page + 16, firstLeaf[i + 1] - firstLeaf[i]);
                Word(bytes, page + 20, 18);
                Word(bytes, page + 24, section ? 4u : 0u);
                Word(bytes, page + 28, count);
                Word(bytes, page + 32, offset);
                Word(bytes, page + 40, length);
                Word(bytes, page + 44, end - begin);
                for (uint32 j = firstLeaf[i]; j < firstLeaf[i + 1]; ++j)
                {
                    const uint32 leaf = leaves + j * Format::RVX_CLUSTER_BYTES;
                    Word(bytes, leaf, mesh);
                    Word(bytes, leaf + 4, section);
                    Word(bytes, leaf + 8, 7);
                    Word(bytes, leaf + 12, firstTriangle[j]);
                    Word(bytes, leaf + 16, firstTriangle[j + 1] - firstTriangle[j]);
                    Word(bytes, leaf + 32, std::bit_cast<uint32>(static_cast<float>(j + 1)));
                }
                for (uint32 j = begin; j < end; ++j)
                {
                    const uint32 triangle = data + j * Format::RVX_TRIANGLE_BYTES;
                    const uint32 vertex = order[j] * 3;
                    Word(bytes, triangle, order[j]);
                    Word(bytes, triangle + 4, vertex + 2);
                    Word(bytes, triangle + 8, vertex);
                    Word(bytes, triangle + 12, vertex + 1);
                }
                const auto digest = Hash::ComputeSHA256(bytes.data() + offset, length);
                std::copy(digest.begin(), digest.end(), bytes.begin() + page + 48);
            }
            desc.directoryDigest = Hash::ComputeSHA256(bytes.data(), data);
            std::copy(desc.directoryDigest.begin(), desc.directoryDigest.end(),
                      bytes.begin() + Format::RVX_DIRECTORY_HASH_OFFSET);
            if (layout == Layout::BadPayload)
                bytes.back() ^= 1u;
            std::ofstream file(desc.path, std::ios::binary | std::ios::trunc);
            file.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
            file.close();
            return static_cast<bool>(file);
        }

    private:
        std::filesystem::path m_root;
    };

    State Finish(VirtualGeometryMeshStream& stream)
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < deadline)
        {
            const auto state = stream.Pump();
            if (state != State::Streaming)
                return state;
            std::this_thread::yield();
        }
        ADD_FAILURE() << "Mesh stream did not reach a terminal state";
        return stream.GetState();
    }

    TEST(CookedModelProductValidation, VirtualGeometryMeshStreamScattersBySourceAcrossEviction)
    {
        Pool pool;
        ArchiveFixture f;
        ASSERT_TRUE(f.Write());
        VirtualGeometryMeshStream stream;
        ASSERT_TRUE(stream.Open(f.budget, f.desc, f.error)) << f.error;
        EXPECT_EQ(stream.GetPageStats().submitted, 0u);
        EXPECT_EQ(f.budget->GetSnapshot().used.decoded, 0u);
        EXPECT_EQ(stream.Pump(), State::Streaming);
        EXPECT_EQ(stream.GetReady(f.desc.source), nullptr);
        ASSERT_EQ(Finish(stream), State::Ready);
        const auto* result = stream.GetReady(f.desc.source);
        ASSERT_NE(result, nullptr);
        const auto& meta = result->metadata;
        EXPECT_EQ(meta.meshDigest, f.desc.source.meshDigest);
        EXPECT_EQ(meta.modelDigest, f.desc.source.modelDigest);
        EXPECT_EQ(meta.directoryDigest, f.desc.directoryDigest);
        EXPECT_EQ(meta.meshIndex, 1u);
        EXPECT_EQ(meta.materialId, 7u);
        EXPECT_NE(meta.streamGeneration, 0u);
        EXPECT_EQ(meta.firstPage, 1u);
        EXPECT_EQ(meta.pageCount, 3u);
        EXPECT_EQ(meta.leaves.size, 0u);
        EXPECT_EQ(meta.triangles.size, 0u);
        ASSERT_EQ(result->leaves.size(), 4u);
        ASSERT_EQ(result->triangles.size(), 6u);
        constexpr std::array<uint32, 4> pageIds{1, 1, 2, 3};
        constexpr std::array<uint32, 4> counts{1, 2, 1, 2};
        for (uint32 i = 0; i < 4; ++i)
        {
            EXPECT_EQ(result->leaves[i].pageIndex, pageIds[i]);
            EXPECT_EQ(result->leaves[i].triangleCount, counts[i]);
            EXPECT_EQ(result->leaves[i].boundsMax[0], static_cast<float>(i + 2));
        }
        constexpr std::array<uint32, 6> expected{2, 1, 3, 1, 3, 0};
        for (uint32 i = 0; i < 6; ++i)
        {
            EXPECT_EQ(result->triangles[i].indices, (std::array<uint32, 3>{3 * i + 2, 3 * i, 3 * i + 1}));
            EXPECT_EQ(result->triangles[i].leafIndex, expected[i]);
        }
        EXPECT_EQ(stream.GetPageStats().published, 3u);
        EXPECT_EQ(stream.GetPageStats().evicted, 3u);
        EXPECT_EQ(f.budget->GetSnapshot().used.decoded, RVX_OUTPUT_BYTES);
        auto wrong = f.desc.source;
        ++wrong.meshIndex;
        EXPECT_EQ(stream.GetReady(wrong), nullptr);
        wrong = f.desc.source;
        wrong.modelDigest[0] ^= 1u;
        EXPECT_EQ(stream.GetReady(wrong), nullptr);
        wrong = f.desc.source;
        wrong.meshDigest[0] ^= 1u;
        EXPECT_EQ(stream.GetReady(wrong), nullptr);
        f.budget->Invalidate();
        EXPECT_EQ(stream.GetReady(f.desc.source), nullptr);
        EXPECT_EQ(stream.GetState(), State::Fallback);
        EXPECT_EQ(stream.Pump(), State::Fallback);
        EXPECT_EQ(stream.GetLastStatus(), Status::Stale);
        stream.Stop();
        EXPECT_EQ(f.budget->GetSnapshot().activeLeases, 0u);
    }

    TEST(CookedModelProductValidation, VirtualGeometryMeshStreamRejectsBadIdentityOrSplitMesh)
    {
        ArchiveFixture f;
        ASSERT_TRUE(f.Write());
        VirtualGeometryMeshStream stream;
        for (int i = 0; i < 6; ++i)
        {
            auto bad = f.desc;
            if (i == 0) bad.directoryDigest[0] ^= 1u;
            if (i == 1) bad.source.meshDigest[0] ^= 1u;
            if (i == 2) bad.source.meshIndex = 2;
            if (i == 3) bad.source.modelDigest = {};
            if (i == 4) bad.maxResidentPages = 0;
            if (i == 5) bad.path += ".missing";
            EXPECT_FALSE(stream.Open(f.budget, bad, f.error));
            EXPECT_FALSE(f.error.empty());
            EXPECT_EQ(stream.GetState(), State::Fallback);
            EXPECT_EQ(stream.GetReady(f.desc.source), nullptr);
            stream.Stop();
        }
        ASSERT_TRUE(f.Write(Layout::TwoSections));
        VirtualGeometryPageArchive valid;
        ASSERT_TRUE(VirtualGeometryPageArchive::Open(
            f.desc.path, f.desc.source.meshDigest, f.desc.directoryDigest, valid, f.error)) << f.error;
        EXPECT_FALSE(stream.Open(f.budget, f.desc, f.error));
        EXPECT_EQ(stream.GetState(), State::Fallback);
        EXPECT_EQ(stream.GetPageStats().submitted, 0u);
    }

    TEST(CookedModelProductValidation, VirtualGeometryMeshStreamRejectsCorruptionAndCrossPageDuplicates)
    {
        Pool pool;
        ArchiveFixture f;
        VirtualGeometryMeshStream stream;
        for (const auto layout : {Layout::Duplicate, Layout::BadPayload})
        {
            ASSERT_TRUE(f.Write(layout));
            ASSERT_TRUE(stream.Open(f.budget, f.desc, f.error)) << f.error;
            ASSERT_EQ(Finish(stream), State::Fallback);
            EXPECT_EQ(stream.GetLastStatus(), Status::Corrupt);
            EXPECT_EQ(stream.GetReady(f.desc.source), nullptr);
            stream.Stop();
            EXPECT_EQ(f.budget->GetSnapshot().activeLeases, 0u);
        }
    }

    TEST(CookedModelProductValidation, VirtualGeometryMeshStreamCancelOnlyDrainsTheFirstOfThreePages)
    {
        Pool pool;
        ArchiveFixture f;
        ASSERT_TRUE(f.Write());
        f.desc.maxInFlight = 1;
        VirtualGeometryMeshStream stream;
        ASSERT_TRUE(stream.Open(f.budget, f.desc, f.error)) << f.error;
        ASSERT_EQ(stream.Pump(), State::Streaming);
        ASSERT_EQ(stream.GetPageStats().submitted, 1u);
        ASSERT_EQ(stream.GetPageStats().inFlight, 1u);
        stream.Cancel();
        stream.Cancel();
        EXPECT_EQ(stream.GetState(), State::Fallback);
        EXPECT_EQ(stream.GetLastStatus(), Status::Cancelled);
        EXPECT_EQ(stream.GetReady(f.desc.source), nullptr);
        // The output lease is gone even when the worker still owns its page.
        EXPECT_LT(f.budget->GetSnapshot().used.decoded, RVX_OUTPUT_BYTES);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        do
        {
            ASSERT_EQ(stream.Pump(), State::Fallback);
            ASSERT_EQ(stream.GetPageStats().submitted, 1u);
            std::this_thread::yield();
        } while (stream.GetPageStats().inFlight && std::chrono::steady_clock::now() < deadline);
        ASSERT_EQ(stream.GetPageStats().inFlight, 0u);
        for (int i = 0; i < 4; ++i)
        {
            EXPECT_EQ(stream.Pump(), State::Fallback);
            EXPECT_EQ(stream.GetPageStats().submitted, 1u);
            EXPECT_EQ(stream.GetPageStats().published, 0u);
            EXPECT_EQ(stream.GetReady(f.desc.source), nullptr);
        }
        EXPECT_EQ(f.budget->GetSnapshot().activeLeases, 0u);
        stream.Stop();
        stream.Cancel();
        EXPECT_EQ(stream.GetState(), State::Closed);

        ASSERT_TRUE(stream.Open(f.budget, f.desc, f.error)) << f.error;
        ASSERT_EQ(Finish(stream), State::Ready);
        ASSERT_NE(stream.GetReady(f.desc.source), nullptr);
        stream.Cancel();
        EXPECT_EQ(stream.Pump(), State::Fallback);
        EXPECT_EQ(stream.GetReady(f.desc.source), nullptr);
        EXPECT_EQ(f.budget->GetSnapshot().activeLeases, 0u);
    }

    TEST(CookedModelProductValidation, VirtualGeometryMeshStreamStopsCancelsAndRejectsStaleEpoch)
    {
        Pool pool;
        ArchiveFixture f;
        ASSERT_TRUE(f.Write());
        VirtualGeometryMeshStream stream;
        ASSERT_TRUE(stream.Open(f.budget, f.desc, f.error)) << f.error;
        ASSERT_EQ(stream.Pump(), State::Streaming);
        ASSERT_GT(stream.GetPageStats().submitted, 0u);
        stream.Stop();
        EXPECT_EQ(stream.Pump(), State::Closed);
        EXPECT_EQ(stream.GetReady(f.desc.source), nullptr);
        EXPECT_EQ(f.budget->GetSnapshot().activeLeases, 0u);

        ASSERT_TRUE(stream.Open(f.budget, f.desc, f.error)) << f.error;
        ASSERT_EQ(stream.Pump(), State::Streaming);
        f.budget->Invalidate();
        EXPECT_EQ(stream.Pump(), State::Fallback);
        EXPECT_EQ(stream.GetReady(f.desc.source), nullptr);
        EXPECT_EQ(stream.GetLastStatus(), Status::Stale);
        stream.Stop();
        ASSERT_TRUE(stream.Open(f.budget, f.desc, f.error)) << f.error;
        ASSERT_EQ(Finish(stream), State::Ready);
        const auto* ready = stream.GetReady(f.desc.source);
        ASSERT_NE(ready, nullptr);
        const auto generation = ready->metadata.streamGeneration;
        stream.Stop();
        ASSERT_TRUE(stream.Open(f.budget, f.desc, f.error)) << f.error;
        ASSERT_EQ(Finish(stream), State::Ready);
        ASSERT_NE(stream.GetReady(f.desc.source), nullptr);
        EXPECT_NE(stream.GetReady(f.desc.source)->metadata.streamGeneration, generation);
    }

    TEST(CookedModelProductValidation, VirtualGeometryMeshStreamBoundsDecodedChargesAndBusyRetries)
    {
        Pool pool;
        ArchiveFixture f;
        ASSERT_TRUE(f.Write());
        VirtualGeometryMeshStream stream;
        for (const uint64 bytes : {RVX_OUTPUT_BYTES - 1, RVX_OUTPUT_BYTES + 1})
        {
            f.budget->SetLimits({.decoded = bytes});
            ASSERT_TRUE(stream.Open(f.budget, f.desc, f.error)) << f.error;
            for (unsigned i = 0; i < 16 && stream.GetState() == State::Streaming; ++i)
                static_cast<void>(stream.Pump());
            EXPECT_EQ(stream.GetState(), State::Fallback);
            EXPECT_EQ(stream.GetLastStatus(), bytes < RVX_OUTPUT_BYTES ? Status::TooLarge : Status::Busy);
            EXPECT_EQ(stream.GetPageStats().submitted, 0u);
            EXPECT_EQ(f.budget->GetSnapshot().used.decoded, 0u);
            stream.Stop();
        }
        // Enough for output plus one largest page, including its ordinal scratch.
        constexpr uint64 limit = RVX_OUTPUT_BYTES + 3 * (sizeof(VirtualGeometryPageTriangle) + sizeof(uint32));
        f.budget->SetLimits({.decoded = limit});
        ASSERT_TRUE(stream.Open(f.budget, f.desc, f.error)) << f.error;
        ASSERT_EQ(Finish(stream), State::Ready);
        EXPECT_LE(f.budget->GetSnapshot().peak.decoded, limit);
        EXPECT_EQ(f.budget->GetSnapshot().used.decoded, RVX_OUTPUT_BYTES);
        stream.Stop();
        EXPECT_EQ(f.budget->GetSnapshot().activeLeases, 0u);
    }

    TEST(CookedModelProductValidation, VirtualGeometryMeshStreamNeverReadsInlineWithoutWorkers)
    {
        ASSERT_FALSE(JobSystem::Get().IsInitialized());
        ArchiveFixture f;
        ASSERT_TRUE(f.Write());
        VirtualGeometryMeshStream stream;
        ASSERT_TRUE(stream.Open(f.budget, f.desc, f.error)) << f.error;
        EXPECT_EQ(stream.Pump(), State::Fallback);
        EXPECT_EQ(stream.GetLastStatus(), Status::NoWorkers);
        EXPECT_EQ(stream.GetPageStats().submitted, 0u);
        EXPECT_EQ(f.budget->GetSnapshot().activeLeases, 0u);
    }
}
