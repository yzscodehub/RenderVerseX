#pragma once

#include "Core/Hash/SHA256.h"
#include "RHI/RHIBuffer.h"
#include "RHI/RHIQueueTopology.h"
#include "RenderContracts/RenderIdentity.h"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <vector>

namespace RVX::GorgeLab
{
    namespace IndexDetail
    {
        inline constexpr uint64 Asset = 8982253321145511132ULL;
        inline constexpr size_t Bytes = 1841664;
        inline constexpr char OriginalSha[] = "b3281d2e230602d3e150b3aedc6968660ae301ff0f6da18932fd077ada94847d";
        inline constexpr char MortonSha[] = "bf1b26e69c268a4ae328a2e2f1c951e400a6437176fbe4c5bebf203e3483e7ad";

        struct Evidence
        {
            RenderResourceHandle mesh{};
            uint64 sourceRevision = 0;
            uint64 revision = 0;
            uint64 selectedBytes = 0;
            GPUCompletionPoint completion{};
            RHIBufferRef original;
            RHIBufferRef selected;
            std::string sourceSha;
            std::string selectedSha;
        };

        // The upload owner writes the record. Frame workers acquire it only after
        // exact GPU completion, and the joined shutdown owner releases both buffers.
        inline Evidence evidence;
        inline std::atomic<const void*> owner{nullptr};
        inline std::atomic<bool> published{false};
        inline std::atomic<const char*> error{nullptr};
        inline thread_local bool recording = false;

