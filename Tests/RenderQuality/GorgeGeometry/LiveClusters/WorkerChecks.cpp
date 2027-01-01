#include "LiveAsset.h"
#include "LiveReport.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>

namespace RVX::GorgeLab::Live
{
    namespace
    {
        // The physical order intentionally reverses the original ordinals.
        struct Fixture final : ISource
        {
            uint32 bad = NoPage;
            uint32 duplicate = NoPage;
            uint32 attempts = 0;
            std::vector<uint32> lru;
            uint32 quarantined = NoPage;
            bool closed = false;

            explicit Fixture(uint32 keep)
            {
                for (uint32 i = 0; i < LeafCount; ++i)
                {
                    auto& b = boxes.emplace_back();
                    const float x = i < keep ? 0.f : 3.f;
                    b.low = {x,0.f,.1f};
                    b.high = {x+.1f,.1f,.2f};
                }
                for (uint32 i = 0; i < LeafCount; i += 32)
                {
                    const auto count = (std::min)(32u,LeafCount-i);
                    pages.push_back({245u+i/32u,i,count,count*Walk::LeafTriangles*16u});
                }
            }

            PageState GetResidency(uint32 id) const override
            {
                if (closed || id < 245u || id > 282u)
                    return PageState::Invalid;
                if (id == quarantined)
                    return PageState::Quarantined;
                return std::find(lru.begin(), lru.end(), id) != lru.end()
                    ? PageState::Resident : PageState::Missing;
            }

            uint64 ResidentBytes() const override
            {
                uint64 bytes = 0;
                for (const auto id : lru)
                    bytes += pages.at(id-245).bytes;
                return bytes;
            }

            void Close() noexcept override
            {
                closed = true;
                lru.clear();
            }

            bool Acquire(uint32 id, std::vector<Triangle>& result) override
            {
                result.clear();
                const auto state = GetResidency(id);
                if (state == PageState::Invalid || state == PageState::Quarantined)
                    return false;
                if (state == PageState::Missing)
                {
                    ++attempts;
                    if (id == bad)
                    {
                        quarantined = id;
                        return false;
                    }
                    if (lru.size() == CpuSlots)
                        lru.erase(lru.begin());
                }
                else
                    lru.erase(std::find(lru.begin(), lru.end(), id));
                lru.push_back(id);
                // The fixture stores IDs only. Regenerate the borrowed page.
                const auto& page = pages.at(id-245);
                for (uint32 i = 0; i < page.leafCount*Walk::LeafTriangles; ++i)
                {
                    const uint32 ordinal = IndexDetail::TriangleCount - 1 - page.firstLeaf*Walk::LeafTriangles - i;
                    result.push_back({ordinal, {ordinal%IndexDetail::VertexCount,0u,1u}});
                }
                if (id==duplicate)
                    result.back() = result.front();
                return true;
            }
        };

