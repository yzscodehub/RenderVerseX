#pragma once

#include "Render/Graph/RenderGraph.h"

#include <array>
#include <bit>
#include <cstdio>
#include <cstring>
#include <mutex>

namespace RVX::RoomRetrace
{
    // These handles exist only during synchronous graph composition.
    // The pass captures a copy and records its own SRV views.
    struct StageInputs
    {
        RGTextureHandle raw{}, filtered{}, deferred{}, composite{};
        uint64 recordedFrame = 0;

        static bool Same(RGTextureHandle a, RGTextureHandle b)
        {
            return a.IsValid() && b.IsValid() && !a.hasSubresourceRange && !b.hasSubresourceRange &&
                   a.index == b.index && a.graphIdentity == b.graphIdentity &&
                   a.recordingGeneration == b.recordingGeneration;
        }

        std::array<RGTextureHandle,4> Textures() const
        {
            return {raw,filtered,deferred,composite};
        }
    };

    // Recording evidence, never a completion receipt. Headerless little-endian
    // <QQ16f16f4f4I per record: sequence, simulation tick, jittered VP, inverse VP,
    // camera/distance and extent/samples/seed. Keep both matrices in GLM storage order.
    class CameraJournal final
    {
    public:
        CameraJournal()
        {
            if (fopen_s(&m_file,"camera.bin","wbx") != 0)
                m_file = nullptr;
        }
        CameraJournal(const CameraJournal&) = delete;
        CameraJournal& operator=(const CameraJournal&) = delete;
        ~CameraJournal()
        {
            if (m_file && std::fclose(m_file) != 0)
                std::fputs("[error] Camera journal close failed\n",stderr);
        }

        bool Append(uint64 sequence, uint64 tick, const void* projection, const void* constants)
        {
            static_assert(std::endian::native == std::endian::little && sizeof(uint64) == 8);
            std::array<uint8,176> bytes{};
            std::memcpy(bytes.data(),&sequence,8);
            std::memcpy(bytes.data()+8,&tick,8);
            std::memcpy(bytes.data()+16,projection,64);
            std::memcpy(bytes.data()+80,constants,96);
            const std::lock_guard lock(m_mutex);
            if (!m_file || m_failed || !sequence || sequence <= m_last ||
                std::fwrite(bytes.data(),1,bytes.size(),m_file) != bytes.size() || std::fflush(m_file) != 0)
            {
                m_failed = true;
                return false;
            }
            m_last = sequence;
            return true;
        }

    private:
        std::mutex m_mutex;
        std::FILE* m_file = nullptr;
        uint64 m_last = 0;
        bool m_failed = false;
    };
}
