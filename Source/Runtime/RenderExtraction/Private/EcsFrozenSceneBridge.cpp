/**
 * @file EcsFrozenSceneBridge.cpp
 * @brief Pure ECS frozen-scene to render-source value adapter implementation.
 */

#include "RenderExtraction/EcsFrozenSceneBridge.h"

#include "Core/Math/AABB.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <initializer_list>
#include <limits>
#include <memory_resource>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

namespace RVX
{
namespace
{
    constexpr uint64 Fnv1aOffsetBasis = 14695981039346656037ull;
    constexpr uint64 Fnv1aPrime = 1099511628211ull;

    void MixByte(uint64& value, uint8 byte) noexcept
    {
        value ^= byte;
        value *= Fnv1aPrime;
    }

    template<typename T>
    void MixLittleEndian(uint64& value, T source) noexcept
    {
        uint64 normalized = static_cast<uint64>(source);
        for (uint32 byte = 0; byte < sizeof(T); ++byte)
        {
            MixByte(value, static_cast<uint8>(normalized & 0xffu));
            normalized >>= 8u;
        }
    }

    [[nodiscard]] bool MatchesSnapshotIdentity(
        const SceneECS::FrozenSceneObjectId& id,
        ECS::SceneRuntimeId sceneRuntimeId,
        SceneECS::FrozenSceneObjectType expectedType)
    {
        return id.IsValid() && id.sceneRuntimeId == sceneRuntimeId &&
               id.type == expectedType;
    }

    [[nodiscard]] RenderSceneObjectSourceIdentity MakeObjectSourceIdentity(
        ECS::SceneRuntimeId sceneRuntimeId,
        ECS::EntityHandle entity) noexcept
    {
        return {
            .sceneRuntimeId = sceneRuntimeId.GetValue(),
            .entitySlot = entity.GetIndex(),
            .entityGeneration = entity.GetGeneration(),
        };
    }

    [[nodiscard]] RenderFeatureSourceIdentity MakeFeatureSourceIdentity(
        ECS::SceneRuntimeId sceneRuntimeId,
        ECS::EntityHandle entity) noexcept
    {
        return {
            .sceneRuntimeId = sceneRuntimeId.GetValue(),
            .entitySlot = entity.GetIndex(),
            .entityGeneration = entity.GetGeneration(),
        };
    }

    [[nodiscard]] std::optional<RenderLightProxy::Type> ToRenderLightType(
        SceneECS::LightType type) noexcept
    {
        switch (type)
        {
            case SceneECS::LightType::Directional:
                return RenderLightProxy::Type::Directional;
            case SceneECS::LightType::Point:
                return RenderLightProxy::Type::Point;
            case SceneECS::LightType::Spot:
                return RenderLightProxy::Type::Spot;
        }
        return std::nullopt;
    }

    [[nodiscard]] std::optional<RenderLightIntensityUnit>
    ToRenderLightIntensityUnit(SceneECS::LightIntensityUnit unit) noexcept
    {
        switch (unit)
        {
            case SceneECS::LightIntensityUnit::Lux:
                return RenderLightIntensityUnit::Lux;
            case SceneECS::LightIntensityUnit::Candela:
                return RenderLightIntensityUnit::Candela;
            case SceneECS::LightIntensityUnit::Lumen:
                return RenderLightIntensityUnit::Lumen;
            case SceneECS::LightIntensityUnit::Unspecified:
            default: return std::nullopt;
        }
    }

    [[nodiscard]] bool IsValidLightPhotometricContract(
        const SceneECS::Light& light) noexcept
    {
        if (!std::isfinite(light.intensity) || light.intensity < 0.0f ||
            (light.colorTemperatureKelvin.has_value() &&
             (!std::isfinite(*light.colorTemperatureKelvin) ||
              *light.colorTemperatureKelvin < 1000.0f ||
              *light.colorTemperatureKelvin > 40000.0f)))
        {
            return false;
        }

        switch (light.type)
        {
            case SceneECS::LightType::Directional:
                return light.intensityUnit == SceneECS::LightIntensityUnit::Lux;
            case SceneECS::LightType::Point:
            case SceneECS::LightType::Spot:
                return light.intensityUnit == SceneECS::LightIntensityUnit::Candela ||
                       light.intensityUnit == SceneECS::LightIntensityUnit::Lumen;
            default: return false;
        }
    }

    [[nodiscard]] RenderSkyMode ToRenderSkyMode(SceneECS::SkyboxMode mode)
    {
        switch (mode)
        {
            case SceneECS::SkyboxMode::Cubemap:
                return RenderSkyMode::Cubemap;
            case SceneECS::SkyboxMode::Equirectangular:
                return RenderSkyMode::Equirectangular;
            case SceneECS::SkyboxMode::Procedural:
                return RenderSkyMode::Procedural;
            case SceneECS::SkyboxMode::SolidColor:
                return RenderSkyMode::SolidColor;
        }
        return RenderSkyMode::Disabled;
    }

    [[nodiscard]] Vec3 DirectionFromWorldTransform(
        const Mat4& transform,
        const Vec3& localDirection)
    {
        const Vec3 direction = Vec3(transform * Vec4(localDirection, 0.0f));
        const float32 lengthSquared = glm::dot(direction, direction);
        if (lengthSquared <= 0.000000000001f)
        {
            return localDirection;
        }
        return direction / glm::sqrt(lengthSquared);
    }

    [[nodiscard]] AABB MakeWorldBounds(const SceneECS::Bounds& bounds,
                                        const Mat4& worldTransform)
    {
        const Vec3 safeExtents = glm::max(glm::abs(bounds.extents), Vec3(0.0f));
        return AABB(bounds.center - safeExtents, bounds.center + safeExtents)
            .Transformed(worldTransform);
    }

