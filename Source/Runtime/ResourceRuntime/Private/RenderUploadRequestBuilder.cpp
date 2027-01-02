#include "Resource/RenderUploadRequestBuilder.h"

#include "Resource/Cooked/VirtualGeometryMeshStream.h"
#include "Resource/Types/MaterialResource.h"
#include "Resource/Types/MeshResource.h"
#include "Resource/Types/TextureResource.h"

#include <algorithm>
#include <cstring>
#include <exception>
#include <iterator>
#include <limits>
#include <span>
#include <utility>

namespace RVX::Resource
{
namespace
{
    struct TextureFormatLayout
    {
        uint32 blockWidth = 1;
        uint32 blockHeight = 1;
        uint32 bytesPerBlock = 0;
    };

    bool CheckedAdd(uint64 left, uint64 right, uint64& result)
    {
        if (left > std::numeric_limits<uint64>::max() - right)
            return false;
        result = left + right;
        return true;
    }

    bool CheckedMultiply(uint64 left, uint64 right, uint64& result)
    {
        if (left != 0 && right > std::numeric_limits<uint64>::max() / left)
            return false;
        result = left * right;
        return true;
    }

    bool AppendRange(std::vector<uint8>& destination,
                     const void* source,
                     size_t size,
                     size_t stride,
                     UploadByteRange& range)
    {
        if (source == nullptr || size == 0)
        {
            range = {};
            return true;
        }
        if (stride == 0 || size > std::numeric_limits<uint64>::max() ||
            destination.size() > std::numeric_limits<uint64>::max() - size)
        {
            return false;
        }

        range.offset = static_cast<uint64>(destination.size());
        range.size = static_cast<uint64>(size);
        if (stride > std::numeric_limits<uint32>::max())
            return false;
        range.stride = static_cast<uint32>(stride);
        const auto* bytes = static_cast<const uint8*>(source);
        destination.insert(destination.end(), bytes, bytes + size);
        return true;
    }

    MeshUploadIndexType ConvertIndexType(IndexType type)
    {
        switch (type)
        {
            case IndexType::UInt8: return MeshUploadIndexType::UInt8;
            case IndexType::UInt16: return MeshUploadIndexType::UInt16;
            case IndexType::UInt32: return MeshUploadIndexType::UInt32;
        }
        return MeshUploadIndexType::UInt32;
    }

    uint32 GetIndexStride(MeshUploadIndexType type)
    {
        switch (type)
        {
            case MeshUploadIndexType::UInt8: return 1;
            case MeshUploadIndexType::UInt16: return 2;
            case MeshUploadIndexType::UInt32: return 4;
        }
        return 0;
    }

    MeshUploadPrimitiveTopology ConvertTopology(PrimitiveType topology)
    {
        switch (topology)
        {
            case PrimitiveType::TriangleStrip:
                return MeshUploadPrimitiveTopology::TriangleStrip;
            case PrimitiveType::TriangleFan:
                return MeshUploadPrimitiveTopology::TriangleFan;
            case PrimitiveType::Lines:
                return MeshUploadPrimitiveTopology::Lines;
            case PrimitiveType::LineStrip:
                return MeshUploadPrimitiveTopology::LineStrip;
            case PrimitiveType::LineLoop:
                return MeshUploadPrimitiveTopology::LineLoop;
            case PrimitiveType::Points:
                return MeshUploadPrimitiveTopology::Points;
            case PrimitiveType::Triangles:
            default:
                return MeshUploadPrimitiveTopology::Triangles;
        }
    }

