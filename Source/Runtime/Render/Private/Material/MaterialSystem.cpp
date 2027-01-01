/**
 * @file MaterialSystem.cpp
 * @brief MaterialSystem implementation
 */

#include "Render/Material/MaterialSystem.h"
#include "Core/Log.h"
#include "Render/GPUUploadService.h"
#include "Render/Graph/ResourceViewCache.h"
#include "Render/Material/MaterialBinder.h"
#include "Render/Material/MaterialGPUEncoding.h"
#include "Render/PipelineCache.h"
#include "Resources/FrameConstantUploadArena.h"
#include "Resources/RenderResourceRegistry.h"
#include "Resources/RenderOwnerSnapshotRetirement.h"
#include "Resources/RenderSubmissionTracker.h"
#include "RHI/RHICommandContext.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <type_traits>
#include <unordered_map>
#include <utility>

namespace RVX
{

namespace
{
    constexpr uint64 RVX_CONSTANT_BUFFER_ALIGNMENT = 256;
    constexpr uint64 RVX_MAX_MATERIAL_CONSTANTS_PER_FRAME = 8192;

    void HashCombine(size_t& seed, size_t value)
    {
        seed ^= value + 0x9e3779b9u + (seed << 6) + (seed >> 2);
    }

    constexpr uint64 FNV_OFFSET = 14695981039346656037ULL;
    constexpr uint64 FNV_PRIME = 1099511628211ULL;
    constexpr uint64 RASTER_MATERIAL_SEMANTIC_DOMAIN =
        0x5256534D41544B31ull; // "RVSMATK1"
    constexpr uint64 RASTER_MATERIAL_MISSING_ASSET_TOKEN =
        0x4D4953534D41544Cull; // "MISSMATL"
    constexpr uint64 RASTER_DEFAULT_SAMPLER_TOKEN =
        0x44454653414D504Cull; // "DEFSAMPL"
    constexpr uint64 RASTER_CLASSIFICATION_SENTINEL_TOKEN =
        0x434C415353534E54ull; // "CLAS SNT"

    void HashBindingByte(uint64& hash, uint8 value) noexcept
    {
        hash ^= value;
        hash *= FNV_PRIME;
    }

    template <typename TValue>
    void HashBindingValue(uint64& hash, TValue value) noexcept
    {
        static_assert(std::is_integral_v<TValue> || std::is_enum_v<TValue>);
        uint64 bits = 0;
        uint32 bitCount = 0;
        if constexpr (std::is_enum_v<TValue>)
        {
            using ValueType = std::underlying_type_t<TValue>;
            using UnsignedType = std::make_unsigned_t<ValueType>;
            bits = static_cast<uint64>(static_cast<UnsignedType>(value));
            bitCount = sizeof(UnsignedType) * 8U;
        }
        else
        {
            using UnsignedType = std::make_unsigned_t<TValue>;
            bits = static_cast<uint64>(static_cast<UnsignedType>(value));
            bitCount = sizeof(UnsignedType) * 8U;
        }
        for (uint32 shift = 0; shift < bitCount; shift += 8U)
        {
            HashBindingByte(hash, static_cast<uint8>(bits >> shift));
        }
    }

    void HashBindingFloat(uint64& hash, float32 value) noexcept
    {
        uint32 bits = std::bit_cast<uint32>(value);
        // GPU material semantics do not distinguish the two IEEE encodings
        // of zero. Keep the transcript key stable across either spelling.
        if ((bits & 0x7FFFFFFFu) == 0)
        {
            bits = 0;
        }
        HashBindingValue(hash, bits);
    }

    [[nodiscard]] uint64 GetRasterFallbackTextureToken(
        MaterialUploadTextureSlot slot) noexcept
    {
        switch (slot)
        {
            case MaterialUploadTextureSlot::BaseColor:
                return 0x46424B5F42415345ull;
            case MaterialUploadTextureSlot::Normal:
                return 0x46424B5F4E4F524Dull;
            case MaterialUploadTextureSlot::MetallicRoughness:
                return 0x46424B5F4D45524Full;
            case MaterialUploadTextureSlot::Occlusion:
                return 0x46424B5F4F43434Cull;
            case MaterialUploadTextureSlot::Emissive:
                return 0x46424B5F454D4953ull;
            case MaterialUploadTextureSlot::ToonRamp:
                return 0x46424B5F5452414Dull;
            case MaterialUploadTextureSlot::Transmission:
                return 0x46424B5F5452414Eull;
            case MaterialUploadTextureSlot::Thickness:
                return 0x46424B5F54484943ull;
            case MaterialUploadTextureSlot::Specular:
                return 0x46424B5F53504543ull;
            case MaterialUploadTextureSlot::SpecularColor:
                return 0x46424B5F5350434Cull;
            case MaterialUploadTextureSlot::Clearcoat:
                return 0x46424B5F434C434Full;
            case MaterialUploadTextureSlot::ClearcoatRoughness:
                return 0x46424B5F434C5255ull;
            case MaterialUploadTextureSlot::ClearcoatNormal:
                return 0x46424B5F434C4E4Dull;
        }
        return 0;
    }

    [[nodiscard]] bool HasSameSamplerPolicy(
        const MaterialUploadTextureBinding& left,
        const MaterialUploadTextureBinding& right) noexcept
    {
        return left.wrapS == right.wrapS && left.wrapT == right.wrapT &&
            left.minFilter == right.minFilter &&
            left.magFilter == right.magFilter;
    }

    [[nodiscard]] const MaterialUploadTextureBinding*
    FindMaterialTextureBinding(
        std::span<const MaterialUploadTextureBinding> bindings,
        MaterialUploadTextureSlot slot) noexcept
    {
        const auto iterator = std::find_if(
            bindings.begin(), bindings.end(),
            [slot](const MaterialUploadTextureBinding& binding)
            {
                return binding.slot == slot;
            });
        return iterator == bindings.end() ? nullptr : &*iterator;
    }

    [[nodiscard]] MaterialUploadTextureSlot GetDX11SamplerAliasSource(
        MaterialUploadTextureSlot extensionSlot) noexcept
    {
        switch (extensionSlot)
        {
            case MaterialUploadTextureSlot::Specular:
            case MaterialUploadTextureSlot::Clearcoat:
            case MaterialUploadTextureSlot::ClearcoatRoughness:
                return MaterialUploadTextureSlot::MetallicRoughness;
            case MaterialUploadTextureSlot::SpecularColor:
                return MaterialUploadTextureSlot::BaseColor;
            case MaterialUploadTextureSlot::ClearcoatNormal:
                return MaterialUploadTextureSlot::Normal;
            default:
                return MaterialUploadTextureSlot::BaseColor;
        }
    }

    [[nodiscard]] bool IsDX11AliasedExtensionSampler(
        MaterialUploadTextureSlot slot) noexcept
    {
        return slot >= MaterialUploadTextureSlot::Specular &&
            slot <= MaterialUploadTextureSlot::ClearcoatNormal;
    }

    void EncodeNormalMapFormats(MaterialGPUConstants& constants,
                                const RHITextureView* normal,
                                const RHITextureView* clearcoatNormal) noexcept
    {
        const auto setEncoding = [&constants](MaterialUploadTextureSlot slot,
                                              MaterialTextureFlags flag,
                                              const RHITextureView* view)
        {
            if (view && (constants.textureFlags & static_cast<uint32>(flag)) != 0u)
            {
                constants.uvTransforms[static_cast<size_t>(slot)].rotationUVSet.w =
                    static_cast<float>(GetMaterialNormalMapEncoding(view->GetFormat()));
            }
        };
        setEncoding(MaterialUploadTextureSlot::Normal, MaterialTextureFlags::HasNormal, normal);
        setEncoding(MaterialUploadTextureSlot::ClearcoatNormal,
                    MaterialTextureFlags::HasClearcoatNormal, clearcoatNormal);
    }

    bool SupportsDirectLayout(const RenderMaterialResourceData& data,
                              MaterialBindingOptions options = {})
    {
        const auto& descriptor = data.staticDescriptor;
        const auto& source = data.sourceData;
        const uint64 flags = (descriptor.featureMask & RVX_MATERIAL_TRANSPORT_FEATURE_MASK) >>
                             RVX_MATERIAL_TRANSPORT_FEATURE_SHIFT;
        if (!MatchesMaterialParameterLayout(descriptor.parameterLayoutHash, descriptor.featureMask) ||
            source.transport.flags != flags)
            return false;
        if (!flags)
            return true;
        std::string error;
        return data.metadataValid && !options.materialParameterTable &&
               ValidateMaterialSourceData(source, error) &&
               ValidateMaterialDescriptorSourceCompatibility(descriptor, source, error);
    }

    MaterialGPUConstantsV3 EncodeDirectConstants(
        const MaterialStaticDescriptor& descriptor, const MaterialSourceData& source,
        std::span<const MaterialUploadTextureBinding> bindings, uint32 slot,
        const RHITextureView* normal, const RHITextureView* clearcoatNormal)
    {
        MaterialGPUConstantsV3 constants;
        constants.base = MaterialBinder::ConvertToGPU(descriptor, source, bindings, slot);
        EncodeNormalMapFormats(constants.base, normal, clearcoatNormal);
        if (source.transport.flags)
            constants.transport = EncodeMaterialTransportParameters(source);
        return constants;
    }

    std::span<const std::byte> DirectConstantBytes(const MaterialGPUConstantsV3& constants)
    {
        static_assert(std::is_trivially_copyable_v<MaterialGPUConstantsV3>);
        const auto bytes = GetMaterialGPUConstantBytes(constants.transport.header[1]);
        return std::as_bytes(std::span(&constants, 1)).first(static_cast<size_t>(bytes));
    }

    void HashTransport(uint64& hash, const MaterialTransportGPUParameters& transport) noexcept
    {
        // V2 has no extension or extra hash token. Hash only shader-visible
        // values, including the canonical rotation produced by the encoder.
        if (!transport.header[1])
            return;
        HashBindingValue(hash, GetMaterialParameterLayoutHashV3());
        for (const auto value : transport.header)
            HashBindingValue(hash, value);
        for (const Vec4* vector : {&transport.grain, &transport.sheen, &transport.leaf,
                                   &transport.subsurface, &transport.fiber})
        {
            HashBindingFloat(hash, vector->x);
            HashBindingFloat(hash, vector->y);
            HashBindingFloat(hash, vector->z);
            HashBindingFloat(hash, vector->w);
        }
    }

    void HashRasterMaterialConstants(uint64& hash,
                                    MaterialGPUConstants constants) noexcept
    {
        const uint32 hasNormal = static_cast<uint32>(MaterialTextureFlags::HasNormal);
        const uint32 hasClearcoatNormal =
            static_cast<uint32>(MaterialTextureFlags::HasClearcoatNormal);
        // A disabled/omitted/fallback normal map makes normalScale
        // unobservable to the shader. Do not create transcript drift from
        // source values that were not selected for this draw.
        if ((constants.textureFlags & hasNormal) == 0)
        {
            constants.normalScale = 0.0f;
        }
        if ((constants.textureFlags & hasClearcoatNormal) == 0)
        {
            constants.clearcoatParams.z = 0.0f;
        }
        HashBindingFloat(hash, constants.baseColorFactor.x);
        HashBindingFloat(hash, constants.baseColorFactor.y);
        HashBindingFloat(hash, constants.baseColorFactor.z);
        HashBindingFloat(hash, constants.baseColorFactor.w);
        HashBindingFloat(hash, constants.metallicFactor);
        HashBindingFloat(hash, constants.roughnessFactor);
        HashBindingFloat(hash, constants.normalScale);
        HashBindingFloat(hash, constants.occlusionStrength);
        HashBindingFloat(hash, constants.emissiveColor.x);
        HashBindingFloat(hash, constants.emissiveColor.y);
        HashBindingFloat(hash, constants.emissiveColor.z);
        HashBindingFloat(hash, constants.emissiveStrength);
        HashBindingFloat(hash, constants.specularColorFactor.x);
        HashBindingFloat(hash, constants.specularColorFactor.y);
        HashBindingFloat(hash, constants.specularColorFactor.z);
        HashBindingFloat(hash, constants.specularColorFactor.w);
        HashBindingFloat(hash, constants.clearcoatParams.x);
        HashBindingFloat(hash, constants.clearcoatParams.y);
        HashBindingFloat(hash, constants.clearcoatParams.z);
        HashBindingValue(hash, constants.textureFlags);
        HashBindingValue(hash, constants.alphaMode);
        HashBindingFloat(hash, constants.alphaCutoff);
        HashBindingValue(hash, constants.workflow);
        HashBindingValue(hash, constants.doubleSided);
        HashBindingValue(hash, constants.shadingModel);
        HashBindingValue(hash, constants.blendMode);
        // A stable table slot is an addressing detail, not draw semantics.
        // Classification-table content hashes still bind this field byte for
        // byte; descriptor semantic keys must remain stable if identical
        // assets are allocated at different slots.
        HashBindingFloat(hash, constants.toonBands);
        HashBindingFloat(hash, constants.toonSpecularThreshold);
        HashBindingFloat(hash, constants.toonRimStrength);
        HashBindingFloat(hash, constants.toonOutlineWidth);
        HashBindingFloat(hash, constants.toonShadowTint.x);
        HashBindingFloat(hash, constants.toonShadowTint.y);
        HashBindingFloat(hash, constants.toonShadowTint.z);
        HashBindingFloat(hash, constants.thinTransmissionParams.x);
        HashBindingFloat(hash, constants.thinTransmissionParams.y);
        HashBindingFloat(hash, constants.thinTransmissionParams.z);
        HashBindingFloat(hash, constants.thinTransmissionParams.w);
        HashBindingFloat(hash, constants.attenuationColor.x);
        HashBindingFloat(hash, constants.attenuationColor.y);
        HashBindingFloat(hash, constants.attenuationColor.z);
        const MaterialGPUUVTransform identityTransform{};
        for (uint32 slot = 0;
             slot < static_cast<uint32>(constants.uvTransforms.size());
             ++slot)
        {
            HashBindingValue(hash, slot);
            const uint32 textureFlag = 1u << slot;
            const MaterialGPUUVTransform& transform =
                (constants.textureFlags & textureFlag) != 0u
                    ? constants.uvTransforms[slot]
                    : identityTransform;
            HashBindingFloat(hash, transform.scaleOffset.x);
            HashBindingFloat(hash, transform.scaleOffset.y);
            HashBindingFloat(hash, transform.scaleOffset.z);
            HashBindingFloat(hash, transform.scaleOffset.w);
            HashBindingFloat(hash, transform.rotationUVSet.x);
            HashBindingFloat(hash, transform.rotationUVSet.y);
            HashBindingFloat(hash, transform.rotationUVSet.z);
            HashBindingFloat(hash, transform.rotationUVSet.w);
        }
    }

    void HashMaterialTableRowEvidence(
        uint64& hash,
        const MaterialParameterTableRowEvidence& evidence) noexcept
    {
        HashBindingValue(hash, evidence.stableSlot);
        HashBindingValue(hash, static_cast<uint8>(evidence.isAsset ? 1u : 0u));
        HashBindingValue(hash, evidence.shadingModel);
        HashBindingValue(hash, evidence.programFamilyHash);
        HashBindingValue(hash, evidence.parameterLayoutHash);
        HashBindingFloat(hash, evidence.toonBands);
        HashBindingFloat(hash, evidence.toonSpecularThreshold);
        HashBindingFloat(hash, evidence.toonRimStrength);
        HashBindingFloat(hash, evidence.toonOutlineWidth);
        HashBindingFloat(hash, evidence.toonShadowTint.x);
        HashBindingFloat(hash, evidence.toonShadowTint.y);
        HashBindingFloat(hash, evidence.toonShadowTint.z);
        HashBindingValue(
            hash,
            static_cast<uint8>(evidence.toonParametersValid ? 1u : 0u));
    }

    [[nodiscard]] MaterialParameterTableRowEvidence
    MakeDefaultMaterialTableRowEvidence(uint32 stableSlot) noexcept
    {
        MaterialParameterTableRowEvidence evidence;
        evidence.stableSlot = stableSlot;
        evidence.isAsset = false;
        evidence.shadingModel = MaterialShadingModel::StandardLit;
        evidence.programFamilyHash = GetMaterialProgramFamilyValueIdentity(
            GetMaterialProgramFamily(MaterialShadingModel::StandardLit));
        evidence.parameterLayoutHash = GetMaterialParameterLayoutHashV2();
        return evidence;
    }

