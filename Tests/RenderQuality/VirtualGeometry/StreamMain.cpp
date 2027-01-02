#include "StreamCache.h"
#include "StreamGpu.h"
#include "StreamTypes.h"
#include "V2Revisit.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <type_traits>

namespace
{
    using namespace RVX;
    using namespace RVX::Test::Grid;
    namespace fs = std::filesystem;

    fs::path s_archive;
    fs::path s_route;
    fs::path s_result;
    RHIBackendType s_backend = RHIBackendType::None;
    std::string_view s_policy = "flat";
    std::string_view s_order;
    constexpr uint32 RVX_FRAMES = 420;

    template <typename T>
    T Read(std::istream& stream)
    {
        static_assert(std::endian::native == std::endian::little && std::is_trivially_copyable_v<T>);
        T value{};
        if (!stream.read(reinterpret_cast<char*>(&value), sizeof(T)))
            throw std::runtime_error("Incomplete camera route");
        return value;
    }

    struct TileBounds
    {
        std::array<float, 3> lo{}, hi{};
    };

    // Reconstitute one shared grid per original full-detail tile. Keep the
    // ordinary reference resident and outside the measured streaming pool.
    TimingGeometry Reference(const Archive& archive, std::vector<TileBounds>& bounds)
    {
        constexpr uint32 side = 513, cells = side - 1;
        if (archive.GroupCount() != 20u*256u)
            throw std::runtime_error("Timing requires the verified 20-tile sector");
        TimingGeometry geometry;
        geometry.indices.reserve(20u * cells * cells * 6);
        geometry.positions.resize(20u * side * side);
        for (uint32 tile = 0; tile < 20; ++tile)
        {
            const uint32 base = tile * side * side;
            std::vector<bool> written(side*side, false);
            const auto& first = archive.Get(tile*256, 0);
            TileBounds box{first.lower, first.upper};
            for (uint32 i = 0; i < 256; ++i)
            {
                const auto group = 256*tile + i;
                const auto& record = archive.Get(group, 0);
                const auto page = archive.Load(group, 0);
                for (size_t j = 0; j < 3; ++j)
                {
                    box.lo[j] = std::min(box.lo[j], record.lower[j]);
                    box.hi[j] = std::max(box.hi[j], record.upper[j]);
                }
                for (uint32 v = 0; v < page.positions.size(); ++v)
                {
                    const uint32 x = (i%16)*32 + v%33;
                    const uint32 z = (i/16)*32 + v/33;
                    const uint32 offset = z * side + x;
                    const auto& p = page.positions[v];
                    auto& dst = geometry.positions[base + offset];
                    if (p[0] != first.lower[0]+x/16.0f || p[2] != first.lower[2]+z/16.0f ||
                        (written[offset] && p != dst))
                        throw std::runtime_error("Timing input is not an exact shared grid");
                    dst = p;
                    written[offset] = true;
                }
            }
            if (!std::all_of(written.begin(), written.end(), [](bool value) { return value; }))
                throw std::runtime_error("Unfilled reference vertex");
            bounds.push_back(box);
            geometry.tiles.push_back({cells * cells * 6, static_cast<uint32>(geometry.indices.size()), 0});
            for (uint32 z = 0; z < cells; ++z)
                for (uint32 x = 0; x < cells; ++x)
                {
                    const uint32 a = base + z * side + x;
                    geometry.indices.insert(geometry.indices.end(), {a, a+side, a+1, a+1, a+side, a+side+1});
                }
        }
        return geometry;
    }

    bool Visible(const TileBounds& box, const std::array<float, 16>& matrix)
    {
        for (uint32 axis = 0; axis < 3; ++axis)
        {
            for (int sign : {1, -1})
            {
                double maximum = 0;
                for (uint32 j = 0; j < 4; ++j)
                {
                    const double plane = ((axis == 2 && sign == 1) ? 0.0 : matrix[12+j]) +
                        double(sign) * matrix[axis*4+j];
                    maximum += plane * (j == 3 ? 1.0 : (plane > 0 ? box.hi[j] : box.lo[j]));
                }
                if (maximum < -1.e-5)
                    return false;
            }
        }
        return true;
    }

