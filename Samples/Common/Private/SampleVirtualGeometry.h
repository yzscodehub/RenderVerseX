#pragma once

#include "Core/Hash/SHA256.h"
#include "Render/RenderDiagnostics.h"
#include "Resource/Cooked/VirtualGeometryMeshStream.h"

#include <nlohmann/json.hpp>

#include <charconv>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <string_view>
#include <utility>

namespace RVX::SampleVirtualGeometry
{
    inline bool ParseIdentity(std::string_view text, Hash::SHA256Digest& digest)
    {
        if (text.size() != digest.size() * 2 ||
            text.find_first_not_of("0123456789abcdef") != std::string_view::npos)
            return false;
        for (size_t i = 0; i < digest.size(); ++i)
        {
            const auto* p = text.data() + i * 2;
            const auto converted = std::from_chars(p, p + 2, digest[i], 16);
            if (converted.ec != std::errc{} || converted.ptr != p + 2)
                return false;
        }
        return digest != Hash::SHA256Digest{};
    }

    // This small manifest has no search paths. The on-demand reader authenticates
    // its directory on Open and each page on arrival. The package and study tools
    // validate the whole-file digest separately, outside the presentation loop.
    inline bool ReadSelection(const std::filesystem::path& manifest, std::string_view scene,
                              Resource::VirtualGeometryStreamDesc& out, std::string& error)
    {
        out = {};
        error = "Invalid virtual geometry descriptor or scene";
        std::error_code ec;
        const auto length = std::filesystem::file_size(manifest, ec);
        if (ec || !length || length > 4096)
            return false;
        std::ifstream file(manifest, std::ios::binary);
        std::string text(static_cast<size_t>(length), '\0');
        if (!file.read(text.data(), static_cast<std::streamsize>(length)) ||
            file.peek() != std::char_traits<char>::eof())
            return false;

        using Json = nlohmann::json;
        std::set<std::string> keys;
        bool valid = true;
        const auto values = Json::parse(text,
            [&](int depth, Json::parse_event_t event, Json& token)
            {
                if (depth > 1 ||
                    (event == Json::parse_event_t::key && !keys.insert(token.get<std::string>()).second))
                    valid = false;
                return true;
            }, false);
        if (!valid || !values.is_object() || values.size() != 8 ||
            !values.contains("scene") || values.at("scene") != std::string(scene))
            return false;
        Resource::VirtualGeometryStreamDesc desc;
        const auto digest = [&](const char* name, Hash::SHA256Digest& d)
        {
            const auto it = values.find(name);
            return it != values.end() && it->is_string() &&
                ParseIdentity(it->get_ref<const std::string&>(), d);
        };
        const auto number = [&](const char* name, uint32 lo, uint32 hi, uint32& result)
        {
            const auto it = values.find(name);
            if (it == values.end() || !it->is_number_unsigned())
                return false;
            const auto n = it->get<uint64>();
            if (n < lo || n > hi)
                return false;
            result = static_cast<uint32>(n);
            return true;
        };
        Hash::SHA256Digest package{};
        if (!digest("modelDigest", desc.source.modelDigest) ||
            !digest("meshDigest", desc.source.meshDigest) ||
            !digest("directoryDigest", desc.directoryDigest) ||
            !digest("pagesSha256", package) ||
            !number("meshIndex", 0, RVX_INVALID_INDEX - 1, desc.source.meshIndex) ||
            !number("maxResidentPages", 1, 4096, desc.maxResidentPages) ||
            !number("maxInFlight", 1, 16, desc.maxInFlight) ||
            desc.maxInFlight > desc.maxResidentPages)
            return false;
        // One upload may wait behind the scene's other mesh and texture
        // publications. Retry only transient queue pressure, once per tick.
        desc.maxEnqueueRetries = 120;
        desc.path = manifest.parent_path() / "geometry.rvpages";
        if (!std::filesystem::is_regular_file(desc.path, ec) || ec)
        {
            error = "Missing geometry.rvpages next to virtual geometry descriptor";
            return false;
        }
        out = std::move(desc);
        error.clear();
        return true;
    }

