#include "Resources/RenderResourceRegistry.h"

#include "Core/Assert.h"
#include "RenderContracts/RenderWorkBudget.h"
#include "Resources/RenderRetirementQueue.h"
#include "Runtime/RenderResourceStatusTable.h"
#include "RHI/RHICommandContext.h"

#include <algorithm>
#include <array>
#include <bitset>
#include <cmath>
#include <cstring>
#include <limits>
#include <new>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>

namespace RVX
{
namespace
{
    constexpr uint64 RASTER_RESOURCE_SEMANTIC_FNV_OFFSET =
        0xCBF29CE484222325ull;
    constexpr uint64 RASTER_RESOURCE_SEMANTIC_FNV_PRIME =
        0x100000001B3ull;
    constexpr uint64 RASTER_MESH_MATERIAL_SEMANTIC_DOMAIN =
        0x5256584D4553484Bull; // "RVXMESHK"
    constexpr uint64 RASTER_DEPTH_GEOMETRY_DOMAIN =
        0x5256584445505448ull; // "RVXDEPTH"

    void HashRasterResourceSemanticByte(uint64& hash, uint8 value) noexcept
    {
        hash ^= value;
        hash *= RASTER_RESOURCE_SEMANTIC_FNV_PRIME;
    }

    template <typename TUnsigned>
    void HashRasterResourceSemanticUnsigned(uint64& hash,
                                            TUnsigned value) noexcept
    {
        static_assert(std::is_unsigned_v<TUnsigned>);
        for (uint32 byteIndex = 0; byteIndex < sizeof(TUnsigned); ++byteIndex)
        {
            HashRasterResourceSemanticByte(
                hash,
                static_cast<uint8>(value >> (byteIndex * 8U)));
        }
    }

    bool IsExactStream(const UploadByteRange& range, uint64 count,
                       uint32 stride, size_t available) noexcept
    {
        return range.stride == stride && range.offset <= available &&
               range.size <= available - range.offset &&
               range.size % stride == 0 && range.size / stride == count;
    }

    bool IsVirtualGeometryStream(RenderMeshBufferSemantic semantic) noexcept
    {
        return semantic == RenderMeshBufferSemantic::VirtualGeometryLeaves ||
               semantic == RenderMeshBufferSemantic::VirtualGeometryTriangles;
    }

    // ResourceUploadRequest validates the mesh, leaf membership and original
    // index order. Validate the source-to-stream layout before retaining it.
    bool HasVirtualGeometryLayout(const MeshUploadPayload& payload)
    {
        const auto& vg = *payload.virtualGeometry;
        const auto& info = payload.createInfo;
        const auto size = payload.bytes.size();
        const uint64 leafCount = vg.leaves.size / sizeof(VirtualGeometryUploadLeaf);
        if (!vg.streamGeneration || vg.modelDigest == Hash::SHA256Digest{} ||
            vg.meshDigest == Hash::SHA256Digest{} || vg.directoryDigest == Hash::SHA256Digest{} ||
            vg.meshIndex > vg.firstPage || (vg.meshIndex == 0u) != (vg.firstPage == 0u) ||
            vg.materialId == RVX_INVALID_INDEX || !vg.pageCount || vg.pageCount > leafCount ||
            uint64{vg.firstPage} + vg.pageCount > RVX_INVALID_INDEX ||
            !info.vertexCount || !info.indexCount || info.indexCount % 3u ||
            info.indexType != MeshUploadIndexType::UInt32 ||
            info.topology != MeshUploadPrimitiveTopology::Triangles || payload.submeshes.size() != 1 ||
            payload.submeshes[0].baseVertex || payload.submeshes[0].indexOffset ||
            payload.submeshes[0].indexCount != info.indexCount || payload.submeshes[0].topology != info.topology ||
            payload.boneIndexRange.size || payload.boneWeightRange.size ||
            !IsExactStream(payload.indexRange, info.indexCount, sizeof(uint32), size) ||
            !IsExactStream(payload.positionRange, info.vertexCount, 3u * sizeof(float32), size) ||
            !IsExactStream(vg.leaves, leafCount, sizeof(VirtualGeometryUploadLeaf), size) ||
            !IsExactStream(vg.triangles, info.indexCount / 3u, sizeof(VirtualGeometryUploadTriangle), size) ||
            leafCount > info.indexCount / 3u || info.indexCount / 3u > leafCount * 128u ||
            vg.leaves.offset % 4u || vg.leaves.offset + vg.leaves.size != vg.triangles.offset ||
            vg.triangles.offset + vg.triangles.size != size)
            return false;
        uint64 end = 0;
        for (const auto* stream : {&payload.positionRange, &payload.indexRange, &payload.normalRange,
                                   &payload.tangentRange, &payload.uvRange, &payload.uv1Range})
        {
            if (stream->offset > vg.leaves.offset || stream->size > vg.leaves.offset - stream->offset)
                return false;
            end = (std::max)(end, stream->offset + stream->size);
        }
        return vg.leaves.offset - end < 4u;
    }

    bool MatchesVirtualStream(const RHIBuffer& buffer, const UploadByteRange& range,
                              uint64 estimatedBytes, const RHIBufferAccessSnapshot& access)
    {
        return buffer.GetResourceInstanceId().IsValid() && buffer.GetSize() == range.size &&
            estimatedBytes == range.size && buffer.GetStride() == range.stride &&
            buffer.GetUsage() == (RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource | RHIBufferUsage::CopyDst) &&
            buffer.GetMemoryType() == RHIMemoryType::Default &&
            access == MakeRHIBufferAccessSnapshot(RHIResourceState::Common, RHIShaderStage::All,
                                                   GPUQueueDomain::Graphics, RHIContentValidity::Valid);
    }

    // Inspect the actual RHI objects before retiring an old version, and again
    // when a graph borrows the committed pair. No vertex or index aliases.
    std::optional<RenderVirtualGeometryBuffers> InspectVirtualGeometry(
        const RenderMeshResourceData& mesh)
    {
        if (!mesh.virtualGeometry) return std::nullopt;
        RenderVirtualGeometryBuffers result;
        result.metadata = *mesh.virtualGeometry;
        bool position = false, index = false;
        for (const auto& owned : mesh.buffers)
        {
            auto* buffer = owned.buffer.Get();
            if (!buffer || !buffer->GetResourceInstanceId().IsValid()) return std::nullopt;
            if (owned.semantic == RenderMeshBufferSemantic::Position)
                position = HasFlag(buffer->GetUsage(), RHIBufferUsage::Vertex) &&
                    buffer->GetStride() == 12 && buffer->GetSize() == mesh.createInfo.vertexCount * 12u;
            if (owned.semantic == RenderMeshBufferSemantic::Index)
                index = HasFlag(buffer->GetUsage(), RHIBufferUsage::Index) &&
                    buffer->GetStride() == 4 && buffer->GetSize() == mesh.createInfo.indexCount * 4u;
            if (!IsVirtualGeometryStream(owned.semantic)) continue;
            const bool leaf = owned.semantic == RenderMeshBufferSemantic::VirtualGeometryLeaves;
            const auto& range = leaf ? result.metadata.leaves : result.metadata.triangles;
            auto& stream = leaf ? result.leaves : result.triangles;
            if (stream || !MatchesVirtualStream(*buffer, range, owned.estimatedBytes, owned.accessSnapshot))
                return std::nullopt;
            stream = buffer;
            (leaf ? result.leavesAccess : result.trianglesAccess) = owned.accessSnapshot;
        }
        if (!position || !index || !result.leaves || !result.triangles ||
            result.leaves->GetResourceInstanceId() == result.triangles->GetResourceInstanceId())
            return std::nullopt;
        return result;
    }