    TEST(StreamingGeometry, PresentCompleteCuts)
    {
        std::ifstream route(s_route, std::ios::binary);
        const auto magic = Read<std::array<char, 8>>(route);
        ASSERT_EQ(std::string_view(magic.data(), magic.size()), "RVXFLOW1");
        const auto source = Read<Hash::SHA256Digest>(route);
        const auto index = Read<Hash::SHA256Digest>(route);
        Archive archive(s_archive, source, index);
        const uint32 groups = Read<uint32>(route);
        ASSERT_EQ(archive.GroupCount(), groups);
        ASSERT_EQ(Read<uint32>(route), RVX_FRAMES);
        const uint32 slots = Read<uint32>(route);
        const uint32 perFrame = Read<uint32>(route);
        ASSERT_GE(slots, 1u);
        ASSERT_LE(slots, 2048u);
        ASSERT_GE(perFrame, 1u);
        ASSERT_LE(perFrame, 128u);
        const bool preload = s_policy == "announced" || s_policy == "mismatch";
        const PoolLayout pool{slots, s_policy == "tiers" || s_policy == "hybrid" || preload};
        const uint64 geometryBytes = uint64(pool.VertexCount(groups))*12 + uint64(pool.IndexCount(groups))*2;
        ASSERT_LE(geometryBytes, 64ull*1024*1024);
        ASSERT_TRUE(fs::create_directory(s_result));
        std::ofstream log(s_result/"frames.csv");
        std::ofstream cuts(s_result/"feedback.bin", std::ios::binary);
        log << "tick,completion,triangles,uploads,detailBytes,rootBytes,resident,peak,queued,inFlight,"
               "published,evicted,rejected,stale,readBytes,uploadedBytes\n";
        const bool earlyExit = s_policy == "exit-one" || s_policy == "exit-two";
        const bool paired = s_policy == "serial-pair" || s_policy == "flight-pair" || earlyExit;
        const bool auditSlots = s_policy == "discard" || s_policy == "retain" || paired;
        std::ofstream flight;
        if (paired)
        {
            ASSERT_TRUE(s_order.empty());
            flight.open(s_result/"flight.csv");
            flight << "tick,frameSlot,completion,lastSubmitted,readyBeforeWait,waitNs\n";
            ASSERT_TRUE(flight);
        }
        std::ofstream publications;
        if (auditSlots)
        {
            publications.open(s_result/"publications.csv");
            publications << "tick,completion,epoch,group,level,vertexBase,firstIndex,indexCount\n";
            ASSERT_TRUE(publications);
        }
        StreamCache cache(archive, pool, perFrame, s_policy == "priority" || s_policy == "hybrid",
                          (s_policy == "retain" || paired) ? CutPolicy::RetainPublished : CutPolicy::Clear);
        StreamGpu gpu;
        ASSERT_NO_FATAL_FAILURE(gpu.Initialize(s_backend, groups, pool));
        std::vector<TileBounds> bounds;
        std::ofstream timing;
        if (!s_order.empty())
        {
            const auto geometry = Reference(archive, bounds);
            ASSERT_NO_FATAL_FAILURE(gpu.SetReference(geometry, s_order == "direct-first"));
            timing.open(s_result/"timing.csv");
            timing << "tick,tiles,frequency,bits,directStart,directEnd,streamStart,streamEnd,directTicks,streamTicks\n";
        }
        uint64 priorCompletion = 0;
        uint32 epoch = 0;
        const auto readCamera = [&](FrameInput& frame, uint32 tick)
        {
            SCOPED_TRACE(tick);
            frame.tick = Read<uint32>(route);
            ASSERT_EQ(frame.tick, tick);
            frame.cut = Read<uint32>(route) != 0;
            if (frame.cut)
                ++epoch;
            frame.readDepth = Read<uint32>(route) != 0;
            ASSERT_EQ(Read<uint32>(route), 0u);
            frame.clipRows = Read<std::array<float, 16>>(route);
            for (const float value : frame.clipRows)
                ASSERT_TRUE(std::isfinite(value));
            if (preload && tick == 300)
            {
                const auto bookmark = Read<std::array<float, 16>>(route);
                std::vector<uint8> levels(groups);
                ASSERT_TRUE(route.read(reinterpret_cast<char*>(levels.data()), groups));
                cache.Announce(331, bookmark, levels);
            }
            if (paired)
                ASSERT_TRUE((tick & 1u) || !frame.cut) << "Camera cut inside a paired table";
            for (uint32 i = 0; i < bounds.size(); ++i)
                if (Visible(bounds[i], frame.clipRows))
                    frame.visibleTiles.push_back(i);
        };

        const auto record = [&](const FrameInput& frame, const FrameOutput& output)
        {
            const uint32 tick = frame.tick;
            SCOPED_TRACE(tick);
            ASSERT_EQ(frame.groups.size(), groups);
            uint64 detailBytes = 0, rootBytes = 0;
            uint32 detailPages = 0;
            for (const auto& upload : frame.uploads)
            {
                const auto& record = archive.Get(upload.group, upload.level);
                if (upload.level == 3)
                    rootBytes += record.size;
                else
                {
                    detailBytes += record.size;
                    ++detailPages;
                }
            }
            ASSERT_EQ(rootBytes, tick == 1 ? uint64(groups)*(RVX_ROOT_VERTICES*12 + RVX_ROOT_INDICES*2) : 0u);
            ASSERT_LE(detailPages, perFrame);
            if (paired)
            {
                ASSERT_TRUE((tick & 1u) || frame.uploads.empty());
                flight << tick << ',' << output.frameSlot << ',' << output.completion << ','
                       << output.lastSubmitted << ',' << output.readyBeforeWait << ',' << output.waitNs << '\n';
                ASSERT_TRUE(flight);
            }
            if (!s_order.empty())
            {
                ASSERT_GT(output.frequency, 0u);
                ASSERT_GT(output.validBits, 0u);
                ASSERT_LE(output.validBits, 64u);
                ASSERT_GT(output.directTicks, 0u);
                ASSERT_GT(output.streamTicks, 0u);
                timing << tick << ',' << frame.visibleTiles.size() << ',' << output.frequency << ','
                       << output.validBits << ',' << output.directStart << ',' << output.directEnd << ','
                       << output.streamStart << ',' << output.streamEnd << ',' << output.directTicks << ','
                       << output.streamTicks << '\n';
                if (frame.readDepth)
                {
                    ASSERT_EQ(output.referenceDepth.size(), RVX_WIDTH*RVX_HEIGHT);
                    std::ofstream ref(s_result/(std::to_string(tick)+".full"), std::ios::binary);
                    ref.write(reinterpret_cast<const char*>(output.referenceDepth.data()),
                              static_cast<std::streamsize>(output.referenceDepth.size()*sizeof(float)));
                    ref.close();
                    ASSERT_TRUE(ref);
                }
            }
            ASSERT_EQ(output.feedback.size(), groups);
            ASSERT_GT(output.completion, priorCompletion);
            priorCompletion = output.completion;
            cache.Complete(frame, output);
            if (auditSlots)
            {
                for (const auto& upload : frame.uploads)
                {
                    if (upload.level == 3)
                        continue;
                    ASSERT_EQ(upload.requestEpoch, epoch);
                    publications << tick << ',' << output.completion << ',' << upload.requestEpoch << ','
                                 << upload.group << ',' << upload.level << ',' << upload.target.vertexBase << ','
                                 << upload.target.firstIndex << ',' << upload.target.indexCount << '\n';
                }
                ASSERT_TRUE(publications);
            }
            for (const auto& request : output.feedback)
            {
                cuts.put(static_cast<char>(request.wanted));
                cuts.put(static_cast<char>(request.selected));
            }
            const auto stats = cache.Stats();
            ASSERT_LE(stats.peakResident, pool.Capacity());
            log << tick << ',' << output.completion << ',' << output.triangles << ',' << detailPages
                << ',' << detailBytes << ',' << rootBytes << ',' << stats.resident << ',' << stats.peakResident
                << ',' << stats.queued << ',' << stats.inFlight << ',' << stats.published << ',' << stats.evicted
                << ',' << stats.rejected << ',' << stats.stale << ',' << stats.readBytes << ',' << stats.uploadedBytes
                << '\n';
            if (frame.readDepth)
            {
                ASSERT_EQ(output.depth.size(), RVX_WIDTH*RVX_HEIGHT);
                std::ofstream depth(s_result/(std::to_string(tick)+".d32"), std::ios::binary);
                depth.write(reinterpret_cast<const char*>(output.depth.data()),
                            static_cast<std::streamsize>(output.depth.size()*sizeof(float)));
                depth.close();
                ASSERT_TRUE(depth);
            }
            ASSERT_TRUE(log && cuts);
        };

        static_assert(RVX_FRAMES % 2u == 0);
        for (uint32 tick = 1; tick <= RVX_FRAMES; tick += paired ? 2u : 1u)
        {
            SCOPED_TRACE(tick);
            FrameInput first;
            FrameOutput output;
            ASSERT_NO_FATAL_FAILURE(readCamera(first, tick));
            cache.Prepare(first);
            if (!paired)
            {
                ASSERT_NO_FATAL_FAILURE(gpu.Execute(first, output));
                ASSERT_NO_FATAL_FAILURE(record(first, output));
                continue;
            }

            FrameInput next;
            ASSERT_NO_FATAL_FAILURE(readCamera(next, tick + 1));
            cache.AppendFollower(first, next);
            ASSERT_NO_FATAL_FAILURE(gpu.Submit(first));
            if (earlyExit)
            {
                ASSERT_EQ(tick, 1u);
                ASSERT_TRUE(first.readDepth && next.readDepth);
                if (s_policy == "exit-two")
                    ASSERT_NO_FATAL_FAILURE(gpu.Submit(next));
                return; // Exercise the same scope exit as a failed validation.
            }
            const bool defer = s_policy == "flight-pair";
            if (!defer)
                ASSERT_NO_FATAL_FAILURE(gpu.Collect(first, output));
            ASSERT_NO_FATAL_FAILURE(gpu.Submit(next));
            if (defer)
                ASSERT_NO_FATAL_FAILURE(gpu.Collect(first, output));
            FrameOutput follower;
            ASSERT_NO_FATAL_FAILURE(gpu.Collect(next, follower));
            ASSERT_NE(output.frameSlot, follower.frameSlot);
            ASSERT_EQ(output.lastSubmitted, defer ? tick + 1 : tick);
            ASSERT_EQ(follower.lastSubmitted, tick + 1);
            ASSERT_NO_FATAL_FAILURE(record(first, output));
            ASSERT_NO_FATAL_FAILURE(record(next, follower));
        }
        ASSERT_EQ(route.peek(), std::char_traits<char>::eof());
        ASSERT_NO_FATAL_FAILURE(gpu.Finish());
        log.close();
        if (paired)
        {
            flight.close();
            ASSERT_TRUE(flight);
        }
        if (auditSlots)
        {
            publications.close();
            ASSERT_TRUE(publications);
        }
        if (timing.is_open())
        {
            timing.close();
            ASSERT_TRUE(timing);
        }
        cuts.close();
        ASSERT_TRUE(log && cuts);
        std::cout << "RVX_STREAM_DONE " << RVX_FRAMES << ' ' << geometryBytes << '\n';
    }
}

