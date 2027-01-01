#include "RenderContracts/ResourceUploadRequest.h"

#include "ResourceUploadRequestInternal.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <type_traits>
#include <utility>

namespace RVX
{
    std::span<const uint8> GetUploadPayloadBytes(
        const MeshUploadPayload& payload) noexcept
    {
        return std::span<const uint8>(payload.bytes);
    }

    std::span<const uint8> GetUploadPayloadBytes(
        const TextureUploadPayload& payload) noexcept
    {
        return std::span<const uint8>(payload.bytes);
    }

namespace
{
    bool IsFinite(float32 value)
    {
        return std::isfinite(value);
    }

    bool IsFinite(const Vec2& value)
    {
        return IsFinite(value.x) && IsFinite(value.y);
    }

    bool IsDeclared(RenderResourceKind value)
    {
        switch (value)
        {
            case RenderResourceKind::Mesh:
            case RenderResourceKind::Texture:
            case RenderResourceKind::Material: return true;
            case RenderResourceKind::Invalid: return false;
        }
        return false;
    }

    bool IsDeclared(RenderDependencyReadiness value)
    {
        return value == RenderDependencyReadiness::RequireAll ||
               value == RenderDependencyReadiness::AllowFallback;
    }

    bool IsDeclared(RenderUploadPriority value)
    {
        return value == RenderUploadPriority::Low ||
               value == RenderUploadPriority::Normal ||
               value == RenderUploadPriority::High;
    }

    bool IsDeclared(MeshUploadIndexType value)
    {
        return value == MeshUploadIndexType::UInt8 ||
               value == MeshUploadIndexType::UInt16 ||
               value == MeshUploadIndexType::UInt32;
    }

    bool IsDeclared(MeshUploadPrimitiveTopology value)
    {
        switch (value)
        {
            case MeshUploadPrimitiveTopology::Triangles:
            case MeshUploadPrimitiveTopology::TriangleStrip:
            case MeshUploadPrimitiveTopology::TriangleFan:
            case MeshUploadPrimitiveTopology::Lines:
            case MeshUploadPrimitiveTopology::LineStrip:
            case MeshUploadPrimitiveTopology::LineLoop:
            case MeshUploadPrimitiveTopology::Points: return true;
        }
        return false;
    }

    bool IsKnown(TextureUploadFormat value)
    {
        switch (value)
        {
            case TextureUploadFormat::RGBA8:
            case TextureUploadFormat::RGBA16F:
            case TextureUploadFormat::RGBA32F:
            case TextureUploadFormat::RGB8:
            case TextureUploadFormat::RG8:
            case TextureUploadFormat::R8:
            case TextureUploadFormat::BC1:
            case TextureUploadFormat::BC3:
            case TextureUploadFormat::BC5:
            case TextureUploadFormat::BC7: return true;
            case TextureUploadFormat::Unknown: return false;
        }
        return false;
    }

    bool IsDeclared(MaterialUploadTextureSlot value)
    {
        switch (value)
        {
            case MaterialUploadTextureSlot::BaseColor:
            case MaterialUploadTextureSlot::Normal:
            case MaterialUploadTextureSlot::MetallicRoughness:
            case MaterialUploadTextureSlot::Occlusion:
            case MaterialUploadTextureSlot::Emissive:
            case MaterialUploadTextureSlot::ToonRamp:
            case MaterialUploadTextureSlot::Transmission:
            case MaterialUploadTextureSlot::Thickness:
            case MaterialUploadTextureSlot::Specular:
            case MaterialUploadTextureSlot::SpecularColor:
            case MaterialUploadTextureSlot::Clearcoat:
            case MaterialUploadTextureSlot::ClearcoatRoughness:
            case MaterialUploadTextureSlot::ClearcoatNormal: return true;
        }
        return false;
    }

    bool IsDeclared(MaterialUploadWrapMode value)
    {
        switch (value)
        {
            case MaterialUploadWrapMode::Repeat:
            case MaterialUploadWrapMode::MirrorRepeat:
            case MaterialUploadWrapMode::ClampToEdge:
            case MaterialUploadWrapMode::ClampToBorder: return true;
        }
        return false;
    }

    bool IsDeclared(MaterialUploadFilterMode value)
    {
        switch (value)
        {
            case MaterialUploadFilterMode::Nearest:
            case MaterialUploadFilterMode::Linear:
            case MaterialUploadFilterMode::NearestMipmapNearest:
            case MaterialUploadFilterMode::LinearMipmapNearest:
            case MaterialUploadFilterMode::NearestMipmapLinear:
            case MaterialUploadFilterMode::LinearMipmapLinear: return true;
        }
        return false;
    }

    constexpr uint32 RVX_MATERIAL_UPLOAD_TEXTURE_FLAGS =
        (1U << (static_cast<uint32>(MaterialUploadTextureSlot::ClearcoatNormal) + 1U)) -
        1U;

    constexpr uint64 RVX_MATERIAL_UPLOAD_FEATURE_MASK =
        static_cast<uint64>(RVX_MATERIAL_UPLOAD_TEXTURE_FLAGS);

    bool IsCanonicalEmpty(const UploadByteRange& range)
    {
        return range.offset == 0 && range.size == 0 && range.stride == 0;
    }