    TextureUploadFormat ConvertTextureFormat(TextureFormat format)
    {
        switch (format)
        {
            case TextureFormat::RGBA8: return TextureUploadFormat::RGBA8;
            case TextureFormat::RGBA16F: return TextureUploadFormat::RGBA16F;
            case TextureFormat::RGBA32F: return TextureUploadFormat::RGBA32F;
            case TextureFormat::RGB8: return TextureUploadFormat::RGB8;
            case TextureFormat::RG8: return TextureUploadFormat::RG8;
            case TextureFormat::R8: return TextureUploadFormat::R8;
            case TextureFormat::BC1: return TextureUploadFormat::BC1;
            case TextureFormat::BC3: return TextureUploadFormat::BC3;
            case TextureFormat::BC5: return TextureUploadFormat::BC5;
            case TextureFormat::BC7: return TextureUploadFormat::BC7;
            case TextureFormat::Unknown: return TextureUploadFormat::Unknown;
        }
        return TextureUploadFormat::Unknown;
    }

    TextureFormatLayout GetTextureLayout(TextureFormat format)
    {
        switch (format)
        {
            case TextureFormat::RGBA8: return {1, 1, 4};
            case TextureFormat::RGBA16F: return {1, 1, 8};
            case TextureFormat::RGBA32F: return {1, 1, 16};
            case TextureFormat::RGB8: return {1, 1, 3};
            case TextureFormat::RG8: return {1, 1, 2};
            case TextureFormat::R8: return {1, 1, 1};
            case TextureFormat::BC1: return {4, 4, 8};
            case TextureFormat::BC3:
            case TextureFormat::BC5:
            case TextureFormat::BC7: return {4, 4, 16};
            case TextureFormat::Unknown: return {};
        }
        return {};
    }

    MaterialUploadWrapMode ConvertWrap(MaterialSamplerWrap mode)
    {
        switch (mode)
        {
            case MaterialSamplerWrap::MirrorRepeat:
                return MaterialUploadWrapMode::MirrorRepeat;
            case MaterialSamplerWrap::ClampToEdge:
                return MaterialUploadWrapMode::ClampToEdge;
            case MaterialSamplerWrap::ClampToBorder:
                return MaterialUploadWrapMode::ClampToBorder;
            case MaterialSamplerWrap::Repeat:
            default:
                return MaterialUploadWrapMode::Repeat;
        }
    }

    MaterialUploadFilterMode ConvertFilter(MaterialSamplerFilter mode)
    {
        switch (mode)
        {
            case MaterialSamplerFilter::Nearest:
                return MaterialUploadFilterMode::Nearest;
            case MaterialSamplerFilter::NearestMipmapNearest:
                return MaterialUploadFilterMode::NearestMipmapNearest;
            case MaterialSamplerFilter::LinearMipmapNearest:
                return MaterialUploadFilterMode::LinearMipmapNearest;
            case MaterialSamplerFilter::NearestMipmapLinear:
                return MaterialUploadFilterMode::NearestMipmapLinear;
            case MaterialSamplerFilter::LinearMipmapLinear:
                return MaterialUploadFilterMode::LinearMipmapLinear;
            case MaterialSamplerFilter::Linear:
            default:
                return MaterialUploadFilterMode::Linear;
        }
    }

    RenderUploadRequestBuildResult FinishRequest(
        ResourceUploadRequestCreateInfo info)
    {
        ResourceUploadRequestCreateResult created =
            ResourceUploadRequest::Create(std::move(info));
        if (created.code != ResourceUploadRequestCreateCode::Created)
        {
            return {RenderUploadRequestBuildCode::RequestRejected,
                    created.code,
                    {}};
        }
        return {RenderUploadRequestBuildCode::Built,
                created.code,
                std::move(created.request)};
    }