        void Exercise()
        {
            Request camera;
            camera.generation = 1;
            camera.visible = {{66,Mat4(1.f)}};
            Fixture small(37);
            Worker worker;
            const auto cold = worker.Run(small,camera);
            const auto hot = worker.Run(small,camera);
            Require(cold.reads == std::vector<uint32>{245,246} && hot.hits==cold.reads &&
                    hot.reads.empty() && small.attempts==2 && cold.payload.digest==hot.payload.digest,
                    "Bad sparse demand or hot reads");
            const uint32 count = 37*Walk::LeafTriangles;
            Require(cold.payload.buffer.size()==count*12 && cold.omissions.size()==1, "Wrong compact range");
            auto view = std::span<const uint8>(cold.payload.buffer);
            for (uint32 i=0; i<count; ++i)
            {
                const auto tri = IndexDetail::Take<std::array<uint32,3>>(view);
                Require(tri[0] == (IndexDetail::TriangleCount-count+i)%IndexDetail::VertexCount &&
                        tri[1]==0 && tri[2]==1, "Compaction reordered the source");
            }
            Fixture large(720);
            const auto first = worker.Run(large,camera);
            const auto second = worker.Run(large,camera);
            Require(first.hits.empty() && first.demand.size()==23 && first.cacheBytes==CpuSlots*65536u &&
                    second.hits.size()==CpuSlots && second.reads.size()==11 &&
                    second.payload.digest==first.payload.digest, "Bounded LRU did not retain the newest pages");
            Fixture broken(37);
            broken.bad=245;
            const auto rejected = worker.Run(broken,camera);
            const auto retry = worker.Run(broken,camera);
            Require(rejected.failed==std::vector<uint32>{245} && rejected.payload.buffer.empty() &&
                    retry.failed==rejected.failed && retry.reads.empty() && retry.hits==std::vector<uint32>{246} &&
                    retry.payload.cuts.empty() && broken.attempts==2, "Damaged page was used or repeatedly requested");
            Fixture limited(720);
            limited.pageBudget = CpuSlots;
            const auto refused = worker.Run(limited,camera);
            Require(refused.demand.empty() && refused.payload.cuts.empty() && limited.attempts == 0,
                    "Partial instance admitted beyond page budget");
            constexpr std::array<Option,3> alternatives{{{66,100,3},{68,80,12},{70,55,4}}};
            Require(ChooseRanges(alternatives,2)==6 && ChooseRanges(alternatives,4)==7,
                    "Shared page accounting lost a higher-saving subset");
            Fixture duplicate(37);
            duplicate.duplicate=246;
            Require(worker.Run(duplicate,camera).failed==std::vector<uint32>{246}, "Duplicate ordinal accepted");
            Fixture empty(LeafCount);
            const auto full = worker.Run(empty,camera);
            Require(full.demand.empty() && full.payload.cuts.empty() && full.payload.buffer.empty() &&
                    full.payload.digest==IndexDetail::Digest({}) && !empty.attempts, "Unnecessary live read");
            camera.visible.push_back(camera.visible.front());
            bool rejectedDuplicate=false;
            try { static_cast<void>(worker.Run(empty,camera)); }
            catch (const std::runtime_error&) { rejectedDuplicate=true; }
            Require(rejectedDuplicate, "Duplicate live object was not rejected");
        }

        void SwitchWhilePending()
        {
            Controller owner;
            auto old = std::make_shared<Fixture>(37);
            source = old;
            owner.BeginFrame();
            owner.Observe(66,Mat4(1.f),Mat4(1.f));
            Walk::Frame frame;
            frame.qualified = true;
            frame.sequence = 1;
            frame.count = 1;
            frame.draws[0].draw.mesh = 211;
            owner.Schedule(frame);
            Require(owner.events.size()==1 && owner.IsCurrent(owner.events.front().request),
                    "First source was not scheduled");
            const auto replacement = std::make_shared<Fixture>(37);
            source = replacement;
            owner.BeginFrame();
            Require(owner.Requested()==-1 && !owner.IsCurrent(owner.events.front().request),
                    "A replaced source could publish a stale request");
            // A job captured the original source even if it has not started.
            owner.Observe(66,Mat4(1.f),Mat4(1.f));
            owner.Schedule(frame);
            owner.Stop();
            Require(old->attempts==2 && !replacement->attempts && replacement->closed &&
                    owner.events.size()==1 && owner.events.front().settled==0 &&
                    owner.events.front().traffic.reads==std::vector<uint32>{245,246},
                    "Source lifetime, single consumer or controlled shutdown failed");
            source.reset();
        }

