#include "Resources/RenderResourceRegistry.h"

#include "Core/Assert.h"
#include "Resources/RenderRetirementQueue.h"
#include "Runtime/RenderResourceStatusTable.h"
#include "RHI/RHICommandContext.h"

#include <algorithm>
#include <bitset>
#include <cmath>
#include <cstring>
#include <limits>
#include <new>
#include <string>
#include <type_traits>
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

    void ClassifyVegetationWind(const MeshUploadPayload& payload, RenderMeshResourceData& mesh)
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

        const auto hasWeights = [&](const MeshUploadSubmesh& part)
        {
            if (part.topology != MeshUploadPrimitiveTopology::Triangles ||
                part.indexCount == 0 || part.indexCount % 3 != 0 ||
                static_cast<uint64>(part.indexOffset) + part.indexCount > info.indexCount)
                return false;

            bool weighted = false;
            for (uint64 i = 0; i < part.indexCount; ++i)
            {
                uint32 rawIndex = 0;
                std::memcpy(&rawIndex, bytes.data() + payload.indexRange.offset +
                                (part.indexOffset + i) * sizeof(uint32), sizeof(rawIndex));
                const int64 vertex = static_cast<int64>(rawIndex) + part.baseVertex;
                if (vertex < 0 || static_cast<uint64>(vertex) >= info.vertexCount)
                    return false;
                Vec2 uv;
                std::memcpy(&uv, bytes.data() + payload.uv1Range.offset +
                                static_cast<uint64>(vertex) * sizeof(Vec2), sizeof(uv));
                if (!std::isfinite(uv.x) || !std::isfinite(uv.y))
                    return false;
                // Match NatureWind.hlsli's exact marker and saturate(weight).
                // Continue through the range so a bad later index cannot qualify it.
                weighted |= uv.x == -32768.0f && uv.y > 0.0f;
            }
            return weighted;
        };
        if (mesh.submeshes.empty())
        {
            if (info.indexCount <= std::numeric_limits<uint32>::max() &&
                hasWeights({0, static_cast<uint32>(info.indexCount), 0, info.topology}))
                mesh.vegetationWindSubmeshes.push_back(1);
            return;
        }
        for (size_t index = 0; index < mesh.submeshes.size(); ++index)
        {
            if (hasWeights(mesh.submeshes[index]))
            {
                mesh.vegetationWindSubmeshes.resize(index + 1);
                mesh.vegetationWindSubmeshes[index] = 1;
            }
        }
    }

} // namespace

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
        for (const RenderOwnedBuffer& owned : mesh->buffers)
        {
            if (owned.semantic == semantic)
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
        mesh->createInfo = createInfo;
        mesh->submeshes = submeshes;
        mesh->uploadedPositionBounds = payload ? MeasurePositionBounds(*payload) : AABB{};
        mesh->vegetationWindSubmeshes.clear();
        if (payload)
            ClassifyVegetationWind(*payload, *mesh);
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
        return MergeGPUCompletionToken(entry->lastUse, completion);
    }

    bool RenderResourceRegistry::Commit(RenderResourceHandle handle)
    {
        Entry* entry = FindExact(handle);
        if (entry == nullptr || !entry->pending)
        {
            return false;
        }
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
            if (!RetireData(*entry->committed, entry->lastUse))
            {
                return false;
            }
        }
        else
        {
            return false;
        }

        entry->committed = std::move(entry->pending);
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
        if (!RetireData(*entry->pending, entry->lastUse))
        {
            return false;
        }
        entry->pending.reset();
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
        if (entry->pending && !RetireData(*entry->pending, entry->lastUse))
        {
            return false;
        }
        if (entry->committed && !RetireData(*entry->committed, entry->lastUse))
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
            }
        }
        buffers.hasTangents = buffers.tangentBuffer != nullptr &&
                              mesh.createInfo.hasTangentBasis;
        buffers.isResident = buffers.positionBuffer != nullptr &&
                             buffers.indexBuffer != nullptr;
        return buffers;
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

    bool RenderResourceRegistry::RetireData(
        RenderResourceGPUData& data,
        const GPUCompletionToken& completion)
    {
        std::vector<RenderRetirementEntry> retirements;
        auto retain = [&retirements, &completion](const auto& typedRef,
                                                   uint64 estimatedBytes)
        {
            if (!typedRef)
            {
                return true;
            }
            Ref<RefCounted> object(typedRef);
            retirements.push_back(RenderRetirementEntry{
                completion, std::move(object), estimatedBytes});
            return true;
        };

        try
        {
            if (auto* mesh = std::get_if<RenderMeshResourceData>(&data))
            {
                retirements.reserve(mesh->buffers.size());
                for (const RenderOwnedBuffer& owned : mesh->buffers)
                {
                    if (!retain(owned.buffer, owned.estimatedBytes))
                    {
                        return false;
                    }
                }
            }
            else if (auto* texture =
                         std::get_if<RenderTextureResourceData>(&data))
            {
                if (!retain(texture->texture, texture->estimatedBytes))
                {
                    return false;
                }
            }
            else if (auto* material =
                         std::get_if<RenderMaterialResourceData>(&data))
            {
                retirements.reserve(material->samplers.size() + 1U);
                if (!retain(material->constants, material->constantBytes))
                {
                    return false;
                }
                for (const RHISamplerRef& sampler : material->samplers)
                {
                    if (!retain(sampler, 0))
                    {
                        return false;
                    }
                }
            }
            else
            {
                return false;
            }
        }
        catch (...)
        {
            return false;
        }

        if (!retirements.empty() &&
            !m_retirementQueue->EnqueueBatch(std::move(retirements)))
        {
            return false;
        }

        if (auto* mesh = std::get_if<RenderMeshResourceData>(&data))
        {
            for (RenderOwnedBuffer& owned : mesh->buffers)
            {
                owned.buffer.Reset();
            }
        }
        else if (auto* texture =
                     std::get_if<RenderTextureResourceData>(&data))
        {
            texture->texture.Reset();
        }
        else if (auto* material =
                     std::get_if<RenderMaterialResourceData>(&data))
        {
            material->constants.Reset();
            for (RHISamplerRef& sampler : material->samplers)
            {
                sampler.Reset();
            }
        }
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