    bool IsNonempty(const UploadByteRange& range)
    {
        return range.size != 0;
    }

    template<typename TPayload>
    ResourceUploadRequestCreateCode ValidateBytes(
        const TPayload& payload)
    {
        if (GetUploadPayloadBytes(payload).empty())
        {
            return ResourceUploadRequestCreateCode::InvalidPayload;
        }
        return ResourceUploadRequestCreateCode::Created;
    }

    ResourceUploadRequestCreateCode ValidateRange(
        const UploadByteRange& range,
        uint64 ownerSize,
        bool requireStride,
        uint64 elementCount = 0)
    {
        if (!IsNonempty(range))
        {
            return IsCanonicalEmpty(range)
                ? ResourceUploadRequestCreateCode::Created
                : ResourceUploadRequestCreateCode::InvalidPayload;
        }
        if (requireStride && range.stride == 0)
        {
            return ResourceUploadRequestCreateCode::InvalidPayload;
        }
        if (range.offset > std::numeric_limits<uint64>::max() - range.size)
        {
            return ResourceUploadRequestCreateCode::PayloadRangeOverflow;
        }
        if (range.offset + range.size > ownerSize)
        {
            return ResourceUploadRequestCreateCode::InvalidPayload;
        }
        if (elementCount != 0)
        {
            if (range.stride != 0 &&
                elementCount > std::numeric_limits<uint64>::max() / range.stride)
            {
                return ResourceUploadRequestCreateCode::PayloadRangeOverflow;
            }
            if (elementCount * range.stride > range.size)
            {
                return ResourceUploadRequestCreateCode::InvalidPayload;
            }
        }
        return ResourceUploadRequestCreateCode::Created;
    }

    ResourceUploadRequestCreateCode ValidateTextureCoordinateShape(
        const UploadByteRange& range,
        uint64 vertexCount)
    {
        if (!IsNonempty(range))
        {
            return IsCanonicalEmpty(range)
                       ? ResourceUploadRequestCreateCode::Created
                       : ResourceUploadRequestCreateCode::InvalidPayload;
        }
        if (range.stride != sizeof(Vec2))
        {
            return ResourceUploadRequestCreateCode::InvalidPayload;
        }
        if (vertexCount >
            std::numeric_limits<uint64>::max() / sizeof(Vec2))
        {
            return ResourceUploadRequestCreateCode::PayloadRangeOverflow;
        }
        return range.size == vertexCount * sizeof(Vec2)
                   ? ResourceUploadRequestCreateCode::Created
                   : ResourceUploadRequestCreateCode::InvalidPayload;
    }

    ResourceUploadRequestCreateCode ValidateMeshShape(
        const MeshUploadPayload& payload)
    {
        const MeshUploadCreateInfo& createInfo = payload.createInfo;
        const ResourceUploadRequestCreateCode bytesCode =
            ValidateBytes(payload);
        if (bytesCode != ResourceUploadRequestCreateCode::Created)
        {
            return bytesCode;
        }
        if (!IsDeclared(createInfo.indexType) ||
            !IsDeclared(createInfo.topology) ||
            createInfo.vertexCount == 0 || !IsFinite(createInfo.boundsMin) ||
            !IsFinite(createInfo.boundsMax) ||
            createInfo.boundsMin.x > createInfo.boundsMax.x ||
            createInfo.boundsMin.y > createInfo.boundsMax.y ||
            createInfo.boundsMin.z > createInfo.boundsMax.z ||
            !IsNonempty(payload.positionRange) ||
            payload.positionRange.stride == 0)
        {
            return ResourceUploadRequestCreateCode::InvalidPayload;
        }

        const UploadByteRange* optionalRanges[] = {
            &payload.normalRange,
            &payload.tangentRange,
            &payload.boneIndexRange,
            &payload.boneWeightRange};
        for (const UploadByteRange* range : optionalRanges)
        {
            if ((!IsNonempty(*range) && !IsCanonicalEmpty(*range)) ||
                (IsNonempty(*range) && range->stride == 0))
            {
                return ResourceUploadRequestCreateCode::InvalidPayload;
            }
        }
        if (createInfo.hasAuthoredUV0 && !IsNonempty(payload.uvRange))
            return ResourceUploadRequestCreateCode::InvalidPayload;
        const ResourceUploadRequestCreateCode uvCode =
            ValidateTextureCoordinateShape(payload.uvRange,
                                           createInfo.vertexCount);
        if (uvCode != ResourceUploadRequestCreateCode::Created)
        {
            return uvCode;
        }
        const ResourceUploadRequestCreateCode uv1Code =
            ValidateTextureCoordinateShape(payload.uv1Range,
                                           createInfo.vertexCount);
        if (uv1Code != ResourceUploadRequestCreateCode::Created)
        {
            return uv1Code;
        }

        if (IsNonempty(payload.boneIndexRange) !=
            IsNonempty(payload.boneWeightRange))
        {
            return ResourceUploadRequestCreateCode::InvalidPayload;
        }

        if (createInfo.indexCount == 0)
        {
            if (!IsCanonicalEmpty(payload.indexRange) || !payload.submeshes.empty())
            {
                return ResourceUploadRequestCreateCode::InvalidPayload;
            }
        }
        else
        {
            const uint32 expectedStride =
                createInfo.indexType == MeshUploadIndexType::UInt8 ? 1U :
                createInfo.indexType == MeshUploadIndexType::UInt16 ? 2U : 4U;
            if (!IsNonempty(payload.indexRange) ||
                payload.indexRange.stride != expectedStride)
            {
                return ResourceUploadRequestCreateCode::InvalidPayload;
            }
            for (const MeshUploadSubmesh& submesh : payload.submeshes)
            {
                if (submesh.indexCount == 0 || !IsDeclared(submesh.topology))
                {
                    return ResourceUploadRequestCreateCode::InvalidPayload;
                }
            }
        }
        return ResourceUploadRequestCreateCode::Created;
    }