    [[nodiscard]] Mat4 MakeProjection(const SceneECS::Camera& camera)
    {
        if (camera.projection == SceneECS::CameraProjection::Orthographic)
        {
            const float32 halfWidth =
                camera.orthographicHalfHeight * camera.aspectRatio;
            return glm::ortho(-halfWidth,
                              halfWidth,
                              -camera.orthographicHalfHeight,
                              camera.orthographicHalfHeight,
                              camera.nearPlane,
                              camera.farPlane);
        }
        return glm::perspective(camera.verticalFieldOfViewRadians,
                                camera.aspectRatio,
                                camera.nearPlane,
                                camera.farPlane);
    }

    [[nodiscard]] bool IsFinite(const Vec3& value) noexcept
    {
        return std::isfinite(value.x) && std::isfinite(value.y) &&
               std::isfinite(value.z);
    }

    [[nodiscard]] bool IsFinite(const Vec4& value) noexcept
    {
        return std::isfinite(value.x) && std::isfinite(value.y) &&
               std::isfinite(value.z) && std::isfinite(value.w);
    }

    [[nodiscard]] bool IsFinite(const Mat4& value) noexcept
    {
        return IsFinite(value[0]) && IsFinite(value[1]) &&
               IsFinite(value[2]) && IsFinite(value[3]);
    }

    [[nodiscard]] std::optional<RenderProbeShape> ToRenderProbeShape(
        SceneECS::ReflectionProbeShape shape) noexcept
    {
        switch (shape)
        {
            case SceneECS::ReflectionProbeShape::Box:
                return RenderProbeShape::Box;
            case SceneECS::ReflectionProbeShape::Sphere:
                return RenderProbeShape::Sphere;
        }
        return std::nullopt;
    }

    [[nodiscard]] std::optional<RenderProbeMode> ToRenderProbeMode(
        SceneECS::ReflectionProbeAssetSource source) noexcept
    {
        switch (source)
        {
            case SceneECS::ReflectionProbeAssetSource::Baked:
                return RenderProbeMode::Baked;
            case SceneECS::ReflectionProbeAssetSource::Custom:
                return RenderProbeMode::Custom;
        }
        return std::nullopt;
    }

    [[nodiscard]] AssetId GetReflectionProbeCubemapAssetId(
        const SceneECS::ReflectionProbe& probe) noexcept
    {
        switch (probe.assetSource)
        {
            case SceneECS::ReflectionProbeAssetSource::Baked:
                return probe.bakedCubemapAssetId;
            case SceneECS::ReflectionProbeAssetSource::Custom:
                return probe.customCubemapAssetId;
        }
        return {};
    }

    [[nodiscard]] bool IsValidReflectionProbeSource(
        const SceneECS::ReflectionProbe& probe,
        const Mat4& worldTransform) noexcept
    {
        const std::optional<RenderProbeShape> shape =
            ToRenderProbeShape(probe.shape);
        const std::optional<RenderProbeMode> mode =
            ToRenderProbeMode(probe.assetSource);
        if (!shape.has_value() || !mode.has_value() || !IsFinite(worldTransform) ||
            !IsFinite(probe.influenceExtent) ||
            !IsFinite(probe.boxProjectionSize) ||
            !IsFinite(probe.boxProjectionOffset) ||
            !std::isfinite(probe.blendDistance) ||
            !std::isfinite(probe.nearClip) || !std::isfinite(probe.farClip) ||
            probe.influenceExtent.x <= 0.0f || probe.influenceExtent.y <= 0.0f ||
            probe.influenceExtent.z <= 0.0f || probe.blendDistance < 0.0f ||
            probe.nearClip <= 0.0f || probe.farClip <= probe.nearClip)
        {
            return false;
        }
        if (probe.useBoxProjection &&
            (*shape != RenderProbeShape::Box ||
             probe.boxProjectionSize.x <= 0.0f ||
             probe.boxProjectionSize.y <= 0.0f ||
             probe.boxProjectionSize.z <= 0.0f))
        {
            return false;
        }
        return !probe.hasValidData || GetReflectionProbeCubemapAssetId(probe).IsValid();
    }

    void ClearForFailure(EcsFrozenSceneBridgeOutput& output,
                         uint64 snapshotRevision) noexcept
    {
        output = {};
        output.renderProxies.BeginBuild(snapshotRevision);
        output.renderProxies.MarkIncomplete();
    }

    class IdentityValidator final
    {
    public:
        IdentityValidator(EcsFrozenSceneBridgeIdDeriver idDeriver,
                          ECS::SceneRuntimeId sceneRuntimeId,
                          EcsFrozenSceneBridgeResult& result,
                          size_t expectedIdentities)
            : m_idDeriver(idDeriver)
            , m_sceneRuntimeId(sceneRuntimeId)
            , m_result(result)
        {
            if (expectedIdentities <= m_sourceByRenderId.max_size() &&
                expectedIdentities <= m_sourceByRenderId.max_bucket_count())
                m_sourceByRenderId.reserve(expectedIdentities);
        }

        [[nodiscard]] bool Register(const SceneECS::FrozenSceneObjectId& sourceId,
                                    SceneECS::FrozenSceneObjectType expectedType,
                                    uint64& outRenderId)
        {
            if (!sourceId.IsValid())
            {
                m_result.code = EcsFrozenSceneBridgeCode::InvalidSourceIdentity;
                return false;
            }
            if (sourceId.sceneRuntimeId != m_sceneRuntimeId)
            {
                m_result.code = EcsFrozenSceneBridgeCode::SourceIdentityMismatch;
                return false;
            }
            if (sourceId.type != expectedType)
            {
                m_result.code = EcsFrozenSceneBridgeCode::UnexpectedSourceType;
                return false;
            }

            const uint64 renderId = m_idDeriver(sourceId);
            if (renderId == 0)
            {
                m_result.code = EcsFrozenSceneBridgeCode::InvalidDerivedRenderId;
                return false;
            }

            const auto [existing, inserted] =
                m_sourceByRenderId.emplace(renderId, sourceId);
            if (!inserted)
            {
                m_result.code = existing->second == sourceId
                                    ? EcsFrozenSceneBridgeCode::DuplicateSourceIdentity
                                    : EcsFrozenSceneBridgeCode::RenderIdCollision;
                return false;
            }

            outRenderId = renderId;
            return true;
        }