    RenderUploadRequestBuildResult BuildMesh(
        const MeshResource& resource,
        RenderResourceHandle handle,
        uint64 sequence,
        RenderUploadPriority priority,
        uint64 sourceRevision,
        RenderResourceContentOperation operation,
        const VirtualGeometryPreparedMesh* geometry = nullptr)
    {
        const std::shared_ptr<Mesh> mesh = resource.GetMesh();
        const AABB bounds = resource.GetBounds();
        const VertexAttribute* position =
            mesh ? mesh->GetAttribute(VertexBufferNames::Position) : nullptr;
        if (!mesh || mesh->GetVertexCount() == 0 || position == nullptr ||
            position->GetData() == nullptr || position->GetTotalSize() == 0 ||
            position->GetStride() == 0 || !bounds.IsValid())
        {
            return {RenderUploadRequestBuildCode::InvalidResource};
        }

        MeshUploadPayload payload;
        payload.cookedRasterOrderKey = resource.GetCookedRasterOrderKey();
        payload.createInfo.vertexCount = static_cast<uint64>(mesh->GetVertexCount());
        payload.createInfo.indexCount = static_cast<uint64>(mesh->GetIndexCount());
        payload.createInfo.indexType = ConvertIndexType(mesh->GetIndexType());
        payload.createInfo.topology = ConvertTopology(mesh->GetPrimitiveType());
        payload.createInfo.boundsMin = bounds.GetMin();
        payload.createInfo.boundsMax = bounds.GetMax();

        const auto appendAttribute = [&payload](const VertexAttribute* attribute,
                                                UploadByteRange& range)
        {
            return attribute == nullptr
                       ? AppendRange(payload.bytes, nullptr, 0, 0, range)
                       : AppendRange(payload.bytes,
                                     attribute->GetData(),
                                     attribute->GetTotalSize(),
                                     attribute->GetStride(),
                                     range);
        };

        const auto& indexData = mesh->GetIndexData();
        const auto findValidatedUVAttribute =
            [&mesh](const char* const* names,
                    size_t nameCount,
                    const VertexAttribute*& outAttribute)
        {
            outAttribute = nullptr;
            for (size_t index = 0; index < nameCount; ++index)
            {
                const VertexAttribute* candidate =
                    mesh->GetAttribute(names[index]);
                if (candidate == nullptr)
                {
                    continue;
                }

                const bool isValidUV =
                    candidate->GetData() != nullptr &&
                    candidate->GetVertexCount() == mesh->GetVertexCount() &&
                    candidate->GetComponents() == 2 &&
                    candidate->GetType() == AttributeType::Float &&
                    candidate->GetStride() == sizeof(Vec2) &&
                    candidate->GetTotalSize() ==
                        mesh->GetVertexCount() * sizeof(Vec2);
                if (!isValidUV)
                {
                    return false;
                }

                if (outAttribute == nullptr)
                {
                    outAttribute = candidate;
                }
            }
            return true;
        };

        const char* const uv0Names[] = {
            VertexBufferNames::UV0,
            VertexBufferNames::UV,
            "texcoord0",
            "TEXCOORD_0",
            "texcoord"};
        const char* const uv1Names[] = {
            VertexBufferNames::UV1,
            "texcoord1",
            "TEXCOORD_1"};
        const VertexAttribute* uv = nullptr;
        const VertexAttribute* uv1 = nullptr;
        if (!findValidatedUVAttribute(uv0Names,
                                      std::size(uv0Names),
                                      uv) ||
            !findValidatedUVAttribute(uv1Names,
                                      std::size(uv1Names),
                                      uv1))
        {
            return {RenderUploadRequestBuildCode::InvalidResource};
        }

        std::vector<Vec2> fallbackUVs;
        if (uv == nullptr)
        {
            fallbackUVs.assign(mesh->GetVertexCount(), Vec2{0.0f, 0.0f});
        }

        const VertexAttribute* tangent =
            mesh->GetAttribute(VertexBufferNames::Tangent);
        const bool hasTangentBasis =
            tangent != nullptr && tangent->GetData() != nullptr &&
            tangent->GetVertexCount() == mesh->GetVertexCount() &&
            tangent->GetComponents() == 4 &&
            tangent->GetType() == AttributeType::Float &&
            tangent->GetStride() == sizeof(Vec4) &&
            tangent->GetTotalSize() != 0;
        payload.createInfo.hasTangentBasis = hasTangentBasis;
        payload.createInfo.hasAuthoredUV0 = uv != nullptr;

        std::vector<Vec4> fallbackTangents;
        if (!hasTangentBasis)
        {
            fallbackTangents.assign(mesh->GetVertexCount(),
                                    Vec4{1.0f, 0.0f, 0.0f, 1.0f});
        }

        if ((mesh->GetIndexCount() != 0 &&
             !AppendRange(payload.bytes,
                          indexData.empty() ? nullptr : indexData.data(),
                          indexData.size(),
                          GetIndexStride(payload.createInfo.indexType),
                          payload.indexRange)) ||
            !appendAttribute(position, payload.positionRange) ||
            !appendAttribute(mesh->GetAttribute(VertexBufferNames::Normal),
                             payload.normalRange) ||
            !AppendRange(payload.bytes,
                         uv != nullptr ? uv->GetData() : fallbackUVs.data(),
                         uv != nullptr ? uv->GetTotalSize()
                                       : fallbackUVs.size() * sizeof(Vec2),
                         uv != nullptr ? uv->GetStride() : sizeof(Vec2),
                         payload.uvRange) ||
            !AppendRange(payload.bytes,
                         uv1 != nullptr ? uv1->GetData() : nullptr,
                         uv1 != nullptr ? uv1->GetTotalSize() : 0,
                         uv1 != nullptr ? uv1->GetStride() : 0,
                         payload.uv1Range) ||
            !AppendRange(payload.bytes,
                         hasTangentBasis ? tangent->GetData()
                                             : fallbackTangents.data(),
                         hasTangentBasis ? tangent->GetTotalSize()
                                             : fallbackTangents.size() * sizeof(Vec4),
                         hasTangentBasis ? tangent->GetStride()
                                             : sizeof(Vec4),
                         payload.tangentRange) ||
            !appendAttribute(mesh->GetAttribute(VertexBufferNames::BoneIndices),
                             payload.boneIndexRange) ||
            !appendAttribute(mesh->GetAttribute(VertexBufferNames::BoneWeights),
                             payload.boneWeightRange))
        {
            return {RenderUploadRequestBuildCode::PayloadOverflow};
        }

        if (mesh->GetIndexCount() != 0)
        {
            if (mesh->HasSubMeshes())
            {
                payload.submeshes.reserve(mesh->GetSubMeshes().size());
                for (const auto& submesh : mesh->GetSubMeshes())
                {
                    payload.submeshes.push_back(MeshUploadSubmesh{
                        submesh.indexOffset,
                        submesh.indexCount,
                        submesh.baseVertex,
                        ConvertTopology(submesh.primitive.value_or(
                            mesh->GetPrimitiveType()))});
                }
            }
            else
            {
                payload.submeshes.push_back(MeshUploadSubmesh{
                    0,
                    static_cast<uint32>(mesh->GetIndexCount()),
                    0,
                    payload.createInfo.topology});
            }
        }

        if (geometry)
        {
            const auto leaves = std::as_bytes(std::span(geometry->leaves));
            const auto triangles = std::as_bytes(std::span(geometry->triangles));
            auto metadata = geometry->metadata;
            const size_t padding = (4u - payload.bytes.size() % 4u) % 4u;
            uint64 total = 0;
            if (!CheckedAdd(payload.bytes.size(), padding, total) ||
                !CheckedAdd(total, leaves.size(), total) || !CheckedAdd(total, triangles.size(), total) ||
                total > payload.bytes.max_size())
                return {RenderUploadRequestBuildCode::PayloadOverflow};
            payload.bytes.reserve(static_cast<size_t>(total));
            payload.bytes.resize(payload.bytes.size() + padding, 0u);
            if (!AppendRange(payload.bytes, leaves.data(), leaves.size(),
                             sizeof(VirtualGeometryUploadLeaf), metadata.leaves) ||
                !AppendRange(payload.bytes, triangles.data(), triangles.size(),
                             sizeof(VirtualGeometryUploadTriangle), metadata.triangles))
                return {RenderUploadRequestBuildCode::PayloadOverflow};
            payload.virtualGeometry = metadata;
        }

        uint64 submeshBytes = 0;
        uint64 declaredBytes = 0;
        if (!CheckedMultiply(static_cast<uint64>(payload.submeshes.size()),
                             sizeof(MeshUploadSubmesh),
                             submeshBytes) ||
            !CheckedAdd(static_cast<uint64>(payload.bytes.size()),
                        submeshBytes,
                        declaredBytes))
        {
            return {RenderUploadRequestBuildCode::PayloadOverflow};
        }
        ResourceUploadRequestCreateInfo info;
        info.sequence = sequence;
        info.assetId = AssetId{resource.GetId()};
        info.handle = handle;
        info.kind = RenderResourceKind::Mesh;
        if (geometry)
            info.schemaVersion = RVX_RESOURCE_UPLOAD_REQUEST_SCHEMA_VERSION_V6;
        info.operation = operation;
        info.sourceRevision = sourceRevision;
        info.payload = std::move(payload);
        info.declaredPayloadBytes = declaredBytes;
        info.priority = priority;
        info.provenance.sourceRevision = sourceRevision;
        info.provenance.sourceKind = static_cast<uint32>(resource.GetType());
        return FinishRequest(std::move(info));
    }

