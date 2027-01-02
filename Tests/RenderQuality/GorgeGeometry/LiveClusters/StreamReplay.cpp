// CPU-only replay of the checked, immutable V2 Gorge page directory.
#include "Core/Job/JobSystem.h"
#include "LiveAsset.h"
#include "Resource/Cooked/VirtualGeometryPageStream.h"

#include <nlohmann/json.hpp>
#include <windows.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <iostream>
#include <thread>

namespace RVX::GorgeLab::Live
{
    namespace
    {
        using Stream = Resource::VirtualGeometryPageStream;
        using Status = Resource::VirtualGeometryPageStatus;
        using Result = Resource::VirtualGeometryPageResult;
        using Clock = std::chrono::steady_clock;
        using Json = nlohmann::json;

        constexpr uint32 RVX_BATCH = 4;
        constexpr uint64 RVX_PAGE_BYTES = Resource::VirtualGeometryPageFormat::RVX_MAX_PAGE_BYTES;
        // Twelve cached pages, one externally pinned victim, four complete
        // reads with decoded triangles plus temporary source ordinals.
        constexpr RenderWorkBudgetLimits RVX_LIMITS{
            .io = RVX_BATCH * RVX_PAGE_BYTES,
            .decoded = (CpuSlots + 1) * RVX_PAGE_BYTES + RVX_BATCH * (RVX_PAGE_BYTES * 5 / 4)};

        void Check(bool ok, const char* message)
        {
            if (!ok)
                throw std::runtime_error(message);
        }

        Hash::SHA256Digest Pin(std::string_view text)
        {
            Hash::SHA256Digest result{};
            Check(text.size() == 2 * result.size(), "Invalid SHA-256 pin length");
            for (auto& value : result)
            {
                const auto parsed = std::from_chars(text.data(), text.data() + 2, value, 16);
                Check(parsed.ec == std::errc{} && parsed.ptr == text.data() + 2, "Malformed pin");
                text.remove_prefix(2);
            }
            return result;
        }

        uint64 Elapsed(Clock::time_point start)
        {
            return static_cast<uint64>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count());
        }

        uint64 ProcessCpuNs()
        {
            FILETIME creation{}, exitTime{}, kernel{}, user{};
            Check(GetProcessTimes(GetCurrentProcess(), &creation, &exitTime, &kernel, &user) != 0,
                  "Process CPU time unavailable");
            const auto units = [](FILETIME value)
            {
                return (uint64{value.dwHighDateTime} << 32) | value.dwLowDateTime;
            };
            return (units(kernel) + units(user)) * 100;
        }

        struct Measurement
        {
            uint64 wallNs = 0;
            uint64 emptyPolls = 0;
            uint64 waitNs = 0;
            uint32 highWater = 0;
        };

        std::vector<Result> ReadBatch(Stream& stream, uint32 first, uint32 count, Measurement& m)
        {
            std::vector<Result> batch(count);
            const auto start = Clock::now();
            for (uint32 i = 0; i < count; ++i)
            {
                auto& request = batch[i];
                request = stream.Request(first + i);
                Check(request.status == Status::Pending && !request.payload &&
                      request.ticket.pageIndex == first + i && request.ticket.requestId &&
                      request.ticket.generation && stream.IsCurrent(request.ticket), "Expected a cold request");
            }
            const auto queued = stream.GetStats().inFlight;
            Check(queued == count && queued <= RVX_BATCH, "Wrong in-flight count");
            m.highWater = (std::max)(m.highWater, queued);
            const auto wait = Clock::now();
            for (uint32 left = count; left;)
            {
                Result done;
                if (!stream.Poll(done))
                {
                    ++m.emptyPolls;
                    Check(Clock::now() - wait < std::chrono::seconds(10), "Page completion timeout");
                    std::this_thread::yield();
                    continue;
                }
                const uint32 index = done.ticket.pageIndex - first;
                Check(index < count && batch[index].status == Status::Pending &&
                      done.ticket == batch[index].ticket && done.status == Status::Ready && done.payload &&
                      stream.IsCurrent(done.ticket), "Wrong, repeated or incomplete page result");
                batch[index] = std::move(done);
                --left;
            }
            m.waitNs += Elapsed(wait);
            m.wallNs += Elapsed(start);
            return batch;
        }

        std::string Verify(const Result& result, const Resource::VirtualGeometryPage& page,
                           const std::vector<Triangle>& reference)
        {
            const auto& actual = result.payload->GetTriangles();
            Check(actual.size() == page.triangleCount && reference.size() == actual.size(),
                  "Wrong decoded triangle count");
            for (size_t i = 0; i < actual.size(); ++i)
                Check(actual[i].sourceTriangle == reference[i].ordinal &&
                      actual[i].indices == reference[i].indices, "Source ordinal or vertex index mismatch");
            static_assert(std::endian::native == std::endian::little);
            static_assert(sizeof(Resource::VirtualGeometryPageTriangle) == 16);
            const auto sha = Hash::ComputeSHA256(actual.data(), actual.size() * sizeof(actual[0]));
            Check(sha == page.digest, "Decoded triangle bytes differ from the pinned page");
            return Hash::FormatSHA256Digest(sha);
        }