        [[nodiscard]] bool IsRegistered(
            const SceneECS::FrozenSceneObjectId& sourceId,
            uint64& outRenderId) const
        {
            const uint64 renderId = m_idDeriver(sourceId);
            const auto existing = m_sourceByRenderId.find(renderId);
            if (renderId == 0 || existing == m_sourceByRenderId.end() ||
                existing->second != sourceId)
            {
                return false;
            }
            outRenderId = renderId;
            return true;
        }

    private:
        EcsFrozenSceneBridgeIdDeriver m_idDeriver = nullptr;
        ECS::SceneRuntimeId m_sceneRuntimeId;
        EcsFrozenSceneBridgeResult& m_result;
        // Nodes and buckets die with this validation, before their storage.
        std::pmr::monotonic_buffer_resource m_storage{std::pmr::new_delete_resource()};
        std::pmr::unordered_map<uint64, SceneECS::FrozenSceneObjectId> m_sourceByRenderId{&m_storage};
    };
} // namespace

uint64 EcsFrozenSceneBridge::DeriveRenderId(
    const SceneECS::FrozenSceneObjectId& id) noexcept
{
    uint64 value = Fnv1aOffsetBasis;
    MixLittleEndian(value, id.sceneRuntimeId.GetValue());
    MixLittleEndian(value, id.entity.GetIndex());
    MixLittleEndian(value, id.entity.GetGeneration());
    MixLittleEndian(value, static_cast<uint8>(id.type));
    MixLittleEndian(value, id.slot);
    return value == 0 ? 1 : value;
}

EcsFrozenSceneBridge::EcsFrozenSceneBridge(
    EcsFrozenSceneBridgeIdDeriver idDeriver) noexcept
    : m_idDeriver(idDeriver != nullptr ? idDeriver : &DeriveRenderId)
{
}

bool EcsFrozenSceneBridge::Build(
    const SceneECS::FrozenSceneSnapshot& snapshot,
    EcsFrozenSceneBridgeOutput& outOutput,
    EcsFrozenSceneBridgeResult* outResult) const
{
    EcsFrozenSceneBridgeResult result;
    // A caller may return arbitrary old output. Take ownership before the
    // reset, but use only bounded vector capacity, never its identities.
    std::vector<RenderPrimitiveProxy> recycled;
    recycled.swap(outOutput.renderProxies.primitives);
    auto temporal = std::move(outOutput.primitiveTemporalValues);
    auto bindings = std::move(outOutput.materialBindings);
    ClearForFailure(outOutput, snapshot.revision);

    auto fail = [&]()
    {
        ClearForFailure(outOutput, snapshot.revision);
        if (outResult != nullptr)
        {
            *outResult = result;
        }
        return false;
    };

    if (!snapshot.sceneRuntimeId.IsValid())
    {
        result.code = EcsFrozenSceneBridgeCode::InvalidSceneRuntimeId;
        return fail();
    }
    if (snapshot.skyboxes.size() > 1)
    {
        result.code = EcsFrozenSceneBridgeCode::MultipleSkyboxes;
        return fail();
    }

    outOutput.sceneRuntimeId = snapshot.sceneRuntimeId;
    outOutput.snapshotRevision = snapshot.revision;
    outOutput.channels = snapshot.channels;
    outOutput.structuralJournalSequence = snapshot.structuralJournalSequence;
    outOutput.renderWorldTransformWriteVersion =
        snapshot.renderWorldTransformWriteVersion;
    outOutput.renderProxies.BeginBuild(snapshot.revision);
    // Reuse outer storage only at the requested capacity. Keep unprocessed
    // rows private until every visible proxy has been replaced.
    const bool reuseRows = recycled.capacity() == snapshot.meshes.size();
    if (!reuseRows)
        outOutput.renderProxies.primitives.reserve(snapshot.meshes.size());
    outOutput.renderProxies.lights.reserve(snapshot.lights.size());
    if (temporal.capacity() == snapshot.meshes.size())
    {
        temporal.clear();
        outOutput.primitiveTemporalValues.swap(temporal);
    }
    outOutput.primitiveTemporalValues.reserve(snapshot.meshes.size());
    outOutput.lightValues.reserve(snapshot.lights.size());
    outOutput.cameras.reserve(snapshot.cameras.size());
    outOutput.skyboxes.reserve(snapshot.skyboxes.size());
    outOutput.reflectionProbes.reserve(snapshot.reflectionProbes.size());
    outOutput.particles.reserve(snapshot.particles.size());
    outOutput.water.reserve(snapshot.water.size());
    outOutput.terrain.reserve(snapshot.terrain.size());
    outOutput.landscape.reserve(snapshot.landscape.size());
    outOutput.vegetation.reserve(snapshot.vegetation.size());
    outOutput.rivers.reserve(snapshot.rivers.size());

    // Hints only. Keep registration and its first error in source order,
    // including omitted probes and disabled water in the upper bound.
    const auto addCount = [](size_t& total, size_t count)
    {
        constexpr size_t limit = std::numeric_limits<size_t>::max();
        total = count <= limit - total ? total + count : limit;
    };
    size_t identityCount = 0;
    for (const size_t count : {snapshot.cameras.size(), snapshot.lights.size(),
                               snapshot.skyboxes.size(), snapshot.reflectionProbes.size(),
                               snapshot.particles.size(), snapshot.water.size(),
                               snapshot.terrain.size(), snapshot.landscape.size(),
                               snapshot.vegetation.size(), snapshot.rivers.size()})
        addCount(identityCount, count);
    size_t materialBindingCount = 0;
    for (const SceneECS::FrozenSceneMesh& mesh : snapshot.meshes)
    {
        addCount(materialBindingCount, mesh.materialSlots.size());
        if (mesh.visibility.visible)
        {
            addCount(identityCount, mesh.skinningPalette ? 2u : 1u);
            addCount(identityCount, mesh.materialSlots.size());
        }
    }
    if (bindings.capacity() == materialBindingCount)
    {
        bindings.clear();
        outOutput.materialBindings.swap(bindings);
    }
    if (materialBindingCount <= outOutput.materialBindings.max_size())
        outOutput.materialBindings.reserve(materialBindingCount);

    IdentityValidator identityValidator(m_idDeriver, snapshot.sceneRuntimeId, result, identityCount);

    for (const SceneECS::FrozenSceneCamera& camera : snapshot.cameras)
    {
        uint64 cameraId = 0;
        if (!identityValidator.Register(camera.id,
                                        SceneECS::FrozenSceneObjectType::Camera,
                                        cameraId) ||
            camera.source.cutRevision == 0)
        {
            if (result.code == EcsFrozenSceneBridgeCode::Complete)
                result.code = EcsFrozenSceneBridgeCode::InvalidSourceIdentity;
            return fail();
        }

        EcsFrozenSceneCameraValue value;
        value.id = cameraId;
        value.sourceSceneRuntimeId = camera.id.sceneRuntimeId;
        value.sourceEntity = camera.id.entity;
        value.cutRevision = camera.source.cutRevision;
        value.view.identity = {
            .sceneRuntimeId = camera.id.sceneRuntimeId.GetValue(),
            .cameraEntityPacked = camera.id.entity.GetPackedValue(),
            .subViewIndex = 0,
            .role = ViewRole::Main,
        };
        value.view.cameraCutRevision = camera.source.cutRevision;
        value.view.viewMatrix = glm::inverse(camera.worldTransform);
        value.view.projectionMatrix = MakeProjection(camera.source);
        value.view.viewProjectionMatrix =
            value.view.projectionMatrix * value.view.viewMatrix;
        value.view.inverseViewProjectionMatrix =
            glm::inverse(value.view.viewProjectionMatrix);
        value.view.cameraPosition = Vec3(camera.worldTransform[3]);
        value.view.cameraDirection =
            DirectionFromWorldTransform(camera.worldTransform, Vec3(0.0f, 0.0f, -1.0f));
        value.view.cameraUp =
            DirectionFromWorldTransform(camera.worldTransform, Vec3(0.0f, 1.0f, 0.0f));
        value.view.nearPlane = camera.source.nearPlane;
        value.view.farPlane = camera.source.farPlane;
        value.view.exposure = camera.source.exposure;
        value.view.cullingMask = camera.source.cullingMask;
        value.normalizedViewport = camera.source.normalizedViewport;
        value.clearPolicy = camera.source.clearPolicy;
        value.clearColor = camera.source.clearColor;
        value.cullingMask = camera.source.cullingMask;
        value.priority = camera.source.priority;
        value.transformSourceRevision = camera.transformSourceRevision;
        outOutput.cameras.push_back(value);
    }

    for (const SceneECS::FrozenSceneMesh& mesh : snapshot.meshes)
    {
        const ECS::EntityHandle sourceEntity = mesh.sourceEntity.IsValid() ?
                                                    mesh.sourceEntity :
                                                    mesh.id.entity;
        if (sourceEntity != mesh.id.entity)
        {
            result.code = EcsFrozenSceneBridgeCode::SourceIdentityMismatch;
            return fail();
        }
        if (mesh.materialSlotsSource.count > SceneECS::MaterialSlots::MaxSlotCount ||
            mesh.materialSlotsSource.count != mesh.materialSlots.size())
        {
            result.code = EcsFrozenSceneBridgeCode::InvalidMaterialSlotCount;
            return fail();
        }
        if (mesh.source.submeshCount != mesh.materialSlots.size())
        {
            result.code = EcsFrozenSceneBridgeCode::SubmeshMaterialSlotMismatch;
            return fail();
        }

        // Hidden model adoption is a Scene-side residency gate. Keep the
        // authoritative Mesh/Material values in the frozen snapshot, but do
        // not materialize a RenderScene primitive until Visibility is enabled.
        // Otherwise extraction tries to resolve GPU handles for the very
        // resources whose readiness the coordinator is still waiting for,
        // preventing an upload-only frame from making progress. Omission also
        // gives an already-published primitive the ordinary retained-state
        // Remove semantics used by hidden lights below.
        if (!mesh.visibility.visible)
        {
            continue;
        }

        uint64 meshId = 0;
        if (!identityValidator.Register(mesh.id,
                                        SceneECS::FrozenSceneObjectType::Mesh,
                                        meshId))
        {
            return fail();
        }

        RenderPrimitiveProxy proxy;
        proxy.id.value = meshId;
        proxy.ownerId = meshId;
        proxy.worldMatrix = mesh.worldTransform;
        proxy.normalMatrix = glm::inverseTranspose(Mat4(Mat3(mesh.worldTransform)));
        proxy.bounds = MakeWorldBounds(mesh.bounds, mesh.worldTransform);
        proxy.meshAssetId = mesh.source.meshAssetId;
        proxy.layerMask = mesh.visibility.layerMask;
        proxy.visible = mesh.visibility.visible;
        proxy.castsShadow = mesh.visibility.castsShadow;
        proxy.receivesShadow = mesh.visibility.receivesShadow;
        const size_t index = outOutput.primitiveTemporalValues.size();
        if (index < recycled.size() && !mesh.materialSlots.empty())
        {
            auto& prior = recycled[index];
            const auto takeStorage = [&mesh](auto& destination, auto& storage)
            {
                if (storage.capacity() >= mesh.materialSlots.size() &&
                    storage.capacity() <= SceneECS::MaterialSlots::MaxSlotCount)
                {
                    storage.clear();
                    destination.swap(storage);
                }
            };
            takeStorage(proxy.materialAssetIds, prior.materialAssetIds);
            takeStorage(proxy.materialModes, prior.materialModes);
        }
        proxy.materialAssetIds.reserve(mesh.materialSlots.size());
        proxy.materialModes.reserve(mesh.materialSlots.size());

        if (mesh.skinningBinding.has_value() != mesh.skinningPalette.has_value())
        {
            result.code = EcsFrozenSceneBridgeCode::InvalidSkinningPalette;
            return fail();
        }
        if (mesh.skinningBinding.has_value())
        {
            const SceneECS::SkinnedMeshBinding& binding = *mesh.skinningBinding;
            const SceneECS::FrozenSceneSkinningPalette& palette =
                *mesh.skinningPalette;
            const SceneECS::FrozenSceneObjectId expectedPaletteId =
                MakeFrozenSceneObjectId(snapshot.sceneRuntimeId,
                                        mesh.id.entity,
                                        SceneECS::FrozenSceneObjectType::SkinningPalette);
            const SkinningPaletteHash paletteHash =
                ComputeSkinningPaletteHash(palette.matrices);
            if (!binding.poseEntity.IsValid() || binding.sourceModelAssetValue == 0 ||
                binding.sourceSkinIndex < 0 || palette.id != expectedPaletteId ||
                palette.poseEntity != binding.poseEntity ||
                palette.sourceModelAssetValue != binding.sourceModelAssetValue ||
                palette.sourceSkinIndex != binding.sourceSkinIndex ||
                palette.poseSequence == 0 || palette.paletteRevision == 0 ||
                palette.paletteBoneCount == 0 ||
                palette.paletteBoneCount != palette.matrices.size() ||
                !paletteHash.IsValid() ||
                paletteHash.matrixCount != palette.paletteBoneCount)
            {
                result.code = EcsFrozenSceneBridgeCode::InvalidSkinningPalette;
                return fail();
            }

            uint64 paletteProviderId = 0;
            if (!identityValidator.Register(palette.id,
                                            SceneECS::FrozenSceneObjectType::SkinningPalette,
                                            paletteProviderId))
            {
                return fail();
            }
            proxy.skinningMatrices = palette.matrices;
            proxy.hasSkinningPaletteProvider = true;
            proxy.skinningPalette = {
                .providerComponentId = paletteProviderId,
                .sourceModelResourceId = binding.sourceModelAssetValue,
                .poseSequence = palette.poseSequence,
                .paletteHash = paletteHash.value,
                .paletteCount = palette.paletteBoneCount,
            };
        }

        for (size_t slotIndex = 0; slotIndex < mesh.materialSlots.size(); ++slotIndex)
        {
            const SceneECS::FrozenSceneMaterialSlot& material =
                mesh.materialSlots[slotIndex];
            const uint32 slot = static_cast<uint32>(slotIndex);
            uint64 materialId = 0;
            if (!identityValidator.Register(
                    material.id,
                    SceneECS::FrozenSceneObjectType::MaterialSlot,
                    materialId))
            {
                return fail();
            }
            if (material.id.entity != mesh.id.entity || material.id.slot != slot)
            {
                result.code = EcsFrozenSceneBridgeCode::SourceIdentityMismatch;
                return fail();
            }

            proxy.materialAssetIds.push_back(material.source.materialAssetId);
            proxy.materialModes.push_back(material.source.materialMode);
            outOutput.materialBindings.push_back({
                .id = materialId,
                .primitiveId = proxy.id,
                .slot = slot,
                .materialAssetId = material.source.materialAssetId,
                .materialMode = material.source.materialMode,
            });
        }
        proxy.sortKey = proxy.materialAssetIds.empty()
                            ? 0
                            : proxy.materialAssetIds.front().value;
        if (!reuseRows)
            outOutput.renderProxies.primitives.push_back(std::move(proxy));
        else if (index < recycled.size())
            recycled[index] = std::move(proxy);
        else
            recycled.push_back(std::move(proxy));
        outOutput.primitiveTemporalValues.push_back({
            .primitiveId = {.value = meshId},
            .ownerId = meshId,
            .source = MakeObjectSourceIdentity(mesh.id.sceneRuntimeId,
                                               sourceEntity),
            .sourceEntity = sourceEntity,
            .visibilityWriteVersion = mesh.visibilityWriteVersion,
            .previousWorldTransform = mesh.previousSimulationWorldTransform,
            .worldTransformSourceRevision = mesh.transformSourceRevision,
            .previousWorldTransformSourceRevision =
                mesh.previousSimulationSourceRevision,
        });
    }

    if (reuseRows)
    {
        recycled.resize(outOutput.primitiveTemporalValues.size());
        outOutput.renderProxies.primitives.swap(recycled);
    }

    for (const SceneECS::FrozenSceneLight& light : snapshot.lights)
    {
        const ECS::EntityHandle sourceEntity = light.sourceEntity.IsValid() ?
                                                    light.sourceEntity :
                                                    light.id.entity;
        if (sourceEntity != light.id.entity)
        {
            result.code = EcsFrozenSceneBridgeCode::SourceIdentityMismatch;
            return fail();
        }
        uint64 lightId = 0;
        if (!identityValidator.Register(light.id,
                                        SceneECS::FrozenSceneObjectType::Light,
                                        lightId))
        {
            return fail();
        }

        const std::optional<RenderLightProxy::Type> renderLightType =
            ToRenderLightType(light.source.type);
        const std::optional<RenderLightIntensityUnit> intensityUnit =
            ToRenderLightIntensityUnit(light.source.intensityUnit);
        if (!renderLightType.has_value() || !intensityUnit.has_value() ||
            !IsValidLightPhotometricContract(light.source))
        {
            result.code = EcsFrozenSceneBridgeCode::InvalidLightSource;
            return fail();
        }

        RenderLightProxy proxy;
        proxy.id.value = lightId;
        proxy.ownerId = lightId;
        proxy.type = *renderLightType;
        proxy.position = Vec3(light.worldTransform[3]);
        proxy.direction =
            DirectionFromWorldTransform(light.worldTransform, Vec3(0.0f, 0.0f, -1.0f));
        proxy.color = light.source.color;
        proxy.intensity = light.source.intensity;
        proxy.intensityUnit = *intensityUnit;
        proxy.colorTemperatureKelvin = light.source.colorTemperatureKelvin;
        proxy.range = light.source.range;
        proxy.innerConeAngle = light.source.innerConeRadians;
        proxy.outerConeAngle = light.source.outerConeRadians;
        proxy.castsShadow = light.source.castsShadows;

        outOutput.lightValues.push_back({
            .id = lightId,
            .source = MakeObjectSourceIdentity(light.id.sceneRuntimeId,
                                               sourceEntity),
            .sourceEntity = sourceEntity,
            .proxy = proxy,
            .layerMask = light.visibility.layerMask,
            .visible = light.visibility.visible,
            .transformSourceRevision = light.transformSourceRevision,
        });
        if (light.visibility.visible)
        {
            outOutput.renderProxies.lights.push_back(std::move(proxy));
        }
    }

    for (const SceneECS::FrozenSceneSkybox& skybox : snapshot.skyboxes)
    {
        const ECS::EntityHandle sourceEntity = skybox.sourceEntity.IsValid() ?
                                                    skybox.sourceEntity :
                                                    skybox.id.entity;
        if (sourceEntity != skybox.id.entity)
        {
            result.code = EcsFrozenSceneBridgeCode::SourceIdentityMismatch;
            return fail();
        }
        uint64 skyboxId = 0;
        if (!identityValidator.Register(skybox.id,
                                        SceneECS::FrozenSceneObjectType::Skybox,
                                        skyboxId))
        {
            return fail();
        }

        outOutput.skyboxes.push_back({
            .id = skyboxId,
            .sourceEntity = sourceEntity,
            .skyboxWriteVersion = skybox.skyboxWriteVersion,
            .mode = ToRenderSkyMode(skybox.source.mode),
            .environmentAssetId = skybox.source.environmentAssetId,
            .prefilteredEnvironmentAssetId =
                skybox.source.prefilteredEnvironmentAssetId,
            .irradianceAssetId = skybox.source.irradianceAssetId,
            .brdfLutAssetId = skybox.source.brdfLutAssetId,
            .solidColor = skybox.source.solidColor,
            .sunDirection = skybox.source.sunDirection,
            .sunColor = skybox.source.sunColor,
            .zenithColor = skybox.source.zenithColor,
            .horizonColor = skybox.source.horizonColor,
            .groundColor = skybox.source.groundColor,
            .exposure = skybox.source.exposure,
            .rotationRadians = skybox.source.rotationRadians,
            .blur = skybox.source.blur,
            .scatteringIntensity = skybox.source.scatteringIntensity,
            .contributesToLighting = skybox.source.contributesToLighting,
            .localIrradianceAssetId = skybox.source.localIrradianceAssetId,
        });
    }

    for (const SceneECS::FrozenSceneReflectionProbe& probe :
         snapshot.reflectionProbes)
    {
        const ECS::EntityHandle sourceEntity = probe.sourceEntity.IsValid() ?
                                                    probe.sourceEntity :
                                                    probe.id.entity;
        if (sourceEntity != probe.id.entity)
        {
            result.code = EcsFrozenSceneBridgeCode::SourceIdentityMismatch;
            return fail();
        }
        if (!IsValidReflectionProbeSource(probe.source, probe.worldTransform))
        {
            result.code = EcsFrozenSceneBridgeCode::InvalidReflectionProbeSource;
            return fail();
        }

        // An invisible probe is canonical absence in the retained RenderScene.
        // It is intentionally not assigned an ID so a visibility transition
        // becomes an ordinary RemoveProbe mutation downstream.
        if (!probe.visibility.visible)
        {
            continue;
        }

        uint64 probeId = 0;
        if (!identityValidator.Register(probe.id,
                                        SceneECS::FrozenSceneObjectType::Probe,
                                        probeId))
        {
            return fail();
        }
        const std::optional<RenderProbeShape> shape =
            ToRenderProbeShape(probe.source.shape);
        const std::optional<RenderProbeMode> mode =
            ToRenderProbeMode(probe.source.assetSource);
        if (!shape.has_value() || !mode.has_value())
        {
            result.code = EcsFrozenSceneBridgeCode::InvalidReflectionProbeSource;
            return fail();
        }

        outOutput.reflectionProbes.push_back({
            .id = probeId,
            .source = MakeObjectSourceIdentity(probe.id.sceneRuntimeId,
                                               sourceEntity),
            .sourceEntity = sourceEntity,
            .kind = RenderProbeKind::Reflection,
            .shape = *shape,
            .mode = *mode,
            .cubemapAssetId = GetReflectionProbeCubemapAssetId(probe.source),
            .worldTransform = probe.worldTransform,
            .influenceExtent = probe.source.influenceExtent,
            .blendDistance = probe.source.blendDistance,
            .boxProjectionSize = probe.source.boxProjectionSize,
            .boxProjectionOffset = probe.source.boxProjectionOffset,
            .layerMask = probe.visibility.layerMask,
            .priority = probe.source.priority,
            .nearClip = probe.source.nearClip,
            .farClip = probe.source.farClip,
            .useBoxProjection = probe.source.useBoxProjection,
            .useHDR = probe.source.useHDR,
            .hasValidData = probe.source.hasValidData,
            .transformSourceRevision = probe.transformSourceRevision,
            .visibilityWriteVersion = probe.visibilityWriteVersion,
        });
    }

    for (const SceneECS::FrozenSceneParticle& particle : snapshot.particles)
    {
        if (!particle.sourceEntity.IsValid() ||
            particle.sourceEntity != particle.id.entity)
        {
            result.code = EcsFrozenSceneBridgeCode::SourceIdentityMismatch;
            return fail();
        }
        uint64 particleId = 0;
        if (!identityValidator.Register(particle.id,
                                        SceneECS::FrozenSceneObjectType::Particle,
                                        particleId))
        {
            return fail();
        }

        const RenderFeatureSourceIdentity expectedSource =
            MakeFeatureSourceIdentity(particle.id.sceneRuntimeId,
                                      particle.sourceEntity);
        if (particle.state.ValidateChannel(expectedSource) !=
                RenderFeatureChannelValidationCode::Valid ||
            particle.payloadRevision !=
                particle.state.header.configurationRevision)
        {
            result.code = EcsFrozenSceneBridgeCode::SourceIdentityMismatch;
            return fail();
        }

        ParticleRenderSnapshotItem state = particle.state;
        // Legacy instance/system values are intentionally discarded. One
        // feature source has exactly one generation-qualified render identity.
        state.instanceId = particleId;
        state.systemId = particleId;
        outOutput.particles.push_back({
            .id = particleId,
            .source = MakeObjectSourceIdentity(particle.id.sceneRuntimeId,
                                               particle.sourceEntity),
            .sourceEntity = particle.sourceEntity,
            .payloadRevision = particle.payloadRevision,
            .state = std::move(state),
        });
    }

    for (const SceneECS::FrozenSceneWater& water : snapshot.water)
    {
        if (!water.sourceEntity.IsValid() || water.sourceEntity != water.id.entity)
        {
            result.code = EcsFrozenSceneBridgeCode::SourceIdentityMismatch;
            return fail();
        }

        // Disabled water is a canonical absence marker, not a renderable
        // retained object. Do not assign it a RenderScene identity: omitting
        // it lets retained-scene extraction emit the corresponding removal.
        if (water.state.payloadStatus == WaterRenderSnapshotPayloadStatus::Disabled)
        {
            continue;
        }
        uint64 waterId = 0;
        if (!identityValidator.Register(water.id,
                                        SceneECS::FrozenSceneObjectType::Water,
                                        waterId))
        {
            return fail();
        }

        const RenderFeatureSourceIdentity expectedSource =
            MakeFeatureSourceIdentity(water.id.sceneRuntimeId,
                                      water.sourceEntity);
        if (!water.state.IsStructurallyValid() ||
            water.state.ValidateChannel(expectedSource) !=
                RenderFeatureChannelValidationCode::Valid ||
            water.payloadRevision != water.state.header.configurationRevision)
        {
            result.code = EcsFrozenSceneBridgeCode::SourceIdentityMismatch;
            return fail();
        }

        WaterRenderSnapshotItem state = water.state;
        state.componentId = waterId;
        outOutput.water.push_back({
            .id = waterId,
            .source = MakeObjectSourceIdentity(water.id.sceneRuntimeId,
                                               water.sourceEntity),
            .sourceEntity = water.sourceEntity,
            .payloadRevision = water.payloadRevision,
            .state = std::move(state),
        });
    }

    for (const SceneECS::FrozenSceneTerrain& terrain : snapshot.terrain)
    {
        if (!terrain.sourceEntity.IsValid() ||
            terrain.sourceEntity != terrain.id.entity)
        {
            result.code = EcsFrozenSceneBridgeCode::SourceIdentityMismatch;
            return fail();
        }
        uint64 terrainId = 0;
        if (!identityValidator.Register(terrain.id,
                                        SceneECS::FrozenSceneObjectType::Terrain,
                                        terrainId))
        {
            return fail();
        }

        const RenderFeatureSourceIdentity expectedSource =
            MakeFeatureSourceIdentity(terrain.id.sceneRuntimeId,
                                      terrain.sourceEntity);
        if (terrain.state.ValidateChannel(expectedSource) !=
                RenderFeatureChannelValidationCode::Valid ||
            terrain.payloadRevision !=
                terrain.state.header.configurationRevision)
        {
            result.code = EcsFrozenSceneBridgeCode::SourceIdentityMismatch;
            return fail();
        }

        TerrainRenderSnapshotItem state = terrain.state;
        state.componentId = terrainId;
        outOutput.terrain.push_back({
            .id = terrainId,
            .source = MakeObjectSourceIdentity(terrain.id.sceneRuntimeId,
                                               terrain.sourceEntity),
            .sourceEntity = terrain.sourceEntity,
            .payloadRevision = terrain.payloadRevision,
            .state = std::move(state),
        });
    }
    for (const SceneECS::FrozenSceneLandscape& landscape : snapshot.landscape)
    {
        if (!landscape.sourceEntity.IsValid() ||
            landscape.sourceEntity != landscape.id.entity ||
            !landscape.state.IsStructurallyValid())
        {
            result.code = EcsFrozenSceneBridgeCode::SourceIdentityMismatch;
            return fail();
        }
        uint64 landscapeId = 0;
        if (!identityValidator.Register(landscape.id,
                                        SceneECS::FrozenSceneObjectType::Landscape,
                                        landscapeId))
        {
            return fail();
        }

        const RenderFeatureSourceIdentity expectedSource =
            MakeFeatureSourceIdentity(landscape.id.sceneRuntimeId,
                                      landscape.sourceEntity);
        if (landscape.state.ValidateChannel(expectedSource) !=
                RenderFeatureChannelValidationCode::Valid ||
            landscape.payloadRevision !=
                landscape.state.header.configurationRevision)
        {
            result.code = EcsFrozenSceneBridgeCode::SourceIdentityMismatch;
            return fail();
        }

        LandscapeRenderSnapshotItem state = landscape.state;
        state.componentId = landscapeId;
        outOutput.landscape.push_back({
            .id = landscapeId,
            .source = MakeObjectSourceIdentity(landscape.id.sceneRuntimeId,
                                               landscape.sourceEntity),
            .sourceEntity = landscape.sourceEntity,
            .payloadRevision = landscape.payloadRevision,
            .state = std::move(state),
        });
    }
    for (const SceneECS::FrozenSceneVegetation& vegetation : snapshot.vegetation)
    {
        if (!vegetation.sourceEntity.IsValid() ||
            vegetation.sourceEntity != vegetation.id.entity ||
            !vegetation.state.IsStructurallyValid())
        {
            result.code = EcsFrozenSceneBridgeCode::SourceIdentityMismatch;
            return fail();
        }
        uint64 vegetationId = 0;
        if (!identityValidator.Register(vegetation.id,
                                        SceneECS::FrozenSceneObjectType::Vegetation,
                                        vegetationId))
        {
            return fail();
        }

        const RenderFeatureSourceIdentity expectedSource =
            MakeFeatureSourceIdentity(vegetation.id.sceneRuntimeId,
                                      vegetation.sourceEntity);
        if (vegetation.state.ValidateChannel(expectedSource) !=
                RenderFeatureChannelValidationCode::Valid ||
            vegetation.payloadRevision !=
                vegetation.state.header.configurationRevision)
        {
            result.code = EcsFrozenSceneBridgeCode::SourceIdentityMismatch;
            return fail();
        }

        VegetationRenderSnapshotItem state = vegetation.state;
        state.componentId = vegetationId;
        outOutput.vegetation.push_back({
            .id = vegetationId,
            .source = MakeObjectSourceIdentity(vegetation.id.sceneRuntimeId,
                                               vegetation.sourceEntity),
            .sourceEntity = vegetation.sourceEntity,
            .payloadRevision = vegetation.payloadRevision,
            .state = std::move(state),
        });
    }
    for (const SceneECS::FrozenSceneRiver& rivers : snapshot.rivers)
    {
        if (!rivers.sourceEntity.IsValid() ||
            rivers.sourceEntity != rivers.id.entity ||
            !rivers.state.IsStructurallyValid())
        {
            result.code = EcsFrozenSceneBridgeCode::SourceIdentityMismatch;
            return fail();
        }
        uint64 riversId = 0;
        if (!identityValidator.Register(rivers.id,
                                        SceneECS::FrozenSceneObjectType::River,
                                        riversId))
        {
            return fail();
        }

        const RenderFeatureSourceIdentity expectedSource =
            MakeFeatureSourceIdentity(rivers.id.sceneRuntimeId,
                                      rivers.sourceEntity);
        if (rivers.state.ValidateChannel(expectedSource) !=
                RenderFeatureChannelValidationCode::Valid ||
            rivers.payloadRevision !=
                rivers.state.header.configurationRevision)
        {
            result.code = EcsFrozenSceneBridgeCode::SourceIdentityMismatch;
            return fail();
        }

        RiverRenderSnapshotItem state = rivers.state;
        state.componentId = riversId;
        outOutput.rivers.push_back({
            .id = riversId,
            .source = MakeObjectSourceIdentity(rivers.id.sceneRuntimeId,
                                               rivers.sourceEntity),
            .sourceEntity = rivers.sourceEntity,
            .payloadRevision = rivers.payloadRevision,
            .state = std::move(state),
        });
    }

    if (snapshot.selectedCamera.has_value())
    {
        uint64 selectedCameraId = 0;
        if (!MatchesSnapshotIdentity(*snapshot.selectedCamera,
                                     snapshot.sceneRuntimeId,
                                     SceneECS::FrozenSceneObjectType::Camera) ||
            !identityValidator.IsRegistered(*snapshot.selectedCamera,
                                             selectedCameraId))
        {
            result.code = EcsFrozenSceneBridgeCode::SelectedCameraMissing;
            return fail();
        }
        outOutput.selectedCameraId = selectedCameraId;
    }

    outOutput.renderProxies.MarkComplete();
    result.primitiveCount =
        static_cast<uint32>(outOutput.renderProxies.primitives.size());
    result.lightCount = static_cast<uint32>(outOutput.renderProxies.lights.size());
    result.materialBindingCount =
        static_cast<uint32>(outOutput.materialBindings.size());
    result.cameraCount = static_cast<uint32>(outOutput.cameras.size());
    result.skyboxCount = static_cast<uint32>(outOutput.skyboxes.size());
    result.reflectionProbeCount =
        static_cast<uint32>(outOutput.reflectionProbes.size());
    result.particleCount = static_cast<uint32>(outOutput.particles.size());
    result.waterCount = static_cast<uint32>(outOutput.water.size());
    result.terrainCount = static_cast<uint32>(outOutput.terrain.size());
    result.landscapeCount = static_cast<uint32>(outOutput.landscape.size());
    result.vegetationCount = static_cast<uint32>(outOutput.vegetation.size());
    result.riversCount = static_cast<uint32>(outOutput.rivers.size());
    if (outResult != nullptr)
    {
        *outResult = result;
    }
    return true;
}
} // namespace RVX