    RenderUploadRequestBuildResult BuildTexture(
        const TextureResource& resource,
        RenderResourceHandle handle,
        uint64 sequence,
        RenderUploadPriority priority,
        uint64 sourceRevision,
        RenderResourceContentOperation operation)
    {
        const TextureMetadata& metadata = resource.GetMetadata();
        const TextureFormatLayout layout = GetTextureLayout(metadata.format);
        if (metadata.width == 0 || metadata.height == 0 ||
            metadata.depth == 0 || metadata.mipLevels == 0 ||
            metadata.arrayLayers == 0 || layout.bytesPerBlock == 0 ||
            resource.GetData().empty())
        {
            return {RenderUploadRequestBuildCode::InvalidResource};
        }

        TextureUploadPayload payload;
        payload.createInfo.width = metadata.width;
        payload.createInfo.height = metadata.height;
        payload.createInfo.depth = metadata.depth;
        payload.createInfo.mipLevels = metadata.mipLevels;
        payload.createInfo.arrayLayers = metadata.arrayLayers;
        payload.createInfo.format = ConvertTextureFormat(metadata.format);
        payload.createInfo.isCubemap = metadata.isCubemap;
        payload.createInfo.isArray = metadata.isArray;
        payload.createInfo.isSRGB = metadata.isSRGB;
        // The request must remain valid after the resource publishes a new
        // backing store, so capture the currently visible texture bytes now.
        payload.bytes = resource.GetData();
        const std::span<const uint8> textureBytes = payload.bytes;
        if (textureBytes.empty())
            return {RenderUploadRequestBuildCode::InvalidResource};

        uint64 offset = 0;
        for (uint32 mip = 0; mip < metadata.mipLevels; ++mip)
        {
            const uint32 width =
                mip >= 32U ? 1U : std::max(1U, metadata.width >> mip);
            const uint32 height =
                mip >= 32U ? 1U : std::max(1U, metadata.height >> mip);
            const uint32 depth =
                mip >= 32U ? 1U : std::max(1U, metadata.depth >> mip);
            const uint64 blocksWide =
                (static_cast<uint64>(width) + layout.blockWidth - 1U) /
                layout.blockWidth;
            const uint64 blocksHigh =
                (static_cast<uint64>(height) + layout.blockHeight - 1U) /
                layout.blockHeight;
            uint64 rowPitch = 0;
            uint64 slicePitch = 0;
            uint64 subresourceBytes = 0;
            if (!CheckedMultiply(blocksWide,
                                 layout.bytesPerBlock,
                                 rowPitch) ||
                !CheckedMultiply(rowPitch, blocksHigh, slicePitch) ||
                !CheckedMultiply(slicePitch, depth, subresourceBytes))
            {
                return {RenderUploadRequestBuildCode::PayloadOverflow};
            }

            for (uint32 layer = 0; layer < metadata.arrayLayers; ++layer)
            {
                uint64 end = 0;
                if (!CheckedAdd(offset, subresourceBytes, end) ||
                    end > textureBytes.size())
                {
                    return {RenderUploadRequestBuildCode::InvalidResource};
                }
                payload.subresources.push_back(TextureUploadSubresource{
                    UploadByteRange{offset, subresourceBytes, 0},
                    mip,
                    layer,
                    rowPitch,
                    slicePitch});
                offset = end;
            }
        }
        if (offset != textureBytes.size())
        {
            return {RenderUploadRequestBuildCode::InvalidResource};
        }

        uint64 subresourceTableBytes = 0;
        uint64 declaredBytes = 0;
        if (!CheckedMultiply(
                static_cast<uint64>(payload.subresources.size()),
                sizeof(TextureUploadSubresource),
                subresourceTableBytes) ||
            !CheckedAdd(static_cast<uint64>(textureBytes.size()),
                        subresourceTableBytes,
                        declaredBytes))
        {
            return {RenderUploadRequestBuildCode::PayloadOverflow};
        }

        ResourceUploadRequestCreateInfo info;
        info.sequence = sequence;
        info.assetId = AssetId{resource.GetId()};
        info.handle = handle;
        info.kind = RenderResourceKind::Texture;
        info.operation = operation;
        info.sourceRevision = sourceRevision;
        info.payload = std::move(payload);
        info.declaredPayloadBytes = declaredBytes;
        info.priority = priority;
        info.provenance.sourceRevision = sourceRevision;
        info.provenance.sourceKind = static_cast<uint32>(resource.GetType());
        return FinishRequest(std::move(info));
    }