    [[nodiscard]] MaterialParameterTableRowEvidence
    MakeMaterialTableRowEvidence(uint32 stableSlot,
                                 const MaterialStaticDescriptor& descriptor,
                                 const MaterialSourceData& source) noexcept
    {
        MaterialParameterTableRowEvidence evidence;
        evidence.stableSlot = stableSlot;
        evidence.isAsset = true;
        evidence.shadingModel = descriptor.shadingModel;
        evidence.programFamilyHash = GetMaterialProgramFamilyValueIdentity(
            descriptor.programFamily);
        evidence.parameterLayoutHash = descriptor.parameterLayoutHash;
        if (descriptor.shadingModel == MaterialShadingModel::ToonLit)
        {
            evidence.toonBands = source.toonBands;
            evidence.toonSpecularThreshold = source.toonSpecularThreshold;
            evidence.toonRimStrength = source.toonRimStrength;
            evidence.toonOutlineWidth = source.toonOutlineWidth;
            evidence.toonShadowTint = source.toonShadowTint;
            std::string validationError;
            evidence.toonParametersValid =
                ValidateMaterialSourceData(source, validationError);
        }
        return evidence;
    }

    uint64 CalculateMaterialTableContentHash(
        const std::vector<MaterialGPUConstants>& table,
        const std::vector<uint64>& semanticKeys,
        const std::vector<MaterialParameterTableRowEvidence>& rowEvidence) noexcept
    {
        if (table.empty() || table.size() != semanticKeys.size() ||
            table.size() != rowEvidence.size())
        {
            return 0;
        }

        uint64 hash = FNV_OFFSET;
        HashBindingValue(hash, RVX_MATERIAL_PARAMETER_TABLE_SCHEMA_VERSION);
        HashBindingValue(hash, static_cast<uint64>(sizeof(MaterialGPUConstants)));
        HashBindingValue(hash, static_cast<uint64>(table.size()));
        for (size_t index = 0; index < table.size(); ++index)
        {
            const auto* bytes = reinterpret_cast<const uint8*>(&table[index]);
            for (size_t byteIndex = 0; byteIndex < sizeof(MaterialGPUConstants);
                 ++byteIndex)
            {
                HashBindingByte(hash, bytes[byteIndex]);
            }
            HashBindingValue(hash, static_cast<uint64>(index));
            HashBindingValue(hash, semanticKeys[index]);
            HashMaterialTableRowEvidence(hash, rowEvidence[index]);
        }
        return hash == 0 ? 1 : hash;
    }

    void SetSuccessfulMaterialBindingIdentity(
        MaterialBindingResult& result,
        RenderResourceHandle material,
        uint64 contentRevision) noexcept
    {
        if (result.IsDrawable() && material.IsValid() && contentRevision != 0)
        {
            result.material = material;
            result.contentRevision = contentRevision;
        }
    }
} // namespace

uint64 GetMaterialProgramFamilyValueIdentity(
    std::string_view programFamily) noexcept
{
    if (programFamily.empty())
    {
        return 0;
    }

    uint64 hash = FNV_OFFSET;
    for (const char character : programFamily)
    {
        HashBindingByte(hash, static_cast<uint8>(character));
    }
    return hash == 0 ? 1 : hash;
}

struct MaterialSystem::TransparentSnapshotCache
{
    struct Entry
    {
        MaterialDescriptorKey descriptor;
        MaterialGPUConstantsV3 constants{};
        uint64 stride = 0;
        uint64 registryRevision = 0;
        MaterialBindingSnapshot snapshot;
        bool used = false;
    };

    using Entries = std::unordered_map<RenderResourceHandle, Entry, RenderResourceHandleHash>;
    std::array<Entries, 2> variants;
    bool submitted = false;