    inline nlohmann::json Serialize(const VirtualGeometryEvidence& e)
    {
        return {
            {"frameSequence", e.frameSequence}, {"requestId", e.requestId},
            {"objectId", e.objectId}, {"meshAssetId", e.meshAssetId}, {"materialAssetId", e.materialAssetId},
            {"meshContentRevision", e.meshContentRevision}, {"streamGeneration", e.streamGeneration},
            {"meshIndex", e.meshIndex}, {"materialId", e.materialId},
            {"firstPage", e.firstPage}, {"pageCount", e.pageCount}, {"leafCount", e.leafCount},
            {"sourceTriangles", e.sourceTriangles}, {"vertexCount", e.vertexCount},
            {"submittedCommands", e.submittedCommands}, {"visibleLeaves", e.visibleLeaves},
            {"nonEmptyCommands", e.nonEmptyCommands}, {"visibleTriangles", e.visibleTriangles},
            {"modelDigest", Hash::FormatSHA256Digest(e.modelDigest)},
            {"meshDigest", Hash::FormatSHA256Digest(e.meshDigest)},
            {"directoryDigest", Hash::FormatSHA256Digest(e.directoryDigest)},
            {"visibilityDigest", Hash::FormatSHA256Digest(e.visibilityDigest)},
            {"commandDigest", Hash::FormatSHA256Digest(e.commandDigest)},
            {"indexDigest", Hash::FormatSHA256Digest(e.indexDigest)},
            {"visibleLeafWords", e.visibleLeafWords}
        };
    }

    inline nlohmann::json Binding(const VirtualGeometryEvidence& e)
    {
        return {
            {"frameSequence", e.frameSequence}, {"requestId", e.requestId},
            {"objectId", e.objectId}, {"meshAssetId", e.meshAssetId}, {"materialAssetId", e.materialAssetId},
            {"meshSourceRevision", e.meshSourceRevision},
            {"meshSlot", e.meshSlot}, {"meshGeneration", e.meshGeneration},
            {"meshContentRevision", e.meshContentRevision}, {"streamGeneration", e.streamGeneration},
            {"materialSlot", e.materialSlot}, {"materialGeneration", e.materialGeneration},
            {"contentRevision", e.materialContentRevision}, {"descriptorContentKey", e.descriptorContentKey},
            {"descriptorRevision", e.descriptorRevision}, {"localToClipBits", e.localToClipBits},
            {"worldMatrixBits", e.worldMatrixBits}, {"viewProjectionBits", e.viewProjectionBits}
        };
    }

    inline nlohmann::json Surfaces(const VirtualGeometrySurfaces& s)
    {
        nlohmann::json result{
            {"frameSequence", s.frameSequence}, {"requestId", s.requestId},
            {"width", s.width}, {"height", s.height}
        };
        constexpr const char* names[]{"gBuffer0", "gBuffer1", "gBuffer2", "gBuffer3", "depth", "velocity"};
        for (size_t i = 0; i < s.digests.size(); ++i)
            result[names[i]] = Hash::FormatSHA256Digest(s.digests[i]);
        return result;
    }

    inline bool MatchingSurfaces(const RenderFrameCaptureResult& c, uint64 frame, uint64 request)
    {
        if (!frame || !request || !c.geometrySurfaces || !c.IsComplete() ||
            c.kind != RenderFrameCaptureKind::Color || c.frameSequence != frame || c.requestId != request)
            return false;
        const auto& s = *c.geometrySurfaces;
        return s.frameSequence == frame && s.requestId == request &&
            s.width == c.width && s.height == c.height;
    }

    inline bool Matches(const RenderFrameCaptureResult& capture, uint64 frame, uint64 request,
                        uint32 batches, uint32 commands)
    {
        if (!frame || !request || !capture.IsComplete() || capture.kind != RenderFrameCaptureKind::Color ||
            capture.frameSequence != frame || capture.requestId != request || !capture.virtualGeometry ||
            batches != 1 || !commands)
            return false;
        const auto& e = *capture.virtualGeometry;
        return e.frameSequence == frame && e.requestId == request &&
            e.submittedCommands == commands && e.nonEmptyCommands <= commands &&
            e.visibleLeaves <= e.leafCount && e.visibleTriangles <= e.sourceTriangles &&
            bool(e.nonEmptyCommands) == bool(e.visibleTriangles) &&
            bool(e.visibleLeaves) == bool(e.visibleTriangles);
    }
}
