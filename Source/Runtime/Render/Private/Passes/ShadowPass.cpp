/**
 * @file ShadowPass.cpp
 * @brief ShadowPass implementation
 */

#include "Render/Passes/ShadowPass.h"
#include "Render/Animation/RenderDeformationFrameResources.h"
#include "Graph/RenderSetupRecorder.h"
#include "Lighting/DirectionalShadowRange.h"
#include "Lighting/StaticLocalShadowCache.h"
#include "Passes/MaterialTextureGraphBindings.h"
#include "Passes/RigidObjectBatch.h"
#include "Passes/ShadowCasterVisibility.h"
#include "Passes/ShadowPipelineBatch.h"
#include "Core/Log.h"
#include "Render/Graph/ResourceViewCache.h"
#include "Render/Material/MaterialSystem.h"
#include "Render/Passes/LocalShadowPass.h"
#include "Render/PipelineCache.h"
#include "Render/Renderer/RenderScene.h"
#include "Render/Renderer/ViewData.h"
#include "Resources/RenderResourceResolver.h"
#include "RHI/RHIDescriptor.h"
#include "RHI/RHIPipeline.h"
#include "RHI/RHIRenderPass.h"
#include "RHI/RHISampler.h"
#include "Submission/ResidentShadowStream.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <type_traits>
#include <unordered_set>

namespace RVX
{
namespace
{
    constexpr float RVX_SHADOW_EPSILON = 0.0001f;
    constexpr float RVX_DIRECTIONAL_SHADOW_CLEAR_DEPTH = 1.0f;

    [[nodiscard]] bool SamePaletteMetadata(
        const RenderSkinningPaletteMetadata& left,
        const RenderSkinningPaletteMetadata& right) noexcept
    {
        return left.providerComponentId == right.providerComponentId &&
               left.sourceModelResourceId == right.sourceModelResourceId &&
               left.poseSequence == right.poseSequence &&
               left.paletteHash == right.paletteHash &&
               left.paletteCount == right.paletteCount;
    }

    [[nodiscard]] bool ResolveSkinningPaletteBinding(
        const RenderObject& object,
        const MeshGPUBuffers& buffers,
        const RenderDeformationFrameResources* resources,
        SkinningPaletteBufferBinding& outBuffers,
        SkinningPaletteSliceBinding& outSlice) noexcept
    {
        outBuffers = {};
        outSlice = {};
        if (!object.HasSkinningData())
            return true;
        if (!buffers.HasSkinningVertexData() || resources == nullptr ||
            !resources->IsComplete() || object.entityId == 0 ||
            !object.HasValidSkinningPalette())
        {
            return false;
        }
        const RenderDeformationPaletteSlice* const slice =
            resources->FindSlice(object.entityId);
        if (slice == nullptr || !slice->IsStructurallyValid() ||
            slice->matrixCount != object.skinningMatrices.size() ||
            !SamePaletteMetadata(slice->currentMetadata, object.skinningPalette) ||
            slice->currentOffset > resources->GetMatrixCount() - slice->matrixCount ||
            slice->previousOffset > resources->GetMatrixCount() - slice->matrixCount ||
            (slice->previousValid &&
             (!object.HasValidPreviousSkinningPalette() ||
              !SamePaletteMetadata(
                  slice->previousMetadata, object.previousSkinningPalette))) ||
            (!slice->previousValid &&
             (object.HasValidPreviousSkinningPalette() ||
              slice->previousMetadata.paletteCount != 0)))
        {
            return false;
        }
        outBuffers.currentPaletteBuffer = resources->GetCurrentPaletteBuffer();
        outBuffers.previousPaletteBuffer = resources->GetPreviousPaletteBuffer();
        outSlice.currentOffset = slice->currentOffset;
        outSlice.previousOffset = slice->previousOffset;
        outSlice.matrixCount = slice->matrixCount;
        outSlice.previousValid = slice->previousValid;
        return outBuffers.HasPalettes() && outSlice.IsWellFormed();
    }

    [[nodiscard]] bool HasExactDeformationBuffers(
        RenderGraphPassContext& context,
        const RenderDeformationFrameResources* resources,
        RGBufferHandle currentHandle,
        RGBufferHandle previousHandle) noexcept
    {
        return resources != nullptr && resources->IsComplete() &&
               resources->GetMatrixCount() != 0 && currentHandle.IsValid() &&
               previousHandle.IsValid() &&
               context.GetBuffer(currentHandle) ==
                   resources->GetCurrentPaletteBuffer().Get() &&
               context.GetBuffer(previousHandle) ==
                   resources->GetPreviousPaletteBuffer().Get();
    }

    bool ValidateRetainedObjectIdentityIndex(const RenderScene& scene) noexcept
    {
        for (size_t index = 0; index < scene.GetObjectCount(); ++index)
        {
            const RenderObject& object = scene.GetObject(index);
            if (object.entityId == 0 ||
                scene.FindObject(object.entityId) != &object)
            {
                return false;
            }
        }
        return true;
    }

    const RenderObject* ResolveUniqueObject(const RenderScene& scene,
                                            RenderObjectId objectId,
                                            uint32 primitiveData) noexcept
    {
        if (objectId == 0 || primitiveData >= scene.GetObjectCount())
        {
            return nullptr;
        }

        const RenderObject& indexedObject = scene.GetObject(primitiveData);
        if (indexedObject.entityId != objectId)
        {
            return nullptr;
        }

        const RenderObject* const uniqueObject = scene.FindObject(objectId);
        return uniqueObject == &indexedObject ? uniqueObject : nullptr;
    }

    bool HasMeshBufferSemantic(const RenderMeshResourceData& mesh,
                               RenderMeshBufferSemantic semantic) noexcept
    {
        return std::any_of(mesh.buffers.begin(),
                           mesh.buffers.end(),
                           [semantic](const RenderOwnedBuffer& owned)
                           {
                               return owned.semantic == semantic &&
                                   owned.buffer.Get() != nullptr;
                           });
    }

    const MeshUploadSubmesh* ResolveMeshSubmesh(
        const RenderMeshResourceData& mesh,
        uint32 submeshIndex,
        MeshUploadSubmesh& syntheticSubmesh) noexcept
    {
        if (submeshIndex < mesh.submeshes.size())
        {
            return &mesh.submeshes[submeshIndex];
        }
        if (submeshIndex == 0 && mesh.submeshes.empty() &&
            mesh.createInfo.indexCount != 0)
        {
            syntheticSubmesh.indexCount =
                static_cast<uint32>(mesh.createInfo.indexCount);
            return &syntheticSubmesh;
        }
        return nullptr;
    }

    bool HasDrawFlag(RenderDrawFlags flags, RenderDrawFlags flag) noexcept
    {
        return (static_cast<uint32>(flags) & static_cast<uint32>(flag)) != 0;
    }

    bool IsSkinnedPacket(const RenderDrawPacket& packet) noexcept
    {
        return HasDrawFlag(packet.flags, RenderDrawFlags::Skinned) ||
            packet.pipelineKey.skinned;
    }

    Vec3 NormalizeOr(const Vec3& value, const Vec3& fallback)
    {
        const float valueLength = length(value);
        if (valueLength > RVX_SHADOW_EPSILON)
        {
            return value / valueLength;
        }
        return fallback;
    }

    bool IsFinitePositive(float value)
    {
        return std::isfinite(value) && value > RVX_SHADOW_EPSILON;
    }

    float RoundToTexel(float value, float texelSize)
    {
        if (!IsFinitePositive(texelSize))
        {
            return value;
        }
        return std::floor(value / texelSize + 0.5f) * texelSize;
    }

    ShadowDepthBiasState MakeShadowDepthBiasState(const ShadowPassConfig& config)
    {
        ShadowDepthBiasState biasState;
        biasState.constantBias = config.casterDepthBias;
        biasState.slopeScaledBias = config.casterSlopeScaledDepthBias;
        biasState.biasClamp = config.casterDepthBiasClamp;
        return biasState;
    }

    auto MakeShadowPipelineBatch(PipelineCache& cache, const ShadowPassConfig& config,
                                 RenderGraphBuilder& builder)
    {
        return ShadowPipelineBatch(cache, MakeShadowDepthBiasState(config),
            [&builder](RHIPipeline* pipeline)
            {
                return builder.RetainSubmissionResource(Ref<RefCounted>(pipeline));
            });
    }

    struct FrustumSlice
    {
        std::array<Vec3, 8> corners{};
        Vec3 center{0.0f, 0.0f, 0.0f};
        float radius = 1.0f;
    };

    FrustumSlice BuildFrustumSlice(const ViewData& view, float nearDistance, float farDistance)
    {
        FrustumSlice slice;

        const float aspect = IsFinitePositive(view.aspectRatio) ? view.aspectRatio : 1.0f;
        const float fov = IsFinitePositive(view.fieldOfView) ? view.fieldOfView : 1.0472f;
        const float tanHalfFov = std::tan(fov * 0.5f);

        const Vec3 forward = NormalizeOr(view.cameraForward, Vec3(0.0f, 0.0f, -1.0f));
        Vec3 right = NormalizeOr(GetRightFromMatrix(view.inverseViewMatrix), Vec3(1.0f, 0.0f, 0.0f));
        Vec3 up = NormalizeOr(GetUpFromMatrix(view.inverseViewMatrix), Vec3(0.0f, 1.0f, 0.0f));

        if (std::abs(dot(right, forward)) > 0.95f)
        {
            right = NormalizeOr(cross(forward, Vec3(0.0f, 1.0f, 0.0f)), Vec3(1.0f, 0.0f, 0.0f));
        }
        if (std::abs(dot(up, forward)) > 0.95f)
        {
            up = NormalizeOr(cross(right, forward), Vec3(0.0f, 1.0f, 0.0f));
        }

        const float nearHeight = tanHalfFov * nearDistance;
        const float nearWidth = nearHeight * aspect;
        const float farHeight = tanHalfFov * farDistance;
        const float farWidth = farHeight * aspect;

        const Vec3 nearCenter = view.cameraPosition + forward * nearDistance;
        const Vec3 farCenter = view.cameraPosition + forward * farDistance;

        const auto writePlane = [&](size_t offset, const Vec3& center, float halfWidth, float halfHeight)
        {
            slice.corners[offset + 0] = center - right * halfWidth - up * halfHeight;
            slice.corners[offset + 1] = center + right * halfWidth - up * halfHeight;
            slice.corners[offset + 2] = center + right * halfWidth + up * halfHeight;
            slice.corners[offset + 3] = center - right * halfWidth + up * halfHeight;
        };

        writePlane(0, nearCenter, nearWidth, nearHeight);
        writePlane(4, farCenter, farWidth, farHeight);

        for (const Vec3& corner : slice.corners)
        {
            slice.center += corner;
        }
        slice.center /= static_cast<float>(slice.corners.size());

        for (const Vec3& corner : slice.corners)
        {
            slice.radius = std::max(slice.radius, length(corner - slice.center));
        }

        return slice;
    }

    DirectionalShadowRecordOutput MakeDirectionalShadowRecordOutput(
        const RenderPassRecordIdentity& identity,
        uint64 lightingPlanIdentity,
        const ShadowPass& recorder)
    {
        DirectionalShadowRecordOutput output;
        output.identity = identity;
        output.lightingPlanIdentity = lightingPlanIdentity;

        const ShadowPassStats& stats = recorder.GetStats();
        const ShadowPassConfig& config = recorder.GetConfig();
        const std::vector<ShadowCascade>& cascades = recorder.GetCascades();
        const std::vector<RGTextureHandle>& cascadeHandles =
            recorder.GetCascadeTextureHandles();
        const RGTextureHandle shadowMap = recorder.GetShadowMapTextureHandle();
        const uint32 cascadeCount = static_cast<uint32>(cascades.size());
        const bool cascadeHandlesHaveCurrentProvenance = std::all_of(
            cascadeHandles.begin(),
            cascadeHandles.end(),
            [&identity](const RGTextureHandle& cascadeHandle)
            {
                return HasCurrentGraphProvenance(cascadeHandle, identity);
            });
        if (!shadowMap.IsValid() ||
            !HasCurrentGraphProvenance(shadowMap, identity) ||
            config.shadowMapSize == 0 ||
            cascadeCount == 0 ||
            cascadeCount != config.numCascades ||
            cascadeCount != stats.configuredCascadeCount ||
            cascadeCount != stats.declaredCascadeResourceCount ||
            cascadeCount != cascadeHandles.size() ||
            !cascadeHandlesHaveCurrentProvenance ||
            cascadeCount > RVX_MAX_DIRECTIONAL_SHADOW_CASCADES)
        {
            return output;
        }

        output.enabled = true;
        output.shadowMap = shadowMap;
        output.shadowMapSize = config.shadowMapSize;
        output.cascadeBlendRatio = config.cascadeBlendRatio;
        output.shadowBias = config.shadowBias;
        output.normalBias = config.normalBias;
        output.filterRadiusTexels = config.filterRadiusTexels;
        output.cascadeViewProjections.reserve(cascadeCount);
        output.cascadeSplitDepths.reserve(cascadeCount);
        for (const ShadowCascade& cascade : cascades)
        {
            output.cascadeViewProjections.push_back(cascade.viewProjection);
            output.cascadeSplitDepths.push_back(cascade.splitDepth);
        }
        const bool compatible = lightingPlanIdentity != 0
            ? output.IsCompatibleWith(identity, lightingPlanIdentity)
            : output.IsCompatibleWith(identity);
        if (!compatible)
        {
            output = {};
            output.identity = identity;
            output.lightingPlanIdentity = lightingPlanIdentity;
        }
        return output;
    }