    RenderUploadRequestBuildResult BuildMaterial(
        const MaterialResource& resource,
        RenderResourceHandle handle,
        uint64 sequence,
        const RenderResourceDependencyResolver& dependencyResolver,
        RenderUploadPriority priority,
        uint64 sourceRevision,
        RenderResourceContentOperation operation)
    {
        const MaterialDefinition& definition = resource.GetMaterialDefinition();
        std::string materialError;
        if (!ValidateMaterialDefinition(definition, materialError))
        {
            return {RenderUploadRequestBuildCode::InvalidResource};
        }

        MaterialUploadPayload payload;
        payload.cookedRasterOrderKey = resource.GetCookedRasterOrderKey();
        payload.sourceData = definition.parameters;
        payload.staticDescriptor = definition.descriptor;

        struct UploadSlot
        {
            MaterialUploadTextureSlot uploadSlot;
            MaterialTextureSlot materialSlot;
            const char* resourceName;
        };
        constexpr UploadSlot slots[] = {
            {MaterialUploadTextureSlot::BaseColor,
             MaterialTextureSlot::BaseColor, "albedo"},
            {MaterialUploadTextureSlot::Normal,
             MaterialTextureSlot::Normal, "normal"},
            {MaterialUploadTextureSlot::MetallicRoughness,
             MaterialTextureSlot::MetallicRoughness, "metallic_roughness"},
            {MaterialUploadTextureSlot::Occlusion,
             MaterialTextureSlot::Occlusion, "ao"},
            {MaterialUploadTextureSlot::Emissive,
             MaterialTextureSlot::Emissive, "emissive"},
            {MaterialUploadTextureSlot::ToonRamp,
             MaterialTextureSlot::ToonRamp, "toon_ramp"},
            {MaterialUploadTextureSlot::Transmission,
             MaterialTextureSlot::Transmission, "transmission"},
            {MaterialUploadTextureSlot::Thickness,
             MaterialTextureSlot::Thickness, "thickness"},
            {MaterialUploadTextureSlot::Specular,
             MaterialTextureSlot::Specular, "specular"},
            {MaterialUploadTextureSlot::SpecularColor,
             MaterialTextureSlot::SpecularColor, "specular_color"},
            {MaterialUploadTextureSlot::Clearcoat,
             MaterialTextureSlot::Clearcoat, "clearcoat"},
            {MaterialUploadTextureSlot::ClearcoatRoughness,
             MaterialTextureSlot::ClearcoatRoughness, "clearcoat_roughness"},
            {MaterialUploadTextureSlot::ClearcoatNormal,
             MaterialTextureSlot::ClearcoatNormal, "clearcoat_normal"}};

        std::vector<RenderResourceHandle> dependencies;
        for (const UploadSlot& slot : slots)
        {
            const ResourceHandle<TextureResource> sourceTexture =
                resource.GetTexture(slot.resourceName);
            if (!sourceTexture)
                continue;

            const auto metadata = std::find_if(
                definition.textureSlots.begin(), definition.textureSlots.end(),
                [&slot](const MaterialTextureSlotDefinition& candidate)
                {
                    return candidate.slot == slot.materialSlot;
                });
            if (metadata == definition.textureSlots.end())
            {
                return {RenderUploadRequestBuildCode::InvalidResource};
            }
            if (!dependencyResolver)
            {
                return {RenderUploadRequestBuildCode::DependencyUnavailable};
            }
            const RenderResourceHandle texture = dependencyResolver(
                AssetId{sourceTexture.GetId()}, RenderResourceKind::Texture);
            if (!texture.IsValid())
            {
                return {RenderUploadRequestBuildCode::DependencyUnavailable};
            }

            MaterialUploadTextureBinding binding;
            binding.slot = slot.uploadSlot;
            binding.texture = texture;
            binding.isDefaultFallback = sourceTexture->IsDefaultFallback();
            binding.uvSet = metadata->uvSet;
            binding.offset = metadata->offset;
            binding.scale = metadata->scale;
            binding.rotation = metadata->rotation;
            binding.wrapS = ConvertWrap(metadata->wrapS);
            binding.wrapT = ConvertWrap(metadata->wrapT);
            binding.minFilter = ConvertFilter(metadata->minFilter);
            binding.magFilter = ConvertFilter(metadata->magFilter);
            payload.textureBindings.push_back(binding);
            if (std::find(dependencies.begin(), dependencies.end(), texture) ==
                dependencies.end())
            {
                dependencies.push_back(texture);
            }
        }

        if (payload.textureBindings.size() != definition.textureSlots.size())
            return {RenderUploadRequestBuildCode::InvalidResource};

        uint64 bindingBytes = 0;
        uint64 dependencyBytes = 0;
        uint64 declaredBytes = 0;
        if (!CheckedMultiply(
                static_cast<uint64>(payload.textureBindings.size()),
                sizeof(MaterialUploadTextureBinding),
                bindingBytes) ||
            !CheckedMultiply(static_cast<uint64>(dependencies.size()),
                             sizeof(RenderResourceHandle),
                             dependencyBytes) ||
            !CheckedAdd(bindingBytes, dependencyBytes, declaredBytes) ||
            (payload.sourceData.transport.flags != 0u &&
             !CheckedAdd(declaredBytes, sizeof(MaterialTransportParameters), declaredBytes)))
        {
            return {RenderUploadRequestBuildCode::PayloadOverflow};
        }

        ResourceUploadRequestCreateInfo info;
        info.sequence = sequence;
        info.assetId = AssetId{resource.GetId()};
        info.handle = handle;
        info.kind = RenderResourceKind::Material;
        info.operation = operation;
        info.sourceRevision = sourceRevision;
        info.payload = std::move(payload);
        info.schemaVersion = GetResourceUploadRequestSchemaVersion(info.payload);
        info.dependencies = std::move(dependencies);
        info.declaredPayloadBytes = declaredBytes;
        info.priority = priority;
        info.provenance.sourceRevision = sourceRevision;
        info.provenance.sourceKind = static_cast<uint32>(resource.GetType());
        return FinishRequest(std::move(info));
    }
} // namespace