    [[nodiscard]] AABB MeasurePositionBounds(const MeshUploadPayload& payload) noexcept
    {
        const auto bytes = GetUploadPayloadBytes(payload);
        const auto& range = payload.positionRange;
        const auto count = payload.createInfo.vertexCount;
        if (count == 0 || !IsExactStream(range, count, sizeof(Vec3), bytes.size()))
            return {};

        // Include unreferenced vertices as well. A conservative box can
        // cover all submeshes and either index width without an index scan.
        AABB bounds;
        for (uint64 i = 0; i < count; ++i)
        {
            Vec3 p;
            std::memcpy(&p, bytes.data() + range.offset + i * sizeof(Vec3), sizeof(Vec3));
            if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z))
                return {};
            bounds.Expand(p);
        }
        return bounds;
    }

    // A rigid local box has exactly two outward triangles per face. Reject
    // other shapes without walking their vertex or index streams.
    [[nodiscard]] std::optional<AABB> ProveSolidBox(
        const MeshUploadPayload& payload, const MeshUploadSubmesh& part) noexcept
    {
        const auto& info = payload.createInfo;
        if (part.topology != MeshUploadPrimitiveTopology::Triangles || part.indexCount != 36 ||
            static_cast<uint64>(part.indexOffset) + part.indexCount > info.indexCount ||
            payload.boneIndexRange.size || payload.boneWeightRange.size)
            return std::nullopt;

        const auto bytes = GetUploadPayloadBytes(payload);
        uint32 stride = 0;
        switch (info.indexType)
        {
        case MeshUploadIndexType::UInt8: stride = sizeof(uint8); break;
        case MeshUploadIndexType::UInt16: stride = sizeof(uint16); break;
        case MeshUploadIndexType::UInt32: stride = sizeof(uint32); break;
        default: return std::nullopt;
        }
        if (!IsExactStream(payload.indexRange, info.indexCount, stride, bytes.size()) ||
            !IsExactStream(payload.positionRange, info.vertexCount, sizeof(Vec3), bytes.size()) ||
            (payload.uv1Range.size &&
             !IsExactStream(payload.uv1Range, info.vertexCount, sizeof(Vec2), bytes.size())))
            return std::nullopt;

        AABB bounds;
        std::array<Vec3, 36> positions;
        const auto* indices = bytes.data() + payload.indexRange.offset +
                              static_cast<uint64>(part.indexOffset) * stride;
        for (auto& position : positions)
        {
            uint32 raw = 0;
            if (stride == sizeof(uint8))
                raw = *indices;
            else if (stride == sizeof(uint16))
            {
                uint16 narrow;
                std::memcpy(&narrow, indices, sizeof(narrow));
                raw = narrow;
            }
            else
                std::memcpy(&raw, indices, sizeof(raw));
            indices += stride;
            const int64 vertex = static_cast<int64>(raw) + part.baseVertex;
            if (vertex < 0 || static_cast<uint64>(vertex) >= info.vertexCount ||
                vertex > std::numeric_limits<uint32>::max())
                return std::nullopt;
            const auto index = static_cast<uint64>(vertex);
            std::memcpy(&position, bytes.data() + payload.positionRange.offset +
                                   index * sizeof(Vec3), sizeof(Vec3));
            if (!std::isfinite(position.x) || !std::isfinite(position.y) || !std::isfinite(position.z))
                return std::nullopt;
            if (payload.uv1Range.size)
            {
                Vec2 uv;
                std::memcpy(&uv, bytes.data() + payload.uv1Range.offset + index * sizeof(Vec2), sizeof(uv));
                if (!std::isfinite(uv.x) || !std::isfinite(uv.y) || (uv.x == -32768.0f && uv.y > 0.0f))
                    return std::nullopt;
            }
            bounds.Expand(position);
        }

        const auto& low = bounds.GetMin();
        const auto& high = bounds.GetMax();
        for (uint32 axis = 0; axis < 3; ++axis)
            if (!(high[axis] > low[axis]) || !std::isfinite(high[axis] - low[axis]))
                return std::nullopt;

        // Weld UV and normal seams by exact position. Corner bits let us
        // check the winding in a unit cube without floating-point tolerances.
        std::array<uint32, 36> corners{};
        for (size_t i = 0; i < positions.size(); ++i)
        {
            for (uint32 axis = 0; axis < 3; ++axis)
            {
                if (positions[i][axis] == high[axis])
                    corners[i] |= 1u << axis;
                else if (positions[i][axis] != low[axis])
                    return std::nullopt;
            }
        }

        std::array<uint32, 6> faces{};
        std::array<uint32, 8> outgoing{}, incoming{};
        for (size_t i = 0; i < corners.size(); i += 3)
        {
            const uint32 a = corners[i], b = corners[i + 1], c = corners[i + 2];
            const uint32 varying = (a ^ b) | (a ^ c);
            const uint32 axis = varying == 6 ? 0 : varying == 5 ? 1 : varying == 3 ? 2 : 3;
            if (axis == 3)
                return std::nullopt;
            const uint32 side = (a >> axis) & 1u;
            const auto delta = [a](uint32 vertex, uint32 coordinate)
            {
                return static_cast<int>((vertex >> coordinate) & 1u) -
                       static_cast<int>((a >> coordinate) & 1u);
            };
            const uint32 u = (axis + 1) % 3, v = (axis + 2) % 3;
            const int area = delta(b, u) * delta(c, v) - delta(b, v) * delta(c, u);
            if (area != (side ? 1 : -1) || ++faces[2 * axis + side] > 2)
                return std::nullopt;
            for (size_t edge = 0; edge < 3; ++edge)
            {
                const uint32 from = corners[i + edge];
                const uint32 to = corners[i + (edge + 1) % 3];
                if (outgoing[from] & (1u << to))
                    return std::nullopt;
                outgoing[from] |= 1u << to;
                incoming[to] |= 1u << from;
            }
        }
        // Twelve triangles, at most two per face. Every edge (including
        // each face diagonal) must also occur exactly once in reverse.
        if (outgoing != incoming || std::find(outgoing.begin(), outgoing.end(), 0u) != outgoing.end())
            return std::nullopt;
        return bounds;
    }

    /** Finds the marks in the vertices that each submesh uses. A submesh with a broken index has none. */
    void FindSurfaceMarks(const MeshUploadPayload& payload, RenderMeshResourceData& mesh)
    {
        const auto& info = payload.createInfo;
        const auto bytes = GetUploadPayloadBytes(payload);
        // The direct velocity pass consumes R32_UINT indices and float2 UV1.
        // Other layouts remain available to their existing consumers.
        if (!payload.uv1Range.size || !info.vertexCount || !info.indexCount ||
            info.indexType != MeshUploadIndexType::UInt32 ||
            !IsExactStream(payload.uv1Range, info.vertexCount, sizeof(Vec2), bytes.size()) ||
            !IsExactStream(payload.positionRange, info.vertexCount, sizeof(Vec3), bytes.size()) ||
            !IsExactStream(payload.indexRange, info.indexCount, sizeof(uint32), bytes.size()))
            return;

        const auto findMarks = [&](const MeshUploadSubmesh& part) -> MeshSurfaceMarks
        {
            if (part.topology != MeshUploadPrimitiveTopology::Triangles || part.indexCount == 0 ||
                part.indexCount % 3 != 0 || static_cast<uint64>(part.indexOffset) + part.indexCount > info.indexCount)
                return {};

            MeshSurfaceMarks marks;
            for (uint64 i = 0; i < part.indexCount; ++i)
            {
                uint32 rawIndex = 0;
                std::memcpy(&rawIndex,
                            bytes.data() + payload.indexRange.offset + (part.indexOffset + i) * sizeof(uint32),
                            sizeof(rawIndex));
                const int64 vertex = static_cast<int64>(rawIndex) + part.baseVertex;
                if (vertex < 0 || static_cast<uint64>(vertex) >= info.vertexCount)
                    return {};
                Vec2 uv;
                std::memcpy(&uv, bytes.data() + payload.uv1Range.offset + static_cast<uint64>(vertex) * sizeof(Vec2),
                            sizeof(uv));
                if (!std::isfinite(uv.x) || !std::isfinite(uv.y))
                    return {};
                // The same tests as in Wind.hlsli. Go through the whole range,
                // so that a bad index further on is still found.
                marks.foliage |= std::abs(uv.x + 32768.0f) < 0.125f;
                marks.bends |= uv.x == -32768.0f && uv.y > 0.0f;
                marks.ground |= std::abs(uv.x + 16384.0f) < 0.125f;
            }
            return marks;
        };
        if (mesh.submeshes.empty())
        {
            if (info.indexCount <= std::numeric_limits<uint32>::max())
                mesh.surfaceMarks = {findMarks({0, static_cast<uint32>(info.indexCount), 0, info.topology})};
            return;
        }
        for (size_t index = 0; index < mesh.submeshes.size(); ++index)
        {
            const MeshSurfaceMarks marks = findMarks(mesh.submeshes[index]);
            if (marks.foliage || marks.ground)
            {
                mesh.surfaceMarks.resize(index + 1);
                mesh.surfaceMarks[index] = marks;
            }
        }
    }

} // namespace

    const AABB* RenderMeshResourceData::FindSolidBox(uint32 submeshIndex) const noexcept
    {
        const auto it = std::lower_bound(m_solidBoxes.begin(), m_solidBoxes.end(), submeshIndex,
            [](const SolidBox& box, uint32 index) { return box.submeshIndex < index; });
        return it != m_solidBoxes.end() && it->submeshIndex == submeshIndex ? &it->bounds : nullptr;
    }

    RenderResourceRegistry::~RenderResourceRegistry()
    {
        RVX_ASSERT_MSG(m_entries.empty(),
                       "Exact registry requires explicit Render shutdown");
    }

    bool RenderResourceRegistry::Initialize(
        RenderResourceStatusTable* statusTable,
        RenderRetirementQueue* retirementQueue)
    {
        Shutdown();
        if (statusTable == nullptr || retirementQueue == nullptr)
        {
            return false;
        }
        constexpr uint32 RVX_INDEXED_RESOURCE_SLOTS = 16u * 1024u;
        try
        {
            m_slotIndex.assign(std::min(statusTable->GetCapacity(), RVX_INDEXED_RESOURCE_SLOTS),
                               nullptr);
        }
        catch (const std::bad_alloc&)
        {
            m_slotIndex.clear(); // All lookups can fall back to the owning map.
        }
        m_statusTable = statusTable;
        m_retirementQueue = retirementQueue;
        BumpContentRevision();
        return true;
    }

    void RenderResourceRegistry::Shutdown()
    {
        const bool hadState = !m_entries.empty() || m_statusTable != nullptr ||
                              m_retirementQueue != nullptr;
        m_slotIndex.clear();
        m_entries.clear();
        m_retirementQueue = nullptr;
        m_statusTable = nullptr;
        if (hadState)
            BumpContentRevision();
    }

    bool RenderResourceRegistry::BeginPending(
        RenderResourceHandle handle,
        RenderResourceKind kind,
        const std::vector<RenderResourceHandle>& dependencies,
        RenderResourceContentOperation operation,
        uint64 sourceRevision)
    {
        return BeginPending(handle,
                            kind,
                            dependencies,
                            AssetId{},
                            operation,
                            sourceRevision);
    }

    bool RenderResourceRegistry::BeginPending(
        RenderResourceHandle handle,
        RenderResourceKind kind,
        const std::vector<RenderResourceHandle>& dependencies,
        AssetId assetId,
        RenderResourceContentOperation operation,
        uint64 sourceRevision)
    {
        if (m_statusTable == nullptr || m_retirementQueue == nullptr ||
            !handle.IsValid() || kind == RenderResourceKind::Invalid ||
            (operation != RenderResourceContentOperation::Create &&
             operation != RenderResourceContentOperation::Replace) ||
            (operation == RenderResourceContentOperation::Replace &&
             sourceRevision == 0))
        {
            return false;
        }

        const RenderResourceStatus status = m_statusTable->Query(handle);
        const RenderResourcePublicState expectedState =
            operation == RenderResourceContentOperation::Replace
                ? RenderResourcePublicState::Replacing
                : RenderResourcePublicState::Uploading;
        if (status.code != RenderResourceStatusCode::Current ||
            status.state != expectedState)
        {
            return false;
        }

        auto existing = m_entries.find(handle.slot);
        if (operation == RenderResourceContentOperation::Create)
        {
            if (existing != m_entries.end() &&
                (existing->second.generation != handle.generation ||
                 existing->second.pending.has_value() ||
                 existing->second.committed.has_value()))
            {
                return false;
            }
        }
        else if (existing == m_entries.end() ||
                 existing->second.generation != handle.generation ||
                 existing->second.kind != kind ||
                 existing->second.assetId != assetId ||
                 existing->second.pending.has_value() ||
                 !existing->second.committed.has_value() ||
                 sourceRevision <= existing->second.lastAcceptedSourceRevision)
        {
            return false;
        }

        auto makePendingData = [kind]() -> std::optional<RenderResourceGPUData>
        {
            switch (kind)
            {
                case RenderResourceKind::Mesh:
                    return RenderMeshResourceData{};
                case RenderResourceKind::Texture:
                    return RenderTextureResourceData{};
                case RenderResourceKind::Material:
                    return RenderMaterialResourceData{};
                case RenderResourceKind::Invalid:
                default:
                    return std::nullopt;
            }
        };
        std::optional<RenderResourceGPUData> pending = makePendingData();
        if (!pending)
        {
            return false;
        }

        if (operation == RenderResourceContentOperation::Replace)
        {
            Entry& entry = existing->second;
            entry.pending = std::move(pending);
            entry.pendingOperation = operation;
            entry.pendingSourceRevision = sourceRevision;
            entry.lastAcceptedSourceRevision = sourceRevision;
            entry.pendingDependencies = dependencies;
            return true;
        }

        Entry entry;
        entry.generation = handle.generation;
        entry.assetId = assetId;
        entry.kind = kind;
        entry.pendingDependencies = dependencies;
        entry.pending = std::move(pending);
        entry.pendingOperation = operation;
        entry.pendingSourceRevision = sourceRevision;
        entry.lastAcceptedSourceRevision = sourceRevision;
        auto it = m_entries.insert_or_assign(handle.slot, std::move(entry)).first;
        if (handle.slot < m_slotIndex.size())
            m_slotIndex[handle.slot] = &it->second;
        return true;
    }

    bool RenderResourceRegistry::SetPendingDeviceLease(
        RenderResourceHandle handle, std::shared_ptr<RenderWorkLease> lease)
    {
        Entry* entry = FindExact(handle);
        // The render thread owns the lease exclusively until retirement.
        // Reject accidental aliases; use_count is not a synchronization mechanism.
        if (!entry || !entry->pending || entry->pendingDeviceLease ||
            !lease || lease.use_count() != 1)
        {
            return false;
        }
        const RenderWorkBytes charge = lease->GetBytes();
        if (charge.resident == 0 || charge != RenderWorkBytes{.resident = charge.resident})
        {
            return false;
        }
        entry->pendingDeviceLease = std::move(lease);
        return true;
    }

    uint64 RenderResourceRegistry::GetCommittedDeviceBytes(
        RenderResourceHandle handle) const noexcept
    {
        const Entry* entry = FindExact(handle);
        return entry && entry->committedDeviceLease
            ? entry->committedDeviceLease->GetBytes().resident : 0;
    }

    bool RenderResourceRegistry::AddPendingMeshBuffer(
        RenderResourceHandle handle,
        RenderMeshBufferSemantic semantic,
        RHIBufferRef buffer,
        uint64 estimatedBytes,
        const RHIBufferAccessSnapshot& finalAccess)
    {
        Entry* entry = FindExact(handle);
        if (entry == nullptr || !entry->pending || !buffer)
        {
            return false;
        }
        auto* mesh = std::get_if<RenderMeshResourceData>(&*entry->pending);
        if (mesh == nullptr)
        {
            return false;
        }
        if (mesh->m_virtualGeometrySubmitted) return false;
        if (IsVirtualGeometryStream(semantic))
        {
            if (!mesh->virtualGeometry) return false;
            const auto& vg = *mesh->virtualGeometry;
            const auto& range = semantic == RenderMeshBufferSemantic::VirtualGeometryLeaves
                ? vg.leaves : vg.triangles;
            if (!MatchesVirtualStream(*buffer, range, estimatedBytes, finalAccess)) return false;
        }
        for (const RenderOwnedBuffer& owned : mesh->buffers)
        {
            if (owned.semantic == semantic || (mesh->virtualGeometry &&
                owned.buffer->GetResourceInstanceId() == buffer->GetResourceInstanceId()))
            {
                return false;
            }
        }
        mesh->buffers.push_back(RenderOwnedBuffer{
            semantic,
            std::move(buffer),
            estimatedBytes,
            finalAccess});
        return true;
    }

    bool RenderResourceRegistry::SetPendingMeshMetadata(
        RenderResourceHandle handle,
        const MeshUploadCreateInfo& createInfo,
        const std::vector<MeshUploadSubmesh>& submeshes)
    {
        return StorePendingMeshMetadata(handle, createInfo, submeshes, nullptr);
    }

    bool RenderResourceRegistry::SetPendingMeshMetadata(
        RenderResourceHandle handle,
        const MeshUploadPayload& payload)
    {
        return StorePendingMeshMetadata(handle, payload.createInfo, payload.submeshes, &payload);
    }

    bool RenderResourceRegistry::StorePendingMeshMetadata(
        RenderResourceHandle handle,
        const MeshUploadCreateInfo& createInfo,
        const std::vector<MeshUploadSubmesh>& submeshes,
        const MeshUploadPayload* payload)
    {
        Entry* entry = FindExact(handle);
        if (entry == nullptr || !entry->pending)
        {
            return false;
        }
        auto* mesh = std::get_if<RenderMeshResourceData>(&*entry->pending);
        if (mesh == nullptr)
        {
            return false;
        }
        if (mesh->virtualGeometry) return false;
        if (payload && payload->virtualGeometry)
        {
            if (!mesh->buffers.empty() || !HasVirtualGeometryLayout(*payload)) return false;
            mesh->virtualGeometry = payload->virtualGeometry;
        }
        mesh->createInfo = createInfo;
        mesh->submeshes = submeshes;
        mesh->cookedRasterOrderKey = payload ? payload->cookedRasterOrderKey : 0;
        mesh->uploadedPositionBounds = payload ? MeasurePositionBounds(*payload) : AABB{};
        mesh->surfaceMarks.clear();
        mesh->m_solidBoxes.clear();
        if (payload)
        {
            FindSurfaceMarks(*payload, *mesh);
            if (submeshes.empty() && createInfo.indexCount == 36)
            {
                if (const auto bounds = ProveSolidBox(*payload, {0, 36, 0, createInfo.topology}))
                    mesh->m_solidBoxes.push_back({0, *bounds});
            }
            for (size_t i = 0; i < submeshes.size(); ++i)
            {
                if (const auto bounds = ProveSolidBox(*payload, submeshes[i]))
                    mesh->m_solidBoxes.push_back({static_cast<uint32>(i), *bounds});
            }
        }
        return true;
    }

    bool RenderResourceRegistry::SetPendingTexture(
        RenderResourceHandle handle,
        RHITextureRef texture,
        uint64 estimatedBytes,
        const RHITextureAccessSnapshot& finalAccess)
    {
        Entry* entry = FindExact(handle);
        if (entry == nullptr || !entry->pending || !texture)
        {
            return false;
        }
        auto* data = std::get_if<RenderTextureResourceData>(&*entry->pending);
        if (data == nullptr || data->texture)
        {
            return false;
        }
        data->texture = std::move(texture);
        data->estimatedBytes = estimatedBytes;
        data->accessSnapshot = finalAccess;
        return true;
    }

    bool RenderResourceRegistry::SetPendingMaterialConstants(
        RenderResourceHandle handle,
        RHIBufferRef constants,
        uint64 estimatedBytes,
        const RHIBufferAccessSnapshot& finalAccess)
    {
        Entry* entry = FindExact(handle);
        if (entry == nullptr || !entry->pending || !constants)
        {
            return false;
        }
        auto* data = std::get_if<RenderMaterialResourceData>(&*entry->pending);
        if (data == nullptr || data->constants)
        {
            return false;
        }
        data->constants = std::move(constants);
        data->constantBytes = estimatedBytes;
        data->constantsAccessSnapshot = finalAccess;
        return true;
    }

    bool RenderResourceRegistry::SetPendingMaterialMetadata(
        RenderResourceHandle handle,
        const MaterialUploadPayload& payload)
    {
        std::string validationError;
        if (!ValidateMaterialUploadPayload(payload, validationError))
        {
            return false;
        }
        Entry* entry = FindExact(handle);
        if (entry == nullptr || !entry->pending)
        {
            return false;
        }
        auto* data = std::get_if<RenderMaterialResourceData>(&*entry->pending);
        if (data == nullptr || data->metadataValid)
        {
            return false;
        }
        data->sourceData = payload.sourceData;
        data->textureBindings = payload.textureBindings;
        data->staticDescriptor = payload.staticDescriptor;
        data->cookedRasterOrderKey = payload.cookedRasterOrderKey;
        data->metadataValid = true;
        return true;
    }

    bool RenderResourceRegistry::AddPendingMaterialSampler(
        RenderResourceHandle handle,
        RHISamplerRef sampler)
    {
        Entry* entry = FindExact(handle);
        if (entry == nullptr || !entry->pending || !sampler)
        {
            return false;
        }
        auto* data = std::get_if<RenderMaterialResourceData>(&*entry->pending);
        if (data == nullptr)
        {
            return false;
        }
        data->samplers.push_back(std::move(sampler));
        return true;
    }

    bool RenderResourceRegistry::SetPendingCompletion(
        RenderResourceHandle handle,
        const GPUCompletionToken& completion)
    {
        Entry* entry = FindExact(handle);
        if (entry == nullptr || !entry->pending)
        {
            return false;
        }
        if (!MergeGPUCompletionToken(entry->lastUse, completion)) return false;
        if (auto* mesh = std::get_if<RenderMeshResourceData>(&*entry->pending);
            mesh && mesh->virtualGeometry && completion.count)
            mesh->m_virtualGeometrySubmitted = true;
        return true;
    }

    bool RenderResourceRegistry::Commit(RenderResourceHandle handle)
    {
        Entry* entry = FindExact(handle);
        if (entry == nullptr || !entry->pending ||
            (entry->pendingDeviceLease && !entry->pendingDeviceLease->IsValid()))
        {
            return false;
        }
        // CompleteInFlight calls Commit only after the submission is satisfied.
        // Validate this pending pair before the replacement retires any old streams.
        if (const auto* mesh = std::get_if<RenderMeshResourceData>(&*entry->pending);
            mesh && mesh->virtualGeometry &&
            (!mesh->m_virtualGeometrySubmitted || !InspectVirtualGeometry(*mesh)))
            return false;
        if (entry->pendingOperation == RenderResourceContentOperation::Create)
        {
            if (entry->committed)
            {
                return false;
            }
        }
        else if (entry->pendingOperation == RenderResourceContentOperation::Replace)
        {
            if (!entry->committed)
            {
                return false;
            }
            // A replacement becomes visible only after every prior use of the
            // committed content and the replacement upload are covered by the
            // entry token. RetireData transfers old strong references before
            // the new content is published.
            if (!RetireData(*entry, RetireScope::Committed))
            {
                return false;
            }
        }
        else
        {
            return false;
        }

        entry->committed = std::move(entry->pending);
        entry->committedDeviceLease = std::move(entry->pendingDeviceLease);
        entry->pending.reset();
        entry->dependencies = std::move(entry->pendingDependencies);
        entry->pendingDependencies.clear();
        entry->committedSourceRevision = entry->pendingSourceRevision;
        entry->pendingSourceRevision = 0;
        entry->pendingOperation = RenderResourceContentOperation::Create;
        entry->contentRevision = BumpContentRevision();
        return true;
    }

    bool RenderResourceRegistry::RetirePending(RenderResourceHandle handle)
    {
        Entry* entry = FindExact(handle);
        if (entry == nullptr || !entry->pending)
        {
            return false;
        }
        if (!RetireData(*entry, RetireScope::Pending))
        {
            return false;
        }
        entry->pendingDependencies.clear();
        entry->pendingSourceRevision = 0;
        entry->pendingOperation = RenderResourceContentOperation::Create;
        const bool hasCommitted = entry->committed.has_value();
        if (!hasCommitted)
        {
            EraseSlot(handle.slot);
        }
        // A failed replacement preserves the prior committed data and its
        // content revision. Consumers must not rebuild against an update that
        // never became visible.
        if (!hasCommitted)
            BumpContentRevision();
        return true;
    }

    bool RenderResourceRegistry::Release(RenderResourceHandle handle)
    {
        Entry* entry = FindExact(handle);
        if (entry == nullptr)
        {
            return true;
        }
        if (!RetireData(*entry, RetireScope::Both))
        {
            return false;
        }
        EraseSlot(handle.slot);
        BumpContentRevision();
        return true;
    }

    bool RenderResourceRegistry::MergeLastUse(
        RenderResourceHandle handle,
        const GPUCompletionToken& completion)
    {
        Entry* entry = FindExact(handle);
        return entry != nullptr &&
               MergeGPUCompletionToken(entry->lastUse, completion);
    }

    bool RenderResourceRegistry::MergeLastUseClosure(
        std::span<const RenderResourceHandle> roots,
        const GPUCompletionToken& completion)
    {
        // Registry nodes remain stable throughout this render-owner operation.
        // Validate generation before testing the slot bit so a stale duplicate
        // can never hide behind a valid root. Sparse slots use node identity.
        std::bitset<16384> visited;
        std::vector<Entry*> closure;
        closure.reserve(std::min(roots.size(), m_entries.size()));
        const auto collect = [&](RenderResourceHandle handle)
        {
            if (!handle.IsValid())
                return true;
            Entry* const entry = FindExact(handle);
            if (!entry)
                return false;
            if (handle.slot < visited.size())
            {
                if (visited[handle.slot])
                    return true;
                visited[handle.slot] = true;
            }
            else if (std::find(closure.begin(), closure.end(), entry) != closure.end())
                return true;
            closure.push_back(entry);
            return true;
        };
        for (const auto root : roots)
            if (!collect(root))
                return false;
        // Iterative traversal also bounds stack use for deep dependency chains.
        for (size_t i = 0; i < closure.size(); ++i)
            for (const auto dependency : closure[i]->dependencies)
                if (!collect(dependency))
                    return false;

        std::vector<GPUCompletionToken> merged;
        merged.reserve(closure.size());
        for (const Entry* entry : closure)
        {
            auto candidate = entry->lastUse;
            if (!MergeGPUCompletionToken(candidate, completion))
                return false;
            merged.push_back(candidate);
        }
        for (size_t i = 0; i < closure.size(); ++i)
            closure[i]->lastUse = merged[i];
        return true;
    }

    const RenderMeshResourceData* RenderResourceRegistry::ResolveMesh(
        RenderResourceHandle handle) const
    {
        const Entry* entry = FindExact(handle);
        if (!HasReadyData(entry, handle, RenderResourceKind::Mesh))
        {
            return nullptr;
        }
        return std::get_if<RenderMeshResourceData>(&*entry->committed);
    }

    const RenderTextureResourceData* RenderResourceRegistry::ResolveTexture(
        RenderResourceHandle handle) const
    {
        const Entry* entry = FindExact(handle);
        if (!HasReadyData(entry, handle, RenderResourceKind::Texture))
        {
            return nullptr;
        }
        return std::get_if<RenderTextureResourceData>(&*entry->committed);
    }

    const RenderMaterialResourceData* RenderResourceRegistry::ResolveMaterial(
        RenderResourceHandle handle) const
    {
        const Entry* entry = FindExact(handle);
        if (!HasReadyData(entry, handle, RenderResourceKind::Material))
        {
            return nullptr;
        }
        return std::get_if<RenderMaterialResourceData>(&*entry->committed);
    }

    bool RenderResourceRegistry::ResolveMeshBufferAccess(
        const RHIBuffer* buffer, RHIBufferAccessSnapshot& outAccess) const
    {
        if (!buffer) return false;
        bool found = false;
        for (const auto& [slot, entry] : m_entries)
        {
            if (!entry.committed) continue;
            const auto* mesh = std::get_if<RenderMeshResourceData>(&*entry.committed);
            if (!mesh) continue;
            for (const auto& owned : mesh->buffers)
            {
                if (owned.buffer.Get() != buffer) continue;
                if (found) return false;
                outAccess = owned.accessSnapshot;
                found = true;
            }
        }
        return found;
    }

    bool RenderResourceRegistry::ResolveMeshBufferAccesses(
        std::span<RHIBuffer* const> buffers, std::vector<RHIBufferAccessSnapshot>& outAccesses) const
    try
    {
        if (buffers.empty())
        {
            outAccesses.clear();
            return true;
        }
        // Only index requested addresses. This is a recording-local lookup:
        // retirement or replacement cannot leave stale pointers between calls.
        std::unordered_map<const RHIBuffer*, const RHIBufferAccessSnapshot*> owners;
        owners.reserve(buffers.size());
        for (const auto* buffer : buffers)
        {
            if (!buffer) return false;
            owners.try_emplace(buffer, nullptr);
        }
        size_t missing = owners.size();
        for (const auto& [slot, entry] : m_entries)
        {
            if (!entry.committed) continue;
            const auto* mesh = std::get_if<RenderMeshResourceData>(&*entry.committed);
            if (!mesh) continue;
            for (const auto& owned : mesh->buffers)
            {
                const auto it = owners.find(owned.buffer.Get());
                if (it == owners.end()) continue;
                if (it->second) return false;
                it->second = &owned.accessSnapshot;
                --missing;
            }
        }
        // Even after finding the final owner we must have checked all other
        // committed streams for aliases, including a second semantic on this mesh.
        if (missing != 0) return false;
        std::vector<RHIBufferAccessSnapshot> result;
        result.reserve(buffers.size());
        for (const auto* buffer : buffers)
            result.push_back(*owners.find(buffer)->second);
        outAccesses.swap(result);
        return true;
    }
    catch (const std::bad_alloc&)
    {
        return false;
    }

    static size_t DrawSubmeshCount(const RenderMeshResourceData& mesh)
    {
        return mesh.submeshes.empty() && mesh.createInfo.indexCount != 0
            ? 1u : mesh.submeshes.size();
    }

    // Called only for indices below DrawSubmeshCount, including the implicit range.
    static SubmeshGPUInfo DrawSubmeshAt(const RenderMeshResourceData& mesh, size_t index)
    {
        if (mesh.submeshes.empty())
            return {0, static_cast<uint32>(mesh.createInfo.indexCount), 0};
        const auto& part = mesh.submeshes[index];
        return {part.indexOffset, part.indexCount, part.baseVertex};
    }

    static MeshGPUBuffers ResolveMeshStreams(const RenderMeshResourceData& mesh)
    {
        MeshGPUBuffers buffers;
        for (const RenderOwnedBuffer& owned : mesh.buffers)
        {
            RHIBuffer* buffer = owned.buffer.Get();
            switch (owned.semantic)
            {
                case RenderMeshBufferSemantic::Position:
                    buffers.positionBuffer = buffer;
                    break;
                case RenderMeshBufferSemantic::Normal:
                    buffers.normalBuffer = buffer;
                    buffers.hasNormals = true;
                    break;
                case RenderMeshBufferSemantic::UV:
                    buffers.uvBuffer = buffer;
                    buffers.hasUVs = true;
                    break;
                case RenderMeshBufferSemantic::UV1:
                    buffers.uv1Buffer = buffer;
                    buffers.hasUV1 = true;
                    break;
                case RenderMeshBufferSemantic::Tangent:
                    buffers.tangentBuffer = buffer;
                    break;
                case RenderMeshBufferSemantic::BoneIndices:
                    buffers.boneIndicesBuffer = buffer;
                    buffers.hasBoneIndices = true;
                    break;
                case RenderMeshBufferSemantic::BoneWeights:
                    buffers.boneWeightsBuffer = buffer;
                    buffers.hasBoneWeights = true;
                    break;
                case RenderMeshBufferSemantic::Index:
                    buffers.indexBuffer = buffer;
                    break;
                case RenderMeshBufferSemantic::VirtualGeometryLeaves:
                case RenderMeshBufferSemantic::VirtualGeometryTriangles:
                    break;
            }
        }
        buffers.hasTangents = buffers.tangentBuffer != nullptr &&
                              mesh.createInfo.hasTangentBasis;
        buffers.isResident = buffers.positionBuffer != nullptr &&
                             buffers.indexBuffer != nullptr;
        return buffers;
    }

    std::optional<RenderVirtualGeometryBuffers> RenderResourceRegistry::ResolveVirtualGeometryBuffers(
        RenderResourceHandle handle) const
    {
        const auto* entry = FindExact(handle);
        if (!HasReadyData(entry, handle, RenderResourceKind::Mesh) ||
            (entry->committedDeviceLease && !entry->committedDeviceLease->IsValid()))
            return std::nullopt;
        const auto* mesh = std::get_if<RenderMeshResourceData>(&*entry->committed);
        if (!mesh || !mesh->m_virtualGeometrySubmitted) return std::nullopt;
        return InspectVirtualGeometry(*mesh);
    }

    MeshGPUBuffers RenderResourceRegistry::ResolveMeshBuffers(
        RenderResourceHandle handle) const
    {
        const auto* mesh = ResolveMesh(handle);
        if (!mesh)
            return {};
        MeshGPUBuffers buffers = ResolveMeshStreams(*mesh);
        const size_t count = DrawSubmeshCount(*mesh);
        buffers.submeshes.reserve(count);
        for (size_t i = 0; i < count; ++i)
            buffers.submeshes.push_back(DrawSubmeshAt(*mesh, i));
        return buffers;
    }

    MeshGPUBuffers RenderResourceRegistry::ResolveSubmeshBuffers(
        RenderResourceHandle handle, uint32 index, SubmeshGPUInfo& outSubmesh) const
    {
        outSubmesh = {};
        const auto* mesh = ResolveMesh(handle);
        if (!mesh || index >= DrawSubmeshCount(*mesh))
            return {};
        MeshGPUBuffers buffers = ResolveMeshStreams(*mesh);
        if (!buffers.IsValid())
            return {};
        outSubmesh = DrawSubmeshAt(*mesh, index);
        return buffers;
    }

    RHITexture* RenderResourceRegistry::ResolveTextureObject(
        RenderResourceHandle handle) const
    {
        const RenderTextureResourceData* texture = ResolveTexture(handle);
        return texture == nullptr ? nullptr : texture->texture.Get();
    }

    bool RenderResourceRegistry::CommitTextureAccessSnapshot(
        RenderResourceHandle handle,
        const RHITextureAccessSnapshot& accessSnapshot)
    {
        Entry* entry = FindExact(handle);
        if (entry == nullptr || !entry->committed)
        {
            return false;
        }
        auto* texture = std::get_if<RenderTextureResourceData>(
            &*entry->committed);
        if (texture == nullptr || !texture->texture)
        {
            return false;
        }
        texture->accessSnapshot = accessSnapshot;
        return true;
    }

    const std::vector<RenderResourceHandle>*
        RenderResourceRegistry::GetDependencies(
            RenderResourceHandle handle) const
    {
        const Entry* entry = FindExact(handle);
        return entry == nullptr ? nullptr : &entry->dependencies;
    }

    GPUCompletionToken RenderResourceRegistry::GetLastUse(
        RenderResourceHandle handle) const
    {
        const Entry* entry = FindExact(handle);
        return entry == nullptr ? GPUCompletionToken{} : entry->lastUse;
    }

    bool RenderResourceRegistry::HasExactEntry(
        RenderResourceHandle handle) const
    {
        return FindExact(handle) != nullptr;
    }

    RenderResourceKind RenderResourceRegistry::GetExactKind(
        RenderResourceHandle handle) const noexcept
    {
        const Entry* entry = FindExact(handle);
        return entry != nullptr ? entry->kind : RenderResourceKind::Invalid;
    }

    AssetId RenderResourceRegistry::GetExactAssetId(
        RenderResourceHandle handle) const noexcept
    {
        const Entry* entry = FindExact(handle);
        return entry != nullptr ? entry->assetId : AssetId{};
    }

    uint64 RenderResourceRegistry::GetCookedRasterOrderKey(
        RenderResourceHandle handle) const noexcept
    {
        const Entry* entry = FindExact(handle);
        if (!entry || !entry->assetId.IsValid())
            return 0;

        // Pending uploads share the entry with the previous usable generation.
        // The hint changes only when Commit publishes the entire payload.
        if (entry->committed)
        {
            if (const auto* mesh = std::get_if<RenderMeshResourceData>(&*entry->committed))
            {
                if (mesh->cookedRasterOrderKey)
                    return mesh->cookedRasterOrderKey;
            }
            else if (const auto* material = std::get_if<RenderMaterialResourceData>(&*entry->committed))
            {
                if (material->cookedRasterOrderKey)
                    return material->cookedRasterOrderKey;
            }
        }
        return 0;
    }

    uint64 RenderResourceRegistry::GetRasterOrderKey(
        RenderResourceHandle handle) const noexcept
    {
        const uint64 key = GetCookedRasterOrderKey(handle);
        return key != 0 ? key : GetExactAssetId(handle).value;
    }

    std::optional<uint64> RenderResourceRegistry::ResolveDepthRasterSemanticIdentity(
        RenderResourceHandle mesh, uint32 submesh, uint32 indexCount,
        uint32 firstIndex, int32 vertexOffset) const noexcept
    {
        const AssetId asset = GetExactAssetId(mesh);
        if (!asset.IsValid() || !IsReady(mesh, RenderResourceKind::Mesh) || indexCount == 0)
            return std::nullopt;
        uint64 hash = RASTER_RESOURCE_SEMANTIC_FNV_OFFSET;
        HashRasterResourceSemanticUnsigned(hash, RASTER_DEPTH_GEOMETRY_DOMAIN);
        HashRasterResourceSemanticUnsigned(hash, asset.value);
        HashRasterResourceSemanticUnsigned(hash, submesh);
        HashRasterResourceSemanticUnsigned(hash, indexCount);
        HashRasterResourceSemanticUnsigned(hash, firstIndex);
        HashRasterResourceSemanticUnsigned(hash, static_cast<uint32>(vertexOffset));
        return hash ? hash : uint64{1};
    }

    std::optional<uint64>
        RenderResourceRegistry::CombineRasterMeshAndMaterialSemanticIdentity(
            RenderResourceHandle mesh,
            uint64 rasterMaterialSemanticKey) const noexcept
    {
        const Entry* const meshEntry = FindExact(mesh);
        if (meshEntry == nullptr || meshEntry->kind != RenderResourceKind::Mesh ||
            !meshEntry->assetId.IsValid() ||
            !HasReadyData(meshEntry, mesh, RenderResourceKind::Mesh) ||
            rasterMaterialSemanticKey == 0)
        {
            return std::nullopt;
        }

        uint64 hash = RASTER_RESOURCE_SEMANTIC_FNV_OFFSET;
        HashRasterResourceSemanticUnsigned(
            hash, RASTER_MESH_MATERIAL_SEMANTIC_DOMAIN);
        HashRasterResourceSemanticUnsigned(hash, meshEntry->assetId.value);
        HashRasterResourceSemanticUnsigned(hash, rasterMaterialSemanticKey);
        return hash != 0 ? std::optional<uint64>(hash)
                         : std::optional<uint64>(uint64{1});
    }

    bool RenderResourceRegistry::IsGPUReadyExact(
        RenderResourceHandle handle) const
    {
        const Entry* entry = FindExact(handle);
        if (entry == nullptr || !entry->committed || m_statusTable == nullptr)
        {
            return false;
        }
        return m_statusTable->CanUseCommitted(handle);
    }

    RenderResourceStatus RenderResourceRegistry::QueryStatus(
        RenderResourceHandle handle) const noexcept
    {
        return m_statusTable != nullptr
                   ? m_statusTable->Query(handle)
                   : RenderResourceStatus{};
    }

    bool RenderResourceRegistry::HasPending(
        RenderResourceHandle handle) const
    {
        const Entry* entry = FindExact(handle);
        return entry != nullptr && entry->pending.has_value();
    }

    uint64 RenderResourceRegistry::GetCommittedSourceRevision(
        RenderResourceHandle handle) const noexcept
    {
        const Entry* entry = FindExact(handle);
        return entry != nullptr ? entry->committedSourceRevision : 0;
    }

    uint64 RenderResourceRegistry::GetPendingSourceRevision(
        RenderResourceHandle handle) const noexcept
    {
        const Entry* entry = FindExact(handle);
        return entry != nullptr ? entry->pendingSourceRevision : 0;
    }

    uint32 RenderResourceRegistry::GetEntryCount() const
    {
        return static_cast<uint32>(m_entries.size());
    }

    RenderResourceRegistryStats RenderResourceRegistry::GetStats() const
    {
        RenderResourceRegistryStats stats;
        for (const auto& [slot, entry] : m_entries)
        {
            static_cast<void>(slot);
            if (entry.pending)
            {
                ++stats.pendingUploadCount;
            }
            if (!entry.committed)
            {
                continue;
            }
            if (const auto* mesh = std::get_if<RenderMeshResourceData>(
                    &*entry.committed))
            {
                ++stats.residentMeshCount;
                for (const RenderOwnedBuffer& buffer : mesh->buffers)
                {
                    stats.usedMemory += static_cast<size_t>(
                        buffer.estimatedBytes);
                }
            }
            else if (const auto* texture =
                         std::get_if<RenderTextureResourceData>(
                             &*entry.committed))
            {
                ++stats.residentTextureCount;
                stats.usedMemory += static_cast<size_t>(
                    texture->estimatedBytes);
            }
            else if (const auto* material =
                         std::get_if<RenderMaterialResourceData>(
                             &*entry.committed))
            {
                ++stats.residentMaterialCount;
                stats.usedMemory += static_cast<size_t>(
                    material->constantBytes);
            }
        }
        return stats;
    }

    uint64 RenderResourceRegistry::GetContentRevision(
        RenderResourceHandle handle) const noexcept
    {
        const Entry* entry = FindExact(handle);
        return entry != nullptr ? entry->contentRevision : 0;
    }

    void RenderResourceRegistry::EraseSlot(uint32 slot)
    {
        if (slot < m_slotIndex.size())
            m_slotIndex[slot] = nullptr;
        m_entries.erase(slot);
    }

    RenderResourceRegistry::Entry* RenderResourceRegistry::FindExact(
        RenderResourceHandle handle)
    {
        return const_cast<Entry*>(std::as_const(*this).FindExact(handle));
    }

    const RenderResourceRegistry::Entry* RenderResourceRegistry::FindExact(
        RenderResourceHandle handle) const
    {
        if (handle.slot < m_slotIndex.size())
        {
            const Entry* entry = m_slotIndex[handle.slot];
            return entry && entry->generation == handle.generation ? entry : nullptr;
        }
        const auto it = m_entries.find(handle.slot);
        return it != m_entries.end() &&
                       it->second.generation == handle.generation
                   ? &it->second
                   : nullptr;
    }

    bool RenderResourceRegistry::RetireData(Entry& entry, RetireScope scope)
    {
        // Stage copies for the entire operation. In particular, Release must
        // admit both generations before it relinquishes either one.
        std::vector<RenderRetirementEntry> retirements;
        auto stage = [&](const RenderResourceGPUData& data,
                         const std::shared_ptr<RenderWorkLease>& lease)
        {
            auto retain = [&](const auto& object, uint64 bytes)
            {
                if (object)
                    retirements.push_back({entry.lastUse, Ref<RefCounted>(object), bytes, lease});
            };
            if (const auto* mesh = std::get_if<RenderMeshResourceData>(&data))
            {
                retirements.reserve(retirements.size() + mesh->buffers.size());
                for (const auto& owned : mesh->buffers)
                    retain(owned.buffer, owned.estimatedBytes);
            }
            else if (const auto* texture = std::get_if<RenderTextureResourceData>(&data))
            {
                retain(texture->texture, texture->estimatedBytes);
            }
            else
            {
                const auto& material = std::get<RenderMaterialResourceData>(data);
                retirements.reserve(retirements.size() + material.samplers.size() + 1U);
                retain(material.constants, material.constantBytes);
                for (const auto& sampler : material.samplers)
                    retain(sampler, 0);
            }
        };

        const bool pending = scope != RetireScope::Committed && entry.pending.has_value();
        const bool committed = scope != RetireScope::Pending && entry.committed.has_value();
        size_t pendingCount = 0;
        try
        {
            if (pending)
                stage(*entry.pending, entry.pendingDeviceLease);
            pendingCount = retirements.size();
            if (committed)
                stage(*entry.committed, entry.committedDeviceLease);
        }
        catch (...)
        {
            return false;
        }
        const size_t committedCount = retirements.size() - pendingCount;
        if (!retirements.empty() && !m_retirementQueue->EnqueueBatch(std::move(retirements)))
            return false;

        auto finish = [&](auto& data, auto& lease, size_t count)
        {
            // Empty payloads and zero tokens have no queued owner. Release the
            // RHI objects first, then return their reservation immediately.
            data.reset();
            if (lease && count != 0 && entry.lastUse.count != 0)
            {
                // An equal-device-cost move never requires fresh admission,
                // even after a limit reduction. Stale epochs are already clear.
                const uint64 bytes = lease->GetBytes().resident;
                if (bytes != 0)
                {
                    [[maybe_unused]] const auto result = lease->TryResize({.retiring = bytes});
                    RVX_ASSERT_MSG(result == RenderBudgetResult::Accepted ||
                                   result == RenderBudgetResult::Stale,
                                   "Unexpected device retirement transfer failure");
                }
            }
            lease.reset();
        };
        if (pending)
            finish(entry.pending, entry.pendingDeviceLease, pendingCount);
        if (committed)
            finish(entry.committed, entry.committedDeviceLease, committedCount);
        return true;
    }

    bool RenderResourceRegistry::IsReady(
        RenderResourceHandle handle,
        RenderResourceKind kind) const
    {
        return HasReadyData(FindExact(handle), handle, kind);
    }

    bool RenderResourceRegistry::HasReadyData(
        const Entry* entry, RenderResourceHandle handle, RenderResourceKind kind) const noexcept
    {
        return entry && entry->generation == handle.generation && entry->kind == kind &&
               entry->committed.has_value() && m_statusTable && m_statusTable->CanUseCommitted(handle);
    }

    uint64 RenderResourceRegistry::BumpContentRevision() noexcept
    {
        ++m_contentRevision;
        if (m_contentRevision == 0)
            ++m_contentRevision;
        return m_contentRevision;
    }
} // namespace RVX