    LocalShadowRecordOutput MakeLocalShadowRecordOutput(
        const RenderPassRecordIdentity& identity,
        const std::shared_ptr<const LightingFramePlan>& lightingPlan,
        const std::shared_ptr<const LocalShadowAtlasPlan>& atlasPlan,
        const LocalShadowPassOutput& passOutput)
    {
        LocalShadowRecordOutput output;
        output.identity = identity;
        if (lightingPlan == nullptr || atlasPlan == nullptr)
        {
            return output;
        }

        output.frameIdentity = atlasPlan->GetFrameIdentity();
        output.viewIdentity = atlasPlan->GetViewIdentity();
        output.lightingPlanIdentity = lightingPlan->GetIdentityHash();
        if (!passOutput.IsValid() ||
            passOutput.frameIdentity != output.frameIdentity ||
            passOutput.viewIdentity != output.viewIdentity ||
            passOutput.lightingPlanIdentity != output.lightingPlanIdentity ||
            passOutput.localShadowPlanIdentity !=
                atlasPlan->GetLocalShadowPlanIdentity() ||
            passOutput.atlasPlanIdentity != atlasPlan->GetIdentityHash() ||
            passOutput.atlasGeneration != atlasPlan->GetAtlasGeneration())
        {
            return output;
        }

        output.enabled = true;
        output.localShadowPlanIdentity = passOutput.localShadowPlanIdentity;
        output.atlasPlanIdentity = passOutput.atlasPlanIdentity;
        output.atlasGeneration = passOutput.atlasGeneration;
        output.depthAtlas = passOutput.depthAtlas;
        output.pageDepthLayers = passOutput.pageDepthLayers;
        output.pageResolution = passOutput.pageResolution;
        output.pageCount = passOutput.pageCount;
        if (!output.IsCompatibleWith(identity,
                                     output.frameIdentity,
                                     output.viewIdentity,
                                     output.lightingPlanIdentity))
        {
            output = {};
            output.identity = identity;
            output.frameIdentity = atlasPlan->GetFrameIdentity();
            output.viewIdentity = atlasPlan->GetViewIdentity();
            output.lightingPlanIdentity = lightingPlan->GetIdentityHash();
        }
        return output;
    }

} // namespace

// Borrowed only during setup. All members are validated even when only a
// group leader needs an owning draw and the corresponding GPU bindings.
struct ShadowPass::ValidatedCaster
{
    const DirectDrawPacket& packet;
    AABB casterBounds;
    bool masked;
    bool skinned;
};

// Only world-space facts. Never retain a graph, a submission binding, a
// light-space visibility decision, or an earlier recording's packet ID.
struct ShadowPass::CasterPreflight
{
    struct Row
    {
        RenderDrawPacket packet;
        RenderSubmissionLayout layout;
        AssetId geometryAssetId;
        AssetId materialAssetId;
        uint32 sourcePacketIndex;
        uint32 sourceOrdinal;
        AABB bounds;
    };

    RenderScene frozen;
    const RenderResourceRegistry* registry = nullptr;
    uint64 revision = 0;
    uint32 natureFlags = 0;
    Vec4 currentWind{};
    Vec4 previousWind{};
    std::vector<Row> rows;

    bool Matches(const RenderScene& scene, const RenderResourceRegistry& resources,
                 const ViewData& view, const DirectDrawPacketBatch& batch) const
    {
        if (&scene.GetObjects() != &frozen.GetObjects() || &resources != registry ||
            resources.GetContentRevision() != revision || rows.size() != batch.packets.size() ||
            natureFlags != view.natureAttributeFlags || currentWind != view.currentVegetationWind ||
            previousWind != view.previousVegetationWind)
            return false;

        for (size_t i = 0; i < rows.size(); ++i)
        {
            const auto& row = rows[i];
            const auto& draw = batch.packets[i];
            // Eviction can make a mesh unavailable before its revision changes.
            if (row.packet != draw.packet || row.layout != draw.layout ||
                row.geometryAssetId != draw.geometryAssetId || row.materialAssetId != draw.materialAssetId ||
                row.sourcePacketIndex != draw.sourcePacketIndex || row.sourceOrdinal != draw.sourceOrdinal ||
                !resources.ResolveMesh(draw.packet.geometryKey.mesh))
                return false;
        }
        return true;
    }
};

struct ShadowPass::PlannedShadowDraw
{
    explicit PlannedShadowDraw(const ValidatedCaster& caster)
        : packet(caster.packet), casterBounds(caster.casterBounds),
          masked(caster.masked), skinned(caster.skinned)
    {
    }

    // Scoped to one cascade or atlas page. Only submitted casters update the state.
    struct BindingState
    {
        RHIPipeline* pipeline = nullptr;
        const MaterialBindingResult* material = nullptr;
        std::array<RHIBuffer*, 8> vertices{};
        RHIBuffer* indices = nullptr;
    };

    void Bind(RHICommandContext& ctx, RHIPipeline* selectedPipeline,
              RHIDescriptorSet* frameSet, BindingState& bound) const
    {
        if (bound.pipeline != selectedPipeline)
        {
            bound = {};
            bound.pipeline = selectedPipeline;
            ctx.SetPipeline(selectedPipeline);
            ctx.SetDescriptorSet(0, frameSet);
        }

        // Object offsets and skinning slices belong to the individual draw.
        ctx.SetDescriptorSet(1, objectBinding.descriptorSet.Get(), objectBinding.dynamicOffsets);
        if (masked && (!bound.material ||
                       bound.material->descriptorSet != materialBinding.descriptorSet ||
                       bound.material->dynamicOffsets != materialBinding.dynamicOffsets))
        {
            ctx.SetDescriptorSet(2, materialBinding.descriptorSet, materialBinding.dynamicOffsets);
            bound.material = &materialBinding;
        }

        const auto bindVertex = [&](uint32 slot, RHIBuffer* buffer)
        {
            if (bound.vertices[slot] != buffer)
            {
                ctx.SetVertexBuffer(slot, buffer);
                bound.vertices[slot] = buffer;
            }
        };
        bindVertex(0, buffers.positionBuffer);
        if (masked)
        {
            bindVertex(2, buffers.uvBuffer);
            bindVertex(7, packet.packet.pipelineKey.requiresUV1 ? buffers.uv1Buffer : buffers.uvBuffer);
        }
        if (buffers.boneIndicesBuffer)
            bindVertex(4, buffers.boneIndicesBuffer);
        if (buffers.boneWeightsBuffer)
            bindVertex(5, buffers.boneWeightsBuffer);
        if (instanced)
            bindVertex(6, instanceIndexBuffer.Get());
        if (bound.indices != buffers.indexBuffer)
        {
            ctx.SetIndexBuffer(buffers.indexBuffer, RHIFormat::R32_UINT);
            bound.indices = buffers.indexBuffer;
        }
    }

    DirectDrawPacket packet;
    MeshGPUBuffers buffers;
    SubmeshGPUInfo submesh;
    RHIPipeline* pipeline = nullptr;
    RHIPipeline* localShadowPipeline = nullptr;
    ObjectConstantBinding objectBinding;
    MaterialBindingResult materialBinding;
    RHIBufferRef instanceIndexBuffer;
    AABB casterBounds;
    uint32 representedPacketCount = 1;
    bool instanced = false;
    bool masked = false;
    bool skinned = false;
};

namespace
{
    // Only value fields belong here. Never hash C++ padding, transient descriptors,
    // graph handles, packet epochs, upload-ring offsets or frame-qualified plan hashes.
    struct StaticShadowDigest
    {
        Hash::SHA256Hasher hash;
        bool valid = true;

        template<class T> void Put(T value)
        {
            static_assert(std::is_enum_v<T> || std::is_integral_v<T>);
            const auto word = static_cast<uint64>(value);
            hash.Update(&word, sizeof(word));
        }

        void Put(float32 value)
        {
            valid &= std::isfinite(value);
            Put(std::bit_cast<uint32>(value));
        }

        template<class... Args> void Add(const Args&... args) { (Put(args), ...); }
        void Put(const Vec2& v) { Add(v.x, v.y); }
        void Put(const Vec3& v) { Add(v.x, v.y, v.z); }
        void Put(const Vec4& v) { Add(v.x, v.y, v.z, v.w); }
        void Put(const Mat4& matrix) { Add(matrix[0], matrix[1], matrix[2], matrix[3]); }
        void Put(RenderResourceHandle handle) { Add(handle.slot, handle.generation); }

        bool Physical(const RHIResource* resource)
        {
            if (!resource || !resource->GetResourceInstanceId().IsValid())
                return false;
            Put(resource->GetResourceInstanceId().value);
            return true;
        }
    };

    bool AddStaticShadowPages(StaticShadowDigest& key, const LocalShadowAtlasPlan& atlas,
                              const LightingFramePlan& lighting, const ShadowPassConfig& config)
    {
        const auto& frame = atlas.GetFrameIdentity();
        const auto& view = atlas.GetViewIdentity();
        const auto& texture = atlas.GetTextureContract();
        if (!atlas.IsValid() || !lighting.IsValid() || !texture.IsValid() || !texture.textureRequired ||
            atlas.GetPages().empty() || frame != lighting.GetFrameIdentity() || view != lighting.GetViewIdentity() ||
            atlas.GetLightingPlanIdentity() != lighting.GetIdentityHash() || !view.IsValid() ||
            view.role != ViewRole::Main || view.subViewIndex != 0)
            return false;

        key.Add(view.sceneRuntimeId, view.cameraEntityPacked, view.role, view.subViewIndex,
                frame.surfaceGeneration, frame.configurationRevision, lighting.GetQuality(),
                lighting.GetQualityRevision(), lighting.GetLightingConfigurationRevision(),
                atlas.GetAtlasGeneration(), atlas.GetCoordinateSystem(), atlas.GetDepthConvention(),
                atlas.GetNearPlane(), texture.pageCapacity, texture.pageResolution, texture.descriptor.format,
                texture.estimatedAllocationBytes);
        key.Add(config.shadowMapSize, config.numCascades, config.maxDistance, config.cascadeSplitLambda,
                config.shadowBias, config.normalBias, config.filterRadiusTexels, config.stabilizeCascades,
                config.cascadeBlendRatio, config.casterDepthBias, config.casterSlopeScaledDepthBias,
                config.casterDepthBiasClamp, config.rayTracedShadowMode,
                config.rayTracedTemporalAccumulation, config.rayTracedLightAngularRadius,
                config.rayTracedSamplesPerPixel, config.rayTracedTemporalBlendFactor,
                config.rayTracedHistoryDepthThreshold, config.rayTracedHistoryNormalThreshold,
                config.rayTracedHistoryVelocityRejectionScale, config.rayTracedInstanceMask);

        // Per-type buffer ordinals, not the position in the interleaved light array.
        const auto& lights = lighting.GetLocalLights();
        key.Put(lights.size());
        for (const auto& light : lights)
            key.Add(light.lightId, light.type, light.priority, light.position, light.direction, light.color,
                    light.normalizedIntensity, light.range, light.innerConeRadians, light.outerConeRadians,
                    light.layerMask, light.castsShadows);

        key.Put(atlas.GetPages().size());
        for (const auto& page : atlas.GetPages())
        {
            const auto& allocation = page.allocationHandle;
            if (!page.lightId || page.pageIndex >= texture.pageCapacity ||
                !allocation.Matches(atlas.GetLocalShadowPlanIdentity(), atlas.GetAtlasGeneration(), page.lightType))
                return false;
            uint32 ordinal = 0;
            bool found = false;
            for (const auto& light : lights)
            {
                if (light.type != page.lightType)
                    continue;
                if (light.lightId == page.lightId)
                {
                    if (found || !light.castsShadows || light.position != page.lightPosition ||
                        ordinal != page.lightBufferIndex)
                        return false;
                    found = true;
                }
                ++ordinal;
            }
            if (!found)
                return false;
            key.Add(page.pageIndex, page.lightId, page.lightType, page.lightBufferIndex, allocation.slot,
                    allocation.generation, allocation.type, page.projection, page.lightPosition, page.forward,
                    page.up, page.fieldOfViewRadians, page.nearPlane, page.farPlane, page.view,
                    page.projectionMatrix, page.viewProjection);
        }
        return key.valid;
    }

    bool AddStaticShadowMaterial(StaticShadowDigest& key, const RenderResourceRegistry& registry,
                                 const RenderDrawPacket& packet, AssetId materialId,
                                 const RenderMaterialResourceData& material)
    {
        const auto handle = packet.materialKey.material;
        const auto revision = registry.GetContentRevision(handle);
        const auto& policy = material.staticDescriptor;
        if (!material.metadataValid || !materialId.IsValid() || !revision ||
            registry.GetExactAssetId(handle) != materialId ||
            policy.shadowPolicy != packet.pipelineKey.shadowPolicy ||
            policy.cullMode != packet.pipelineKey.cullMode ||
            material.samplers.size() != material.textureBindings.size())
            return false;
        key.Add(handle, revision, materialId.value, policy.parameterLayoutHash, policy.featureMask,
                policy.shadowPolicy, policy.blendMode, policy.cullMode, policy.shadingModel,
                material.sourceData.baseColorFactor, material.sourceData.alphaMode,
                material.sourceData.alphaCutoff, material.sourceData.textureFlags, material.textureBindings.size());
        for (size_t i = 0; i < material.textureBindings.size(); ++i)
        {
            const auto& source = material.textureBindings[i];
            const auto asset = registry.GetExactAssetId(source.texture);
            const auto content = registry.GetContentRevision(source.texture);
            if (!asset.IsValid() || !content || source.isDefaultFallback ||
                !key.Physical(registry.ResolveTextureObject(source.texture)) ||
                !key.Physical(material.samplers[i].Get()))
                return false;
            key.Add(source.slot, source.texture, asset.value, content, source.uvSet, source.offset,
                    source.scale, source.rotation, source.wrapS, source.wrapT, source.minFilter, source.magFilter);
        }
        return key.valid;
    }

