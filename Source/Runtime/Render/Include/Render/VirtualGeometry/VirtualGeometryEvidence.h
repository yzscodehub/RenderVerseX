#pragma once

#include "Core/Hash/SHA256.h"
#include "Core/Types.h"

#include <array>
#include <vector>

namespace RVX
{
    // One mesh in one presented frame. All-zero visibility is a legitimate
    // observation. Submitted commands alone do not establish raster work.
    struct VirtualGeometryEvidence
    {
        uint64 frameSequence = 0;
        uint64 requestId = 0;
        uint64 objectId = 0;
        uint64 meshAssetId = 0;
        uint64 materialAssetId = 0;
        uint64 meshContentRevision = 0;
        uint64 meshSourceRevision = 0;
        uint32 meshSlot = 0;
        uint32 meshGeneration = 0;
        uint32 materialSlot = 0;
        uint32 materialGeneration = 0;
        uint64 materialContentRevision = 0;
        uint64 descriptorContentKey = 0;
        uint64 descriptorRevision = 0;
        // Submission-side row-major float bits. The original factors let
        // the visibility oracle bound rounding before translation cancels.
        std::array<uint32, 16> localToClipBits{};
        std::array<uint32, 16> worldMatrixBits{};
        std::array<uint32, 16> viewProjectionBits{};
        uint64 streamGeneration = 0;
        uint32 meshIndex = RVX_INVALID_INDEX;
        uint32 materialId = RVX_INVALID_INDEX;
        uint32 firstPage = RVX_INVALID_INDEX;
        uint32 pageCount = 0;
        uint32 leafCount = 0;
        uint32 sourceTriangles = 0;
        uint32 vertexCount = 0;
        uint32 submittedCommands = 0;
        uint32 visibleLeaves = 0;
        uint32 nonEmptyCommands = 0;
        uint32 visibleTriangles = 0;
        Hash::SHA256Digest modelDigest{};
        Hash::SHA256Digest meshDigest{};
        Hash::SHA256Digest directoryDigest{};

        // Hash raw uint32 visibility, the complete indexed command array,
        // and the concatenation of only the valid index prefixes, respectively.
        Hash::SHA256Digest visibilityDigest{};
        Hash::SHA256Digest commandDigest{};
        Hash::SHA256Digest indexDigest{};
        // Mesh-local leaf i occupies bit (i % 32) of word (i / 32).
        std::vector<uint32> visibleLeafWords{};
    };
}
