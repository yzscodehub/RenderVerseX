#include "Core/Hash/SHA256.h"
#include "Resource/Cooked/VirtualGeometryArtifact.h"
#include "Tools/VirtualGeometryBuilder.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <utility>
#include <limits>

namespace
{
    using namespace RVX;
    using namespace RVX::Resource;

    class VirtualGeometryValidation : public ::testing::Test
    {
    protected:
        void SetUp() override
        {
            auto mesh = std::make_shared<Mesh>();
            mesh->SetPositions({Vec3(0, 0, 0), Vec3(1, 0, 0), Vec3(0, 0, 1), Vec3(1, 0, 1)});
            mesh->SetIndices({0, 2, 1, 1, 2, 3});
            SubMesh section;
            section.indexCount = 6;
            section.materialId = 7;
            mesh->AddSubMesh(section);
            m_meshes.push_back({{mesh}});
            m_artifact.meshDigest = Hash::ComputeSHA256("fixture");
            m_artifact.clusterSize = 64;
            m_artifact.clusters.push_back({0, 0, 7, 0, 2, {0, 0, 0}, {1, 0, 1}});
            m_artifact.sourceTriangles = {1, 0};
            ASSERT_TRUE(SerializeVirtualGeometryArtifact(m_artifact, m_meshes, m_bytes, m_error)) << m_error;
        }

        void Reject(const std::vector<uint8>& bytes)
        {
            auto output = m_artifact;
            EXPECT_FALSE(DeserializeVirtualGeometryArtifact(bytes, m_artifact.meshDigest, m_meshes, output, m_error));
            EXPECT_FALSE(m_error.empty());
            EXPECT_TRUE(output.clusters.empty());
            EXPECT_TRUE(output.sourceTriangles.empty());
        }

        std::vector<CookedMeshRecord> m_meshes;
        VirtualGeometryArtifact m_artifact;
        std::vector<uint8> m_bytes;
        std::string m_error;
    };

    TEST_F(VirtualGeometryValidation, RoundTripAndOriginalIndicesRemainStable)
    {
        VirtualGeometryArtifact decoded;
        ASSERT_TRUE(DeserializeVirtualGeometryArtifact(m_bytes, m_artifact.meshDigest, m_meshes, decoded, m_error))
            << m_error;
        EXPECT_EQ(m_artifact.sourceTriangles, decoded.sourceTriangles);
        EXPECT_EQ(m_meshes.front().lodMeshes.front()->GetIndices32(), (std::vector<uint32>{0, 2, 1, 1, 2, 3}));
        std::vector<uint8> repeated;
        ASSERT_TRUE(SerializeVirtualGeometryArtifact(decoded, m_meshes, repeated, m_error));
        EXPECT_EQ(m_bytes, repeated);
    }

    TEST_F(VirtualGeometryValidation, RejectsStaleInconsistentOrTruncatedBytes)
    {
        for (size_t i = 0; i < m_bytes.size(); ++i)
            Reject(std::vector<uint8>(m_bytes.begin(), m_bytes.begin() + i));
        auto bad = m_bytes;
        bad.back() ^= 1;
        Reject(bad);
        bad = m_bytes;
        bad.push_back(0);
        Reject(bad);
        m_artifact.meshDigest[0] ^= 1;
        Reject(m_bytes);
    }

    TEST_F(VirtualGeometryValidation, RecomputingChecksumDoesNotMaskInvalidSemantics)
    {
        // V1 header, one 44-byte leaf, two ordinals, SHA-256 footer.
        ASSERT_EQ(m_bytes.size(), 64u + 44u + 8u + 32u);
        for (const auto& [offset, value] : std::vector<std::pair<size_t, uint32>>{
                 {0, 0}, {8, 2}, {12, 1}, {16, 63}, {20, 0xffffffffu}, {24, 0xffffffffu}, {28, 1},
                 {64, 1}, {68, 1}, {72, 8}, {76, 1}, {80, 0}, {84, 0x7fc00000u}, {96, 0},
                 {108, 0}, {112, 2}})
        {
            SCOPED_TRACE(offset);
            auto bad = m_bytes;
            for (uint32 i = 0; i < 4; ++i)
                bad[offset+i] = static_cast<uint8>(value >> (8*i));
            const auto digest = Hash::ComputeSHA256(bad.data(), bad.size()-32);
            std::copy(digest.begin(), digest.end(), bad.end()-32);
            Reject(bad);
        }
    }

    TEST_F(VirtualGeometryValidation, SectionCrossingAndNonFiniteInputsFailClosed)
    {
        auto& mesh = *m_meshes.front().lodMeshes.front();
        SubMesh first, second;
        first.indexCount = second.indexCount = 3;
        first.materialId = second.materialId = 7;
        second.indexOffset = 3;
        mesh.SetSubMeshes({first, second});
        Reject(m_bytes);
        m_artifact.clusters.front().triangleCount = 1;
        m_artifact.clusters.push_back({0, 1, 7, 1, 1, {0, 0, 0}, {1, 0, 1}});
        EXPECT_FALSE(SerializeVirtualGeometryArtifact(m_artifact, m_meshes, m_bytes, m_error));
        EXPECT_TRUE(m_bytes.empty());
        m_artifact.sourceTriangles = {0, 1};
        ASSERT_TRUE(SerializeVirtualGeometryArtifact(m_artifact, m_meshes, m_bytes, m_error)) << m_error;
        mesh.SetPositions({Vec3(std::numeric_limits<float>::infinity(), 0, 0),
                           Vec3(1, 0, 0), Vec3(0, 0, 1), Vec3(1, 0, 1)});
        Reject(m_bytes);
    }

    TEST_F(VirtualGeometryValidation, RejectsNonMeshAndUnknownSize)
    {
        std::vector<uint8> bytes{1};
        std::string error;
        const std::vector<uint8> invalid{0, 1, 2};
        for (uint32 limit : {0u, 64u, 65u, 128u})
        {
            EXPECT_FALSE(Tools::BuildVirtualGeometry(invalid, limit, bytes, error));
            EXPECT_FALSE(error.empty());
            EXPECT_TRUE(bytes.empty());
        }
    }
}