    // All source and suffix ranges must pass ValidateRange before these
    // copies. Byte ownership does not imply alignment or a live typed object.
    template<typename T>
    T ReadUploadValue(const MeshUploadPayload& payload, const UploadByteRange& range, uint64 ordinal)
    {
        static_assert(std::is_trivially_copyable_v<T>);
        T value{};
        std::memcpy(&value, payload.bytes.data() + range.offset + ordinal * sizeof(T), sizeof(T));
        return value;
    }

    ResourceUploadRequestCreateCode ValidateVirtualGeometry(const MeshUploadPayload& payload)
    {
        using Code = ResourceUploadRequestCreateCode;
        using Leaf = VirtualGeometryUploadLeaf;
        using Triangle = VirtualGeometryUploadTriangle;
        using Position = std::array<float32, 3>;
        const auto& geometry = *payload.virtualGeometry;
        const auto& mesh = payload.createInfo;
        const auto& leaves = geometry.leaves;
        const auto& triangles = geometry.triangles;
        for (const auto* range : {&leaves, &triangles})
        {
            const auto code = ValidateRange(*range, payload.bytes.size(), true);
            if (code != Code::Created) return code;
        }

        if (mesh.topology != MeshUploadPrimitiveTopology::Triangles ||
            mesh.indexType != MeshUploadIndexType::UInt32 || mesh.indexCount % 3u != 0 ||
            mesh.vertexCount > std::numeric_limits<uint32>::max() ||
            payload.submeshes.size() != 1 || IsNonempty(payload.boneIndexRange) ||
            IsNonempty(payload.boneWeightRange))
            return Code::InvalidPayload;

        const auto& section = payload.submeshes.front();
        if (section.topology != MeshUploadPrimitiveTopology::Triangles ||
            section.indexOffset != 0 || section.baseVertex != 0 || section.indexCount != mesh.indexCount ||
            payload.indexRange.size != mesh.indexCount * sizeof(uint32) ||
            payload.positionRange.stride != sizeof(Position) ||
            payload.positionRange.size != mesh.vertexCount * sizeof(Position))
            return Code::InvalidPayload;

        // V6 owns a single aligned suffix. All preceding range ends were
        // checked for overflow and containment by ValidateMeshRanges.
        uint64 end = 0;
        for (const auto* range : {&payload.indexRange, &payload.positionRange, &payload.normalRange,
                                  &payload.uvRange, &payload.uv1Range, &payload.tangentRange})
            end = std::max(end, range->offset + range->size);
        const uint64 faceCount = mesh.indexCount / 3u;
        const uint64 leafCount = leaves.size / sizeof(Leaf);
        if (leaves.offset % 4u || leaves.offset < end || leaves.offset - end >= 4u ||
            leaves.stride != sizeof(Leaf) || leaves.size % sizeof(Leaf) ||
            triangles.offset != leaves.offset + leaves.size || triangles.stride != sizeof(Triangle) ||
            triangles.size != faceCount * sizeof(Triangle) ||
            triangles.offset + triangles.size != payload.bytes.size() ||
            !leafCount || leafCount > faceCount || faceCount > 128u * leafCount)
            return Code::InvalidPayload;

        // Authentication belongs to the producer. The boundary still checks
        // nonempty identities and the minimum V2 footprint before allocating
        // one counter byte per leaf (at most 64 MiB / 44).
        const uint64 pageEnd = uint64{geometry.firstPage} + geometry.pageCount;
        constexpr uint64 maxDirectory = 64ull * 1024 * 1024;
        constexpr uint64 maxArchive = 1024ull * 1024 * 1024;
        constexpr uint32 maxPageFaces = 65536u / 16u;
        const uint64 minDirectory = 128u + pageEnd * 80u + (geometry.firstPage + leafCount) * 44u;
        if (geometry.modelDigest == Hash::SHA256Digest{} || geometry.meshDigest == Hash::SHA256Digest{} ||
            geometry.directoryDigest == Hash::SHA256Digest{} || !geometry.streamGeneration ||
            geometry.meshIndex == RVX_INVALID_INDEX || geometry.materialId == RVX_INVALID_INDEX ||
            geometry.firstPage == RVX_INVALID_INDEX || !geometry.pageCount || geometry.pageCount > leafCount ||
            // V2 starts at mesh/page zero. Every prior mesh occupies at least one page.
            pageEnd > RVX_INVALID_INDEX || geometry.meshIndex > geometry.firstPage ||
            (geometry.meshIndex == 0u) != (geometry.firstPage == 0u) ||
            minDirectory > maxDirectory || minDirectory + (geometry.firstPage + faceCount) * 16u > maxArchive)
            return Code::InvalidPayload;

        // Slot 7 can use UV0 when the draw does not request UV1. Inspect
        // both complete streams, including unreferenced vertices, before
        // admitting a static V6 mesh. Missing UVs have no wind weights.
        using WindUV = std::array<float32, 2>;
        for (const auto* range : {&payload.uvRange, &payload.uv1Range})
        {
            if (!IsNonempty(*range)) continue;
            if (range->stride != sizeof(WindUV) || range->size != mesh.vertexCount * sizeof(WindUV))
                return Code::InvalidPayload;
            for (uint64 i = 0; i < mesh.vertexCount; ++i)
            {
                const auto uv = ReadUploadValue<WindUV>(payload, *range, i);
                // NatureWind.hlsli tests the marker exactly and saturates the weight.
                if (!IsFinite(uv[0]) || !IsFinite(uv[1]) || (uv[0] == -32768.0f && uv[1] > 0.0f))
                    return Code::InvalidPayload;
            }
        }

        for (uint64 i = 0; i < mesh.vertexCount; ++i)
        {
            const auto v = ReadUploadValue<Position>(payload, payload.positionRange, i);
            for (uint32 axis = 0; axis < 3; ++axis)
                if (!IsFinite(v[axis]) || v[axis] < mesh.boundsMin[axis] || v[axis] > mesh.boundsMax[axis])
                    return Code::InvalidPayload;
        }

        std::vector<uint8> remaining(static_cast<size_t>(leafCount));
        uint32 page = geometry.firstPage, pageFaces = 0;
        uint64 declaredFaces = 0;
        for (size_t i = 0; i < remaining.size(); ++i)
        {
            const auto leaf = ReadUploadValue<Leaf>(payload, leaves, i);
            if (leaf.pageIndex != page)
            {
                if (!i || leaf.pageIndex != page + 1u || leaf.pageIndex >= pageEnd)
                    return Code::InvalidPayload;
                ++page;
                pageFaces = 0;
            }
            if (!leaf.triangleCount || leaf.triangleCount > 128u ||
                leaf.triangleCount > maxPageFaces - pageFaces)
                return Code::InvalidPayload;
            for (uint32 axis = 0; axis < 3; ++axis)
                if (!IsFinite(leaf.boundsMin[axis]) || !IsFinite(leaf.boundsMax[axis]) ||
                    leaf.boundsMin[axis] > leaf.boundsMax[axis])
                    return Code::InvalidPayload;
            remaining[i] = static_cast<uint8>(leaf.triangleCount);
            pageFaces += leaf.triangleCount;
            declaredFaces += leaf.triangleCount;
        }
        if (page + 1u != pageEnd || declaredFaces != faceCount)
            return Code::InvalidPayload;

        // Triangle order is independent of directory order. Exactly one
        // debit per source face, with no underflow, exhausts every count.
        for (uint64 i = 0; i < faceCount; ++i)
        {
            const auto face = ReadUploadValue<Triangle>(payload, triangles, i);
            if (face.leafIndex >= leafCount || !remaining[face.leafIndex])
                return Code::InvalidPayload;
            --remaining[face.leafIndex];
            const auto leaf = ReadUploadValue<Leaf>(payload, leaves, face.leafIndex);
            for (uint32 corner = 0; corner < 3; ++corner)
            {
                const uint32 index = face.indices[corner];
                if (index >= mesh.vertexCount ||
                    index != ReadUploadValue<uint32>(payload, payload.indexRange, 3u * i + corner))
                    return Code::InvalidPayload;
                const auto v = ReadUploadValue<Position>(payload, payload.positionRange, index);
                for (uint32 axis = 0; axis < 3; ++axis)
                    if (v[axis] < leaf.boundsMin[axis] || v[axis] > leaf.boundsMax[axis])
                        return Code::InvalidPayload;
            }
        }
        return Code::Created;
    }

