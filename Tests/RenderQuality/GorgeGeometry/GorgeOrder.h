#pragma once

#include "GorgeIndex.h"
#include "GorgeRocks.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string_view>

namespace RVX::GorgeLab
{
    // One main view, then three CSM layers. Each writer exclusively records
    // one graph callback. The owner joins all recording before presentation.
    struct OrderLayer
    {
        uint32 sources = 0;
        uint32 bindings = 0;
        uint32 draws = 0;
        bool valid = true;
    };

    struct OrderRow
    {
        uint64 sequence = 0;
        uint64 submitted = 0;
        std::array<OrderLayer, 4> layers{};
        bool valid = true;
    };

    inline std::array<OrderRow, 4096> orderHistory{};
    inline size_t orderCount = 0;
    inline std::atomic<OrderRow*> orderRow{nullptr};

    enum class RasterScope : uint8 { Original, Main, Shadow, All };

    inline RasterScope GetRasterScope()
    {
        static const auto scope = [] {
            char name[24]{};
            size_t n = 0;
            Check(getenv_s(&n, name, sizeof(name), "RVX_N0_RASTER_SCOPE") == 0 && n,
                  "Missing Gorge raster scope");
            const std::string_view value(name);
            if (value == "original") return RasterScope::Original;
            if (value == "main") return RasterScope::Main;
            if (value == "shadow") return RasterScope::Shadow;
            Check(value == "all", "Unexpected Gorge raster scope");
            return RasterScope::All;
        }();
        return scope;
    }

    class OrderFrame
    {
    public:
        explicit OrderFrame(uint64 sequence)
        {
            if (adopted.load())
            {
                Check(orderCount < orderHistory.size(), "Gorge index proof capacity reached");
                static_cast<void>(GetRasterScope());
                m_row = &orderHistory[orderCount];
                *m_row = {};
                m_row->sequence = sequence;
                orderRow.store(m_row);
            }
        }

        OrderFrame(const OrderFrame&) = delete;
        OrderFrame& operator=(const OrderFrame&) = delete;
        ~OrderFrame() { orderRow.store(nullptr); }

        void Presented(uint64 value, bool qualified) const
        {
            if (m_row)
            {
                m_row->submitted = value;
                m_row->valid &= qualified;
                ++orderCount;
            }
        }

    private:
        OrderRow* m_row = nullptr;
    };

    // This runs at the existing index-buffer cache check. Never overwrite the
    // shared mesh or assume that the previous physical IB matches this one.
    template <typename Packet>
    RHIBuffer* SelectRasterIndex(const Packet& item, RHIBuffer* original, uint32 layer, uint64 frame,
                                 uint32* mainCount = nullptr)
    {
        OrderRow* const row = orderRow.load();
        if (!row)
            return original;
        Check(layer < row->layers.size(), "Unsupported Gorge view");
        OrderLayer& lane = row->layers[layer];
        ++lane.draws;
        lane.valid &= frame == row->sequence;
        const uint64 asset = item.geometryAssetId.value;
        if (asset != sources.wallAsset && asset != sources.controlAsset)
            return original;

        const auto& p = item.packet;
        const Rock rock = sources.Find(asset, p.objectId);
        Check(rock.node >= 66 && rock.node <= 89, "Unexpected Gorge source node");
        const uint32 bit = 1U << (rock.node - 66);
        lane.valid &= !(lane.sources & bit) && p.submeshIndex == 0 &&
                      p.arguments.instanceCount == 1 && p.arguments.firstIndex == 0 &&
                      p.arguments.vertexOffset == 0 && p.arguments.firstInstance == 0 &&
                      p.arguments.indexCount == (rock.index == 211 ? 460416U : 60522U);
        lane.sources |= bit;
        const auto scope = GetRasterScope();
        if (rock.index != 211 || scope == RasterScope::Original ||
            (scope == RasterScope::Shadow && layer == 0) || (scope == RasterScope::Main && layer != 0))
            return original;

        auto* const selected = SelectIndex(original, p.geometryKey.mesh, asset);
        Check(selected && selected != original, "No generation-qualified Gorge index buffer");
        if (selected->GetSize() != original->GetSize())
        {
            // Only the isolated static Direct GBuffer may submit a shorter list.
            // The original scene packet, identity and shadow ranges stay intact.
            Check(layer == 0 && scope == RasterScope::Main && mainCount && lane.valid &&
                      selected->GetSize() > 0 && selected->GetSize() % 12 == 0 &&
                      selected->GetSize() < uint64{*mainCount} * sizeof(uint32),
                  "Short index list escaped the main-view fixture");
            *mainCount = static_cast<uint32>(selected->GetSize() / sizeof(uint32));
        }
        lane.bindings |= bit;
        return selected;
    }

    inline void FlushOrder(bool healthy, bool hasIndexUpload = true)
    {
        const bool finished = !hasIndexUpload || FinishIndex(healthy);
        if (!healthy || !finished || orderRow.load() || !orderCount)
        {
            std::fprintf(stderr, "[RENDER] [error] Index trial did not retire with valid evidence\n");
            return;
        }
        wchar_t file[4096]{};
        size_t length = 0;
        const auto* report = hasIndexUpload ? L"RVX_N0_INDEX_REPORT" : L"RVX_N0_OUTPUT";
        Check(_wgetenv_s(&length, file, std::size(file), report) == 0 && length,
              "Missing Gorge index evidence path");
        const auto output = std::filesystem::path(file).parent_path() / "members.csv";
        Check(!std::filesystem::exists(output), "Preserve previous index evidence");
        std::ofstream out;
        out.exceptions(std::ios::failbit | std::ios::badbit);
        out.imbue(std::locale::classic());
        out.open(output, std::ios::binary);
        out << "sequence,completion,layer,draws,members,bindings,valid\n";
        for (size_t i = 0; i < orderCount; ++i)
        {
            const auto& row = orderHistory[i];
            for (size_t j = 0; j < row.layers.size(); ++j)
            {
                const auto& lane = row.layers[j];
                out << row.sequence << ',' << row.submitted << ',' << j << ',' << lane.draws
                    << ',' << lane.sources << ',' << lane.bindings << ',' << (row.valid && lane.valid) << '\n';
            }
        }
        out.close();
    }
}