    bool AddStaticShadowMask(StaticShadowDigest& key, const RenderResourceRegistry& registry,
                             const RenderDrawPacket& packet, const MeshGPUBuffers& buffers,
                             const MaterialBindingResult& binding)
    {
        const auto* material = registry.ResolveMaterial(packet.materialKey.material);
        const auto* mesh = registry.ResolveMesh(packet.geometryKey.mesh);
        if (!material || !mesh || !binding.IsDrawable() || !binding.descriptorSet->IsReadyForBinding() ||
            binding.material != packet.materialKey.material ||
            binding.contentRevision != registry.GetContentRevision(binding.material) ||
            !binding.descriptorContentKey || !binding.descriptorRevision ||
            binding.textureEntries.size() != material->textureBindings.size() ||
            binding.parameterLayoutHash != material->staticDescriptor.parameterLayoutHash ||
            binding.featureMask != material->staticDescriptor.featureMask)
            return false;

        // Shadow preflight explicitly sets allowNormalMap=false. DepthOnly.PSMainMasked
        // samples BaseColor only. Never excuse a missing texture or sampler because a
        // normal map was also disabled. All source generations were checked above.
        constexpr auto normal = static_cast<uint32>(MaterialTextureFlags::HasNormal);
        constexpr auto color = static_cast<uint32>(MaterialTextureFlags::HasBaseColor);
        if ((binding.fallbackTextureFlags & ~normal) ||
            binding.usedFallback != (binding.fallbackTextureFlags == normal))
            return false;

        bool hasColor = false, disabledNormal = false;
        for (size_t i = 0; i < material->textureBindings.size(); ++i)
        {
            const auto& source = material->textureBindings[i];
            const auto it = std::find_if(binding.textureEntries.begin(), binding.textureEntries.end(),
                [&](const auto& entry) { return entry.slot == source.slot; });
            if (it == binding.textureEntries.end() || !it->IsValid() || it->texture != source.texture ||
                it->contentRevision != registry.GetContentRevision(it->texture) ||
                it->sampler != MaterialBindingSamplerPolicy{source.wrapS, source.wrapT, source.minFilter, source.magFilter})
                return false;
            if (it->fallbackUsed)
            {
                if (source.slot != MaterialUploadTextureSlot::Normal || disabledNormal)
                    return false;
                disabledNormal = true;
            }
            if (source.slot != MaterialUploadTextureSlot::BaseColor)
                continue;
            if (hasColor || (source.uvSet != 0 && source.uvSet != 1) ||
                (source.uvSet == 0 && !mesh->createInfo.hasAuthoredUV0) ||
                (source.uvSet == 1 && (!packet.pipelineKey.requiresUV1 || buffers.uv1Buffer == buffers.uvBuffer)) ||
                !buffers.HasTextureCoordinateSet(static_cast<uint32>(source.uvSet)) ||
                !key.Physical(source.uvSet ? buffers.uv1Buffer : buffers.uvBuffer))
                return false;
            hasColor = true;
            bool srv = false, sampler = false;
            for (const auto& entry : binding.descriptorSet->GetDescriptorSnapshot())
            {
                if (entry.binding == GetMaterialTextureDescriptorBinding(source.slot))
                {
                    if (srv || entry.arrayElement || !entry.textureView ||
                        entry.textureView->GetTexture() != registry.ResolveTextureObject(source.texture))
                        return false;
                    const auto& range = entry.textureView->GetSubresourceRange();
                    key.Add(entry.textureView->GetFormat(), range.baseMipLevel, range.mipLevelCount,
                            range.baseArrayLayer, range.arrayLayerCount, range.aspect);
                    srv = true;
                }
                if (entry.binding == GetMaterialSamplerDescriptorBinding(source.slot))
                {
                    if (sampler || entry.arrayElement || !entry.sampler ||
                        entry.sampler != material->samplers[i].Get())
                        return false;
                    sampler = true;
                }
            }
            if (!srv || !sampler)
                return false;
        }

        // Descriptor pages and dynamic offsets are transient. The content key,
        // immutable material revision and actual texture resources identify the draw.
        key.Add(binding.descriptorContentKey, binding.textureFlags, binding.fallbackTextureFlags);
        return hasColor == ((binding.textureFlags & color) != 0) &&
               hasColor == ((material->sourceData.textureFlags & color) != 0) &&
               disabledNormal == binding.usedFallback;
    }
} // namespace

void ShadowPass::SetStaticLocalShadowCache(StaticLocalShadowCache* cache, uint32 frameSlot) noexcept
{
    m_staticLocalShadowCache = cache;
    m_staticLocalShadowFrameSlot = cache ? frameSlot : RVX_INVALID_INDEX;
}

bool ShadowPass::BuildStaticLocalShadowKey(const RenderPassExecutionData& execution,
                                           const CasterPreflight& preflight,
                                           StaticLocalShadowKey& output) const
{
    const auto* snapshot = execution.frameSnapshot.get();
    const auto& view = execution.view;
    if (!snapshot || !execution.lightingPlan || !execution.localShadowAtlasPlan ||
        !m_pipelineCache || !m_resourceRegistry || m_renderScene != &snapshot->scene ||
        !HasPreparedLocalShadowCasterState() || m_plannedShadowDraws.empty() ||
        m_directInstancingPreflightFailed || m_stats.instancingFallbackBatchCount ||
        view.natureAttributeFlags || view.currentVegetationWind != Vec4(0.0f) ||
        view.previousVegetationWind != Vec4(0.0f))
        return false;
    const auto& atlas = *execution.localShadowAtlasPlan;
    const auto& registry = *m_resourceRegistry;
    const auto* direct = snapshot->GetFrozenShadowBatch(view);
    if (!direct || !direct->succeeded || direct->batch.packets.empty() ||
        !preflight.Matches(*m_renderScene, registry, view, direct->batch) ||
        !preflight.revision || execution.identity.frameSequence != atlas.GetFrameIdentity().frameSequence ||
        m_localShadowAtlasPlanIdentity != atlas.GetIdentityHash() ||
        m_localShadowAtlasGeneration != atlas.GetAtlasGeneration() ||
        atlas.GetPages().size() != m_localShadowPageIndices.size())
        return false;

    StaticShadowDigest key;
    key.hash.Update("RVX.StaticLocalShadowInputs.v1");
    key.Add(preflight.revision, m_pipelineCache->GetConfig().reverseZ, view.instancingMode);
    if (!AddStaticShadowPages(key, atlas, *execution.lightingPlan, m_config))
        return false;

    // The original shadow processor records one entry per authoritative batch
    // (including skips); camera visibility is intentionally absent from this join.
    const auto& stream = snapshot->GetMeshPassPreparation().shadow.packets;
    const auto& packets = direct->batch.packets;
    std::vector<bool> covered(stream.size(), false);
    for (const auto& draw : packets)
    {
        const size_t source = draw.sourcePacketIndex;
        if (source >= stream.size() || covered[source] || draw.packet != stream[source].packet ||
            draw.geometryAssetId != stream[source].geometryAssetId ||
            draw.materialAssetId != stream[source].materialAssetId)
            return false;
        covered[source] = true;
    }
    size_t source = 0;
    const auto& objects = m_renderScene->GetObjects();
    key.Add(objects.size(), stream.size(), packets.size());
    std::unordered_set<RenderResourceHandle, RenderResourceHandleHash> materials;
    for (size_t index = 0; index < objects.size(); ++index)
    {
        const auto& object = objects[index];
        if (!object.entityId || !object.drawable || !object.meshBatchesAuthoritative ||
            object.meshBatches.empty() || object.HasSkinningData() || object.previousSkinningPaletteValid ||
            !object.previousSkinningMatrices.empty() ||
            (object.previousWorldMatrixValid && object.worldMatrix != object.previousWorldMatrix) ||
            !object.meshContentRevision || object.meshContentRevision != registry.GetContentRevision(object.mesh))
            return false;
        const auto* mesh = registry.ResolveMesh(object.mesh);
        if (!mesh || !ShadowCasterVisibility::HasBounds(mesh->uploadedPositionBounds) ||
            object.mesh == object.fallbackMesh)
            return false;
        key.Add(object.entityId, object.objectRevision, object.mesh, object.meshContentRevision,
                object.flags, object.layerMask, object.visible, object.castsShadow,
                object.worldMatrix, object.meshBatches.size());
        for (const auto& batch : object.meshBatches)
        {
            if (source >= stream.size())
                return false;
            const auto& prepared = stream[source];
            const auto& packet = prepared.packet;
            const auto& pipeline = packet.pipelineKey;
            const auto material = packet.materialKey.material;
            const auto* data = registry.ResolveMaterial(material);
            if (batch.mesh != object.mesh || batch.objectId != object.entityId ||
                packet.objectId != object.entityId || packet.primitiveData != index ||
                packet.geometryKey.mesh != object.mesh || packet.geometryKey.submeshIndex != batch.submeshIndex ||
                packet.submeshIndex != batch.submeshIndex || mesh->HasVegetationWindWeights(batch.submeshIndex) ||
                !pipeline.materialPolicyValid || IsSkinnedPacket(packet) ||
                !material.IsValid() || material != batch.material || material == object.fallbackMaterial ||
                HasDrawFlag(packet.flags, RenderDrawFlags::MissingMaterial) ||
                !data || !data->metadataValid || data->staticDescriptor.shadowPolicy != pipeline.shadowPolicy)
                return false;
            const bool casts = object.castsShadow && MaterialShadowPolicyCasts(pipeline.shadowPolicy);
            if (covered[source] != casts || HasDrawFlag(packet.flags, RenderDrawFlags::CastsShadow) != casts ||
                prepared.disposition != (casts ? MeshPassDisposition::Direct : MeshPassDisposition::Skip))
                return false;
            ++source;
            if (!casts)
                continue;
            if (!prepared.geometryAssetId.IsValid() ||
                prepared.geometryAssetId != registry.GetExactAssetId(object.mesh) ||
                !prepared.materialAssetId.IsValid() || prepared.materialAssetId != registry.GetExactAssetId(material) ||
                pipeline.cullMode != data->staticDescriptor.cullMode ||
                (pipeline.materialVariant != MaterialPipelineVariant::Opaque &&
                 pipeline.materialVariant != MaterialPipelineVariant::Masked))
                return false;
            if (materials.insert(material).second &&
                !AddStaticShadowMaterial(key, registry, packet, prepared.materialAssetId, *data))
                return false;
            key.Add(prepared.geometryAssetId.value, prepared.materialAssetId.value, material, packet.submeshIndex,
                    pipeline.materialVariant, pipeline.cullMode, pipeline.reverseWinding, pipeline.requiresUV1,
                    packet.arguments.indexCount, packet.arguments.firstIndex, packet.arguments.vertexOffset);
        }
    }
    if (source != stream.size())
        return false;

    // The instance stream may rotate physical upload slots. Bind the exact
    // validated source membership and group order, not the transient addresses.
    const bool grouped = std::any_of(m_plannedShadowDraws.begin(), m_plannedShadowDraws.end(),
                                       [](const auto& draw) { return draw.instanced; });
    if (grouped && (!view.instanceBatchPlans || !view.instanceBatchPlans->shadowValid ||
                    view.instanceBatchPlans->shadow.batches.size() != m_plannedShadowDraws.size() ||
                    !m_directInstanceStream.IsValid()))
        return false;
    std::vector<bool> consumed(packets.size(), false);
    key.Put(m_plannedShadowDraws.size());
    for (size_t i = 0; i < m_plannedShadowDraws.size(); ++i)
    {
        const auto& draw = m_plannedShadowDraws[i];
        const auto& packet = draw.packet.packet;
        const auto& args = packet.arguments;
        if (draw.skinned || !draw.objectBinding.descriptorSet || !draw.representedPacketCount ||
            draw.representedPacketCount != args.instanceCount || !args.indexCount ||
            !ShadowCasterVisibility::HasBounds(draw.casterBounds) ||
            !key.Physical(draw.buffers.positionBuffer) || !key.Physical(draw.buffers.indexBuffer) ||
            !key.Physical(draw.localShadowPipeline) ||
            (draw.instanced && (!draw.instanceIndexBuffer || draw.masked)) ||
            (draw.masked && !AddStaticShadowMask(key, registry, packet, draw.buffers, draw.materialBinding)))
            return false;
        key.Add(draw.instanced, draw.masked, draw.representedPacketCount, draw.casterBounds.GetMin(),
                draw.casterBounds.GetMax(), args.indexCount, args.firstIndex, args.vertexOffset);
        const auto* group = grouped ? &view.instanceBatchPlans->shadow.batches[i] : nullptr;
        if (group && (group->instanced != draw.instanced ||
                      group->members.size() != draw.representedPacketCount))
            return false;
        for (uint32 j = 0; j < draw.representedPacketCount; ++j)
        {
            const size_t member = group ? group->members[j].directPacketIndex : i;
            if (member >= packets.size() || consumed[member])
                return false;
            const auto& sourceDraw = packets[member];
            if ((!j && draw.packet.sourcePacketIndex != sourceDraw.sourcePacketIndex) ||
                (group && group->members[j].packetId != sourceDraw.packetId))
                return false;
            consumed[member] = true;
            key.Put(sourceDraw.sourcePacketIndex);
        }
    }
    if (!key.valid || std::find(consumed.begin(), consumed.end(), false) != consumed.end())
        return false;

    bool anyDraw = false;
    for (size_t i = 0; i < atlas.GetPages().size(); ++i)
    {
        const auto& page = atlas.GetPages()[i];
        if (page.pageIndex != m_localShadowPageIndices[i])
            return false;
        const ShadowCasterVisibility::SidePlanes sides(page.viewProjection);
        anyDraw |= std::any_of(m_plannedShadowDraws.begin(), m_plannedShadowDraws.end(),
            [&](const auto& draw) { return !sides.Excludes(draw.casterBounds); });
    }
    if (!anyDraw)
        return false;

    auto frozen = std::make_shared<const RenderScene>(m_renderScene->CaptureDrawObjects());
    if (&frozen->GetObjects() != &objects || registry.GetContentRevision() != preflight.revision)
        return false;
    output.digest = key.hash.FinalizeDigest();
    output.objects = std::move(frozen);
    return true;
}

ShadowPass::ShadowPass()
{
    m_cascades.resize(4);  // Default 4 cascades
}

ShadowPass::~ShadowPass() = default;

void ShadowPass::SetResourceRegistry(const RenderResourceRegistry* registry)
{
    if (m_resourceRegistry != registry)
        m_casterPreflight.reset();
    m_resourceRegistry = registry;
}

void ShadowPass::SetEnabled(bool enabled)
{
    if (m_enabled && !enabled)
        m_casterPreflight.reset();
    m_enabled = enabled;
}

void ShadowPass::SetResources(PipelineCache* pipelineCache,
                              MaterialSystem* materialSystem)
{
    m_pipelineCache = pipelineCache;
    m_materialSystem = materialSystem;
}

void ShadowPass::InitializeGraphRecorder(
    const RenderScene* scene,
    std::shared_ptr<RasterInstanceStreamCache> directInstanceStreamCache,
    std::shared_ptr<const RenderDeformationFrameResources> deformationResources,
    const RenderPassRecordIdentity& recordIdentity)
{
    m_renderScene = scene;
    m_directInstanceStreamCache = std::move(directInstanceStreamCache);
    m_deformationResources = std::move(deformationResources);
    m_recordIdentity = recordIdentity;
}

void ShadowPass::SetConfig(const ShadowPassConfig& config)
{
    m_config = config;
    m_cascades.resize(std::max(1u, config.numCascades));
}

void ShadowPass::Setup(RenderGraphBuilder&, const ViewData&)
{
    // ShadowPass accepts only the typed recording contract.  This retained
    // IRenderPass override makes a legacy base-class adapter a fail-closed
    // no-op instead of exposing a standalone recording path.
}

void ShadowPass::Execute(RHICommandContext&, const ViewData&)
{
    // See Setup(RenderGraphBuilder&, const ViewData&).
}

void ShadowPass::AddToGraph(
    RenderGraph& graph,
    const RenderPassRecordContext& context)
{
    struct GraphPassData
    {
        RenderPassExecutionData execution{};
        std::shared_ptr<RasterInstanceStreamCache> directInstanceStreamCache;
        std::unique_ptr<ShadowPass> recorder;
        std::shared_ptr<const LocalShadowAtlasPlan> localShadowAtlasPlan;
        std::shared_ptr<LocalShadowPass> localShadowPass;
        std::vector<RenderResourceHandle> maskedCasterMaterials;
        std::mutex recordingMutex;
        bool contextValid = false;
    };

    const bool sourcePlanValid = context.executionPlan != nullptr &&
        context.executionPlan->frameSequence == context.identity.frameSequence &&
        context.executionPlan->viewOrdinal == context.identity.viewOrdinal;
    const bool suppliedResultsValid = context.results != nullptr &&
        context.results->identity == context.identity &&
        (context.results->executionReport.frameSequence == 0 ||
         context.results->executionReport.frameSequence ==
             context.identity.frameSequence);
    const bool suppliedSnapshotValid = suppliedResultsValid &&
        context.frameSnapshot != nullptr &&
        context.frameSnapshot->identity == context.identity &&
        context.frameSnapshot->executionPlan.frameSequence ==
            context.identity.frameSequence &&
        context.frameSnapshot->executionPlan.viewOrdinal ==
            context.identity.viewOrdinal &&
        context.frameSnapshot->view.renderFrameExecutionPlan ==
            &context.frameSnapshot->executionPlan &&
        context.frameSnapshot->view.meshPassPreparation ==
            &context.frameSnapshot->GetMeshPassPreparation() &&
        context.frameSnapshot->view.renderVisibility ==
            &context.frameSnapshot->visibility &&
        context.frameSnapshot->view.renderFrameExecutionReport ==
            &context.results->executionReport;
    const bool sourceContextValid = !context.legacyAdapter &&
        context.MatchesTargetGraph(graph) && context.IsFrameIdentityValid() &&
        sourcePlanValid && suppliedResultsValid && suppliedSnapshotValid &&
        context.view.renderFrameExecutionPlan == context.executionPlan &&
        context.view.meshPassPreparation == context.meshPassPreparation &&
        context.view.renderVisibility == context.visibility &&
        context.view.renderFrameExecutionReport == context.executionReport;

    RenderPassExecutionData execution;
    if (sourceContextValid)
    {
        execution = MakeRenderPassExecutionData(context);
    }
    else
    {
        execution.view = context.view;
        execution.identity = context.identity;
    }
    const RenderFrameExecutionPlan* executionPlan =
        execution.GetExecutionPlan();
    const bool hasPlan = executionPlan != nullptr;
    const bool contextValid = sourceContextValid && hasPlan &&
        execution.MatchesTargetGraph(graph) &&
        execution.IsFrameIdentityValid() &&
        execution.frameSnapshot != nullptr && execution.results != nullptr;
    const bool resultOwnershipValid = sourceContextValid &&
        execution.identity.Matches(graph) && execution.results != nullptr &&
        execution.results->identity == execution.identity &&
        execution.frameSnapshot != nullptr &&
        execution.frameSnapshot->identity == execution.identity;

    const ShadowPassConfig config = m_config;
    const PrimaryDirectionalLightRecordInput primaryLight = execution.frameSnapshot
        ? execution.frameSnapshot->primaryDirectionalLight
        : PrimaryDirectionalLightRecordInput{};
    const bool requestedEnabled = m_enabled;
    PipelineCache* const pipelineCache = m_pipelineCache;
    MaterialSystem* const materialSystem = m_materialSystem;
    const RenderResourceRegistry* const resourceRegistry = m_resourceRegistry;
    const RenderScene* const renderScene = execution.frameSnapshot
        ? &execution.frameSnapshot->scene : nullptr;
    const std::shared_ptr<RasterInstanceStreamCache> directInstanceStreamCache =
        m_directInstanceStreamCache;
    const std::shared_ptr<RenderPassRecordResults> results =
        resultOwnershipValid ? execution.results : nullptr;
    const bool localShadowRequested = contextValid &&
        execution.localShadowAtlasPlan != nullptr &&
        execution.localShadowPass != nullptr &&
        execution.lightingPlan != nullptr;
    const bool localShadowWorkRequested = localShadowRequested &&
        !execution.localShadowAtlasPlan->GetPages().empty();

    const bool recordDirectional = primaryLight.IsShadowEligible() &&
        !IsDirectionalShadowRangeEmpty(execution.view.nearPlane, config.maxDistance);
    if (results != nullptr && !recordDirectional &&
        !localShadowWorkRequested)
    {
        m_casterPreflight.reset();
        // There is no shadow workload to schedule. Publish the current-frame
        // disabled output directly instead of registering an empty graph node;
        // a culled node must never be confused with a completed feature.
        if (results != nullptr)
        {
            results->directionalShadowOutput = {};
            results->directionalShadowOutput.identity = results->identity;
            results->directionalShadowOutput.lightingPlanIdentity =
                execution.lightingPlan != nullptr
                    ? execution.lightingPlan->GetIdentityHash()
                    : 0;
            results->localShadowOutput = {};
            results->localShadowOutput.identity = results->identity;
            results->localShadowOutput.frameIdentity = context.featureFrameIdentity;
            results->localShadowOutput.viewIdentity = context.featureViewIdentity;
            results->localShadowOutput.lightingPlanIdentity =
                execution.lightingPlan != nullptr
                    ? execution.lightingPlan->GetIdentityHash()
                    : 0;
            results->shadowStats = {};
        }
        return;
    }

    const std::shared_ptr<GraphPassData> sharedState =
        std::make_shared<GraphPassData>();
    graph.AddPass<std::shared_ptr<GraphPassData>>(
        recordDirectional ? GetName() : "LocalShadowCasterPreflight",
        GetPassType(),
        [sharedState,
         execution,
         contextValid,
         config,
         primaryLight,
         recordDirectional,
         requestedEnabled,
         pipelineCache,
         materialSystem,
         resourceRegistry,
         renderScene,
         directInstanceStreamCache,
         &casterPreflight = m_casterPreflight,
         results](RenderGraphBuilder& builder,
                  std::shared_ptr<GraphPassData>& data)
        {
            data = sharedState;
            if (data == nullptr)
            {
                return;
            }
            data->execution = execution;
            data->directInstanceStreamCache = directInstanceStreamCache;
            data->localShadowAtlasPlan = execution.localShadowAtlasPlan;
            data->localShadowPass = execution.localShadowPass;
            data->contextValid = contextValid;
            if (!data->contextValid || !results)
            {
                return;
            }
            results->directionalShadowOutput = {};
            results->directionalShadowOutput.identity = results->identity;
            results->directionalShadowOutput.lightingPlanIdentity =
                data->execution.lightingPlan
                    ? data->execution.lightingPlan->GetIdentityHash()
                    : 0;
            results->localShadowOutput = {};
            results->localShadowOutput.identity = results->identity;
            results->localShadowOutput.frameIdentity =
                data->execution.localShadowAtlasPlan != nullptr
                    ? data->execution.localShadowAtlasPlan->GetFrameIdentity()
                    : (data->execution.lightingPlan != nullptr
                           ? data->execution.lightingPlan->GetFrameIdentity()
                           : RenderFrameIdentity{});
            results->localShadowOutput.viewIdentity =
                data->execution.localShadowAtlasPlan != nullptr
                    ? data->execution.localShadowAtlasPlan->GetViewIdentity()
                    : (data->execution.lightingPlan != nullptr
                           ? data->execution.lightingPlan->GetViewIdentity()
                           : RenderViewIdentity{});
            results->localShadowOutput.lightingPlanIdentity =
                data->execution.lightingPlan != nullptr
                    ? data->execution.lightingPlan->GetIdentityHash()
                    : 0;
            results->shadowStats = {};

            data->recorder = std::make_unique<ShadowPass>();
            data->recorder->SetResources(pipelineCache, materialSystem);
            data->recorder->SetResourceRegistry(resourceRegistry);
            data->recorder->InitializeGraphRecorder(
                renderScene, data->directInstanceStreamCache,
                data->execution.deformationResources, data->execution.identity);
            data->recorder->SetConfig(config);
            data->recorder->SetEnabled(requestedEnabled);
            // Setup runs synchronously. The registered pass owns the cache
            // between calls, while each graph gets independent planned draws.
            data->recorder->m_casterPreflight = std::move(casterPreflight);
            data->recorder->Setup(
                builder,
                data->execution.view,
                primaryLight,
                data->localShadowAtlasPlan.get(),
                data->execution.frameSnapshot.get());
            casterPreflight = std::move(data->recorder->m_casterPreflight);

            // The light frustum includes casters outside the camera. Both
            // shadow paths bind the planned packet's material, so first use
            // must follow that same set, including off-screen alpha masks.
            auto& materials = data->maskedCasterMaterials;
            for (const PlannedShadowDraw& draw : data->recorder->m_plannedShadowDraws)
            {
                const auto material = draw.packet.packet.materialKey.material;
                if (!draw.masked ||
                    std::find(materials.begin(), materials.end(), material) != materials.end())
                {
                    continue;
                }
                materials.push_back(material);
                if (recordDirectional &&
                    !DeclareMaterialTextureGraphReads(builder, resourceRegistry, material, *results))
                {
                    data->contextValid = false;
                    return;
                }
            }
            results->shadowStats = data->recorder->GetStats();
            results->directionalShadowOutput =
                MakeDirectionalShadowRecordOutput(
                    data->execution.identity,
                    data->execution.lightingPlan
                        ? data->execution.lightingPlan->GetIdentityHash()
                        : 0,
                    *data->recorder);
        },
        [results, primaryLight, recordDirectional](const std::shared_ptr<GraphPassData>& data,
                                RenderGraphPassContext& context)
        {
            if (data == nullptr || !data->contextValid || !data->recorder ||
                !results)
            {
                context.MarkExecutionFailed(
                    "ShadowPass graph recording prerequisites are unavailable");
                return;
            }
            if (!recordDirectional)
            {
                return;
            }
            std::lock_guard<std::mutex> lock(data->recordingMutex);
            data->recorder->Execute(
                context, data->execution.view, primaryLight);
            results->shadowStats = data->recorder->GetStats();
            if (results->shadowStats.shadowCasterCount != 0 &&
                results->shadowStats.drawCount == 0)
            {
                context.MarkExecutionFailed(
                    "ShadowPass had shadow casters but recorded no shadow draw");
            }
        });

    if (!localShadowWorkRequested || results == nullptr)
    {
        return;
    }

    if (!sharedState->contextValid || sharedState->recorder == nullptr ||
        !sharedState->recorder->HasPreparedLocalShadowCasterState())
    {
        results->localShadowOutput = {};
        results->localShadowOutput.identity = execution.identity;
        results->localShadowOutput.frameIdentity =
            execution.localShadowAtlasPlan->GetFrameIdentity();
        results->localShadowOutput.viewIdentity =
            execution.localShadowAtlasPlan->GetViewIdentity();
        results->localShadowOutput.lightingPlanIdentity =
            execution.lightingPlan->GetIdentityHash();
        return;
    }

    LocalShadowPassRequest localRequest;
    localRequest.atlasPlan = execution.localShadowAtlasPlan;
    localRequest.expectedAtlasPlanIdentity =
        execution.localShadowAtlasPlan->GetIdentityHash();
    localRequest.expectedAtlasGeneration =
        execution.localShadowAtlasPlan->GetAtlasGeneration();
    localRequest.declareCasterReads =
        [materials = std::move(sharedState->maskedCasterMaterials), resourceRegistry, results](
            RenderGraphBuilder& builder, const LocalShadowAtlasPage&)
    {
        return std::all_of(materials.begin(), materials.end(),
            [&](RenderResourceHandle material)
            {
                return DeclareMaterialTextureGraphReads(
                    builder, resourceRegistry, material, *results);
            });
    };
    localRequest.recordCasters = [sharedState](
        RHICommandContext& commands,
        const LocalShadowAtlasPage& page,
        uint32& outDrawCount,
        std::string& outDiagnostic)
    {
        if (sharedState == nullptr || sharedState->recorder == nullptr)
        {
            outDrawCount = 0;
            outDiagnostic =
                "Local shadow caster recorder lifetime ended before page execution";
            return false;
        }
        std::lock_guard<std::mutex> lock(sharedState->recordingMutex);
        return sharedState->recorder->RecordLocalShadowPage(
            commands, page, outDrawCount, outDiagnostic);
    };
    if (m_staticLocalShadowCache && m_casterPreflight)
    {
        StaticLocalShadowKey key;
        bool admitted = false;
        try
        {
            admitted = sharedState->recorder->BuildStaticLocalShadowKey(
                execution, *m_casterPreflight, key);
        }
        catch (const std::bad_alloc&)
        {
            // No graph import has occurred. The ordinary atlas remains valid.
        }
        if (admitted)
            localRequest.retainedAtlas = m_staticLocalShadowCache->Acquire(
                graph, *execution.localShadowAtlasPlan, execution.identity.frameSequence,
                m_staticLocalShadowFrameSlot, key);
    }
    const LocalShadowPassOutput localOutput =
        execution.localShadowPass->AddToGraph(graph, localRequest);
    results->localShadowOutput = MakeLocalShadowRecordOutput(
        execution.identity,
        execution.lightingPlan,
        execution.localShadowAtlasPlan,
        localOutput);
}

bool ShadowPass::IsSupported() const
{
    if (!m_pipelineCache)
    {
        m_unsupportedReason = "PipelineCache is not available";
        return false;
    }

    if (!m_pipelineCache->IsInitialized())
    {
        m_unsupportedReason = "PipelineCache is not initialized";
        return false;
    }

    const ShadowDepthBiasState biasState = MakeShadowDepthBiasState(m_config);
    if (!m_pipelineCache->GetShadowDepthPipeline(
            biasState, DefaultLitDirectVertexInputMode::Rigid) ||
        !m_pipelineCache->GetShadowDepthPipeline(
            biasState, DefaultLitDirectVertexInputMode::Skinned))
    {
        m_unsupportedReason = "Shadow depth pipeline is not available";
        return false;
    }

    if (m_resourceRegistry == nullptr)
    {
        m_unsupportedReason = "RenderResourceRegistry is not available";
        return false;
    }

    if (m_config.numCascades == 0)
    {
        m_unsupportedReason = "ShadowPass requires at least one cascade";
        return false;
    }

    if (m_config.numCascades > RVX_MAX_DIRECTIONAL_SHADOW_CASCADES)
    {
        m_unsupportedReason = "ShadowPass exceeds the supported directional cascade count";
        return false;
    }

    if (m_config.shadowMapSize == 0)
    {
        m_unsupportedReason = "ShadowPass requires a non-zero shadow map size";
        return false;
    }

    if (!std::isfinite(m_config.maxDistance) ||
        m_config.maxDistance <= RVX_SHADOW_EPSILON)
    {
        m_unsupportedReason =
            "ShadowPass requires a finite positive maximum shadow distance";
        return false;
    }

    m_unsupportedReason.clear();
    return true;
}

void ShadowPass::CalculateCascades(
    const ViewData& view,
    const PrimaryDirectionalLightRecordInput& primaryLight)
{
    if (m_cascades.empty())
        return;

    const float nearClip = std::max(0.001f, view.nearPlane);
    const float cameraFarClip = std::max(nearClip + 1.0f, view.farPlane);
    const float effectiveFarClip = std::min(cameraFarClip, m_config.maxDistance);
    const float effectiveRange = effectiveFarClip - nearClip;
    const float cameraClipRange = cameraFarClip - nearClip;
    const float ratio = effectiveFarClip / nearClip;
    const float lambda = clamp(m_config.cascadeSplitLambda, 0.0f, 1.0f);
    const Vec3 lightDir = NormalizeOr(primaryLight.direction, Vec3(0.0f, -1.0f, 0.0f));
    const Vec3 worldUp(0.0f, 1.0f, 0.0f);
    const Vec3 lightUp = std::abs(dot(lightDir, worldUp)) > 0.95f ? Vec3(1.0f, 0.0f, 0.0f) : worldUp;
    const Vec3 lightRight = NormalizeOr(cross(lightDir, lightUp), Vec3(1.0f, 0.0f, 0.0f));
    const Vec3 lightOrthoUp = NormalizeOr(cross(lightRight, lightDir), lightUp);

    float previousSplitDistance = nearClip;
    for (uint32_t i = 0; i < m_cascades.size(); ++i)
    {
        const float p = static_cast<float>(i + 1) / static_cast<float>(m_cascades.size());
        const float logSplit = nearClip * std::pow(ratio, p);
        const float uniformSplit = nearClip + effectiveRange * p;
        const float splitDistance = lambda * logSplit + (1.0f - lambda) * uniformSplit;
        // OpaquePass reconstructs cascade distances against the complete
        // camera clip range, even when CSM coverage is intentionally capped.
        m_cascades[i].splitDepth =
            (splitDistance - nearClip) / cameraClipRange;

        const FrustumSlice slice = BuildFrustumSlice(view, previousSplitDistance, splitDistance);
        previousSplitDistance = splitDistance;

        Vec3 minLight(std::numeric_limits<float>::max());
        Vec3 maxLight(std::numeric_limits<float>::lowest());
        for (const Vec3& corner : slice.corners)
        {
            const Vec3 lightSpaceCorner(dot(lightRight, corner),
                                        dot(lightOrthoUp, corner),
                                        dot(-lightDir, corner));
            minLight = min(minLight, Vec3(lightSpaceCorner));
            maxLight = max(maxLight, Vec3(lightSpaceCorner));
        }

        const float padding = std::max(1.0f, slice.radius * 0.1f);
        const float fittedWidth = maxLight.x - minLight.x;
        const float fittedHeight = maxLight.y - minLight.y;
        const float stableExtent = std::max(1.0f, std::max(fittedWidth, fittedHeight) + padding * 2.0f);
        const float texelWorldSize = stableExtent / static_cast<float>(std::max(1u, m_config.shadowMapSize));
        Vec2 lightSpaceCenter((minLight.x + maxLight.x) * 0.5f,
                              (minLight.y + maxLight.y) * 0.5f);

        if (m_config.stabilizeCascades)
        {
            lightSpaceCenter.x = RoundToTexel(lightSpaceCenter.x, texelWorldSize);
            lightSpaceCenter.y = RoundToTexel(lightSpaceCenter.y, texelWorldSize);
        }

        const float halfExtent = stableExtent * 0.5f;
        const float lightEyeZ = maxLight.z + padding * 2.0f;
        const float localMinZ = minLight.z - lightEyeZ;
        const float localMaxZ = maxLight.z - lightEyeZ;
        const float zNear = std::max(0.001f, -localMaxZ - padding);
        const float zFar = std::max(zNear + 1.0f, -localMinZ + padding);
        const Vec3 lightPosition = lightRight * lightSpaceCenter.x +
                                   lightOrthoUp * lightSpaceCenter.y -
                                   lightDir * lightEyeZ;
        const Mat4 lightView = lookAt(lightPosition, lightPosition + lightDir, lightOrthoUp);
        const Mat4 lightProjection = ortho(-halfExtent,
                                           halfExtent,
                                           -halfExtent,
                                           halfExtent,
                                           zNear,
                                           zFar);
        m_cascades[i].viewProjection = lightProjection * lightView;
        m_cascades[i].lightSpaceCenter = lightSpaceCenter;
        m_cascades[i].stableExtent = stableExtent;
        m_cascades[i].texelWorldSize = texelWorldSize;
    }
}

void ShadowPass::Setup(
    RenderGraphBuilder& builder,
    const ViewData& view,
    const PrimaryDirectionalLightRecordInput& primaryLight,
    const LocalShadowAtlasPlan* localShadowAtlasPlan,
    const RenderPassFrameSnapshot* snapshot)
{
    m_stats = {};
    m_shadowMapTextureHandle = {};
    m_cascadeTextureHandles.clear();
    m_cascadeViewHandles.clear();
    m_plannedShadowDraws.clear();
    m_cascadeFrameBindings.reset();
    m_localShadowFrameBindings.reset();
    m_localShadowPageIndices.clear();
    m_localShadowAtlasPlanIdentity = 0;
    m_localShadowAtlasGeneration = 0;
    m_directInstanceHandle = {};
    m_directInstanceIndexHandle = {};
    m_currentPaletteReadHandle = {};
    m_previousPaletteReadHandle = {};
    m_directInstanceStream.instanceUploadBytes = 0;
    m_directInstanceStream.indexUploadBytes = 0;
    m_directInstanceStream.instancePatchedRowCount = 0;
    m_directInstanceStream.indexPatchedRowCount = 0;
    m_directInstanceStream.activeInstanceCount = 0;
    m_directInstanceStream.activeInstanceCapacity = 0;
    m_directInstanceStream.instanceFullMaterialization = false;
    m_directInstanceStream.indexFullMaterialization = false;
    m_directInstancingPreflightFailed = false;
    m_shadowDrawPreflightValid = false;
    m_localShadowPipelinePreflightValid = false;
    m_cascades.resize(std::max(1u, m_config.numCascades));

    const bool directionalShadowRequested = primaryLight.IsShadowEligible() &&
        !IsDirectionalShadowRangeEmpty(view.nearPlane, m_config.maxDistance);
    const bool localShadowRequested = localShadowAtlasPlan != nullptr &&
        localShadowAtlasPlan->IsValid() &&
        !localShadowAtlasPlan->GetPages().empty();
    if ((!directionalShadowRequested && !localShadowRequested) || !IsEnabled())
    {
        return;
    }

    if (!PrepareSharedCasterState(
            builder, view, localShadowRequested, snapshot))
    {
        RVX_RENDER_ERROR(
            "ShadowPass: shared caster preflight failed; no local or directional shadow attachment will be recorded");
        return;
    }

    if (directionalShadowRequested)
    {
        const float nearClip = std::max(0.001f, view.nearPlane);
        if (!std::isfinite(m_config.maxDistance) ||
            m_config.maxDistance <= nearClip)
        {
            RVX_RENDER_ERROR(
                "ShadowPass: maximum shadow distance must be finite and greater than the near clip plane");
            return;
        }

    CalculateCascades(view, primaryLight);
    m_stats.configuredCascadeCount = static_cast<uint32_t>(m_cascades.size());

    if (!BuildCascadeFrameBindings(builder, view, primaryLight))
    {
        RVX_RENDER_ERROR(
            "ShadowPass: immutable directional cascade constants or frame bindings failed preflight");
        return;
    }

    const RHIFormat depthFormat = m_pipelineCache ? m_pipelineCache->GetConfig().depthStencilFormat
                                                  : PipelineCache::GetDefaultDepthStencilFormat();
    RHITextureDesc shadowDesc = RHITextureDesc::DepthStencil(m_config.shadowMapSize,
                                                             m_config.shadowMapSize,
                                                             depthFormat);
    shadowDesc.arraySize = std::max(RVX_MIN_DIRECTIONAL_SHADOW_ARRAY_LAYERS,
                                    static_cast<uint32>(m_cascades.size()));
    shadowDesc.debugName = "DirectionalShadowCascadeArray";
    shadowDesc.SetOptimizedClearDepthStencil({RVX_DIRECTIONAL_SHADOW_CLEAR_DEPTH, 0});

    m_shadowMapTextureHandle = builder.CreateTexture(shadowDesc, RenderWorkClass::Shadow);
    builder.SetExportState(
        m_shadowMapTextureHandle, RHIResourceState::ShaderResource);

    for (uint32_t i = 0; i < static_cast<uint32_t>(m_cascades.size()); ++i)
    {
        RGTextureHandle shadowLayer = m_shadowMapTextureHandle;
        shadowLayer.hasSubresourceRange = true;
        shadowLayer.subresourceRange = RHISubresourceRange{0, 1, i, 1, RHITextureAspect::Depth};
        m_cascadeTextureHandles.push_back(shadowLayer);

        RHITextureViewDesc viewDesc;
        viewDesc.format = depthFormat;
        viewDesc.dimension = shadowDesc.dimension;
        viewDesc.subresourceRange = shadowLayer.subresourceRange;
        viewDesc.type = RHITextureViewType::DepthStencil;
        viewDesc.debugName = "ShadowCascadeLayerDSV";
        RGTextureViewHandle cascadeView =
            builder.CreateTextureView(m_shadowMapTextureHandle, viewDesc);
        cascadeView = builder.Write(
            cascadeView,
            MakeRGAccessDesc(
                RHIResourceState::DepthWrite,
                RHIShaderStage::None,
                RHIDiscardIntent::Discard));
        m_cascadeViewHandles.push_back(cascadeView);
    }

    m_stats.declaredCascadeResourceCount = static_cast<uint32_t>(m_cascadeTextureHandles.size());

        if (!m_shadowDrawPreflightValid)
        {
            m_shadowMapTextureHandle = {};
            m_cascadeTextureHandles.clear();
            m_cascadeViewHandles.clear();
            m_stats.declaredCascadeResourceCount = 0;
        }
    }

    if (localShadowRequested &&
        (!m_localShadowPipelinePreflightValid ||
         !BuildLocalShadowFrameBindings(
             builder, view, *localShadowAtlasPlan)))
    {
        RVX_RENDER_ERROR(
            "ShadowPass: forward-Z caster pipelines or immutable local-shadow page bindings failed preflight");
        m_localShadowFrameBindings.reset();
        m_localShadowPageIndices.clear();
        m_localShadowAtlasPlanIdentity = 0;
        m_localShadowAtlasGeneration = 0;
    }
}

bool ShadowPass::PrepareSharedCasterState(
    RenderGraphBuilder& builder,
    const ViewData& view,
    bool localShadowPipelinesRequired,
    const RenderPassFrameSnapshot* snapshot)
{
    const bool sceneHasSkinning = m_renderScene != nullptr &&
        std::any_of(m_renderScene->GetObjects().begin(),
                    m_renderScene->GetObjects().end(),
                    [](const RenderObject& object)
                    {
                        return object.HasSkinningData();
                    });
    if (sceneHasSkinning)
    {
        const RenderDeformationFrameIdentity deformationIdentity =
            MakeRenderDeformationFrameIdentity(m_recordIdentity);
        if (m_deformationResources == nullptr ||
            !m_deformationResources->MatchesIdentity(deformationIdentity) ||
            !m_deformationResources->MatchesGraphProvenance(*m_recordIdentity.graph) ||
            m_deformationResources->GetMatrixCount() == 0 ||
            builder.GetBufferDesc(
                m_deformationResources->GetCurrentPaletteHandle()) == nullptr ||
            builder.GetBufferDesc(
                m_deformationResources->GetPreviousPaletteHandle()) == nullptr)
        {
            return false;
        }
        m_currentPaletteReadHandle = builder.Read(
            m_deformationResources->GetCurrentPaletteHandle(),
            RHIResourceState::ShaderResource,
            RHIShaderStage::Vertex);
        m_previousPaletteReadHandle = builder.Read(
            m_deformationResources->GetPreviousPaletteHandle(),
            RHIResourceState::ShaderResource,
            RHIShaderStage::Vertex);
        if (!m_currentPaletteReadHandle.IsValid() ||
            !m_previousPaletteReadHandle.IsValid())
        {
            return false;
        }
    }

    // Both consumers use this recording's exact shadow stream. Camera
    // visibility must not remove off-screen casters from either path.
    std::optional<ScopedRenderSetupMeasurement> measurement;
    measurement.emplace("Shadow.Direct.PacketPreflight");
    const auto* cached = snapshot ? snapshot->GetFrozenShadowBatch(view) : nullptr;
    const DirectDrawPacketBatchBuildResult fallback =
        !cached && view.renderFrameExecutionPlan && view.meshPassPreparation
            ? BuildDirectDrawPacketBatch(*view.renderFrameExecutionPlan,
                                         RenderPassKind::Shadow,
                                         view.meshPassPreparation->shadow,
                                         nullptr)
            : DirectDrawPacketBatchBuildResult{};

    const auto& direct = cached ? *cached : fallback;
    measurement.emplace("Shadow.Direct.InstanceStream");
    if (!PrepareDirectInstanceStream(builder, view, direct))
    {
        m_directInstancingPreflightFailed = true;
    }

    // This is the sole caster preflight for both directional and local pages.
    // All pipelines, object constants, material descriptors, and mesh bindings
    // are fixed before either graph pass can execute.
    measurement.emplace("Shadow.Direct.CasterBindings");
    m_shadowDrawPreflightValid = BuildPlannedShadowDraws(
        builder, view, direct, localShadowPipelinesRequired);
    return m_shadowDrawPreflightValid;
}

bool ShadowPass::BuildCascadeFrameBindings(
    RenderGraphBuilder& builder,
    const ViewData& view,
    const PrimaryDirectionalLightRecordInput& primaryLight)
{
    if (!m_pipelineCache || m_cascades.empty())
    {
        return false;
    }

    std::vector<ViewData> cascadeViews;
    cascadeViews.reserve(m_cascades.size());
    for (const ShadowCascade& cascade : m_cascades)
    {
        ViewData shadowView = view;
        // Cascaded shadow maps are light-space depth views. They must never
        // inherit the main camera's temporal offset, otherwise the shadow map
        // would shimmer independently from its canonical split/culling plan.
        shadowView.viewMatrix = Mat4Identity();
        shadowView.projectionMatrix = cascade.viewProjection;
        shadowView.viewProjectionMatrix = cascade.viewProjection;
        shadowView.jitteredProjectionMatrix = cascade.viewProjection;
        shadowView.jitteredViewProjectionMatrix = cascade.viewProjection;
        shadowView.inverseViewMatrix = Mat4Identity();
        shadowView.inverseProjectionMatrix = inverse(cascade.viewProjection);
        shadowView.inverseJitteredViewProjectionMatrix =
            shadowView.inverseProjectionMatrix;
        shadowView.previousViewProjectionMatrix = cascade.viewProjection;
        shadowView.previousJitteredViewProjectionMatrix =
            cascade.viewProjection;
        shadowView.previousViewProjectionValid = 0;
        shadowView.currentTemporalJitter = {};
        shadowView.previousTemporalJitter = {};
        shadowView.resetTemporalHistory = true;
        shadowView.cameraForward = NormalizeOr(
            primaryLight.direction, Vec3(0.0f, -1.0f, 0.0f));
        cascadeViews.push_back(std::move(shadowView));
    }

    auto bindings =
        std::make_unique<DirectionalShadowCascadeBindingSnapshot>();
    if (!m_pipelineCache->CreateDirectionalShadowCascadeBindingSnapshot(
            cascadeViews, *bindings) ||
        !bindings->IsValid() ||
        bindings->frameDescriptorSets.size() != m_cascades.size())
    {
        return false;
    }

    for (const Ref<RefCounted>& resource : bindings->retainedResources)
    {
        if (!builder.RetainSubmissionResource(resource))
        {
            return false;
        }
    }

    m_cascadeFrameBindings = std::move(bindings);
    return true;
}

bool ShadowPass::BuildLocalShadowFrameBindings(
    RenderGraphBuilder& builder,
    const ViewData& view,
    const LocalShadowAtlasPlan& localShadowAtlasPlan)
{
    if (m_pipelineCache == nullptr || !localShadowAtlasPlan.IsValid() ||
        localShadowAtlasPlan.GetPages().empty())
    {
        return false;
    }

    const LocalShadowAtlasTextureContract& textureContract =
        localShadowAtlasPlan.GetTextureContract();
    if (!textureContract.IsValid() || textureContract.pageResolution == 0 ||
        textureContract.pageCapacity == 0)
    {
        return false;
    }

    std::vector<ViewData> pageViews;
    pageViews.reserve(localShadowAtlasPlan.GetPages().size());
    std::vector<uint32> pageIndices;
    pageIndices.reserve(localShadowAtlasPlan.GetPages().size());
    for (const LocalShadowAtlasPage& page : localShadowAtlasPlan.GetPages())
    {
        if (page.pageIndex >= textureContract.pageCapacity ||
            std::find(pageIndices.begin(), pageIndices.end(), page.pageIndex) !=
                pageIndices.end())
        {
            return false;
        }

        // Use the same immutable set-0 convention as CSM: every page owns a
        // complete ViewData constant page with temporal state disabled.  The
        // local projection is already canonical right-handed Y-up, forward-Z.
        ViewData shadowView = view;
        shadowView.viewMatrix = Mat4Identity();
        shadowView.projectionMatrix = page.viewProjection;
        shadowView.viewProjectionMatrix = page.viewProjection;
        shadowView.jitteredProjectionMatrix = page.viewProjection;
        shadowView.jitteredViewProjectionMatrix = page.viewProjection;
        shadowView.inverseViewMatrix = Mat4Identity();
        shadowView.inverseProjectionMatrix = inverse(page.viewProjection);
        shadowView.inverseJitteredViewProjectionMatrix =
            shadowView.inverseProjectionMatrix;
        shadowView.previousViewProjectionMatrix = page.viewProjection;
        shadowView.previousJitteredViewProjectionMatrix = page.viewProjection;
        shadowView.previousViewProjectionValid = 0;
        shadowView.currentTemporalJitter = {};
        shadowView.previousTemporalJitter = {};
        shadowView.resetTemporalHistory = true;
        shadowView.cameraPosition = page.lightPosition;
        shadowView.cameraForward = NormalizeOr(
            page.forward, Vec3(0.0f, 0.0f, -1.0f));
        shadowView.viewportWidth = textureContract.pageResolution;
        shadowView.viewportHeight = textureContract.pageResolution;
        pageViews.push_back(std::move(shadowView));
        pageIndices.push_back(page.pageIndex);
    }

    auto bindings =
        std::make_unique<DirectionalShadowCascadeBindingSnapshot>();
    if (!m_pipelineCache->CreateDirectionalShadowCascadeBindingSnapshot(
            pageViews, *bindings) ||
        !bindings->IsValid() ||
        bindings->frameDescriptorSets.size() != pageViews.size())
    {
        return false;
    }
    for (const Ref<RefCounted>& resource : bindings->retainedResources)
    {
        if (!builder.RetainSubmissionResource(resource))
        {
            return false;
        }
    }

    m_localShadowFrameBindings = std::move(bindings);
    m_localShadowPageIndices = std::move(pageIndices);
    m_localShadowAtlasPlanIdentity = localShadowAtlasPlan.GetIdentityHash();
    m_localShadowAtlasGeneration = localShadowAtlasPlan.GetAtlasGeneration();
    return true;
}

bool ShadowPass::ValidateCasters(const ViewData& view, const DirectDrawPacketBatch& batch,
                                 std::vector<ValidatedCaster>& casters)
{
    if (m_casterPreflight && m_casterPreflight->Matches(*m_renderScene, *m_resourceRegistry, view, batch))
    {
        const ScopedRenderSetupMeasurement hit("Shadow.Direct.ReuseCasterPreflight");
        for (size_t i = 0; i < batch.packets.size(); ++i)
        {
            const auto& draw = batch.packets[i];
            casters.push_back({draw, m_casterPreflight->rows[i].bounds,
                draw.packet.pipelineKey.materialVariant == MaterialPipelineVariant::Masked, false});
        }
        return true;
    }
    m_casterPreflight.reset();
    if (!ValidateRetainedObjectIdentityIndex(*m_renderScene))
    {
        RVX_RENDER_ERROR(
            "ShadowPass: direct shadow packets failed retained object identity-index validation");
        return false;
    }

    for (const DirectDrawPacket& draw : batch.packets)
    {
        const RenderDrawPacket& packet = draw.packet;
        const bool masked = packet.pipelineKey.materialVariant ==
            MaterialPipelineVariant::Masked;
        if (packet.pass != RenderPassKind::Shadow ||
            packet.primitiveData == RVX_INVALID_PRIMITIVE_DATA_INDEX ||
            !packet.geometryKey.mesh.IsValid() ||
            packet.geometryKey.indexType != MeshUploadIndexType::UInt32 ||
            packet.pipelineKey.topology != MeshUploadPrimitiveTopology::Triangles ||
            packet.arguments.indexCount == 0 ||
            packet.arguments.instanceCount != 1 ||
            packet.arguments.firstInstance != 0 ||
            packet.pipelineKey.materialVariant ==
                MaterialPipelineVariant::Transparent ||
            !packet.pipelineKey.materialPolicyValid)
        {
            RVX_RENDER_ERROR("ShadowPass: direct shadow packet violates the canonical packet contract");
            return false;
        }
        const RenderObject* const object = ResolveUniqueObject(
            *m_renderScene, packet.objectId, packet.primitiveData);
        const bool expectedCastsShadow = object != nullptr &&
            packet.pipelineKey.materialPolicyValid && object->castsShadow &&
            MaterialShadowPolicyCasts(packet.pipelineKey.shadowPolicy);
        if (object == nullptr || !expectedCastsShadow ||
            object->mesh != packet.geometryKey.mesh ||
            HasDrawFlag(packet.flags, RenderDrawFlags::CastsShadow) !=
                expectedCastsShadow ||
            packet.pipelineKey.skinned != IsSkinnedPacket(packet) ||
            IsSkinnedPacket(packet) != object->HasSkinningData())
        {
            RVX_RENDER_ERROR("ShadowPass: direct shadow packet does not match its RenderObject identity");
            return false;
        }

        const RenderMeshResourceData* const mesh =
            m_resourceRegistry->ResolveMesh(object->mesh);
        const bool hasPosition = mesh != nullptr && HasMeshBufferSemantic(
            *mesh, RenderMeshBufferSemantic::Position);
        const bool hasIndex = mesh != nullptr && HasMeshBufferSemantic(
            *mesh, RenderMeshBufferSemantic::Index);
        const bool hasUV = masked && mesh != nullptr &&
            HasMeshBufferSemantic(*mesh, RenderMeshBufferSemantic::UV);
        const bool hasUV1 = masked && packet.pipelineKey.requiresUV1 && mesh != nullptr &&
            HasMeshBufferSemantic(*mesh, RenderMeshBufferSemantic::UV1);
        MeshUploadSubmesh syntheticSubmesh;
        const MeshUploadSubmesh* const submesh = mesh != nullptr
            ? ResolveMeshSubmesh(*mesh, packet.geometryKey.submeshIndex,
                                 syntheticSubmesh)
            : nullptr;
        if (!hasPosition || !hasIndex ||
            (masked && !hasUV) ||
            (masked && packet.pipelineKey.requiresUV1 && !hasUV1) ||
            submesh == nullptr)
        {
            RVX_RENDER_ERROR("ShadowPass: direct shadow packet references unavailable geometry");
            return false;
        }
        if (packet.arguments.indexCount != submesh->indexCount ||
            packet.submeshIndex != packet.geometryKey.submeshIndex ||
            packet.arguments.firstIndex != submesh->indexOffset ||
            packet.arguments.vertexOffset != submesh->baseVertex)
        {
            RVX_RENDER_ERROR("ShadowPass: direct shadow packet index arguments do not match the resolved submesh");
            return false;
        }
        if (IsSkinnedPacket(packet) &&
            (!HasMeshBufferSemantic(*mesh,
                                    RenderMeshBufferSemantic::BoneIndices) ||
             !HasMeshBufferSemantic(*mesh,
                                    RenderMeshBufferSemantic::BoneWeights)))
        {
            RVX_RENDER_ERROR("ShadowPass: direct shadow packet has incomplete skinning inputs");
            return false;
        }

        ValidatedCaster caster{draw, {}, masked, IsSkinnedPacket(packet)};
        if (!caster.skinned && object->meshContentRevision != 0 &&
            object->meshContentRevision == m_resourceRegistry->GetContentRevision(object->mesh))
        {
            // Adjacent rigid submeshes use the same whole-mesh bounds and
            // current view wind. This local shortcut never crosses objects.
            if (!casters.empty() && !casters.back().skinned &&
                casters.back().packet.packet.primitiveData == packet.primitiveData)
            {
                caster.casterBounds = casters.back().casterBounds;
            }
            else
            {
                caster.casterBounds = ShadowCasterVisibility::BuildBounds(
                    object->bounds, mesh->uploadedPositionBounds, object->worldMatrix, view);
            }
        }
        casters.push_back(caster);
    }

    // Keep mixed/deforming streams on the full path. Exposed mutable tables
    // freeze by copying and therefore cannot prove identity on a later frame.
    if (!casters.empty() && std::none_of(casters.begin(), casters.end(),
            [](const ValidatedCaster& caster) { return caster.skinned; }))
    {
        try
        {
            auto cache = std::make_unique<CasterPreflight>();
            cache->frozen = m_renderScene->CaptureDrawObjects();
            if (&cache->frozen.GetObjects() != &m_renderScene->GetObjects())
                return true;
            cache->registry = m_resourceRegistry;
            cache->revision = m_resourceRegistry->GetContentRevision();
            cache->natureFlags = view.natureAttributeFlags;
            cache->currentWind = view.currentVegetationWind;
            cache->previousWind = view.previousVegetationWind;
            cache->rows.reserve(casters.size());
            for (const auto& caster : casters)
            {
                const auto& draw = caster.packet;
                cache->rows.push_back({draw.packet, draw.layout, draw.geometryAssetId,
                    draw.materialAssetId, draw.sourcePacketIndex, draw.sourceOrdinal, caster.casterBounds});
            }
            m_casterPreflight = std::move(cache);
        }
        catch (const std::bad_alloc&)
        {
            // A cache allocation failure does not invalidate the current preflight.
        }
    }
    return true;
}

bool ShadowPass::BuildPlannedShadowDraws(
    RenderGraphBuilder& builder,
    const ViewData& view,
    const DirectDrawPacketBatchBuildResult& direct,
    bool localShadowPipelinesRequired)
{
    m_plannedShadowDraws.clear();
    m_localShadowPipelinePreflightValid = false;
    if (!m_pipelineCache || !m_renderScene || m_resourceRegistry == nullptr)
    {
        RVX_RENDER_ERROR("ShadowPass: planned draw preflight is missing renderer resources");
        return false;
    }

    if (view.renderFrameExecutionPlan == nullptr ||
        view.meshPassPreparation == nullptr)
    {
        RVX_RENDER_ERROR("ShadowPass: planned draw preflight is missing the frame plan or mesh-pass preparation");
        return false;
    }
    if (!direct.succeeded)
    {
        const MeshPassPacketStream& stream = view.meshPassPreparation->shadow;
        const RenderPassExecutionPlan* shadowPlan = nullptr;
        for (const RenderPassExecutionPlan& passPlan :
             view.renderFrameExecutionPlan->passes)
        {
            if (passPlan.pass == RenderPassKind::Shadow)
            {
                shadowPlan = &passPlan;
                break;
            }
        }
        RVX_RENDER_ERROR(
            "ShadowPass: direct shadow packet batch failed validation "
            "(stream input={}, relevant={}, candidates={}, direct={}, skipped={}, "
            "plan direct={}, gpu={}, skipped={})",
            stream.stats.inputPacketCount,
            stream.stats.relevantPacketCount,
            stream.stats.gpuCandidatePacketCount,
            stream.stats.directPacketCount,
            stream.stats.skippedPacketCount,
            shadowPlan != nullptr ? shadowPlan->partition.directPacketCount : 0u,
            shadowPlan != nullptr ? shadowPlan->partition.gpuDrivenPacketCount : 0u,
            shadowPlan != nullptr ? shadowPlan->partition.skippedPacketCount : 0u);
        return false;
    }

    std::optional<ScopedRenderSetupMeasurement> phase;
    phase.emplace("Shadow.Direct.ValidateCasters");
    std::vector<ValidatedCaster> casters;
    casters.reserve(direct.batch.packets.size());
    if (!ValidateCasters(view, direct.batch, casters))
        return false;
    phase.emplace("Shadow.Direct.PlanDraws");
    if (!TryPlanInstancedDraws(builder, view, localShadowPipelinesRequired, casters))
    {
        // No group has been committed. Preserve the original packet order
        // and individual bounds, including on late descriptor failure.
        m_plannedShadowDraws.reserve(casters.size());
        for (const auto& caster : casters)
            m_plannedShadowDraws.emplace_back(caster);
    }
    phase.emplace("Shadow.Direct.GeometryAndPipelines");
    RigidObjectBatch rigidBatch(m_plannedShadowDraws);

    // Resolve the streams and selected submesh only after the transactional instance
    // plan has either compacted the stream or retained every source packet.
    auto pipelines = MakeShadowPipelineBatch(*m_pipelineCache, m_config, builder);
    for (PlannedShadowDraw& planned : m_plannedShadowDraws)
    {
        const RenderDrawPacket& packet = planned.packet.packet;
        const RenderObject* const object = ResolveUniqueObject(
            *m_renderScene, packet.objectId, packet.primitiveData);
        const bool expectedCastsShadow = object != nullptr &&
            packet.pipelineKey.materialPolicyValid && object->castsShadow &&
            MaterialShadowPolicyCasts(packet.pipelineKey.shadowPolicy);
        SubmeshGPUInfo submesh;
        MeshGPUBuffers buffers = ResolveRenderSubmeshBuffers(
            m_resourceRegistry, packet.geometryKey.mesh, packet.geometryKey.submeshIndex, submesh);
        if (object == nullptr || !expectedCastsShadow ||
            object->mesh != packet.geometryKey.mesh ||
            HasDrawFlag(packet.flags, RenderDrawFlags::CastsShadow) !=
                expectedCastsShadow ||
            packet.pipelineKey.skinned != IsSkinnedPacket(packet) ||
            IsSkinnedPacket(packet) != object->HasSkinningData() ||
            !buffers.IsValid() || buffers.positionBuffer == nullptr ||
            buffers.indexBuffer == nullptr ||
            (planned.masked &&
             (!buffers.uvBuffer || !buffers.hasUVs ||
              (packet.pipelineKey.requiresUV1 &&
               !buffers.HasTextureCoordinateSet(1)))))
        {
            RVX_RENDER_ERROR("ShadowPass: direct shadow packet failed final geometry/object materialization");
            m_plannedShadowDraws.clear();
            return false;
        }

        if (packet.arguments.indexCount != submesh.indexCount ||
            packet.submeshIndex != packet.geometryKey.submeshIndex ||
            packet.arguments.firstIndex != submesh.indexOffset ||
            packet.arguments.vertexOffset != submesh.baseVertex ||
            (IsSkinnedPacket(packet) && !buffers.HasSkinningVertexData()))
        {
            RVX_RENDER_ERROR("ShadowPass: direct shadow packet changed after lexical geometry validation");
            m_plannedShadowDraws.clear();
            return false;
        }

        planned.submesh = submesh;
        planned.buffers = std::move(buffers);
        if (rigidBatch.Includes(planned) && !rigidBatch.Append(*object, view))
        {
            RVX_RENDER_ERROR("ShadowPass: failed to stage rigid caster constants");
            m_plannedShadowDraws.clear();
            return false;
        }
        if (planned.instanced)
        {
            if (planned.pipeline == nullptr)
            {
                RVX_RENDER_ERROR("ShadowPass: direct instanced shadow packet lost its pipeline");
                m_plannedShadowDraws.clear();
                return false;
            }
            continue;
        }

        const auto path = packet.pipelineKey.skinned
            ? ShadowVertexPath::Skinned : ShadowVertexPath::Rigid;
        planned.pipeline = pipelines.Resolve(ShadowDepthPipelineUsage::Directional, path,
            planned.masked, packet.pipelineKey.cullMode, packet.pipelineKey.reverseWinding);
        if (planned.pipeline == nullptr)
        {
            RVX_RENDER_ERROR("ShadowPass: direct shadow packet has no compatible rigid/skinned pipeline");
            m_plannedShadowDraws.clear();
            return false;
        }
        if (localShadowPipelinesRequired)
        {
            planned.localShadowPipeline = pipelines.Resolve(ShadowDepthPipelineUsage::LocalForwardZ,
                path, planned.masked, packet.pipelineKey.cullMode, packet.pipelineKey.reverseWinding);
        }
    }

    phase.emplace("Shadow.Direct.MaterialAndObjects");
    std::optional<MaterialSystem::BindingBatch> materialBindings;
    for (PlannedShadowDraw& planned : m_plannedShadowDraws)
    {
        if (planned.instanced)
        {
            continue;
        }

        const RenderDrawPacket& packet = planned.packet.packet;
        if (planned.masked)
        {
            if (m_materialSystem == nullptr)
            {
                RVX_RENDER_ERROR(
                    "ShadowPass: masked caster has no material system");
                m_plannedShadowDraws.clear();
                return false;
            }
            if (!materialBindings)
            {
                materialBindings.emplace(*m_materialSystem);
            }
            MaterialBindingOptions options;
            options.allowNormalMap = false;
            planned.materialBinding = materialBindings->Prepare(packet.materialKey.material, options);
            if (!planned.materialBinding.IsDrawable() ||
                !builder.RetainSubmissionResource(
                    Ref<RefCounted>(planned.materialBinding.constantBuffer)) ||
                !builder.RetainSubmissionResource(
                    Ref<RefCounted>(planned.materialBinding.descriptorSetRef)))
            {
                RVX_RENDER_ERROR(
                    "ShadowPass: masked caster material binding failed preflight");
                m_plannedShadowDraws.clear();
                return false;
            }
        }
        if (rigidBatch.Includes(planned))
            continue;
        const RenderObject* const object = ResolveUniqueObject(
            *m_renderScene, packet.objectId, packet.primitiveData);
        SkinningPaletteBufferBinding skinningBuffers;
        SkinningPaletteSliceBinding skinningSlice;
        if (object == nullptr ||
            !ResolveSkinningPaletteBinding(
                *object, planned.buffers, m_deformationResources.get(),
                skinningBuffers, skinningSlice) ||
            !m_pipelineCache->CreateObjectConstantBinding(
                object->worldMatrix,
                object->normalMatrix,
                object->previousWorldMatrix,
                view.previousJitteredViewProjectionMatrix,
                object->previousWorldMatrixValid != 0 &&
                    view.previousViewProjectionValid != 0 &&
                    !view.resetTemporalHistory,
                true,
                skinningBuffers,
                skinningSlice,
                nullptr,
                planned.objectBinding) ||
            !builder.RetainSubmissionResource(
                Ref<RefCounted>(planned.objectBinding.constantBuffer)) ||
            (planned.objectBinding.instanceBuffer &&
             !builder.RetainSubmissionResource(
                 Ref<RefCounted>(planned.objectBinding.instanceBuffer))) ||
            !builder.RetainSubmissionResource(
                Ref<RefCounted>(planned.objectBinding.descriptorSet)))
        {
            RVX_RENDER_ERROR("ShadowPass: direct shadow object constants or retained bindings failed preflight");
            m_plannedShadowDraws.clear();
            return false;
        }
    }
    if (!rigidBatch.Publish(*m_pipelineCache, view.previousJitteredViewProjectionMatrix,
                            builder, m_plannedShadowDraws))
    {
        RVX_RENDER_ERROR("ShadowPass: rigid caster upload or retention failed preflight");
        m_plannedShadowDraws.clear();
        return false;
    }
    if (localShadowPipelinesRequired)
    {
        m_localShadowPipelinePreflightValid = std::all_of(
            m_plannedShadowDraws.begin(),
            m_plannedShadowDraws.end(),
            [](const PlannedShadowDraw& planned)
            {
                return planned.localShadowPipeline != nullptr;
            });
        if (!m_localShadowPipelinePreflightValid)
        {
            RVX_RENDER_ERROR(
                "ShadowPass: local-shadow caster preflight could not retain the dedicated forward-Z pipeline family");
        }
    }
    return true;
}

bool ShadowPass::PrepareDirectInstanceStream(RenderGraphBuilder& builder,
                                             const ViewData& view,
                                             const DirectDrawPacketBatchBuildResult& direct)
{
    if (view.instancingMode == RenderInstancingMode::Disabled)
    {
        return true;
    }
    if (m_renderScene == nullptr || view.instanceBatchPlans == nullptr ||
        !view.instanceBatchPlans->shadowValid ||
        view.renderFrameExecutionPlan == nullptr ||
        view.meshPassPreparation == nullptr ||
        m_pipelineCache == nullptr)
    {
        return false;
    }
    const auto& plan = view.instanceBatchPlans->shadow;
    if (plan.instancedBatchCount == 0)
    {
        return true;
    }
    IRHIDevice* device = m_pipelineCache->GetDevice();
    if (!direct.succeeded || device == nullptr || m_directInstanceStreamCache == nullptr)
        return false;

    bool reused = false;
    {
        const ScopedRenderSetupMeasurement measure("Shadow.Direct.CheckResidentStream");
        reused = TryReuseResidentShadowStream(*device, plan, direct.batch, *m_renderScene,
                                              *m_directInstanceStreamCache, m_directInstanceStream);
    }
    if (!reused)
    {
        const ScopedRenderSetupMeasurement measure("Shadow.Direct.MaterializeStream");
        std::vector<GPUInstanceData> instances;
        std::vector<RasterInstanceStreamKey> instanceKeys;
        std::vector<RasterInstanceStreamBatch> instanceBatches;
        if (!BuildRasterInstanceData(plan, direct.batch, *m_renderScene,
                                     instances, instanceKeys, instanceBatches) ||
            !CreateRasterInstanceStream(*device, instances, instanceKeys, instanceBatches,
                                        "ShadowDirectInstancing", *m_directInstanceStreamCache,
                                        m_directInstanceStream))
        {
            return false;
        }
    }
    if (!builder.RetainSubmissionResource(
            Ref<RefCounted>(m_directInstanceStream.instances)) ||
        !builder.RetainSubmissionResource(
            Ref<RefCounted>(m_directInstanceStream.instanceIndices)))
    {
        return false;
    }
    m_directInstanceHandle = builder.ImportBuffer(
        m_directInstanceStream.instances,
        RHIResourceState::ShaderResource);
    m_directInstanceIndexHandle = builder.ImportBuffer(
        m_directInstanceStream.instanceIndices,
        RHIResourceState::VertexBuffer);
    builder.Read(m_directInstanceHandle, RHIShaderStage::Vertex);
    builder.Read(m_directInstanceIndexHandle,
                 RHIResourceState::VertexBuffer,
                 RHIShaderStage::Vertex);
    m_stats.directInstanceUploadBytes =
        m_directInstanceStream.instanceUploadBytes;
    m_stats.directInstanceIndexUploadBytes =
        m_directInstanceStream.indexUploadBytes;
    m_stats.directInstancePatchedRowCount =
        m_directInstanceStream.instancePatchedRowCount;
    m_stats.directInstanceIndexPatchedRowCount =
        m_directInstanceStream.indexPatchedRowCount;
    m_stats.directInstanceActiveCount =
        m_directInstanceStream.activeInstanceCount;
    m_stats.directInstanceActiveCapacity =
        m_directInstanceStream.activeInstanceCapacity;
    m_stats.directInstanceFullMaterialization =
        m_directInstanceStream.instanceFullMaterialization;
    m_stats.directInstanceIndexFullMaterialization =
        m_directInstanceStream.indexFullMaterialization;
    m_stats.directInstanceUploadWork =
        m_directInstanceStream.instanceUploadWork;
    m_stats.directInstanceIndexUploadWork =
        m_directInstanceStream.indexUploadWork;
    if (m_directInstanceStreamCache)
    {
        m_stats.directMutationTotals =
            m_directInstanceStreamCache->mutationTotals;
        m_stats.directMutationTotalsSaturated =
            m_directInstanceStreamCache->mutationTotalsSaturated;
    }
    return true;
}

bool ShadowPass::TryPlanInstancedDraws(
    RenderGraphBuilder& builder, const ViewData& view,
    bool localShadowPipelinesRequired, std::span<const ValidatedCaster> casters)
{
    if (view.instancingMode == RenderInstancingMode::Disabled ||
        !view.instanceBatchPlans || !view.instanceBatchPlans->shadowValid)
        return false;
    const auto& plan = view.instanceBatchPlans->shadow;
    if (plan.instancedBatchCount == 0)
        return false;
    const auto fallback = [this, &plan]()
    {
        m_stats.instancingFallbackBatchCount += plan.instancedBatchCount;
        return false;
    };
    if (m_directInstancingPreflightFailed ||
        !m_directInstanceStream.IsValid() ||
        plan.pass != RenderPassKind::Shadow ||
        plan.executedPacketCount !=
            casters.size() ||
        plan.submittedInstanceCount !=
            casters.size() ||
        plan.submittedDrawCount !=
            plan.batches.size() ||
        m_directInstanceStream.batchBindings.size() !=
            plan.instancedBatchCount)
    {
        return fallback();
    }

    std::vector<bool> consumed(casters.size(), false);
    uint32 instancedBatchCount = 0;
    size_t batchBindingIndex = 0;
    for (const RenderInstanceBatch& batch : plan.batches)
    {
        if (batch.members.empty() ||
            batch.members.size() > std::numeric_limits<uint32>::max() ||
            (batch.instanced &&
             (batch.members.size() < 2 ||
              batch.reason != RenderInstanceBatchReason::None)) ||
            (!batch.instanced && batch.members.size() != 1))
        {
            return fallback();
        }

        for (const RenderInstanceBatchMember& member : batch.members)
        {
            if (member.directPacketIndex >= casters.size() ||
                consumed[member.directPacketIndex])
            {
                return fallback();
            }

            const ValidatedCaster& planned =
                casters[member.directPacketIndex];
            if (member.packetId != planned.packet.packetId ||
                (batch.instanced && planned.masked) ||
                MakeRenderInstanceBatchKey(planned.packet.packet,
                                           planned.packet.layout) != batch.key)
            {
                return fallback();
            }
            consumed[member.directPacketIndex] = true;
        }

        if (!batch.instanced)
        {
            continue;
        }
        if (batchBindingIndex >= m_directInstanceStream.batchBindings.size())
        {
            return fallback();
        }
        const RasterInstanceStreamBatchBinding& streamBinding =
            m_directInstanceStream.batchBindings[batchBindingIndex++];
        if (streamBinding.key != batch.key ||
            streamBinding.firstInstance != batch.firstInstance ||
            streamBinding.instanceCount != batch.members.size())
        {
            return fallback();
        }
        ++instancedBatchCount;
    }
    if (!std::all_of(consumed.begin(), consumed.end(),
                     [](bool value) { return value; }) ||
        instancedBatchCount != plan.instancedBatchCount ||
        batchBindingIndex != m_directInstanceStream.batchBindings.size())
    {
        return fallback();
    }

    struct InstancedBinding
    {
        RHIPipeline* pipeline = nullptr;
        RHIPipeline* localShadowPipeline = nullptr;
    };
    std::vector<InstancedBinding> bindings;
    bindings.reserve(instancedBatchCount);
    auto pipelines = MakeShadowPipelineBatch(*m_pipelineCache, m_config, builder);
    for (const RenderInstanceBatch& batch : plan.batches)
    {
        if (!batch.instanced)
        {
            continue;
        }

        const uint32 leaderIndex = batch.members.front().directPacketIndex;
        const ValidatedCaster& leader = casters[leaderIndex];
        const auto& key = leader.packet.packet.pipelineKey;
        if (leader.masked || key.skinned)
        {
            return fallback();
        }
        RHIPipeline* const instancedPipeline = pipelines.Resolve(
            ShadowDepthPipelineUsage::Directional, ShadowVertexPath::Instanced,
            false, key.cullMode, key.reverseWinding);
        if (!instancedPipeline)
        {
            return fallback();
        }
        RHIPipeline* const localShadowPipeline = localShadowPipelinesRequired
            ? pipelines.Resolve(ShadowDepthPipelineUsage::LocalForwardZ,
                ShadowVertexPath::Instanced, false, key.cullMode, key.reverseWinding)
            : nullptr;
        bindings.push_back({instancedPipeline, localShadowPipeline});
    }

    // The light view is in set 0. All rigid groups in this recording use
    // the same set 1 and select their physical rows through vertex slot 6.
    ObjectConstantBinding sharedObject;
    if (!m_pipelineCache->CreateObjectConstantBinding(
            Mat4Identity(), Mat4Identity(), Mat4Identity(),
            view.previousJitteredViewProjectionMatrix, false, true, {}, {},
            m_directInstanceStream.instances.Get(), sharedObject) ||
        !builder.RetainSubmissionResource(Ref<RefCounted>(sharedObject.constantBuffer)) ||
        !builder.RetainSubmissionResource(Ref<RefCounted>(sharedObject.instanceBuffer)) ||
        !builder.RetainSubmissionResource(Ref<RefCounted>(sharedObject.descriptorSet)))
    {
        return fallback();
    }

    std::vector<PlannedShadowDraw> batched;
    batched.reserve(plan.batches.size());
    size_t bindingIndex = 0;
    size_t committedBatchBindingIndex = 0;
    for (const RenderInstanceBatch& batch : plan.batches)
    {
        const uint32 leaderIndex = batch.members.front().directPacketIndex;
        if (!batch.instanced)
        {
            batched.emplace_back(casters[leaderIndex]);
            continue;
        }

        auto& leader = batched.emplace_back(casters[leaderIndex]);
        for (size_t index = 1; index < batch.members.size(); ++index)
        {
            const auto memberIndex = batch.members[index].directPacketIndex;
            ShadowCasterVisibility::IncludeMember(
                leader.casterBounds, casters[memberIndex].casterBounds);
        }
        const RasterInstanceStreamBatchBinding& streamBinding =
            m_directInstanceStream.batchBindings[committedBatchBindingIndex++];
        leader.pipeline = bindings[bindingIndex].pipeline;
        leader.localShadowPipeline =
            bindings[bindingIndex].localShadowPipeline;
        leader.objectBinding = sharedObject;
        leader.instanceIndexBuffer = m_directInstanceStream.instanceIndices;
        leader.packet.packet.arguments.instanceCount =
            static_cast<uint32>(batch.members.size());
        leader.packet.packet.arguments.firstInstance = streamBinding.firstInstance;
        leader.representedPacketCount =
            static_cast<uint32>(batch.members.size());
        leader.instanced = true;
        ++bindingIndex;
    }
    m_plannedShadowDraws = std::move(batched);
    return true;
}

void ShadowPass::Execute(
    RenderGraphPassContext& context,
    const ViewData& view,
    const PrimaryDirectionalLightRecordInput& primaryLight)
{
    if (!primaryLight.IsShadowEligible())
    {
        return;
    }

    if (!IsEnabled())
    {
        if (IsRequestedEnabled())
        {
            RVX_CORE_WARN("ShadowPass: unsupported pass skipped: {}", GetUnsupportedReason());
            context.MarkExecutionFailed(
                "ShadowPass was requested but its required capability is unavailable");
        }
        return;
    }

    if (!m_pipelineCache || !m_renderScene ||
        m_resourceRegistry == nullptr || !m_shadowDrawPreflightValid ||
        !m_cascadeFrameBindings || !m_cascadeFrameBindings->IsValid() ||
        m_cascadeFrameBindings->frameDescriptorSets.size() != m_cascades.size())
    {
        RVX_RENDER_ERROR(
            "ShadowPass: immutable directional cascade bindings are unavailable at execution");
        context.MarkExecutionFailed(
            "ShadowPass graph recording prerequisites are unavailable");
        return;
    }

    const bool sceneHasSkinning = std::any_of(
        m_renderScene->GetObjects().begin(), m_renderScene->GetObjects().end(),
        [](const RenderObject& object)
        {
            return object.HasSkinningData();
        });
    if (sceneHasSkinning && !HasExactDeformationBuffers(
            context, m_deformationResources.get(), m_currentPaletteReadHandle,
            m_previousPaletteReadHandle))
    {
        context.MarkExecutionFailed(
            "ShadowPass deformation graph resources do not match the recording snapshot");
        return;
    }

    m_stats.resolvedCascadeViewCount = 0;
    for (RGTextureViewHandle cascadeView : m_cascadeViewHandles)
    {
        RHITextureView* const viewHandle =
            context.GetTextureView(cascadeView);
        if (viewHandle == nullptr || viewHandle->GetTexture() == nullptr)
        {
            RVX_CORE_WARN(
                "ShadowPass: explicit cascade view was not realized");
            context.MarkExecutionFailed(
                "ShadowPass could not realize a required cascade view");
            return;
        }
        ++m_stats.resolvedCascadeViewCount;
    }

    // Render each cascade
    for (uint32_t i = 0; i < static_cast<uint32_t>(m_cascades.size()); ++i)
    {
        RenderCascade(context, view, i, primaryLight);
    }

    m_pipelineCache->UpdateViewConstants(view);
}

void ShadowPass::RenderCascade(
    RenderGraphPassContext& context,
    const ViewData&,
    uint32_t cascadeIndex,
    const PrimaryDirectionalLightRecordInput&)
{
    if (cascadeIndex >= m_cascadeViewHandles.size())
    {
        context.MarkExecutionFailed(
            "ShadowPass attempted to record a cascade without a graph view");
        return;
    }
    if (!m_cascadeFrameBindings ||
        cascadeIndex >= m_cascadeFrameBindings->frameDescriptorSets.size() ||
        !m_cascadeFrameBindings->frameDescriptorSets[cascadeIndex])
    {
        RVX_RENDER_ERROR(
            "ShadowPass: immutable directional cascade binding is unavailable");
        context.MarkExecutionFailed(
            "ShadowPass could not resolve a required cascade descriptor set");
        return;
    }
    RHITextureView* const cascadeView =
        context.GetTextureView(m_cascadeViewHandles[cascadeIndex]);
    if (!cascadeView)
    {
        context.MarkExecutionFailed(
            "ShadowPass could not realize a required cascade texture view");
        return;
    }
    RHICommandContext& ctx = context.Commands();

    // Begin shadow render pass for this cascade
    RHIRenderPassDesc rpDesc;
    rpDesc.SetDepthStencil(cascadeView,
                           RHILoadOp::Clear, RHIStoreOp::Store, RVX_DIRECTIONAL_SHADOW_CLEAR_DEPTH, 0);

    ctx.BeginRenderPass(rpDesc);

    // Set viewport for this cascade slice
    uint32_t size = m_config.shadowMapSize;
    RHIViewport viewport{0.0f, 0.0f, static_cast<float>(size), static_cast<float>(size), 0.0f, 1.0f};
    ctx.SetViewport(viewport);

    RHIRect scissor{0, 0, size, size};
    ctx.SetScissor(scissor);

    RHIDescriptorSet* const frameSet =
        m_cascadeFrameBindings->frameDescriptorSets[cascadeIndex].Get();

    // All page constants/descriptors were preflighted during graph setup.
    const ShadowCasterVisibility::SidePlanes sides(m_cascades[cascadeIndex].viewProjection);
    PlannedShadowDraw::BindingState bound;
    for (const PlannedShadowDraw& planned : m_plannedShadowDraws)
    {
        if (sides.Excludes(planned.casterBounds))
            continue;
        m_stats.shadowCasterCount += planned.representedPacketCount;
        planned.Bind(ctx, planned.pipeline, frameSet, bound);
        const RenderDrawArguments& arguments = planned.packet.packet.arguments;
        ctx.DrawIndexed(arguments.indexCount,
                        arguments.instanceCount,
                        arguments.firstIndex,
                        arguments.vertexOffset,
                        arguments.firstInstance);
        ++m_stats.drawCount;
        m_stats.submittedInstanceCount += arguments.instanceCount;
        if (planned.instanced)
        {
            ++m_stats.instancedBatchCount;
        }
        if (planned.skinned)
        {
            if (m_deformationResources == nullptr ||
                (m_stats.deformationContentHash != 0 &&
                 m_stats.deformationContentHash !=
                     m_deformationResources->GetContentHash()))
            {
                context.MarkExecutionFailed(
                    "ShadowPass observed inconsistent deformation content hashes");
                ctx.EndRenderPass();
                return;
            }
            m_stats.deformationContentHash =
                m_deformationResources->GetContentHash();
            ++m_stats.skinnedDrawCount;
            ++m_stats.currentPaletteBoundDrawCount;
        }
    }

    ctx.EndRenderPass();
}

bool ShadowPass::HasPreparedLocalShadowCasterState() const noexcept
{
    return m_shadowDrawPreflightValid &&
        m_localShadowPipelinePreflightValid &&
        m_localShadowFrameBindings != nullptr &&
        m_localShadowFrameBindings->IsValid() &&
        !m_localShadowPageIndices.empty() &&
        m_localShadowFrameBindings->frameDescriptorSets.size() ==
            m_localShadowPageIndices.size() &&
        m_localShadowAtlasPlanIdentity != 0 &&
        m_localShadowAtlasGeneration != 0;
}

bool ShadowPass::RecordLocalShadowPage(
    RHICommandContext& ctx,
    const LocalShadowAtlasPage& page,
    uint32& outDrawCount,
    std::string& outDiagnostic) const
{
    outDrawCount = 0;
    outDiagnostic.clear();
    if (!HasPreparedLocalShadowCasterState())
    {
        outDiagnostic =
            "Local shadow caster state was not prepared for this graph generation";
        return false;
    }
    const auto pageIt = std::find(
        m_localShadowPageIndices.begin(), m_localShadowPageIndices.end(),
        page.pageIndex);
    if (pageIt == m_localShadowPageIndices.end())
    {
        outDiagnostic = "Local shadow page is not part of the sealed atlas plan";
        return false;
    }
    const size_t bindingIndex = static_cast<size_t>(
        std::distance(m_localShadowPageIndices.begin(), pageIt));
    if (bindingIndex >= m_localShadowFrameBindings->frameDescriptorSets.size() ||
        !m_localShadowFrameBindings->frameDescriptorSets[bindingIndex])
    {
        outDiagnostic = "Local shadow page has no immutable frame descriptor set";
        return false;
    }

    RHIDescriptorSet* const frameSet =
        m_localShadowFrameBindings->frameDescriptorSets[bindingIndex].Get();
    const ShadowCasterVisibility::SidePlanes sides(page.viewProjection);
    PlannedShadowDraw::BindingState bound;
    for (const PlannedShadowDraw& planned : m_plannedShadowDraws)
    {
        if (planned.localShadowPipeline == nullptr ||
            planned.buffers.positionBuffer == nullptr ||
            planned.buffers.indexBuffer == nullptr ||
            planned.objectBinding.descriptorSet == nullptr ||
            (planned.masked &&
             (planned.buffers.uvBuffer == nullptr ||
              planned.materialBinding.descriptorSet == nullptr)))
        {
            outDiagnostic =
                "Local shadow page observed an incomplete preflighted caster binding";
            return false;
        }

        if (sides.Excludes(planned.casterBounds))
            continue;
        if (planned.instanced && !planned.instanceIndexBuffer)
        {
            outDiagnostic =
                "Local shadow page has no immutable instancing index stream";
            return false;
        }
        planned.Bind(ctx, planned.localShadowPipeline, frameSet, bound);
        const RenderDrawArguments& arguments = planned.packet.packet.arguments;
        ctx.DrawIndexed(arguments.indexCount,
                        arguments.instanceCount,
                        arguments.firstIndex,
                        arguments.vertexOffset,
                        arguments.firstInstance);
        ++outDrawCount;
    }
    return true;
}

} // namespace RVX