    ResourceUploadRequestCreateCode ValidateMeshRanges(
        const MeshUploadPayload& payload)
    {
        const uint64 byteCount = static_cast<uint64>(
            GetUploadPayloadBytes(payload).size());
        ResourceUploadRequestCreateCode code = ValidateRange(
            payload.positionRange, byteCount, true,
            payload.createInfo.vertexCount);
        if (code != ResourceUploadRequestCreateCode::Created)
        {
            return code;
        }

        const UploadByteRange* optionalRanges[] = {
            &payload.normalRange,
            &payload.tangentRange,
            &payload.boneIndexRange,
            &payload.boneWeightRange};
        for (const UploadByteRange* range : optionalRanges)
        {
            code = ValidateRange(*range, byteCount, true,
                                 payload.createInfo.vertexCount);
            if (code != ResourceUploadRequestCreateCode::Created)
            {
                return code;
            }
        }
        code = ValidateRange(payload.uvRange, byteCount, true);
        if (code != ResourceUploadRequestCreateCode::Created)
        {
            return code;
        }
        code = ValidateRange(payload.uv1Range, byteCount, true);
        if (code != ResourceUploadRequestCreateCode::Created)
        {
            return code;
        }

        if (payload.createInfo.indexCount != 0)
        {
            code = ValidateRange(payload.indexRange, byteCount, true,
                                 payload.createInfo.indexCount);
            if (code != ResourceUploadRequestCreateCode::Created)
            {
                return code;
            }
            for (const MeshUploadSubmesh& submesh : payload.submeshes)
            {
                if (submesh.indexOffset >
                    std::numeric_limits<uint32>::max() - submesh.indexCount)
                {
                    return ResourceUploadRequestCreateCode::PayloadRangeOverflow;
                }
                if (static_cast<uint64>(submesh.indexOffset) +
                        static_cast<uint64>(submesh.indexCount) >
                    payload.createInfo.indexCount)
                {
                    return ResourceUploadRequestCreateCode::InvalidPayload;
                }
            }
        }
        return payload.virtualGeometry ? ValidateVirtualGeometry(payload)
                                       : ResourceUploadRequestCreateCode::Created;
    }

