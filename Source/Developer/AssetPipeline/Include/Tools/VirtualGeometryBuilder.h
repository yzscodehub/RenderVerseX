#pragma once

#include "Core/Hash/SHA256.h"
#include "Core/Types.h"

#include <string>
#include <vector>

namespace RVX::Tools
{
    // Explicit offline companion generation. Existing model cooks stay unchanged.
    // Accept only static, indexed triangle sections. On error return false,
    // clear outBytes and describe the first failed precondition in outError.
    [[nodiscard]] bool BuildVirtualGeometry(
        const std::vector<uint8>& cookedMeshBytes, uint32 clusterSize,
        std::vector<uint8>& outBytes, std::string& outError);

    // Independent V2 archive. Each source triangle occurs once and the
    // directory digest is the identity to retain alongside the mesh digest.
    // On failure outBytes and outDirectoryDigest are reset.
    [[nodiscard]] bool BuildVirtualGeometryPages(
        const std::vector<uint8>& cookedMeshBytes, uint32 clusterSize,
        std::vector<uint8>& outBytes, Hash::SHA256Digest& outDirectoryDigest, std::string& outError);
}
