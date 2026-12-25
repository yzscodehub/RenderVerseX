#pragma once

#include "GorgeRocks.h"

#include <cstdlib>
#include <fstream>
#include <locale>
#include <string_view>

namespace RVX::GorgeLab
{
    // Do not issue GPU commands, allocate per draw, or write logs while timing.
    // Check the actual recorded Direct packets in each process: a material slot
    // alone is not a durable asset identity, even on the same fixed camera.
    struct Guard
    {
        uint64 sequence = 0;
        uint32 opaque = 0;
        uint32 wall = 0;
        uint32 control = 0;
        uint32 wallSlot = 0;
        uint32 controlSlot = 0;
        uint32 wallIndices = 0;
        uint32 controlIndices = 0;
        bool valid = true;

        template <typename Packet>
        void Record(const Packet& item, bool instanced, uint32 submittedCount)
        {
            ++opaque;
            const auto& p = item.packet;
            const auto& args = p.arguments;
            const uint32 slot = p.materialKey.material.slot;
            const uint64 asset = item.geometryAssetId.value;
            const bool isWall = asset == sources.wallAsset;
            const bool isControl = asset == sources.controlAsset;
            valid &= !instanced && args.instanceCount == 1 && submittedCount > 0 &&
                     (isWall || submittedCount == args.indexCount) &&
                     isWall == (slot == 453) && isControl == (slot == 454);
            if (!isWall && !isControl)
                return;
            const auto rock = sources.Find(asset, p.objectId);
            valid &= rock.index == (isWall ? 211U : 212U) && !p.submeshIndex &&
                     args.indexCount == (isWall ? 460416U : 60522U) &&
                     p.geometryKey.mesh.IsValid() && p.materialKey.material.IsValid();
            if (isWall)
            {
                ++wall;
                wallSlot = slot;
                wallIndices += submittedCount;
            }
            else
            {
                ++control;
                controlSlot = slot;
                controlIndices += args.indexCount;
            }
        }
    };

    // Only the GBuffer callback writes a row, once per actual Direct draw.
    // The Render owner publishes a fresh pointer before joining the graph.
    inline std::atomic<Guard*> cursor{nullptr};
    inline std::array<Guard, 4096> history{};
    inline size_t written = 0;

    class GuardFrame
    {
    public:
        explicit GuardFrame(uint64 sequence)
        {
            if (!adopted.load())
                return;
            Check(written < history.size(), "Profile window exceeds Gorge guard capacity");
            m_row = &history[written];
            *m_row = Guard{};
            m_row->sequence = sequence;
            cursor.store(m_row);
        }

        GuardFrame(const GuardFrame&) = delete;
        GuardFrame& operator=(const GuardFrame&) = delete;
        ~GuardFrame() { cursor.store(nullptr); }

        void Presented(bool qualified) const
        {
            if (m_row)
            {
                m_row->valid &= qualified;
                ++written;
            }
        }

    private:
        Guard* m_row = nullptr;
    };

    inline void FlushProfile()
    {
        size_t bytes = 0;
        char path[4096]{};
        char name[32]{};
        Check(!cursor.load() && written &&
                  getenv_s(&bytes, name, sizeof(name), "RVX_N0_MODE") == 0 &&
                  std::string_view(name) == "profile" &&
                  getenv_s(&bytes, path, sizeof(path), "RVX_N0_OUTPUT") == 0 && bytes && *path,
              "Missing N0 profile configuration");
        std::ofstream out;
        out.exceptions(std::ios::failbit | std::ios::badbit);
        out.imbue(std::locale::classic());
        out.open(path, std::ios::binary);
        out << "sequence,opaque,wall,control,wallSlot,controlSlot,wallIndices,controlIndices,valid\n";
        for (size_t i = 0; i < written; ++i)
        {
            const auto& row = history[i];
            out << row.sequence << ',' << row.opaque << ',' << row.wall << ',' << row.control
                << ',' << row.wallSlot << ',' << row.controlSlot << ',' << row.wallIndices
                << ',' << row.controlIndices << ',' << row.valid << '\n';
        }
        out.close();
    }
}