    void BeginFrame()
    {
        for (auto& entries : variants)
        {
            std::erase_if(entries, [this](const auto& item)
            {
                return !submitted || !item.second.used;
            });
            for (auto& item : entries)
                item.second.used = false;
        }
        submitted = false;
    }
};

struct MaterialSystem::ClassificationRows
{
    uint64 registryRevision = 0;
    std::vector<RenderResourceHandle> slots;
    std::vector<MaterialGPUConstants> constants;
    std::vector<uint64> semanticKeys;
    std::vector<MaterialParameterTableRowEvidence> evidence;
    uint64 contentHash = 0;
};

MaterialSystem::MaterialSystem() = default;

MaterialSystem::~MaterialSystem()
{
    Shutdown();
}

bool MaterialSystem::Initialize(IRHIDevice* device,
                                RHIDescriptorSetLayout* materialSetLayout,
                                RenderResourceRegistry* resourceRegistry,
                                ResourceViewCache* resourceViewCache)
{
    if (m_initialized)
    {
        RVX_CORE_WARN("MaterialSystem already initialized");
        return true;
    }

    if (!device || !resourceRegistry || !materialSetLayout)
    {
        RVX_CORE_ERROR("MaterialSystem: Invalid initialization parameters");
        return false;
    }

    m_device = device;
    m_resourceRegistry = resourceRegistry;
    m_resourceViewCache = resourceViewCache;
    m_materialSetLayout = materialSetLayout;

    if (!CreateConstantBuffer())
    {
        RVX_CORE_ERROR("MaterialSystem: Failed to create material constant buffer");
        return false;
    }

    if (!CreateDefaultResources())
    {
        RVX_CORE_ERROR("MaterialSystem: Failed to create default material resources");
        return false;
    }

    ResolvedMaterialTextures defaultTextures;
    defaultTextures.baseColor = m_defaultWhiteTextureView.Get();
    defaultTextures.normal = m_defaultNormalTextureView.Get();
    defaultTextures.metallicRoughness = m_defaultWhiteTextureView.Get();
    defaultTextures.occlusion = m_defaultWhiteTextureView.Get();
    defaultTextures.emissive = m_defaultBlackTextureView.Get();
    defaultTextures.toonRamp = m_defaultWhiteTextureView.Get();
    defaultTextures.transmission = m_defaultWhiteTextureView.Get();
    defaultTextures.thickness = m_defaultWhiteTextureView.Get();
    defaultTextures.specular = m_defaultWhiteTextureView.Get();
    defaultTextures.specularColor = m_defaultWhiteTextureView.Get();
    defaultTextures.clearcoat = m_defaultWhiteTextureView.Get();
    defaultTextures.clearcoatRoughness = m_defaultWhiteTextureView.Get();
    defaultTextures.clearcoatNormal = m_defaultNormalTextureView.Get();
    defaultTextures.baseColorSampler = m_defaultSampler.Get();
    defaultTextures.normalSampler = m_defaultSampler.Get();
    defaultTextures.metallicRoughnessSampler = m_defaultSampler.Get();
    defaultTextures.occlusionSampler = m_defaultSampler.Get();
    defaultTextures.emissiveSampler = m_defaultSampler.Get();
    defaultTextures.toonRampSampler = m_defaultSampler.Get();
    defaultTextures.transmissionSampler = m_defaultSampler.Get();
    defaultTextures.thicknessSampler = m_defaultSampler.Get();
    defaultTextures.specularSampler = m_defaultSampler.Get();
    defaultTextures.specularColorSampler = m_defaultSampler.Get();
    defaultTextures.clearcoatSampler = m_defaultSampler.Get();
    defaultTextures.clearcoatRoughnessSampler = m_defaultSampler.Get();
    defaultTextures.clearcoatNormalSampler = m_defaultSampler.Get();
    defaultTextures.materialParameterTable =
        m_defaultMaterialParameterTable.Get();

    m_defaultMaterialSet = CreateMaterialDescriptorSet(
        defaultTextures, m_materialConstantBuffer.Get());
    if (!m_defaultMaterialSet)
    {
        RVX_CORE_ERROR("MaterialSystem: Failed to create default material descriptor set");
        return false;
    }

    m_initialized = true;
    RVX_CORE_DEBUG("MaterialSystem initialized");
    return true;
}

void MaterialSystem::Shutdown()
{
    if (!m_initialized)
        return;

    ++m_bindingBatchEpoch;
    m_transparentSnapshots.reset();
    m_transparentRecordingActive = false;
    m_materialDescriptorCache.clear();
    m_pageDescriptorState = PageDescriptorState::Standalone;
    m_hasMaterialTracker = false;
    m_pageRecording = 0;
    m_semanticDescriptorStates.clear();
    m_classificationRows.reset();
    m_pendingOwnerRetirements.clear();
    m_defaultMaterialSet.Reset();
    m_defaultSampler.Reset();
    m_defaultWhiteTextureView.Reset();
    m_defaultNormalTextureView.Reset();
    m_defaultBlackTextureView.Reset();
    m_defaultWhiteTexture.Reset();
    m_defaultNormalTexture.Reset();
    m_defaultBlackTexture.Reset();
    m_materialConstantBuffer.Reset();
    m_defaultMaterialParameterTable.Reset();
    if (m_materialConstantUploadArena)
    {
        m_materialConstantUploadArena->Shutdown();
        m_materialConstantUploadArena.reset();
    }
    m_materialSetLayout = nullptr;
    m_resourceViewCache = nullptr;
    m_resourceRegistry = nullptr;
    m_device = nullptr;
    m_initialized = false;

    RVX_CORE_DEBUG("MaterialSystem shutdown");
}

void MaterialSystem::BeginFrame()
{
    ++m_bindingBatchEpoch;
    m_transparentRecordingActive = true;
    if (m_transparentSnapshots)
        m_transparentSnapshots->BeginFrame();
    m_materialConstantCursor = 0;
    m_currentMaterialConstantOffset = 0;
    m_lastSharedBinding.reset();
    m_lastBindingResult = {};

    if (m_materialConstantUploadArena)
        m_materialConstantUploadArena->PollCompletions();
    ++m_pageRecording;
    const bool tracked = m_hasMaterialTracker && m_device &&
        m_device->QueryRuntimeStatus() == RHIDeviceRuntimeStatus::Ready;
    PrunePageDescriptors(tracked && m_pageDescriptorState == PageDescriptorState::Submitted);
    m_pageDescriptorState = tracked ? PageDescriptorState::Recording : PageDescriptorState::Standalone;
}

void MaterialSystem::RetireDescriptorEntry(MaterialDescriptorCacheEntry& entry)
{
    QueueRenderOwnerRetirement(entry.descriptorSet, m_pendingOwnerRetirements);
    for (auto& sampler : entry.samplers)
        QueueRenderOwnerRetirement(sampler, m_pendingOwnerRetirements);
    QueueRenderOwnerRetirement(entry.materialParameterTable, m_pendingOwnerRetirements);
    QueueRenderOwnerRetirement(entry.pageOwners, m_pendingOwnerRetirements);
}

void MaterialSystem::PrunePageDescriptors(bool keepSubmitted)
{
    // Age limits retained memory only. The upload arena independently checks
    // the exact GPU completion token before it can allocate this page again.
    constexpr uint64 MaxIdleRecordings = 4;
    for (auto it = m_materialDescriptorCache.begin();
         it != m_materialDescriptorCache.end();)
    {
        MaterialDescriptorCacheEntry& entry = it->second;
        if (keepSubmitted && entry.pageOwners &&
            m_pageRecording - entry.pageOwners->lastRecording <= MaxIdleRecordings &&
            entry.pageOwners->registryRevision == m_resourceRegistry->GetContentRevision() &&
            m_resourceViewCache && m_resourceViewCache->IsInitialized() &&
            it->first.viewGeneration == m_resourceViewCache->GetGeneration())
        {
            ++it;
            continue;
        }
        RetireDescriptorEntry(entry);
        it = m_materialDescriptorCache.erase(it);
    }
}

void MaterialSystem::RetireOwnerSnapshots(
    const GPUCompletionToken& completion,
    RenderRetirementQueue& retirement)
{
    FlushRenderOwnerRetirements(
        m_pendingOwnerRetirements, completion, retirement);
}

void MaterialSystem::SetMaterialConstantSubmissionTracker(
    RenderSubmissionTracker* tracker) noexcept
{
    ++m_bindingBatchEpoch;
    m_hasMaterialTracker = tracker != nullptr;
    m_pageDescriptorState = PageDescriptorState::Invalidated;
    m_transparentRecordingActive = false;
    m_transparentSnapshots.reset();
    if (m_materialConstantUploadArena)
    {
        m_materialConstantUploadArena->SetSubmissionTracker(tracker);
    }
}

bool MaterialSystem::NotifyMaterialConstantSubmission(
    const GPUCompletionToken& completion) noexcept
{
    ++m_bindingBatchEpoch;
    m_transparentRecordingActive = false;
    const bool accepted = !m_materialConstantUploadArena ||
        m_materialConstantUploadArena->NotifySubmission(completion);
    m_pageDescriptorState = accepted && m_pageDescriptorState == PageDescriptorState::Recording
        ? PageDescriptorState::Submitted : PageDescriptorState::Invalidated;
    if (m_pageDescriptorState == PageDescriptorState::Submitted)
        m_lastSubmittedBatchEpoch = m_bindingBatchEpoch - 1;
    if (!accepted)
        m_transparentSnapshots.reset();
    else if (m_transparentSnapshots)
        m_transparentSnapshots->submitted = true;
    return accepted;
}

void MaterialSystem::ReleaseUnsubmittedMaterialConstants() noexcept
{
    ++m_bindingBatchEpoch;
    m_pageDescriptorState = PageDescriptorState::Invalidated;
    m_transparentRecordingActive = false;
    m_transparentSnapshots.reset();
    if (m_materialConstantUploadArena)
    {
        m_materialConstantUploadArena->ReleaseUnsubmittedFrame();
    }
}

void MaterialSystem::QueueMaterialDescriptorCacheRetirement()
{
    m_transparentSnapshots.reset();
    for (auto& [key, entry] : m_materialDescriptorCache)
    {
        static_cast<void>(key);
        RetireDescriptorEntry(entry);
    }
    m_materialDescriptorCache.clear();
}

MaterialInstanceBindingKey MaterialSystem::ResolveInstanceBindingKey(
    RenderResourceHandle material) const noexcept
{
    MaterialInstanceBindingKey result;
    const RenderMaterialResourceData* materialData =
        m_resourceRegistry ? m_resourceRegistry->ResolveMaterial(material)
                           : nullptr;
    if (!material.IsValid() || material.slot >= RVX_MAX_MATERIAL_CONSTANTS_PER_FRAME ||
        materialData == nullptr || !materialData->metadataValid ||
        materialData->sourceData.transport.flags != 0 ||
        materialData->staticDescriptor.parameterLayoutHash != GetMaterialParameterLayoutHashV2() ||
        (materialData->staticDescriptor.featureMask & ~RVX_MATERIAL_FEATURE_MASK_V2) != 0 ||
        materialData->sourceData.alphaMode != MaterialSourceAlphaMode::Opaque ||
        materialData->samplers.size() != materialData->textureBindings.size())
    {
        return result;
    }

    std::vector<MaterialUploadTextureBinding> bindings =
        materialData->textureBindings;
    std::sort(bindings.begin(), bindings.end(),
        [](const MaterialUploadTextureBinding& lhs,
           const MaterialUploadTextureBinding& rhs)
        {
            return static_cast<uint8>(lhs.slot) < static_cast<uint8>(rhs.slot);
        });

    uint64 hash = FNV_OFFSET;
    HashBindingValue(hash, static_cast<uint32>(bindings.size()));
    MaterialUploadTextureSlot previousSlot = MaterialUploadTextureSlot::BaseColor;
    bool hasPrevious = false;
    for (const MaterialUploadTextureBinding& binding : bindings)
    {
        if (binding.isDefaultFallback || !binding.texture.IsValid() ||
            (hasPrevious && binding.slot == previousSlot))
        {
            return {};
        }
        previousSlot = binding.slot;
        hasPrevious = true;
        const AssetId textureAssetId =
            m_resourceRegistry->GetExactAssetId(binding.texture);
        if (!textureAssetId.IsValid())
        {
            return {};
        }
        HashBindingValue(hash, binding.slot);
        HashBindingValue(hash, textureAssetId.value);
        HashBindingValue(hash, binding.uvSet);
        HashBindingFloat(hash, binding.offset.x);
        HashBindingFloat(hash, binding.offset.y);
        HashBindingFloat(hash, binding.scale.x);
        HashBindingFloat(hash, binding.scale.y);
        HashBindingFloat(hash, binding.rotation);
        HashBindingValue(hash, binding.wrapS);
        HashBindingValue(hash, binding.wrapT);
        HashBindingValue(hash, binding.minFilter);
        HashBindingValue(hash, binding.magFilter);
    }

    result.textureBindingHash = hash;
    result.parameterTableCompatible = true;
    return result;
}

bool MaterialSystem::ResolveSurfacePipelinePolicy(
    RenderResourceHandle material,
    MaterialCullMode& outCullMode,
    MaterialShadowPolicy& outShadowPolicy,
    bool& outRequiresUV1) const noexcept
{
    SurfacePathEligibility ignoredEligibility =
        SurfacePathEligibility::Unsupported;
    return ResolveSurfacePipelinePolicy(material,
                                        outCullMode,
                                        outShadowPolicy,
                                        outRequiresUV1,
                                        ignoredEligibility);
}

bool MaterialSystem::ResolveSurfacePipelinePolicy(
    RenderResourceHandle material,
    MaterialCullMode& outCullMode,
    MaterialShadowPolicy& outShadowPolicy,
    bool& outRequiresUV1,
    SurfacePathEligibility& outSurfacePathEligibility) const noexcept
{
    MaterialBlendMode ignoredBlendMode = MaterialBlendMode::Opaque;
    MaterialShadingModel ignoredShadingModel = MaterialShadingModel::StandardLit;
    int32 ignoredSortPriority = 0;
    return ResolveSurfacePipelinePolicy(material,
                                        outCullMode,
                                        outShadowPolicy,
                                        outRequiresUV1,
                                        outSurfacePathEligibility,
                                        ignoredBlendMode,
                                        ignoredShadingModel,
                                        ignoredSortPriority);
}

bool MaterialSystem::ResolveSurfacePipelinePolicy(
    RenderResourceHandle material,
    MaterialCullMode& outCullMode,
    MaterialShadowPolicy& outShadowPolicy,
    bool& outRequiresUV1,
    SurfacePathEligibility& outSurfacePathEligibility,
    MaterialBlendMode& outBlendMode,
    MaterialShadingModel& outShadingModel,
    int32& outSortPriority,
    bool* outMaterialTransport) const noexcept
{
    if (outMaterialTransport)
        *outMaterialTransport = false;
    outCullMode = MaterialCullMode::Back;
    outShadowPolicy = MaterialShadowPolicy::CastAndReceive;
    outRequiresUV1 = false;
    outSurfacePathEligibility = SurfacePathEligibility::Unsupported;
    outBlendMode = MaterialBlendMode::Opaque;
    outShadingModel = MaterialShadingModel::StandardLit;
    outSortPriority = 0;
    if (!material.IsValid() || m_resourceRegistry == nullptr)
    {
        return false;
    }

    const RenderMaterialResourceData* materialData =
        m_resourceRegistry->ResolveMaterial(material);
    if (materialData == nullptr || !materialData->metadataValid)
    {
        return false;
    }
    std::string compactSamplerPolicyError;
    if (!ValidateCompactMaterialSamplerPolicies(
            materialData->textureBindings,
            compactSamplerPolicyError))
    {
        return false;
    }

    const MaterialStaticDescriptor& descriptor =
        materialData->staticDescriptor;
    const SurfacePathEligibility surfacePathEligibility =
        ClassifySurfacePathEligibility(descriptor);
    if (surfacePathEligibility == SurfacePathEligibility::Unsupported)
    {
        return false;
    }
    const bool opaqueOrMasked =
        descriptor.blendMode == MaterialBlendMode::Opaque ||
        descriptor.blendMode == MaterialBlendMode::Masked;
    const bool translucent = !opaqueOrMasked;
    bool implementedMaterial = false;
    switch (descriptor.shadingModel)
    {
        case MaterialShadingModel::StandardLit:
            implementedMaterial = opaqueOrMasked ||
                descriptor.blendMode == MaterialBlendMode::AlphaBlend ||
                descriptor.blendMode == MaterialBlendMode::Premultiplied;
            break;
        case MaterialShadingModel::Unlit:
            implementedMaterial = opaqueOrMasked ||
                descriptor.blendMode == MaterialBlendMode::AlphaBlend ||
                descriptor.blendMode == MaterialBlendMode::Premultiplied ||
                descriptor.blendMode == MaterialBlendMode::Additive;
            break;
        case MaterialShadingModel::ThinTransmission:
            implementedMaterial = !opaqueOrMasked &&
                (descriptor.blendMode == MaterialBlendMode::AlphaBlend ||
                 descriptor.blendMode == MaterialBlendMode::Premultiplied);
            break;
        case MaterialShadingModel::ToonLit:
            // GFX15 deliberately does not widen ToonLit to translucency.
            implementedMaterial = opaqueOrMasked;
            break;
    }
    const bool implementedPhase = opaqueOrMasked
        ? descriptor.translucencyPhase == MaterialTranslucencyPhase::Opaque
        : descriptor.translucencyPhase == MaterialTranslucencyPhase::Standard;
    if (descriptor.domain != MaterialDomain::Surface ||
        !implementedMaterial ||
        !implementedPhase ||
        ((descriptor.shadingModel == MaterialShadingModel::StandardLit ||
          descriptor.shadingModel == MaterialShadingModel::ToonLit) &&
         materialData->sourceData.workflow !=
             MaterialSourceWorkflow::MetallicRoughness) ||
        (translucent && MaterialShadowPolicyCasts(descriptor.shadowPolicy)) ||
        (descriptor.shadingModel == MaterialShadingModel::ToonLit &&
         (descriptor.featureMask &
          (1ull << static_cast<uint8>(MaterialTextureSlot::ToonRamp))) != 0) ||
        descriptor.programFamily !=
            GetMaterialProgramFamily(descriptor.shadingModel) ||
        !SupportsDirectLayout(*materialData))
    {
        // GFX15 supports the explicit raster translucency matrix only:
        // StandardLit Alpha/Premultiplied, Unlit Alpha/Premultiplied/Additive,
        // and ThinTransmission Alpha/Premultiplied. After-tone-map materials,
        // Toon translucency, StandardLit additive, Thin additive, and every
        // transparent shadow caster remain fail-closed.
        return false;
    }

    switch (descriptor.cullMode)
    {
        case MaterialCullMode::Back:
        case MaterialCullMode::NoCull:
            outCullMode = descriptor.cullMode;
            break;
        default:
            return false;
    }
    switch (descriptor.shadowPolicy)
    {
        case MaterialShadowPolicy::None:
        case MaterialShadowPolicy::Cast:
        case MaterialShadowPolicy::Receive:
        case MaterialShadowPolicy::CastAndReceive:
            outShadowPolicy = descriptor.shadowPolicy;
            break;
        default:
            return false;
    }

    for (const MaterialUploadTextureBinding& binding :
         materialData->textureBindings)
    {
        const uint64 featureBit =
            1ull << static_cast<uint32>(binding.slot);
        // Pipeline vertex requirements must represent the texture bindings
        // that the shader can actually sample. Default semantic resources and
        // descriptor-disabled slots resolve to an identity texture and do not
        // require an authored secondary UV stream.
        if (binding.isDefaultFallback || !binding.texture.IsValid() ||
            (descriptor.featureMask & featureBit) == 0)
        {
            continue;
        }
        if (binding.uvSet < 0 || binding.uvSet > 1)
        {
            return false;
        }
        outRequiresUV1 = outRequiresUV1 || binding.uvSet == 1;
    }
    outSurfacePathEligibility = surfacePathEligibility;
    outBlendMode = descriptor.blendMode;
    outShadingModel = descriptor.shadingModel;
    outSortPriority = descriptor.sortPriority;
    if (outMaterialTransport)
        *outMaterialTransport = (descriptor.featureMask & RVX_MATERIAL_TRANSPORT_FEATURE_MASK) != 0;
    return true;
}

bool MaterialSystem::CreateMaterialParameterTableSnapshot(
    std::span<const MaterialParameterTableEntryRequest> requests,
    ResourceViewCache* viewCache,
    MaterialParameterTableSnapshot& outSnapshot)
{
    outSnapshot = {};
    if (!m_initialized || !m_device || !m_resourceRegistry || requests.empty())
    {
        return false;
    }

    ResourceViewCache* const resolvedViewCache = viewCache
        ? viewCache : m_resourceViewCache;

    struct UniqueRequest
    {
        RenderResourceHandle material;
        bool allowNormalMap = true;
    };
    std::unordered_map<uint32, UniqueRequest> unique;
    uint32 maxSlot = 0;
    for (const MaterialParameterTableEntryRequest& request : requests)
    {
        if (!request.material.IsValid() ||
            request.material.slot >= RVX_MAX_MATERIAL_CONSTANTS_PER_FRAME)
        {
            return false;
        }
        const auto [it, inserted] = unique.emplace(
            request.material.slot,
            UniqueRequest{request.material, request.allowNormalMap});
        if (!inserted &&
            (it->second.material.generation != request.material.generation ||
             it->second.allowNormalMap != request.allowNormalMap))
        {
            return false;
        }
        maxSlot = std::max(maxSlot, request.material.slot);
    }

    std::vector<MaterialGPUConstants> table(
        static_cast<size_t>(maxSlot) + 1U);
    for (uint32 slot = 0; slot <= maxSlot; ++slot)
    {
        table[slot] = MaterialBinder::ConvertToGPU(
            MaterialStaticDescriptor{}, MaterialSourceData{}, {}, slot);
    }
    std::vector<uint64> rasterMaterialSemanticKeysBySlot(table.size(), 0);
    std::vector<MaterialParameterTableBindingEvidence>
        resolvedRasterBindingEvidence;
    resolvedRasterBindingEvidence.reserve(unique.size());
    std::vector<MaterialParameterTableRowEvidence> rowEvidence;
    rowEvidence.reserve(table.size());
    for (uint32 slot = 0; slot < table.size(); ++slot)
    {
        rowEvidence.emplace_back(MakeDefaultMaterialTableRowEvidence(slot));
    }
    for (const auto& [slot, request] : unique)
    {
        const RenderMaterialResourceData* materialData =
            m_resourceRegistry->ResolveMaterial(request.material);
        if (materialData == nullptr || !materialData->metadataValid ||
            !ResolveInstanceBindingKey(request.material).parameterTableCompatible)
        {
            return false;
        }
        MaterialBindingOptions options;
        options.allowNormalMap = request.allowNormalMap;
        const ResolvedMaterialTextures textures = ResolveMaterialTextures(
            request.material, resolvedViewCache, options);
        if (textures.usedFallback)
        {
            return false;
        }
        MaterialSourceData source = materialData->sourceData;
        source.textureFlags = textures.textureFlags;
        MaterialGPUConstants constants = MaterialBinder::ConvertToGPU(
            materialData->staticDescriptor,
            source,
            textures.textureBindings,
            request.material.slot);
        EncodeNormalMapFormats(constants, textures.normal, textures.clearcoatNormal);
        const uint64 semanticKey = BuildSemanticDescriptorContentKey(
            request.material, constants, textures.textureEntries);
        const uint64 contentRevision =
            m_resourceRegistry->GetContentRevision(request.material);
        if (semanticKey == 0 || contentRevision == 0)
        {
            return false;
        }
        table[slot] = constants;
        rasterMaterialSemanticKeysBySlot[slot] = semanticKey;
        rowEvidence[slot] = MakeMaterialTableRowEvidence(
            slot, materialData->staticDescriptor, materialData->sourceData);
        MaterialParameterTableBindingEvidence evidence;
        evidence.material = request.material;
        evidence.contentRevision = contentRevision;
        evidence.descriptorContentKey = semanticKey;
        evidence.textureEntries = textures.textureEntries;
        evidence.parameterLayoutHash =
            materialData->staticDescriptor.parameterLayoutHash;
        evidence.featureMask = materialData->staticDescriptor.featureMask;
        evidence.shadingModel = materialData->staticDescriptor.shadingModel;
        evidence.blendMode = materialData->staticDescriptor.blendMode;
        evidence.surfacePathEligibility =
            ClassifySurfacePathEligibility(materialData->staticDescriptor);
        evidence.fallbackUsed = textures.usedFallback;
        resolvedRasterBindingEvidence.emplace_back(std::move(evidence));
    }

    RHIBufferDesc desc;
    desc.size = static_cast<uint64>(table.size()) *
                sizeof(MaterialGPUConstants);
    desc.usage = RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource;
    desc.memoryType = RHIMemoryType::Upload;
    desc.stride = sizeof(MaterialGPUConstants);
    desc.debugName = "MaterialParameterTable";
    RHIBufferRef buffer = m_device->CreateBuffer(desc);
    void* mapped = buffer ? buffer->Map() : nullptr;
    if (mapped == nullptr)
    {
        return false;
    }
    std::memcpy(mapped, table.data(), static_cast<size_t>(desc.size));
    if (!buffer->CommitMappedWrite())
    {
        return false;
    }

    std::sort(
        resolvedRasterBindingEvidence.begin(),
        resolvedRasterBindingEvidence.end(),
        [](const MaterialParameterTableBindingEvidence& lhs,
           const MaterialParameterTableBindingEvidence& rhs)
        {
            return lhs.material < rhs.material;
        });
    for (MaterialParameterTableBindingEvidence& evidence :
         resolvedRasterBindingEvidence)
    {
        evidence.descriptorRevision = ResolveSemanticDescriptorRevision(
            evidence.material, evidence.descriptorContentKey);
        if (!evidence.IsValid())
        {
            return false;
        }
    }

    outSnapshot.buffer = std::move(buffer);
    outSnapshot.schemaVersion = RVX_MATERIAL_PARAMETER_TABLE_SCHEMA_VERSION;
    outSnapshot.stride = sizeof(MaterialGPUConstants);
    outSnapshot.slotCount = static_cast<uint32>(table.size());
    outSnapshot.materialCount = static_cast<uint32>(unique.size());
    outSnapshot.rasterMaterialSemanticKeysBySlot =
        std::move(rasterMaterialSemanticKeysBySlot);
    outSnapshot.valueOnlyRowEvidence = std::move(rowEvidence);
    outSnapshot.containsResolvedRasterBindingEvidence = true;
    outSnapshot.resolvedRasterBindingEvidence =
        std::move(resolvedRasterBindingEvidence);
    outSnapshot.contentHash = CalculateMaterialTableContentHash(
        table,
        outSnapshot.rasterMaterialSemanticKeysBySlot,
        outSnapshot.valueOnlyRowEvidence);
    return outSnapshot.IsValid();
}

bool MaterialSystem::CreateMaterialClassificationTableSnapshot(
    std::span<const RenderResourceHandle> materials,
    MaterialParameterTableSnapshot& outSnapshot) const
{
    outSnapshot = {};
    if (!m_initialized || !m_device || !m_resourceRegistry)
    {
        return false;
    }

    // Classifications are independent of draw order and multiplicity. Slot zero
    // is reserved for the empty-scene sentinel; every other hole stays default.
    uint32 maxSlot = 0;
    for (const auto material : materials)
    {
        if (!material.IsValid() || material.slot >= RVX_MAX_MATERIAL_CONSTANTS_PER_FRAME)
            return false;
        maxSlot = std::max(maxSlot, material.slot);
    }
    std::vector<RenderResourceHandle> slots(static_cast<size_t>(maxSlot) + 1u);
    uint32 uniqueCount = 0;
    for (const auto material : materials)
    {
        auto& slot = slots[material.slot];
        if (slot.IsValid() && slot != material)
            return false;
        if (!slot.IsValid())
        {
            slot = material;
            ++uniqueCount;
        }
    }
    const bool usesDefaultClassificationSentinel = materials.empty();
    // The registry increments its owner-wide revision on commit, release and
    // reinitialization. Even unchanged slots may now refer to new material data.
    const uint64 revision = m_resourceRegistry->GetContentRevision();
    if (!m_classificationRows || m_classificationRows->registryRevision != revision ||
        m_classificationRows->slots != slots)
    {
        auto rows = std::make_unique<ClassificationRows>();
        rows->registryRevision = revision;
        rows->slots = std::move(slots);
        rows->constants.resize(rows->slots.size());
        rows->semanticKeys.resize(rows->slots.size());
        rows->evidence.reserve(rows->slots.size());
        for (uint32 slot = 0; slot < rows->slots.size(); ++slot)
        {
            const auto material = rows->slots[slot];
            if (!material.IsValid())
            {
                rows->constants[slot] = MaterialBinder::ConvertToGPU(
                    MaterialStaticDescriptor{}, MaterialSourceData{}, {}, slot);
                rows->evidence.emplace_back(MakeDefaultMaterialTableRowEvidence(slot));
                continue;
            }
            const auto* data = m_resourceRegistry->ResolveMaterial(material);
            if (!data || !data->metadataValid || !SupportsDirectLayout(*data))
                return false;
            // The global classification table exposes only the V2 prefix.
            // V3 shading always consumes the independent direct constant buffer.
            rows->constants[slot] = MaterialBinder::ConvertToGPU(
                data->staticDescriptor, data->sourceData, {}, slot);
            rows->semanticKeys[slot] = BuildMaterialClassificationSemanticKey(
                material, rows->constants[slot], data->sourceData);
            if (rows->semanticKeys[slot] == 0)
                return false;
            rows->evidence.emplace_back(MakeMaterialTableRowEvidence(
                slot, data->staticDescriptor, data->sourceData));
        }
        if (usesDefaultClassificationSentinel)
            rows->semanticKeys[0] = RASTER_CLASSIFICATION_SENTINEL_TOKEN;
        rows->contentHash = CalculateMaterialTableContentHash(
            rows->constants, rows->semanticKeys, rows->evidence);
        if (!rows->contentHash)
            return false;
        m_classificationRows = std::move(rows);
    }
    else
    {
        // A release request can mark a handle Evicting before the render owner
        // retires its storage and advances the content revision.
        for (const auto material : slots)
        {
            if (material.IsValid() && !m_resourceRegistry->ResolveMaterial(material))
                return false;
        }
    }

    // Cache only the CPU transcript. Each recording must still create, commit
    // and retain its own upload. Failure must never publish a previous buffer.
    const auto& rows = *m_classificationRows;
    const auto& table = rows.constants;
    RHIBufferDesc desc;
    desc.size = static_cast<uint64>(table.size()) *
                sizeof(MaterialGPUConstants);
    desc.usage = RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource;
    desc.memoryType = RHIMemoryType::Upload;
    desc.stride = sizeof(MaterialGPUConstants);
    desc.debugName = "MaterialClassificationTable";
    RHIBufferRef buffer = m_device->CreateBuffer(desc);
    void* mapped = buffer ? buffer->Map() : nullptr;
    if (mapped == nullptr)
    {
        return false;
    }
    std::memcpy(mapped, table.data(), static_cast<size_t>(desc.size));
    if (!buffer->CommitMappedWrite())
    {
        return false;
    }

    outSnapshot.buffer = std::move(buffer);
    outSnapshot.schemaVersion = RVX_MATERIAL_PARAMETER_TABLE_SCHEMA_VERSION;
    outSnapshot.stride = sizeof(MaterialGPUConstants);
    outSnapshot.slotCount = static_cast<uint32>(table.size());
    outSnapshot.materialCount = usesDefaultClassificationSentinel ? 1U : uniqueCount;
    outSnapshot.usesDefaultClassificationSentinel = usesDefaultClassificationSentinel;
    outSnapshot.contentHash = rows.contentHash;
    outSnapshot.valueOnlyRowEvidence = rows.evidence;
    outSnapshot.rasterMaterialSemanticKeysBySlot = rows.semanticKeys;
    return outSnapshot.IsValid();
}

MaterialBindingResult MaterialSystem::PrepareMaterialBinding(
    RenderResourceHandle material,
    ResourceViewCache* viewCache,
    MaterialBindingOptions options)
{
    if (!m_initialized)
    {
        MaterialBindingResult result;
        result.status = MaterialBindingStatus::NotInitialized;
        result.message = "MaterialSystem is not initialized";
        return SetLastBindingResult(std::move(result));
    }

    if (!m_materialConstantBuffer)
    {
        MaterialBindingResult result;
        result.status = MaterialBindingStatus::Unavailable;
        result.message = "Material constant buffer is unavailable";
        return SetLastBindingResult(std::move(result));
    }
    if (m_hasMaterialTracker && m_device->QueryRuntimeStatus() != RHIDeviceRuntimeStatus::Ready)
    {
        ++m_bindingBatchEpoch;
        m_pageDescriptorState = PageDescriptorState::Invalidated;
        MaterialBindingResult result;
        result.status = MaterialBindingStatus::Unavailable;
        result.message = "Material binding requires a ready device";
        return SetLastBindingResult(std::move(result));
    }

    const RenderMaterialResourceData* materialData =
        m_resourceRegistry ? m_resourceRegistry->ResolveMaterial(material)
                           : nullptr;
    const uint64 contentRevision = materialData != nullptr &&
            m_resourceRegistry != nullptr
        ? m_resourceRegistry->GetContentRevision(material)
        : 0;
    if (options.solidBox || (materialData && !SupportsDirectLayout(*materialData, options)))
    {
        MaterialBindingResult result;
        result.status = MaterialBindingStatus::Error;
        result.material = material;
        result.message = options.solidBox ? "Solid box data requires a guarded transparent snapshot"
                                          : "Invalid direct material layout or unsupported transport parameter table";
        return SetLastBindingResult(std::move(result));
    }
    MaterialStaticDescriptor staticDescriptor;
    MaterialSourceData source;
    if (materialData && materialData->metadataValid)
    {
        staticDescriptor = materialData->staticDescriptor;
        source = materialData->sourceData;
    }
    ResourceViewCache* const resolvedViewCache = viewCache
        ? viewCache : m_resourceViewCache;
    const ResolvedMaterialTextures textures =
        ResolveMaterialTextures(material, resolvedViewCache, options);
    const std::string materialName = material.IsValid()
        ? "render-material[" + std::to_string(material.slot) + ":" +
              std::to_string(material.generation) + "]"
        : std::string();
    return PrepareResolvedMaterialBinding(material,
                                          contentRevision,
                                          staticDescriptor,
                                          std::move(source),
                                          textures,
                                          materialName);
}

struct MaterialSystem::BindingBatch::Cache
{
    struct Key
    {
        RenderResourceHandle material;
        RHIResourceInstanceId parameterTable;
        bool allowNormalMap;