    RenderUploadRequestBuildResult RenderUploadRequestBuilder::BuildVirtualGeometry(
        const MeshResource& resource, RenderResourceHandle handle, uint64 sequence,
        const VirtualGeometryMeshStream& stream, std::string& diagnostic,
        RenderUploadPriority priority, uint64 sourceRevision, RenderResourceContentOperation operation)
    {
        diagnostic.clear();
        const auto ordinary = [&](const char* reason)
        {
            diagnostic = reason;
            return Build(resource, handle, sequence, {}, priority, sourceRevision, operation);
        };
        if (operation != RenderResourceContentOperation::Create || !handle.IsValid() ||
            !sequence || resource.GetId() == InvalidResourceId)
            return ordinary("Virtual geometry requires an initial mesh creation");
        const auto source = resource.GetCookedSourceIdentity();
        const auto* prepared = source ? stream.GetReady(*source) : nullptr;
        if (!prepared)
            return ordinary("No ready pages matching this cooked mesh source");

        const auto mesh = resource.GetLODMesh(0);
        if (!mesh || mesh != resource.GetMesh() || mesh->GetIndexType() != IndexType::UInt32 ||
            mesh->GetPrimitiveType() != PrimitiveType::Triangles || mesh->GetSubMeshes().size() != 1 ||
            mesh->GetAttribute(VertexBufferNames::BoneIndices) || mesh->GetAttribute(VertexBufferNames::BoneWeights))
            return ordinary("Virtual geometry requires a single unskinned UInt32 triangle section");
        const auto& part = mesh->GetSubMeshes().front();
        if (part.indexOffset || part.baseVertex || part.indexCount != mesh->GetIndexCount() ||
            part.primitive.value_or(mesh->GetPrimitiveType()) != PrimitiveType::Triangles ||
            part.materialId != prepared->metadata.materialId)
            return ordinary("Virtual geometry does not match the LOD0 section or material");
        try
        {
            auto result = BuildMesh(resource, handle, sequence, priority, sourceRevision, operation, prepared);
            // The contract checks every index against LOD0 and every corner against
            // its leaf bounds. Recheck the session after copying the borrowed arrays.
            if (result.request && stream.GetReady(*source) == prepared &&
                resource.GetCookedSourceIdentity() == source)
                return result;
        }
        catch (const std::exception&)
        {
            return ordinary("Virtual geometry suffix allocation failed");
        }
        return ordinary("Virtual geometry V6 validation failed or the source expired");
    }