    ResourceUploadRequestCreateCode ValidateTextureShape(
        const TextureUploadPayload& payload)
    {
        const TextureUploadCreateInfo& createInfo = payload.createInfo;
        const ResourceUploadRequestCreateCode bytesCode =
            ValidateBytes(payload);
        if (bytesCode != ResourceUploadRequestCreateCode::Created)
        {
            return bytesCode;
        }
        if (createInfo.width == 0 || createInfo.height == 0 ||
            createInfo.depth == 0 || createInfo.mipLevels == 0 ||
            createInfo.arrayLayers == 0 || !IsKnown(createInfo.format) ||
            payload.subresources.empty())
        {
            return ResourceUploadRequestCreateCode::InvalidPayload;
        }
        if (createInfo.isCubemap &&
            (createInfo.depth != 1 || createInfo.arrayLayers < 6 ||
             createInfo.arrayLayers % 6 != 0))
        {
            return ResourceUploadRequestCreateCode::InvalidPayload;
        }
        if (createInfo.isArray && createInfo.arrayLayers <= 1)
        {
            return ResourceUploadRequestCreateCode::InvalidPayload;
        }
        if (!createInfo.isCubemap && !createInfo.isArray &&
            createInfo.arrayLayers != 1)
        {
            return ResourceUploadRequestCreateCode::InvalidPayload;
        }
        return ResourceUploadRequestCreateCode::Created;
    }

    ResourceUploadRequestCreateCode ValidateTextureRanges(
        const TextureUploadPayload& payload)
    {
        const TextureUploadCreateInfo& createInfo = payload.createInfo;
        if (static_cast<uint64>(createInfo.mipLevels) >
            std::numeric_limits<uint32>::max() /
                static_cast<uint64>(createInfo.arrayLayers))
        {
            return ResourceUploadRequestCreateCode::PayloadRangeOverflow;
        }
        const uint64 expectedCount =
            static_cast<uint64>(createInfo.mipLevels) * createInfo.arrayLayers;
        if (expectedCount != static_cast<uint64>(payload.subresources.size()))
        {
            return ResourceUploadRequestCreateCode::InvalidPayload;
        }

        const uint64 byteCount = static_cast<uint64>(
            GetUploadPayloadBytes(payload).size());
        for (size_t index = 0; index < payload.subresources.size(); ++index)
        {
            const TextureUploadSubresource& subresource =
                payload.subresources[index];
            if (subresource.mipLevel >= createInfo.mipLevels ||
                subresource.arrayLayer >= createInfo.arrayLayers ||
                !IsNonempty(subresource.bytes) || subresource.bytes.stride != 0 ||
                subresource.rowPitch == 0 ||
                subresource.slicePitch < subresource.rowPitch)
            {
                return ResourceUploadRequestCreateCode::InvalidPayload;
            }
            const ResourceUploadRequestCreateCode rangeCode =
                ValidateRange(subresource.bytes, byteCount, false);
            if (rangeCode != ResourceUploadRequestCreateCode::Created)
            {
                return rangeCode;
            }
            if (subresource.bytes.size < subresource.slicePitch)
            {
                return ResourceUploadRequestCreateCode::InvalidPayload;
            }
            for (size_t previous = 0; previous < index; ++previous)
            {
                const TextureUploadSubresource& other =
                    payload.subresources[previous];
                if (other.mipLevel == subresource.mipLevel &&
                    other.arrayLayer == subresource.arrayLayer)
                {
                    return ResourceUploadRequestCreateCode::InvalidPayload;
                }
            }
        }
        return ResourceUploadRequestCreateCode::Created;
    }