        inline void Reject(const char* reason) noexcept
        {
            const char* first = nullptr;
            error.compare_exchange_strong(first, reason);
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
                    Reject("unexpected target upload operation or generation");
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

        inline std::filesystem::path AbsoluteEnvironmentPath(const wchar_t* name)
        {
            size_t length = 0;
            if (_wgetenv_s(&length, nullptr, 0, name) != 0 || length <= 1)
                return {};
            std::wstring value(length, L'\0');
            size_t written = 0;
            if (_wgetenv_s(&written, value.data(), value.size(), name) != 0 || written != length)
                return {};
            value.pop_back();
            const std::filesystem::path path(value);
            return path.is_absolute() ? path : std::filesystem::path{};
        }

        inline std::vector<uint8> ReadCandidate(RenderResourceHandle mesh,
                                                std::span<const uint8> source,
                                                uint32 stride)
        {
            if (mesh != evidence.mesh || source.size() != Bytes || stride != sizeof(uint32))
            {
                Reject("target index slice identity, length or stride changed");
                return {};
            }
            evidence.sourceSha = Hash::FormatSHA256Digest(Hash::ComputeSHA256(source.data(), source.size()));
            if (evidence.sourceSha != OriginalSha)
            {
                Reject("target index slice digest changed");
                return {};
            }

            const auto path = AbsoluteEnvironmentPath(L"RVX_N0_INDEX_FILE");
            const auto filename = path.filename();
            const bool lod = filename == L"fine.bin" || filename == L"coarse.bin";
            if (!lod && filename != L"original.bin" && filename != L"morton.bin")
            {
                Reject("invalid absolute candidate index path");
                return {};
            }
            const auto count = std::filesystem::file_size(path);
            if (count == 0 || count % 12 != 0 || (lod ? count >= Bytes : count != Bytes))
            {
                Reject("invalid triangle-list index byte length");
                return {};
            }
            std::ifstream input(path, std::ios::binary);
            std::vector<uint8> bytes(static_cast<size_t>(count));
            if (!input.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size())) ||
                input.peek() != std::char_traits<char>::eof() || input.bad())
            {
                Reject("failed to read exact candidate index bytes");
                return {};
            }
            evidence.selectedSha = Hash::FormatSHA256Digest(Hash::ComputeSHA256(bytes.data(), bytes.size()));
            char approved[65]{};
            size_t digestLength = 0;
            if (lod && (getenv_s(&digestLength, approved, sizeof(approved), "RVX_N1_LOD_SHA") != 0 ||
                        digestLength != sizeof(approved)))
            {
                Reject("missing generator-bound LOD digest");
                return {};
            }
            if (evidence.selectedSha != (lod ? approved : filename == L"original.bin" ? OriginalSha : MortonSha))
            {
                Reject("candidate index digest mismatch");
                return {};
            }
            for (size_t pos = 0; pos < bytes.size(); pos += 12)
            {
                uint32 tri[3]{};
                std::memcpy(tri, bytes.data() + pos, sizeof(tri));
                if (tri[0] >= 80238 || tri[1] >= 80238 || tri[2] >= 80238 ||
                    tri[0] == tri[1] || tri[1] == tri[2] || tri[2] == tri[0])
                {
                    Reject("invalid index triplet for the original vertex stream");
                    return {};
                }
            }
            evidence.selectedBytes = count;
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
                original == evidence.selected.Get())
            {
                Reject("committed index identity or completion mismatch");
                return;
            }
            evidence.revision = revision;
            published.store(true, std::memory_order_release);
        }

        inline void Discard() noexcept
        {
            published.store(false, std::memory_order_release);
            evidence = {};
            owner.store(nullptr);
        }

        inline void DiscardIfOwned(const void* processor) noexcept
        {
            if (owner.load() == processor)
                Discard();
        }
    }

    [[nodiscard]] inline RHIBuffer* SelectIndex(RHIBuffer* original, RenderResourceHandle mesh,
                                                uint64 asset) noexcept
    {
        using namespace IndexDetail;
        if (asset != Asset)
            return original;
        if (!published.load(std::memory_order_acquire) || error.load() ||
            mesh != evidence.mesh || original != evidence.original.Get())
        {
            Reject("draw did not resolve the completed target index identity");
            return nullptr;
        }
        return evidence.selected.Get();
    }

    inline bool FinishIndex(bool success = true) noexcept
    {
        using namespace IndexDetail;
        bool written = false;
        try
        {
            if (!success)
                Reject("device or renderer failed to drain");
            const bool distinct = evidence.original && evidence.selected &&
                                  evidence.original.Get() != evidence.selected.Get();
            const bool valid = success && distinct && published.load(std::memory_order_acquire) && !error.load();
            const auto path = AbsoluteEnvironmentPath(L"RVX_N0_INDEX_REPORT");
            if (!path.empty() && path.filename() == L"index.json" && !std::filesystem::exists(path))
            {
                std::ofstream json(path, std::ios::binary);
                json << "{\"schema\":\"RVX.GorgeIndex.v1\",\"valid\":" << (valid ? "true" : "false")
                     << ",\"assetId\":" << Asset << ",\"handle\":{\"slot\":" << evidence.mesh.slot
                     << ",\"generation\":" << evidence.mesh.generation << "},\"sourceRevision\":"
                     << evidence.sourceRevision << ",\"revision\":" << evidence.revision
                     << ",\"sourceSha256\":\"" << evidence.sourceSha << "\",\"selectedSha256\":\""
                     << evidence.selectedSha << "\",\"bytes\":" << evidence.selectedBytes
                     << ",\"completion\":{\"domain\":" << static_cast<uint32>(evidence.completion.domain)
                     << ",\"value\":" << evidence.completion.value << "},\"originalBuffer\":\""
                     << static_cast<void*>(evidence.original.Get()) << "\",\"selectedBuffer\":\""
                     << static_cast<void*>(evidence.selected.Get()) << "\",\"distinctBuffers\":"
                     << (distinct ? "true" : "false") << ",\"error\":\""
                     << (error.load() ? error.load() : (valid ? "" : "target upload not completed")) << "\"}\n";
                json.close();
                written = valid && json.good();
            }
        }
        catch (...)
        {
            Reject("failed to write target index evidence");
        }
        Discard();
        return written;
    }
}