    RenderUploadRequestBuildResult RenderUploadRequestBuilder::Build(
        const IResource& resource,
        RenderResourceHandle handle,
        uint64 sequence,
        const RenderResourceDependencyResolver& dependencyResolver,
        RenderUploadPriority priority,
        uint64 sourceRevision,
        RenderResourceContentOperation operation)
    {
        if (resource.GetId() == InvalidResourceId || !handle.IsValid() ||
            sequence == 0)
        {
            return {RenderUploadRequestBuildCode::InvalidResource};
        }

        switch (resource.GetType())
        {
            case ResourceType::Mesh:
            {
                const auto* mesh = dynamic_cast<const MeshResource*>(&resource);
                return mesh != nullptr
                           ? BuildMesh(*mesh,
                                       handle,
                                       sequence,
                                       priority,
                                       sourceRevision,
                                       operation)
                           : RenderUploadRequestBuildResult{
                                 RenderUploadRequestBuildCode::InvalidResource};
            }
            case ResourceType::Texture:
            {
                const auto* texture =
                    dynamic_cast<const TextureResource*>(&resource);
                return texture != nullptr
                           ? BuildTexture(*texture,
                                          handle,
                                          sequence,
                                          priority,
                                          sourceRevision,
                                          operation)
                           : RenderUploadRequestBuildResult{
                                 RenderUploadRequestBuildCode::InvalidResource};
            }
            case ResourceType::Material:
            {
                const auto* material =
                    dynamic_cast<const MaterialResource*>(&resource);
                return material != nullptr
                           ? BuildMaterial(*material,
                                           handle,
                                           sequence,
                                           dependencyResolver,
                                           priority,
                                           sourceRevision,
                                           operation)
                           : RenderUploadRequestBuildResult{
                                 RenderUploadRequestBuildCode::InvalidResource};
            }
            default:
                return {RenderUploadRequestBuildCode::UnsupportedResource};
        }
    }
} // namespace RVX::Resource
