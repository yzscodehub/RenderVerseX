#pragma once

#include "Core/Hash/SHA256.h"
#include "Core/Types.h"
#include "Resource/Cooked/CookedMeshArtifactReader.h"
#include "Resource/Cooked/VirtualGeometryCluster.h"

#include <span>
#include <string>
#include <vector>

namespace RVX::Resource
{
    // LOD0 remains the stable, exact proxy. The optional companion changes
    // only the raster index order, never the source vertex or material data.
    struct VirtualGeometryArtifact
    {
        Hash::SHA256Digest meshDigest{};
        uint32 clusterSize = 0;
        std::vector<VirtualGeometryCluster> clusters;
        // Mesh-local original triangle ordinals, in cluster order.
        std::vector<uint32> sourceTriangles;
    };

    // Both functions clear their output on failure. The expected digest,
    // computed over meshes.rva, and meshes must refer to the same input bytes.
    [[nodiscard]] bool SerializeVirtualGeometryArtifact(
        const VirtualGeometryArtifact& artifact, std::span<const CookedMeshRecord> meshes,
        std::vector<uint8>& outBytes, std::string& outError);

    [[nodiscard]] bool DeserializeVirtualGeometryArtifact(
        std::span<const uint8> bytes, const Hash::SHA256Digest& expectedMeshDigest,
        std::span<const CookedMeshRecord> meshes, VirtualGeometryArtifact& outArtifact,
        std::string& outError);
}