        bool operator==(const Key&) const noexcept = default;
    };

    struct KeyHash
    {
        size_t operator()(const Key& key) const noexcept
        {
            size_t hash = RenderResourceHandleHash{}(key.material);
            HashCombine(hash, std::hash<uint64>{}(key.parameterTable.value));
            HashCombine(hash, static_cast<size_t>(key.allowNormalMap));
            return hash;
        }
    };

    struct Entry
    {
        std::shared_ptr<const MaterialBindingResult> binding;
        std::array<RHIResourceInstanceId, RVX_MATERIAL_GPU_TEXTURE_SLOT_COUNT> views{};
        uint64 submissionSerial = 0;
    };

    // Graph ownership is independent of the next mutable batch and of the
    // descriptor cache's age-based retirement.
    struct Owners final : RefCounted
    {
        std::vector<MaterialDescriptorCacheEntry> descriptors;
        std::vector<std::pair<RHIBuffer*, std::shared_ptr<const void>>> pages;
    };
    Ref<Owners> owners;
    std::unordered_map<Key, Entry, KeyHash> entries;
    // Material-sorted packets often name the same variant consecutively.
    // Node pointers survive rehash. Always invalidate before erasing a node.
    decltype(entries)::value_type* last = nullptr;
    uint64 registryRevision = 0;
    uint64 viewGeneration = 0;
};

MaterialSystem::BindingBatch::BindingBatch(MaterialSystem& system, ResourceViewCache* viewCache)
    : m_system(system), m_viewCache(viewCache), m_epoch(system.m_bindingBatchEpoch)
{
}

MaterialSystem::BindingBatch::~BindingBatch() = default;

Ref<RefCounted> MaterialSystem::BindingBatch::PinForReplay()
{
    if (!m_replayEligible || !m_cache || m_cache->entries.empty() || m_viewCache ||
        !m_system.m_initialized || !m_system.m_hasMaterialTracker ||
        m_epoch != m_system.m_bindingBatchEpoch ||
        m_system.m_pageDescriptorState != PageDescriptorState::Recording ||
        !m_system.m_materialConstantUploadArena || !m_system.m_resourceRegistry ||
        m_cache->registryRevision != m_system.m_resourceRegistry->GetContentRevision() ||
        !m_system.m_resourceViewCache || !m_system.m_resourceViewCache->IsInitialized() ||
        m_cache->viewGeneration != m_system.m_resourceViewCache->GetGeneration() ||
        m_system.m_device->QueryRuntimeStatus() != RHIDeviceRuntimeStatus::Ready)
        return {};
    if (m_cache->owners)
        return Ref<RefCounted>(m_cache->owners);

    std::unordered_map<RHIDescriptorSet*, const MaterialDescriptorCacheEntry*> descriptors;
    for (const auto& [key, descriptor] : m_system.m_materialDescriptorCache)
    {
        if (descriptor.pageOwners && key.viewGeneration == m_cache->viewGeneration &&
            descriptor.pageOwners->registryRevision == m_cache->registryRevision &&
            descriptor.pageOwners->layout.Get() == m_system.m_materialSetLayout &&
            descriptor.materialParameterTable.Get() == m_system.m_defaultMaterialParameterTable.Get())
            descriptors.emplace(descriptor.descriptorSet.Get(), &descriptor);
    }

    Ref<Cache::Owners> owners(new Cache::Owners());
    owners->descriptors.reserve(m_cache->entries.size());
    for (const auto& item : m_cache->entries)
    {
        const auto& binding = *item.second.binding;
        const auto found = descriptors.find(binding.descriptorSet);
        if (binding.usedFallback || found == descriptors.end() ||
            found->second->pageOwners->constantBuffer.Get() != binding.constantBuffer.Get() ||
            !binding.descriptorSet->IsReadyForBinding(m_system.m_materialSetLayout))
            return {};
        auto* buffer = binding.constantBuffer.Get();
        if (std::none_of(owners->pages.begin(), owners->pages.end(),
                         [buffer](const auto& page) { return page.first == buffer; }))
        {
            auto pin = m_system.m_materialConstantUploadArena->PinRecordedPage(buffer);
            if (!pin)
                return {};
            owners->pages.emplace_back(buffer, std::move(pin));
        }
        owners->descriptors.push_back(*found->second);
    }
    m_cache->owners = std::move(owners);
    return Ref<RefCounted>(m_cache->owners);
}

Ref<RefCounted> MaterialSystem::BindingBatch::ResumeForReplay(MaterialSystem& system)
{
    // Exactly one accepted submission and BeginFrame must separate recordings.
    // Abort, tracker rebinding, page failures and shutdown all break the chain.
    if (&system != &m_system || !m_replayEligible || !m_cache || !m_cache->owners ||
        !system.m_initialized || !system.m_hasMaterialTracker ||
        system.m_lastSubmittedBatchEpoch != m_epoch || system.m_bindingBatchEpoch != m_epoch + 2 ||
        system.m_pageDescriptorState != PageDescriptorState::Recording ||
        !system.m_materialConstantUploadArena || !system.m_resourceRegistry ||
        m_cache->registryRevision != system.m_resourceRegistry->GetContentRevision() ||
        !system.m_resourceViewCache || !system.m_resourceViewCache->IsInitialized() ||
        m_cache->viewGeneration != system.m_resourceViewCache->GetGeneration() ||
        system.m_device->QueryRuntimeStatus() != RHIDeviceRuntimeStatus::Ready)
        return {};
    for (const auto& [buffer, pin] : m_cache->owners->pages)
        if (!system.m_materialConstantUploadArena->IsRecordedPageReusable(buffer, pin))
            return {};
    for (const auto& descriptor : m_cache->owners->descriptors)
        if (!descriptor.descriptorSet->IsReadyForBinding(system.m_materialSetLayout))
            return {};
    m_epoch = system.m_bindingBatchEpoch;
    return Ref<RefCounted>(m_cache->owners);
}

bool MaterialSystem::BindingBatch::UsesReplayOwner() const noexcept
{
    return m_replayEligible && m_cache && m_cache->owners &&
           m_epoch == m_system.m_bindingBatchEpoch;
}

MaterialBindingResult MaterialSystem::BindingBatch::Prepare(
    RenderResourceHandle material, MaterialBindingOptions options)
{
    return *PrepareShared(material, options);
}

std::shared_ptr<const MaterialBindingResult> MaterialSystem::BindingBatch::PrepareShared(
    RenderResourceHandle material, MaterialBindingOptions options)
{
    const auto prepare = [&]
    {
        auto binding = std::make_shared<const MaterialBindingResult>(
            m_system.PrepareMaterialBinding(material, m_viewCache, options));
        if ((m_cache && m_cache->owners) || options.materialParameterTable ||
            binding->usedFallback || !binding->IsDrawable())
            m_replayEligible = false;
        return binding;
    };
    RenderResourceRegistry* const registry = m_system.m_resourceRegistry;
    ResourceViewCache* const viewCache = m_viewCache ? m_viewCache : m_system.m_resourceViewCache;
    if (options.solidBox || m_epoch != m_system.m_bindingBatchEpoch || !m_system.m_initialized ||
        registry == nullptr || viewCache == nullptr || !viewCache->IsInitialized() ||
        !material.IsValid())
    {
        return prepare();
    }

    if (!m_cache)
    {
        m_cache = std::make_unique<Cache>();
    }
    const uint64 registryRevision = registry->GetContentRevision();
    const uint64 viewGeneration = viewCache->GetGeneration();
    if (registryRevision != m_cache->registryRevision || viewGeneration != m_cache->viewGeneration)
    {
        m_cache->last = nullptr;
        m_cache->entries.clear();
        m_cache->registryRevision = registryRevision;
        m_cache->viewGeneration = viewGeneration;
    }

    const Cache::Key key{
        material,
        options.materialParameterTable != nullptr ?
            options.materialParameterTable->GetResourceInstanceId() : RHIResourceInstanceId{},
        options.allowNormalMap};
    if (!m_cache->last || m_cache->last->first != key)
    {
        const auto existing = m_cache->entries.find(key);
        m_cache->last = existing == m_cache->entries.end() ? nullptr : &*existing;
    }
    if (m_cache->last)
    {
        Cache::Entry& entry = m_cache->last->second;
        const uint64 serial = viewCache->GetSubmissionSerial();
        const auto stillMatches = [&](const MaterialBindingTextureEntry& dependency)
        {
            if (registry->GetContentRevision(dependency.texture) != dependency.contentRevision)
            {
                return false;
            }
            if (dependency.fallbackUsed)
            {
                // The only memoized fallback is the explicit normal-map policy.
                return true;
            }
            RHITexture* const texture = registry->ResolveTextureObject(dependency.texture);
            if (!texture)
                return false;
            // Readiness changes independently of content revision. Once the
            // resource is known live, only touch its view again after a submit.
            if (entry.submissionSerial == serial)
                return true;
            RHITextureView* const view = viewCache->GetDefaultSRV(texture);
            return view != nullptr &&
                view->GetResourceInstanceId() == entry.views[static_cast<size_t>(dependency.slot)];
        };
        if (registry->GetContentRevision(material) == entry.binding->contentRevision &&
            registry->ResolveMaterial(material) != nullptr &&
            m_system.m_device->QueryRuntimeStatus() == RHIDeviceRuntimeStatus::Ready &&
            std::all_of(entry.binding->textureEntries.begin(), entry.binding->textureEntries.end(), stillMatches))
        {
            entry.submissionSerial = serial;
            // Other batches and non-batched callers can replace the last
            // result. Only an exact immutable hit can omit its deep copy.
            auto& binding = m_system.m_lastBindingResult;
            const bool sameResult = m_system.m_lastSharedBinding.lock() == entry.binding;
            if (!sameResult)
                binding = *entry.binding;
            binding.descriptorRevision = m_system.ResolveSemanticDescriptorRevision(
                binding.material, binding.descriptorContentKey);
            // An intervening variant can advance the semantic revision while
            // reusing this GPU slot. Earlier draws keep their original receipt.
            if (binding.descriptorRevision != entry.binding->descriptorRevision)
            {
                entry.binding = std::make_shared<const MaterialBindingResult>(binding);
                m_system.m_lastSharedBinding = entry.binding;
            }
            else if (!sameResult)
            {
                m_system.m_lastSharedBinding = entry.binding;
            }
            return entry.binding;
        }
        m_cache->last = nullptr;
        m_cache->entries.erase(key);
    }

    const auto binding = prepare();
    if (!binding->IsDrawable() || !binding->descriptorSetRef || !binding->constantBuffer ||
        binding->material != material || binding->contentRevision == 0 ||
        binding->descriptorContentKey == 0 || m_epoch != m_system.m_bindingBatchEpoch)
    {
        return binding;
    }

    Cache::Entry entry;
    bool normalMapSuppressed = false;
    const auto& descriptor = binding->descriptorSetRef->GetDescriptorSnapshot();
    for (const MaterialBindingTextureEntry& dependency : binding->textureEntries)
    {
        if (dependency.fallbackUsed)
        {
            if (!options.allowNormalMap && dependency.slot == MaterialUploadTextureSlot::Normal)
            {
                normalMapSuppressed = true;
                continue;
            }
            return binding;
        }
        const uint32 bindingIndex = GetMaterialTextureDescriptorBinding(dependency.slot);
        const auto bound = std::find_if(descriptor.begin(), descriptor.end(), [bindingIndex](const auto& item)
        {
            return item.binding == bindingIndex && item.arrayElement == 0;
        });
        const auto slot = static_cast<size_t>(dependency.slot);
        if (slot >= entry.views.size() || bound == descriptor.end() || bound->textureView == nullptr)
        {
            return binding;
        }
        entry.views[slot] = bound->textureView->GetResourceInstanceId();
    }
    if (binding->usedFallback && !normalMapSuppressed)
    {
        return binding;
    }
    entry.submissionSerial = viewCache->GetSubmissionSerial();
    entry.binding = binding;
    m_cache->last = &*m_cache->entries.emplace(key, std::move(entry)).first;
    m_system.m_lastSharedBinding = binding;
    return binding;
}

bool MaterialSystem::CreateMaterialBindingSnapshot(
    RenderResourceHandle material,
    ResourceViewCache* viewCache,
    MaterialBindingOptions options,
    MaterialBindingSnapshot& outSnapshot)
{
    return BuildMaterialBindingSnapshot(material, viewCache, options, outSnapshot, false);
}

MaterialSystem::MaterialDescriptorKey MaterialSystem::MakeDescriptorKey(
    const ResolvedMaterialTextures& textures)
{
    MaterialDescriptorKey key;
    key.baseColor = textures.baseColor;
    key.normal = textures.normal;
    key.metallicRoughness = textures.metallicRoughness;
    key.occlusion = textures.occlusion;
    key.emissive = textures.emissive;
    key.toonRamp = textures.toonRamp;
    key.transmission = textures.transmission;
    key.thickness = textures.thickness;
    key.specular = textures.specular;
    key.specularColor = textures.specularColor;
    key.clearcoat = textures.clearcoat;
    key.clearcoatRoughness = textures.clearcoatRoughness;
    key.clearcoatNormal = textures.clearcoatNormal;
    key.baseColorSampler = textures.baseColorSampler;
    key.normalSampler = textures.normalSampler;
    key.metallicRoughnessSampler = textures.metallicRoughnessSampler;
    key.occlusionSampler = textures.occlusionSampler;
    key.emissiveSampler = textures.emissiveSampler;
    key.toonRampSampler = textures.toonRampSampler;
    key.transmissionSampler = textures.transmissionSampler;
    key.thicknessSampler = textures.thicknessSampler;
    key.specularSampler = textures.specularSampler;
    key.specularColorSampler = textures.specularColorSampler;
    key.clearcoatSampler = textures.clearcoatSampler;
    key.clearcoatRoughnessSampler = textures.clearcoatRoughnessSampler;
    key.clearcoatNormalSampler = textures.clearcoatNormalSampler;
    key.materialParameterTable = textures.materialParameterTable;
    key.viewGeneration = textures.viewGeneration;
    key.pageIdentity = textures.pageIdentity;

    return key;
}

bool MaterialSystem::CreateSnapshotResources(
    const ResolvedMaterialTextures& textures, std::span<const std::byte> constants,
    uint64 stride, const PipelineCache* velocityRecording,
    RHIBufferRef& constantBuffer, RHIDescriptorSetRef& descriptorSet)
{
    constexpr const char* name = "ObjectVelocityRecordMaterialConstants";
    if (constants.empty() || constants.size() > stride)
        return false;
    if (velocityRecording)
    {
        // The velocity graph retains the buffer and its private descriptor.
        // Reuse only retired storage with no outstanding snapshot references.
        if (velocityRecording->GetDevice() != m_device)
            return false;
        constantBuffer = velocityRecording->CreateRecordingConstants(name, constants);
        if (!constantBuffer || constantBuffer->GetSize() != stride)
            return false;
    }
    else
    {
        RHIBufferDesc bufferDesc;
        bufferDesc.size = stride;
        bufferDesc.usage = RHIBufferUsage::Constant;
        bufferDesc.memoryType = RHIMemoryType::Upload;
        bufferDesc.debugName = name;
        constantBuffer = m_device->CreateBuffer(bufferDesc);
        if (!constantBuffer)
            return false;
        void* mapped = constantBuffer->Map();
        if (!mapped)
            return false;
        std::memcpy(mapped, constants.data(), constants.size());
        if (!constantBuffer->CommitMappedWrite())
            return false;
    }

    RHIDescriptorSetDesc descriptorDesc;
    descriptorDesc.layout = m_materialSetLayout;
    descriptorDesc.debugName = "MaterialBindingSnapshotDescriptorSet";
    descriptorDesc.BindBuffer(RVX_MATERIAL_DESCRIPTOR_CONSTANT_BUFFER_BINDING,
                              constantBuffer.Get(), 0, stride);
    descriptorDesc.BindTexture(GetMaterialTextureDescriptorBinding(
                                   MaterialUploadTextureSlot::BaseColor),
                               textures.baseColor);
    descriptorDesc.BindTexture(GetMaterialTextureDescriptorBinding(
                                   MaterialUploadTextureSlot::Normal),
                               textures.normal);
    descriptorDesc.BindTexture(GetMaterialTextureDescriptorBinding(
                                   MaterialUploadTextureSlot::MetallicRoughness),
                               textures.metallicRoughness);
    descriptorDesc.BindTexture(GetMaterialTextureDescriptorBinding(
                                   MaterialUploadTextureSlot::Occlusion),
                               textures.occlusion);
    descriptorDesc.BindTexture(GetMaterialTextureDescriptorBinding(
                                   MaterialUploadTextureSlot::Emissive),
                               textures.emissive);
    descriptorDesc.BindTexture(GetMaterialTextureDescriptorBinding(
                                   MaterialUploadTextureSlot::ToonRamp),
                               textures.toonRamp);
    descriptorDesc.BindTexture(GetMaterialTextureDescriptorBinding(
                                   MaterialUploadTextureSlot::Transmission),
                               textures.transmission);
    descriptorDesc.BindTexture(GetMaterialTextureDescriptorBinding(
                                   MaterialUploadTextureSlot::Thickness),
                               textures.thickness);
    descriptorDesc.BindTexture(GetMaterialTextureDescriptorBinding(
                                   MaterialUploadTextureSlot::Specular),
                               textures.specular);
    descriptorDesc.BindTexture(GetMaterialTextureDescriptorBinding(
                                   MaterialUploadTextureSlot::SpecularColor),
                               textures.specularColor);
    descriptorDesc.BindTexture(GetMaterialTextureDescriptorBinding(
                                   MaterialUploadTextureSlot::Clearcoat),
                               textures.clearcoat);
    descriptorDesc.BindTexture(GetMaterialTextureDescriptorBinding(
                                   MaterialUploadTextureSlot::ClearcoatRoughness),
                               textures.clearcoatRoughness);
    descriptorDesc.BindTexture(GetMaterialTextureDescriptorBinding(
                                   MaterialUploadTextureSlot::ClearcoatNormal),
                               textures.clearcoatNormal);
    descriptorDesc.BindSampler(GetMaterialSamplerDescriptorBinding(
                                   MaterialUploadTextureSlot::BaseColor),
                               textures.baseColorSampler);
    descriptorDesc.BindSampler(GetMaterialSamplerDescriptorBinding(
                                   MaterialUploadTextureSlot::Normal),
                               textures.normalSampler);
    descriptorDesc.BindSampler(GetMaterialSamplerDescriptorBinding(
                                   MaterialUploadTextureSlot::MetallicRoughness),
                               textures.metallicRoughnessSampler);
    descriptorDesc.BindSampler(GetMaterialSamplerDescriptorBinding(
                                   MaterialUploadTextureSlot::Occlusion),
                               textures.occlusionSampler);
    descriptorDesc.BindSampler(GetMaterialSamplerDescriptorBinding(
                                   MaterialUploadTextureSlot::Emissive),
                               textures.emissiveSampler);
    descriptorDesc.BindSampler(GetMaterialSamplerDescriptorBinding(
                                   MaterialUploadTextureSlot::ToonRamp),
                               textures.toonRampSampler);
    descriptorDesc.BindSampler(GetMaterialSamplerDescriptorBinding(
                                   MaterialUploadTextureSlot::Transmission),
                               textures.transmissionSampler);
    descriptorDesc.BindSampler(GetMaterialSamplerDescriptorBinding(
                                   MaterialUploadTextureSlot::Thickness),
                               textures.thicknessSampler);
    if (!UsesCompactMaterialSamplerABI())
    {
        descriptorDesc.BindSampler(GetMaterialSamplerDescriptorBinding(
                                       MaterialUploadTextureSlot::Specular),
                                   textures.specularSampler);
        descriptorDesc.BindSampler(GetMaterialSamplerDescriptorBinding(
                                       MaterialUploadTextureSlot::SpecularColor),
                                   textures.specularColorSampler);
        descriptorDesc.BindSampler(GetMaterialSamplerDescriptorBinding(
                                       MaterialUploadTextureSlot::Clearcoat),
                                   textures.clearcoatSampler);
        descriptorDesc.BindSampler(GetMaterialSamplerDescriptorBinding(
                                       MaterialUploadTextureSlot::ClearcoatRoughness),
                                   textures.clearcoatRoughnessSampler);
        descriptorDesc.BindSampler(GetMaterialSamplerDescriptorBinding(
                                       MaterialUploadTextureSlot::ClearcoatNormal),
                                   textures.clearcoatNormalSampler);
    }
    descriptorDesc.BindBuffer(RVX_MATERIAL_DESCRIPTOR_PARAMETER_TABLE_BINDING,
                              textures.materialParameterTable);
    descriptorSet = m_device->CreateDescriptorSet(descriptorDesc);
    if (!descriptorSet)
    {
        return false;
    }

    return true;
}

bool MaterialSystem::BuildMaterialBindingSnapshot(
    RenderResourceHandle material, ResourceViewCache* viewCache,
    MaterialBindingOptions options, MaterialBindingSnapshot& outSnapshot,
    bool transparentRecording, const PipelineCache* velocityRecording)
{
    MaterialSolidGPUConstants payload;
    const bool hasBox = options.solidBox != nullptr;
    if (hasBox)
    {
        payload.box = *options.solidBox;
        options.solidBox = nullptr;
    }
    outSnapshot = {};
    if (!m_initialized || !m_device || !m_materialSetLayout || !m_defaultSampler)
    {
        return false;
    }
    if (transparentRecording && m_device->QueryRuntimeStatus() != RHIDeviceRuntimeStatus::Ready)
    {
        m_pageDescriptorState = PageDescriptorState::Invalidated;
        m_transparentSnapshots.reset();
        return false;
    }

    const RenderMaterialResourceData* materialData =
        m_resourceRegistry ? m_resourceRegistry->ResolveMaterial(material) : nullptr;
    const bool guardedSolid = transparentRecording && materialData && materialData->metadataValid &&
        materialData->sourceData.transport.flags == RVX_MATERIAL_TRANSPORT_SOLID;
    if (hasBox != guardedSolid || (hasBox && !IsUsableSolidBox(payload.box)))
    {
        MaterialBindingResult result;
        result.status = MaterialBindingStatus::Error;
        result.material = material;
        result.message = "Guarded solid translucency requires exactly one valid per-object box";
        SetLastBindingResult(std::move(result));
        return false;
    }
    if (materialData && !SupportsDirectLayout(*materialData, options))
    {
        MaterialBindingResult result;
        result.status = MaterialBindingStatus::Error;
        result.material = material;
        result.message = "Invalid direct material layout or unsupported transport parameter table";
        SetLastBindingResult(std::move(result));
        return false;
    }
    MaterialStaticDescriptor staticDescriptor;
    MaterialSourceData source;
    if (materialData && materialData->metadataValid)
    {
        staticDescriptor = materialData->staticDescriptor;
        source = materialData->sourceData;
    }
    ResourceViewCache* const resolvedViewCache = viewCache
        ? viewCache : m_resourceViewCache;
    const ResolvedMaterialTextures textures =
        ResolveMaterialTextures(material, resolvedViewCache, options);
    if (textures.compactSamplerPolicyUnsupported)
    {
        MaterialBindingResult result;
        result.status = MaterialBindingStatus::Error;
        result.material = material;
        result.message = textures.compactSamplerPolicyMessage;
        SetLastBindingResult(std::move(result));
        return false;
    }
    if (!textures.baseColor || !textures.normal || !textures.metallicRoughness ||
        !textures.occlusion || !textures.emissive ||
        !textures.toonRamp || !textures.transmission || !textures.thickness ||
        !textures.specular || !textures.specularColor || !textures.clearcoat ||
        !textures.clearcoatRoughness || !textures.clearcoatNormal ||
        !textures.baseColorSampler || !textures.normalSampler ||
        !textures.metallicRoughnessSampler || !textures.occlusionSampler ||
        !textures.emissiveSampler || !textures.toonRampSampler ||
        !textures.transmissionSampler || !textures.thicknessSampler ||
        !textures.specularSampler || !textures.specularColorSampler ||
        !textures.clearcoatSampler || !textures.clearcoatRoughnessSampler ||
        !textures.clearcoatNormalSampler ||
        !textures.materialParameterTable)
    {
        return false;
    }

    source.textureFlags = textures.textureFlags;
    payload.surface = EncodeDirectConstants(staticDescriptor, source, textures.textureBindings,
                                            material.slot, textures.normal, textures.clearcoatNormal);
    const auto& constants = payload.surface;
    const auto bytes = guardedSolid ? std::as_bytes(std::span(&payload, 1)) : DirectConstantBytes(constants);
    const uint64 stride = m_materialConstantStride != 0
        ? m_materialConstantStride : AlignConstantBufferSize(bytes.size());
    const uint64 materialRevision = materialData && m_resourceRegistry
        ? m_resourceRegistry->GetContentRevision(material) : 0;
    // Standalone prepared recordings have no submission/abort callback.
    // Their token must remain the sole owner beyond the preparation call.
    const bool cacheable = transparentRecording && !guardedSolid && m_transparentRecordingActive && !textures.usedFallback &&
        !options.materialParameterTable && textures.pageIdentity == 0 &&
        material.IsValid() && materialRevision != 0 && resolvedViewCache &&
        resolvedViewCache->IsInitialized();
    const size_t variant = options.allowNormalMap ? 1U : 0U;
    if (transparentRecording && m_transparentRecordingActive && !cacheable && m_transparentSnapshots)
        m_transparentSnapshots->variants[variant].erase(material);

    // Keep descriptor inputs alive with the cached snapshot. Pointer equality
    // is exact here because views, their source textures, layout, samplers and
    // the default parameter table all have strong owners in the entry.
    TransparentSnapshotCache::Entries* entries = nullptr;
    MaterialDescriptorKey key{};
    const uint64 registryRevision = cacheable ? m_resourceRegistry->GetContentRevision() : 0;
    if (cacheable)
    {
        if (!m_transparentSnapshots)
            m_transparentSnapshots = std::make_unique<TransparentSnapshotCache>();
        entries = &m_transparentSnapshots->variants[variant];
        key = MakeDescriptorKey(textures);
        const auto found = entries->find(material);
        if (found != entries->end())
        {
            auto& cached = found->second;
            const auto& previous = cached.snapshot.binding;
            const auto sameDependency = [](const MaterialBindingTextureEntry& a,
                                           const MaterialBindingTextureEntry& b)
            {
                return a.slot == b.slot && a.texture == b.texture &&
                       a.contentRevision == b.contentRevision &&
                       a.fallbackUsed == b.fallbackUsed && a.sampler == b.sampler;
            };
            if (cached.registryRevision == registryRevision &&
                cached.snapshot.layout.Get() == m_materialSetLayout &&
                cached.snapshot.descriptorSet->IsReadyForBinding(m_materialSetLayout) &&
                cached.descriptor == key && cached.stride == stride &&
                previous.material == material && previous.contentRevision == materialRevision &&
                previous.parameterLayoutHash == staticDescriptor.parameterLayoutHash &&
                previous.featureMask == staticDescriptor.featureMask &&
                bytes.size() <= sizeof(cached.constants) &&
                std::memcmp(&cached.constants, bytes.data(), bytes.size()) == 0 &&
                std::equal(previous.textureEntries.begin(), previous.textureEntries.end(),
                           textures.textureEntries.begin(), textures.textureEntries.end(), sameDependency))
            {
                outSnapshot = cached.snapshot;
                // Reissue semantic evidence even for A/B/A binding sequences.
                FinalizeSemanticDescriptorEvidence(outSnapshot.binding, material, constants, textures);
                cached.used = true;
                return outSnapshot.IsDrawable();
            }
            entries->erase(found);
        }
    }

    RHIBufferRef constantBuffer;
    RHIDescriptorSetRef descriptorSet;
    if (!CreateSnapshotResources(textures, bytes, stride, velocityRecording,
                                 constantBuffer, descriptorSet))
        return false;

    MaterialBindingResult binding;
    binding.status = textures.usedFallback ? MaterialBindingStatus::Fallback
                                            : MaterialBindingStatus::Ready;
    binding.descriptorSet = descriptorSet.Get();
    binding.dynamicOffsets = {0};
    binding.textureFlags = constants.base.textureFlags;
    binding.fallbackTextureFlags = textures.fallbackTextureFlags;
    binding.parameterLayoutHash = staticDescriptor.parameterLayoutHash;
    binding.featureMask = staticDescriptor.featureMask;
    binding.shadingModel = staticDescriptor.shadingModel;
    binding.blendMode = staticDescriptor.blendMode;
    binding.surfacePathEligibility =
        ClassifySurfacePathEligibility(staticDescriptor);
    binding.constantsUpdated = true;
    binding.usedFallback = textures.usedFallback;
    binding.materialName = material.IsValid()
        ? "render-material[" + std::to_string(material.slot) + ":" +
              std::to_string(material.generation) + "]"
        : std::string();
    binding.message = textures.usedFallback
        ? "Material binding used explicit fallback resources"
        : "Material binding ready";
    SetSuccessfulMaterialBindingIdentity(
        binding,
        material,
        materialData != nullptr && m_resourceRegistry != nullptr
            ? m_resourceRegistry->GetContentRevision(material)
            : 0);
    FinalizeSemanticDescriptorEvidence(
        binding, material, constants, textures, guardedSolid ? &payload.box : nullptr);

    outSnapshot.constantBuffer = std::move(constantBuffer);
    outSnapshot.descriptorSet = std::move(descriptorSet);
    outSnapshot.layout = RHIDescriptorSetLayoutRef(m_materialSetLayout);
    outSnapshot.textureViews.reserve(RVX_MATERIAL_GPU_TEXTURE_SLOT_COUNT);
    outSnapshot.textureViews.emplace_back(textures.baseColor);
    outSnapshot.textureViews.emplace_back(textures.normal);
    outSnapshot.textureViews.emplace_back(textures.metallicRoughness);
    outSnapshot.textureViews.emplace_back(textures.occlusion);
    outSnapshot.textureViews.emplace_back(textures.emissive);
    outSnapshot.textureViews.emplace_back(textures.toonRamp);
    outSnapshot.textureViews.emplace_back(textures.transmission);
    outSnapshot.textureViews.emplace_back(textures.thickness);
    outSnapshot.textureViews.emplace_back(textures.specular);
    outSnapshot.textureViews.emplace_back(textures.specularColor);
    outSnapshot.textureViews.emplace_back(textures.clearcoat);
    outSnapshot.textureViews.emplace_back(textures.clearcoatRoughness);
    outSnapshot.textureViews.emplace_back(textures.clearcoatNormal);
    outSnapshot.textures.reserve(outSnapshot.textureViews.size());
    for (const RHITextureViewRef& view : outSnapshot.textureViews)
    {
        RHITexture* texture = view ? view->GetTexture() : nullptr;
        if (!texture)
        {
            outSnapshot = {};
            return false;
        }
        outSnapshot.textures.emplace_back(texture);
    }
    outSnapshot.samplers = {
        RHISamplerRef(textures.baseColorSampler),
        RHISamplerRef(textures.normalSampler),
        RHISamplerRef(textures.metallicRoughnessSampler),
        RHISamplerRef(textures.occlusionSampler),
        RHISamplerRef(textures.emissiveSampler),
        RHISamplerRef(textures.toonRampSampler),
        RHISamplerRef(textures.transmissionSampler),
        RHISamplerRef(textures.thicknessSampler),
        RHISamplerRef(textures.specularSampler),
        RHISamplerRef(textures.specularColorSampler),
        RHISamplerRef(textures.clearcoatSampler),
        RHISamplerRef(textures.clearcoatRoughnessSampler),
        RHISamplerRef(textures.clearcoatNormalSampler)};
    outSnapshot.binding = std::move(binding);
    outSnapshot.binding.descriptorSet = outSnapshot.descriptorSet.Get();
    outSnapshot.parameterTable = RHIBufferRef(textures.materialParameterTable);
    if (entries && outSnapshot.IsDrawable() && outSnapshot.binding.descriptorRevision != 0 &&
        outSnapshot.descriptorSet->IsReadyForBinding(m_materialSetLayout))
    {
        entries->emplace(material, TransparentSnapshotCache::Entry{
            key, constants, stride, registryRevision, outSnapshot, true});
    }
    return outSnapshot.IsDrawable();
}

MaterialBindingResult MaterialSystem::PrepareResolvedMaterialBinding(
    RenderResourceHandle material,
    uint64 contentRevision,
    MaterialStaticDescriptor staticDescriptor,
    MaterialSourceData source,
    const ResolvedMaterialTextures& textures,
    std::string materialName)
{
    if (textures.compactSamplerPolicyUnsupported)
    {
        MaterialBindingResult result;
        result.status = MaterialBindingStatus::Error;
        result.materialName = std::move(materialName);
        result.message = textures.compactSamplerPolicyMessage;
        return SetLastBindingResult(std::move(result));
    }
    source.textureFlags = textures.textureFlags;
    const auto constants = EncodeDirectConstants(staticDescriptor, source, textures.textureBindings,
                                                material.slot, textures.normal, textures.clearcoatNormal);
    const auto bytes = DirectConstantBytes(constants);

    FrameConstantUploadAllocation allocation;
    if (!m_materialConstantUploadArena ||
        !m_materialConstantUploadArena->Allocate(
            bytes.data(), bytes.size(), allocation))
    {
        // Allocate may have marked an upload page unusable. Outstanding
        // memoized bindings must stop supplying its previously written slots.
        ++m_bindingBatchEpoch;
        m_pageDescriptorState = PageDescriptorState::Invalidated;
        MaterialBindingResult result;
        result.status = MaterialBindingStatus::Error;
        result.textureFlags = constants.base.textureFlags;
        result.fallbackTextureFlags = textures.fallbackTextureFlags;
        result.usedFallback = textures.usedFallback;
        result.materialName = materialName;
        result.message = "Failed to allocate a completion-tracked material constant page";
        return SetLastBindingResult(std::move(result));
    }

    ResolvedMaterialTextures pageTextures = textures;
    pageTextures.pageIdentity = allocation.pageIdentity;
    MaterialSetResolveResult setResult = GetOrCreateMaterialSetForResolved(
        pageTextures, allocation.buffer);
    if (!setResult.descriptorSet)
    {
        MaterialBindingResult result;
        result.status = setResult.status == MaterialBindingStatus::None ? MaterialBindingStatus::Error
                                                                        : setResult.status;
        result.constantsUpdated = true;
        result.textureFlags = constants.base.textureFlags;
        result.fallbackTextureFlags = textures.fallbackTextureFlags;
        result.usedFallback = textures.usedFallback || setResult.usedFallback;
        result.materialName = materialName;
        result.message = setResult.message.empty() ? "Material descriptor set is unavailable"
                                                   : std::move(setResult.message);
        return SetLastBindingResult(std::move(result));
    }

    MaterialBindingResult result;
    result.status = (textures.usedFallback || setResult.usedFallback) ? MaterialBindingStatus::Fallback
                                                                      : MaterialBindingStatus::Ready;
    result.descriptorSet = setResult.descriptorSet;
    result.constantBuffer = std::move(allocation.buffer);
    result.descriptorSetRef = std::move(setResult.descriptorSetRef);
    result.dynamicOffsets = {allocation.dynamicOffset};
    result.constantsUpdated = true;
    result.textureFlags = constants.base.textureFlags;
    result.fallbackTextureFlags = textures.fallbackTextureFlags;
    result.parameterLayoutHash = staticDescriptor.parameterLayoutHash;
    result.featureMask = staticDescriptor.featureMask;
    result.shadingModel = staticDescriptor.shadingModel;
    result.blendMode = staticDescriptor.blendMode;
    result.surfacePathEligibility =
        ClassifySurfacePathEligibility(staticDescriptor);
    result.usedFallback = textures.usedFallback || setResult.usedFallback;
    result.materialName = materialName;
    if (result.status == MaterialBindingStatus::Fallback)
    {
        if (textures.normalMapDisabled)
        {
            result.message = "Material normal map disabled because mesh tangent basis is unavailable";
        }
        else
        {
            result.message = setResult.message.empty() ? "Material binding used explicit fallback resources"
                                                       : std::move(setResult.message);
        }
    }
    else
    {
        result.message = "Material binding ready";
    }
    SetSuccessfulMaterialBindingIdentity(result, material, contentRevision);
    FinalizeSemanticDescriptorEvidence(
        result, material, constants, textures);

    return SetLastBindingResult(std::move(result));
}

void MaterialSystem::FinalizeSemanticDescriptorEvidence(
    MaterialBindingResult& result,
    RenderResourceHandle requestedMaterial,
    const MaterialGPUConstantsV3& constants,
    const ResolvedMaterialTextures& textures,
    const MaterialSolidBoxGPUParameters* solidBox)
{
    result.textureEntries = textures.textureEntries;
    if (!result.IsDrawable())
    {
        return;
    }

    result.descriptorContentKey = BuildSemanticDescriptorContentKey(
        requestedMaterial, constants.base, result.textureEntries, &constants.transport);
    if (result.descriptorContentKey && solidBox)
    {
        auto& key = result.descriptorContentKey;
        const auto append = [&key](const Vec4& v)
        {
            HashBindingFloat(key, v.x);
            HashBindingFloat(key, v.y);
            HashBindingFloat(key, v.z);
            HashBindingFloat(key, v.w);
        };
        append(solidBox->minimumVersion);
        append(solidBox->maximumOrientation);
        for (const Vec4& row : solidBox->worldToLocal)
            append(row);
        if (key == 0)
            key = 1;
    }
    if (result.descriptorContentKey == 0 || !result.material.IsValid() ||
        result.contentRevision == 0)
    {
        return;
    }
    result.descriptorRevision = ResolveSemanticDescriptorRevision(
        result.material, result.descriptorContentKey);
}

uint64 MaterialSystem::ResolveSemanticDescriptorRevision(
    const RenderResourceHandle material,
    const uint64 descriptorContentKey)
{
    if (!material.IsValid() || descriptorContentKey == 0)
    {
        return 0;
    }
    SemanticDescriptorState& state = m_semanticDescriptorStates[material];
    if (state.revision == 0)
    {
        state.contentKey = descriptorContentKey;
        state.revision = 1;
    }
    else if (state.contentKey != descriptorContentKey)
    {
        state.contentKey = descriptorContentKey;
        if (state.revision != std::numeric_limits<uint64>::max())
        {
            ++state.revision;
        }
    }
    return state.revision;
}

uint64 MaterialSystem::BuildSemanticDescriptorContentKey(
    RenderResourceHandle requestedMaterial,
    const MaterialGPUConstants& constants,
    const std::vector<MaterialBindingTextureEntry>& textureEntries,
    const MaterialTransportGPUParameters* transport) const noexcept
{
    uint64 hash = FNV_OFFSET;
    HashBindingValue(hash, RASTER_MATERIAL_SEMANTIC_DOMAIN);
    if (requestedMaterial.IsValid())
    {
        const AssetId materialAsset = m_resourceRegistry != nullptr
            ? m_resourceRegistry->GetExactAssetId(requestedMaterial)
            : AssetId{};
        if (!materialAsset.IsValid())
        {
            return 0;
        }
        HashBindingValue(hash, materialAsset.value);
    }
    else
    {
        HashBindingValue(hash, RASTER_MATERIAL_MISSING_ASSET_TOKEN);
    }
    HashRasterMaterialConstants(hash, constants);
    if (transport)
        HashTransport(hash, *transport);

    for (uint8 slotValue =
             static_cast<uint8>(MaterialUploadTextureSlot::BaseColor);
         slotValue <= static_cast<uint8>(MaterialUploadTextureSlot::ClearcoatNormal);
         ++slotValue)
    {
        const MaterialUploadTextureSlot slot =
            static_cast<MaterialUploadTextureSlot>(slotValue);
        const MaterialBindingTextureEntry* selected = nullptr;
        for (const MaterialBindingTextureEntry& entry : textureEntries)
        {
            if (entry.slot != slot)
            {
                continue;
            }
            if (selected != nullptr)
            {
                return 0;
            }
            selected = &entry;
        }

        HashBindingValue(hash, slot);
        if (selected == nullptr || selected->fallbackUsed)
        {
            HashBindingValue(hash, GetRasterFallbackTextureToken(slot));
            HashBindingValue(hash, RASTER_DEFAULT_SAMPLER_TOKEN);
            continue;
        }

        const AssetId textureAsset = m_resourceRegistry != nullptr
            ? m_resourceRegistry->GetExactAssetId(selected->texture)
            : AssetId{};
        if (!textureAsset.IsValid())
        {
            return 0;
        }
        HashBindingValue(hash, textureAsset.value);
        HashBindingValue(hash, selected->sampler.wrapS);
        HashBindingValue(hash, selected->sampler.wrapT);
        HashBindingValue(hash, selected->sampler.minFilter);
        HashBindingValue(hash, selected->sampler.magFilter);
    }
    // Zero denotes unavailable evidence at the public boundary.
    return hash == 0 ? 1 : hash;
}

uint64 MaterialSystem::BuildMaterialClassificationSemanticKey(
    RenderResourceHandle material,
    const MaterialGPUConstants& constants,
    const MaterialSourceData& source) const noexcept
{
    if (!material.IsValid() || m_resourceRegistry == nullptr)
    {
        return 0;
    }
    const AssetId materialAsset = m_resourceRegistry->GetExactAssetId(material);
    const uint64 contentRevision =
        m_resourceRegistry->GetContentRevision(material);
    if (!materialAsset.IsValid() || contentRevision == 0)
    {
        return 0;
    }

    uint64 hash = FNV_OFFSET;
    HashBindingValue(hash, RASTER_MATERIAL_SEMANTIC_DOMAIN);
    HashBindingValue(hash, materialAsset.value);
    HashBindingValue(hash, material.slot);
    HashBindingValue(hash, material.generation);
    HashBindingValue(hash, contentRevision);
    HashRasterMaterialConstants(hash, constants);
    if (source.transport.flags)
        HashTransport(hash, EncodeMaterialTransportParameters(source));
    return hash == 0 ? 1 : hash;
}

RHIDescriptorSet* MaterialSystem::GetDefaultMaterialSet()
{
    return m_defaultMaterialSet.Get();
}

std::array<uint32, 1> MaterialSystem::GetCurrentMaterialDynamicOffset() const
{
    return {ToRHIConstantDynamicOffset(m_currentMaterialConstantOffset)};
}

uint64 MaterialSystem::AlignConstantBufferSize(uint64 size)
{
    return (size + RVX_CONSTANT_BUFFER_ALIGNMENT - 1) & ~(RVX_CONSTANT_BUFFER_ALIGNMENT - 1);
}

size_t MaterialSystem::MaterialDescriptorKeyHash::operator()(const MaterialDescriptorKey& key) const
{
    size_t seed = 0;
    HashCombine(seed, std::hash<RHITextureView*>{}(key.baseColor));
    HashCombine(seed, std::hash<RHITextureView*>{}(key.normal));
    HashCombine(seed, std::hash<RHITextureView*>{}(key.metallicRoughness));
    HashCombine(seed, std::hash<RHITextureView*>{}(key.occlusion));
    HashCombine(seed, std::hash<RHITextureView*>{}(key.emissive));
    HashCombine(seed, std::hash<RHITextureView*>{}(key.toonRamp));
    HashCombine(seed, std::hash<RHITextureView*>{}(key.transmission));
    HashCombine(seed, std::hash<RHITextureView*>{}(key.thickness));
    HashCombine(seed, std::hash<RHITextureView*>{}(key.specular));
    HashCombine(seed, std::hash<RHITextureView*>{}(key.specularColor));
    HashCombine(seed, std::hash<RHITextureView*>{}(key.clearcoat));
    HashCombine(seed, std::hash<RHITextureView*>{}(key.clearcoatRoughness));
    HashCombine(seed, std::hash<RHITextureView*>{}(key.clearcoatNormal));
    HashCombine(seed, std::hash<RHISampler*>{}(key.baseColorSampler));
    HashCombine(seed, std::hash<RHISampler*>{}(key.normalSampler));
    HashCombine(seed, std::hash<RHISampler*>{}(key.metallicRoughnessSampler));
    HashCombine(seed, std::hash<RHISampler*>{}(key.occlusionSampler));
    HashCombine(seed, std::hash<RHISampler*>{}(key.emissiveSampler));
    HashCombine(seed, std::hash<RHISampler*>{}(key.toonRampSampler));
    HashCombine(seed, std::hash<RHISampler*>{}(key.transmissionSampler));
    HashCombine(seed, std::hash<RHISampler*>{}(key.thicknessSampler));
    HashCombine(seed, std::hash<RHISampler*>{}(key.specularSampler));
    HashCombine(seed, std::hash<RHISampler*>{}(key.specularColorSampler));
    HashCombine(seed, std::hash<RHISampler*>{}(key.clearcoatSampler));
    HashCombine(seed, std::hash<RHISampler*>{}(key.clearcoatRoughnessSampler));
    HashCombine(seed, std::hash<RHISampler*>{}(key.clearcoatNormalSampler));
    HashCombine(seed, std::hash<RHIBuffer*>{}(key.materialParameterTable));
    HashCombine(seed, std::hash<uint64>{}(key.viewGeneration));
    HashCombine(seed, std::hash<uint64>{}(key.pageIdentity));
    return seed;
}

bool MaterialSystem::CreateConstantBuffer()
{
    static_assert(sizeof(MaterialSolidGPUConstants) <=
                  ((sizeof(MaterialGPUConstants) + RVX_CONSTANT_BUFFER_ALIGNMENT - 1) &
                   ~(RVX_CONSTANT_BUFFER_ALIGNMENT - 1)));
    m_materialConstantStride = AlignConstantBufferSize(sizeof(MaterialGPUConstants));

    RHIBufferDesc cbDesc;
    cbDesc.size = m_materialConstantStride * RVX_MAX_MATERIAL_CONSTANTS_PER_FRAME;
    cbDesc.usage = RHIBufferUsage::Constant;
    cbDesc.memoryType = RHIMemoryType::Upload;
    cbDesc.debugName = "MaterialConstantBuffer";

    m_materialConstantBuffer = m_device->CreateBuffer(cbDesc);
    if (!m_materialConstantBuffer)
    {
        return false;
    }

    RHIBufferDesc tableDesc;
    tableDesc.size = sizeof(MaterialGPUConstants);
    tableDesc.usage = RHIBufferUsage::Structured |
                      RHIBufferUsage::ShaderResource;
    tableDesc.memoryType = RHIMemoryType::Upload;
    tableDesc.stride = sizeof(MaterialGPUConstants);
    tableDesc.debugName = "DefaultMaterialParameterTable";
    m_defaultMaterialParameterTable = m_device->CreateBuffer(tableDesc);
    if (!m_defaultMaterialParameterTable)
    {
        m_materialConstantBuffer.Reset();
        return false;
    }

    m_materialConstantUploadArena = std::make_unique<FrameConstantUploadArena>();
    if (!m_materialConstantUploadArena->Initialize(
            m_device,
            m_materialConstantStride,
            static_cast<uint32>(RVX_MAX_MATERIAL_CONSTANTS_PER_FRAME),
            "MaterialConstantUpload"))
    {
        m_materialConstantUploadArena.reset();
        return false;
    }
    return true;
}

bool MaterialSystem::CreateDefaultResources()
{
    struct DefaultTexture
    {
        const char* name = nullptr;
        uint32 pixel = 0;
        RHITextureRef* texture = nullptr;
        RHITextureViewRef* view = nullptr;
    };

    DefaultTexture textures[] = {
        {"DefaultWhiteMaterialTexture", 0xFFFFFFFFu, &m_defaultWhiteTexture, &m_defaultWhiteTextureView},
        {"DefaultNormalMaterialTexture", 0xFFFF8080u, &m_defaultNormalTexture, &m_defaultNormalTextureView},
        {"DefaultBlackMaterialTexture", 0xFF000000u, &m_defaultBlackTexture, &m_defaultBlackTextureView},
    };

    GPUUploadService uploadService;
    uploadService.Initialize(m_device);

    for (DefaultTexture& defaultTexture : textures)
    {
        RHITextureDesc textureDesc = RHITextureDesc::Texture2D(1, 1, RHIFormat::RGBA8_UNORM);
        textureDesc.debugName = defaultTexture.name;

        GPUUploadTextureDesc uploadDesc;
        uploadDesc.textureDesc = textureDesc;
        uploadDesc.dataSize = sizeof(defaultTexture.pixel);

        GPUUploadTextureResult uploadResult =
            uploadService.UploadTextureDataWithResult(uploadDesc, &defaultTexture.pixel);
        if (!uploadResult)
        {
            RVX_CORE_ERROR("MaterialSystem: Failed to upload {}", defaultTexture.name);
            return false;
        }

        *defaultTexture.texture = uploadResult.resource;
    }

    uploadService.FlushAndWaitForUploads();

    auto commandContext = m_device->CreateCommandContext(RHICommandQueueType::Graphics);
    if (!commandContext)
    {
        RVX_CORE_ERROR("MaterialSystem: Failed to create default resource transition context");
        return false;
    }

    commandContext->Begin();
    for (DefaultTexture& defaultTexture : textures)
    {
        commandContext->TextureBarrier(defaultTexture.texture->Get(), RHIResourceState::Common,
                                       RHIResourceState::ShaderResource);
    }
    commandContext->End();
    m_device->SubmitCommandContext(commandContext.Get());
    m_device->WaitIdle();

    for (DefaultTexture& defaultTexture : textures)
    {
        RHITextureViewDesc viewDesc;
        viewDesc.dimension = RHITextureDimension::Texture2D;
        viewDesc.type = RHITextureViewType::ShaderResource;
        viewDesc.debugName = defaultTexture.name;
        *defaultTexture.view = m_device->CreateTextureView(defaultTexture.texture->Get(), viewDesc);
        if (!*defaultTexture.view)
        {
            RVX_CORE_ERROR("MaterialSystem: Failed to create view for {}", defaultTexture.name);
            return false;
        }
    }

    RHISamplerDesc samplerDesc = RHISamplerDesc::Anisotropic(8.0f);
    samplerDesc.minFilter = RHIFilterMode::Linear;
    samplerDesc.magFilter = RHIFilterMode::Linear;
    samplerDesc.mipFilter = RHIFilterMode::Linear;
    samplerDesc.addressU = RHIAddressMode::Repeat;
    samplerDesc.addressV = RHIAddressMode::Repeat;
    samplerDesc.addressW = RHIAddressMode::Repeat;
    samplerDesc.debugName = "DefaultMaterialSampler";
    m_defaultSampler = m_device->CreateSampler(samplerDesc);
    if (!m_defaultSampler && samplerDesc.anisotropyEnable)
    {
        RVX_CORE_WARN("MaterialSystem: Anisotropic material sampler creation failed; falling back to linear mip sampler");
        samplerDesc.anisotropyEnable = false;
        samplerDesc.maxAnisotropy = 1.0f;
        samplerDesc.debugName = "DefaultMaterialLinearMipSampler";
        m_defaultSampler = m_device->CreateSampler(samplerDesc);
    }
    if (!m_defaultSampler)
    {
        RVX_CORE_ERROR("MaterialSystem: Failed to create default material sampler");
        return false;
    }

    return true;
}

bool MaterialSystem::UsesCompactMaterialSamplerABI() const noexcept
{
    return m_device != nullptr &&
        (m_device->GetBackendType() == RHIBackendType::DX11 ||
         m_device->GetBackendType() == RHIBackendType::Metal);
}

bool MaterialSystem::ValidateCompactMaterialSamplerPolicies(
    std::span<const MaterialUploadTextureBinding> bindings,
    std::string& outError) const
{
    outError.clear();
    if (!UsesCompactMaterialSamplerABI())
    {
        return true;
    }

    const MaterialUploadTextureBinding defaultPolicy{};
    for (const MaterialUploadTextureBinding& extensionBinding : bindings)
    {
        if (!IsDX11AliasedExtensionSampler(extensionBinding.slot))
        {
            continue;
        }
        if (extensionBinding.isDefaultFallback)
        {
            continue;
        }
        const MaterialUploadTextureSlot primarySlot =
            GetDX11SamplerAliasSource(extensionBinding.slot);
        const MaterialUploadTextureBinding* primaryBinding =
            FindMaterialTextureBinding(bindings, primarySlot);
        const MaterialUploadTextureBinding& requiredPolicy =
            primaryBinding != nullptr && !primaryBinding->isDefaultFallback
            ? *primaryBinding
            : defaultPolicy;
        if (!HasSameSamplerPolicy(extensionBinding, requiredPolicy))
        {
            outError = "Compact material sampler alias policy mismatch: extension slot " +
                std::to_string(static_cast<uint32>(extensionBinding.slot)) +
                " must match primary slot " +
                std::to_string(static_cast<uint32>(primarySlot));
            return false;
        }
    }
    return true;
}

bool MaterialSystem::ValidateResolvedCompactMaterialSamplerPolicies(
    std::span<const MaterialBindingTextureEntry> entries,
    std::string& outError) const
{
    outError.clear();
    if (!UsesCompactMaterialSamplerABI())
    {
        return true;
    }

    const MaterialBindingSamplerPolicy defaultPolicy{};
    const auto findEntry = [&entries](MaterialUploadTextureSlot slot)
        -> const MaterialBindingTextureEntry*
    {
        const auto iterator = std::find_if(
            entries.begin(), entries.end(),
            [slot](const MaterialBindingTextureEntry& entry)
            {
                return entry.slot == slot;
            });
        return iterator == entries.end() ? nullptr : &*iterator;
    };
    for (const MaterialBindingTextureEntry& extensionEntry : entries)
    {
        if (!IsDX11AliasedExtensionSampler(extensionEntry.slot) ||
            extensionEntry.fallbackUsed)
        {
            continue;
        }
        const MaterialBindingTextureEntry* primaryEntry = findEntry(
            GetDX11SamplerAliasSource(extensionEntry.slot));
        const MaterialBindingSamplerPolicy& requiredPolicy =
            primaryEntry != nullptr && !primaryEntry->fallbackUsed
            ? primaryEntry->sampler
            : defaultPolicy;
        if (!(extensionEntry.sampler == requiredPolicy))
        {
            outError = "Compact material sampler alias policy mismatch after "
                "resource resolution: extension slot " +
                std::to_string(static_cast<uint32>(extensionEntry.slot)) +
                " does not match its resolved primary sampler";
            return false;
        }
    }
    return true;
}

MaterialSystem::ResolvedMaterialTextures MaterialSystem::ResolveMaterialTextures(
    RenderResourceHandle material,
    ResourceViewCache* viewCache,
    MaterialBindingOptions options) const
{
    ResolvedMaterialTextures textures;
    textures.baseColor = m_defaultWhiteTextureView.Get();
    textures.normal = m_defaultNormalTextureView.Get();
    textures.metallicRoughness = m_defaultWhiteTextureView.Get();
    textures.occlusion = m_defaultWhiteTextureView.Get();
    textures.emissive = m_defaultBlackTextureView.Get();
    textures.toonRamp = m_defaultWhiteTextureView.Get();
    textures.transmission = m_defaultWhiteTextureView.Get();
    textures.thickness = m_defaultWhiteTextureView.Get();
    textures.specular = m_defaultWhiteTextureView.Get();
    textures.specularColor = m_defaultWhiteTextureView.Get();
    textures.clearcoat = m_defaultWhiteTextureView.Get();
    textures.clearcoatRoughness = m_defaultWhiteTextureView.Get();
    textures.clearcoatNormal = m_defaultNormalTextureView.Get();
    textures.baseColorSampler = m_defaultSampler.Get();
    textures.normalSampler = m_defaultSampler.Get();
    textures.metallicRoughnessSampler = m_defaultSampler.Get();
    textures.occlusionSampler = m_defaultSampler.Get();
    textures.emissiveSampler = m_defaultSampler.Get();
    textures.toonRampSampler = m_defaultSampler.Get();
    textures.transmissionSampler = m_defaultSampler.Get();
    textures.thicknessSampler = m_defaultSampler.Get();
    textures.specularSampler = m_defaultSampler.Get();
    textures.specularColorSampler = m_defaultSampler.Get();
    textures.clearcoatSampler = m_defaultSampler.Get();
    textures.clearcoatRoughnessSampler = m_defaultSampler.Get();
    textures.clearcoatNormalSampler = m_defaultSampler.Get();
    textures.materialParameterTable = options.materialParameterTable
        ? options.materialParameterTable
        : m_defaultMaterialParameterTable.Get();
    textures.viewGeneration = viewCache ? viewCache->GetGeneration() : 0;
    textures.usesDefaultViewCache = viewCache && viewCache == m_resourceViewCache &&
        viewCache->IsInitialized();

    const RenderMaterialResourceData* materialData =
        m_resourceRegistry ? m_resourceRegistry->ResolveMaterial(material)
                           : nullptr;
    if (materialData == nullptr || !materialData->metadataValid)
    {
        textures.usedFallback = true;
    }
    else
    {
        textures.textureBindings = materialData->textureBindings;
        for (size_t bindingIndex = 0;
             bindingIndex < materialData->textureBindings.size();
             ++bindingIndex)
        {
            const MaterialUploadTextureBinding& binding =
                materialData->textureBindings[bindingIndex];
            uint32 textureFlag = 0;
            RHITextureView** destination = nullptr;
            RHISampler** samplerDestination = nullptr;
            switch (binding.slot)
            {
                case MaterialUploadTextureSlot::BaseColor:
                    textureFlag = static_cast<uint32>(
                        MaterialTextureFlags::HasBaseColor);
                    destination = &textures.baseColor;
                    samplerDestination = &textures.baseColorSampler;
                    break;
                case MaterialUploadTextureSlot::Normal:
                    textureFlag = static_cast<uint32>(
                        MaterialTextureFlags::HasNormal);
                    destination = &textures.normal;
                    samplerDestination = &textures.normalSampler;
                    break;
                case MaterialUploadTextureSlot::MetallicRoughness:
                    textureFlag = static_cast<uint32>(
                        MaterialTextureFlags::HasMetallicRoughness);
                    destination = &textures.metallicRoughness;
                    samplerDestination = &textures.metallicRoughnessSampler;
                    break;
                case MaterialUploadTextureSlot::Occlusion:
                    textureFlag = static_cast<uint32>(
                        MaterialTextureFlags::HasOcclusion);
                    destination = &textures.occlusion;
                    samplerDestination = &textures.occlusionSampler;
                    break;
                case MaterialUploadTextureSlot::Emissive:
                    textureFlag = static_cast<uint32>(
                        MaterialTextureFlags::HasEmissive);
                    destination = &textures.emissive;
                    samplerDestination = &textures.emissiveSampler;
                    break;
                case MaterialUploadTextureSlot::ToonRamp:
                    textureFlag = static_cast<uint32>(
                        MaterialTextureFlags::HasToonRamp);
                    destination = &textures.toonRamp;
                    samplerDestination = &textures.toonRampSampler;
                    break;
                case MaterialUploadTextureSlot::Transmission:
                    textureFlag = static_cast<uint32>(
                        MaterialTextureFlags::HasTransmission);
                    destination = &textures.transmission;
                    samplerDestination = &textures.transmissionSampler;
                    break;
                case MaterialUploadTextureSlot::Thickness:
                    textureFlag = static_cast<uint32>(
                        MaterialTextureFlags::HasThickness);
                    destination = &textures.thickness;
                    samplerDestination = &textures.thicknessSampler;
                    break;
                case MaterialUploadTextureSlot::Specular:
                    textureFlag = static_cast<uint32>(
                        MaterialTextureFlags::HasSpecular);
                    destination = &textures.specular;
                    samplerDestination = &textures.specularSampler;
                    break;
                case MaterialUploadTextureSlot::SpecularColor:
                    textureFlag = static_cast<uint32>(
                        MaterialTextureFlags::HasSpecularColor);
                    destination = &textures.specularColor;
                    samplerDestination = &textures.specularColorSampler;
                    break;
                case MaterialUploadTextureSlot::Clearcoat:
                    textureFlag = static_cast<uint32>(
                        MaterialTextureFlags::HasClearcoat);
                    destination = &textures.clearcoat;
                    samplerDestination = &textures.clearcoatSampler;
                    break;
                case MaterialUploadTextureSlot::ClearcoatRoughness:
                    textureFlag = static_cast<uint32>(
                        MaterialTextureFlags::HasClearcoatRoughness);
                    destination = &textures.clearcoatRoughness;
                    samplerDestination = &textures.clearcoatRoughnessSampler;
                    break;
                case MaterialUploadTextureSlot::ClearcoatNormal:
                    textureFlag = static_cast<uint32>(
                        MaterialTextureFlags::HasClearcoatNormal);
                    destination = &textures.clearcoatNormal;
                    samplerDestination = &textures.clearcoatNormalSampler;
                    break;
                default:
                    continue;
            }

            MaterialBindingTextureEntry entry;
            entry.slot = binding.slot;
            entry.texture = binding.texture;
            entry.contentRevision = m_resourceRegistry != nullptr
                ? m_resourceRegistry->GetContentRevision(binding.texture)
                : 0;
            entry.fallbackUsed = binding.isDefaultFallback;
            entry.sampler = {
                binding.wrapS,
                binding.wrapT,
                binding.minFilter,
                binding.magFilter};
            if (binding.slot == MaterialUploadTextureSlot::Normal &&
                !options.allowNormalMap)
            {
                textures.usedFallback = true;
                textures.normalMapDisabled = true;
                textures.fallbackTextureFlags |= textureFlag;
                entry.fallbackUsed = true;
                textures.textureEntries.push_back(entry);
                continue;
            }

            RHITexture* texture =
                m_resourceRegistry->ResolveTextureObject(binding.texture);
            RHITextureView* textureView =
                texture && viewCache ? viewCache->GetDefaultSRV(texture)
                                     : nullptr;
            RHISampler* sampler =
                bindingIndex < materialData->samplers.size()
                    ? materialData->samplers[bindingIndex].Get()
                    : nullptr;
            if (binding.isDefaultFallback || textureView == nullptr ||
                sampler == nullptr)
            {
                textures.usedFallback = true;
                textures.fallbackTextureFlags |= textureFlag;
                entry.fallbackUsed = true;
                textures.textureEntries.push_back(entry);
                continue;
            }
            *destination = textureView;
            *samplerDestination = sampler;
            textures.textureFlags |= textureFlag;
            textures.textureEntries.push_back(entry);
        }

        std::sort(textures.textureEntries.begin(), textures.textureEntries.end(),
            [](const MaterialBindingTextureEntry& lhs,
               const MaterialBindingTextureEntry& rhs)
            {
                return lhs.slot < rhs.slot;
            });
        if (!ValidateResolvedCompactMaterialSamplerPolicies(
                textures.textureEntries,
                textures.compactSamplerPolicyMessage))
        {
            textures.compactSamplerPolicyUnsupported = true;
        }
    }

    return textures;
}

void MaterialSystem::CapturePageOwners(
    MaterialDescriptorCacheEntry& entry, const RHIBufferRef& buffer)
{
    Ref<PageDescriptorOwners> owners(new PageDescriptorOwners());
    owners->constantBuffer = buffer;
    owners->layout = RHIDescriptorSetLayoutRef(m_materialSetLayout);
    owners->registryRevision = m_resourceRegistry->GetContentRevision();
    owners->lastRecording = m_pageRecording;
    size_t count = 0;
    for (const auto& binding : entry.descriptorSet->GetDescriptorSnapshot())
    {
        if (!binding.textureView)
            continue;
        RHITexture* const texture = binding.textureView->GetTexture();
        if (!texture || count >= owners->views.size())
            return;
        owners->views[count] = RHITextureViewRef(binding.textureView);
        owners->textures[count] = RHITextureRef(texture);
        ++count;
    }
    if (count == owners->views.size())
        entry.pageOwners = std::move(owners);
}

MaterialSystem::MaterialSetResolveResult MaterialSystem::GetOrCreateMaterialSetForResolved(
    const ResolvedMaterialTextures& textures,
    const RHIBufferRef& constantBuffer)
{
    MaterialSetResolveResult result;

    if (!m_initialized)
    {
        result.status = MaterialBindingStatus::NotInitialized;
        result.message = "MaterialSystem is not initialized";
        return result;
    }

    const MaterialDescriptorKey key = MakeDescriptorKey(textures);

    // An abort/tracker change is noexcept. Defer the allocating retirement
    // transfer to BeginFrame or the next standalone descriptor lookup.
    if (m_pageDescriptorState == PageDescriptorState::Invalidated ||
        m_pageDescriptorState == PageDescriptorState::Submitted)
    {
        PrunePageDescriptors(false);
        m_pageDescriptorState = PageDescriptorState::Standalone;
    }
    if (m_materialDescriptorCacheGeneration != textures.viewGeneration)
    {
        m_materialDescriptorCacheGeneration = textures.viewGeneration;
        QueueMaterialDescriptorCacheRetirement();
    }

    // Only descriptors can survive a submission. The caller has already
    // resolved the current views and uploaded fresh constants to this page.
    const bool reusable = m_pageDescriptorState == PageDescriptorState::Recording &&
        textures.pageIdentity != 0 && constantBuffer && !textures.usedFallback &&
        textures.materialParameterTable == m_defaultMaterialParameterTable.Get() &&
        textures.usesDefaultViewCache;
    auto it = m_materialDescriptorCache.find(key);
    if (it != m_materialDescriptorCache.end() && it->second.pageOwners)
    {
        auto& owners = *it->second.pageOwners;
        if (!reusable || owners.constantBuffer.Get() != constantBuffer.Get() ||
            owners.layout.Get() != m_materialSetLayout ||
            owners.registryRevision != m_resourceRegistry->GetContentRevision() ||
            !it->second.descriptorSet->IsReadyForBinding(m_materialSetLayout))
        {
            RetireDescriptorEntry(it->second);
            m_materialDescriptorCache.erase(it);
            it = m_materialDescriptorCache.end();
        }
        else
        {
            owners.lastRecording = m_pageRecording;
        }
    }
    if (it != m_materialDescriptorCache.end())
    {
        result.descriptorSet = it->second.descriptorSet.Get();
        result.descriptorSetRef = it->second.descriptorSet;
        result.usedFallback = textures.usedFallback;
        result.status = textures.usedFallback ? MaterialBindingStatus::Fallback
                                              : MaterialBindingStatus::Ready;
        result.message = textures.usedFallback ? "Material descriptor used explicit fallback resources"
                                               : "Material descriptor ready";
        return result;
    }

    RHIDescriptorSetRef descriptorSet = CreateMaterialDescriptorSet(
        textures, constantBuffer.Get());
    if (!descriptorSet)
    {
        // A legacy default set is bound to its legacy upload buffer. Pairing
        // it with this page's dynamic offset would silently read unrelated
        // constants, so recording fails closed instead of changing buffers.
        result.status = MaterialBindingStatus::Error;
        result.message = "Material page descriptor creation failed";
        return result;
    }

    result.descriptorSet = descriptorSet.Get();
    result.descriptorSetRef = descriptorSet;
    result.usedFallback = textures.usedFallback;
    result.status = textures.usedFallback ? MaterialBindingStatus::Fallback
                                          : MaterialBindingStatus::Ready;
    result.message = textures.usedFallback ? "Material descriptor used explicit fallback resources"
                                           : "Material descriptor ready";
    MaterialDescriptorCacheEntry cacheEntry;
    cacheEntry.descriptorSet = std::move(descriptorSet);
    cacheEntry.samplers = {
        RHISamplerRef(textures.baseColorSampler),
        RHISamplerRef(textures.normalSampler),
        RHISamplerRef(textures.metallicRoughnessSampler),
        RHISamplerRef(textures.occlusionSampler),
        RHISamplerRef(textures.emissiveSampler),
        RHISamplerRef(textures.toonRampSampler),
        RHISamplerRef(textures.transmissionSampler),
        RHISamplerRef(textures.thicknessSampler),
        RHISamplerRef(textures.specularSampler),
        RHISamplerRef(textures.specularColorSampler),
        RHISamplerRef(textures.clearcoatSampler),
        RHISamplerRef(textures.clearcoatRoughnessSampler),
        RHISamplerRef(textures.clearcoatNormalSampler)};
    cacheEntry.materialParameterTable =
        RHIBufferRef(textures.materialParameterTable);
    // Beyond the cap use the original recording-only lifetime.
    constexpr size_t MaxRetainedPageDescriptors = 1024;
    if (reusable && m_materialDescriptorCache.size() < MaxRetainedPageDescriptors)
        CapturePageOwners(cacheEntry, constantBuffer);
    m_materialDescriptorCache.emplace(key, std::move(cacheEntry));
    return result;
}

RHIDescriptorSetRef MaterialSystem::CreateMaterialDescriptorSet(
    const ResolvedMaterialTextures& textures,
    RHIBuffer* constantBuffer)
{
    if (!m_materialSetLayout || constantBuffer == nullptr ||
        !textures.baseColor || !textures.normal || !textures.metallicRoughness ||
        !textures.occlusion || !textures.emissive ||
        !textures.toonRamp || !textures.transmission || !textures.thickness ||
        !textures.specular || !textures.specularColor || !textures.clearcoat ||
        !textures.clearcoatRoughness || !textures.clearcoatNormal ||
        !textures.baseColorSampler || !textures.normalSampler ||
        !textures.metallicRoughnessSampler || !textures.occlusionSampler ||
        !textures.emissiveSampler || !textures.toonRampSampler ||
        !textures.transmissionSampler || !textures.thicknessSampler ||
        !textures.specularSampler || !textures.specularColorSampler ||
        !textures.clearcoatSampler || !textures.clearcoatRoughnessSampler ||
        !textures.clearcoatNormalSampler ||
        !textures.materialParameterTable)
    {
        return {};
    }

    RHIDescriptorSetDesc descSetDesc;
    descSetDesc.layout = m_materialSetLayout;
    descSetDesc.debugName = "MaterialDescriptorSet";
    descSetDesc.BindBuffer(RVX_MATERIAL_DESCRIPTOR_CONSTANT_BUFFER_BINDING,
                           constantBuffer, 0, m_materialConstantStride);
    descSetDesc.BindTexture(GetMaterialTextureDescriptorBinding(
                                MaterialUploadTextureSlot::BaseColor),
                            textures.baseColor);
    descSetDesc.BindTexture(GetMaterialTextureDescriptorBinding(
                                MaterialUploadTextureSlot::Normal),
                            textures.normal);
    descSetDesc.BindTexture(GetMaterialTextureDescriptorBinding(
                                MaterialUploadTextureSlot::MetallicRoughness),
                            textures.metallicRoughness);
    descSetDesc.BindTexture(GetMaterialTextureDescriptorBinding(
                                MaterialUploadTextureSlot::Occlusion),
                            textures.occlusion);
    descSetDesc.BindTexture(GetMaterialTextureDescriptorBinding(
                                MaterialUploadTextureSlot::Emissive),
                            textures.emissive);
    descSetDesc.BindTexture(GetMaterialTextureDescriptorBinding(
                                MaterialUploadTextureSlot::ToonRamp),
                            textures.toonRamp);
    descSetDesc.BindTexture(GetMaterialTextureDescriptorBinding(
                                MaterialUploadTextureSlot::Transmission),
                            textures.transmission);
    descSetDesc.BindTexture(GetMaterialTextureDescriptorBinding(
                                MaterialUploadTextureSlot::Thickness),
                            textures.thickness);
    descSetDesc.BindTexture(GetMaterialTextureDescriptorBinding(
                                MaterialUploadTextureSlot::Specular),
                            textures.specular);
    descSetDesc.BindTexture(GetMaterialTextureDescriptorBinding(
                                MaterialUploadTextureSlot::SpecularColor),
                            textures.specularColor);
    descSetDesc.BindTexture(GetMaterialTextureDescriptorBinding(
                                MaterialUploadTextureSlot::Clearcoat),
                            textures.clearcoat);
    descSetDesc.BindTexture(GetMaterialTextureDescriptorBinding(
                                MaterialUploadTextureSlot::ClearcoatRoughness),
                            textures.clearcoatRoughness);
    descSetDesc.BindTexture(GetMaterialTextureDescriptorBinding(
                                MaterialUploadTextureSlot::ClearcoatNormal),
                            textures.clearcoatNormal);
    descSetDesc.BindSampler(GetMaterialSamplerDescriptorBinding(
                                MaterialUploadTextureSlot::BaseColor),
                            textures.baseColorSampler);
    descSetDesc.BindSampler(GetMaterialSamplerDescriptorBinding(
                                MaterialUploadTextureSlot::Normal),
                            textures.normalSampler);
    descSetDesc.BindSampler(GetMaterialSamplerDescriptorBinding(
                                MaterialUploadTextureSlot::MetallicRoughness),
                            textures.metallicRoughnessSampler);
    descSetDesc.BindSampler(GetMaterialSamplerDescriptorBinding(
                                MaterialUploadTextureSlot::Occlusion),
                            textures.occlusionSampler);
    descSetDesc.BindSampler(GetMaterialSamplerDescriptorBinding(
                                MaterialUploadTextureSlot::Emissive),
                            textures.emissiveSampler);
    descSetDesc.BindSampler(GetMaterialSamplerDescriptorBinding(
                                MaterialUploadTextureSlot::ToonRamp),
                            textures.toonRampSampler);
    descSetDesc.BindSampler(GetMaterialSamplerDescriptorBinding(
                                MaterialUploadTextureSlot::Transmission),
                            textures.transmissionSampler);
    if (!UsesCompactMaterialSamplerABI())
    {
        descSetDesc.BindSampler(GetMaterialSamplerDescriptorBinding(
                                    MaterialUploadTextureSlot::Specular),
                                textures.specularSampler);
        descSetDesc.BindSampler(GetMaterialSamplerDescriptorBinding(
                                    MaterialUploadTextureSlot::SpecularColor),
                                textures.specularColorSampler);
        descSetDesc.BindSampler(GetMaterialSamplerDescriptorBinding(
                                    MaterialUploadTextureSlot::Clearcoat),
                                textures.clearcoatSampler);
        descSetDesc.BindSampler(GetMaterialSamplerDescriptorBinding(
                                    MaterialUploadTextureSlot::ClearcoatRoughness),
                                textures.clearcoatRoughnessSampler);
        descSetDesc.BindSampler(GetMaterialSamplerDescriptorBinding(
                                    MaterialUploadTextureSlot::ClearcoatNormal),
                                textures.clearcoatNormalSampler);
    }
    descSetDesc.BindSampler(GetMaterialSamplerDescriptorBinding(
                                MaterialUploadTextureSlot::Thickness),
                            textures.thicknessSampler);
    descSetDesc.BindBuffer(RVX_MATERIAL_DESCRIPTOR_PARAMETER_TABLE_BINDING,
                           textures.materialParameterTable);

    return m_device->CreateDescriptorSet(descSetDesc);
}

const MaterialBindingResult& MaterialSystem::SetLastBindingResult(MaterialBindingResult result)
{
    m_lastSharedBinding.reset();
    m_lastBindingResult = std::move(result);
    return m_lastBindingResult;
}

uint64 MaterialSystem::AllocateMaterialConstantSlot()
{
    if (m_materialConstantStride == 0)
        m_materialConstantStride = AlignConstantBufferSize(sizeof(MaterialGPUConstants));

    if (m_materialConstantCursor >= RVX_MAX_MATERIAL_CONSTANTS_PER_FRAME)
    {
        RVX_VERIFY(false,
                   "MaterialSystem: legacy material constant buffer exhausted for this frame (max {} material updates). "
                   "Recording must use completion-tracked material pages.",
                   RVX_MAX_MATERIAL_CONSTANTS_PER_FRAME);
        m_currentMaterialConstantOffset = std::numeric_limits<uint64>::max();
        return m_currentMaterialConstantOffset;
    }

    const uint64 offset = m_materialConstantCursor * m_materialConstantStride;
    ++m_materialConstantCursor;
    m_currentMaterialConstantOffset = offset;
    return offset;
}

} // namespace RVX