        void CheckIsolation(const std::filesystem::path& archive, uint64 offset)
        {
            // The runner creates a fresh working directory. Never open the
            // original archive for writing, and never overwrite a prior copy.
            namespace fs = std::filesystem;
            const auto copy = fs::current_path()/"worker-session.rvpages";
            Require(fs::copy_file(archive,copy,fs::copy_options::none), "Cannot create private archive copy");
            const uint64 length = fs::file_size(copy);
            Require(offset < length-1, "Invalid page test offset");
            const auto toggle = [&]
            {
                std::fstream stream(copy,std::ios::binary | std::ios::in | std::ios::out);
                stream.exceptions(std::ios::failbit | std::ios::badbit);
                char byte = 0;
                stream.seekg(static_cast<std::streamoff>(offset));
                stream.read(&byte,1);
                byte ^= 1;
                stream.seekp(static_cast<std::streamoff>(offset));
                stream.write(&byte,1);
                stream.close();
            };

            CookedSource input;
            Require(input.Open(copy), "Cannot open isolated cache");
            Request camera;
            camera.generation = 7;
            camera.visible = {{66,Mat4(1.f)}};
            camera.visible.front().world[3][0] = 100000.f; // All outside: retain just leaf zero.
            Worker worker;
            const std::vector<uint32> first{245};
            // A temporary length mismatch must not quarantine a page.
            fs::resize_file(copy,length+1);
            const auto unavailable = worker.Run(input,camera);
            Require(unavailable.failed==first && unavailable.reads==first && unavailable.payload.buffer.empty() &&
                    input.GetResidency(245)==PageState::Missing, "Temporary failure poisoned the cache");
            fs::resize_file(copy,length);
            const auto recovered = worker.Run(input,camera);
            Require(recovered.failed.empty() && recovered.reads==first && recovered.cacheBytes==65536 &&
                    recovered.payload.buffer.size()==Walk::LeafTriangles*12u,
                    "Retry did not recover the first page");

            toggle();
            CookedSource damaged;
            Require(damaged.Open(copy), "Open read the corrupted payload eagerly");
            const auto fault = worker.Run(damaged,camera);
            Require(fault.reads==first && fault.failed==first && fault.readBytes==65536 &&
                    fault.payload.page==camera.generation && fault.payload.buffer.empty() &&
                    fault.payload.cuts.empty() && fault.omissions.empty() && !fault.cacheBytes &&
                    damaged.GetResidency(245)==PageState::Quarantined, "Bad payload was published or retried");
            std::vector<Triangle> page;
            Require(damaged.Acquire(246,page) && !page.empty(), "Corruption spread to an independent page");
            toggle();
            const auto retry = worker.Run(damaged,camera);
            Require(retry.failed==first && retry.reads.empty() && !retry.readBytes && retry.cacheBytes==65536,
                    "Quarantined page was reloaded after repair");
            CookedSource fresh;
            Require(fresh.Open(copy), "Replacement source could not open");
            const auto clean = worker.Run(fresh,camera);
            const auto hot = worker.Run(input,camera);
            Require(clean.reads==first && clean.failed.empty() && hot.hits==first && hot.reads.empty() &&
                    clean.payload.digest==recovered.payload.digest && hot.payload.digest==clean.payload.digest,
                    "Source switch inherited residency or quarantine");
            fresh.Close();
            damaged.Close();
            input.Close();
            Require(fresh.ResidentBytes()==0 && !fresh.Acquire(245,page) && page.empty(),
                    "Closed source retained a page");
            Require(fs::remove(copy), "Cannot remove the private test copy");
        }
    }

    void CheckArchive(const std::filesystem::path& archive)
    {
        CookedSource native;
        Require(native.Open(archive) && native.pages.size()==38, "Live archive did not open");
        std::vector<Triangle> page;
        uint64 total=0;
        for (auto it=native.pages.rbegin(); it!=native.pages.rend(); ++it)
        {
            Require(native.GetResidency(it->id)==PageState::Missing &&
                    native.Acquire(it->id,page) && page.size()==it->leafCount*Walk::LeafTriangles &&
                    native.GetResidency(it->id)==PageState::Resident && native.ResidentBytes()<=CpuSlots*65536u,
                    "Real leaf read failed");
            total+=page.size();
        }
        Require(total==IndexDetail::TriangleCount,"Unexpected archive triangle total");
        Require(native.ResidentBytes()==CpuSlots*65536u && native.GetResidency(257)==PageState::Missing &&
                native.Acquire(256,page) && native.Acquire(257,page) &&
                native.GetResidency(255)==PageState::Missing && native.GetResidency(256)==PageState::Resident,
                "Production LRU did not promote the oldest hit before eviction");
        CheckIsolation(archive,native.Directory()[245].fileOffset);
        Exercise();
        SwitchWhilePending();
        std::cout << "Verified " << total << " native triangles, cache replacement, source order and isolation\n";
    }
}

int main(int argc, char** argv)
{
    if (argc!=2)
        return 2;
    try { RVX::GorgeLab::Live::CheckArchive(argv[1]); }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