int main(int argc, char** argv)
{
    if (argc > 1 && std::string_view(argv[1]) == "--v2-revisit")
        return RVX::Test::V2Revisit::Run(argc, argv);
    if (argc == 6 || argc == 7)
        s_policy = argv[5];
    if (argc == 7)
        s_order = argv[6];
    if ((argc < 5 || argc > 7) || (std::string_view(argv[1]) != "vulkan" && std::string_view(argv[1]) != "dx12") ||
        (argc == 7 && s_order != "direct-first" && s_order != "stream-first") ||
        (s_policy != "flat" && s_policy != "priority" && s_policy != "tiers" && s_policy != "hybrid" &&
         s_policy != "announced" && s_policy != "mismatch" && s_policy != "discard" && s_policy != "retain" &&
         s_policy != "serial-pair" && s_policy != "flight-pair" && s_policy != "exit-one" && s_policy != "exit-two"))
    {
        std::cerr << "Usage: RVXGeometryStreamingLab <vulkan|dx12> <archive> <route.bin> <new-directory> "
                     "[flat|priority|tiers|hybrid|announced|mismatch|discard|retain|serial-pair|flight-pair|exit-one|exit-two] "
                     "[direct-first|stream-first]\n";
        return 2;
    }
    s_backend = std::string_view(argv[1]) == "vulkan" ? RHIBackendType::Vulkan : RHIBackendType::DX12;
    s_archive = argv[2];
    s_route = argv[3];
    s_result = argv[4];
    int count = 1;
    char* args[] = {argv[0], nullptr};
    ::testing::InitGoogleTest(&count, args);
    GTEST_FLAG_SET(filter, "StreamingGeometry.PresentCompleteCuts");
    const int result = RUN_ALL_TESTS();
    const auto* suite = ::testing::UnitTest::GetInstance();
    return suite->successful_test_count() == 1 && suite->skipped_test_count() == 0 ? result : 1;
}