    bool ValidateMaterialUploadPayloadInternal(
        const MaterialUploadPayload& payload,
        std::string& outError)
    {
        if (!ValidateMaterialStaticDescriptor(payload.staticDescriptor,
                                              outError))
        {
            return false;
        }

        const MaterialSourceData& source = payload.sourceData;
        if (!ValidateMaterialSourceData(source, outError))
        {
            return false;
        }
        if (!ValidateMaterialDescriptorSourceCompatibility(
                payload.staticDescriptor, source, outError))
        {
            return false;
        }
        MaterialDefinition definition;
        definition.descriptor = payload.staticDescriptor;
        definition.parameters = source;
        definition.textureSlots.reserve(payload.textureBindings.size());
        uint32 observedTextureFlags = 0;
        for (size_t index = 0; index < payload.textureBindings.size(); ++index)
        {
            const MaterialUploadTextureBinding& binding =
                payload.textureBindings[index];
            if (!IsDeclared(binding.slot) || !binding.texture.IsValid() ||
                binding.uvSet < 0 || binding.uvSet > 1 ||
                !IsFinite(binding.offset) ||
                !IsFinite(binding.scale) || !IsFinite(binding.rotation) ||
                !IsDeclared(binding.wrapS) || !IsDeclared(binding.wrapT) ||
                !IsDeclared(binding.minFilter) || !IsDeclared(binding.magFilter) ||
                (binding.magFilter != MaterialUploadFilterMode::Nearest &&
                 binding.magFilter != MaterialUploadFilterMode::Linear))
            {
                outError = "Material upload contains an invalid texture binding";
                return false;
            }
            for (size_t previous = 0; previous < index; ++previous)
            {
                if (payload.textureBindings[previous].slot == binding.slot)
                {
                    outError = "Material upload contains a duplicate texture binding";
                    return false;
                }
            }
            observedTextureFlags |=
                1U << static_cast<uint32>(binding.slot);
            MaterialTextureSlotDefinition slot;
            slot.slot = static_cast<MaterialTextureSlot>(binding.slot);
            slot.uvSet = static_cast<uint8>(binding.uvSet);
            slot.offset = binding.offset;
            slot.scale = binding.scale;
            slot.rotation = binding.rotation;
            slot.wrapS = static_cast<MaterialSamplerWrap>(binding.wrapS);
            slot.wrapT = static_cast<MaterialSamplerWrap>(binding.wrapT);
            slot.minFilter = static_cast<MaterialSamplerFilter>(binding.minFilter);
            slot.magFilter = static_cast<MaterialSamplerFilter>(binding.magFilter);
            definition.textureSlots.push_back(slot);
        }
        if (source.textureFlags != observedTextureFlags ||
            (payload.staticDescriptor.featureMask &
             RVX_MATERIAL_UPLOAD_FEATURE_MASK) !=
                static_cast<uint64>(observedTextureFlags))
        {
            outError =
                "Material source and descriptor texture feature masks do not match upload bindings";
            return false;
        }
        if (!ValidateMaterialDefinition(definition, outError))
            return false;
        outError.clear();
        return true;
    }

    ResourceUploadRequestCreateCode ValidateMaterialShape(
        const MaterialUploadPayload& payload)
    {
        std::string error;
        return ValidateMaterialUploadPayloadInternal(payload, error)
                   ? ResourceUploadRequestCreateCode::Created
                   : ResourceUploadRequestCreateCode::InvalidPayload;
    }

    ResourceUploadRequestCreateCode ValidatePayloadShape(
        const ResourceUploadRequestCreateInfo& info)
    {
        if (!IsDeclared(info.dependencyReadiness) || !IsDeclared(info.priority))
        {
            return ResourceUploadRequestCreateCode::InvalidPayload;
        }
        return std::visit(
            [](const auto& payload)
            {
                using PayloadType = std::decay_t<decltype(payload)>;
                if constexpr (std::is_same_v<PayloadType, MeshUploadPayload>)
                {
                    return ValidateMeshShape(payload);
                }
                else if constexpr (std::is_same_v<PayloadType, TextureUploadPayload>)
                {
                    return ValidateTextureShape(payload);
                }
                else
                {
                    return ValidateMaterialShape(payload);
                }
            },
            info.payload);
    }

    ResourceUploadRequestCreateCode ValidatePayloadRanges(
        const ResourceUploadPayload& payload)
    {
        return std::visit(
            [](const auto& value)
            {
                using PayloadType = std::decay_t<decltype(value)>;
                if constexpr (std::is_same_v<PayloadType, MeshUploadPayload>)
                {
                    return ValidateMeshRanges(value);
                }
                else if constexpr (std::is_same_v<PayloadType, TextureUploadPayload>)
                {
                    return ValidateTextureRanges(value);
                }
                else
                {
                    return ResourceUploadRequestCreateCode::Created;
                }
            },
            payload);
    }

    bool PayloadMatchesKind(const ResourceUploadRequestCreateInfo& info)
    {
        return (info.kind == RenderResourceKind::Mesh &&
                std::holds_alternative<MeshUploadPayload>(info.payload)) ||
               (info.kind == RenderResourceKind::Texture &&
                std::holds_alternative<TextureUploadPayload>(info.payload)) ||
               (info.kind == RenderResourceKind::Material &&
                std::holds_alternative<MaterialUploadPayload>(info.payload));
    }