        Json Timing(const Measurement& m)
        {
            return {{"wallNs", m.wallNs}, {"emptyPolls", m.emptyPolls},
                    {"pollLoopNs", m.waitNs}, {"maxOutstanding", m.highWater}};
        }
    }

    void Replay(const std::filesystem::path& path, Json& report)
    {
        const auto cpuStart = ProcessCpuNs();
        const auto start = Clock::now();
        auto budget = std::make_shared<RenderWorkBudget>(RVX_LIMITS);
        Stream stream(budget, CpuSlots, RVX_BATCH);
        CookedSource sync;
        const auto mesh = Pin(SourceSha);
        const auto directory = Pin(DirectorySha);
        std::string error;
        const auto opening = Clock::now();
        if (!stream.Open(path, mesh, directory, error))
            throw std::runtime_error(error);
        report["openNs"] = Elapsed(opening);
        Check(sync.Open(path), "Synchronous control rejected the archive");
        const auto archive = stream.GetArchive();
        const auto pages = archive->GetPages();
        Check(pages.size() == sync.Directory().size() && archive->GetClusterSize() == 128 &&
              sync.pages.size() == 38 && sync.pages.front().id == 245, "Unexpected Gorge directory");
        const auto victim = sync.pages.front().id;
        report["meshSha256"] = SourceSha;
        report["directorySha256"] = DirectorySha;
        report["archiveBytes"] = archive->GetArchiveSize();
        report["directoryBytes"] = archive->GetDirectorySize();
        report["pageCount"] = pages.size();
        report["clusterCount"] = archive->GetClusters().size();
        report["cpuSlots"] = CpuSlots;
        report["workers"] = JobSystem::Get().GetWorkerCount();
        report["ioLimit"] = RVX_LIMITS.io;
        report["decodedLimit"] = RVX_LIMITS.decoded;

        std::vector<Triangle> original;
        Result held;
        Measurement cold;
        uint64 triangles = 0, hotNs = 0, syncNs = 0, wallTriangles = 0;
        uint64 generation = 0;
        auto& records = report["coldPages"] = Json::array();
        for (uint32 first = 0; first < pages.size(); first += RVX_BATCH)
        {
            const auto n = (std::min)(RVX_BATCH, static_cast<uint32>(pages.size()) - first);
            const auto batch = ReadBatch(stream, first, n, cold);
            for (const auto& row : batch)
            {
                const auto id = row.ticket.pageIndex;
                const auto& page = pages[id];
                if (!generation)
                    generation = row.ticket.generation;
                Check(generation == row.ticket.generation, "Mixed stream generations");
                if (id == victim)
                    held = row;
                const auto hotStart = Clock::now();
                const auto hot = stream.Request(id);
                hotNs += Elapsed(hotStart);
                Check(hot.status == Status::Ready && hot.ticket == row.ticket && hot.payload == row.payload,
                      "Hot lookup did not return the same immutable payload");
                const auto syncStart = Clock::now();
                Check(sync.Acquire(id, original), "Synchronous page unavailable");
                syncNs += Elapsed(syncStart);
                const auto digest = Verify(row, page, original);
                records.push_back({{"page", id}, {"mesh", page.meshIndex}, {"triangles", page.triangleCount},
                                   {"requestId", row.ticket.requestId}, {"sha256", digest}});
                triangles += original.size();
                if (page.meshIndex == 211)
                    wallTriangles += original.size();
            }
        }
        const auto sweep = stream.GetStats();
        const auto pressure = budget->GetSnapshot();
        Check(held.payload && !stream.IsCurrent(held.ticket) && sweep.residentPages == CpuSlots &&
              sweep.submitted == pages.size() && sweep.hits == pages.size() &&
              sweep.published == pages.size() && sweep.evicted + CpuSlots == pages.size() &&
              pressure.activeLeases == CpuSlots + 1 && !pressure.used.io && wallTriangles == SourceTriangles,
              "Missing real eviction, external pin or full cold coverage");
        report["cold"] = Timing(cold);
        report["triangleCount"] = triangles;
        report["wallTriangleCount"] = wallTriangles;
        report["firstGeneration"] = generation;
        report["hotWallNs"] = hotNs;
        report["syncControlWallNs"] = syncNs;
        report["sweepHits"] = sweep.hits;
        report["sweepEvictions"] = sweep.evicted;
        report["sweepPeakIo"] = pressure.peak.io;
        report["sweepPeakDecoded"] = pressure.peak.decoded;

        // Stop admission once via a competing class and once via zero IO.
        // Neither denial may perturb the LRU or consume the old pinned payload.
        RenderWorkLease sibling;
        Check(budget->TryAcquire(RenderWorkClass::Lighting, {.io = RVX_LIMITS.io}, sibling) ==
                  RenderBudgetResult::Accepted && stream.Request(victim).status == Status::Busy,
              "Shared pressure failed to defer admission");
        sibling.Reset();
        budget->SetLimits({.io = 0, .decoded = RVX_LIMITS.decoded});
        Check(stream.Request(victim).status == Status::TooLarge && stream.GetStats().submitted == sweep.submitted &&
              stream.GetStats().evicted == sweep.evicted && stream.GetStats().residentPages == CpuSlots &&
              budget->GetSnapshot().used == pressure.used, "Paused stream changed residency or budget");
        Check(sync.Acquire(victim, original), "Missing control for the evicted page");
        const auto preserved = Verify(held, pages[victim], original);
        report["pause"] = {{"busy", true}, {"tooLarge", true}, {"heldSha256", preserved},
                           {"decodedBytes", pressure.used.decoded}, {"leases", pressure.activeLeases}};
        budget->SetLimits(RVX_LIMITS);

        Measurement replay, fresh;
        auto revisit = ReadBatch(stream, victim, 1, replay).front();
        Check(revisit.ticket.generation == generation && revisit.ticket.requestId != held.ticket.requestId &&
              revisit.payload != held.payload && Verify(revisit, pages[victim], original) == preserved,
              "Revisit was not an independent matching read");
        report["revisit"] = Timing(replay);
        report["revisit"]["requestId"] = revisit.ticket.requestId;
        if (!stream.Open(path, mesh, directory, error))
            throw std::runtime_error(error);
        Check(!stream.IsCurrent(revisit.ticket) && !stream.GetStats().residentPages &&
              budget->GetSnapshot().activeLeases == 2, "Reopen inherited a cached page");
        auto reopened = ReadBatch(stream, victim, 1, fresh).front();
        Check(reopened.ticket.generation != generation && reopened.payload != revisit.payload &&
              Verify(reopened, pages[victim], original) == preserved, "Reopen reused stale history");
        report["reopened"] = Timing(fresh);
        report["reopened"]["generation"] = reopened.ticket.generation;
        report["reopened"]["requestId"] = reopened.ticket.requestId;
        report["victim"] = victim;
        const auto peak = budget->GetSnapshot();
        report["peakIo"] = peak.peak.io;
        report["peakDecoded"] = peak.peak.decoded;
        report["pinsBeforeStop"] = peak.activeLeases;
        stream.Stop();
        sync.Close();
        const auto stats = stream.GetStats();
        Check(!stats.inFlight && !stats.residentPages && !stats.cancelled && !stats.stale && !stats.unavailable &&
              !stats.corrupt && stats.submitted == pages.size()+2 && stats.published == stats.submitted &&
              stats.hits == pages.size() && stats.evicted == sweep.evicted+1 &&
              budget->GetSnapshot().activeLeases == 3, "Incomplete stop or invalid page accounting");
        report["published"] = stats.published;
        report["evicted"] = stats.evicted;
        report["heldAfterStop"] = budget->GetSnapshot().used.decoded;
        Check(Verify(held, pages[victim], original) == preserved, "Held CPU copy invalid after stop");
        held = {};
        revisit = {};
        reopened = {};
        const auto final = budget->GetSnapshot();
        Check(final.activeLeases == 0 && final.used == RenderWorkBytes{}, "Payload charge leaked after shutdown");
        report["finalLeases"] = final.activeLeases;
        report["finalIo"] = final.used.io;
        report["finalDecoded"] = final.used.decoded;
        report["replayWallNs"] = Elapsed(start);
        report["replayProcessCpuNs"] = ProcessCpuNs() - cpuStart;
    }
}

int main(int argc, char** argv)
{
    using namespace RVX;
    nlohmann::json report{{"passed", false}};
    try
    {
        if (argc != 2)
            throw std::runtime_error("Expected a read-only geometry.rvpages path");
        JobSystem::Get().Initialize(2);
        GorgeLab::Live::Replay(argv[1], report);
        JobSystem::Get().Shutdown();
        report["passed"] = true;
    }
    catch (const std::exception& failure)
    {
        JobSystem::Get().Shutdown();
        report["failure"] = failure.what();
    }
    std::cout << "RVX_PAGE_REPLAY " << report.dump() << '\n';
    return report["passed"].get<bool>() ? 0 : 1;
}
