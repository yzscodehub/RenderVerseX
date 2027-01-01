#pragma once

#include "LiveData.h"
#include "Resource/Cooked/VirtualGeometryPageCache.h"

#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <span>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace RVX::GorgeLab::Live
{
    // Included only by the private sample. No Render -> ResourceRuntime
    // dependency is introduced to read an optional companion.
    class CookedSource final : public ISource
    {
    public:
        bool Open(const std::filesystem::path& path)
        {
            // A replacement gets a distinct source identity. Never rebind a
            // published adapter underneath a pending worker transaction.
            if (m_cache || !pages.empty() || !boxes.empty())
                return false;
            std::string error;
            auto cache = Resource::VirtualGeometryPageCache::Open(
                path, Parse(SourceSha), Parse(DirectorySha), CpuSlots, error);
            if (!cache)
            {
                std::fprintf(stderr, "Live geometry archive rejected: %s\n", error.c_str());
                return false;
            }
            const auto& archive = cache->GetArchive();
            if (cache->GetPageLimit() != CpuSlots || archive.GetClusterSize() != SourceLeafSize)
                return false;
            const auto directory = archive.GetPages();
            const auto clusters = archive.GetClusters();
            std::vector<Page> selected;
            std::vector<Bounds> bounds;
            for (size_t i = 0; i < directory.size(); ++i)
            {
                const auto& page = directory[i];
                if (page.meshIndex != 211)
                    continue;
                if (page.sectionIndex || page.sectionFirstTriangle || page.vertexCount != SourceVertices ||
                    page.sectionTriangleCount != SourceTriangles ||
                    page.triangleCount != page.clusterCount * SourceLeafSize)
                    return false;
                selected.push_back({static_cast<uint32>(i), static_cast<uint32>(bounds.size()),
                                    page.clusterCount, page.byteCount});
                for (uint32 j = 0; j < page.clusterCount; ++j)
                {
                    const auto& cluster = clusters[page.firstCluster+j];
                    if (cluster.triangleCount != SourceLeafSize)
                        return false;
                    auto& box = bounds.emplace_back();
                    box.low = cluster.boundsMin;
                    box.high = cluster.boundsMax;
                }
            }
            if (bounds.size() != LeafCount || selected.size() != 38)
                return false;
            pages = std::move(selected);
            boxes = std::move(bounds);
            m_cache = std::move(cache);
            return true;
        }

        [[nodiscard]] PageState GetResidency(uint32 pageId) const override
        {
            if (!m_cache)
                return PageState::Invalid;
            using State = Resource::VirtualGeometryPageResidency;
            switch (m_cache->GetResidency(pageId))
            {
            case State::Missing: return PageState::Missing;
            case State::Resident: return PageState::Resident;
            case State::Quarantined: return PageState::Quarantined;
            case State::InvalidPage: return PageState::Invalid;
            }
            return PageState::Invalid;
        }

        [[nodiscard]] uint64 ResidentBytes() const override
        {
            return m_cache ? m_cache->GetResidentPayloadBytes() : 0;
        }

        [[nodiscard]] std::span<const Resource::VirtualGeometryPage> Directory() const
        {
            return m_cache ? m_cache->GetArchive().GetPages() : std::span<const Resource::VirtualGeometryPage>{};
        }

        [[nodiscard]] bool Acquire(uint32 pageId, std::vector<Triangle>& out) override
        {
            out.clear();
            std::string error;
            std::span<const Resource::VirtualGeometryPageTriangle> decoded;
            if (!m_cache || m_cache->Acquire(pageId, decoded, error) != Resource::VirtualGeometryPageReadStatus::Ready)
                return false;
            // The span expires at the next Acquire. Convert the fields into
            // one worker scratch page, never alias unrelated struct types.
            out.reserve(decoded.size());
            for (const auto& triangle : decoded)
                out.push_back({triangle.sourceTriangle, triangle.indices});
            return true;
        }

        void Close() noexcept override { m_cache.reset(); }

    private:
        static Hash::SHA256Digest Parse(std::string_view hex)
        {
            Hash::SHA256Digest result{};
            if (hex.size() != result.size()*2)
                throw std::runtime_error("Invalid archive binding");
            for (auto& byte : result)
            {
                const auto parsed = std::from_chars(hex.data(), hex.data()+2, byte, 16);
                if (parsed.ec != std::errc{} || parsed.ptr != hex.data()+2)
                    throw std::runtime_error("Invalid pinned source identity");
                hex.remove_prefix(2);
            }
            return result;
        }

        std::unique_ptr<Resource::VirtualGeometryPageCache> m_cache;
    };

    inline bool Adopt()
    {
        char mode[12]{};
        size_t length = 0;
        if (getenv_s(&length,mode,sizeof(mode),"RVX_LIVE_MODE") != 0 || source)
            return false;
        if (std::string_view(mode) == "source")
            return true;
        if (std::string_view(mode) != "stream")
            return false;
        auto asset = std::make_shared<CookedSource>();
        char budget[8]{};
        if (getenv_s(&length,budget,sizeof(budget),"RVX_LIVE_PAGE_BUDGET") != 0)
            return false;
        if (std::string_view(budget) == "12")
            asset->pageBudget = CpuSlots;
        else if (length && std::string_view(budget) != "38")
            return false;
        wchar_t input[4096]{};
        if (_wgetenv_s(&length,input,std::size(input),L"RVX_LIVE_ARCHIVE") != 0 ||
            length < 2 || !std::filesystem::path(input).is_absolute() || !asset->Open(input))
            return false;
        source = std::move(asset);
        return true;
    }
}