    ResourceUploadRequestCreateCode AccumulatePayloadBytes(
        const ResourceUploadRequestCreateInfo& info,
        uint64& total)
    {
        ResourceUploadRequestCreateCode code = std::visit(
            [&total](const auto& payload)
            {
                using PayloadType = std::decay_t<decltype(payload)>;
                ResourceUploadRequestCreateCode result =
                    ResourceUploadRequestCreateCode::Created;
                if constexpr (std::is_same_v<PayloadType, MeshUploadPayload>)
                {
                    const std::span<const uint8> bytes =
                        GetUploadPayloadBytes(payload);
                    result = Detail::AccumulateOwnedBytes(
                        static_cast<uint64>(bytes.size()), sizeof(uint8), total);
                    if (result == ResourceUploadRequestCreateCode::Created)
                    {
                        result = Detail::AccumulateOwnedBytes(
                            static_cast<uint64>(payload.submeshes.size()),
                            sizeof(MeshUploadSubmesh), total);
                    }
                }
                else if constexpr (std::is_same_v<PayloadType, TextureUploadPayload>)
                {
                    const std::span<const uint8> bytes =
                        GetUploadPayloadBytes(payload);
                    result = Detail::AccumulateOwnedBytes(
                        static_cast<uint64>(bytes.size()), sizeof(uint8), total);
                    if (result == ResourceUploadRequestCreateCode::Created)
                    {
                        result = Detail::AccumulateOwnedBytes(
                            static_cast<uint64>(payload.subresources.size()),
                            sizeof(TextureUploadSubresource), total);
                    }
                }
                else
                {
                    result = Detail::AccumulateOwnedBytes(
                        static_cast<uint64>(payload.textureBindings.size()),
                        sizeof(MaterialUploadTextureBinding), total);
                    // A V5 request owns its extended parameter block even
                    // when it has no texture or dependency array.
                    if (result == ResourceUploadRequestCreateCode::Created &&
                        payload.sourceData.transport.flags != 0u)
                    {
                        result = Detail::AccumulateOwnedBytes(
                            1u, sizeof(MaterialTransportParameters), total);
                    }
                }
                return result;
            },
            info.payload);
        if (code != ResourceUploadRequestCreateCode::Created)
        {
            return code;
        }
        return Detail::AccumulateOwnedBytes(
            static_cast<uint64>(info.dependencies.size()),
            sizeof(RenderResourceHandle), total);
    }
} // namespace

uint32 GetResourceUploadRequestSchemaVersion(const ResourceUploadPayload& payload) noexcept
{
    if (const auto* mesh = std::get_if<MeshUploadPayload>(&payload); mesh && mesh->virtualGeometry)
        return RVX_RESOURCE_UPLOAD_REQUEST_SCHEMA_VERSION_V6;
    const auto* material = std::get_if<MaterialUploadPayload>(&payload);
    return material && material->sourceData.transport.flags != 0u
        ? RVX_RESOURCE_UPLOAD_REQUEST_SCHEMA_VERSION_V5
        : RVX_RESOURCE_UPLOAD_REQUEST_SCHEMA_VERSION;
}

bool ValidateMaterialUploadPayload(
    const MaterialUploadPayload& payload,
    std::string& outError)
{
    return ValidateMaterialUploadPayloadInternal(payload, outError);
}

namespace Detail
{
    ResourceUploadRequestCreateCode AccumulateOwnedBytes(
        uint64 elementCount,
        uint64 elementSize,
        uint64& total) noexcept
    {
        if (elementSize != 0 &&
            elementCount > std::numeric_limits<uint64>::max() / elementSize)
        {
            return ResourceUploadRequestCreateCode::PayloadByteCountOverflow;
        }
        const uint64 addition = elementCount * elementSize;
        if (total > std::numeric_limits<uint64>::max() - addition)
        {
            return ResourceUploadRequestCreateCode::PayloadByteCountOverflow;
        }
        total += addition;
        return ResourceUploadRequestCreateCode::Created;
    }
} // namespace Detail

ResourceUploadRequestCreateResult ResourceUploadRequest::Create(
    ResourceUploadRequestCreateInfo info)
{
    auto fail = [](ResourceUploadRequestCreateCode code)
    {
        return ResourceUploadRequestCreateResult{code, {}};
    };

    if (info.schemaId != RVX_RESOURCE_UPLOAD_REQUEST_SCHEMA_ID ||
        info.schemaVersion != GetResourceUploadRequestSchemaVersion(info.payload))
    {
        return fail(ResourceUploadRequestCreateCode::InvalidSchema);
    }
    if (info.sequence == 0)
    {
        return fail(ResourceUploadRequestCreateCode::InvalidSequence);
    }
    if (!info.assetId.IsValid())
    {
        return fail(ResourceUploadRequestCreateCode::InvalidAsset);
    }
    if (!info.handle.IsValid())
    {
        return fail(ResourceUploadRequestCreateCode::InvalidHandle);
    }
    if (!IsDeclared(info.kind))
    {
        return fail(ResourceUploadRequestCreateCode::InvalidKind);
    }
    if (info.operation != RenderResourceContentOperation::Create &&
        info.operation != RenderResourceContentOperation::Replace)
    {
        return fail(ResourceUploadRequestCreateCode::InvalidContentOperation);
    }
    if (info.sourceRevision != 0 &&
        info.provenance.sourceRevision != 0 &&
        info.sourceRevision != info.provenance.sourceRevision)
    {
        return fail(ResourceUploadRequestCreateCode::ConflictingSourceRevision);
    }
    // Compatibility Create builders may still provide the revision only in
    // provenance. Replace always requires the explicit v2 authority field.
    if (info.operation == RenderResourceContentOperation::Create &&
        info.sourceRevision == 0)
    {
        info.sourceRevision = info.provenance.sourceRevision;
    }
    if (info.operation == RenderResourceContentOperation::Replace &&
        info.sourceRevision == 0)
    {
        return fail(ResourceUploadRequestCreateCode::InvalidSourceRevision);
    }
    info.provenance.sourceRevision = info.sourceRevision;
    if (!PayloadMatchesKind(info))
    {
        return fail(ResourceUploadRequestCreateCode::PayloadKindMismatch);
    }

    ResourceUploadRequestCreateCode code = ValidatePayloadShape(info);
    if (code != ResourceUploadRequestCreateCode::Created)
    {
        return fail(code);
    }
    code = ValidatePayloadRanges(info.payload);
    if (code != ResourceUploadRequestCreateCode::Created)
    {
        return fail(code);
    }

    uint64 derivedPayloadBytes = 0;
    code = AccumulatePayloadBytes(info, derivedPayloadBytes);
    if (code != ResourceUploadRequestCreateCode::Created)
    {
        return fail(code);
    }
    if (derivedPayloadBytes != info.declaredPayloadBytes)
    {
        return fail(ResourceUploadRequestCreateCode::DiagnosticByteCountMismatch);
    }

    for (size_t index = 0; index < info.dependencies.size(); ++index)
    {
        const RenderResourceHandle dependency = info.dependencies[index];
        if (!dependency.IsValid())
        {
            return fail(ResourceUploadRequestCreateCode::InvalidDependency);
        }
        if (dependency == info.handle)
        {
            return fail(ResourceUploadRequestCreateCode::SelfDependency);
        }
        for (size_t previous = 0; previous < index; ++previous)
        {
            if (info.dependencies[previous] == dependency)
            {
                return fail(ResourceUploadRequestCreateCode::DuplicateDependency);
            }
        }
    }

    if (const auto* material =
            std::get_if<MaterialUploadPayload>(&info.payload))
    {
        // Material texture bindings are executable resource references, not
        // diagnostics. Require the dependency set to be exactly the unique
        // set of bound texture handles so RequireAll readiness cannot be
        // bypassed by omitting a binding or diluted with unrelated handles.
        for (const MaterialUploadTextureBinding& binding :
             material->textureBindings)
        {
            if (std::find(info.dependencies.begin(), info.dependencies.end(),
                          binding.texture) == info.dependencies.end())
            {
                return fail(ResourceUploadRequestCreateCode::InvalidDependency);
            }
        }
        for (const RenderResourceHandle dependency : info.dependencies)
        {
            if (std::none_of(material->textureBindings.begin(),
                             material->textureBindings.end(),
                             [dependency](
                                 const MaterialUploadTextureBinding& binding)
                             {
                                 return binding.texture == dependency;
                             }))
            {
                return fail(ResourceUploadRequestCreateCode::InvalidDependency);
            }
        }
    }

    ResourceUploadRequestRef request(
        new ResourceUploadRequest(std::move(info), derivedPayloadBytes));
    return ResourceUploadRequestCreateResult{
        ResourceUploadRequestCreateCode::Created, std::move(request)};
}

ResourceUploadRequest::ResourceUploadRequest(ResourceUploadRequestCreateInfo&& info,
                                             uint64 derivedPayloadBytes)
    : m_schemaId(info.schemaId)
    , m_schemaVersion(info.schemaVersion)
    , m_sequence(info.sequence)
    , m_assetId(info.assetId)
    , m_handle(info.handle)
    , m_kind(info.kind)
    , m_operation(info.operation)
    , m_sourceRevision(info.sourceRevision)
    , m_payload(std::move(info.payload))
    , m_dependencies(std::move(info.dependencies))
    , m_dependencyReadiness(info.dependencyReadiness)
    , m_derivedPayloadBytes(derivedPayloadBytes)
    , m_declaredPayloadBytes(info.declaredPayloadBytes)
    , m_priority(info.priority)
    , m_provenance(info.provenance)
{
}

uint32 ResourceUploadRequest::GetSchemaId() const noexcept { return m_schemaId; }
uint32 ResourceUploadRequest::GetSchemaVersion() const noexcept { return m_schemaVersion; }
uint64 ResourceUploadRequest::GetSequence() const noexcept { return m_sequence; }
AssetId ResourceUploadRequest::GetAssetId() const noexcept { return m_assetId; }
RenderResourceHandle ResourceUploadRequest::GetHandle() const noexcept { return m_handle; }
RenderResourceKind ResourceUploadRequest::GetKind() const noexcept { return m_kind; }
RenderResourceContentOperation ResourceUploadRequest::GetOperation() const noexcept
{
    return m_operation;
}
uint64 ResourceUploadRequest::GetSourceRevision() const noexcept
{
    return m_sourceRevision;
}
uint64 ResourceUploadRequest::GetDerivedPayloadBytes() const noexcept
{
    return m_derivedPayloadBytes;
}
uint64 ResourceUploadRequest::GetDeclaredPayloadBytes() const noexcept
{
    return m_declaredPayloadBytes;
}
const ResourceUploadPayload& ResourceUploadRequest::GetPayload() const noexcept
{
    return m_payload;
}
const std::vector<RenderResourceHandle>&
ResourceUploadRequest::GetDependencies() const noexcept
{
    return m_dependencies;
}
RenderDependencyReadiness
ResourceUploadRequest::GetDependencyReadiness() const noexcept
{
    return m_dependencyReadiness;
}
RenderUploadPriority ResourceUploadRequest::GetPriority() const noexcept
{
    return m_priority;
}
const ResourceUploadDiagnosticProvenance&
ResourceUploadRequest::GetProvenance() const noexcept
{
    return m_provenance;
}
} // namespace RVX
