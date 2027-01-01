// Included only by the temporary TransparentPass translation unit. Observe
// the frame snapshot's mesh list after CPU preparation and before recording
// the weighted or sorted/refraction passes. This does not trace GPU order.
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <locale>
#include <sstream>

namespace RVX
{
    namespace
    {
        void ObserveTransparentProjection(const RenderPassRecordIdentity& identity,
                                          const std::vector<RenderDrawItem>& draws)
        {
            std::ostringstream line;
            line.imbue(std::locale::classic());
            line << "RVX_TRANSPARENT_PROJECTION staged " << identity.frameSequence
                 << ' ' << identity.viewOrdinal << ' ' << BuildTransparentDrawOrderHash(draws)
                 << ' ' << draws.size();
            for (const auto& draw : draws)
            {
                line << ' ' << draw.translucencySortPriority
                     << ' ' << std::bit_cast<uint32>(draw.viewSpaceDepth)
                     << ' ' << draw.packet.objectId << ' ' << draw.submeshIndex
                     << ' ' << draw.material.slot << ' ' << draw.material.generation
                     << ' ' << draw.mesh.slot << ' ' << draw.mesh.generation
                     << ' ' << draw.packet.primitiveData << ' ' << draw.objectIndex
                     << ' ' << draw.sortKey;
            }
            line << '\n';
            const auto text = line.str();
            // stdout is shared with the asynchronous engine logger. Give the
            // private observer an exclusive, independently pinned transcript.
            wchar_t* pathValue = nullptr;
            size_t pathLength = 0;
            std::FILE* file = nullptr;
            if (_wdupenv_s(&pathValue, &pathLength, L"RVX_TRANSPARENT_TRANSCRIPT") != 0 ||
                pathLength <= 1 || _wfopen_s(&file, pathValue, L"ab") != 0)
                std::abort();
            std::free(pathValue);
            const auto count = std::fwrite(text.data(), 1, text.size(), file);
            if (std::fclose(file) != 0 || count != text.size())
                std::abort();
        }
    }
}
