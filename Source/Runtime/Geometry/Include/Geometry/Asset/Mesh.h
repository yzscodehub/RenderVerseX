#pragma once

/**
 * @file Mesh.h
 * @brief Modern mesh class with flexible vertex attributes and submesh support
 *
 * Migrated from found::model::Mesh
 */

#include "Geometry/Asset/VertexAttribute.h"
#include "Core/Math/AABB.h"
#include "Core/Types.h"
#include <unordered_map>
#include <vector>
#include <memory>
#include <string>
#include <optional>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace RVX
{
    /**
     * @brief Index data type for mesh indices
     */
    enum class IndexType
    {
        UInt8,      // 8-bit unsigned integer
        UInt16,     // 16-bit unsigned integer
        UInt32      // 32-bit unsigned integer
    };

    /**
     * @brief Primitive topology type
     */
    enum class PrimitiveType
    {
        Triangles,      // Triangle list
        TriangleStrip,  // Triangle strip
        TriangleFan,    // Triangle fan
        Lines,          // Line list
        LineStrip,      // Line strip
        LineLoop,       // Line loop
        Points          // Point list
    };

    /**
     * @brief Reason a generated tangent basis could not be published.
     *
     * A caller that only needs the historical boolean contract can continue to
     * call Mesh::GenerateTangents().  Importers should prefer the detailed
     * result so malformed assets retain a useful, deterministic diagnostic.
     */
    enum class TangentGenerationFailure : uint8
    {
        None = 0,
        InvalidUVSet,
        InvalidMeshLayout,
        InvalidIndex,
        InvalidVertexData,
        MikkGenerationFailed,
        MikkInvalidOutput,
        ConflictingCornerBasis,
        TopologySplitLimitExceeded,
        TopologySplitByteBudgetExceeded,
        TopologySplitBaseVertexUnsupported,
        TopologySplitCopyFailed,
        UnrecoverableDegenerateBasis
    };

    constexpr uint32 RVX_DEFAULT_TANGENT_TOPOLOGY_SPLIT_VERTEX_LIMIT =
        4u * 1024u * 1024u;
    constexpr size_t RVX_DEFAULT_TANGENT_TOPOLOGY_SPLIT_BYTE_LIMIT =
        512u * 1024u * 1024u;

    /**
     * @brief Outcome and evidence from one tangent-generation attempt.
     *
     * Valid triangles are generated through MikkTSpace.  Triangles with a
     * collapsed geometric or UV parameterization receive a deterministic
     * per-corner fallback only when a finite orthogonal basis can be built.
     */
    struct TangentGenerationResult
    {
        bool success = false;
        TangentGenerationFailure failure = TangentGenerationFailure::None;
        uint32 triangleCount = 0;
        uint32 mikkTriangleCount = 0;
        uint32 fallbackTriangleCount = 0;
        uint32 degenerateGeometryTriangleCount = 0;
        uint32 degenerateUVTriangleCount = 0;
        uint32 mikkRejectedTriangleCount = 0;
        uint32 firstMikkRejectedTriangle = RVX_INVALID_INDEX;
        uint32 fallbackCornerCount = 0;
        bool topologySplit = false;
        uint32 originalVertexCount = 0;
        uint32 publishedVertexCount = 0;
        uint32 splitVertexCount = 0;
    };

    const char* GetTangentGenerationFailureName(
        TangentGenerationFailure failure);

    [[nodiscard]] constexpr TangentGenerationFailure
    ClassifyMikkGenerationResult(bool generated) noexcept
    {
        return generated ? TangentGenerationFailure::None
                         : TangentGenerationFailure::MikkGenerationFailed;
    }

    /**
     * @brief SubMesh definition - a portion of the mesh with a specific material
     */
    struct SubMesh
    {
        uint32_t indexOffset = 0;      // Start index in the index buffer
        uint32_t indexCount = 0;       // Number of indices
        int32_t baseVertex = 0;        // Base vertex offset (for indexed drawing)
        uint32_t materialId = 0;       // Material ID reference
        std::optional<AABB> localBounds;
        std::optional<PrimitiveType> primitive;
        std::string name;
    };

    /**
     * @brief Modern mesh class supporting flexible vertex attributes
     *
     * Features:
     * - Arbitrary vertex attributes (position, normal, uv, etc.)
     * - Multiple index types (8/16/32-bit)
     * - SubMesh support for multi-material meshes
     * - Bounding box computation
     * - Normal and tangent generation
     */
    class Mesh
    {
    public:
        using Ptr = std::shared_ptr<Mesh>;
        using WeakPtr = std::weak_ptr<Mesh>;
        using ConstPtr = std::shared_ptr<const Mesh>;

        /// Mesh name (used for animation target matching, debugging)
        std::string name;

        // =====================================================================
        // Construction
        // =====================================================================

        Mesh() = default;
        ~Mesh() = default;

        // Move semantics
        Mesh(Mesh&&) = default;
        Mesh& operator=(Mesh&&) = default;

        // Disable copy
        Mesh(const Mesh&) = delete;
        Mesh& operator=(const Mesh&) = delete;

        // =====================================================================
        // Vertex Attributes
        // =====================================================================

        /**
         * @brief Add a vertex attribute
         */
        void AddAttribute(const std::string& name, std::unique_ptr<VertexAttribute> attribute);

        /**
         * @brief Template helper to add attribute from vector
         */
        template<typename T>
        void AddAttribute(const std::string& name, const std::vector<T>& data,
                         size_t components, bool normalized = false)
        {
            auto attribute = std::make_unique<VertexAttribute>(data, components, normalized);
            AddAttribute(name, std::move(attribute));
        }

        // Convenience methods for common attributes
        void AddAttribute(const std::string& name, const std::vector<Vec2>& data, bool normalized = false);
        void AddAttribute(const std::string& name, const std::vector<Vec3>& data, bool normalized = false);
        void AddAttribute(const std::string& name, const std::vector<Vec4>& data, bool normalized = false);
        void AddAttribute(const std::string& name, const std::vector<IVec4>& data, bool normalized = false);

        void SetPositions(const std::vector<Vec3>& positions);
        void SetNormals(const std::vector<Vec3>& normals);
        void SetUVs(const std::vector<Vec2>& uvs, const std::string& name = VertexBufferNames::UV);
        void SetColors(const std::vector<Vec4>& colors);
        void SetTangents(const std::vector<Vec4>& tangents);
        void SetBoneData(const std::vector<IVec4>& boneIndices, const std::vector<Vec4>& boneWeights);

        bool HasAttribute(const std::string& name) const;
        const VertexAttribute* GetAttribute(const std::string& name) const;
        const std::unordered_map<std::string, std::unique_ptr<VertexAttribute>>& GetAttributes() const;

        // =====================================================================
        // Index Buffer
        // =====================================================================

        /**
         * @brief Set index data
         */
        template<typename T>
        void SetIndices(const std::vector<T>& indices)
        {
            static_assert(std::is_integral_v<T> && std::is_unsigned_v<T>,
                         "Index type must be unsigned integral");

            if constexpr (sizeof(T) == 1)
                m_indexType = IndexType::UInt8;
            else if constexpr (sizeof(T) == 2)
                m_indexType = IndexType::UInt16;
            else if constexpr (sizeof(T) == 4)
                m_indexType = IndexType::UInt32;

            m_indexData.clear();
            m_indexData.reserve(indices.size() * sizeof(T));
            const uint8_t* rawData = reinterpret_cast<const uint8_t*>(indices.data());
            m_indexData.assign(rawData, rawData + indices.size() * sizeof(T));
            m_indexCount = indices.size();
        }

        void SetIndices(const std::vector<uint32_t>& indices) { SetIndices<uint32_t>(indices); }

        template<typename T>
        std::vector<T> GetTypedIndices() const
        {
            if (m_indexData.empty()) return {};
            const T* typedData = reinterpret_cast<const T*>(m_indexData.data());
            size_t count = m_indexData.size() / sizeof(T);
            return std::vector<T>(typedData, typedData + count);
        }

        std::vector<uint32_t> GetIndices32() const
        {
            std::vector<uint32_t> indices;
            size_t elementSize = 0;
            switch (m_indexType)
            {
                case IndexType::UInt8:  elementSize = sizeof(uint8_t); break;
                case IndexType::UInt16: elementSize = sizeof(uint16_t); break;
                case IndexType::UInt32: elementSize = sizeof(uint32_t); break;
            }

            // A moved-from mesh or mismatched index storage must not be decoded.
            if (elementSize == 0u || m_indexData.size() % elementSize != 0u ||
                m_indexData.size() / elementSize != m_indexCount)
            {
                return indices;
            }
            indices.reserve(m_indexCount);

            switch (m_indexType)
            {
                case IndexType::UInt8:
                    for (size_t i = 0; i < m_indexCount; ++i)
                    {
                        uint8_t value = 0;
                        std::memcpy(&value, m_indexData.data() + i * sizeof(uint8_t), sizeof(uint8_t));
                        indices.push_back(value);
                    }
                    break;
                case IndexType::UInt16:
                    for (size_t i = 0; i < m_indexCount; ++i)
                    {
                        uint16_t value = 0;
                        std::memcpy(&value, m_indexData.data() + i * sizeof(uint16_t), sizeof(uint16_t));
                        indices.push_back(value);
                    }
                    break;
                case IndexType::UInt32:
                    for (size_t i = 0; i < m_indexCount; ++i)
                    {
                        uint32_t value = 0;
                        std::memcpy(&value, m_indexData.data() + i * sizeof(uint32_t), sizeof(uint32_t));
                        indices.push_back(value);
                    }
                    break;
            }

            return indices;
        }

        const std::vector<uint8_t>& GetIndexData() const { return m_indexData; }
        size_t GetIndexCount() const { return m_indexCount; }
        IndexType GetIndexType() const { return m_indexType; }
        size_t GetVertexCount() const { return m_vertexCount; }

        // =====================================================================
        // Primitive Type
        // =====================================================================

        PrimitiveType GetPrimitiveType() const { return m_primitiveType; }
        void SetPrimitiveType(PrimitiveType type) { m_primitiveType = type; }

        // =====================================================================
        // Bounding Box
        // =====================================================================

        void SetBoundingBox(const Vec3& min, const Vec3& max);
        const std::optional<AABB>& GetBoundingBox() const { return m_boundingBox; }
        bool ComputeBoundingBox();

        // =====================================================================
        // SubMesh Management
        // =====================================================================

        const std::vector<SubMesh>& GetSubMeshes() const { return m_subMeshes; }
        void SetSubMeshes(std::vector<SubMesh> subMeshes) { m_subMeshes = std::move(subMeshes); }
        void AddSubMesh(const SubMesh& sm) { m_subMeshes.push_back(sm); }
        void ClearSubMeshes() { m_subMeshes.clear(); }
        bool HasSubMeshes() const { return !m_subMeshes.empty(); }
        bool ValidateSubMeshes() const;
        /** @brief Leave existing bounds untouched if any index or position stream is invalid. */
        void ComputeSubMeshBounds();

        // =====================================================================
        // Geometry Generation
        // =====================================================================

        /** @brief Check the packed float3 position stream and its vertex count. */
        bool IsValid() const;
        /** @brief Generate smooth normals for an indexed triangle list with zero base vertices. */
        bool GenerateNormals();
        /**
         * @brief Expand an indexed triangle list to face corners and generate
         *        one flat normal per corner.
         * @note Existing tangent data is discarded because it is no longer
         *       valid after the normal basis changes.
         */
        bool GenerateFlatNormalsTriList();
        /**
         * @brief Generate one tangent basis from the texture-coordinate set
         * associated with the normal texture.
         */
        bool GenerateTangents(uint32 uvSet = 0);

        /**
         * @brief Generate tangents and retain the reason/counters on failure.
         *
         * This is the diagnostic form of GenerateTangents(); it does not
         * publish a partial tangent attribute when generation fails.
         */
        TangentGenerationResult GenerateTangentsDetailed(
            uint32 uvSet = 0,
            bool allowTopologySplit = false,
            uint32 topologySplitVertexLimit =
                RVX_DEFAULT_TANGENT_TOPOLOGY_SPLIT_VERTEX_LIMIT,
            size_t topologySplitByteLimit =
                RVX_DEFAULT_TANGENT_TOPOLOGY_SPLIT_BYTE_LIMIT);
        Ptr Clone() const;

        /**
         * @brief Compute vertex normals for a triangle list
         * @note Static utility function for use without a Mesh instance
         */
        static std::vector<Vec3> ComputeVertexNormalsTriList(
            const std::vector<Vec3>& positions,
            const std::vector<uint32_t>& indices);

    private:
        // Vertex attributes
        std::unordered_map<std::string, std::unique_ptr<VertexAttribute>> m_attributes;

        // Index data
        std::vector<uint8_t> m_indexData;
        size_t m_indexCount = 0;
        IndexType m_indexType = IndexType::UInt32;

        // Geometry info
        size_t m_vertexCount = 0;
        PrimitiveType m_primitiveType = PrimitiveType::Triangles;

        // Bounding box
        mutable std::optional<AABB> m_boundingBox;

        // SubMeshes
        std::vector<SubMesh> m_subMeshes;

        void UpdateVertexCount();
    };

    // =========================================================================
    // Mesh Factory Functions
    // =========================================================================
    namespace MeshFactory
    {
        Mesh::Ptr CreateTriangle();
        Mesh::Ptr CreateQuad();
        Mesh::Ptr CreateCube();
        Mesh::Ptr CreateSphere(int segments = 32, int rings = 16);
        Mesh::Ptr CreateCylinder(int segments = 32, float height = 2.0f);
        Mesh::Ptr CreatePlane(float width = 2.0f, float height = 2.0f,
                             int widthSegments = 1, int heightSegments = 1);
    }

} // namespace RVX
