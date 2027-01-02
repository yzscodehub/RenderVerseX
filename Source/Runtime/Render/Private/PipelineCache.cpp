/**
 * @file PipelineCache.cpp
 * @brief PipelineCache implementation
 */

#include "Graph/RenderSetupRecorder.h"
#include "Render/PipelineCache.h"
#include "Render/Pipelines/PostProcessPipelines.h"
#include "Render/Pipelines/RasterPipelines.h"
#include "Render/Pipelines/ObjectConstantBindings.h"
#include "Render/Pipelines/GraphicsPipelineStateHash.h"
#include "Render/Pipelines/RenderShaderProgramLoader.h"
#include "Render/Pipelines/RayTracingPipelines.h"
#include "Render/Pipelines/ToneBloomPipelines.h"
#include "Core/Log.h"
#include "Pipelines/FrameBindingResources.h"
#include "Pipelines/PipelineManifest.h"
#include "Render/GPUDriven/GPUCulling.h"
#include "Render/GPUScene/GPUSceneSchema.h"
#include "Render/Lighting/ClusteredLighting.h"
#include "Render/Lighting/LightManager.h"
#include "Render/Material/MaterialGPUData.h"
#include "Render/Renderer/RenderClipConvention.h"
#include "Render/Renderer/ViewData.h"
#include "Resources/FrameConstantUploadArena.h"
#include "Resources/RenderOwnerSnapshotRetirement.h"
#include "Resources/RenderSubmissionResourceBatch.h"
#include "Resources/RenderSubmissionTracker.h"
#include "ShaderContracts/ShaderProgramProvider.h"
#include "ShaderContracts/ShaderLayout.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <limits>
#include <utility>

namespace RVX
{


namespace
{

    constexpr uint64 RVX_MAX_DRAW_CONSTANTS_PER_FRAME = 8192;
    constexpr uint64 RVX_PIPELINE_HASH_OFFSET_BASIS = 0xcbf29ce484222325ull;
    constexpr uint64 RVX_PIPELINE_HASH_PRIME = 0x100000001b3ull;
    constexpr uint32 RVX_PIPELINE_PURPOSE_DEFAULT = 0x50445354u; // PDST
    constexpr uint32 RVX_PIPELINE_PURPOSE_FORWARD_SURFACE_DIRECT = 0x46534452u; // FSDR
    constexpr uint32 RVX_PIPELINE_PURPOSE_FORWARD_SURFACE_GPU_DRIVEN = 0x46534744u; // FSGD
    constexpr uint32 RVX_PIPELINE_PURPOSE_FORWARD_SURFACE_INSTANCED = 0x4653494Du; // FSIM
    constexpr uint32 RVX_PIPELINE_PURPOSE_FORWARD_SURFACE_GPU_SCENE = 0x46534753u; // FSGS
    constexpr uint32 RVX_PIPELINE_PURPOSE_FORWARD_SURFACE_GPU_SCENE_INSTANCED = 0x46535349u; // FSSI
    constexpr uint32 RVX_PIPELINE_PURPOSE_GBUFFER_DIRECT = 0x47424452u; // GBDR
    constexpr uint32 RVX_PIPELINE_PURPOSE_GBUFFER_GPU_DRIVEN = 0x47424744u; // GBGD
    constexpr uint32 RVX_PIPELINE_PURPOSE_GBUFFER_INSTANCED = 0x4742494Du; // GBIM
    constexpr uint32 RVX_PIPELINE_PURPOSE_GBUFFER_GPU_SCENE = 0x47424753u; // GBGS
    constexpr uint32 RVX_PIPELINE_PURPOSE_GBUFFER_GPU_SCENE_INSTANCED = 0x47425349u; // GBSI


    [[nodiscard]] bool IsValidSurfaceCullMode(MaterialCullMode cullMode) noexcept
    {
        return cullMode == MaterialCullMode::Back ||
               cullMode == MaterialCullMode::NoCull;
    }

    [[nodiscard]] bool IsProductionDeferredBackend(
        RHIBackendType backend) noexcept
    {
        return backend == RHIBackendType::DX12 ||
               backend == RHIBackendType::Vulkan ||
               backend == RHIBackendType::Metal;
    }








    void HashBytes(uint64& hash, const void* data, size_t size)
    {
        const auto* bytes = static_cast<const uint8*>(data);
        for (size_t i = 0; i < size; ++i)
        {
            hash ^= bytes[i];
            hash *= RVX_PIPELINE_HASH_PRIME;
        }
    }

    template<typename T>
    void HashValue(uint64& hash, const T& value)
    {
        HashBytes(hash, &value, sizeof(T));
    }

    void HashString(uint64& hash, const char* value)
    {
        if (!value)
        {
            uint32 zeroLength = 0;
            HashValue(hash, zeroLength);
            return;
        }

        uint32 length = static_cast<uint32>(std::strlen(value));
        HashValue(hash, length);
        HashBytes(hash, value, length);
    }

    void HashFloat(uint64& hash, float value)
    {
        if (value == 0.0f)
        {
            value = 0.0f;
        }

        uint32 bits = 0;
        std::memcpy(&bits, &value, sizeof(bits));
        HashValue(hash, bits);
    }


    std::filesystem::path GetManifestPath(const std::filesystem::path& directory)
    {
        return directory / PipelineCache::GetManifestFileName();
    }


} // namespace

bool GPUSceneRasterBindingSnapshot::IsReadyForBinding() const
{
    return objectConstantBuffer && candidateBuffer && primitiveBuffer &&
           transformBuffer && objectDescriptorSet && frameSetLayout &&
           objectSetLayout && materialSetLayout && pipelineLayout &&
           opaquePipeline && instancedMaterialOpaquePipeline &&
           maskedPipeline && depthPipeline &&
           leaseVersion != 0 && candidateCount != 0 &&
           primitiveCapacity != 0 && transformCapacity != 0 &&
           objectDescriptorSet->IsReadyForBinding(objectSetLayout.Get());
}

bool GPUSceneRasterBindingSnapshot::RetainSubmissionResources(
    RenderSubmissionResourceBatch& batch) const
{
    if (!IsReadyForBinding())
    {
        return false;
    }

    const auto retain = [&batch]<typename T>(const Ref<T>& object,
                                             uint64 estimatedBytes = 0)
    {
        return object && batch.Retain(object, estimatedBytes);
    };
    return retain(objectConstantBuffer, objectConstantBuffer->GetSize()) &&
           retain(candidateBuffer, candidateBuffer->GetSize()) &&
           retain(primitiveBuffer, primitiveBuffer->GetSize()) &&
           retain(transformBuffer, transformBuffer->GetSize()) &&
           retain(objectDescriptorSet) && retain(frameSetLayout) &&
           retain(objectSetLayout) && retain(materialSetLayout) &&
           retain(pipelineLayout) && retain(opaquePipeline) &&
           retain(instancedMaterialOpaquePipeline) &&
           retain(maskedPipeline) && retain(depthPipeline);
}

PipelineCache::PipelineCache(
    std::unique_ptr<IToneBloomPipelines> toneBloom,
    std::unique_ptr<IDeferredLightingPipelines> deferredLighting,
                             std::unique_ptr<IRayTracingPipelines> rayTracing,
    std::unique_ptr<IRasterPipelines> raster,
    std::unique_ptr<IPostProcessPipelines> postProcess)
    : m_toneBloom(std::move(toneBloom))
    , m_postProcessPipelines(std::move(postProcess))
    , m_rasterPipelines(std::move(raster))
    , m_rayTracingPipelines(std::move(rayTracing))
    , m_deferredLighting(std::move(deferredLighting))
    , m_frameBindings(std::make_unique<FrameBindingResources>())
{
}

PipelineCache::PipelineCache(IShaderProgramProvider& shaderProgramProvider,
                             std::unique_ptr<IToneBloomPipelines> toneBloom,
                             std::unique_ptr<IDeferredLightingPipelines> deferredLighting,
                             std::unique_ptr<IRayTracingPipelines> rayTracing,
    std::unique_ptr<IRasterPipelines> raster,
    std::unique_ptr<IPostProcessPipelines> postProcess)
    : PipelineCache(std::move(toneBloom), std::move(deferredLighting), std::move(rayTracing), std::move(raster), std::move(postProcess))
{
    m_shaderProgramProvider = &shaderProgramProvider;
}

PipelineCache::~PipelineCache()
{
    Shutdown();
}

void PipelineCache::SetReverseZ(bool enabled)
{
    m_config.reverseZ = enabled;
    if (m_frameBindings)
    {
        m_frameBindings->SetReverseZ(enabled);
    }
}

void PipelineCache::SetConfig(const PipelineCacheConfig& config)
{
    if (m_initialized)
    {
        SetLastError("Cannot change PipelineCache config after initialization");
        return;
    }

    m_config = config;
    m_renderTargetFormat = config.renderTargetFormat;
    m_postProcessIntermediateFormat = config.postProcessIntermediateFormat;
    m_toneMappingOutputFormat = config.toneMappingOutputFormat;
}

uint64 PipelineCache::GetPipelineStateHashForVariant(MaterialPipelineVariant variant) const
{
    switch (variant)
    {
        case MaterialPipelineVariant::Masked:
            return m_stats.maskedPipelineHash;
        case MaterialPipelineVariant::Transparent:
            return m_stats.transparentPipelineHash;
        case MaterialPipelineVariant::Opaque:
        default:
            return m_stats.opaquePipelineHash;
    }
}

void PipelineCache::SetLastError(std::string message)
{
    m_lastError = std::move(message);
    if (!m_lastError.empty())
    {
        RVX_CORE_ERROR("PipelineCache: {}", m_lastError);
    }
}

RHIDepthStencilState PipelineCache::BuildDepthStencilState(bool reverseZ, bool depthWrite)
{
    RHIDepthStencilState state = RHIDepthStencilState::Default();
    state.depthWriteEnable = depthWrite;
    state.depthCompareOp = reverseZ ? RHICompareOp::GreaterEqual : RHICompareOp::Less;
    return state;
}

RHIBlendState PipelineCache::BuildWeightedBlendedOITAccumulationBlendState()
{
    return MakeRasterOITAccumulationBlendState();
}

bool PipelineCache::Initialize(IRHIDevice* device, const std::string& shaderDir)
{
    if (m_initialized)
    {
        RVX_CORE_WARN("PipelineCache already initialized");
        return true;
    }

    m_lastError.clear();
    m_stats = {};
    ResetGPUSceneRasterState();
    if (m_rasterPipelines)
    {
        m_rasterPipelines->Reset();
    }
    if (m_postProcessPipelines)
    {
        m_postProcessPipelines->Reset();
    }
    m_pipelineStateStore.Clear();
    m_gpuSceneRasterUnavailableReason.clear();

    if (!device)
    {
        SetLastError("Invalid device");
        return false;
    }

    m_device = device;
    m_shaderDir = shaderDir;

    if (m_shaderProgramProvider == nullptr)
    {
        SetLastError("Shader program provider was not injected");
        return false;
    }
    if (!m_toneBloom)
    {
        SetLastError("ToneMapping and Bloom pipeline family was not injected");
        return false;
    }
    if (!m_deferredLighting)
    {
        SetLastError("Deferred lighting pipeline family was not injected");
        return false;
    }
    m_shaderProgramLoader = std::make_unique<RenderShaderProgramLoader>(
        *m_shaderProgramProvider, std::filesystem::path(shaderDir));
    if (!m_rayTracingPipelines)
    {
        SetLastError("Ray-tracing pipeline family was not injected");
        return false;
    }
    m_rayTracingPipelines->Configure(
        *m_device, *m_shaderProgramLoader, m_pipelineStateStore, m_shaderDir,
        m_postProcessIntermediateFormat,
        [this](std::string error) { SetLastError(std::move(error)); },
        [this](const RayTracingLookupEvent& event)
        {
            if (event.graphicsStateHash)
            {
                m_stats.lastPipelineStateHash = *event.graphicsStateHash;
                if (event.outcome == RayTracingLookupOutcome::Hit)
                {
                    ++m_stats.pipelineCacheHitCount;
                }
                else
                {
                    ++m_stats.pipelineCacheMissCount;
                }
            }
            if (event.outcome == RayTracingLookupOutcome::Created)
            {
                ++m_stats.pipelineCreateCount;
            }
        });
    if (!m_rasterPipelines)
    {
        SetLastError("Raster pipeline family was not injected");
        return false;
    }

    m_toneBloom->Configure(*m_device, m_pipelineStateStore,
        [this](const ToneBloomLookupEvent& event)
        {
            if (event.outcome != ToneBloomLookupOutcome::Invalid)
            {
                uint64& familyHash = event.effect == ToneBloomEffect::Bloom
                    ? m_stats.bloomPipelineHash : m_stats.toneMappingPipelineHash;
                familyHash = event.stateHash;
                m_stats.lastPipelineStateHash = event.stateHash;
                if (event.outcome == ToneBloomLookupOutcome::Hit)
                {
                    ++m_stats.pipelineCacheHitCount;
                }
                else
                {
                    ++m_stats.pipelineCacheMissCount;
                    if (event.outcome == ToneBloomLookupOutcome::Created)
                    {
                        ++m_stats.pipelineCreateCount;
                    }
                }
            }
            if (event.error)
            {
                SetLastError(event.error);
            }
        });

    if (!m_postProcessPipelines)
    {
        SetLastError("Post-process pipeline family was not injected");
        return false;
    }

    m_postProcessPipelines->Configure(*m_device, m_pipelineStateStore,
        [this](const PostProcessLookupEvent& event)
        {
            if (event.outcome != PostProcessLookupOutcome::Invalid)
            {
                switch (event.effect)
                {
                    case PostProcessEffect::ColorGrading:
                        m_stats.colorGradingPipelineHash = event.stateHash;
                        break;
                    case PostProcessEffect::ChromaticAberration:
                        m_stats.chromaticAberrationPipelineHash = event.stateHash;
                        break;
                    case PostProcessEffect::FXAA:
                        m_stats.fxaaPipelineHash = event.stateHash;
                        break;
                    case PostProcessEffect::TAA:
                        m_stats.taaResolvePipelineHash = event.stateHash;
                        break;
                    case PostProcessEffect::FilmGrain:
                        m_stats.filmGrainPipelineHash = event.stateHash;
                        break;
                    case PostProcessEffect::Vignette:
                        m_stats.vignettePipelineHash = event.stateHash;
                        break;
                    case PostProcessEffect::SSRHiZBase:
                        m_stats.ssrHiZBasePipelineHash = event.stateHash;
                        break;
                    case PostProcessEffect::SSRHiZReduce:
                        m_stats.ssrHiZReducePipelineHash = event.stateHash;
                        break;
                    case PostProcessEffect::SSRTrace:
                        m_stats.ssrTracePipelineHash = event.stateHash;
                        break;
                    case PostProcessEffect::SSRResolve:
                        m_stats.ssrResolvePipelineHash = event.stateHash;
                        break;
                    case PostProcessEffect::Outline:
                        m_stats.screenSpaceOutlinePipelineHash = event.stateHash;
                        break;
                    case PostProcessEffect::OutlineVerifier:
                        m_stats.screenSpaceOutlineVerifierPipelineHash = event.stateHash;
                        break;
                    case PostProcessEffect::OpaqueSceneColorPyramid:
                        m_stats.opaqueSceneColorPyramidPipelineHash = event.stateHash;
                        break;
                    case PostProcessEffect::WeightedOITComposite:
                        m_stats.weightedBlendedOITCompositePipelineHash = event.stateHash;
                        break;
                    default:
                        break;
                }
                m_stats.lastPipelineStateHash = event.stateHash;
                if (event.outcome == PostProcessLookupOutcome::Hit)
                {
                    ++m_stats.pipelineCacheHitCount;
                }
                else
                {
                    ++m_stats.pipelineCacheMissCount;
                    if (event.outcome == PostProcessLookupOutcome::Created)
                    {
                        ++m_stats.pipelineCreateCount;
                    }
                }
            }
            if (event.error)
            {
                SetLastError(event.error);
            }
        });

    if (!CompileShaders())
    {
        if (m_lastError.empty())
        {
            SetLastError("Failed to compile shaders");
        }
        return false;
    }

    m_postProcessPipelines->ConfigureAuxiliary(
        *m_shaderProgramLoader, m_shaderDir,
        m_exposureHistogramClearComputeShader, m_exposureHistogramBuildComputeShader,
        m_exposureAdaptationComputeShader, [this](const PostProcessAuxiliaryEvent& event)
        {
            switch (event.outcome)
            {
                case PostProcessAuxiliaryOutcome::Hit:
                    ++m_stats.pipelineCacheHitCount;
                    break;
                case PostProcessAuxiliaryOutcome::Miss:
                    ++m_stats.pipelineCacheMissCount;
                    break;
                case PostProcessAuxiliaryOutcome::Created:
                    m_stats.pipelineCreateCount += event.pipelineCount;
                    break;
                case PostProcessAuxiliaryOutcome::DefaultError:
                    if (!m_lastError.empty())
                        return;
                    break;
                case PostProcessAuxiliaryOutcome::Error:
                    break;
            }
            if (event.error)
                SetLastError(event.error);
        });

    m_postProcessPipelines->ConfigureProgram(PostProcessEffect::ColorGrading, m_colorGradingVertexShader,
        m_colorGradingPixelShader, {ComputeShaderHash(m_colorGradingVsCompileResult.get()),
            ComputeShaderHash(m_colorGradingPsCompileResult.get())});
    m_postProcessPipelines->ConfigureProgram(PostProcessEffect::ChromaticAberration, m_chromaticAberrationVertexShader,
        m_chromaticAberrationPixelShader, {ComputeShaderHash(m_chromaticAberrationVsCompileResult.get()),
            ComputeShaderHash(m_chromaticAberrationPsCompileResult.get())});
    m_postProcessPipelines->ConfigureProgram(PostProcessEffect::FXAA, m_fxaaVertexShader,
        m_fxaaPixelShader, {ComputeShaderHash(m_fxaaVsCompileResult.get()),
            ComputeShaderHash(m_fxaaPsCompileResult.get())});
    m_postProcessPipelines->ConfigureProgram(PostProcessEffect::TAA, m_taaVertexShader,
        m_taaResolvePixelShader, {ComputeShaderHash(m_taaVsCompileResult.get()),
            ComputeShaderHash(m_taaResolvePsCompileResult.get())});
    m_postProcessPipelines->ConfigureProgram(PostProcessEffect::FilmGrain, m_filmGrainVertexShader,
        m_filmGrainPixelShader, {ComputeShaderHash(m_filmGrainVsCompileResult.get()),
            ComputeShaderHash(m_filmGrainPsCompileResult.get())});
    m_postProcessPipelines->ConfigureProgram(PostProcessEffect::Vignette, m_vignetteVertexShader,
        m_vignettePixelShader, {ComputeShaderHash(m_vignetteVsCompileResult.get()),
            ComputeShaderHash(m_vignettePsCompileResult.get())});
    m_postProcessPipelines->ConfigureProgram(PostProcessEffect::SSRHiZBase, m_toneMappingVertexShader,
        m_ssrHiZBasePixelShader, {ComputeShaderHash(m_toneMappingVsCompileResult.get()),
            ComputeShaderHash(m_ssrHiZBasePsCompileResult.get())});
    m_postProcessPipelines->ConfigureProgram(PostProcessEffect::SSRHiZReduce, m_toneMappingVertexShader,
        m_ssrHiZReducePixelShader, {ComputeShaderHash(m_toneMappingVsCompileResult.get()),
            ComputeShaderHash(m_ssrHiZReducePsCompileResult.get())});
    m_postProcessPipelines->ConfigureProgram(PostProcessEffect::SSRTrace, m_toneMappingVertexShader,
        m_ssrTracePixelShader, {ComputeShaderHash(m_toneMappingVsCompileResult.get()),
            ComputeShaderHash(m_ssrTracePsCompileResult.get())});
    m_postProcessPipelines->ConfigureProgram(PostProcessEffect::SSRResolve, m_toneMappingVertexShader,
        m_ssrResolvePixelShader, {ComputeShaderHash(m_toneMappingVsCompileResult.get()),
            ComputeShaderHash(m_ssrResolvePsCompileResult.get())});
    m_postProcessPipelines->ConfigureProgram(PostProcessEffect::Outline, m_toneMappingVertexShader,
        m_screenSpaceOutlinePixelShader, {ComputeShaderHash(m_toneMappingVsCompileResult.get()),
            ComputeShaderHash(m_screenSpaceOutlinePsCompileResult.get())});
    m_postProcessPipelines->ConfigureProgram(PostProcessEffect::OutlineVerifier, m_toneMappingVertexShader,
        m_screenSpaceOutlineVerifierPixelShader, {ComputeShaderHash(m_toneMappingVsCompileResult.get()),
            ComputeShaderHash(m_screenSpaceOutlineVerifierPsCompileResult.get())});
    m_postProcessPipelines->ConfigureProgram(PostProcessEffect::OpaqueSceneColorPyramid, m_opaqueSceneColorPyramidVertexShader,
        m_opaqueSceneColorPyramidPixelShader, {ComputeShaderHash(m_opaqueSceneColorPyramidVsCompileResult.get()),
            ComputeShaderHash(m_opaqueSceneColorPyramidPsCompileResult.get())});
    m_postProcessPipelines->ConfigureProgram(PostProcessEffect::WeightedOITComposite, m_weightedBlendedOITCompositeVertexShader,
        m_weightedBlendedOITCompositePixelShader, {ComputeShaderHash(m_weightedBlendedOITCompositeVsCompileResult.get()),
            ComputeShaderHash(m_weightedBlendedOITCompositePsCompileResult.get())});
    m_postProcessPipelines->ConfigureProgram(PostProcessEffect::CameraVelocity, m_toneMappingVertexShader,
        m_cameraVelocityPixelShader, {ComputeShaderHash(m_toneMappingVsCompileResult.get()),
            ComputeShaderHash(m_cameraVelocityPsCompileResult.get())});

    if (!CreatePipelineLayout())
    {
        if (m_lastError.empty())
        {
            SetLastError("Failed to create pipeline layout");
        }
        return false;
    }

    if (m_gpuSceneVertexShader && m_gpuSceneInstancedMaterialVertexShader &&
        m_gpuSceneDepthOnlyVertexShader &&
        !CreateGPUSceneRasterPipelineLayout())
    {
        if (m_gpuSceneRasterUnavailableReason.empty())
        {
            DisableGPUSceneRaster("Failed to create GPU-scene raster pipeline layout");
        }
    }

    if (!CreatePostProcessPipelineLayout())
    {
        if (m_lastError.empty())
        {
            SetLastError("Failed to create post-process pipeline layout");
        }
        return false;
    }

    if (!CreateUIPipelineLayout())
    {
        if (m_lastError.empty())
        {
            SetLastError("Failed to create UI pipeline layout");
        }
        return false;
    }

    if (!CreateSkyboxPipelineLayout())
    {
        if (m_lastError.empty())
        {
            SetLastError("Failed to create skybox pipeline layout");
        }
        return false;
    }

    if (!m_rayTracingPipelines->CreateRayTracedReflectionDenoisePipelineLayout())
    {
        if (m_lastError.empty())
        {
            SetLastError("Failed to create ray-traced reflection denoise pipeline layout");
        }
        return false;
    }

    if (!m_rayTracingPipelines->CreateRayTracedShadowPipelineLayout())
    {
        if (m_lastError.empty())
        {
            SetLastError("Failed to create ray-traced shadow pipeline layout");
        }
        return false;
    }

    if (!m_rayTracingPipelines->CreateRayTracedReflectionPipelineLayout())
    {
        if (m_lastError.empty())
        {
            SetLastError("Failed to create ray-traced reflection pipeline layout");
        }
        return false;
    }

    if (!CreateObjectConstantBuffer())
    {
        SetLastError("Failed to create object constant buffer");
        return false;
    }

    if (!CreateBloomPipelineLayout())
    {
        if (m_lastError.empty())
        {
            SetLastError("Failed to create Bloom pipeline layout");
        }
        return false;
    }

    if (!CreateOpaqueSceneColorPyramidPipelineLayout())
    {
        if (m_lastError.empty())
        {
            SetLastError("Failed to create opaque scene-color pyramid pipeline layout");
        }
        return false;
    }

    if (!CreateWeightedBlendedOITCompositePipelineLayout())
    {
        if (m_lastError.empty())
        {
            SetLastError(
                "Failed to create weighted-blended OIT composite pipeline layout");
        }
        return false;
    }

    if (!CreateExposurePostProcessPipelineLayout())
    {
        if (m_lastError.empty())
        {
            SetLastError("Failed to create exposure post-process pipeline layout");
        }
        return false;
    }

    if (!CreateTAAPipelineLayout())
    {
        if (m_lastError.empty())
        {
            SetLastError("Failed to create TAA pipeline layout");
        }
        return false;
    }

    if (!m_deferredLighting->GetEffects().CreateGTAOLayout())
    {
        if (m_lastError.empty())
        {
            SetLastError("Failed to create GTAO pipeline layout");
        }
        return false;
    }

    if (!CreateSSRPipelineLayout())
    {
        if (m_lastError.empty())
        {
            SetLastError("Failed to create screen-space reflection pipeline layout");
        }
        return false;
    }

    if (!CreateScreenSpaceOutlinePipelineLayout())
    {
        if (m_lastError.empty())
        {
            SetLastError("Failed to create screen-space outline pipeline layout");
        }
        return false;
    }

    if (!CreateScreenSpaceOutlineVerifierPipelineLayout())
    {
        if (m_lastError.empty())
        {
            SetLastError("Failed to create screen-space outline verifier pipeline layout");
        }
        return false;
    }

    if (!EnsureObjectSkinningPaletteFallbackBuffers())
    {
        SetLastError("Failed to create object skinning palette fallback buffers");
        return false;
    }

    if (!m_frameBindings->Initialize(
            *m_device, m_materialLayout.GetSetLayouts()[0], m_config.reverseZ))
    {
        SetLastError("Failed to create view constant buffer");
        return false;
    }

    if (!m_objectBindings->InitializeDescriptorSet())
    {
        SetLastError("Failed to create object descriptor set");
        return false;
    }

    m_rayTracingPipelines->BindReflectionCompositeLayout(
        GetPostProcessLayout(), GetPostProcessSetLayout());
    if (!CreatePipeline())
    {
        if (m_lastError.empty())
        {
            SetLastError("Failed to create graphics pipeline");
        }
        return false;
    }

    ProcessPipelineManifest();

    m_postProcessPipelines->SetReady();
    m_toneBloom->SetReady();
    m_rayTracingPipelines->SetReady();
    m_deferredLighting->SetReady();
    m_initialized = true;
    RVX_CORE_DEBUG("PipelineCache initialized");
    return true;
}

void PipelineCache::Shutdown()
{
    for (auto& shader : m_transportPixelShaders) shader.Reset();
    for (auto& metadata : m_transportPsCompileResults) metadata.reset();
    ResetGPUSceneRasterState();
    if (m_rasterPipelines)
    {
        m_rasterPipelines->Reset();
    }
    if (m_postProcessPipelines)
    {
        m_postProcessPipelines->Reset();
    }
    if (!m_initialized)
    {
        if (m_deferredLighting)
        {
            m_deferredLighting->Reset();
        }
        m_pipelineStateStore.Clear();
        m_gpuSceneRasterUnavailableReason.clear();
        return;
    }

    m_opaquePipeline.Reset();
    m_maskedPipeline.Reset();
    m_transparentPipeline.Reset();
    m_depthOnlyPipeline.Reset();
    m_rigidDepthOnlyPipeline.Reset();
    m_maskedDepthOnlyPipeline.Reset();
    m_rigidMaskedDepthOnlyPipeline.Reset();
    m_gpuDrivenDepthOnlyPipeline.Reset();
    m_gpuSceneOpaquePipeline.Reset();
    m_gpuSceneInstancedMaterialOpaquePipeline.Reset();
    m_gpuSceneMaskedPipeline.Reset();
    m_gpuSceneDepthOnlyPipeline.Reset();
    m_skyboxPipeline.Reset();
    for (auto& shader : m_transparentTemporalRasterShaders) shader.Reset();
    for (auto& metadata : m_transparentTemporalRasterMetadata) metadata.reset();
    m_objectVelocityPipeline.Reset();
    m_rigidObjectVelocityPipeline.Reset();
    m_maskedObjectVelocityPipeline.Reset();
    m_rigidMaskedObjectVelocityPipeline.Reset();
    m_uiPipeline.Reset();
    m_pipelineStateStore.Clear();
    m_toneBloom->Reset();
    m_rayTracingPipelines->Reset();
    m_deferredLighting->Reset();
    m_frameBindings->Reset();
    if (m_objectBindings) m_objectBindings->Shutdown();
    m_objectBindings.reset();
    m_uiPipelineLayout.Reset();
    m_uiTextureSetLayout.Reset();
    m_skyboxPipelineLayout.Reset();
    m_skyboxSetLayout.Reset();
    m_gpuSceneRasterPipelineLayout.Reset();
    m_gpuSceneRasterObjectSetLayout.Reset();
    m_materialLayout.Reset();
    m_vertexShader.Reset();
    m_rigidVertexShader.Reset();
    m_gpuDrivenVertexShader.Reset();
    m_instancedMaterialVertexShader.Reset();
    m_gpuSceneVertexShader.Reset();
    m_gpuSceneInstancedMaterialVertexShader.Reset();
    m_pixelShader.Reset();
    m_translucencyPixelShader.Reset();
    m_weightedBlendedOITAccumulationPixelShader.Reset();
    m_weightedBlendedOITCompositeVertexShader.Reset();
    m_weightedBlendedOITCompositePixelShader.Reset();
    m_forwardSurfaceDataPixelShader.Reset();
    m_gBufferPixelShader.Reset();
    m_exposureHistogramClearComputeShader.Reset();
    m_exposureHistogramBuildComputeShader.Reset();
    m_exposureAdaptationComputeShader.Reset();
    m_depthOnlyVertexShader.Reset();
    m_rigidDepthOnlyVertexShader.Reset();
    m_maskedDepthOnlyVertexShader.Reset();
    m_rigidMaskedDepthOnlyVertexShader.Reset();
    m_maskedDepthOnlyPixelShader.Reset();
    m_gpuDrivenDepthOnlyVertexShader.Reset();
    m_gpuSceneDepthOnlyVertexShader.Reset();
    m_skyboxVertexShader.Reset();
    m_skyboxPixelShader.Reset();
    m_toneMappingVertexShader.Reset();
    m_screenSpaceOutlinePixelShader.Reset();
    m_screenSpaceOutlineVerifierPixelShader.Reset();
    m_opaqueSceneColorPyramidVertexShader.Reset();
    m_opaqueSceneColorPyramidPixelShader.Reset();
    m_ssrHiZBasePixelShader.Reset();
    m_ssrHiZReducePixelShader.Reset();
    m_ssrTracePixelShader.Reset();
    m_ssrResolvePixelShader.Reset();
    m_cameraVelocityPixelShader.Reset();
    m_objectVelocityVertexShader.Reset();
    m_rigidObjectVelocityVertexShader.Reset();
    m_objectVelocityPixelShader.Reset();
    m_maskedObjectVelocityVertexShader.Reset();
    m_rigidMaskedObjectVelocityVertexShader.Reset();
    m_maskedObjectVelocityPixelShader.Reset();
    m_colorGradingVertexShader.Reset();
    m_colorGradingPixelShader.Reset();
    m_chromaticAberrationVertexShader.Reset();
    m_chromaticAberrationPixelShader.Reset();
    m_filmGrainVertexShader.Reset();
    m_filmGrainPixelShader.Reset();
    m_fxaaVertexShader.Reset();
    m_fxaaPixelShader.Reset();
    m_taaVertexShader.Reset();
    m_taaResolvePixelShader.Reset();
    m_vignetteVertexShader.Reset();
    m_vignettePixelShader.Reset();
    m_uiVertexShader.Reset();
    m_uiPixelShader.Reset();
    m_vsCompileResult.reset();
    m_rigidVsCompileResult.reset();
    m_gpuDrivenVsCompileResult.reset();
    m_instancedMaterialVsCompileResult.reset();
    m_gpuSceneVsCompileResult.reset();
    m_gpuSceneInstancedMaterialVsCompileResult.reset();
    m_psCompileResult.reset();
    m_translucencyPsCompileResult.reset();
    m_weightedBlendedOITAccumulationPsCompileResult.reset();
    m_weightedBlendedOITCompositeVsCompileResult.reset();
    m_weightedBlendedOITCompositePsCompileResult.reset();
    m_forwardSurfaceDataPsCompileResult.reset();
    m_gBufferPsCompileResult.reset();
    m_exposureHistogramClearCsCompileResult.reset();
    m_exposureHistogramBuildCsCompileResult.reset();
    m_exposureAdaptationCsCompileResult.reset();
    m_depthOnlyVsCompileResult.reset();
    m_rigidDepthOnlyVsCompileResult.reset();
    m_maskedDepthOnlyVsCompileResult.reset();
    m_rigidMaskedDepthOnlyVsCompileResult.reset();
    m_maskedDepthOnlyPsCompileResult.reset();
    m_gpuDrivenDepthOnlyVsCompileResult.reset();
    m_gpuSceneDepthOnlyVsCompileResult.reset();
    m_skyboxVsCompileResult.reset();
    m_skyboxPsCompileResult.reset();
    m_toneMappingVsCompileResult.reset();
    m_screenSpaceOutlinePsCompileResult.reset();
    m_screenSpaceOutlineVerifierPsCompileResult.reset();
    m_opaqueSceneColorPyramidVsCompileResult.reset();
    m_opaqueSceneColorPyramidPsCompileResult.reset();
    m_ssrHiZBasePsCompileResult.reset();
    m_ssrHiZReducePsCompileResult.reset();
    m_ssrTracePsCompileResult.reset();
    m_ssrResolvePsCompileResult.reset();
    m_cameraVelocityPsCompileResult.reset();
    m_objectVelocityVsCompileResult.reset();
    m_rigidObjectVelocityVsCompileResult.reset();
    m_objectVelocityPsCompileResult.reset();
    m_maskedObjectVelocityVsCompileResult.reset();
    m_rigidMaskedObjectVelocityVsCompileResult.reset();
    m_maskedObjectVelocityPsCompileResult.reset();
    m_colorGradingVsCompileResult.reset();
    m_colorGradingPsCompileResult.reset();
    m_chromaticAberrationVsCompileResult.reset();
    m_chromaticAberrationPsCompileResult.reset();
    m_filmGrainVsCompileResult.reset();
    m_filmGrainPsCompileResult.reset();
    m_fxaaVsCompileResult.reset();
    m_fxaaPsCompileResult.reset();
    m_taaVsCompileResult.reset();
    m_taaResolvePsCompileResult.reset();
    m_vignetteVsCompileResult.reset();
    m_vignettePsCompileResult.reset();
    m_uiVsCompileResult.reset();
    m_uiPsCompileResult.reset();
    m_objectVelocityPipeline.Reset();
    m_rigidObjectVelocityPipeline.Reset();
    m_maskedObjectVelocityPipeline.Reset();
    m_rigidMaskedObjectVelocityPipeline.Reset();
    m_shaderProgramLoader.reset();
    m_device = nullptr;
    m_initialized = false;
    m_gpuSceneRasterUnavailableReason.clear();

    RVX_CORE_DEBUG("PipelineCache shutdown");
}

void PipelineCache::RetireOwnerSnapshots(
    const GPUCompletionToken& completion,
    RenderRetirementQueue& retirement)
{
    if (m_objectBindings) m_objectBindings->RetireOwnerSnapshots(completion, retirement);
    m_frameBindings->RetireReplacedOwners(completion, retirement);
}

bool PipelineCache::CompileShaders()
{
    for (auto& shader : m_transportPixelShaders) shader.Reset();
    for (auto& metadata : m_transportPsCompileResults) metadata.reset();
    // Lazy transmission programs belong to this shader generation as well.
    // Lazy temporal programs belong to this shader generation as well.
    for (auto& shader : m_transparentTemporalRasterShaders) shader.Reset();
    for (auto& metadata : m_transparentTemporalRasterMetadata) metadata.reset();
    std::string shaderPath = m_shaderDir + "/DefaultLit.hlsl";
    std::string weightedBlendedOITCompositeShaderPath =
        m_shaderDir + "/Translucency/WeightedBlendedOITComposite.hlsl";
    std::string depthOnlyShaderPath = m_shaderDir + "/DepthOnly.hlsl";
    std::string deferredLightingShaderPath =
        m_shaderDir + "/DeferredLighting.hlsl";
    m_deferredLighting->Configure(
        *m_device, *m_shaderProgramLoader, deferredLightingShaderPath,
        [this](const DeferredLightingPipelineFeedback& feedback)
        {
            m_stats.pipelineCreateCount += feedback.createdPipelineCount;
            if (!feedback.error.empty())
            {
                SetLastError(feedback.error);
            }
        });
    m_deferredLighting->GetEffects().Configure(
        *m_device, m_pipelineStateStore,
        [this](const LightingEffectPipelineFeedback& feedback)
        {
            m_stats.pipelineCreateCount += feedback.created;
            m_stats.pipelineCacheHitCount += feedback.cacheHits;
            m_stats.pipelineCacheMissCount += feedback.cacheMisses;
            if (feedback.stateHash != 0)
            {
                m_stats.lastPipelineStateHash = feedback.stateHash;
            }
            if (!feedback.error.empty() &&
                (!feedback.onlyIfNoError || m_lastError.empty()))
            {
                SetLastError(feedback.error);
            }
        });
    std::string toneMappingShaderPath = m_shaderDir + "/PostProcess/ToneMapping.hlsl";
    std::string screenSpaceOutlineShaderPath =
        m_shaderDir + "/PostProcess/ScreenSpaceOutline.hlsl";
    std::string screenSpaceOutlineVerifierShaderPath =
        m_shaderDir + "/PostProcess/ScreenSpaceOutlineVerifier.hlsl";
    std::string bloomShaderPath = m_shaderDir + "/PostProcess/Bloom.hlsl";
    std::string opaqueSceneColorPyramidShaderPath =
        m_shaderDir + "/PostProcess/OpaqueSceneColorPyramid.hlsl";
    std::string gtaoShaderPath = m_shaderDir + "/Lighting/GTAO.hlsl";
    std::string froxelVolumetricShaderPath =
        m_shaderDir + "/Volumetric/FroxelVolumetricLighting.hlsl";
    std::string ssrShaderPath =
        m_shaderDir + "/Reflection/HiZScreenSpaceReflection.hlsl";
    std::string cameraVelocityShaderPath = m_shaderDir + "/PostProcess/CameraVelocity.hlsl";
    std::string objectVelocityShaderPath = m_shaderDir + "/ObjectVelocity.hlsl";
    std::string colorGradingShaderPath = m_shaderDir + "/PostProcess/ColorGrading.hlsl";
    std::string chromaticAberrationShaderPath = m_shaderDir + "/PostProcess/ChromaticAberration.hlsl";
    std::string filmGrainShaderPath = m_shaderDir + "/PostProcess/FilmGrain.hlsl";
    std::string fxaaShaderPath = m_shaderDir + "/PostProcess/FXAA.hlsl";
    std::string taaShaderPath = m_shaderDir + "/PostProcess/TAA.hlsl";
    std::string exposureShaderPath = m_shaderDir + "/PostProcess/Exposure.hlsl";
    std::string vignetteShaderPath = m_shaderDir + "/PostProcess/Vignette.hlsl";
    std::string uiShaderPath = m_shaderDir + "/UI.hlsl";
    std::string skyboxShaderPath = m_shaderDir + "/Skybox.hlsl";

    RVX_CORE_INFO("PipelineCache: Compiling shaders...");
    RVX_CORE_INFO("  Shader directory: {}", m_shaderDir);
    RVX_CORE_INFO("  Shader path: {}", shaderPath);

    RHIBackendType backend = m_device->GetBackendType();
    const ShaderMacro fullscreenUVYMappingDefine{
        "RVX_FULLSCREEN_UV_Y_MATCHES_CLIP_Y",
        backend == RHIBackendType::Vulkan || backend == RHIBackendType::OpenGL
            ? "1"
            : "0"};
    RVX_CORE_INFO("  Backend type: {}", static_cast<int>(backend));

    RenderShaderLoadDesc vsDesc;
    vsDesc.path = shaderPath;
    vsDesc.entryPoint = "VSMain";
    vsDesc.stage = RHIShaderStage::Vertex;
    vsDesc.backend = backend;
    vsDesc.enableDebugInfo = true;
    if (backend == RHIBackendType::DX11)
    {
        vsDesc.targetProfile = "vs_5_0";
    }

    auto vsResult = m_shaderProgramLoader->LoadFromFile(m_device, vsDesc);
    if (!vsResult.compileResult.success)
    {
        SetLastError("Failed to compile vertex shader: " + vsResult.compileResult.errorMessage);
        return false;
    }

    if (!vsResult.shader)
    {
        SetLastError("Failed to create vertex shader");
        return false;
    }
    m_vertexShader = vsResult.shader;
    m_vsCompileResult = std::make_unique<ShaderProgramMetadata>(std::move(vsResult.compileResult));

    RenderShaderLoadDesc rigidVsDesc = vsDesc;
    rigidVsDesc.entryPoint = "VSMainRigid";
    auto rigidVsResult = m_shaderProgramLoader->LoadFromFile(m_device, rigidVsDesc);
    if (!rigidVsResult.compileResult.success)
    {
        SetLastError("Failed to compile rigid direct vertex shader: " +
                     rigidVsResult.compileResult.errorMessage);
        return false;
    }
    if (!rigidVsResult.shader)
    {
        SetLastError("Failed to create rigid direct vertex shader");
        return false;
    }
    m_rigidVertexShader = rigidVsResult.shader;
    m_rigidVsCompileResult =
        std::make_unique<ShaderProgramMetadata>(std::move(rigidVsResult.compileResult));

    RenderShaderLoadDesc gpuDrivenVsDesc = vsDesc;
    gpuDrivenVsDesc.entryPoint = "VSMainGPUDriven";
    auto gpuDrivenVsResult = m_shaderProgramLoader->LoadFromFile(m_device, gpuDrivenVsDesc);
    if (!gpuDrivenVsResult.compileResult.success)
    {
        SetLastError("Failed to compile GPU-driven vertex shader: " +
                     gpuDrivenVsResult.compileResult.errorMessage);
        return false;
    }
    if (!gpuDrivenVsResult.shader)
    {
        SetLastError("Failed to create GPU-driven vertex shader");
        return false;
    }
    m_gpuDrivenVertexShader = gpuDrivenVsResult.shader;
    m_gpuDrivenVsCompileResult =
        std::make_unique<ShaderProgramMetadata>(std::move(gpuDrivenVsResult.compileResult));

    RenderShaderLoadDesc instancedMaterialVsDesc = vsDesc;
    instancedMaterialVsDesc.entryPoint = "VSMainInstancedMaterial";
    auto instancedMaterialVsResult = m_shaderProgramLoader->LoadFromFile(
        m_device, instancedMaterialVsDesc);
    if (!instancedMaterialVsResult.compileResult.success)
    {
        SetLastError("Failed to compile instanced-material vertex shader: " +
                     instancedMaterialVsResult.compileResult.errorMessage);
        return false;
    }
    if (!instancedMaterialVsResult.shader)
    {
        SetLastError("Failed to create instanced-material vertex shader");
        return false;
    }
    m_instancedMaterialVertexShader = instancedMaterialVsResult.shader;
    m_instancedMaterialVsCompileResult =
        std::make_unique<ShaderProgramMetadata>(
            std::move(instancedMaterialVsResult.compileResult));

    RenderShaderLoadDesc psDesc = vsDesc;
    psDesc.entryPoint = "PSMain";
    psDesc.stage = RHIShaderStage::Pixel;
    if (backend == RHIBackendType::DX11)
    {
        psDesc.targetProfile = "ps_5_0";
    }

    auto psResult = m_shaderProgramLoader->LoadFromFile(m_device, psDesc);
    if (!psResult.compileResult.success)
    {
        SetLastError("Failed to compile pixel shader: " + psResult.compileResult.errorMessage);
        return false;
    }
    if (!psResult.shader)
    {
        SetLastError("Failed to create pixel shader");
        return false;
    }
    m_pixelShader = psResult.shader;
    m_psCompileResult = std::make_unique<ShaderProgramMetadata>(std::move(psResult.compileResult));

    RenderShaderLoadDesc translucencyPsDesc = psDesc;
    translucencyPsDesc.entryPoint = "PSForwardTranslucencyGuarded";
    auto translucencyPsResult = m_shaderProgramLoader->LoadFromFile(
        m_device, translucencyPsDesc);
    if (!translucencyPsResult.compileResult.success || !translucencyPsResult.shader)
    {
        SetLastError("Failed to compile translucent MRT pixel shader: " +
                     translucencyPsResult.compileResult.errorMessage);
        return false;
    }
    m_translucencyPixelShader = translucencyPsResult.shader;
    m_translucencyPsCompileResult = std::make_unique<ShaderProgramMetadata>(
        std::move(translucencyPsResult.compileResult));

    RenderShaderLoadDesc weightedOITPsDesc = psDesc;
    weightedOITPsDesc.entryPoint = "PSWeightedBlendedOIT";
    auto weightedOITPsResult = m_shaderProgramLoader->LoadFromFile(
        m_device, weightedOITPsDesc);
    if (!weightedOITPsResult.compileResult.success ||
        !weightedOITPsResult.shader)
    {
        SetLastError(
            "Failed to compile weighted-blended OIT accumulation pixel shader: " +
            weightedOITPsResult.compileResult.errorMessage);
        return false;
    }
    m_weightedBlendedOITAccumulationPixelShader = weightedOITPsResult.shader;
    m_weightedBlendedOITAccumulationPsCompileResult =
        std::make_unique<ShaderProgramMetadata>(
            std::move(weightedOITPsResult.compileResult));

    RenderShaderLoadDesc forwardSurfacePsDesc = psDesc;
    forwardSurfacePsDesc.entryPoint = "PSForwardSurfaceData";
    auto forwardSurfacePsResult = m_shaderProgramLoader->LoadFromFile(
        m_device, forwardSurfacePsDesc);
    if (!forwardSurfacePsResult.compileResult.success)
    {
        SetLastError("Failed to compile forward surface-data pixel shader: " +
                     forwardSurfacePsResult.compileResult.errorMessage);
        return false;
    }
    if (!forwardSurfacePsResult.shader)
    {
        SetLastError("Failed to create forward surface-data pixel shader");
        return false;
    }
    m_forwardSurfaceDataPixelShader = forwardSurfacePsResult.shader;
    m_forwardSurfaceDataPsCompileResult =
        std::make_unique<ShaderProgramMetadata>(
            std::move(forwardSurfacePsResult.compileResult));

    // Deferred is an explicit production capability of DX12, Vulkan and
    // Metal. Compatibility backends do not compile or advertise this family.
    if (IsProductionDeferredBackend(backend))
    {
        RenderShaderLoadDesc gBufferPsDesc = psDesc;
        gBufferPsDesc.entryPoint = "PSGBuffer";
        auto gBufferPsResult = m_shaderProgramLoader->LoadFromFile(
            m_device, gBufferPsDesc);
        if (!gBufferPsResult.compileResult.success)
        {
            SetLastError("Failed to compile GBuffer pixel shader: " +
                         gBufferPsResult.compileResult.errorMessage);
            return false;
        }
        if (!gBufferPsResult.shader)
        {
            SetLastError("Failed to create GBuffer pixel shader");
            return false;
        }
        m_gBufferPixelShader = gBufferPsResult.shader;
        m_gBufferPsCompileResult =
            std::make_unique<ShaderProgramMetadata>(
                std::move(gBufferPsResult.compileResult));

        std::string deferredLightingError;
        if (!m_deferredLighting->LoadBaseProgram(deferredLightingError))
        {
            SetLastError(std::move(deferredLightingError));
            return false;
        }
    }

    // Histogram metering is an optional compute feature. Its absence is never
    // hidden: ExposureController refuses HistogramAuto when these cooked
    // programs cannot be instantiated. ManualEV100 may still use the resolve
    // program on every backend that exposes compute.
    if (m_device->GetCapabilities().supportsComputePipeline)
    {
        RenderShaderLoadDesc exposureCsDesc;
        exposureCsDesc.path = exposureShaderPath;
        exposureCsDesc.stage = RHIShaderStage::Compute;
        exposureCsDesc.backend = backend;
        exposureCsDesc.enableDebugInfo = true;
        if (backend == RHIBackendType::DX11)
        {
            exposureCsDesc.targetProfile = "cs_5_0";
        }

        const auto loadExposureShader = [this, &exposureCsDesc](
            const char* entryPoint,
            const char* diagnostic,
            RHIShaderRef& outShader,
            std::unique_ptr<ShaderProgramMetadata>& outMetadata) -> bool
        {
            RenderShaderLoadDesc request = exposureCsDesc;
            request.entryPoint = entryPoint;
            RenderShaderLoadResult result =
                m_shaderProgramLoader->LoadFromFile(m_device, request);
            if (!result.compileResult.success)
            {
                SetLastError(std::string("Failed to compile ") + diagnostic +
                             ": " + result.compileResult.errorMessage);
                return false;
            }
            if (!result.shader)
            {
                SetLastError(std::string("Failed to create ") + diagnostic);
                return false;
            }
            outShader = result.shader;
            outMetadata = std::make_unique<ShaderProgramMetadata>(
                std::move(result.compileResult));
            return true;
        };

        if (!loadExposureShader("CSClearHistogram", "exposure histogram-clear compute shader",
                                m_exposureHistogramClearComputeShader,
                                m_exposureHistogramClearCsCompileResult) ||
            !loadExposureShader("CSBuildHistogram", "exposure histogram-build compute shader",
                                m_exposureHistogramBuildComputeShader,
                                m_exposureHistogramBuildCsCompileResult) ||
            !loadExposureShader("CSAdaptExposure", "exposure adaptation compute shader",
                                m_exposureAdaptationComputeShader,
                                m_exposureAdaptationCsCompileResult))
        {
            return false;
        }

        RenderShaderLoadDesc froxelCsDesc = exposureCsDesc;
        froxelCsDesc.path = froxelVolumetricShaderPath;
        // The four entries share b0. A 176-byte program and a 464-byte
        // program must never be interchangeable in a cooked directory.
        froxelCsDesc.defines.push_back({"RVX_FROXEL_VOLUME_LAYOUT", "2"});
        if (!m_deferredLighting->GetEffects().LoadFroxelPrograms(
                *m_shaderProgramLoader, froxelCsDesc))
        {
            return false;
        }
    }

    RenderShaderLoadDesc depthVsDesc = vsDesc;
    depthVsDesc.path = depthOnlyShaderPath;
    depthVsDesc.entryPoint = "VSMain";
    depthVsDesc.stage = RHIShaderStage::Vertex;
    if (backend == RHIBackendType::DX11)
    {
        depthVsDesc.targetProfile = "vs_5_0";
    }

    auto depthVsResult = m_shaderProgramLoader->LoadFromFile(m_device, depthVsDesc);
    if (!depthVsResult.compileResult.success)
    {
        SetLastError("Failed to compile depth-only vertex shader: " + depthVsResult.compileResult.errorMessage);
        return false;
    }
    if (!depthVsResult.shader)
    {
        SetLastError("Failed to create depth-only vertex shader");
        return false;
    }
    m_depthOnlyVertexShader = depthVsResult.shader;
    m_depthOnlyVsCompileResult = std::make_unique<ShaderProgramMetadata>(std::move(depthVsResult.compileResult));

    RenderShaderLoadDesc rigidDepthVsDesc = depthVsDesc;
    rigidDepthVsDesc.entryPoint = "VSMainRigid";
    auto rigidDepthVsResult =
        m_shaderProgramLoader->LoadFromFile(m_device, rigidDepthVsDesc);
    if (!rigidDepthVsResult.compileResult.success)
    {
        SetLastError("Failed to compile rigid depth-only vertex shader: " +
                     rigidDepthVsResult.compileResult.errorMessage);
        return false;
    }
    if (!rigidDepthVsResult.shader)
    {
        SetLastError("Failed to create rigid depth-only vertex shader");
        return false;
    }
    m_rigidDepthOnlyVertexShader = rigidDepthVsResult.shader;
    m_rigidDepthOnlyVsCompileResult =
        std::make_unique<ShaderProgramMetadata>(
            std::move(rigidDepthVsResult.compileResult));

    RenderShaderLoadDesc maskedDepthVsDesc = depthVsDesc;
    maskedDepthVsDesc.entryPoint = "VSMainMasked";
    auto maskedDepthVsResult =
        m_shaderProgramLoader->LoadFromFile(m_device, maskedDepthVsDesc);
    if (!maskedDepthVsResult.compileResult.success)
    {
        SetLastError("Failed to compile masked depth-only vertex shader: " +
                     maskedDepthVsResult.compileResult.errorMessage);
        return false;
    }
    if (!maskedDepthVsResult.shader)
    {
        SetLastError("Failed to create masked depth-only vertex shader");
        return false;
    }
    m_maskedDepthOnlyVertexShader = maskedDepthVsResult.shader;
    m_maskedDepthOnlyVsCompileResult =
        std::make_unique<ShaderProgramMetadata>(
            std::move(maskedDepthVsResult.compileResult));

    RenderShaderLoadDesc rigidMaskedDepthVsDesc = depthVsDesc;
    rigidMaskedDepthVsDesc.entryPoint = "VSMainMaskedRigid";
    auto rigidMaskedDepthVsResult =
        m_shaderProgramLoader->LoadFromFile(m_device, rigidMaskedDepthVsDesc);
    if (!rigidMaskedDepthVsResult.compileResult.success)
    {
        SetLastError(
            "Failed to compile rigid masked depth-only vertex shader: " +
            rigidMaskedDepthVsResult.compileResult.errorMessage);
        return false;
    }
    if (!rigidMaskedDepthVsResult.shader)
    {
        SetLastError(
            "Failed to create rigid masked depth-only vertex shader");
        return false;
    }
    m_rigidMaskedDepthOnlyVertexShader =
        rigidMaskedDepthVsResult.shader;
    m_rigidMaskedDepthOnlyVsCompileResult =
        std::make_unique<ShaderProgramMetadata>(
            std::move(rigidMaskedDepthVsResult.compileResult));

    RenderShaderLoadDesc maskedDepthPsDesc = depthVsDesc;
    maskedDepthPsDesc.entryPoint = "PSMainMasked";
    maskedDepthPsDesc.stage = RHIShaderStage::Pixel;
    if (backend == RHIBackendType::DX11)
    {
        maskedDepthPsDesc.targetProfile = "ps_5_0";
    }
    auto maskedDepthPsResult =
        m_shaderProgramLoader->LoadFromFile(m_device, maskedDepthPsDesc);
    if (!maskedDepthPsResult.compileResult.success)
    {
        SetLastError("Failed to compile masked depth-only pixel shader: " +
                     maskedDepthPsResult.compileResult.errorMessage);
        return false;
    }
    if (!maskedDepthPsResult.shader)
    {
        SetLastError("Failed to create masked depth-only pixel shader");
        return false;
    }
    m_maskedDepthOnlyPixelShader = maskedDepthPsResult.shader;
    m_maskedDepthOnlyPsCompileResult =
        std::make_unique<ShaderProgramMetadata>(
            std::move(maskedDepthPsResult.compileResult));

    RenderShaderLoadDesc gpuDrivenDepthVsDesc = depthVsDesc;
    gpuDrivenDepthVsDesc.entryPoint = "VSMainGPUDriven";
    auto gpuDrivenDepthVsResult = m_shaderProgramLoader->LoadFromFile(m_device, gpuDrivenDepthVsDesc);
    if (!gpuDrivenDepthVsResult.compileResult.success)
    {
        SetLastError("Failed to compile GPU-driven depth-only vertex shader: " +
                     gpuDrivenDepthVsResult.compileResult.errorMessage);
        return false;
    }
    if (!gpuDrivenDepthVsResult.shader)
    {
        SetLastError("Failed to create GPU-driven depth-only vertex shader");
        return false;
    }
    m_gpuDrivenDepthOnlyVertexShader = gpuDrivenDepthVsResult.shader;
    m_gpuDrivenDepthOnlyVsCompileResult =
        std::make_unique<ShaderProgramMetadata>(std::move(gpuDrivenDepthVsResult.compileResult));

    const bool compileGPUSceneRasterShaders =
        backend == RHIBackendType::DX12 ||
        backend == RHIBackendType::Vulkan ||
        backend == RHIBackendType::Metal;
    if (!compileGPUSceneRasterShaders)
    {
        DisableGPUSceneRaster(
            "GPU-scene raster shaders are not qualified for this compatibility backend");
    }
    else
    {
        RenderShaderLoadDesc gpuSceneVsDesc = vsDesc;
        gpuSceneVsDesc.entryPoint = "VSMainGPUScene";
        gpuSceneVsDesc.defines.push_back({"RVX_GPU_SCENE_RASTER", "1"});
        auto gpuSceneVsResult = m_shaderProgramLoader->LoadFromFile(m_device, gpuSceneVsDesc);
        if (!gpuSceneVsResult.compileResult.success)
        {
            DisableGPUSceneRaster("Failed to compile GPU-scene DefaultLit vertex shader: " +
                                  gpuSceneVsResult.compileResult.errorMessage);
        }
        else if (!gpuSceneVsResult.shader)
        {
            DisableGPUSceneRaster("Failed to create GPU-scene DefaultLit vertex shader");
        }
        else
        {
            RenderShaderLoadDesc gpuSceneInstancedMaterialVsDesc = gpuSceneVsDesc;
            gpuSceneInstancedMaterialVsDesc.entryPoint =
                "VSMainGPUSceneInstancedMaterial";
            auto gpuSceneInstancedMaterialVsResult = m_shaderProgramLoader->LoadFromFile(
                m_device, gpuSceneInstancedMaterialVsDesc);
            if (!gpuSceneInstancedMaterialVsResult.compileResult.success)
            {
                DisableGPUSceneRaster(
                    "Failed to compile GPU-scene instanced-material vertex shader: " +
                    gpuSceneInstancedMaterialVsResult.compileResult.errorMessage);
            }
            else if (!gpuSceneInstancedMaterialVsResult.shader)
            {
                DisableGPUSceneRaster(
                    "Failed to create GPU-scene instanced-material vertex shader");
            }
            else
            {
                RenderShaderLoadDesc gpuSceneDepthVsDesc = depthVsDesc;
                gpuSceneDepthVsDesc.entryPoint = "VSMainGPUScene";
                gpuSceneDepthVsDesc.defines.push_back({"RVX_GPU_SCENE_RASTER", "1"});
                auto gpuSceneDepthVsResult = m_shaderProgramLoader->LoadFromFile(
                    m_device, gpuSceneDepthVsDesc);
                if (!gpuSceneDepthVsResult.compileResult.success)
                {
                    DisableGPUSceneRaster(
                        "Failed to compile GPU-scene DepthOnly vertex shader: " +
                        gpuSceneDepthVsResult.compileResult.errorMessage);
                }
                else if (!gpuSceneDepthVsResult.shader)
                {
                    DisableGPUSceneRaster(
                        "Failed to create GPU-scene DepthOnly vertex shader");
                }
                else
                {
                    m_gpuSceneVertexShader = gpuSceneVsResult.shader;
                    m_gpuSceneVsCompileResult = std::make_unique<ShaderProgramMetadata>(
                        std::move(gpuSceneVsResult.compileResult));
                    m_gpuSceneInstancedMaterialVertexShader =
                        gpuSceneInstancedMaterialVsResult.shader;
                    m_gpuSceneInstancedMaterialVsCompileResult =
                        std::make_unique<ShaderProgramMetadata>(std::move(
                            gpuSceneInstancedMaterialVsResult.compileResult));
                    m_gpuSceneDepthOnlyVertexShader = gpuSceneDepthVsResult.shader;
                    m_gpuSceneDepthOnlyVsCompileResult =
                        std::make_unique<ShaderProgramMetadata>(
                            std::move(gpuSceneDepthVsResult.compileResult));
                }
            }
        }
    }

    RenderShaderLoadDesc weightedOITCompositeVsDesc = vsDesc;
    weightedOITCompositeVsDesc.path = weightedBlendedOITCompositeShaderPath;
    weightedOITCompositeVsDesc.entryPoint = "VSMain";
    weightedOITCompositeVsDesc.stage = RHIShaderStage::Vertex;
    weightedOITCompositeVsDesc.defines.push_back(fullscreenUVYMappingDefine);
    if (backend == RHIBackendType::DX11)
    {
        weightedOITCompositeVsDesc.targetProfile = "vs_5_0";
    }
    auto weightedOITCompositeVsResult = m_shaderProgramLoader->LoadFromFile(
        m_device, weightedOITCompositeVsDesc);
    if (!weightedOITCompositeVsResult.compileResult.success ||
        !weightedOITCompositeVsResult.shader)
    {
        SetLastError(
            "Failed to compile weighted-blended OIT composite vertex shader: " +
            weightedOITCompositeVsResult.compileResult.errorMessage);
        return false;
    }
    m_weightedBlendedOITCompositeVertexShader =
        weightedOITCompositeVsResult.shader;
    m_weightedBlendedOITCompositeVsCompileResult =
        std::make_unique<ShaderProgramMetadata>(
            std::move(weightedOITCompositeVsResult.compileResult));

    RenderShaderLoadDesc weightedOITCompositePsDesc =
        weightedOITCompositeVsDesc;
    weightedOITCompositePsDesc.entryPoint = "PSMain";
    weightedOITCompositePsDesc.stage = RHIShaderStage::Pixel;
    if (backend == RHIBackendType::DX11)
    {
        weightedOITCompositePsDesc.targetProfile = "ps_5_0";
    }
    auto weightedOITCompositePsResult = m_shaderProgramLoader->LoadFromFile(
        m_device, weightedOITCompositePsDesc);
    if (!weightedOITCompositePsResult.compileResult.success ||
        !weightedOITCompositePsResult.shader)
    {
        SetLastError(
            "Failed to compile weighted-blended OIT composite pixel shader: " +
            weightedOITCompositePsResult.compileResult.errorMessage);
        return false;
    }
    m_weightedBlendedOITCompositePixelShader =
        weightedOITCompositePsResult.shader;
    m_weightedBlendedOITCompositePsCompileResult =
        std::make_unique<ShaderProgramMetadata>(
            std::move(weightedOITCompositePsResult.compileResult));

    RenderShaderLoadDesc toneMappingVsDesc = vsDesc;
    toneMappingVsDesc.path = toneMappingShaderPath;
    toneMappingVsDesc.entryPoint = "VSMain";
    toneMappingVsDesc.stage = RHIShaderStage::Vertex;
    toneMappingVsDesc.defines.push_back(fullscreenUVYMappingDefine);
    if (backend == RHIBackendType::DX11)
    {
        toneMappingVsDesc.targetProfile = "vs_5_0";
    }

    auto toneMappingVsResult = m_shaderProgramLoader->LoadFromFile(m_device, toneMappingVsDesc);
    if (!toneMappingVsResult.compileResult.success)
    {
        SetLastError("Failed to compile ToneMapping vertex shader: " + toneMappingVsResult.compileResult.errorMessage);
        return false;
    }
    if (!toneMappingVsResult.shader)
    {
        SetLastError("Failed to create ToneMapping vertex shader");
        return false;
    }
    m_toneMappingVertexShader = toneMappingVsResult.shader;
    m_toneMappingVsCompileResult =
        std::make_unique<ShaderProgramMetadata>(std::move(toneMappingVsResult.compileResult));

    // ScreenSpaceOutline deliberately reuses the ToneMapping fullscreen
    // vertex program, but owns its pixel shader and descriptor ABI. Keep the
    // fullscreen clip-Y define on the pixel request as well so every cooked
    // program key is unambiguous across backends.
    RenderShaderLoadDesc screenSpaceOutlinePsDesc = toneMappingVsDesc;
    screenSpaceOutlinePsDesc.path = screenSpaceOutlineShaderPath;
    screenSpaceOutlinePsDesc.entryPoint = "PSMain";
    screenSpaceOutlinePsDesc.stage = RHIShaderStage::Pixel;
    if (backend == RHIBackendType::DX11)
    {
        screenSpaceOutlinePsDesc.targetProfile = "ps_5_0";
    }

    auto screenSpaceOutlinePsResult = m_shaderProgramLoader->LoadFromFile(
        m_device, screenSpaceOutlinePsDesc);
    if (!screenSpaceOutlinePsResult.compileResult.success)
    {
        SetLastError("Failed to compile ScreenSpaceOutline pixel shader: " +
                     screenSpaceOutlinePsResult.compileResult.errorMessage);
        return false;
    }
    if (!screenSpaceOutlinePsResult.shader)
    {
        SetLastError("Failed to create ScreenSpaceOutline pixel shader");
        return false;
    }
    m_screenSpaceOutlinePixelShader = screenSpaceOutlinePsResult.shader;
    m_screenSpaceOutlinePsCompileResult =
        std::make_unique<ShaderProgramMetadata>(
            std::move(screenSpaceOutlinePsResult.compileResult));

    RenderShaderLoadDesc screenSpaceOutlineVerifierPsDesc =
        screenSpaceOutlinePsDesc;
    screenSpaceOutlineVerifierPsDesc.path = screenSpaceOutlineVerifierShaderPath;
    auto screenSpaceOutlineVerifierPsResult =
        m_shaderProgramLoader->LoadFromFile(
            m_device, screenSpaceOutlineVerifierPsDesc);
    if (!screenSpaceOutlineVerifierPsResult.compileResult.success)
    {
        SetLastError("Failed to compile ScreenSpaceOutline verifier pixel shader: " +
                     screenSpaceOutlineVerifierPsResult.compileResult.errorMessage);
        return false;
    }
    if (!screenSpaceOutlineVerifierPsResult.shader)
    {
        SetLastError("Failed to create ScreenSpaceOutline verifier pixel shader");
        return false;
    }
    m_screenSpaceOutlineVerifierPixelShader =
        screenSpaceOutlineVerifierPsResult.shader;
    m_screenSpaceOutlineVerifierPsCompileResult =
        std::make_unique<ShaderProgramMetadata>(
            std::move(screenSpaceOutlineVerifierPsResult.compileResult));

    std::string toneBloomError;
    if (!m_toneBloom->LoadPrograms(
            *m_shaderProgramLoader, toneMappingVsDesc, m_toneMappingVertexShader,
            ComputeShaderHash(m_toneMappingVsCompileResult.get()),
            bloomShaderPath, toneBloomError))
    {
        SetLastError(std::move(toneBloomError));
        return false;
    }

    RenderShaderLoadDesc opaqueSceneColorPyramidVsDesc = toneMappingVsDesc;
    opaqueSceneColorPyramidVsDesc.path = opaqueSceneColorPyramidShaderPath;
    auto opaqueSceneColorPyramidVsResult =
        m_shaderProgramLoader->LoadFromFile(
            m_device, opaqueSceneColorPyramidVsDesc);
    if (!opaqueSceneColorPyramidVsResult.compileResult.success)
    {
        SetLastError("Failed to compile opaque scene-color pyramid vertex shader: " +
                     opaqueSceneColorPyramidVsResult.compileResult.errorMessage);
        return false;
    }
    if (!opaqueSceneColorPyramidVsResult.shader)
    {
        SetLastError("Failed to create opaque scene-color pyramid vertex shader");
        return false;
    }
    m_opaqueSceneColorPyramidVertexShader =
        opaqueSceneColorPyramidVsResult.shader;
    m_opaqueSceneColorPyramidVsCompileResult =
        std::make_unique<ShaderProgramMetadata>(
            std::move(opaqueSceneColorPyramidVsResult.compileResult));

    RenderShaderLoadDesc opaqueSceneColorPyramidPsDesc =
        opaqueSceneColorPyramidVsDesc;
    opaqueSceneColorPyramidPsDesc.entryPoint = "PSMain";
    opaqueSceneColorPyramidPsDesc.stage = RHIShaderStage::Pixel;
    if (backend == RHIBackendType::DX11)
    {
        opaqueSceneColorPyramidPsDesc.targetProfile = "ps_5_0";
    }
    auto opaqueSceneColorPyramidPsResult =
        m_shaderProgramLoader->LoadFromFile(
            m_device, opaqueSceneColorPyramidPsDesc);
    if (!opaqueSceneColorPyramidPsResult.compileResult.success)
    {
        SetLastError("Failed to compile opaque scene-color pyramid pixel shader: " +
                     opaqueSceneColorPyramidPsResult.compileResult.errorMessage);
        return false;
    }
    if (!opaqueSceneColorPyramidPsResult.shader)
    {
        SetLastError("Failed to create opaque scene-color pyramid pixel shader");
        return false;
    }
    m_opaqueSceneColorPyramidPixelShader =
        opaqueSceneColorPyramidPsResult.shader;
    m_opaqueSceneColorPyramidPsCompileResult =
        std::make_unique<ShaderProgramMetadata>(
            std::move(opaqueSceneColorPyramidPsResult.compileResult));

    RenderShaderLoadDesc gtaoDesc = vsDesc;
    gtaoDesc.path = gtaoShaderPath;
    gtaoDesc.stage = RHIShaderStage::Pixel;
    gtaoDesc.defines.push_back(fullscreenUVYMappingDefine);
    if (backend == RHIBackendType::DX11)
    {
        gtaoDesc.targetProfile = "ps_5_0";
    }
    if (!m_deferredLighting->GetEffects().LoadGTAOPrograms(
            *m_shaderProgramLoader, gtaoDesc, m_toneMappingVertexShader,
            ComputeShaderHash(m_toneMappingVsCompileResult.get())))
    {
        return false;
    }

    const auto loadSSRPixelProgram =
        [this, &vsDesc, &ssrShaderPath, backend,
         &fullscreenUVYMappingDefine](
            const char* entryPoint,
            const char* displayName,
            RHIShaderRef& outShader,
            std::unique_ptr<ShaderProgramMetadata>& outMetadata) -> bool
        {
            RenderShaderLoadDesc desc = vsDesc;
            desc.path = ssrShaderPath;
            desc.entryPoint = entryPoint;
            desc.stage = RHIShaderStage::Pixel;
            desc.defines.push_back(fullscreenUVYMappingDefine);
            if (backend == RHIBackendType::DX11)
            {
                desc.targetProfile = "ps_5_0";
            }

            auto result = m_shaderProgramLoader->LoadFromFile(m_device, desc);
            if (!result.compileResult.success)
            {
                SetLastError(std::string("Failed to compile SSR ") +
                             displayName + " pixel shader: " +
                             result.compileResult.errorMessage);
                return false;
            }
            if (!result.shader)
            {
                SetLastError(std::string("Failed to create SSR ") +
                             displayName + " pixel shader");
                return false;
            }
            outShader = result.shader;
            outMetadata = std::make_unique<ShaderProgramMetadata>(
                std::move(result.compileResult));
            return true;
        };

    if (!loadSSRPixelProgram("PSHiZBase", "Hi-Z base",
                             m_ssrHiZBasePixelShader,
                             m_ssrHiZBasePsCompileResult) ||
        !loadSSRPixelProgram("PSHiZReduce", "Hi-Z reduction",
                             m_ssrHiZReducePixelShader,
                             m_ssrHiZReducePsCompileResult) ||
        !loadSSRPixelProgram("PSTrace", "Hi-Z trace",
                             m_ssrTracePixelShader,
                             m_ssrTracePsCompileResult) ||
        !loadSSRPixelProgram("PSResolve", "reflection resolve",
                             m_ssrResolvePixelShader,
                             m_ssrResolvePsCompileResult))
    {
        return false;
    }

    RenderShaderLoadDesc cameraVelocityPsDesc = vsDesc;
    cameraVelocityPsDesc.path = cameraVelocityShaderPath;
    cameraVelocityPsDesc.entryPoint = "PSMain";
    cameraVelocityPsDesc.stage = RHIShaderStage::Pixel;
    if (backend == RHIBackendType::DX11)
    {
        cameraVelocityPsDesc.targetProfile = "ps_5_0";
    }

    auto cameraVelocityPsResult = m_shaderProgramLoader->LoadFromFile(m_device, cameraVelocityPsDesc);
    if (!cameraVelocityPsResult.compileResult.success)
    {
        SetLastError("Failed to compile CameraVelocity pixel shader: " +
                     cameraVelocityPsResult.compileResult.errorMessage);
        return false;
    }
    if (!cameraVelocityPsResult.shader)
    {
        SetLastError("Failed to create CameraVelocity pixel shader");
        return false;
    }
    m_cameraVelocityPixelShader = cameraVelocityPsResult.shader;
    m_cameraVelocityPsCompileResult =
        std::make_unique<ShaderProgramMetadata>(std::move(cameraVelocityPsResult.compileResult));

    RenderShaderLoadDesc objectVelocityVsDesc = vsDesc;
    objectVelocityVsDesc.path = objectVelocityShaderPath;
    objectVelocityVsDesc.entryPoint = "VSMain";
    objectVelocityVsDesc.stage = RHIShaderStage::Vertex;
    if (backend == RHIBackendType::DX11)
    {
        objectVelocityVsDesc.targetProfile = "vs_5_0";
    }

    auto objectVelocityVsResult = m_shaderProgramLoader->LoadFromFile(m_device, objectVelocityVsDesc);
    if (!objectVelocityVsResult.compileResult.success)
    {
        SetLastError("Failed to compile ObjectVelocity vertex shader: " +
                     objectVelocityVsResult.compileResult.errorMessage);
        return false;
    }
    if (!objectVelocityVsResult.shader)
    {
        SetLastError("Failed to create ObjectVelocity vertex shader");
        return false;
    }
    m_objectVelocityVertexShader = objectVelocityVsResult.shader;
    m_objectVelocityVsCompileResult =
        std::make_unique<ShaderProgramMetadata>(std::move(objectVelocityVsResult.compileResult));

    RenderShaderLoadDesc rigidObjectVelocityVsDesc = objectVelocityVsDesc;
    rigidObjectVelocityVsDesc.entryPoint = "VSMainRigid";
    auto rigidObjectVelocityVsResult =
        m_shaderProgramLoader->LoadFromFile(m_device, rigidObjectVelocityVsDesc);
    if (!rigidObjectVelocityVsResult.compileResult.success)
    {
        SetLastError("Failed to compile rigid ObjectVelocity vertex shader: " +
                     rigidObjectVelocityVsResult.compileResult.errorMessage);
        return false;
    }
    if (!rigidObjectVelocityVsResult.shader)
    {
        SetLastError("Failed to create rigid ObjectVelocity vertex shader");
        return false;
    }
    m_rigidObjectVelocityVertexShader = rigidObjectVelocityVsResult.shader;
    m_rigidObjectVelocityVsCompileResult =
        std::make_unique<ShaderProgramMetadata>(
            std::move(rigidObjectVelocityVsResult.compileResult));

    RenderShaderLoadDesc objectVelocityPsDesc = objectVelocityVsDesc;
    objectVelocityPsDesc.entryPoint = "PSMain";
    objectVelocityPsDesc.stage = RHIShaderStage::Pixel;
    if (backend == RHIBackendType::DX11)
    {
        objectVelocityPsDesc.targetProfile = "ps_5_0";
    }

    auto objectVelocityPsResult = m_shaderProgramLoader->LoadFromFile(m_device, objectVelocityPsDesc);
    if (!objectVelocityPsResult.compileResult.success)
    {
        SetLastError("Failed to compile ObjectVelocity pixel shader: " +
                     objectVelocityPsResult.compileResult.errorMessage);
        return false;
    }
    if (!objectVelocityPsResult.shader)
    {
        SetLastError("Failed to create ObjectVelocity pixel shader");
        return false;
    }
    m_objectVelocityPixelShader = objectVelocityPsResult.shader;
    m_objectVelocityPsCompileResult =
        std::make_unique<ShaderProgramMetadata>(std::move(objectVelocityPsResult.compileResult));

    RenderShaderLoadDesc maskedObjectVelocityVsDesc = objectVelocityVsDesc;
    maskedObjectVelocityVsDesc.entryPoint = "VSMainMasked";
    auto maskedObjectVelocityVsResult = m_shaderProgramLoader->LoadFromFile(m_device, maskedObjectVelocityVsDesc);
    if (!maskedObjectVelocityVsResult.compileResult.success)
    {
        SetLastError("Failed to compile masked ObjectVelocity vertex shader: " +
                     maskedObjectVelocityVsResult.compileResult.errorMessage);
        return false;
    }
    if (!maskedObjectVelocityVsResult.shader)
    {
        SetLastError("Failed to create masked ObjectVelocity vertex shader");
        return false;
    }
    m_maskedObjectVelocityVertexShader = maskedObjectVelocityVsResult.shader;
    m_maskedObjectVelocityVsCompileResult =
        std::make_unique<ShaderProgramMetadata>(std::move(maskedObjectVelocityVsResult.compileResult));

    RenderShaderLoadDesc rigidMaskedObjectVelocityVsDesc = objectVelocityVsDesc;
    rigidMaskedObjectVelocityVsDesc.entryPoint = "VSMainMaskedRigid";
    auto rigidMaskedObjectVelocityVsResult =
        m_shaderProgramLoader->LoadFromFile(
            m_device, rigidMaskedObjectVelocityVsDesc);
    if (!rigidMaskedObjectVelocityVsResult.compileResult.success)
    {
        SetLastError(
            "Failed to compile rigid masked ObjectVelocity vertex shader: " +
            rigidMaskedObjectVelocityVsResult.compileResult.errorMessage);
        return false;
    }
    if (!rigidMaskedObjectVelocityVsResult.shader)
    {
        SetLastError(
            "Failed to create rigid masked ObjectVelocity vertex shader");
        return false;
    }
    m_rigidMaskedObjectVelocityVertexShader =
        rigidMaskedObjectVelocityVsResult.shader;
    m_rigidMaskedObjectVelocityVsCompileResult =
        std::make_unique<ShaderProgramMetadata>(
            std::move(rigidMaskedObjectVelocityVsResult.compileResult));

    RenderShaderLoadDesc maskedObjectVelocityPsDesc = objectVelocityPsDesc;
    maskedObjectVelocityPsDesc.entryPoint = "PSMainMasked";
    auto maskedObjectVelocityPsResult = m_shaderProgramLoader->LoadFromFile(m_device, maskedObjectVelocityPsDesc);
    if (!maskedObjectVelocityPsResult.compileResult.success)
    {
        SetLastError("Failed to compile masked ObjectVelocity pixel shader: " +
                     maskedObjectVelocityPsResult.compileResult.errorMessage);
        return false;
    }
    if (!maskedObjectVelocityPsResult.shader)
    {
        SetLastError("Failed to create masked ObjectVelocity pixel shader");
        return false;
    }
    m_maskedObjectVelocityPixelShader = maskedObjectVelocityPsResult.shader;
    m_maskedObjectVelocityPsCompileResult =
        std::make_unique<ShaderProgramMetadata>(std::move(maskedObjectVelocityPsResult.compileResult));

    if (!m_rayTracingPipelines->LoadReflectionPostPrograms(vsDesc, fullscreenUVYMappingDefine))
    {
        return false;
    }

    RenderShaderLoadDesc colorGradingVsDesc = vsDesc;
    colorGradingVsDesc.path = colorGradingShaderPath;
    colorGradingVsDesc.entryPoint = "VSMain";
    colorGradingVsDesc.stage = RHIShaderStage::Vertex;
    colorGradingVsDesc.defines.push_back(fullscreenUVYMappingDefine);
    if (backend == RHIBackendType::DX11)
    {
        colorGradingVsDesc.targetProfile = "vs_5_0";
    }

    auto colorGradingVsResult = m_shaderProgramLoader->LoadFromFile(m_device, colorGradingVsDesc);
    if (!colorGradingVsResult.compileResult.success)
    {
        SetLastError("Failed to compile ColorGrading vertex shader: " + colorGradingVsResult.compileResult.errorMessage);
        return false;
    }
    if (!colorGradingVsResult.shader)
    {
        SetLastError("Failed to create ColorGrading vertex shader");
        return false;
    }
    m_colorGradingVertexShader = colorGradingVsResult.shader;
    m_colorGradingVsCompileResult =
        std::make_unique<ShaderProgramMetadata>(std::move(colorGradingVsResult.compileResult));

    RenderShaderLoadDesc colorGradingPsDesc = colorGradingVsDesc;
    colorGradingPsDesc.entryPoint = "PSMain";
    colorGradingPsDesc.stage = RHIShaderStage::Pixel;
    if (backend == RHIBackendType::DX11)
    {
        colorGradingPsDesc.targetProfile = "ps_5_0";
    }

    auto colorGradingPsResult = m_shaderProgramLoader->LoadFromFile(m_device, colorGradingPsDesc);
    if (!colorGradingPsResult.compileResult.success)
    {
        SetLastError("Failed to compile ColorGrading pixel shader: " + colorGradingPsResult.compileResult.errorMessage);
        return false;
    }
    if (!colorGradingPsResult.shader)
    {
        SetLastError("Failed to create ColorGrading pixel shader");
        return false;
    }
    m_colorGradingPixelShader = colorGradingPsResult.shader;
    m_colorGradingPsCompileResult =
        std::make_unique<ShaderProgramMetadata>(std::move(colorGradingPsResult.compileResult));

    RenderShaderLoadDesc chromaticAberrationVsDesc = vsDesc;
    chromaticAberrationVsDesc.path = chromaticAberrationShaderPath;
    chromaticAberrationVsDesc.entryPoint = "VSMain";
    chromaticAberrationVsDesc.stage = RHIShaderStage::Vertex;
    chromaticAberrationVsDesc.defines.push_back(fullscreenUVYMappingDefine);
    if (backend == RHIBackendType::DX11)
    {
        chromaticAberrationVsDesc.targetProfile = "vs_5_0";
    }

    auto chromaticAberrationVsResult = m_shaderProgramLoader->LoadFromFile(m_device, chromaticAberrationVsDesc);
    if (!chromaticAberrationVsResult.compileResult.success)
    {
        SetLastError("Failed to compile ChromaticAberration vertex shader: " +
                     chromaticAberrationVsResult.compileResult.errorMessage);
        return false;
    }
    if (!chromaticAberrationVsResult.shader)
    {
        SetLastError("Failed to create ChromaticAberration vertex shader");
        return false;
    }
    m_chromaticAberrationVertexShader = chromaticAberrationVsResult.shader;
    m_chromaticAberrationVsCompileResult =
        std::make_unique<ShaderProgramMetadata>(std::move(chromaticAberrationVsResult.compileResult));

    RenderShaderLoadDesc chromaticAberrationPsDesc = chromaticAberrationVsDesc;
    chromaticAberrationPsDesc.entryPoint = "PSMain";
    chromaticAberrationPsDesc.stage = RHIShaderStage::Pixel;
    if (backend == RHIBackendType::DX11)
    {
        chromaticAberrationPsDesc.targetProfile = "ps_5_0";
    }

    auto chromaticAberrationPsResult = m_shaderProgramLoader->LoadFromFile(m_device, chromaticAberrationPsDesc);
    if (!chromaticAberrationPsResult.compileResult.success)
    {
        SetLastError("Failed to compile ChromaticAberration pixel shader: " +
                     chromaticAberrationPsResult.compileResult.errorMessage);
        return false;
    }
    if (!chromaticAberrationPsResult.shader)
    {
        SetLastError("Failed to create ChromaticAberration pixel shader");
        return false;
    }
    m_chromaticAberrationPixelShader = chromaticAberrationPsResult.shader;
    m_chromaticAberrationPsCompileResult =
        std::make_unique<ShaderProgramMetadata>(std::move(chromaticAberrationPsResult.compileResult));

    RenderShaderLoadDesc filmGrainVsDesc = vsDesc;
    filmGrainVsDesc.path = filmGrainShaderPath;
    filmGrainVsDesc.entryPoint = "VSMain";
    filmGrainVsDesc.stage = RHIShaderStage::Vertex;
    filmGrainVsDesc.defines.push_back(fullscreenUVYMappingDefine);
    if (backend == RHIBackendType::DX11)
    {
        filmGrainVsDesc.targetProfile = "vs_5_0";
    }

    auto filmGrainVsResult = m_shaderProgramLoader->LoadFromFile(m_device, filmGrainVsDesc);
    if (!filmGrainVsResult.compileResult.success)
    {
        SetLastError("Failed to compile FilmGrain vertex shader: " + filmGrainVsResult.compileResult.errorMessage);
        return false;
    }
    if (!filmGrainVsResult.shader)
    {
        SetLastError("Failed to create FilmGrain vertex shader");
        return false;
    }
    m_filmGrainVertexShader = filmGrainVsResult.shader;
    m_filmGrainVsCompileResult =
        std::make_unique<ShaderProgramMetadata>(std::move(filmGrainVsResult.compileResult));

    RenderShaderLoadDesc filmGrainPsDesc = filmGrainVsDesc;
    filmGrainPsDesc.entryPoint = "PSMain";
    filmGrainPsDesc.stage = RHIShaderStage::Pixel;
    if (backend == RHIBackendType::DX11)
    {
        filmGrainPsDesc.targetProfile = "ps_5_0";
    }

    auto filmGrainPsResult = m_shaderProgramLoader->LoadFromFile(m_device, filmGrainPsDesc);
    if (!filmGrainPsResult.compileResult.success)
    {
        SetLastError("Failed to compile FilmGrain pixel shader: " + filmGrainPsResult.compileResult.errorMessage);
        return false;
    }
    if (!filmGrainPsResult.shader)
    {
        SetLastError("Failed to create FilmGrain pixel shader");
        return false;
    }
    m_filmGrainPixelShader = filmGrainPsResult.shader;
    m_filmGrainPsCompileResult =
        std::make_unique<ShaderProgramMetadata>(std::move(filmGrainPsResult.compileResult));

    RenderShaderLoadDesc fxaaVsDesc = vsDesc;
    fxaaVsDesc.path = fxaaShaderPath;
    fxaaVsDesc.entryPoint = "VSMain";
    fxaaVsDesc.stage = RHIShaderStage::Vertex;
    fxaaVsDesc.defines.push_back(fullscreenUVYMappingDefine);
    if (backend == RHIBackendType::DX11)
    {
        fxaaVsDesc.targetProfile = "vs_5_0";
    }

    auto fxaaVsResult = m_shaderProgramLoader->LoadFromFile(m_device, fxaaVsDesc);
    if (!fxaaVsResult.compileResult.success)
    {
        SetLastError("Failed to compile FXAA vertex shader: " + fxaaVsResult.compileResult.errorMessage);
        return false;
    }
    if (!fxaaVsResult.shader)
    {
        SetLastError("Failed to create FXAA vertex shader");
        return false;
    }
    m_fxaaVertexShader = fxaaVsResult.shader;
    m_fxaaVsCompileResult = std::make_unique<ShaderProgramMetadata>(std::move(fxaaVsResult.compileResult));

    RenderShaderLoadDesc fxaaPsDesc = fxaaVsDesc;
    fxaaPsDesc.entryPoint = "PSMain";
    fxaaPsDesc.stage = RHIShaderStage::Pixel;
    if (backend == RHIBackendType::DX11)
    {
        fxaaPsDesc.targetProfile = "ps_5_0";
    }

    auto fxaaPsResult = m_shaderProgramLoader->LoadFromFile(m_device, fxaaPsDesc);
    if (!fxaaPsResult.compileResult.success)
    {
        SetLastError("Failed to compile FXAA pixel shader: " + fxaaPsResult.compileResult.errorMessage);
        return false;
    }
    if (!fxaaPsResult.shader)
    {
        SetLastError("Failed to create FXAA pixel shader");
        return false;
    }
    m_fxaaPixelShader = fxaaPsResult.shader;
    m_fxaaPsCompileResult = std::make_unique<ShaderProgramMetadata>(std::move(fxaaPsResult.compileResult));

    RenderShaderLoadDesc taaVsDesc = vsDesc;
    taaVsDesc.path = taaShaderPath;
    taaVsDesc.entryPoint = "VSMain";
    taaVsDesc.stage = RHIShaderStage::Vertex;
    taaVsDesc.defines.push_back(fullscreenUVYMappingDefine);
    if (backend == RHIBackendType::DX11)
    {
        taaVsDesc.targetProfile = "vs_5_0";
    }

    auto taaVsResult = m_shaderProgramLoader->LoadFromFile(m_device, taaVsDesc);
    if (!taaVsResult.compileResult.success)
    {
        SetLastError("Failed to compile TAA vertex shader: " +
                     taaVsResult.compileResult.errorMessage);
        return false;
    }
    if (!taaVsResult.shader)
    {
        SetLastError("Failed to create TAA vertex shader");
        return false;
    }
    m_taaVertexShader = taaVsResult.shader;
    m_taaVsCompileResult =
        std::make_unique<ShaderProgramMetadata>(std::move(taaVsResult.compileResult));

    RenderShaderLoadDesc taaResolvePsDesc = taaVsDesc;
    taaResolvePsDesc.entryPoint = "PSResolve";
    taaResolvePsDesc.stage = RHIShaderStage::Pixel;
    if (backend == RHIBackendType::DX11)
    {
        taaResolvePsDesc.targetProfile = "ps_5_0";
    }

    auto taaResolvePsResult = m_shaderProgramLoader->LoadFromFile(
        m_device, taaResolvePsDesc);
    if (!taaResolvePsResult.compileResult.success)
    {
        SetLastError("Failed to compile TAA resolve pixel shader: " +
                     taaResolvePsResult.compileResult.errorMessage);
        return false;
    }
    if (!taaResolvePsResult.shader)
    {
        SetLastError("Failed to create TAA resolve pixel shader");
        return false;
    }
    m_taaResolvePixelShader = taaResolvePsResult.shader;
    m_taaResolvePsCompileResult = std::make_unique<ShaderProgramMetadata>(
        std::move(taaResolvePsResult.compileResult));

    RenderShaderLoadDesc vignetteVsDesc = vsDesc;
    vignetteVsDesc.path = vignetteShaderPath;
    vignetteVsDesc.entryPoint = "VSMain";
    vignetteVsDesc.stage = RHIShaderStage::Vertex;
    vignetteVsDesc.defines.push_back(fullscreenUVYMappingDefine);
    if (backend == RHIBackendType::DX11)
    {
        vignetteVsDesc.targetProfile = "vs_5_0";
    }

    auto vignetteVsResult = m_shaderProgramLoader->LoadFromFile(m_device, vignetteVsDesc);
    if (!vignetteVsResult.compileResult.success)
    {
        SetLastError("Failed to compile Vignette vertex shader: " + vignetteVsResult.compileResult.errorMessage);
        return false;
    }
    if (!vignetteVsResult.shader)
    {
        SetLastError("Failed to create Vignette vertex shader");
        return false;
    }
    m_vignetteVertexShader = vignetteVsResult.shader;
    m_vignetteVsCompileResult =
        std::make_unique<ShaderProgramMetadata>(std::move(vignetteVsResult.compileResult));

    RenderShaderLoadDesc vignettePsDesc = vignetteVsDesc;
    vignettePsDesc.entryPoint = "PSMain";
    vignettePsDesc.stage = RHIShaderStage::Pixel;
    if (backend == RHIBackendType::DX11)
    {
        vignettePsDesc.targetProfile = "ps_5_0";
    }

    auto vignettePsResult = m_shaderProgramLoader->LoadFromFile(m_device, vignettePsDesc);
    if (!vignettePsResult.compileResult.success)
    {
        SetLastError("Failed to compile Vignette pixel shader: " + vignettePsResult.compileResult.errorMessage);
        return false;
    }
    if (!vignettePsResult.shader)
    {
        SetLastError("Failed to create Vignette pixel shader");
        return false;
    }
    m_vignettePixelShader = vignettePsResult.shader;
    m_vignettePsCompileResult =
        std::make_unique<ShaderProgramMetadata>(std::move(vignettePsResult.compileResult));

    RenderShaderLoadDesc uiVsDesc = vsDesc;
    uiVsDesc.path = uiShaderPath;
    uiVsDesc.entryPoint = "VSMain";
    uiVsDesc.stage = RHIShaderStage::Vertex;
    if (backend == RHIBackendType::DX11)
    {
        uiVsDesc.targetProfile = "vs_5_0";
    }

    auto uiVsResult = m_shaderProgramLoader->LoadFromFile(m_device, uiVsDesc);
    if (!uiVsResult.compileResult.success)
    {
        SetLastError("Failed to compile UI vertex shader: " + uiVsResult.compileResult.errorMessage);
        return false;
    }
    if (!uiVsResult.shader)
    {
        SetLastError("Failed to create UI vertex shader");
        return false;
    }
    m_uiVertexShader = uiVsResult.shader;
    m_uiVsCompileResult = std::make_unique<ShaderProgramMetadata>(std::move(uiVsResult.compileResult));

    RenderShaderLoadDesc uiPsDesc = uiVsDesc;
    uiPsDesc.entryPoint = "PSMain";
    uiPsDesc.stage = RHIShaderStage::Pixel;
    if (backend == RHIBackendType::DX11)
    {
        uiPsDesc.targetProfile = "ps_5_0";
    }

    auto uiPsResult = m_shaderProgramLoader->LoadFromFile(m_device, uiPsDesc);
    if (!uiPsResult.compileResult.success)
    {
        SetLastError("Failed to compile UI pixel shader: " + uiPsResult.compileResult.errorMessage);
        return false;
    }
    if (!uiPsResult.shader)
    {
        SetLastError("Failed to create UI pixel shader");
        return false;
    }
    m_uiPixelShader = uiPsResult.shader;
    m_uiPsCompileResult = std::make_unique<ShaderProgramMetadata>(std::move(uiPsResult.compileResult));

    RenderShaderLoadDesc skyboxVsDesc = vsDesc;
    skyboxVsDesc.path = skyboxShaderPath;
    skyboxVsDesc.entryPoint = "VSMain";
    skyboxVsDesc.stage = RHIShaderStage::Vertex;
    skyboxVsDesc.defines.push_back(fullscreenUVYMappingDefine);
    if (backend == RHIBackendType::DX11)
    {
        skyboxVsDesc.targetProfile = "vs_5_0";
    }

    auto skyboxVsResult = m_shaderProgramLoader->LoadFromFile(m_device, skyboxVsDesc);
    if (!skyboxVsResult.compileResult.success)
    {
        SetLastError("Failed to compile Skybox vertex shader: " + skyboxVsResult.compileResult.errorMessage);
        return false;
    }
    if (!skyboxVsResult.shader)
    {
        SetLastError("Failed to create Skybox vertex shader");
        return false;
    }
    m_skyboxVertexShader = skyboxVsResult.shader;
    m_skyboxVsCompileResult = std::make_unique<ShaderProgramMetadata>(std::move(skyboxVsResult.compileResult));

    RenderShaderLoadDesc skyboxPsDesc = skyboxVsDesc;
    skyboxPsDesc.entryPoint = "PSMain";
    skyboxPsDesc.stage = RHIShaderStage::Pixel;
    if (backend == RHIBackendType::DX11)
    {
        skyboxPsDesc.targetProfile = "ps_5_0";
    }

    auto skyboxPsResult = m_shaderProgramLoader->LoadFromFile(m_device, skyboxPsDesc);
    if (!skyboxPsResult.compileResult.success)
    {
        SetLastError("Failed to compile Skybox pixel shader: " + skyboxPsResult.compileResult.errorMessage);
        return false;
    }
    if (!skyboxPsResult.shader)
    {
        SetLastError("Failed to create Skybox pixel shader");
        return false;
    }
    m_skyboxPixelShader = skyboxPsResult.shader;
    m_skyboxPsCompileResult = std::make_unique<ShaderProgramMetadata>(std::move(skyboxPsResult.compileResult));

    if (!m_rayTracingPipelines->LoadRayTracingPrograms())
    {
        return false;
    }

    RVX_CORE_DEBUG("PipelineCache: Compiled shaders successfully");
    return true;
}

bool PipelineCache::CreatePipelineLayout()
{
    std::string error;
    if (!m_materialLayout.Initialize(*m_device, m_vsCompileResult.get(),
                                     m_psCompileResult.get(), error))
    {
        SetLastError(std::move(error));
        return false;
    }
    return true;
}

void PipelineCache::SetObjectConstantSubmissionTracker(RenderSubmissionTracker* tracker) noexcept
{
    if (m_objectBindings) m_objectBindings->SetSubmissionTracker(tracker);
    m_frameBindings->RecordingUploads().SetTracker(tracker);
}

RHIBufferRef PipelineCache::CreateRecordingConstants(
    const char* debugName, std::span<const std::byte> payload) const
{
    if (!m_initialized || !m_device || !m_frameBindings || payload.empty())
        return {};

    RHIBufferDesc desc;
    desc.size = FrameBindingResources::AlignConstantBufferSize(payload.size());
    if (desc.size < payload.size() || desc.size > std::numeric_limits<size_t>::max())
        return {};
    desc.usage = RHIBufferUsage::Constant;
    desc.memoryType = RHIMemoryType::Upload;
    desc.debugName = debugName;
    auto& uploads = m_frameBindings->RecordingUploads();
    auto buffer = uploads.Acquire(*m_device, desc);
    if (!buffer)
        return {};
    auto* mapped = static_cast<std::byte*>(buffer->Map());
    if (!mapped)
    {
        uploads.Quarantine(*buffer);
        return {};
    }
    std::memcpy(mapped, payload.data(), payload.size());
    // The descriptor can expose the aligned tail of a previously used buffer.
    std::memset(mapped + payload.size(), 0, static_cast<size_t>(desc.size) - payload.size());
    if (!uploads.Commit(*buffer))
        return {};
    return buffer;
}

std::shared_ptr<const void> PipelineCache::PinRecordedObjectPage(RHIBuffer* buffer)
{
    return m_objectBindings ? m_objectBindings->PinRecordedObjectPage(buffer) : nullptr;
}

bool PipelineCache::IsRecordedObjectPageReusable(
    RHIBuffer* buffer, const std::shared_ptr<const void>& pin) const noexcept
{
    return m_objectBindings && m_objectBindings->IsRecordedObjectPageReusable(buffer, pin);
}

bool PipelineCache::NotifyObjectConstantSubmission(const GPUCompletionToken& completion) noexcept
{
    const bool snapshots = m_frameBindings->RecordingUploads().Submit(completion);
    const bool objects = !m_objectBindings || m_objectBindings->NotifySubmission(completion);
    return snapshots && objects;
}

void PipelineCache::ReleaseUnsubmittedObjectConstants() noexcept
{
    if (m_objectBindings) m_objectBindings->ReleaseUnsubmittedFrame();
    m_frameBindings->RecordingUploads().Abort();
}

bool PipelineCache::CreateGPUSceneRasterPipelineLayout()
{
    std::string error;
    if (!m_rasterPipelines->CreateGPUSceneRasterPipelineLayout(
            *m_device, m_gpuSceneRasterObjectSetLayout, m_gpuSceneRasterPipelineLayout, m_materialLayout.GetSetLayouts(), error))
    {
        DisableGPUSceneRaster(std::move(error));
        return false;
    }
    return true;
}

bool PipelineCache::CreatePostProcessPipelineLayout()
{
    std::string error;
    if (!m_postProcessPipelines->CreateLayout(PostProcessLayout::Fullscreen, error))
    {
        SetLastError(std::move(error));
        return false;
    }
    return true;
}

bool PipelineCache::CreateBloomPipelineLayout()
{
    std::string error;
    if (!m_toneBloom->CreateLayout(ToneBloomEffect::Bloom, error))
    {
        SetLastError(std::move(error));
        return false;
    }
    return true;
}

bool PipelineCache::CreateOpaqueSceneColorPyramidPipelineLayout()
{
    std::string error;
    if (!m_postProcessPipelines->CreateLayout(PostProcessLayout::OpaqueSceneColorPyramid, error))
    {
        SetLastError(std::move(error));
        return false;
    }
    return true;
}

bool PipelineCache::CreateWeightedBlendedOITCompositePipelineLayout()
{
    std::string error;
    if (!m_postProcessPipelines->CreateLayout(PostProcessLayout::WeightedOITComposite, error))
    {
        SetLastError(std::move(error));
        return false;
    }
    return true;
}

bool PipelineCache::CreateExposurePostProcessPipelineLayout()
{
    std::string error;
    if (!m_toneBloom->CreateLayout(ToneBloomEffect::ToneMapping, error))
    {
        SetLastError(std::move(error));
        return false;
    }
    return true;
}

bool PipelineCache::CreateTAAPipelineLayout()
{
    std::string error;
    if (!m_postProcessPipelines->CreateLayout(PostProcessLayout::TAA, error))
    {
        SetLastError(std::move(error));
        return false;
    }
    return true;
}

bool PipelineCache::CreateSSRPipelineLayout()
{
    std::string error;
    if (!m_postProcessPipelines->CreateLayout(PostProcessLayout::SSR, error))
    {
        SetLastError(std::move(error));
        return false;
    }
    return true;
}

bool PipelineCache::CreateScreenSpaceOutlinePipelineLayout()
{
    std::string error;
    if (!m_postProcessPipelines->CreateLayout(PostProcessLayout::Outline, error))
    {
        SetLastError(std::move(error));
        return false;
    }
    return true;
}

bool PipelineCache::CreateScreenSpaceOutlineVerifierPipelineLayout()
{
    std::string error;
    if (!m_postProcessPipelines->CreateLayout(PostProcessLayout::OutlineVerifier, error))
    {
        SetLastError(std::move(error));
        return false;
    }
    return true;
}

bool PipelineCache::CreateUIPipelineLayout()
{
    std::string error;
    if (!m_rasterPipelines->CreateUIPipelineLayout(
            *m_device, m_uiTextureSetLayout, m_uiPipelineLayout, error))
    {
        SetLastError(std::move(error));
        return false;
    }
    RVX_CORE_DEBUG("PipelineCache: Created UI pipeline layout");
    return true;
}

bool PipelineCache::CreateSkyboxPipelineLayout()
{
    std::string error;
    if (!m_rasterPipelines->CreateSkyboxPipelineLayout(
            *m_device, m_skyboxSetLayout, m_skyboxPipelineLayout, SkyboxExposureStateBinding, error))
    {
        SetLastError(std::move(error));
        return false;
    }
    RVX_CORE_DEBUG("PipelineCache: Created skybox pipeline layout");
    return true;
}

void PipelineCache::ProcessPipelineManifest()
{
    if (m_config.manifestDirectory.empty())
    {
        return;
    }

    PipelineCacheManifest expected;
    expected.version = RVX_PIPELINE_MANIFEST_VERSION;
    expected.backend = static_cast<uint32>(m_device ? m_device->GetBackendType() : RHIBackendType::None);
    expected.vertexShaderHash = ComputeShaderHash(m_vsCompileResult.get());
    expected.pixelShaderHash = ComputeShaderHash(m_psCompileResult.get());
    expected.weightedBlendedOITAccumulationPixelShaderHash =
        ComputeShaderHash(m_weightedBlendedOITAccumulationPsCompileResult.get());
    expected.weightedBlendedOITCompositeVertexShaderHash =
        ComputeShaderHash(m_weightedBlendedOITCompositeVsCompileResult.get());
    expected.weightedBlendedOITCompositePixelShaderHash =
        ComputeShaderHash(m_weightedBlendedOITCompositePsCompileResult.get());
    expected.toneMappingVertexShaderHash = ComputeShaderHash(m_toneMappingVsCompileResult.get());
    expected.toneMappingPixelShaderHash = m_toneBloom->GetPixelProgramHash(ToneBloomEffect::ToneMapping);
    expected.screenSpaceOutlinePixelShaderHash =
        ComputeShaderHash(m_screenSpaceOutlinePsCompileResult.get());
    expected.screenSpaceOutlineVerifierPixelShaderHash =
        ComputeShaderHash(m_screenSpaceOutlineVerifierPsCompileResult.get());
    expected.bloomVertexShaderHash = m_toneBloom->GetVertexProgramHash(ToneBloomEffect::Bloom);
    expected.bloomPixelShaderHash = m_toneBloom->GetPixelProgramHash(ToneBloomEffect::Bloom);
    expected.opaqueSceneColorPyramidVertexShaderHash =
        ComputeShaderHash(m_opaqueSceneColorPyramidVsCompileResult.get());
    expected.opaqueSceneColorPyramidPixelShaderHash =
        ComputeShaderHash(m_opaqueSceneColorPyramidPsCompileResult.get());
    expected.gtaoSurfacePixelShaderHash =
        m_deferredLighting->GetEffects().GetGTAOProgramHash(GTAOPipelineStage::Surface);
    expected.gtaoHorizonPixelShaderHash =
        m_deferredLighting->GetEffects().GetGTAOProgramHash(GTAOPipelineStage::Horizon);
    expected.gtaoBilateralHorizontalPixelShaderHash =
        m_deferredLighting->GetEffects().GetGTAOProgramHash(GTAOPipelineStage::BilateralHorizontal);
    expected.gtaoBilateralVerticalPixelShaderHash =
        m_deferredLighting->GetEffects().GetGTAOProgramHash(GTAOPipelineStage::BilateralVertical);
    expected.gtaoTemporalPixelShaderHash =
        m_deferredLighting->GetEffects().GetGTAOProgramHash(GTAOPipelineStage::Temporal);
    expected.ssrHiZBasePixelShaderHash =
        ComputeShaderHash(m_ssrHiZBasePsCompileResult.get());
    expected.ssrHiZReducePixelShaderHash =
        ComputeShaderHash(m_ssrHiZReducePsCompileResult.get());
    expected.ssrTracePixelShaderHash =
        ComputeShaderHash(m_ssrTracePsCompileResult.get());
    expected.ssrResolvePixelShaderHash =
        ComputeShaderHash(m_ssrResolvePsCompileResult.get());
    expected.colorGradingVertexShaderHash = ComputeShaderHash(m_colorGradingVsCompileResult.get());
    expected.colorGradingPixelShaderHash = ComputeShaderHash(m_colorGradingPsCompileResult.get());
    expected.chromaticAberrationVertexShaderHash = ComputeShaderHash(m_chromaticAberrationVsCompileResult.get());
    expected.chromaticAberrationPixelShaderHash = ComputeShaderHash(m_chromaticAberrationPsCompileResult.get());
    expected.filmGrainVertexShaderHash = ComputeShaderHash(m_filmGrainVsCompileResult.get());
    expected.filmGrainPixelShaderHash = ComputeShaderHash(m_filmGrainPsCompileResult.get());
    expected.fxaaVertexShaderHash = ComputeShaderHash(m_fxaaVsCompileResult.get());
    expected.fxaaPixelShaderHash = ComputeShaderHash(m_fxaaPsCompileResult.get());
    expected.taaVertexShaderHash = ComputeShaderHash(m_taaVsCompileResult.get());
    expected.taaResolvePixelShaderHash = ComputeShaderHash(m_taaResolvePsCompileResult.get());
    expected.vignetteVertexShaderHash = ComputeShaderHash(m_vignetteVsCompileResult.get());
    expected.vignettePixelShaderHash = ComputeShaderHash(m_vignettePsCompileResult.get());
    expected.skyboxVertexShaderHash = ComputeShaderHash(m_skyboxVsCompileResult.get());
    expected.skyboxPixelShaderHash = ComputeShaderHash(m_skyboxPsCompileResult.get());
    expected.uiVertexShaderHash = ComputeShaderHash(m_uiVsCompileResult.get());
    expected.uiPixelShaderHash = ComputeShaderHash(m_uiPsCompileResult.get());
    expected.renderTargetFormat = static_cast<uint32>(m_renderTargetFormat);
    expected.postProcessIntermediateFormat = static_cast<uint32>(m_postProcessIntermediateFormat);
    expected.toneMappingOutputFormat = static_cast<uint32>(m_toneMappingOutputFormat);
    expected.depthStencilFormat = static_cast<uint32>(m_config.depthStencilFormat);
    expected.reverseZ = m_config.reverseZ ? 1u : 0u;
    expected.opaquePipelineHash = m_stats.opaquePipelineHash;
    expected.maskedPipelineHash = m_stats.maskedPipelineHash;
    expected.transparentPipelineHash = m_stats.transparentPipelineHash;
    expected.skyboxPipelineHash = m_stats.skyboxPipelineHash;
    expected.toneMappingPipelineHash = m_stats.toneMappingPipelineHash;
    expected.screenSpaceOutlinePipelineHash =
        m_stats.screenSpaceOutlinePipelineHash;
    expected.screenSpaceOutlineVerifierPipelineHash =
        m_stats.screenSpaceOutlineVerifierPipelineHash;
    expected.bloomPipelineHash = m_stats.bloomPipelineHash;
    expected.opaqueSceneColorPyramidPipelineHash =
        m_stats.opaqueSceneColorPyramidPipelineHash;
    expected.gtaoSurfacePipelineHash = m_stats.gtaoSurfacePipelineHash;
    expected.gtaoHorizonPipelineHash = m_stats.gtaoHorizonPipelineHash;
    expected.gtaoBilateralHorizontalPipelineHash =
        m_stats.gtaoBilateralHorizontalPipelineHash;
    expected.gtaoBilateralVerticalPipelineHash =
        m_stats.gtaoBilateralVerticalPipelineHash;
    expected.gtaoTemporalPipelineHash = m_stats.gtaoTemporalPipelineHash;
    expected.ssrHiZBasePipelineHash = m_stats.ssrHiZBasePipelineHash;
    expected.ssrHiZReducePipelineHash = m_stats.ssrHiZReducePipelineHash;
    expected.ssrTracePipelineHash = m_stats.ssrTracePipelineHash;
    expected.ssrResolvePipelineHash = m_stats.ssrResolvePipelineHash;
    expected.colorGradingPipelineHash = m_stats.colorGradingPipelineHash;
    expected.chromaticAberrationPipelineHash = m_stats.chromaticAberrationPipelineHash;
    expected.filmGrainPipelineHash = m_stats.filmGrainPipelineHash;
    expected.fxaaPipelineHash = m_stats.fxaaPipelineHash;
    expected.taaResolvePipelineHash = m_stats.taaResolvePipelineHash;
    expected.vignettePipelineHash = m_stats.vignettePipelineHash;
    expected.uiPipelineHash = m_stats.uiPipelineHash;

    const std::filesystem::path manifestPath = GetManifestPath(m_config.manifestDirectory);
    std::error_code ec;
    const bool manifestExists = std::filesystem::exists(manifestPath, ec);
    if (ec)
    {
        RVX_CORE_WARN("PipelineCache: Could not inspect manifest '{}': {}",
                      manifestPath.string(),
                      ec.message());
    }
    else if (manifestExists)
    {
        m_stats.manifestLoaded = true;

        PipelineCacheManifest loaded;
        if (ReadPipelineManifest(manifestPath, loaded) && ManifestsMatch(loaded, expected))
        {
            m_stats.manifestValid = true;
        }
        else
        {
            m_stats.manifestInvalidated = true;
            RVX_CORE_WARN("PipelineCache: Manifest '{}' is stale or invalid; regenerating metadata",
                          manifestPath.string());
        }
    }

    if (!m_stats.manifestValid)
    {
        if (!WritePipelineManifest(manifestPath, expected))
        {
            RVX_CORE_WARN("PipelineCache: Failed to write manifest '{}'", manifestPath.string());
        }
    }
}

void PipelineCache::BeginFrame()
{
    if (m_objectBindings) m_objectBindings->BeginFrame();

    m_frameBindings->BeginFrame();
}


const char* PipelineCache::GetDirectionalShadowFallbackReasonName(DirectionalShadowFallbackReason reason)
{
    switch (reason)
    {
        case DirectionalShadowFallbackReason::None: return "None";
        case DirectionalShadowFallbackReason::DisabledNoDirectionalLight: return "DisabledNoDirectionalLight";
        case DirectionalShadowFallbackReason::MissingShadowSRV: return "MissingShadowSRV";
        case DirectionalShadowFallbackReason::MissingSampler: return "MissingSampler";
        case DirectionalShadowFallbackReason::ReverseZUnsupported: return "ReverseZUnsupported";
        case DirectionalShadowFallbackReason::FallbackUnavailable: return "FallbackUnavailable";
        default: return "Unknown";
    }
}

const char* PipelineCache::GetRayTracedShadowFallbackReasonName(RayTracedShadowFallbackReason reason)
{
    switch (reason)
    {
        case RayTracedShadowFallbackReason::None: return "None";
        case RayTracedShadowFallbackReason::Disabled: return "Disabled";
        case RayTracedShadowFallbackReason::MissingShadowMaskSRV: return "MissingShadowMaskSRV";
        case RayTracedShadowFallbackReason::FallbackUnavailable: return "FallbackUnavailable";
        default: return "Unknown";
    }
}

const char* PipelineCache::GetFrameLightFallbackReasonName(FrameLightFallbackReason reason)
{
    switch (reason)
    {
        case FrameLightFallbackReason::None: return "None";
        case FrameLightFallbackReason::MissingLightConstants: return "MissingLightConstants";
        case FrameLightFallbackReason::MissingPointLights: return "MissingPointLights";
        case FrameLightFallbackReason::MissingSpotLights: return "MissingSpotLights";
        case FrameLightFallbackReason::FallbackUnavailable: return "FallbackUnavailable";
        default: return "Unknown";
    }
}

RHIDescriptorSet* PipelineCache::GetFrameDescriptorSet()
{
    return m_frameBindings->GetFrameDescriptorSet().Get();
}








RHIDescriptorSet* PipelineCache::GetObjectDescriptorSet()
{
    return m_objectBindings ? m_objectBindings->GetDescriptorSet() : nullptr;
}

RHIDescriptorSetLayout* PipelineCache::GetObjectSetLayout() const
{
    if (m_materialLayout.GetSetLayouts().size() <= 1)
        return nullptr;

    return m_materialLayout.GetSetLayouts()[1].Get();
}

bool PipelineCache::UpdateObjectInstanceBuffer(RHIBuffer* instanceBuffer)
{
    return m_objectBindings && m_objectBindings->UpdateObjectInstanceBuffer(instanceBuffer);
}



bool PipelineCache::CreateObjectConstantBinding(
    const Mat4& worldMatrix,
    const Mat4& normalMatrix,
    const Mat4& previousWorldMatrix,
    const Mat4& previousViewProjectionMatrix,
    bool previousWorldViewProjectionValid,
    bool receivesShadow,
    const SkinningPaletteBufferBinding& skinningPalettes,
    const SkinningPaletteSliceBinding& skinningSlice,
    RHIBuffer* instanceBuffer,
    ObjectConstantBinding& outBinding)
{
    outBinding = {};
    return m_initialized && m_objectBindings &&
        m_objectBindings->CreateObjectConstantBinding(worldMatrix, normalMatrix,
            previousWorldMatrix, previousViewProjectionMatrix,
            previousWorldViewProjectionValid, receivesShadow, skinningPalettes,
            skinningSlice, instanceBuffer, outBinding);
}

bool PipelineCache::CreateRigidObjectConstantBindings(
    std::span<const RigidObjectConstantInput> inputs,
    const Mat4& previousViewProjectionMatrix,
    std::vector<ObjectConstantBinding>& outBindings)
{
    outBindings.clear();
    return m_initialized && m_objectBindings &&
        m_objectBindings->CreateRigidObjectConstantBindings(
            inputs, previousViewProjectionMatrix, outBindings);
}

RHIDescriptorSetLayout* PipelineCache::GetMaterialSetLayout() const
{
    if (m_materialLayout.GetSetLayouts().size() <= 2)
        return nullptr;

    return m_materialLayout.GetSetLayouts()[2].Get();
}

std::array<uint32, 1> PipelineCache::GetCurrentObjectDynamicOffset() const
{
    return BuildSingleDynamicOffset(m_objectBindings ? m_objectBindings->GetCurrentOffset() : 0);
}

bool PipelineCache::CreateRasterDrawBindingSnapshot(
    const ViewData& view,
    uint32 objectCapacity,
    RasterDrawBindingSnapshot& outSnapshot) const
{
    return CreateRasterDrawBindingSnapshotInternal(
        view, objectCapacity, nullptr, {}, outSnapshot);
}

bool PipelineCache::CreateRasterDrawBindingSnapshot(
    const ViewData& view,
    uint32 objectCapacity,
    const SkinningPaletteBufferBinding& skinningPalettes,
    RasterDrawBindingSnapshot& outSnapshot) const
{
    return CreateRasterDrawBindingSnapshotInternal(
        view, objectCapacity, nullptr, skinningPalettes, outSnapshot);
}

bool PipelineCache::CreateRasterObjectBindingSnapshot(
    uint32 objectCapacity,
    RasterObjectBindingSnapshot& outSnapshot) const
{
    return CreateRasterObjectBindingSnapshot(
        objectCapacity, {}, outSnapshot);
}

bool PipelineCache::CreateRasterObjectBindingSnapshot(
    uint32 objectCapacity,
    const SkinningPaletteBufferBinding& skinningPalettes,
    RasterObjectBindingSnapshot& outSnapshot) const
{
    outSnapshot = {};
    // This deliberately validates only the set-1 contract.  Transparent
    // recording supplies its own immutable LightingBindingSnapshot at set 0,
    // and must not consult the mutable frame descriptor family.
    if (!m_device || !m_initialized || m_materialLayout.GetSetLayouts().size() < 2 ||
        !m_materialLayout.GetSetLayouts()[1])
    {
        return false;
    }

    const uint32 capacity = std::max(1u, objectCapacity);
    const uint64 objectStride = m_objectBindings && m_objectBindings->GetStride() != 0
        ? m_objectBindings->GetStride() : FrameBindingResources::AlignConstantBufferSize(sizeof(ObjectConstants));
    if ((capacity > 1 &&
         objectStride > static_cast<uint64>(std::numeric_limits<uint32>::max()) /
                            static_cast<uint64>(capacity - 1)) ||
        objectStride > std::numeric_limits<uint64>::max() /
                           static_cast<uint64>(capacity))
    {
        return false;
    }

    RHIBufferDesc objectDesc;
    objectDesc.size = objectStride * capacity;
    objectDesc.usage = RHIBufferUsage::Constant;
    objectDesc.memoryType = RHIMemoryType::Upload;
    objectDesc.debugName = "TransparentRecordObjectConstants";
    RHIBufferRef objectBuffer = m_frameBindings->RecordingUploads().Acquire(*m_device, objectDesc);
    if (!objectBuffer)
    {
        return false;
    }

    SkinningPaletteBufferBinding resolvedSkinningPalettes;
    if (!ResolveSkinningPaletteBuffers(skinningPalettes,
                                       resolvedSkinningPalettes))
    {
        return false;
    }

    RHIBufferRef instanceFallback;
    if (FindRHIBindingLayoutEntry(*m_materialLayout.GetSetLayouts()[1], 1))
    {
        RHIBufferDesc instanceDesc;
        instanceDesc.size = 256;
        instanceDesc.usage = RHIBufferUsage::Structured |
            RHIBufferUsage::ShaderResource;
        instanceDesc.memoryType = RHIMemoryType::Upload;
        instanceDesc.stride = 16;
        instanceDesc.debugName = "TransparentRecordObjectInstanceFallback";
        instanceFallback = m_frameBindings->RecordingUploads().Acquire(*m_device, instanceDesc);
        if (!instanceFallback)
        {
            return false;
        }
        void* mapped = instanceFallback->Map();
        if (!mapped)
        {
            return false;
        }
        std::memset(mapped, 0, static_cast<size_t>(instanceDesc.size));
        if (!m_frameBindings->RecordingUploads().Commit(*instanceFallback))
            return false;
    }

    RHIDescriptorSetDesc objectSetDesc;
    objectSetDesc.layout = m_materialLayout.GetSetLayouts()[1].Get();
    objectSetDesc.debugName = "TransparentRecordObjectDescriptorSet";
    objectSetDesc.BindBuffer(0, objectBuffer.Get(), 0, objectStride);
    if (FindRHIBindingLayoutEntry(*m_materialLayout.GetSetLayouts()[1], 1))
    {
        objectSetDesc.BindBuffer(1, instanceFallback.Get());
    }
    if (FindRHIBindingLayoutEntry(*m_materialLayout.GetSetLayouts()[1], 2))
    {
        objectSetDesc.BindBuffer(
            2, resolvedSkinningPalettes.currentPaletteBuffer.Get());
    }
    if (FindRHIBindingLayoutEntry(*m_materialLayout.GetSetLayouts()[1], 3))
    {
        objectSetDesc.BindBuffer(
            3, resolvedSkinningPalettes.previousPaletteBuffer.Get());
    }
    RHIDescriptorSetRef objectSet = m_device->CreateDescriptorSet(objectSetDesc);
    if (!objectSet || !objectSet->IsReadyForBinding(m_materialLayout.GetSetLayouts()[1].Get()))
    {
        return false;
    }

    RasterObjectBindingSnapshot snapshot;
    snapshot.objectConstantBuffer = std::move(objectBuffer);
    snapshot.skinningPalettes = std::move(resolvedSkinningPalettes);
    snapshot.objectDescriptorSet = std::move(objectSet);
    snapshot.objectConstantStride = objectStride;
    snapshot.objectCapacity = capacity;
    snapshot.objectCursor = 0;
    snapshot.hasExplicitSkinningPalettes = skinningPalettes.HasPalettes();
    snapshot.retainedResources.emplace_back(snapshot.objectConstantBuffer.Get());
    if (instanceFallback)
    {
        snapshot.retainedResources.emplace_back(instanceFallback.Get());
    }
    snapshot.retainedResources.emplace_back(
        snapshot.skinningPalettes.currentPaletteBuffer.Get());
    snapshot.retainedResources.emplace_back(
        snapshot.skinningPalettes.previousPaletteBuffer.Get());
    snapshot.retainedResources.emplace_back(snapshot.objectDescriptorSet.Get());
    snapshot.retainedResources.emplace_back(m_materialLayout.GetSetLayouts()[1].Get());
    if (!snapshot.IsValid())
    {
        return false;
    }
    outSnapshot = std::move(snapshot);
    return true;
}

bool PipelineCache::CreateDirectionalShadowCascadeBindingSnapshot(
    std::span<const ViewData> cascadeViews,
    DirectionalShadowCascadeBindingSnapshot& outSnapshot) const
{
    outSnapshot = {};
    if (!m_device || !m_initialized || cascadeViews.empty() ||
        !m_frameBindings->GetFrameDescriptorSet() || m_materialLayout.GetSetLayouts().empty() || !m_materialLayout.GetSetLayouts()[0] ||
        !m_frameBindings->GetFrameDescriptorSet()->IsReadyForBinding(m_materialLayout.GetSetLayouts()[0].Get()))
    {
        return false;
    }

    const uint64 viewConstantStride =
        FrameBindingResources::AlignConstantBufferSize(sizeof(ViewConstants));
    if (viewConstantStride == 0 ||
        cascadeViews.size() >
            std::numeric_limits<uint64>::max() / viewConstantStride)
    {
        return false;
    }

    RHIBufferDesc pageDesc;
    pageDesc.size = viewConstantStride * cascadeViews.size();
    pageDesc.usage = RHIBufferUsage::Constant;
    pageDesc.memoryType = RHIMemoryType::Upload;
    pageDesc.debugName = "DirectionalShadowCascadeViewConstants";
    RHIBufferRef viewConstantPageBuffer = m_frameBindings->RecordingUploads().Acquire(*m_device, pageDesc);
    if (!viewConstantPageBuffer)
    {
        return false;
    }

    // Complete the page before any graph command can bind it. Keeping one
    // immutable copy per cascade avoids the old record-time overwrite of the
    // cache-global view constant buffer.
    void* mapped = viewConstantPageBuffer->Map();
    if (!mapped)
    {
        return false;
    }
    const RHIBackendType backend = m_device->GetBackendType();
    for (size_t cascadeIndex = 0; cascadeIndex < cascadeViews.size(); ++cascadeIndex)
    {
        const ViewConstants constants = FrameBindingResources::BuildViewConstantsSnapshot(
            cascadeViews[cascadeIndex], backend, m_config.reverseZ);
        std::memcpy(static_cast<uint8*>(mapped) +
                        cascadeIndex * viewConstantStride,
                    &constants,
                    sizeof(constants));
    }
    if (!m_frameBindings->RecordingUploads().Commit(*viewConstantPageBuffer))
        return false;

    const Ref<FrameBindingResources::FrameDescriptorBindingOwners> baseOwners =
        m_frameBindings->GetFrameDescriptorBindingOwners();
    if (!baseOwners || !baseOwners->IsComplete())
    {
        return false;
    }
    const std::vector<RHIDescriptorBinding> baseBindings =
        m_frameBindings->BuildFrameDescriptorBindings(*baseOwners);

    std::vector<RHIDescriptorSetRef> frameDescriptorSets;
    frameDescriptorSets.reserve(cascadeViews.size());
    for (size_t cascadeIndex = 0; cascadeIndex < cascadeViews.size(); ++cascadeIndex)
    {
        RHIDescriptorSetDesc frameSetDesc;
        frameSetDesc.layout = m_materialLayout.GetSetLayouts()[0].Get();
        frameSetDesc.bindings = baseBindings;
        frameSetDesc.debugName = "DirectionalShadowCascadeFrameDescriptorSet";

        bool replacedViewBinding = false;
        for (RHIDescriptorBinding& binding : frameSetDesc.bindings)
        {
            if (binding.binding == 0 && binding.arrayElement == 0)
            {
                binding.buffer = viewConstantPageBuffer.Get();
                binding.offset = cascadeIndex * viewConstantStride;
                binding.range = viewConstantStride;
                binding.textureView = nullptr;
                binding.sampler = nullptr;
                binding.accelerationStructure = nullptr;
                replacedViewBinding = true;
                break;
            }
        }
        if (!replacedViewBinding)
        {
            return false;
        }

        RHIDescriptorSetRef frameSet =
            m_device->CreateDescriptorSet(frameSetDesc);
        if (!frameSet ||
            !frameSet->IsReadyForBinding(m_materialLayout.GetSetLayouts()[0].Get()))
        {
            return false;
        }
        frameDescriptorSets.push_back(std::move(frameSet));
    }

    std::vector<Ref<RefCounted>> retainedResources;
    retainedResources.reserve(2 + frameDescriptorSets.size() +
                              baseBindings.size() * cascadeViews.size());
    retainedResources.emplace_back(viewConstantPageBuffer.Get());
    retainedResources.emplace_back(m_materialLayout.GetSetLayouts()[0].Get());
    retainedResources.emplace_back(baseOwners.Get());
    for (const RHIDescriptorSetRef& frameSet : frameDescriptorSets)
    {
        retainedResources.emplace_back(frameSet.Get());
    }
    for (const RHIDescriptorBinding& binding : baseBindings)
    {
        if (binding.binding == 0 && binding.arrayElement == 0)
        {
            continue;
        }
        if (binding.buffer)
            retainedResources.emplace_back(binding.buffer);
        if (binding.textureView)
        {
            retainedResources.emplace_back(binding.textureView);
            if (RHITexture* texture = binding.textureView->GetTexture())
            {
                retainedResources.emplace_back(texture);
            }
        }
        if (binding.sampler)
            retainedResources.emplace_back(binding.sampler);
        if (binding.accelerationStructure)
            retainedResources.emplace_back(binding.accelerationStructure);
    }

    outSnapshot.viewConstantPageBuffer = std::move(viewConstantPageBuffer);
    outSnapshot.frameDescriptorSets = std::move(frameDescriptorSets);
    outSnapshot.retainedResources = std::move(retainedResources);
    outSnapshot.viewConstantStride = viewConstantStride;
    return outSnapshot.IsValid() &&
           outSnapshot.frameDescriptorSets.size() == cascadeViews.size();
}

bool PipelineCache::CreateGPUSceneRasterBindingSnapshot(
    const GPUSceneRasterResourceSnapshot& resources,
    const ObjectConstants& objectConstants,
    GPUSceneRasterBindingSnapshot& outSnapshot)
{
    outSnapshot = {};
    if (!m_device || !IsGPUSceneRasterReady() || m_materialLayout.GetSetLayouts().size() != 3 ||
        !m_materialLayout.GetSetLayouts()[0] || !m_materialLayout.GetSetLayouts()[2] || !resources.IsValid() ||
        resources.m_leaseVersion != resources.m_exactLeaseVersion ||
        resources.m_candidateCapacity < resources.m_candidateCount)
    {
        return false;
    }

    const auto hasExactStructuredStorage = [](const RHIBufferRef& buffer,
                                               uint32 capacity,
                                               uint32 stride)
    {
        return buffer && capacity != 0 && buffer->GetStride() == stride &&
               capacity <= std::numeric_limits<uint64>::max() / stride &&
               buffer->GetSize() == static_cast<uint64>(capacity) * stride;
    };
    if (!hasExactStructuredStorage(resources.m_candidates,
                                   resources.m_candidateCapacity,
                                   sizeof(GPUSceneCullingCandidate)) ||
        !hasExactStructuredStorage(resources.m_primitives,
                                   resources.m_primitiveCapacity,
                                   sizeof(GPUScenePrimitiveRow)) ||
        !hasExactStructuredStorage(resources.m_transforms,
                                   resources.m_transformCapacity,
                                   sizeof(GPUSceneTransformRow)))
    {
        return false;
    }

    RHIPipeline* opaquePipeline = GetGPUScenePipelineForVariant(
        MaterialPipelineVariant::Opaque, m_renderTargetFormat);
    RHIPipeline* instancedMaterialOpaquePipeline =
        GetGPUSceneInstancedMaterialPipelineForVariant(
            MaterialPipelineVariant::Opaque, m_renderTargetFormat);
    RHIPipeline* maskedPipeline = GetGPUScenePipelineForVariant(
        MaterialPipelineVariant::Masked, m_renderTargetFormat);
    RHIPipeline* depthPipeline = GetGPUSceneDepthOnlyPipeline();
    if (!opaquePipeline || !instancedMaterialOpaquePipeline ||
        !maskedPipeline || !depthPipeline)
    {
        return false;
    }

    GPUSceneRasterObjectConstants constants;
    constants.legacyObjectConstants.world = objectConstants.world;
    constants.legacyObjectConstants.normalMatrix = objectConstants.normalMatrix;
    constants.legacyObjectConstants.previousWorldViewProjection =
        objectConstants.previousWorldViewProjection;
    constants.legacyObjectConstants.objectVelocityParams =
        objectConstants.objectVelocityParams;
    constants.legacyObjectConstants.skinningParams = objectConstants.skinningParams;
    constants.gpuSceneRasterCounts = {
        resources.m_candidateCount,
        resources.m_primitiveCapacity,
        resources.m_transformCapacity,
        0u};
    const uint64 constantBufferSize =
        FrameBindingResources::AlignConstantBufferSize(sizeof(GPUSceneRasterObjectConstants));
    RHIBufferDesc constantBufferDesc;
    constantBufferDesc.size = constantBufferSize;
    constantBufferDesc.usage = RHIBufferUsage::Constant;
    constantBufferDesc.memoryType = RHIMemoryType::Upload;
    constantBufferDesc.debugName = "GPUSceneRasterObjectConstants";
    RHIBufferRef constantBuffer = m_frameBindings->RecordingUploads().Acquire(*m_device, constantBufferDesc);
    if (!constantBuffer)
    {
        return false;
    }
    void* mapped = constantBuffer->Map();
    if (!mapped)
    {
        return false;
    }
    std::memcpy(mapped, &constants, sizeof(constants));
    if (!m_frameBindings->RecordingUploads().Commit(*constantBuffer))
        return false;

    RHIDescriptorSetDesc descriptorDesc;
    descriptorDesc.debugName = "GPUSceneRasterObjectDescriptorSet";
    descriptorDesc.SetLayout(m_gpuSceneRasterObjectSetLayout.Get())
        .BindBuffer(0, constantBuffer.Get(), 0, constantBufferSize)
        .BindBuffer(1, resources.m_candidates.Get())
        .BindBuffer(2, resources.m_primitives.Get())
        .BindBuffer(3, resources.m_transforms.Get());
    RHIDescriptorSetRef descriptorSet = m_device->CreateDescriptorSet(descriptorDesc);
    if (!descriptorSet ||
        !descriptorSet->IsReadyForBinding(m_gpuSceneRasterObjectSetLayout.Get()))
    {
        return false;
    }

    GPUSceneRasterBindingSnapshot snapshot;
    snapshot.objectConstantBuffer = std::move(constantBuffer);
    snapshot.candidateBuffer = resources.m_candidates;
    snapshot.primitiveBuffer = resources.m_primitives;
    snapshot.transformBuffer = resources.m_transforms;
    snapshot.objectDescriptorSet = std::move(descriptorSet);
    snapshot.frameSetLayout = m_materialLayout.GetSetLayouts()[0];
    snapshot.objectSetLayout = m_gpuSceneRasterObjectSetLayout;
    snapshot.materialSetLayout = m_materialLayout.GetSetLayouts()[2];
    snapshot.pipelineLayout = m_gpuSceneRasterPipelineLayout;
    snapshot.opaquePipeline = m_gpuSceneOpaquePipeline;
    snapshot.instancedMaterialOpaquePipeline =
        m_gpuSceneInstancedMaterialOpaquePipeline;
    snapshot.maskedPipeline = m_gpuSceneMaskedPipeline;
    snapshot.depthPipeline = m_gpuSceneDepthOnlyPipeline;
    snapshot.leaseVersion = resources.m_leaseVersion;
    snapshot.candidateCount = resources.m_candidateCount;
    snapshot.primitiveCapacity = resources.m_primitiveCapacity;
    snapshot.transformCapacity = resources.m_transformCapacity;
    if (!snapshot.IsReadyForBinding())
    {
        return false;
    }

    outSnapshot = std::move(snapshot);
    return true;
}

bool PipelineCache::CreateTransparentRasterDrawBindingSnapshot(
    const ViewData& view,
    uint32 objectCapacity,
    const FrameLightResources& lightResources,
    RasterDrawBindingSnapshot& outSnapshot) const
{
    return CreateRasterDrawBindingSnapshotInternal(
        view, objectCapacity, &lightResources, {}, outSnapshot);
}

bool PipelineCache::CreateTransparentRasterDrawBindingSnapshot(
    const ViewData& view,
    uint32 objectCapacity,
    const FrameLightResources& lightResources,
    const SkinningPaletteBufferBinding& skinningPalettes,
    RasterDrawBindingSnapshot& outSnapshot) const
{
    return CreateRasterDrawBindingSnapshotInternal(
        view, objectCapacity, &lightResources, skinningPalettes, outSnapshot);
}

bool PipelineCache::CreateRasterDrawBindingSnapshotInternal(
    const ViewData& view,
    uint32 objectCapacity,
    const FrameLightResources* transparentLightResources,
    const SkinningPaletteBufferBinding& skinningPalettes,
    RasterDrawBindingSnapshot& outSnapshot) const
{
    outSnapshot = {};
    if (!m_device || !m_initialized || !m_materialLayout.GetLayout() || m_materialLayout.GetSetLayouts().size() < 3 ||
        !m_materialLayout.GetSetLayouts()[0] || !m_materialLayout.GetSetLayouts()[1] || !m_materialLayout.GetSetLayouts()[2])
    {
        return false;
    }
    if (transparentLightResources == nullptr &&
        (!m_frameBindings->GetFrameDescriptorSet() || !m_frameBindings->GetFrameDescriptorBindingOwners() ||
         !m_frameBindings->GetFrameDescriptorBindingOwners()->IsComplete() || (!m_objectBindings || m_objectBindings->GetDescriptorSet() == nullptr)))
    {
        return false;
    }

    const uint32 capacity = std::max(1u, objectCapacity);
    const uint64 objectStride = m_objectBindings && m_objectBindings->GetStride() != 0
        ? m_objectBindings->GetStride() : FrameBindingResources::AlignConstantBufferSize(sizeof(ObjectConstants));
    if (capacity > 1 &&
        objectStride > static_cast<uint64>(std::numeric_limits<uint32>::max()) /
                           static_cast<uint64>(capacity - 1) ||
        objectStride > std::numeric_limits<uint64>::max() /
                           static_cast<uint64>(capacity))
    {
        return false;
    }
    RHIBufferDesc viewDesc;
    viewDesc.size = FrameBindingResources::AlignConstantBufferSize(sizeof(ViewConstants));
    viewDesc.usage = RHIBufferUsage::Constant;
    viewDesc.memoryType = RHIMemoryType::Upload;
    viewDesc.debugName = transparentLightResources != nullptr
        ? "TransparentRecordViewConstants"
        : "ObjectVelocityRecordViewConstants";
    RHIBufferRef viewBuffer = m_frameBindings->RecordingUploads().Acquire(*m_device, viewDesc);
    if (!viewBuffer)
    {
        return false;
    }
    ViewData recordedView = view;
    if (transparentLightResources != nullptr)
    {
        // Transparent shading is deliberately outside directional/ray-traced
        // shadow sampling scope. Match the fallback descriptor bindings with
        // matching shader constants without mutating the caller's ViewData.
        recordedView.directionalShadowViewProjection = Mat4Identity();
        recordedView.directionalShadowViewProjections = {};
        recordedView.directionalShadowCascadeSplits = Vec4(0.0f, 0.0f, 0.0f, 0.0f);
        recordedView.directionalShadowCascadeFadeDistances =
            Vec4(0.0f, 0.0f, 0.0f, 0.0f);
        recordedView.directionalShadowCascadeCount = 0;
        recordedView.directionalShadowDepthBias = 0.0f;
        recordedView.directionalShadowStrength = 0.0f;
        recordedView.directionalShadowInvMapSize = 0.0f;
        recordedView.directionalShadowFilterRadiusTexels = 0.0f;
        recordedView.directionalShadowNormalBias = 0.0f;
        recordedView.directionalShadowEnabled = 0;
        recordedView.rayTracedShadowEnabled = 0;
        recordedView.rayTracedShadowFilterRadiusPixels = 0.0f;
        recordedView.rayTracedShadowMode = RayTracedShadowMode::ComplementRaster;
    }
    const ViewConstants viewConstants = FrameBindingResources::BuildViewConstantsSnapshot(
        recordedView, m_device->GetBackendType(), m_config.reverseZ);
    void* viewMapped = viewBuffer->Map();
    if (!viewMapped)
    {
        return false;
    }
    std::memcpy(viewMapped, &viewConstants, sizeof(ViewConstants));
    if (!m_frameBindings->RecordingUploads().Commit(*viewBuffer))
        return false;

    RHIBufferDesc objectDesc;
    objectDesc.size = objectStride * capacity;
    objectDesc.usage = RHIBufferUsage::Constant;
    objectDesc.memoryType = RHIMemoryType::Upload;
    objectDesc.debugName = transparentLightResources != nullptr
        ? "TransparentRecordObjectConstants"
        : "ObjectVelocityRecordObjectConstants";
    RHIBufferRef objectBuffer = m_frameBindings->RecordingUploads().Acquire(*m_device, objectDesc);
    if (!objectBuffer)
    {
        return false;
    }

    SkinningPaletteBufferBinding resolvedSkinningPalettes;
    if (!ResolveSkinningPaletteBuffers(skinningPalettes,
                                       resolvedSkinningPalettes))
    {
        return false;
    }

    RHIDescriptorSetDesc frameSetDesc;
    frameSetDesc.layout = m_materialLayout.GetSetLayouts()[0].Get();
    frameSetDesc.debugName = transparentLightResources != nullptr
        ? "TransparentRecordFrameDescriptorSet"
        : "ObjectVelocityRecordFrameDescriptorSet";
    if (transparentLightResources == nullptr)
    {
        frameSetDesc.bindings =
            m_frameBindings->BuildFrameDescriptorBindings(*m_frameBindings->GetFrameDescriptorBindingOwners());
        bool replacedFrameBinding = false;
        for (RHIDescriptorBinding& binding : frameSetDesc.bindings)
        {
            if (binding.binding == 0 && binding.arrayElement == 0)
            {
                binding.buffer = viewBuffer.Get();
                binding.offset = 0;
                binding.range = FrameBindingResources::AlignConstantBufferSize(sizeof(ViewConstants));
                binding.textureView = nullptr;
                binding.sampler = nullptr;
                binding.accelerationStructure = nullptr;
                replacedFrameBinding = true;
                break;
            }
        }
        if (!replacedFrameBinding)
        {
            frameSetDesc.BindBuffer(0, viewBuffer.Get(), 0,
                                    FrameBindingResources::AlignConstantBufferSize(sizeof(ViewConstants)));
        }
    }

    std::array<RHIBufferRef, 6> transparentFrameBufferCopies;
    if (transparentLightResources != nullptr)
    {
        // LightManager and ClusteredLighting each expose a mutable upload
        // allocation that is overwritten by the next frame. Strong references
        // alone would preserve the allocation but not the contents. Clone the
        // actual bound bytes while the graph is registered, then point the
        // private descriptor set at the recording-owned copies.
        if (!m_frameBindings->GetFallbackDirectionalShadowView() || !m_frameBindings->GetDirectionalShadowSampler() ||
            !m_frameBindings->GetFallbackRayTracedShadowMaskView() || !m_frameBindings->GetFallbackLightConstantsBuffer() ||
            !m_frameBindings->GetFallbackPointLightsBuffer() || !m_frameBindings->GetFallbackSpotLightsBuffer() ||
            !m_frameBindings->GetFallbackClusterConstantsBuffer() || !m_frameBindings->GetFallbackClusterBuffer() ||
            !m_frameBindings->GetFallbackClusterLightIndexBuffer() ||
            !m_frameBindings->GetFallbackEnvironmentIBLCubemapView() ||
            !m_frameBindings->GetFallbackEnvironmentIBLBRDFLUTView() || !m_frameBindings->GetEnvironmentIBLSampler() ||
            !m_frameBindings->GetFallbackExposureStateBuffer() || !m_frameBindings->GetFallbackAmbientOcclusionView() ||
            !m_frameBindings->GetFallbackFroxelVolumetricLightingView())
        {
            return false;
        }

        const auto resolveSource = [](RHIBuffer* supplied,
                                      const RHIBufferRef& fallback) -> RHIBuffer*
        {
            return supplied != nullptr ? supplied : fallback.Get();
        };
        const std::array<RHIBuffer*, 6> sources = {
            resolveSource(transparentLightResources->lightConstantsBuffer,
                          m_frameBindings->GetFallbackLightConstantsBuffer()),
            resolveSource(transparentLightResources->pointLightsBuffer,
                          m_frameBindings->GetFallbackPointLightsBuffer()),
            resolveSource(transparentLightResources->spotLightsBuffer,
                          m_frameBindings->GetFallbackSpotLightsBuffer()),
            resolveSource(transparentLightResources->clusterConstantsBuffer,
                          m_frameBindings->GetFallbackClusterConstantsBuffer()),
            resolveSource(transparentLightResources->clusterBuffer,
                          m_frameBindings->GetFallbackClusterBuffer()),
            resolveSource(transparentLightResources->clusterLightIndexBuffer,
                          m_frameBindings->GetFallbackClusterLightIndexBuffer())};
        constexpr std::array<const char*, 6> copyNames = {
            "TransparentRecordLightConstants",
            "TransparentRecordPointLights",
            "TransparentRecordSpotLights",
            "TransparentRecordClusterConstants",
            "TransparentRecordClusterData",
            "TransparentRecordClusterLightIndices"};
        const auto cloneUploadBuffer = [this](RHIBuffer* source,
                                               const char* debugName) -> RHIBufferRef
        {
            const ScopedRenderSetupMeasurement measure(debugName);
            if (source == nullptr || source->GetSize() == 0 ||
                source->GetMemoryType() != RHIMemoryType::Upload)
            {
                return {};
            }

            RHIBufferDesc desc;
            desc.size = source->GetSize();
            desc.usage = source->GetUsage();
            desc.memoryType = RHIMemoryType::Upload;
            desc.stride = source->GetStride();
            desc.debugName = debugName;
            RHIBufferRef copy = m_frameBindings->RecordingUploads().Acquire(*m_device, desc);
            if (!copy)
            {
                return {};
            }

            void* sourceMapped = source->Map();
            if (!sourceMapped)
            {
                return {};
            }
            void* copyMapped = copy->Map();
            if (!copyMapped)
            {
                source->Unmap();
                return {};
            }
            std::memcpy(copyMapped, sourceMapped,
                        static_cast<size_t>(source->GetSize()));
            source->Unmap();
            if (!m_frameBindings->RecordingUploads().Commit(*copy))
                return {};
            return copy;
        };
        for (uint32 index = 0; index < transparentFrameBufferCopies.size(); ++index)
        {
            transparentFrameBufferCopies[index] = cloneUploadBuffer(
                sources[index], copyNames[index]);
            if (!transparentFrameBufferCopies[index])
            {
                return false;
            }
        }

        // Do not clone the cache's current frame descriptor. It is a mutable
        // owner snapshot and some backends deliberately do not expose an
        // executable descriptor snapshot there. Build the complete reflected
        // set explicitly so this private recording set has no global frame
        // descriptor dependency.
        frameSetDesc.bindings.clear();
        frameSetDesc.BindBuffer(0, viewBuffer.Get(), 0,
                                FrameBindingResources::AlignConstantBufferSize(sizeof(ViewConstants)));
        frameSetDesc.BindTexture(1, m_frameBindings->GetFallbackDirectionalShadowView().Get());
        frameSetDesc.BindSampler(2, m_frameBindings->GetDirectionalShadowSampler().Get());
        frameSetDesc.BindBuffer(3, transparentFrameBufferCopies[0].Get(), 0,
                                FrameBindingResources::AlignConstantBufferSize(sizeof(LightConstants)));
        frameSetDesc.BindBuffer(4, transparentFrameBufferCopies[1].Get());
        frameSetDesc.BindBuffer(5, transparentFrameBufferCopies[2].Get());
        frameSetDesc.BindTexture(6, m_frameBindings->GetFallbackRayTracedShadowMaskView().Get());
        frameSetDesc.BindBuffer(7, transparentFrameBufferCopies[3].Get(), 0,
                                FrameBindingResources::AlignConstantBufferSize(sizeof(GPUClusterConstants)));
        frameSetDesc.BindBuffer(8, transparentFrameBufferCopies[4].Get());
        frameSetDesc.BindBuffer(9, transparentFrameBufferCopies[5].Get());
        frameSetDesc.BindTexture(
            10,
            m_frameBindings->GetCurrentEnvironmentIBLIrradianceView()
                ? m_frameBindings->GetCurrentEnvironmentIBLIrradianceView().Get()
                : m_frameBindings->GetFallbackEnvironmentIBLCubemapView().Get());
        frameSetDesc.BindTexture(
            11,
            m_frameBindings->GetCurrentEnvironmentIBLPrefilteredView()
                ? m_frameBindings->GetCurrentEnvironmentIBLPrefilteredView().Get()
                : m_frameBindings->GetFallbackEnvironmentIBLCubemapView().Get());
        frameSetDesc.BindTexture(
            12,
            m_frameBindings->GetCurrentEnvironmentIBLBRDFLUTView()
                ? m_frameBindings->GetCurrentEnvironmentIBLBRDFLUTView().Get()
                : m_frameBindings->GetFallbackEnvironmentIBLBRDFLUTView().Get());
        frameSetDesc.BindSampler(13, m_frameBindings->GetEnvironmentIBLSampler().Get());
        frameSetDesc.BindBuffer(
            DefaultLitExposureStateBinding,
            m_frameBindings->GetFallbackExposureStateBuffer().Get());
        frameSetDesc.BindTexture(
            DefaultLitAmbientOcclusionBinding,
            m_frameBindings->GetFallbackAmbientOcclusionView().Get());
        frameSetDesc.BindTexture(
            DefaultLitOpaqueSceneColorPyramidBinding,
            m_frameBindings->GetFallbackEnvironmentIBLBRDFLUTView().Get());
        frameSetDesc.BindTexture(
            DefaultLitLocalShadowAtlasBinding,
            m_frameBindings->GetFallbackDirectionalShadowView().Get());
        frameSetDesc.BindTexture(
            DefaultLitFroxelVolumetricLightingBinding,
            m_frameBindings->GetFallbackFroxelVolumetricLightingView().Get());
        frameSetDesc.BindTexture(
            DefaultLitTransmissionDepthPyramidBinding,
            m_frameBindings->GetFallbackAmbientOcclusionView().Get());
    }
    RHIDescriptorSetRef frameSet = m_device->CreateDescriptorSet(frameSetDesc);
    if (!frameSet || !frameSet->IsReadyForBinding(m_materialLayout.GetSetLayouts()[0].Get()))
    {
        return false;
    }

    // The object layout exposes an optional structured instance-data binding.
    // Transparent recording cannot point at the cache-owned fallback because
    // the record must remain self-contained until submission retirement.
    // Allocate a zeroed record-local equivalent when reflection requires it.
    RHIBufferRef transparentObjectInstanceFallback;
    if (transparentLightResources != nullptr &&
        FindRHIBindingLayoutEntry(*m_materialLayout.GetSetLayouts()[1], 1))
    {
        RHIBufferDesc instanceDesc;
        instanceDesc.size = 256;
        instanceDesc.usage = RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource;
        instanceDesc.memoryType = RHIMemoryType::Upload;
        instanceDesc.stride = 16;
        instanceDesc.debugName = "TransparentRecordObjectInstanceFallback";
        transparentObjectInstanceFallback = m_frameBindings->RecordingUploads().Acquire(*m_device, instanceDesc);
        if (!transparentObjectInstanceFallback)
        {
            return false;
        }

        void* instanceMapped = transparentObjectInstanceFallback->Map();
        if (!instanceMapped)
        {
            return false;
        }
        std::memset(instanceMapped, 0, static_cast<size_t>(instanceDesc.size));
        if (!m_frameBindings->RecordingUploads().Commit(*transparentObjectInstanceFallback))
            return false;
    }

    RHIDescriptorSetDesc objectSetDesc;
    objectSetDesc.layout = m_materialLayout.GetSetLayouts()[1].Get();
    if (transparentLightResources != nullptr)
    {
        objectSetDesc.BindBuffer(0, objectBuffer.Get(), 0, objectStride);
        if (FindRHIBindingLayoutEntry(*m_materialLayout.GetSetLayouts()[1], 1))
        {
            if (!transparentObjectInstanceFallback)
            {
                return false;
            }
            objectSetDesc.BindBuffer(1, transparentObjectInstanceFallback.Get());
        }
        if (FindRHIBindingLayoutEntry(*m_materialLayout.GetSetLayouts()[1], 2))
        {
            objectSetDesc.BindBuffer(
                2, resolvedSkinningPalettes.currentPaletteBuffer.Get());
        }
        if (FindRHIBindingLayoutEntry(*m_materialLayout.GetSetLayouts()[1], 3))
        {
            objectSetDesc.BindBuffer(
                3, resolvedSkinningPalettes.previousPaletteBuffer.Get());
        }
    }
    else
    {
        objectSetDesc.bindings = m_objectBindings->GetDescriptorSet()->GetDescriptorSnapshot();
    }
    objectSetDesc.debugName = transparentLightResources != nullptr
        ? "TransparentRecordObjectDescriptorSet"
        : "ObjectVelocityRecordObjectDescriptorSet";
    bool replacedObjectBinding = transparentLightResources != nullptr;
    for (RHIDescriptorBinding& binding : objectSetDesc.bindings)
    {
        if (binding.binding == 0 && binding.arrayElement == 0)
        {
            binding.buffer = objectBuffer.Get();
            binding.offset = 0;
            binding.range = objectStride;
            binding.textureView = nullptr;
            binding.sampler = nullptr;
            binding.accelerationStructure = nullptr;
            replacedObjectBinding = true;
            break;
        }
    }
    if (!replacedObjectBinding)
    {
        objectSetDesc.BindBuffer(0, objectBuffer.Get(), 0, objectStride);
    }
    const auto replacePaletteBinding = [&objectSetDesc](uint32 binding,
                                                         RHIBuffer* buffer)
    {
        for (RHIDescriptorBinding& existing : objectSetDesc.bindings)
        {
            if (existing.binding == binding && existing.arrayElement == 0)
            {
                existing.buffer = buffer;
                existing.offset = 0;
                existing.range = RVX_WHOLE_SIZE;
                existing.textureView = nullptr;
                existing.sampler = nullptr;
                existing.accelerationStructure = nullptr;
                return;
            }
        }
        objectSetDesc.BindBuffer(binding, buffer);
    };
    if (FindRHIBindingLayoutEntry(*m_materialLayout.GetSetLayouts()[1], 2))
    {
        replacePaletteBinding(
            2, resolvedSkinningPalettes.currentPaletteBuffer.Get());
    }
    if (FindRHIBindingLayoutEntry(*m_materialLayout.GetSetLayouts()[1], 3))
    {
        replacePaletteBinding(
            3, resolvedSkinningPalettes.previousPaletteBuffer.Get());
    }
    RHIDescriptorSetRef objectSet = m_device->CreateDescriptorSet(objectSetDesc);
    if (!objectSet || !objectSet->IsReadyForBinding(m_materialLayout.GetSetLayouts()[1].Get()))
    {
        return false;
    }

    std::vector<Ref<RefCounted>> retainedResources;
    retainedResources.emplace_back(viewBuffer.Get());
    retainedResources.emplace_back(objectBuffer.Get());
    for (const RHIBufferRef& copy : transparentFrameBufferCopies)
    {
        if (copy)
        {
            retainedResources.emplace_back(copy.Get());
        }
    }
    if (transparentObjectInstanceFallback)
    {
        retainedResources.emplace_back(transparentObjectInstanceFallback.Get());
    }
    retainedResources.emplace_back(
        resolvedSkinningPalettes.currentPaletteBuffer.Get());
    retainedResources.emplace_back(
        resolvedSkinningPalettes.previousPaletteBuffer.Get());
    retainedResources.emplace_back(frameSet.Get());
    retainedResources.emplace_back(objectSet.Get());
    // Backend descriptor sets and pipelines currently retain only raw layout
    // identities. Keep the complete DefaultLit layout family alive through
    // graph execution and submission retirement.
    retainedResources.emplace_back(m_materialLayout.GetLayout().Get());
    retainedResources.emplace_back(m_materialLayout.GetSetLayouts()[0].Get());
    retainedResources.emplace_back(m_materialLayout.GetSetLayouts()[1].Get());
    retainedResources.emplace_back(m_materialLayout.GetSetLayouts()[2].Get());
    if (transparentLightResources == nullptr)
    {
        retainedResources.emplace_back(m_frameBindings->GetFrameDescriptorBindingOwners().Get());
    }
    const auto retainBindingResources = [&retainedResources](
                                            const std::vector<RHIDescriptorBinding>& bindings)
    {
        for (const RHIDescriptorBinding& binding : bindings)
        {
            if (binding.buffer)
                retainedResources.emplace_back(binding.buffer);
            if (binding.textureView)
            {
                retainedResources.emplace_back(binding.textureView);
                if (RHITexture* texture = binding.textureView->GetTexture())
                {
                    retainedResources.emplace_back(texture);
                }
            }
            if (binding.sampler)
                retainedResources.emplace_back(binding.sampler);
            if (binding.accelerationStructure)
                retainedResources.emplace_back(binding.accelerationStructure);
        }
    };
    retainBindingResources(frameSetDesc.bindings);
    retainBindingResources(objectSetDesc.bindings);

    outSnapshot.viewConstantBuffer = std::move(viewBuffer);
    outSnapshot.objectConstantBuffer = std::move(objectBuffer);
    outSnapshot.skinningPalettes = std::move(resolvedSkinningPalettes);
    outSnapshot.frameDescriptorSet = std::move(frameSet);
    outSnapshot.objectDescriptorSet = std::move(objectSet);
    outSnapshot.retainedResources = std::move(retainedResources);
    outSnapshot.objectConstantStride = objectStride;
    outSnapshot.objectCapacity = capacity;
    outSnapshot.objectCursor = 0;
    outSnapshot.hasExplicitSkinningPalettes = skinningPalettes.HasPalettes();
    return outSnapshot.IsValid();
}

bool PipelineCache::UpdateRasterDrawBindingSnapshotObject(
    RasterDrawBindingSnapshot& snapshot,
    const Mat4& worldMatrix,
    const Mat4& normalMatrix,
    const Mat4& previousWorldMatrix,
    const Mat4& previousViewProjectionMatrix,
    bool previousWorldViewProjectionValid,
    bool receivesShadow,
    const SkinningPaletteSliceBinding& skinningSlice,
    bool temporalSurfaceHistoryQualified) const
{
    if (!snapshot.IsValid() || snapshot.objectCursor >= snapshot.objectCapacity)
    {
        return false;
    }

    ObjectConstants constants{};
    if (!BuildObjectConstants(worldMatrix,
                              normalMatrix,
                              previousWorldMatrix,
                              previousViewProjectionMatrix,
                              previousWorldViewProjectionValid,
                              receivesShadow,
                              snapshot.hasExplicitSkinningPalettes
                                  ? snapshot.skinningPalettes
                                  : SkinningPaletteBufferBinding{},
                              skinningSlice,
                              constants))
    {
        return false;
    }

    constants.objectVelocityParams.w = temporalSurfaceHistoryQualified ? 1.0f : 0.0f;
    const uint64 offset = static_cast<uint64>(snapshot.objectCursor) *
                          snapshot.objectConstantStride;
    void* mapped = snapshot.objectConstantBuffer->Map();
    if (!mapped)
    {
        return false;
    }
    std::memcpy(static_cast<uint8*>(mapped) + offset,
                &constants,
                sizeof(ObjectConstants));
    if (!m_frameBindings->RecordingUploads().Commit(*snapshot.objectConstantBuffer))
        return false;
    ++snapshot.objectCursor;
    return true;
}

bool PipelineCache::UpdateRasterObjectBindingSnapshotObject(
    RasterObjectBindingSnapshot& snapshot,
    const Mat4& worldMatrix,
    const Mat4& normalMatrix,
    const Mat4& previousWorldMatrix,
    const Mat4& previousViewProjectionMatrix,
    bool previousWorldViewProjectionValid,
    bool receivesShadow,
    const SkinningPaletteSliceBinding& skinningSlice,
    bool temporalSurfaceHistoryQualified) const
{
    if (!snapshot.IsValid() || snapshot.objectCursor >= snapshot.objectCapacity)
    {
        return false;
    }

    ObjectConstants constants{};
    if (!BuildObjectConstants(worldMatrix,
                              normalMatrix,
                              previousWorldMatrix,
                              previousViewProjectionMatrix,
                              previousWorldViewProjectionValid,
                              receivesShadow,
                              snapshot.hasExplicitSkinningPalettes
                                  ? snapshot.skinningPalettes
                                  : SkinningPaletteBufferBinding{},
                              skinningSlice,
                              constants))
    {
        return false;
    }

    constants.objectVelocityParams.w = temporalSurfaceHistoryQualified ? 1.0f : 0.0f;
    const uint64 offset = static_cast<uint64>(snapshot.objectCursor) *
        snapshot.objectConstantStride;
    void* mapped = snapshot.objectConstantBuffer->Map();
    if (!mapped)
    {
        return false;
    }
    std::memcpy(static_cast<uint8*>(mapped) + offset, &constants,
                sizeof(ObjectConstants));
    if (!m_frameBindings->RecordingUploads().Commit(*snapshot.objectConstantBuffer))
        return false;
    ++snapshot.objectCursor;
    return true;
}

RHIShader* PipelineCache::GetTransportPixelShader(TransportPixel program)
{
    if (!m_initialized || !m_device || !m_shaderProgramLoader || !m_rasterPipelines)
    {
        SetLastError("Direct material transport requires an initialized pipeline cache");
        return nullptr;
    }
    const auto backend = m_device->GetBackendType();
    if (backend != RHIBackendType::DX12 && backend != RHIBackendType::Vulkan)
    {
        SetLastError("Direct material transport requires DX12 or Vulkan");
        return nullptr;
    }
    constexpr std::array<const char*, static_cast<size_t>(TransportPixel::Count)> entries{
        "PSMain", "PSForwardSurfaceData", "PSForwardTranslucencyGuarded"};
    const size_t index = static_cast<size_t>(program);
    if (m_transportPixelShaders[index])
        return m_transportPixelShaders[index].Get();

    RenderShaderLoadDesc request;
    request.path = m_shaderDir + "/DefaultLitTransport.hlsl";
    request.stage = RHIShaderStage::Pixel;
    request.entryPoint = entries[index];
    request.backend = backend;
    request.enableDebugInfo = true;
    auto loaded = m_shaderProgramLoader->LoadFromFile(m_device, request);
    if (!loaded.compileResult.success || !loaded.shader ||
        loaded.shader->GetStage() != RHIShaderStage::Pixel || !loaded.compileResult.contentHash)
    {
        SetLastError("DefaultLitTransport.hlsl " + std::string(entries[index]) +
                     " unavailable: " + loaded.compileResult.errorMessage);
        return nullptr;
    }
    m_transportPsCompileResults[index] =
        std::make_unique<ShaderProgramMetadata>(std::move(loaded.compileResult));
    m_transportPixelShaders[index] = std::move(loaded.shader);
    return m_transportPixelShaders[index].Get();
}

RHIPipeline* PipelineCache::GetPipelineForVariant(MaterialPipelineVariant variant) const
{
    switch (variant)
    {
        case MaterialPipelineVariant::Masked:
            return GetMaskedPipeline();
        case MaterialPipelineVariant::Transparent:
            return GetTransparentPipeline();
        case MaterialPipelineVariant::Opaque:
        default:
            return GetOpaquePipeline();
    }
}

RHIPipeline* PipelineCache::GetPipelineForVariant(MaterialPipelineVariant variant, RHIFormat renderTargetFormat)
{
    if (renderTargetFormat == RHIFormat::Unknown)
    {
        return GetPipelineForVariant(variant);
    }

    return GetPipelineForVariant(
        variant, renderTargetFormat, DefaultLitDirectVertexInputMode::Skinned);
}

RHIPipeline* PipelineCache::GetPipelineForVariant(
    MaterialPipelineVariant variant,
    RHIFormat renderTargetFormat,
    DefaultLitDirectVertexInputMode inputMode,
    MaterialCullMode cullMode,
    bool reverseWinding,
    bool materialTransport)
{
    if (materialTransport && variant != MaterialPipelineVariant::Masked &&
        variant != MaterialPipelineVariant::Opaque)
    {
        SetLastError("Direct material transport requires opaque or masked geometry; use the guarded MRT for transparency");
        return nullptr;
    }
    if (inputMode != DefaultLitDirectVertexInputMode::Rigid &&
        inputMode != DefaultLitDirectVertexInputMode::Skinned)
    {
        SetLastError("Invalid DefaultLit direct vertex input mode");
        return nullptr;
    }
    if (!IsValidSurfaceCullMode(cullMode))
    {
        SetLastError("Invalid material cull mode");
        return nullptr;
    }

    if (renderTargetFormat == RHIFormat::Unknown)
    {
        renderTargetFormat = m_renderTargetFormat;
    }

    const RHIDepthStencilState writableDepthState = BuildDepthStencilState(m_config.reverseZ, true);
    const RHIDepthStencilState readOnlyDepthState = BuildDepthStencilState(m_config.reverseZ, false);

    const char* maskedDebugName =
        inputMode == DefaultLitDirectVertexInputMode::Rigid
            ? "DefaultMaskedRigidPipeline"
            : "DefaultMaskedPipeline";
    const char* transparentDebugName =
        inputMode == DefaultLitDirectVertexInputMode::Rigid
            ? "DefaultTransparentRigidPipeline"
            : "DefaultTransparentPipeline";
    const char* opaqueDebugName =
        inputMode == DefaultLitDirectVertexInputMode::Rigid
            ? "DefaultOpaqueRigidPipeline"
            : "DefaultOpaquePipeline";

    switch (variant)
    {
        case MaterialPipelineVariant::Masked:
            return GetOrCreateDefaultLitPipeline(MaterialPipelineVariant::Masked,
                                                 maskedDebugName,
                                                 writableDepthState,
                                                 RHIBlendState::Default(),
                                                  renderTargetFormat,
                                                  inputMode,
                                                  cullMode,
                                                  reverseWinding,
                                                  false, nullptr, false, materialTransport).Get();
        case MaterialPipelineVariant::Transparent:
        {
            RHIBlendState transparentBlend = RHIBlendState::Default();
            transparentBlend.renderTargets[0] = RHIRenderTargetBlendState::AlphaBlend();
            return GetOrCreateDefaultLitPipeline(MaterialPipelineVariant::Transparent,
                                                 transparentDebugName,
                                                 readOnlyDepthState,
                                                 transparentBlend,
                                                  renderTargetFormat,
                                                  inputMode,
                                                  cullMode,
                                                  reverseWinding,
                                                  false).Get();
        }
        case MaterialPipelineVariant::Opaque:
        default:
            return GetOrCreateDefaultLitPipeline(MaterialPipelineVariant::Opaque,
                                                 opaqueDebugName,
                                                 writableDepthState,
                                                 RHIBlendState::Default(),
                                                  renderTargetFormat,
                                                  inputMode,
                                                  cullMode,
                                                  reverseWinding,
                                                  false, nullptr, false, materialTransport).Get();
    }
}

RHIPipeline* PipelineCache::GetGPUDrivenPipelineForVariant(
    MaterialPipelineVariant variant,
    RHIFormat renderTargetFormat,
    MaterialCullMode cullMode,
    bool reverseWinding)
{
    if (!IsValidSurfaceCullMode(cullMode))
    {
        SetLastError("Invalid GPU-driven material cull mode");
        return nullptr;
    }
    if (renderTargetFormat == RHIFormat::Unknown)
    {
        renderTargetFormat = m_renderTargetFormat;
    }

    const RHIDepthStencilState writableDepthState = BuildDepthStencilState(m_config.reverseZ, true);
    const RHIDepthStencilState readOnlyDepthState = BuildDepthStencilState(m_config.reverseZ, false);

    switch (variant)
    {
        case MaterialPipelineVariant::Masked:
            return GetOrCreateGPUDrivenDefaultLitPipeline(MaterialPipelineVariant::Masked,
                                                          "GPUDrivenMaskedPipeline",
                                                          writableDepthState,
                                                           RHIBlendState::Default(),
                                                           renderTargetFormat,
                                                           cullMode,
                                                           reverseWinding).Get();
        case MaterialPipelineVariant::Transparent:
        {
            RHIBlendState transparentBlend = RHIBlendState::Default();
            transparentBlend.renderTargets[0] = RHIRenderTargetBlendState::AlphaBlend();
            return GetOrCreateGPUDrivenDefaultLitPipeline(MaterialPipelineVariant::Transparent,
                                                          "GPUDrivenTransparentPipeline",
                                                          readOnlyDepthState,
                                                           transparentBlend,
                                                           renderTargetFormat,
                                                           cullMode,
                                                           reverseWinding).Get();
        }
        case MaterialPipelineVariant::Opaque:
        default:
            return GetOrCreateGPUDrivenDefaultLitPipeline(MaterialPipelineVariant::Opaque,
                                                          "GPUDrivenOpaquePipeline",
                                                          writableDepthState,
                                                           RHIBlendState::Default(),
                                                           renderTargetFormat,
                                                           cullMode,
                                                           reverseWinding).Get();
    }
}

RHIPipeline* PipelineCache::GetGPUDrivenDepthOnlyPipeline(
    MaterialCullMode cullMode,
    bool reverseWinding)
{
    if (!IsValidSurfaceCullMode(cullMode))
    {
        SetLastError("Invalid GPU-driven depth cull mode");
        return nullptr;
    }
    if (cullMode == MaterialCullMode::Back && !reverseWinding &&
        m_gpuDrivenDepthOnlyPipeline)
    {
        return m_gpuDrivenDepthOnlyPipeline.Get();
    }

    RHIPipelineRef pipeline = GetOrCreateGPUDrivenDepthOnlyPipeline(
        cullMode, reverseWinding);
    if (cullMode == MaterialCullMode::Back && !reverseWinding)
    {
        m_gpuDrivenDepthOnlyPipeline = pipeline;
    }
    return pipeline.Get();
}

RHIPipeline* PipelineCache::GetTransparentMrtPipeline(
    RHIFormat hdrFormat,
    DefaultLitDirectVertexInputMode inputMode,
    MaterialCullMode cullMode,
    bool reverseWinding,
    MaterialBlendMode blendMode,
    bool materialTransport)
{
    if (!m_translucencyPixelShader ||
        (inputMode != DefaultLitDirectVertexInputMode::Rigid &&
         inputMode != DefaultLitDirectVertexInputMode::Skinned) ||
        !IsValidSurfaceCullMode(cullMode))
    {
        SetLastError("Transparent MRT pipeline received an invalid shader, vertex mode, or cull mode");
        return nullptr;
    }
    if (hdrFormat == RHIFormat::Unknown)
    {
        hdrFormat = m_renderTargetFormat;
    }
    if (hdrFormat != RHIFormat::RGBA16_FLOAT)
    {
        SetLastError("Transparent MRT pipeline requires an RGBA16_FLOAT HDR target");
        return nullptr;
    }

    RHIBlendState blend = RHIBlendState::Default();
    blend.independentBlendEnable = true;
    switch (blendMode)
    {
        case MaterialBlendMode::AlphaBlend:
            blend.renderTargets[0] = RHIRenderTargetBlendState::AlphaBlend();
            break;
        case MaterialBlendMode::Premultiplied:
            blend.renderTargets[0] = RHIRenderTargetBlendState::PremultipliedAlpha();
            break;
        case MaterialBlendMode::Additive:
            blend.renderTargets[0] = RHIRenderTargetBlendState::Additive();
            break;
        default:
            SetLastError("Transparent MRT pipeline requires AlphaBlend, Premultiplied, or Additive material blending");
            return nullptr;
    }
    blend.renderTargets[1] = RHIRenderTargetBlendState::Opaque();
    blend.renderTargets[1].colorWriteMask = 0x1;

    const RHIDepthStencilState depth =
        BuildDepthStencilState(m_config.reverseZ, false);
    const char* debugName = blendMode == MaterialBlendMode::Premultiplied
        ? "DefaultTransparentPremultipliedMrtPipeline"
        : (blendMode == MaterialBlendMode::Additive
            ? "DefaultTransparentAdditiveMrtPipeline"
            : "DefaultTransparentAlphaMrtPipeline");
    return GetOrCreateDefaultLitPipeline(
        MaterialPipelineVariant::Transparent,
        debugName,
        depth,
        blend,
        hdrFormat,
        inputMode,
        cullMode,
        reverseWinding,
        false,
        m_translucencyPixelShader.Get(),
        true,
        materialTransport).Get();
}

RHIPipeline* PipelineCache::GetWeightedBlendedOITAccumulationPipeline(
    DefaultLitDirectVertexInputMode inputMode,
    MaterialCullMode cullMode,
    bool reverseWinding)
{
    return GetOrCreateWeightedBlendedOITAccumulationPipeline(
        inputMode, cullMode, reverseWinding).Get();
}

RHIPipeline* PipelineCache::GetWeightedBlendedOITCompositePipeline(
    RHIFormat sceneHDRFormat)
{
    return m_postProcessPipelines
        ? m_postProcessPipelines->Acquire(PostProcessEffect::WeightedOITComposite, sceneHDRFormat).pipeline.Get()
        : nullptr;
}

RHIPipeline* PipelineCache::GetInstancedMaterialPipelineForVariant(
    MaterialPipelineVariant variant,
    RHIFormat renderTargetFormat,
    MaterialCullMode cullMode,
    bool reverseWinding)
{
    if (!IsValidSurfaceCullMode(cullMode))
    {
        SetLastError("Invalid instanced material cull mode");
        return nullptr;
    }
    if (renderTargetFormat == RHIFormat::Unknown)
    {
        renderTargetFormat = m_renderTargetFormat;
    }
    if (variant != MaterialPipelineVariant::Opaque)
    {
        SetLastError(
            "Instanced material parameters currently support opaque materials only");
        return nullptr;
    }
    return GetOrCreateInstancedMaterialDefaultLitPipeline(
        variant,
        "InstancedMaterialOpaquePipeline",
        BuildDepthStencilState(m_config.reverseZ, true),
        RHIBlendState::Default(),
        renderTargetFormat,
        cullMode,
        reverseWinding).Get();
}

RHIPipeline* PipelineCache::GetDepthOnlyPipeline(
    DefaultLitDirectVertexInputMode inputMode,
    MaterialCullMode cullMode,
    bool reverseWinding)
{
    if (!IsValidSurfaceCullMode(cullMode))
    {
        SetLastError("Invalid depth cull mode");
        return nullptr;
    }
    if (cullMode == MaterialCullMode::Back && !reverseWinding &&
        inputMode == DefaultLitDirectVertexInputMode::Skinned)
    {
        return m_depthOnlyPipeline.Get();
    }
    if (cullMode == MaterialCullMode::Back && !reverseWinding &&
        inputMode == DefaultLitDirectVertexInputMode::Rigid)
    {
        if (!m_rigidDepthOnlyPipeline)
        {
            m_rigidDepthOnlyPipeline = GetOrCreateRigidDepthOnlyPipeline(
                cullMode, false);
        }
        return m_rigidDepthOnlyPipeline.Get();
    }
    return inputMode == DefaultLitDirectVertexInputMode::Skinned
        ? GetOrCreateDepthOnlyPipeline(cullMode, reverseWinding).Get()
        : GetOrCreateRigidDepthOnlyPipeline(cullMode, reverseWinding).Get();
}

RHIPipeline* PipelineCache::GetMaskedDepthOnlyPipeline(
    DefaultLitDirectVertexInputMode inputMode,
    MaterialCullMode cullMode,
    bool reverseWinding)
{
    if (!IsValidSurfaceCullMode(cullMode))
    {
        SetLastError("Invalid masked depth cull mode");
        return nullptr;
    }
    if (cullMode == MaterialCullMode::Back && !reverseWinding &&
        inputMode == DefaultLitDirectVertexInputMode::Skinned)
    {
        return m_maskedDepthOnlyPipeline.Get();
    }
    if (cullMode == MaterialCullMode::Back && !reverseWinding &&
        inputMode == DefaultLitDirectVertexInputMode::Rigid)
    {
        if (!m_rigidMaskedDepthOnlyPipeline)
        {
            m_rigidMaskedDepthOnlyPipeline =
                GetOrCreateMaskedDepthOnlyPipeline(
                    inputMode, cullMode, false);
        }
        return m_rigidMaskedDepthOnlyPipeline.Get();
    }
    return GetOrCreateMaskedDepthOnlyPipeline(
        inputMode, cullMode, reverseWinding).Get();
}

bool PipelineCache::IsGPUSceneRasterReady() const
{
    return m_initialized && m_gpuSceneRasterObjectSetLayout &&
           m_gpuSceneRasterPipelineLayout && m_gpuSceneVertexShader &&
           m_gpuSceneInstancedMaterialVertexShader &&
           m_gpuSceneDepthOnlyVertexShader &&
           m_gpuSceneRasterUnavailableReason.empty();
}

RHIPipeline* PipelineCache::GetGPUScenePipelineForVariant(
    MaterialPipelineVariant variant,
    RHIFormat renderTargetFormat,
    MaterialCullMode cullMode,
    bool reverseWinding)
{
    if (!IsGPUSceneRasterReady() || !IsValidSurfaceCullMode(cullMode))
    {
        return nullptr;
    }
    if (renderTargetFormat == RHIFormat::Unknown)
    {
        renderTargetFormat = m_renderTargetFormat;
    }

    const RHIDepthStencilState writableDepthState =
        BuildDepthStencilState(m_config.reverseZ, true);
    switch (variant)
    {
        case MaterialPipelineVariant::Masked:
        {
            RHIPipelineRef pipeline = GetOrCreateGPUSceneDefaultLitPipeline(
                MaterialPipelineVariant::Masked,
                "GPUSceneMaskedPipeline",
                writableDepthState,
                RHIBlendState::Default(),
                renderTargetFormat,
                false,
                cullMode,
                reverseWinding);
            if (!pipeline)
            {
                DisableGPUSceneRaster("Failed to create GPU-scene masked pipeline");
                return nullptr;
            }
            if (cullMode == MaterialCullMode::Back && !reverseWinding)
            {
                m_gpuSceneMaskedPipeline = std::move(pipeline);
                return m_gpuSceneMaskedPipeline.Get();
            }
            return pipeline.Get();
        }
        case MaterialPipelineVariant::Transparent:
            // D2 does not establish transparent GPU-scene raster semantics.
            return nullptr;
        case MaterialPipelineVariant::Opaque:
        default:
        {
            RHIPipelineRef pipeline = GetOrCreateGPUSceneDefaultLitPipeline(
                MaterialPipelineVariant::Opaque,
                "GPUSceneOpaquePipeline",
                writableDepthState,
                RHIBlendState::Default(),
                renderTargetFormat,
                false,
                cullMode,
                reverseWinding);
            if (!pipeline)
            {
                DisableGPUSceneRaster("Failed to create GPU-scene opaque pipeline");
                return nullptr;
            }
            if (cullMode == MaterialCullMode::Back && !reverseWinding)
            {
                m_gpuSceneOpaquePipeline = std::move(pipeline);
                return m_gpuSceneOpaquePipeline.Get();
            }
            return pipeline.Get();
        }
    }
}

RHIPipeline* PipelineCache::GetGPUSceneInstancedMaterialPipelineForVariant(
    MaterialPipelineVariant variant,
    RHIFormat renderTargetFormat,
    MaterialCullMode cullMode,
    bool reverseWinding)
{
    if (!IsGPUSceneRasterReady() ||
        variant != MaterialPipelineVariant::Opaque ||
        !IsValidSurfaceCullMode(cullMode))
    {
        return nullptr;
    }
    if (renderTargetFormat == RHIFormat::Unknown)
    {
        renderTargetFormat = m_renderTargetFormat;
    }
    RHIPipelineRef pipeline = GetOrCreateGPUSceneDefaultLitPipeline(
        MaterialPipelineVariant::Opaque,
        "GPUSceneInstancedMaterialOpaquePipeline",
        BuildDepthStencilState(m_config.reverseZ, true),
        RHIBlendState::Default(),
        renderTargetFormat,
        true,
        cullMode,
        reverseWinding);
    if (!pipeline)
    {
        DisableGPUSceneRaster(
            "Failed to create GPU-scene instanced-material pipeline");
        return nullptr;
    }
    if (cullMode == MaterialCullMode::Back && !reverseWinding)
    {
        m_gpuSceneInstancedMaterialOpaquePipeline = std::move(pipeline);
        return m_gpuSceneInstancedMaterialOpaquePipeline.Get();
    }
    return pipeline.Get();
}

RHIGraphicsPipelineDesc PipelineCache::MakeForwardSurfaceDataPipelineDesc(
    RHIGraphicsPipelineDesc pipelineDesc,
    const char* debugName) const
{
    if (!m_rasterPipelines)
    {
        return {};
    }
    return m_rasterPipelines->MakeForwardSurfaceDataPipelineDesc(
        GetRasterPipelineInputs(), std::move(pipelineDesc), debugName);
}

RHIPipelineRef PipelineCache::GetOrCreateForwardSurfaceDataPipeline(
    RHIGraphicsPipelineDesc pipelineDesc,
    MaterialPipelineVariant variant,
    uint32 purposeSalt,
    const char* debugName,
    bool materialTransport)
{
    auto inputs = GetRasterPipelineInputs();
    if (materialTransport)
    {
        inputs.forwardSurfaceDataPixel = GetTransportPixelShader(TransportPixel::Surface);
        if (!inputs.forwardSurfaceDataPixel)
            return {};
        inputs.materialTransport = true;
    }
    if (!m_rasterPipelines)
    {
        return {};
    }
    RasterPipelineFeedback feedback;
    RHIPipelineRef pipeline = m_rasterPipelines->GetOrCreateForwardSurfaceDataPipeline(
        inputs, m_pipelineStateStore, feedback, std::move(pipelineDesc), variant, purposeSalt, debugName);
    ObserveRasterPipelineFeedback(feedback, variant);
    return pipeline;
}

RHIPipeline* PipelineCache::GetForwardSurfaceDataPipelineForVariant(
    MaterialPipelineVariant variant,
    RHIFormat renderTargetFormat,
    DefaultLitDirectVertexInputMode inputMode,
    MaterialCullMode cullMode,
    bool reverseWinding,
    bool materialTransport)
{
    if ((materialTransport && variant != MaterialPipelineVariant::Opaque && variant != MaterialPipelineVariant::Masked) ||
        (inputMode != DefaultLitDirectVertexInputMode::Rigid &&
         inputMode != DefaultLitDirectVertexInputMode::Skinned) ||
        !IsValidSurfaceCullMode(cullMode))
    {
        SetLastError("Invalid direct forward surface-data pipeline request");
        return nullptr;
    }
    const char* debugName = inputMode == DefaultLitDirectVertexInputMode::Rigid
        ? (variant == MaterialPipelineVariant::Masked
               ? "ForwardSurfaceMaskedRigidPipeline"
               : "ForwardSurfaceOpaqueRigidPipeline")
        : (variant == MaterialPipelineVariant::Masked
               ? "ForwardSurfaceMaskedPipeline"
               : "ForwardSurfaceOpaquePipeline");
    RHIGraphicsPipelineDesc desc = BuildDefaultLitPipelineDesc(
        debugName,
        BuildDepthStencilState(m_config.reverseZ, true),
        RHIBlendState::Default(), renderTargetFormat, inputMode, cullMode,
        reverseWinding);
    return GetOrCreateForwardSurfaceDataPipeline(
        std::move(desc), variant,
        RVX_PIPELINE_PURPOSE_FORWARD_SURFACE_DIRECT, debugName, materialTransport).Get();
}

RHIPipeline* PipelineCache::GetGPUDrivenForwardSurfaceDataPipelineForVariant(
    MaterialPipelineVariant variant,
    RHIFormat renderTargetFormat,
    MaterialCullMode cullMode,
    bool reverseWinding)
{
    if (!IsValidSurfaceCullMode(cullMode))
    {
        SetLastError(
            "Invalid GPU-driven forward surface-data pipeline request");
        return nullptr;
    }
    const char* debugName = variant == MaterialPipelineVariant::Masked
        ? "GPUDrivenForwardSurfaceMaskedPipeline"
        : "GPUDrivenForwardSurfaceOpaquePipeline";
    RHIGraphicsPipelineDesc desc = BuildGPUDrivenDefaultLitPipelineDesc(
        debugName,
        BuildDepthStencilState(m_config.reverseZ, true),
        RHIBlendState::Default(), renderTargetFormat, cullMode,
        reverseWinding);
    return GetOrCreateForwardSurfaceDataPipeline(
        std::move(desc), variant,
        RVX_PIPELINE_PURPOSE_FORWARD_SURFACE_GPU_DRIVEN, debugName).Get();
}

RHIPipeline*
PipelineCache::GetInstancedMaterialForwardSurfaceDataPipelineForVariant(
    MaterialPipelineVariant variant,
    RHIFormat renderTargetFormat,
    MaterialCullMode cullMode,
    bool reverseWinding)
{
    if (!IsValidSurfaceCullMode(cullMode))
    {
        SetLastError(
            "Invalid instanced forward surface-data pipeline request");
        return nullptr;
    }
    const char* debugName = variant == MaterialPipelineVariant::Masked
        ? "InstancedForwardSurfaceMaskedPipeline"
        : "InstancedForwardSurfaceOpaquePipeline";
    RHIGraphicsPipelineDesc desc =
        BuildInstancedMaterialDefaultLitPipelineDesc(
            debugName,
            BuildDepthStencilState(m_config.reverseZ, true),
            RHIBlendState::Default(), renderTargetFormat, cullMode,
            reverseWinding);
    return GetOrCreateForwardSurfaceDataPipeline(
        std::move(desc), variant,
        RVX_PIPELINE_PURPOSE_FORWARD_SURFACE_INSTANCED, debugName).Get();
}

RHIPipeline* PipelineCache::GetGPUSceneForwardSurfaceDataPipelineForVariant(
    MaterialPipelineVariant variant,
    RHIFormat renderTargetFormat,
    MaterialCullMode cullMode,
    bool reverseWinding)
{
    if (!IsGPUSceneRasterReady() || !IsValidSurfaceCullMode(cullMode))
    {
        return nullptr;
    }
    const char* debugName = variant == MaterialPipelineVariant::Masked
        ? "GPUSceneForwardSurfaceMaskedPipeline"
        : "GPUSceneForwardSurfaceOpaquePipeline";
    RHIGraphicsPipelineDesc desc = BuildGPUSceneDefaultLitPipelineDesc(
        debugName,
        BuildDepthStencilState(m_config.reverseZ, true),
        RHIBlendState::Default(), renderTargetFormat, false, cullMode,
        reverseWinding);
    return GetOrCreateForwardSurfaceDataPipeline(
        std::move(desc), variant,
        RVX_PIPELINE_PURPOSE_FORWARD_SURFACE_GPU_SCENE, debugName).Get();
}

RHIPipeline* PipelineCache::
GetGPUSceneInstancedMaterialForwardSurfaceDataPipelineForVariant(
    MaterialPipelineVariant variant,
    RHIFormat renderTargetFormat,
    MaterialCullMode cullMode,
    bool reverseWinding)
{
    if (!IsGPUSceneRasterReady() || !IsValidSurfaceCullMode(cullMode))
    {
        return nullptr;
    }
    const char* debugName = variant == MaterialPipelineVariant::Masked
        ? "GPUSceneInstancedForwardSurfaceMaskedPipeline"
        : "GPUSceneInstancedForwardSurfaceOpaquePipeline";
    RHIGraphicsPipelineDesc desc = BuildGPUSceneDefaultLitPipelineDesc(
        debugName,
        BuildDepthStencilState(m_config.reverseZ, true),
        RHIBlendState::Default(), renderTargetFormat, true, cullMode,
        reverseWinding);
    return GetOrCreateForwardSurfaceDataPipeline(
        std::move(desc), variant,
        RVX_PIPELINE_PURPOSE_FORWARD_SURFACE_GPU_SCENE_INSTANCED,
        debugName).Get();
}

RHIGraphicsPipelineDesc PipelineCache::MakeGBufferPipelineDesc(
    RHIGraphicsPipelineDesc pipelineDesc,
    const char* debugName) const
{
    if (!m_rasterPipelines)
    {
        return {};
    }
    return m_rasterPipelines->MakeGBufferPipelineDesc(
        GetRasterPipelineInputs(), std::move(pipelineDesc), debugName);
}

RHIPipelineRef PipelineCache::GetOrCreateGBufferPipeline(
    RHIGraphicsPipelineDesc pipelineDesc,
    MaterialPipelineVariant variant,
    uint32 purposeSalt,
    const char* debugName)
{
    if (!m_rasterPipelines)
    {
        return {};
    }
    RasterPipelineFeedback feedback;
    RHIPipelineRef pipeline = m_rasterPipelines->GetOrCreateGBufferPipeline(
        GetRasterPipelineInputs(), m_pipelineStateStore, feedback, std::move(pipelineDesc), variant, purposeSalt, debugName);
    ObserveRasterPipelineFeedback(feedback, variant);
    return pipeline;
}

RHIPipeline* PipelineCache::GetGBufferPipelineForVariant(
    MaterialPipelineVariant variant,
    DefaultLitDirectVertexInputMode inputMode,
    MaterialCullMode cullMode,
    bool reverseWinding)
{
    if ((inputMode != DefaultLitDirectVertexInputMode::Rigid &&
         inputMode != DefaultLitDirectVertexInputMode::Skinned) ||
        !IsValidSurfaceCullMode(cullMode))
    {
        SetLastError("Invalid direct GBuffer pipeline request");
        return nullptr;
    }
    const char* debugName = inputMode == DefaultLitDirectVertexInputMode::Rigid
        ? (variant == MaterialPipelineVariant::Masked
               ? "GBufferMaskedRigidPipeline"
               : "GBufferOpaqueRigidPipeline")
        : (variant == MaterialPipelineVariant::Masked
               ? "GBufferMaskedPipeline"
               : "GBufferOpaquePipeline");
    RHIGraphicsPipelineDesc desc = BuildDefaultLitPipelineDesc(
        debugName,
        BuildDepthStencilState(m_config.reverseZ, true),
        RHIBlendState::Default(),
        RHIFormat::RGBA8_UNORM_SRGB,
        inputMode,
        cullMode,
        reverseWinding);
    return GetOrCreateGBufferPipeline(
        std::move(desc), variant,
        RVX_PIPELINE_PURPOSE_GBUFFER_DIRECT, debugName).Get();
}

RHIPipeline* PipelineCache::GetDeferredLightingPipeline()
{
    return m_deferredLighting
        ? m_deferredLighting->Acquire(DeferredLightingVariant::Base).pipeline.Get()
        : nullptr;
}

RHIPipeline* PipelineCache::GetDeferredDiffuseSurfacePipeline()
{
    return m_deferredLighting
        ? m_deferredLighting->Acquire(DeferredLightingVariant::DiffuseSurface).pipeline.Get()
        : nullptr;
}

RHIDescriptorSetLayout* PipelineCache::GetDeferredLightingSetLayout() const
{
    return m_deferredLighting
        ? m_deferredLighting->Get(DeferredLightingVariant::Base).setLayout.Get()
        : nullptr;
}

RHIDescriptorSetLayout* PipelineCache::GetDeferredDiffuseSurfaceSetLayout() const
{
    return m_deferredLighting
        ? m_deferredLighting->Get(DeferredLightingVariant::DiffuseSurface).setLayout.Get()
        : nullptr;
}

bool PipelineCache::IsDeferredLightingPipelineReady() const noexcept
{
    return m_deferredLighting && m_deferredLighting->IsBaseReady();
}

RHIPipeline* PipelineCache::GetDiffuseGIPipeline()
{
    return m_rayTracingPipelines ? m_rayTracingPipelines->GetDiffuseGIPipeline() : nullptr;
}

RHIPipeline* PipelineCache::GetDiffuseGICompositePipeline()
{
    return m_rayTracingPipelines ? m_rayTracingPipelines->GetDiffuseGICompositePipeline() : nullptr;
}

RHIPipeline* PipelineCache::GetDiffuseGISpatialPipeline()
{
    return m_rayTracingPipelines ? m_rayTracingPipelines->GetDiffuseGISpatialPipeline() : nullptr;
}

RHIPipeline* PipelineCache::GetExposureHistogramClearPipeline()
{
    return m_postProcessPipelines ? m_postProcessPipelines->GetExposureHistogramClearPipeline() : nullptr;
}

RHIPipeline* PipelineCache::GetExposureHistogramBuildPipeline()
{
    return m_postProcessPipelines ? m_postProcessPipelines->GetExposureHistogramBuildPipeline() : nullptr;
}

RHIPipeline* PipelineCache::GetExposureAdaptationPipeline()
{
    return m_postProcessPipelines ? m_postProcessPipelines->GetExposureAdaptationPipeline() : nullptr;
}

RHIDescriptorSetLayout* PipelineCache::GetFroxelVolumetricSetLayout() const
{
    const auto* effects = GetLightingEffectPipelines();
    return effects ? effects->GetFroxelSetLayout() : nullptr;
}

RHIPipelineLayout* PipelineCache::GetFroxelVolumetricLayout() const
{
    const auto* effects = GetLightingEffectPipelines();
    return effects ? effects->GetFroxelLayout() : nullptr;
}

bool PipelineCache::IsFroxelVolumetricPipelineReady() const noexcept
{
    const auto* effects = GetLightingEffectPipelines();
    return effects && effects->IsFroxelReady();
}

RHIPipeline* PipelineCache::GetGTAOSurfacePipeline() const
{
    const auto* effects = GetLightingEffectPipelines();
    return effects ? effects->GetGTAOPipeline(GTAOPipelineStage::Surface) : nullptr;
}

RHIPipeline* PipelineCache::GetGTAOHorizonPipeline() const
{
    const auto* effects = GetLightingEffectPipelines();
    return effects ? effects->GetGTAOPipeline(GTAOPipelineStage::Horizon) : nullptr;
}

RHIPipeline* PipelineCache::GetGTAOBilateralHorizontalPipeline() const
{
    const auto* effects = GetLightingEffectPipelines();
    return effects ? effects->GetGTAOPipeline(GTAOPipelineStage::BilateralHorizontal) : nullptr;
}

RHIPipeline* PipelineCache::GetGTAOBilateralVerticalPipeline() const
{
    const auto* effects = GetLightingEffectPipelines();
    return effects ? effects->GetGTAOPipeline(GTAOPipelineStage::BilateralVertical) : nullptr;
}

RHIPipeline* PipelineCache::GetGTAOTemporalPipeline() const
{
    const auto* effects = GetLightingEffectPipelines();
    return effects ? effects->GetGTAOPipeline(GTAOPipelineStage::Temporal) : nullptr;
}

RHIPipelineLayout* PipelineCache::GetGTAOLayout() const
{
    const auto* effects = GetLightingEffectPipelines();
    return effects ? effects->GetGTAOLayout() : nullptr;
}

RHIDescriptorSetLayout* PipelineCache::GetGTAOSetLayout() const
{
    const auto* effects = GetLightingEffectPipelines();
    return effects ? effects->GetGTAOSetLayout() : nullptr;
}

RHIPipeline* PipelineCache::GetFroxelVolumetricInjectionPipeline()
{
    auto* effects = GetLightingEffectPipelines();
    return effects ? effects->AcquireFroxelPipeline(FroxelPipelineStage::Injection) : nullptr;
}

RHIPipeline* PipelineCache::GetFroxelVolumetricIntegrationPipeline()
{
    auto* effects = GetLightingEffectPipelines();
    return effects ? effects->AcquireFroxelPipeline(FroxelPipelineStage::Integration) : nullptr;
}

RHIPipeline* PipelineCache::GetFroxelVolumetricTemporalPipeline()
{
    auto* effects = GetLightingEffectPipelines();
    return effects ? effects->AcquireFroxelPipeline(FroxelPipelineStage::Temporal) : nullptr;
}

RHIPipeline* PipelineCache::GetFroxelVolumetricCompositePipeline()
{
    auto* effects = GetLightingEffectPipelines();
    return effects ? effects->AcquireFroxelPipeline(FroxelPipelineStage::Composite) : nullptr;
}

RHIPipeline* PipelineCache::GetGPUDrivenGBufferPipelineForVariant(
    MaterialPipelineVariant variant,
    MaterialCullMode cullMode,
    bool reverseWinding)
{
    if (!IsValidSurfaceCullMode(cullMode))
    {
        SetLastError("Invalid GPU-driven GBuffer pipeline request");
        return nullptr;
    }
    const char* debugName = variant == MaterialPipelineVariant::Masked
        ? "GPUDrivenGBufferMaskedPipeline"
        : "GPUDrivenGBufferOpaquePipeline";
    RHIGraphicsPipelineDesc desc = BuildGPUDrivenDefaultLitPipelineDesc(
        debugName,
        BuildDepthStencilState(m_config.reverseZ, true),
        RHIBlendState::Default(),
        RHIFormat::RGBA8_UNORM_SRGB,
        cullMode,
        reverseWinding);
    return GetOrCreateGBufferPipeline(
        std::move(desc), variant,
        RVX_PIPELINE_PURPOSE_GBUFFER_GPU_DRIVEN, debugName).Get();
}

RHIPipeline* PipelineCache::GetInstancedMaterialGBufferPipelineForVariant(
    MaterialPipelineVariant variant,
    MaterialCullMode cullMode,
    bool reverseWinding)
{
    if (!IsValidSurfaceCullMode(cullMode))
    {
        SetLastError("Invalid instanced GBuffer pipeline request");
        return nullptr;
    }
    const char* debugName = variant == MaterialPipelineVariant::Masked
        ? "InstancedGBufferMaskedPipeline"
        : "InstancedGBufferOpaquePipeline";
    RHIGraphicsPipelineDesc desc =
        BuildInstancedMaterialDefaultLitPipelineDesc(
            debugName,
            BuildDepthStencilState(m_config.reverseZ, true),
            RHIBlendState::Default(),
            RHIFormat::RGBA8_UNORM_SRGB,
            cullMode,
            reverseWinding);
    return GetOrCreateGBufferPipeline(
        std::move(desc), variant,
        RVX_PIPELINE_PURPOSE_GBUFFER_INSTANCED, debugName).Get();
}

RHIPipeline* PipelineCache::GetGPUSceneGBufferPipelineForVariant(
    MaterialPipelineVariant variant,
    MaterialCullMode cullMode,
    bool reverseWinding)
{
    if (!IsGPUSceneRasterReady() || !IsValidSurfaceCullMode(cullMode))
    {
        return nullptr;
    }
    const char* debugName = variant == MaterialPipelineVariant::Masked
        ? "GPUSceneGBufferMaskedPipeline"
        : "GPUSceneGBufferOpaquePipeline";
    RHIGraphicsPipelineDesc desc = BuildGPUSceneDefaultLitPipelineDesc(
        debugName,
        BuildDepthStencilState(m_config.reverseZ, true),
        RHIBlendState::Default(),
        RHIFormat::RGBA8_UNORM_SRGB,
        false,
        cullMode,
        reverseWinding);
    return GetOrCreateGBufferPipeline(
        std::move(desc), variant,
        RVX_PIPELINE_PURPOSE_GBUFFER_GPU_SCENE, debugName).Get();
}

RHIPipeline* PipelineCache::GetGPUSceneInstancedMaterialGBufferPipelineForVariant(
    MaterialPipelineVariant variant,
    MaterialCullMode cullMode,
    bool reverseWinding)
{
    if (!IsGPUSceneRasterReady() || !IsValidSurfaceCullMode(cullMode))
    {
        return nullptr;
    }
    const char* debugName = variant == MaterialPipelineVariant::Masked
        ? "GPUSceneInstancedGBufferMaskedPipeline"
        : "GPUSceneInstancedGBufferOpaquePipeline";
    RHIGraphicsPipelineDesc desc = BuildGPUSceneDefaultLitPipelineDesc(
        debugName,
        BuildDepthStencilState(m_config.reverseZ, true),
        RHIBlendState::Default(),
        RHIFormat::RGBA8_UNORM_SRGB,
        true,
        cullMode,
        reverseWinding);
    return GetOrCreateGBufferPipeline(
        std::move(desc), variant,
        RVX_PIPELINE_PURPOSE_GBUFFER_GPU_SCENE_INSTANCED, debugName).Get();
}

const char* PipelineCache::GetEnvironmentIBLFallbackReasonName(
    EnvironmentIBLFallbackReason reason)
{
    switch (reason)
    {
        case EnvironmentIBLFallbackReason::None: return "None";
        case EnvironmentIBLFallbackReason::Disabled: return "Disabled";
        case EnvironmentIBLFallbackReason::MissingIrradianceSRV: return "MissingIrradianceSRV";
        case EnvironmentIBLFallbackReason::MissingPrefilteredEnvironmentSRV: return "MissingPrefilteredEnvironmentSRV";
        case EnvironmentIBLFallbackReason::MissingBRDFLUTSRV: return "MissingBRDFLUTSRV";
        case EnvironmentIBLFallbackReason::MissingSampler: return "MissingSampler";
        case EnvironmentIBLFallbackReason::FallbackUnavailable: return "FallbackUnavailable";
        default: return "Unknown";
    }
}

void PipelineCache::ResetGPUSceneRasterState()
{
    if (m_rasterPipelines)
    {
        m_rasterPipelines->ForgetLayout(m_gpuSceneRasterPipelineLayout.Get(), m_pipelineStateStore);
    }

    const auto isGPUScenePipeline = [this](const RHIPipelineRef& pipeline)
    {
        const RHIPipeline* const candidate = pipeline.Get();
        if (!candidate)
        {
            return false;
        }

        if (candidate == m_gpuSceneOpaquePipeline.Get() ||
            candidate == m_gpuSceneInstancedMaterialOpaquePipeline.Get() ||
            candidate == m_gpuSceneMaskedPipeline.Get() ||
            candidate == m_gpuSceneDepthOnlyPipeline.Get())
        {
            return true;
        }

        return std::any_of(
            m_gpuSceneRasterPipelines.begin(),
            m_gpuSceneRasterPipelines.end(),
            [candidate](const auto& entry)
            {
                return entry.second.Get() == candidate;
            });
    };
    m_pipelineStateStore.RemoveMatching(isGPUScenePipeline);

    m_gpuSceneOpaquePipeline.Reset();
    m_gpuSceneInstancedMaterialOpaquePipeline.Reset();
    m_gpuSceneMaskedPipeline.Reset();
    m_gpuSceneDepthOnlyPipeline.Reset();
    m_gpuSceneRasterPipelines.clear();
    m_gpuSceneRasterPipelineLayout.Reset();
    m_gpuSceneRasterObjectSetLayout.Reset();
    m_gpuSceneVertexShader.Reset();
    m_gpuSceneInstancedMaterialVertexShader.Reset();
    m_gpuSceneDepthOnlyVertexShader.Reset();
    m_gpuSceneVsCompileResult.reset();
    m_gpuSceneInstancedMaterialVsCompileResult.reset();
    m_gpuSceneDepthOnlyVsCompileResult.reset();
}

void PipelineCache::DisableGPUSceneRaster(std::string reason)
{
    ResetGPUSceneRasterState();
    m_gpuSceneRasterUnavailableReason = std::move(reason);
    RVX_RENDER_WARN("PipelineCache: GPU-scene raster unavailable: {}",
                    m_gpuSceneRasterUnavailableReason);
}

RHIPipeline* PipelineCache::GetGPUSceneDepthOnlyPipeline(
    MaterialCullMode cullMode,
    bool reverseWinding)
{
    if (!IsGPUSceneRasterReady() || !IsValidSurfaceCullMode(cullMode))
    {
        return nullptr;
    }
    if (cullMode == MaterialCullMode::Back && !reverseWinding &&
        !m_gpuSceneDepthOnlyPipeline)
    {
        RHIPipelineRef pipeline = GetOrCreateGPUSceneDepthOnlyPipeline(
            cullMode, false);
        if (!pipeline)
        {
            DisableGPUSceneRaster("Failed to create GPU-scene depth-only pipeline");
            return nullptr;
        }
        m_gpuSceneDepthOnlyPipeline = std::move(pipeline);
    }
    if (cullMode == MaterialCullMode::Back && !reverseWinding)
    {
        return m_gpuSceneDepthOnlyPipeline.Get();
    }
    return GetOrCreateGPUSceneDepthOnlyPipeline(cullMode, reverseWinding).Get();
}

ShadowDepthBiasState PipelineCache::SanitizeShadowDepthBiasState(const ShadowDepthBiasState& biasState)
{
    return SanitizeRasterShadowDepthBias(biasState);
}

RHIPipeline* PipelineCache::GetShadowDepthPipeline(const ShadowDepthBiasState& biasState)
{
    return GetShadowDepthPipeline(
        biasState, DefaultLitDirectVertexInputMode::Skinned);
}

RHIPipeline* PipelineCache::GetShadowDepthPipeline(
    const ShadowDepthBiasState& biasState,
    DefaultLitDirectVertexInputMode inputMode,
    MaterialCullMode cullMode,
    bool reverseWinding)
{
    if (!IsValidSurfaceCullMode(cullMode))
    {
        SetLastError("Invalid shadow cull mode");
        return nullptr;
    }
    return GetOrCreateShadowDepthPipeline(
        biasState,
        inputMode,
        cullMode,
        reverseWinding,
        ShadowDepthPipelineUsage::Directional).Get();
}

RHIPipelineRef PipelineCache::TrackGPUSceneRasterPipeline(
    uint64 stateHash,
    RHIPipelineRef pipeline)
{
    if (!pipeline)
    {
        return {};
    }

    m_gpuSceneRasterPipelines.insert_or_assign(stateHash, pipeline);
    return pipeline;
}

RHIPipeline* PipelineCache::GetMaskedShadowDepthPipeline(
    const ShadowDepthBiasState& biasState,
    DefaultLitDirectVertexInputMode inputMode,
    MaterialCullMode cullMode,
    bool reverseWinding)
{
    if (!IsValidSurfaceCullMode(cullMode))
    {
        SetLastError("Invalid masked shadow cull mode");
        return nullptr;
    }
    return GetOrCreateMaskedShadowDepthPipeline(
        biasState,
        inputMode,
        cullMode,
        reverseWinding,
        ShadowDepthPipelineUsage::Directional).Get();
}

RHIPipeline* PipelineCache::GetInstancedShadowDepthPipeline(
    const ShadowDepthBiasState& biasState,
    MaterialCullMode cullMode,
    bool reverseWinding)
{
    if (!IsValidSurfaceCullMode(cullMode))
    {
        SetLastError("Invalid instanced shadow cull mode");
        return nullptr;
    }
    return GetOrCreateInstancedShadowDepthPipeline(
        biasState,
        cullMode,
        reverseWinding,
        ShadowDepthPipelineUsage::Directional).Get();
}

RHIPipeline* PipelineCache::GetLocalShadowDepthPipeline(
    const ShadowDepthBiasState& biasState,
    DefaultLitDirectVertexInputMode inputMode,
    MaterialCullMode cullMode,
    bool reverseWinding)
{
    if (!IsValidSurfaceCullMode(cullMode))
    {
        SetLastError("Invalid local shadow cull mode");
        return nullptr;
    }
    return GetOrCreateShadowDepthPipeline(
        biasState,
        inputMode,
        cullMode,
        reverseWinding,
        ShadowDepthPipelineUsage::LocalForwardZ).Get();
}

RHIPipeline* PipelineCache::GetMaskedLocalShadowDepthPipeline(
    const ShadowDepthBiasState& biasState,
    DefaultLitDirectVertexInputMode inputMode,
    MaterialCullMode cullMode,
    bool reverseWinding)
{
    if (!IsValidSurfaceCullMode(cullMode))
    {
        SetLastError("Invalid masked local shadow cull mode");
        return nullptr;
    }
    return GetOrCreateMaskedShadowDepthPipeline(
        biasState,
        inputMode,
        cullMode,
        reverseWinding,
        ShadowDepthPipelineUsage::LocalForwardZ).Get();
}

RHIPipeline* PipelineCache::GetInstancedLocalShadowDepthPipeline(
    const ShadowDepthBiasState& biasState,
    MaterialCullMode cullMode,
    bool reverseWinding)
{
    if (!IsValidSurfaceCullMode(cullMode))
    {
        SetLastError("Invalid instanced local shadow cull mode");
        return nullptr;
    }
    return GetOrCreateInstancedShadowDepthPipeline(
        biasState,
        cullMode,
        reverseWinding,
        ShadowDepthPipelineUsage::LocalForwardZ).Get();
}

RHIPipeline* PipelineCache::GetSkyboxPipeline(RHIFormat outputFormat)
{
    return GetSkyboxPipeline(outputFormat, true);
}

RHIPipeline* PipelineCache::GetSkyboxPipeline(RHIFormat outputFormat, bool depthTest)
{
    if (outputFormat == RHIFormat::Unknown)
    {
        if (depthTest)
        {
            return GetSkyboxPipeline();
        }
    }

    return GetOrCreateSkyboxPipeline(outputFormat, depthTest, false).Get();
}

RHIDescriptorSetLayout* PipelineCache::GetDiffuseGISpatialSetLayout() const
{
    return m_rayTracingPipelines ? m_rayTracingPipelines->GetDiffuseGISpatialSetLayout() : nullptr;
}

RHIDescriptorSetLayout* PipelineCache::GetDiffuseGICompositeSetLayout() const
{
    return m_rayTracingPipelines ? m_rayTracingPipelines->GetDiffuseGICompositeSetLayout() : nullptr;
}

RHIShaderTable* PipelineCache::GetDiffuseGIShaderTable() const
{
    return m_rayTracingPipelines ? m_rayTracingPipelines->GetDiffuseGIShaderTable() : nullptr;
}

RHIDescriptorSetLayout* PipelineCache::GetDiffuseGISetLayout() const
{
    return m_rayTracingPipelines ? m_rayTracingPipelines->GetDiffuseGISetLayout() : nullptr;
}

RHIPipeline* PipelineCache::GetRayTracedReflectionCompositePipeline() const
{
    return m_rayTracingPipelines ? m_rayTracingPipelines->GetRayTracedReflectionCompositePipeline() : nullptr;
}

RHIPipeline* PipelineCache::GetRayTracedReflectionDenoisePipeline() const
{
    return m_rayTracingPipelines ? m_rayTracingPipelines->GetRayTracedReflectionDenoisePipeline() : nullptr;
}

RHIPipeline* PipelineCache::GetRayTracedShadowPipeline() const
{
    return m_rayTracingPipelines ? m_rayTracingPipelines->GetRayTracedShadowPipeline() : nullptr;
}

RHIPipeline* PipelineCache::GetRayTracedReflectionPipeline() const
{
    return m_rayTracingPipelines ? m_rayTracingPipelines->GetRayTracedReflectionPipeline() : nullptr;
}

RHIShaderTable* PipelineCache::GetRayTracedShadowShaderTable() const
{
    return m_rayTracingPipelines ? m_rayTracingPipelines->GetRayTracedShadowShaderTable() : nullptr;
}

RHIShaderTable* PipelineCache::GetRayTracedReflectionShaderTable() const
{
    return m_rayTracingPipelines ? m_rayTracingPipelines->GetRayTracedReflectionShaderTable() : nullptr;
}

RHIPipelineLayout* PipelineCache::GetRayTracedReflectionDenoiseLayout() const
{
    return m_rayTracingPipelines ? m_rayTracingPipelines->GetRayTracedReflectionDenoiseLayout() : nullptr;
}

RHIPipelineLayout* PipelineCache::GetRayTracedShadowLayout() const
{
    return m_rayTracingPipelines ? m_rayTracingPipelines->GetRayTracedShadowLayout() : nullptr;
}

RHIPipelineLayout* PipelineCache::GetRayTracedReflectionLayout() const
{
    return m_rayTracingPipelines ? m_rayTracingPipelines->GetRayTracedReflectionLayout() : nullptr;
}

RHIDescriptorSetLayout* PipelineCache::GetRayTracedReflectionDenoiseSetLayout() const
{
    return m_rayTracingPipelines ? m_rayTracingPipelines->GetRayTracedReflectionDenoiseSetLayout() : nullptr;
}

RHIDescriptorSetLayout* PipelineCache::GetRayTracedShadowSetLayout() const
{
    return m_rayTracingPipelines ? m_rayTracingPipelines->GetRayTracedShadowSetLayout() : nullptr;
}

RHIDescriptorSetLayout* PipelineCache::GetRayTracedReflectionSetLayout() const
{
    return m_rayTracingPipelines ? m_rayTracingPipelines->GetRayTracedReflectionSetLayout() : nullptr;
}

IRayTracingPipelineProvider* PipelineCache::GetRayTracingPipelineProvider() const noexcept
{
    return m_rayTracingPipelines.get();
}

IPostProcessPipelineProvider* PipelineCache::GetPostProcessPipelines() noexcept
{
    return m_postProcessPipelines.get();
}

IToneBloomPipelineProvider* PipelineCache::GetToneBloomPipelines() noexcept
{
    return m_toneBloom.get();
}

RHIPipelineLayout* PipelineCache::GetExposurePostProcessLayout() const
{
    return m_toneBloom ? m_toneBloom->GetDefault(ToneBloomEffect::ToneMapping).layout.Get() : nullptr;
}

RHIDescriptorSetLayout* PipelineCache::GetExposurePostProcessSetLayout() const
{
    return m_toneBloom ? m_toneBloom->GetDefault(ToneBloomEffect::ToneMapping).setLayout.Get() : nullptr;
}

RHIPipeline* PipelineCache::GetToneMappingPipeline() const
{
    return m_toneBloom ? m_toneBloom->GetDefault(ToneBloomEffect::ToneMapping).pipeline.Get() : nullptr;
}

RHIPipeline* PipelineCache::GetToneMappingPipeline(RHIFormat outputFormat)
{
    return m_toneBloom ? m_toneBloom->Acquire(ToneBloomEffect::ToneMapping, outputFormat).pipeline.Get() : nullptr;
}

RHIPipeline* PipelineCache::GetScreenSpaceOutlinePipeline(
    RHIFormat outputFormat)
{
    return m_postProcessPipelines
        ? m_postProcessPipelines->Acquire(PostProcessEffect::Outline, outputFormat).pipeline.Get()
        : nullptr;
}

RHIPipeline* PipelineCache::GetScreenSpaceOutlineVerifierPipeline(
    RHIFormat outputFormat)
{
    return m_postProcessPipelines
        ? m_postProcessPipelines->Acquire(PostProcessEffect::OutlineVerifier, outputFormat).pipeline.Get()
        : nullptr;
}

RHIPipelineLayout* PipelineCache::GetBloomLayout() const
{
    return m_toneBloom ? m_toneBloom->GetDefault(ToneBloomEffect::Bloom).layout.Get() : nullptr;
}

RHIDescriptorSetLayout* PipelineCache::GetBloomSetLayout() const
{
    return m_toneBloom ? m_toneBloom->GetDefault(ToneBloomEffect::Bloom).setLayout.Get() : nullptr;
}

RHIPipeline* PipelineCache::GetBloomPipeline() const
{
    return m_toneBloom ? m_toneBloom->GetDefault(ToneBloomEffect::Bloom).pipeline.Get() : nullptr;
}

RHIPipeline* PipelineCache::GetBloomPipeline(RHIFormat outputFormat)
{
    return m_toneBloom ? m_toneBloom->Acquire(ToneBloomEffect::Bloom, outputFormat).pipeline.Get() : nullptr;
}

RHIPipeline* PipelineCache::GetOpaqueSceneColorPyramidPipeline(
    RHIFormat outputFormat)
{
    return m_postProcessPipelines
        ? m_postProcessPipelines->Acquire(PostProcessEffect::OpaqueSceneColorPyramid, outputFormat).pipeline.Get()
        : nullptr;
}

RHIPipeline* PipelineCache::GetTransmissionDepthPyramidPipeline()
{
    return m_postProcessPipelines ? m_postProcessPipelines->GetTransmissionDepthPyramidPipeline() : nullptr;
}

RHIPipeline* PipelineCache::GetTransparentTemporalRasterPipeline(
    DefaultLitDirectVertexInputMode inputMode, MaterialCullMode cullMode,
    bool reverseWinding, bool weighted)
{
    if (!m_rasterPipelines || !m_device || !m_shaderProgramLoader ||
        (inputMode != DefaultLitDirectVertexInputMode::Rigid &&
         inputMode != DefaultLitDirectVertexInputMode::Skinned) ||
        !IsValidSurfaceCullMode(cullMode))
    {
        SetLastError("Transparent temporal raster requires initialized resources and valid raster policy");
        return nullptr;
    }
    const auto& caps = m_device->GetCapabilities();
    if (!caps.supportsIndependentColorAttachmentBlend ||
        !caps.GetFormatCapabilities(RHIFormat::RGBA16_FLOAT).colorAttachment ||
        !caps.GetFormatCapabilities(RHIFormat::R32_UINT).colorAttachment ||
        !caps.GetFormatCapabilities(RHIFormat::R16_FLOAT).colorAttachmentBlend)
    {
        SetLastError("Transparent temporal raster requires independent MRT and R16F blend support");
        return nullptr;
    }
    const size_t vertex = inputMode == DefaultLitDirectVertexInputMode::Rigid ? 0u : 1u;
    const size_t pixel = weighted ? 3u : 2u;
    constexpr std::array<const char*, 4> entries{"VSRigid", "VSSkinned", "PSSorted", "PSWeighted"};
    for (const size_t index : {vertex, pixel})
    {
        if (m_transparentTemporalRasterShaders[index]) continue;
        RenderShaderLoadDesc request;
        request.path = m_shaderDir + "/Translucency/TransparentTemporalRaster.hlsl";
        request.entryPoint = entries[index];
        request.stage = index < 2 ? RHIShaderStage::Vertex : RHIShaderStage::Pixel;
        request.backend = m_device->GetBackendType();
        if (request.backend == RHIBackendType::DX11)
            request.targetProfile = index < 2 ? "vs_5_0" : "ps_5_0";
        auto loaded = m_shaderProgramLoader->LoadFromFile(m_device, request);
        if (!loaded.compileResult.success || !loaded.shader)
        {
            SetLastError("Transparent temporal raster shader unavailable: " + loaded.compileResult.errorMessage);
            return nullptr;
        }
        m_transparentTemporalRasterShaders[index] = loaded.shader;
        m_transparentTemporalRasterMetadata[index] =
            std::make_unique<ShaderProgramMetadata>(std::move(loaded.compileResult));
    }
    RasterPipelineFeedback feedback;
    RHIPipelineRef pipeline = m_rasterPipelines->GetOrCreateTransparentTemporalRasterPipeline(
        GetRasterPipelineInputs(), m_pipelineStateStore, feedback,
        m_transparentTemporalRasterShaders[vertex].Get(),
        m_transparentTemporalRasterShaders[pixel].Get(),
        inputMode, cullMode, reverseWinding, weighted);
    ObserveRasterPipelineFeedback(feedback, MaterialPipelineVariant::Transparent);
    return pipeline.Get();
}

RHIPipeline* PipelineCache::GetTransparentTemporalCandidateResolvePipeline()
{
    return m_postProcessPipelines ? m_postProcessPipelines->GetTransparentTemporalCandidateResolvePipeline() : nullptr;
}

RHIPipeline* PipelineCache::GetTransparentTemporalResolvePipeline(bool allowHistory)
{
    return m_postProcessPipelines ? m_postProcessPipelines->GetTransparentTemporalResolvePipeline(allowHistory) : nullptr;
}

RHIPipeline* PipelineCache::GetCameraVelocityPipeline(RHIFormat outputFormat)
{
    if (!m_postProcessPipelines || !m_postProcessPipelines->GetDevice())
    {
        return nullptr;
    }
    const auto format = outputFormat == RHIFormat::Unknown ? RHIFormat::RG16_FLOAT : outputFormat;
    if (format == RHIFormat::RG16_FLOAT)
    {
        if (!m_postProcessPipelines->GetDefault(PostProcessEffect::CameraVelocity).pipeline)
        {
            static_cast<void>(m_postProcessPipelines->Prewarm(PostProcessEffect::CameraVelocity, format));
        }
        return GetCameraVelocityPipeline();
    }
    return m_postProcessPipelines->Acquire(PostProcessEffect::CameraVelocity, format).pipeline.Get();
}

RHIPipeline* PipelineCache::GetObjectVelocityPipeline(RHIFormat outputFormat)
{
    return GetObjectVelocityPipeline(
        outputFormat, DefaultLitDirectVertexInputMode::Skinned);
}

RHIPipeline* PipelineCache::GetObjectVelocityPipeline(
    RHIFormat outputFormat,
    DefaultLitDirectVertexInputMode inputMode,
    MaterialCullMode cullMode,
    bool reverseWinding)
{
    if (!IsValidSurfaceCullMode(cullMode))
    {
        SetLastError("Invalid object velocity cull mode");
        return nullptr;
    }
    const RHIFormat resolvedFormat = outputFormat == RHIFormat::Unknown ? RHIFormat::RG16_FLOAT : outputFormat;
    if (resolvedFormat == RHIFormat::RG16_FLOAT &&
        cullMode == MaterialCullMode::Back && !reverseWinding)
    {
        RHIPipelineRef& cached =
            inputMode == DefaultLitDirectVertexInputMode::Rigid
                ? m_rigidObjectVelocityPipeline
                : m_objectVelocityPipeline;
        if (!cached)
        {
            cached = GetOrCreateObjectVelocityPipeline(
                resolvedFormat, inputMode, cullMode, false);
        }
        return cached.Get();
    }

    return GetOrCreateObjectVelocityPipeline(
        resolvedFormat, inputMode, cullMode, reverseWinding).Get();
}

RHIPipeline* PipelineCache::GetMaskedObjectVelocityPipeline(RHIFormat outputFormat)
{
    return GetMaskedObjectVelocityPipeline(
        outputFormat, DefaultLitDirectVertexInputMode::Skinned);
}

RHIPipeline* PipelineCache::GetMaskedObjectVelocityPipeline(
    RHIFormat outputFormat,
    DefaultLitDirectVertexInputMode inputMode,
    MaterialCullMode cullMode,
    bool reverseWinding)
{
    if (!IsValidSurfaceCullMode(cullMode))
    {
        SetLastError("Invalid masked object velocity cull mode");
        return nullptr;
    }
    const RHIFormat resolvedFormat = outputFormat == RHIFormat::Unknown ? RHIFormat::RG16_FLOAT : outputFormat;
    if (resolvedFormat == RHIFormat::RG16_FLOAT &&
        cullMode == MaterialCullMode::Back && !reverseWinding)
    {
        RHIPipelineRef& cached =
            inputMode == DefaultLitDirectVertexInputMode::Rigid
                ? m_rigidMaskedObjectVelocityPipeline
                : m_maskedObjectVelocityPipeline;
        if (!cached)
        {
            cached = GetOrCreateMaskedObjectVelocityPipeline(
                resolvedFormat, inputMode, cullMode, false);
        }
        return cached.Get();
    }

    return GetOrCreateMaskedObjectVelocityPipeline(
        resolvedFormat, inputMode, cullMode, reverseWinding).Get();
}

RHIPipeline* PipelineCache::GetRayTracedReflectionCompositePipeline(RHIFormat outputFormat)
{
    return m_rayTracingPipelines ? m_rayTracingPipelines->GetRayTracedReflectionCompositePipeline(outputFormat) : nullptr;
}

RHIPipeline* PipelineCache::GetRayTracedReflectionDenoisePipeline(RHIFormat outputFormat)
{
    return m_rayTracingPipelines ? m_rayTracingPipelines->GetRayTracedReflectionDenoisePipeline(outputFormat) : nullptr;
}

RHIPipeline* PipelineCache::GetColorGradingPipeline(RHIFormat outputFormat)
{
    return m_postProcessPipelines
        ? m_postProcessPipelines->Acquire(PostProcessEffect::ColorGrading, outputFormat).pipeline.Get()
        : nullptr;
}

RHIPipeline* PipelineCache::GetChromaticAberrationPipeline(RHIFormat outputFormat)
{
    return m_postProcessPipelines
        ? m_postProcessPipelines->Acquire(PostProcessEffect::ChromaticAberration, outputFormat).pipeline.Get()
        : nullptr;
}

RHIPipeline* PipelineCache::GetFXAAPipeline(RHIFormat outputFormat)
{
    return m_postProcessPipelines
        ? m_postProcessPipelines->Acquire(PostProcessEffect::FXAA, outputFormat).pipeline.Get()
        : nullptr;
}

RHIPipeline* PipelineCache::GetTAAResolvePipeline(RHIFormat outputFormat)
{
    return m_postProcessPipelines
        ? m_postProcessPipelines->Acquire(PostProcessEffect::TAA, outputFormat).pipeline.Get()
        : nullptr;
}

RHIPipeline* PipelineCache::GetFilmGrainPipeline(RHIFormat outputFormat)
{
    return m_postProcessPipelines
        ? m_postProcessPipelines->Acquire(PostProcessEffect::FilmGrain, outputFormat).pipeline.Get()
        : nullptr;
}

RHIPipeline* PipelineCache::GetVignettePipeline(RHIFormat outputFormat)
{
    return m_postProcessPipelines
        ? m_postProcessPipelines->Acquire(PostProcessEffect::Vignette, outputFormat).pipeline.Get()
        : nullptr;
}

RHIPipeline* PipelineCache::GetUIPipeline(RHIFormat outputFormat)
{
    if (outputFormat == RHIFormat::Unknown)
    {
        return GetUIPipeline();
    }

    return GetOrCreateUIPipeline(outputFormat).Get();
}


bool PipelineCache::CreateObjectConstantBuffer()
{
    m_objectBindings = std::make_unique<ObjectConstantBindings>();
    return m_objectBindings->Initialize(m_device, GetObjectSetLayout());
}

bool PipelineCache::EnsureObjectInstanceFallbackBuffer()
{
    return m_objectBindings && m_objectBindings->EnsureObjectInstanceFallbackBuffer();
}

bool PipelineCache::EnsureObjectSkinningPaletteFallbackBuffers()
{
    return m_objectBindings && m_objectBindings->EnsureObjectSkinningPaletteFallbackBuffers();
}

bool PipelineCache::ResolveSkinningPaletteBuffers(
    const SkinningPaletteBufferBinding& requested,
    SkinningPaletteBufferBinding& outResolved) const
{
    return m_objectBindings && m_objectBindings->ResolveSkinningPaletteBuffers(requested, outResolved);
}

bool PipelineCache::BuildObjectConstants(
    const Mat4& worldMatrix,
    const Mat4& normalMatrix,
    const Mat4& previousWorldMatrix,
    const Mat4& previousViewProjectionMatrix,
    bool previousWorldViewProjectionValid,
    bool receivesShadow,
    const SkinningPaletteBufferBinding& skinningPalettes,
    const SkinningPaletteSliceBinding& skinningSlice,
    ObjectConstants& outConstants) const
{
    return m_objectBindings && m_objectBindings->BuildObjectConstants(worldMatrix, normalMatrix, previousWorldMatrix, previousViewProjectionMatrix,
        previousWorldViewProjectionValid, receivesShadow, skinningPalettes, skinningSlice, outConstants);
}















bool PipelineCache::CreatePipeline()
{
    const RHIDepthStencilState writableDepthState = BuildDepthStencilState(m_config.reverseZ, true);
    const RHIDepthStencilState readOnlyDepthState = BuildDepthStencilState(m_config.reverseZ, false);

    m_opaquePipeline = GetOrCreateDefaultLitPipeline(MaterialPipelineVariant::Opaque,
                                                     "DefaultOpaquePipeline",
                                                     writableDepthState,
                                                     RHIBlendState::Default(),
                                                      m_renderTargetFormat,
                                                      DefaultLitDirectVertexInputMode::Skinned,
                                                      MaterialCullMode::Back,
                                                      false,
                                                      true);
    if (!m_opaquePipeline)
    {
        if (m_lastError.empty())
        {
            SetLastError("Failed to create opaque pipeline");
        }
        return false;
    }

    m_maskedPipeline = GetOrCreateDefaultLitPipeline(MaterialPipelineVariant::Masked,
                                                     "DefaultMaskedPipeline",
                                                     writableDepthState,
                                                     RHIBlendState::Default(),
                                                      m_renderTargetFormat,
                                                      DefaultLitDirectVertexInputMode::Skinned,
                                                      MaterialCullMode::Back,
                                                      false,
                                                      true);
    if (!m_maskedPipeline)
    {
        if (m_lastError.empty())
        {
            SetLastError("Failed to create masked pipeline");
        }
        return false;
    }

    RHIBlendState transparentBlend = RHIBlendState::Default();
    transparentBlend.renderTargets[0] = RHIRenderTargetBlendState::AlphaBlend();

    m_transparentPipeline = GetOrCreateDefaultLitPipeline(MaterialPipelineVariant::Transparent,
                                                          "DefaultTransparentPipeline",
                                                          readOnlyDepthState,
                                                          transparentBlend,
                                                           m_renderTargetFormat,
                                                           DefaultLitDirectVertexInputMode::Skinned,
                                                           MaterialCullMode::Back,
                                                           false,
                                                           true);
    if (!m_transparentPipeline)
    {
        if (m_lastError.empty())
        {
            SetLastError("Failed to create transparent pipeline");
        }
        return false;
    }

    m_depthOnlyPipeline = GetOrCreateDepthOnlyPipeline();
    if (!m_depthOnlyPipeline)
    {
        if (m_lastError.empty())
        {
            SetLastError("Failed to create depth-only pipeline");
        }
        return false;
    }

    m_skyboxPipeline = GetOrCreateSkyboxPipeline(m_renderTargetFormat);
    if (!m_skyboxPipeline)
    {
        if (m_lastError.empty())
        {
            SetLastError("Failed to create Skybox pipeline");
        }
        return false;
    }

    if (!m_toneBloom->Prewarm(ToneBloomEffect::ToneMapping, m_toneMappingOutputFormat))
    {
        if (m_lastError.empty())
        {
            SetLastError("Failed to create ToneMapping pipeline");
        }
        return false;
    }

    if (!m_toneBloom->Prewarm(ToneBloomEffect::Bloom, m_postProcessIntermediateFormat))
    {
        if (m_lastError.empty())
        {
            SetLastError("Failed to create Bloom pipeline");
        }
        return false;
    }

    if (!m_rayTracingPipelines->PrewarmReflectionComposite())
    {
        if (m_lastError.empty())
        {
            SetLastError("Failed to create RayTracedReflectionComposite pipeline");
        }
        return false;
    }

    if (!m_rayTracingPipelines->PrewarmReflectionDenoise())
    {
        if (m_lastError.empty())
        {
            SetLastError("Failed to create RayTracedReflectionDenoise pipeline");
        }
        return false;
    }

    ILightingEffectPipelines& lightingEffects = m_deferredLighting->GetEffects();
    const bool gtaoReady = lightingEffects.PrewarmGTAO();
    m_stats.gtaoSurfacePipelineHash =
        lightingEffects.GetGTAOPipelineHash(GTAOPipelineStage::Surface);
    m_stats.gtaoHorizonPipelineHash =
        lightingEffects.GetGTAOPipelineHash(GTAOPipelineStage::Horizon);
    m_stats.gtaoBilateralHorizontalPipelineHash =
        lightingEffects.GetGTAOPipelineHash(GTAOPipelineStage::BilateralHorizontal);
    m_stats.gtaoBilateralVerticalPipelineHash =
        lightingEffects.GetGTAOPipelineHash(GTAOPipelineStage::BilateralVertical);
    m_stats.gtaoTemporalPipelineHash =
        lightingEffects.GetGTAOPipelineHash(GTAOPipelineStage::Temporal);
    if (!gtaoReady)
    {
        if (m_lastError.empty())
        {
            SetLastError("Failed to create GTAO pipeline family");
        }
        return false;
    }

    const bool opaqueSceneColorPyramidReady = m_postProcessPipelines->Prewarm(PostProcessEffect::OpaqueSceneColorPyramid, RHIFormat::RGBA16_FLOAT);
    if (!opaqueSceneColorPyramidReady)
    {
        if (m_lastError.empty())
        {
            SetLastError("Failed to create opaque scene-color pyramid pipeline");
        }
        return false;
    }

    const bool ssrHiZBaseReady = m_postProcessPipelines->Prewarm(PostProcessEffect::SSRHiZBase, RHIFormat::R32_FLOAT);
    const bool ssrHiZReduceReady = m_postProcessPipelines->Prewarm(PostProcessEffect::SSRHiZReduce, RHIFormat::R32_FLOAT);
    const bool ssrTraceReady = m_postProcessPipelines->Prewarm(PostProcessEffect::SSRTrace, RHIFormat::RGBA16_FLOAT);
    const bool ssrResolveReady = m_postProcessPipelines->Prewarm(PostProcessEffect::SSRResolve, RHIFormat::RGBA16_FLOAT);
    if (!ssrHiZBaseReady || !ssrHiZReduceReady ||
        !ssrTraceReady || !ssrResolveReady)
    {
        if (m_lastError.empty())
        {
            SetLastError("Failed to create Hi-Z SSR pipeline family");
        }
        return false;
    }

    // The outline pass is a pre-tone-map HDR feature. Build its only legal
    // RGBA16_FLOAT variant eagerly so feature readiness reflects a real
    // cooked pipeline rather than a later first-use side effect.
    const bool screenSpaceOutlineReady = m_postProcessPipelines->Prewarm(PostProcessEffect::Outline, RHIFormat::RGBA16_FLOAT);
    if (!screenSpaceOutlineReady)
    {
        if (m_lastError.empty())
        {
            SetLastError("Failed to create ScreenSpaceOutline pipeline");
        }
        return false;
    }

    const bool screenSpaceOutlineVerifierReady = m_postProcessPipelines->Prewarm(PostProcessEffect::OutlineVerifier, RHIFormat::R8_UNORM);
    if (!screenSpaceOutlineVerifierReady)
    {
        if (m_lastError.empty())
        {
            SetLastError("Failed to create ScreenSpaceOutline verifier pipeline");
        }
        return false;
    }

    const bool vignetteReady = m_postProcessPipelines->Prewarm(PostProcessEffect::Vignette, m_toneMappingOutputFormat);
    if (!vignetteReady)
    {
        if (m_lastError.empty())
        {
            SetLastError("Failed to create Vignette pipeline");
        }
        return false;
    }

    const bool filmGrainReady = m_postProcessPipelines->Prewarm(PostProcessEffect::FilmGrain, m_toneMappingOutputFormat);
    if (!filmGrainReady)
    {
        if (m_lastError.empty())
        {
            SetLastError("Failed to create FilmGrain pipeline");
        }
        return false;
    }

    const bool fxaaReady = m_postProcessPipelines->Prewarm(PostProcessEffect::FXAA, m_toneMappingOutputFormat);
    if (!fxaaReady)
    {
        if (m_lastError.empty())
        {
            SetLastError("Failed to create FXAA pipeline");
        }
        return false;
    }

    const bool colorGradingReady = m_postProcessPipelines->Prewarm(PostProcessEffect::ColorGrading, m_toneMappingOutputFormat);
    if (!colorGradingReady)
    {
        if (m_lastError.empty())
        {
            SetLastError("Failed to create ColorGrading pipeline");
        }
        return false;
    }

    const bool chromaticAberrationReady = m_postProcessPipelines->Prewarm(PostProcessEffect::ChromaticAberration, m_toneMappingOutputFormat);
    if (!chromaticAberrationReady)
    {
        if (m_lastError.empty())
        {
            SetLastError("Failed to create ChromaticAberration pipeline");
        }
        return false;
    }

    m_uiPipeline = GetOrCreateUIPipeline(m_toneMappingOutputFormat);
    if (!m_uiPipeline)
    {
        if (m_lastError.empty())
        {
            SetLastError("Failed to create UI pipeline");
        }
        return false;
    }

    // Keep the long-established default-pipeline creation order stable for
    // diagnostics and backend validation while still making masked depth a
    // predictable initialization-time capability for frame-plan compilation.
    m_maskedDepthOnlyPipeline = GetOrCreateMaskedDepthOnlyPipeline();
    if (!m_maskedDepthOnlyPipeline)
    {
        if (m_lastError.empty())
        {
            SetLastError("Failed to create masked depth-only pipeline");
        }
        return false;
    }

    // The three-target TAA resolve remains after the established default
    // pipeline sequence so backend diagnostics stay deterministic.
    const bool taaResolveReady = m_postProcessPipelines->Prewarm(PostProcessEffect::TAA, m_postProcessIntermediateFormat);
    if (!taaResolveReady)
    {
        if (m_lastError.empty())
        {
            SetLastError("Failed to create TAA resolve pipeline");
        }
        return false;
    }

    if (!m_rayTracingPipelines->CreateRayTracedShadowPipeline())
    {
        if (m_lastError.empty())
        {
            SetLastError("Failed to create ray-traced shadow pipeline");
        }
        return false;
    }

    if (!m_rayTracingPipelines->CreateRayTracedReflectionPipeline())
    {
        if (m_lastError.empty())
        {
            SetLastError("Failed to create ray-traced reflection pipeline");
        }
        return false;
    }

    RVX_CORE_DEBUG("PipelineCache: Created material pipeline variants, depth-only pipeline, Skybox pipeline, ToneMapping pipeline, Bloom pipeline, GTAO pipeline family, ScreenSpaceOutline pipeline, Vignette pipeline, FilmGrain pipeline, FXAA pipeline, ColorGrading pipeline, ChromaticAberration pipeline, UI pipeline, and optional ray tracing pipelines");
    return true;
}

RHIPipelineRef PipelineCache::GetOrCreateDefaultLitPipeline(MaterialPipelineVariant variant,
                                                            const char* debugName,
                                                            const RHIDepthStencilState& depthStencilState,
                                                            const RHIBlendState& blendState,
                                                             RHIFormat renderTargetFormat,
                                                             DefaultLitDirectVertexInputMode inputMode,
                                                             MaterialCullMode cullMode,
                                                             bool reverseWinding,
                                                             bool updatePrimaryStats,
                                                             RHIShader* pixelShaderOverride,
                                                             bool reactiveMaskMrt,
                                                             bool materialTransport)
{
    if (materialTransport)
    {
        pixelShaderOverride = GetTransportPixelShader(
            reactiveMaskMrt ? TransportPixel::Translucency : TransportPixel::Main);
        if (!pixelShaderOverride)
            return {};
    }
    if (!m_rasterPipelines)
    {
        return {};
    }
    RasterPipelineFeedback feedback;
    auto inputs = GetRasterPipelineInputs();
    inputs.materialTransport = materialTransport;
    RHIPipelineRef pipeline = m_rasterPipelines->GetOrCreateDefaultLitPipeline(
        inputs, m_pipelineStateStore, feedback, variant, debugName, depthStencilState, blendState, renderTargetFormat, inputMode, cullMode, reverseWinding, updatePrimaryStats, pixelShaderOverride, reactiveMaskMrt);
    ObserveRasterPipelineFeedback(feedback, variant);
    return pipeline;
}

RHIPipelineRef PipelineCache::GetOrCreateWeightedBlendedOITAccumulationPipeline(
    DefaultLitDirectVertexInputMode inputMode,
    MaterialCullMode cullMode,
    bool reverseWinding)
{
    if (!m_rasterPipelines)
    {
        return {};
    }
    RasterPipelineFeedback feedback;
    RHIPipelineRef pipeline = m_rasterPipelines->GetOrCreateWeightedBlendedOITAccumulationPipeline(
        GetRasterPipelineInputs(), m_pipelineStateStore, feedback,
        inputMode, cullMode, reverseWinding);
    if (feedback.stateHash)
    {
        m_stats.weightedBlendedOITAccumulationPipelineHash = *feedback.stateHash;
    }
    ObserveRasterPipelineFeedback(feedback, MaterialPipelineVariant::Transparent);
    return pipeline;
}

RHIPipelineRef PipelineCache::GetOrCreateGPUDrivenDefaultLitPipeline(MaterialPipelineVariant variant,
                                                                     const char* debugName,
                                                                     const RHIDepthStencilState& depthStencilState,
                                                                      const RHIBlendState& blendState,
                                                                      RHIFormat renderTargetFormat,
                                                                      MaterialCullMode cullMode,
                                                                      bool reverseWinding)
{
    if (!m_rasterPipelines)
    {
        return {};
    }
    RasterPipelineFeedback feedback;
    RHIPipelineRef pipeline = m_rasterPipelines->GetOrCreateGPUDrivenDefaultLitPipeline(
        GetRasterPipelineInputs(), m_pipelineStateStore, feedback, variant, debugName, depthStencilState, blendState, renderTargetFormat, cullMode, reverseWinding);
    ObserveRasterPipelineFeedback(feedback, variant);
    return pipeline;
}

RHIPipelineRef PipelineCache::GetOrCreateDepthOnlyPipeline(
    MaterialCullMode cullMode,
    bool reverseWinding)
{
    if (!m_rasterPipelines)
    {
        return {};
    }
    RasterPipelineFeedback feedback;
    RHIPipelineRef pipeline = m_rasterPipelines->GetOrCreateDepthOnlyPipeline(
        GetRasterPipelineInputs(), m_pipelineStateStore, feedback, cullMode, reverseWinding);
    ObserveRasterPipelineFeedback(feedback, MaterialPipelineVariant::Opaque);
    return pipeline;
}

RHIPipelineRef PipelineCache::GetOrCreateInstancedMaterialDefaultLitPipeline(
    MaterialPipelineVariant variant,
    const char* debugName,
    const RHIDepthStencilState& depthStencilState,
    const RHIBlendState& blendState,
    RHIFormat renderTargetFormat,
    MaterialCullMode cullMode,
    bool reverseWinding)
{
    if (!m_rasterPipelines)
    {
        return {};
    }
    RasterPipelineFeedback feedback;
    RHIPipelineRef pipeline = m_rasterPipelines->GetOrCreateInstancedMaterialDefaultLitPipeline(
        GetRasterPipelineInputs(), m_pipelineStateStore, feedback, variant, debugName, depthStencilState, blendState, renderTargetFormat, cullMode, reverseWinding);
    ObserveRasterPipelineFeedback(feedback, variant);
    return pipeline;
}

RHIPipelineRef PipelineCache::GetOrCreateRigidDepthOnlyPipeline(
    MaterialCullMode cullMode,
    bool reverseWinding)
{
    if (!m_rasterPipelines)
    {
        return {};
    }
    RasterPipelineFeedback feedback;
    RHIPipelineRef pipeline = m_rasterPipelines->GetOrCreateRigidDepthOnlyPipeline(
        GetRasterPipelineInputs(), m_pipelineStateStore, feedback, cullMode, reverseWinding);
    ObserveRasterPipelineFeedback(feedback, MaterialPipelineVariant::Opaque);
    return pipeline;
}

RHIPipelineRef PipelineCache::GetOrCreateGPUSceneDefaultLitPipeline(
    MaterialPipelineVariant variant,
    const char* debugName,
    const RHIDepthStencilState& depthStencilState,
    const RHIBlendState& blendState,
    RHIFormat renderTargetFormat,
    bool instancedMaterial,
    MaterialCullMode cullMode,
    bool reverseWinding)
{
    if (!m_rasterPipelines)
    {
        return {};
    }
    RasterPipelineFeedback feedback;
    RHIPipelineRef pipeline = m_rasterPipelines->GetOrCreateGPUSceneDefaultLitPipeline(
        GetRasterPipelineInputs(), m_pipelineStateStore, feedback, variant, debugName, depthStencilState, blendState, renderTargetFormat, instancedMaterial, cullMode, reverseWinding);
    ObserveRasterPipelineFeedback(feedback, variant);
    return feedback.stateHash
        ? TrackGPUSceneRasterPipeline(*feedback.stateHash, std::move(pipeline))
        : pipeline;
}

RHIPipelineRef PipelineCache::GetOrCreateMaskedDepthOnlyPipeline(
    DefaultLitDirectVertexInputMode inputMode,
    MaterialCullMode cullMode,
    bool reverseWinding)
{
    if (!m_rasterPipelines)
    {
        return {};
    }
    RasterPipelineFeedback feedback;
    RHIPipelineRef pipeline = m_rasterPipelines->GetOrCreateMaskedDepthOnlyPipeline(
        GetRasterPipelineInputs(), m_pipelineStateStore, feedback, inputMode, cullMode, reverseWinding);
    ObserveRasterPipelineFeedback(feedback, MaterialPipelineVariant::Masked);
    return pipeline;
}

RHIPipelineRef PipelineCache::GetOrCreateGPUDrivenDepthOnlyPipeline(
    MaterialCullMode cullMode,
    bool reverseWinding)
{
    if (!m_rasterPipelines)
    {
        return {};
    }
    RasterPipelineFeedback feedback;
    RHIPipelineRef pipeline = m_rasterPipelines->GetOrCreateGPUDrivenDepthOnlyPipeline(
        GetRasterPipelineInputs(), m_pipelineStateStore, feedback, cullMode, reverseWinding);
    ObserveRasterPipelineFeedback(feedback, MaterialPipelineVariant::Opaque);
    return pipeline;
}

RHIPipelineRef PipelineCache::GetOrCreateGPUSceneDepthOnlyPipeline(
    MaterialCullMode cullMode,
    bool reverseWinding)
{
    if (!m_rasterPipelines)
    {
        return {};
    }
    RasterPipelineFeedback feedback;
    RHIPipelineRef pipeline = m_rasterPipelines->GetOrCreateGPUSceneDepthOnlyPipeline(
        GetRasterPipelineInputs(), m_pipelineStateStore, feedback, cullMode, reverseWinding);
    ObserveRasterPipelineFeedback(feedback, MaterialPipelineVariant::Opaque);
    return feedback.stateHash
        ? TrackGPUSceneRasterPipeline(*feedback.stateHash, std::move(pipeline))
        : pipeline;
}

RHIPipelineRef PipelineCache::GetOrCreateShadowDepthPipeline(
    const ShadowDepthBiasState& biasState,
    DefaultLitDirectVertexInputMode inputMode,
    MaterialCullMode cullMode,
    bool reverseWinding,
    ShadowDepthPipelineUsage usage)
{
    if (!m_rasterPipelines)
    {
        return {};
    }
    RasterPipelineFeedback feedback;
    RHIPipelineRef pipeline = m_rasterPipelines->GetOrCreateShadowDepthPipeline(
        GetRasterPipelineInputs(), m_pipelineStateStore, feedback,
        biasState, inputMode, cullMode, reverseWinding, usage);
    ObserveRasterPipelineFeedback(feedback, MaterialPipelineVariant::Opaque);
    return pipeline;
}

RHIPipelineRef PipelineCache::GetOrCreateMaskedShadowDepthPipeline(
    const ShadowDepthBiasState& biasState,
    DefaultLitDirectVertexInputMode inputMode,
    MaterialCullMode cullMode,
    bool reverseWinding,
    ShadowDepthPipelineUsage usage)
{
    if (!m_rasterPipelines)
    {
        return {};
    }
    RasterPipelineFeedback feedback;
    RHIPipelineRef pipeline = m_rasterPipelines->GetOrCreateMaskedShadowDepthPipeline(
        GetRasterPipelineInputs(), m_pipelineStateStore, feedback,
        biasState, inputMode, cullMode, reverseWinding, usage);
    ObserveRasterPipelineFeedback(feedback, MaterialPipelineVariant::Masked);
    return pipeline;
}

RHIPipelineRef PipelineCache::GetOrCreateInstancedShadowDepthPipeline(
    const ShadowDepthBiasState& biasState,
    MaterialCullMode cullMode,
    bool reverseWinding,
    ShadowDepthPipelineUsage usage)
{
    if (!m_rasterPipelines)
    {
        return {};
    }
    RasterPipelineFeedback feedback;
    RHIPipelineRef pipeline = m_rasterPipelines->GetOrCreateInstancedShadowDepthPipeline(
        GetRasterPipelineInputs(), m_pipelineStateStore, feedback,
        biasState, cullMode, reverseWinding, usage);
    ObserveRasterPipelineFeedback(feedback, MaterialPipelineVariant::Opaque);
    return pipeline;
}

RHIPipelineRef PipelineCache::GetOrCreateSkyboxPipeline(RHIFormat outputFormat,
                                                        bool depthTest,
                                                        bool updatePrimaryStats)
{
    if (!m_rasterPipelines)
    {
        return {};
    }
    RasterPipelineFeedback feedback;
    RHIPipelineRef pipeline = m_rasterPipelines->GetOrCreateSkyboxPipeline(
        GetRasterPipelineInputs(), m_pipelineStateStore, feedback,
        outputFormat, depthTest);
    if (updatePrimaryStats && feedback.stateHash)
    {
        m_stats.skyboxPipelineHash = *feedback.stateHash;
    }
    ObserveRasterPipelineFeedback(feedback, MaterialPipelineVariant::Opaque);
    return pipeline;
}

RHIPipelineRef PipelineCache::GetOrCreateObjectVelocityPipeline(
    RHIFormat outputFormat,
    DefaultLitDirectVertexInputMode inputMode,
    MaterialCullMode cullMode,
    bool reverseWinding)
{
    if (!m_rasterPipelines)
    {
        return {};
    }
    RasterPipelineFeedback feedback;
    RHIPipelineRef pipeline = m_rasterPipelines->GetOrCreateObjectVelocityPipeline(
        GetRasterPipelineInputs(), m_pipelineStateStore, feedback,
        outputFormat, inputMode, cullMode, reverseWinding);
    ObserveRasterPipelineFeedback(feedback, MaterialPipelineVariant::Opaque);
    return pipeline;
}

RHIPipelineRef PipelineCache::GetOrCreateMaskedObjectVelocityPipeline(
    RHIFormat outputFormat,
    DefaultLitDirectVertexInputMode inputMode,
    MaterialCullMode cullMode,
    bool reverseWinding)
{
    if (!m_rasterPipelines)
    {
        return {};
    }
    RasterPipelineFeedback feedback;
    RHIPipelineRef pipeline = m_rasterPipelines->GetOrCreateMaskedObjectVelocityPipeline(
        GetRasterPipelineInputs(), m_pipelineStateStore, feedback,
        outputFormat, inputMode, cullMode, reverseWinding);
    ObserveRasterPipelineFeedback(feedback, MaterialPipelineVariant::Masked);
    return pipeline;
}

RHIPipelineRef PipelineCache::GetOrCreateUIPipeline(RHIFormat outputFormat)
{
    if (!m_rasterPipelines)
    {
        return {};
    }
    RasterPipelineFeedback feedback;
    RHIPipelineRef pipeline = m_rasterPipelines->GetOrCreateUIPipeline(
        GetRasterPipelineInputs(), m_pipelineStateStore, feedback,
        outputFormat);
    if (feedback.stateHash)
    {
        m_stats.uiPipelineHash = *feedback.stateHash;
    }
    ObserveRasterPipelineFeedback(feedback, MaterialPipelineVariant::Transparent);
    return pipeline;
}

uint64 PipelineCache::GetGraphicsShaderProgramHash(const RHIShader* shader) const
{
    if (shader == m_vertexShader.Get())
        return ComputeShaderHash(m_vsCompileResult.get());
    if (shader == m_rigidVertexShader.Get())
        return ComputeShaderHash(m_rigidVsCompileResult.get());
    if (shader == m_gpuDrivenVertexShader.Get())
        return ComputeShaderHash(m_gpuDrivenVsCompileResult.get());
    if (shader == m_instancedMaterialVertexShader.Get())
        return ComputeShaderHash(m_instancedMaterialVsCompileResult.get());
    if (shader == m_gpuSceneVertexShader.Get())
        return ComputeShaderHash(m_gpuSceneVsCompileResult.get());
    if (shader == m_gpuSceneInstancedMaterialVertexShader.Get())
        return ComputeShaderHash(
            m_gpuSceneInstancedMaterialVsCompileResult.get());
    if (shader == m_pixelShader.Get())
        return ComputeShaderHash(m_psCompileResult.get());
    if (shader == m_translucencyPixelShader.Get())
        return ComputeShaderHash(m_translucencyPsCompileResult.get());
    for (size_t i = 0; shader && i < m_transportPixelShaders.size(); ++i)
        if (shader == m_transportPixelShaders[i].Get())
            return ComputeShaderHash(m_transportPsCompileResults[i].get());
    if (shader == m_weightedBlendedOITAccumulationPixelShader.Get())
        return ComputeShaderHash(
            m_weightedBlendedOITAccumulationPsCompileResult.get());
    if (shader == m_weightedBlendedOITCompositeVertexShader.Get())
        return ComputeShaderHash(
            m_weightedBlendedOITCompositeVsCompileResult.get());
    if (shader == m_weightedBlendedOITCompositePixelShader.Get())
        return ComputeShaderHash(
            m_weightedBlendedOITCompositePsCompileResult.get());
    if (shader == m_depthOnlyVertexShader.Get())
        return ComputeShaderHash(m_depthOnlyVsCompileResult.get());
    if (shader == m_rigidDepthOnlyVertexShader.Get())
        return ComputeShaderHash(m_rigidDepthOnlyVsCompileResult.get());
    if (shader == m_maskedDepthOnlyVertexShader.Get())
        return ComputeShaderHash(m_maskedDepthOnlyVsCompileResult.get());
    if (shader == m_rigidMaskedDepthOnlyVertexShader.Get())
        return ComputeShaderHash(
            m_rigidMaskedDepthOnlyVsCompileResult.get());
    if (shader == m_maskedDepthOnlyPixelShader.Get())
        return ComputeShaderHash(m_maskedDepthOnlyPsCompileResult.get());
    if (shader == m_gpuDrivenDepthOnlyVertexShader.Get())
        return ComputeShaderHash(m_gpuDrivenDepthOnlyVsCompileResult.get());
    if (shader == m_gpuSceneDepthOnlyVertexShader.Get())
        return ComputeShaderHash(m_gpuSceneDepthOnlyVsCompileResult.get());
    if (shader == m_toneMappingVertexShader.Get())
        return ComputeShaderHash(m_toneMappingVsCompileResult.get());
    if (shader == m_ssrHiZBasePixelShader.Get())
        return ComputeShaderHash(m_ssrHiZBasePsCompileResult.get());
    if (shader == m_ssrHiZReducePixelShader.Get())
        return ComputeShaderHash(m_ssrHiZReducePsCompileResult.get());
    if (shader == m_ssrTracePixelShader.Get())
        return ComputeShaderHash(m_ssrTracePsCompileResult.get());
    if (shader == m_ssrResolvePixelShader.Get())
        return ComputeShaderHash(m_ssrResolvePsCompileResult.get());
    if (shader == m_cameraVelocityPixelShader.Get())
        return ComputeShaderHash(m_cameraVelocityPsCompileResult.get());
    for (size_t i = 0; i < m_transparentTemporalRasterShaders.size(); ++i)
        if (shader == m_transparentTemporalRasterShaders[i].Get())
            return ComputeShaderHash(m_transparentTemporalRasterMetadata[i].get());
    if (shader == m_objectVelocityVertexShader.Get())
        return ComputeShaderHash(m_objectVelocityVsCompileResult.get());
    if (shader == m_rigidObjectVelocityVertexShader.Get())
        return ComputeShaderHash(
            m_rigidObjectVelocityVsCompileResult.get());
    if (shader == m_objectVelocityPixelShader.Get())
        return ComputeShaderHash(m_objectVelocityPsCompileResult.get());
    if (shader == m_maskedObjectVelocityVertexShader.Get())
        return ComputeShaderHash(m_maskedObjectVelocityVsCompileResult.get());
    if (shader == m_rigidMaskedObjectVelocityVertexShader.Get())
        return ComputeShaderHash(
            m_rigidMaskedObjectVelocityVsCompileResult.get());
    if (shader == m_maskedObjectVelocityPixelShader.Get())
        return ComputeShaderHash(m_maskedObjectVelocityPsCompileResult.get());
    if (shader == m_colorGradingVertexShader.Get())
        return ComputeShaderHash(m_colorGradingVsCompileResult.get());
    if (shader == m_colorGradingPixelShader.Get())
        return ComputeShaderHash(m_colorGradingPsCompileResult.get());
    if (shader == m_chromaticAberrationVertexShader.Get())
        return ComputeShaderHash(m_chromaticAberrationVsCompileResult.get());
    if (shader == m_chromaticAberrationPixelShader.Get())
        return ComputeShaderHash(m_chromaticAberrationPsCompileResult.get());
    if (shader == m_filmGrainVertexShader.Get())
        return ComputeShaderHash(m_filmGrainVsCompileResult.get());
    if (shader == m_filmGrainPixelShader.Get())
        return ComputeShaderHash(m_filmGrainPsCompileResult.get());
    if (shader == m_fxaaVertexShader.Get())
        return ComputeShaderHash(m_fxaaVsCompileResult.get());
    if (shader == m_fxaaPixelShader.Get())
        return ComputeShaderHash(m_fxaaPsCompileResult.get());
    if (shader == m_taaVertexShader.Get())
        return ComputeShaderHash(m_taaVsCompileResult.get());
    if (shader == m_taaResolvePixelShader.Get())
        return ComputeShaderHash(m_taaResolvePsCompileResult.get());
    if (shader == m_vignetteVertexShader.Get())
        return ComputeShaderHash(m_vignetteVsCompileResult.get());
    if (shader == m_vignettePixelShader.Get())
        return ComputeShaderHash(m_vignettePsCompileResult.get());
    if (shader == m_uiVertexShader.Get())
        return ComputeShaderHash(m_uiVsCompileResult.get());
    if (shader == m_uiPixelShader.Get())
        return ComputeShaderHash(m_uiPsCompileResult.get());
    if (shader == m_skyboxVertexShader.Get())
        return ComputeShaderHash(m_skyboxVsCompileResult.get());
    if (shader == m_skyboxPixelShader.Get())
        return ComputeShaderHash(m_skyboxPsCompileResult.get());
    return ComputeShaderHash(nullptr);
}

RasterPipelineInputs PipelineCache::GetRasterPipelineInputs() const
{
    RasterPipelineInputs inputs;
    inputs.device = m_device;
    inputs.defaultRenderTargetFormat = m_renderTargetFormat;
    inputs.depthStencilFormat = m_config.depthStencilFormat;
    inputs.reverseZ = m_config.reverseZ;
    inputs.materialLayout = m_materialLayout.GetLayout().Get();
    inputs.gpuSceneLayout = m_gpuSceneRasterPipelineLayout.Get();
    inputs.gpuSceneObjectLayout = m_gpuSceneRasterObjectSetLayout.Get();
    inputs.getProgramHash = [this](const RHIShader* shader)
    {
        return GetGraphicsShaderProgramHash(shader);
    };
    inputs.vertex = m_vertexShader.Get();
    inputs.rigidVertex = m_rigidVertexShader.Get();
    inputs.pixel = m_pixelShader.Get();
    inputs.gpuDrivenVertex = m_gpuDrivenVertexShader.Get();
    inputs.instancedMaterialVertex = m_instancedMaterialVertexShader.Get();
    inputs.gpuSceneInstancedMaterialVertex = m_gpuSceneInstancedMaterialVertexShader.Get();
    inputs.gpuSceneVertex = m_gpuSceneVertexShader.Get();
    inputs.depthVertex = m_depthOnlyVertexShader.Get();
    inputs.rigidDepthVertex = m_rigidDepthOnlyVertexShader.Get();
    inputs.maskedDepthVertex = m_maskedDepthOnlyVertexShader.Get();
    inputs.rigidMaskedDepthVertex = m_rigidMaskedDepthOnlyVertexShader.Get();
    inputs.maskedDepthPixel = m_maskedDepthOnlyPixelShader.Get();
    inputs.gpuDrivenDepthVertex = m_gpuDrivenDepthOnlyVertexShader.Get();
    inputs.gpuSceneDepthVertex = m_gpuSceneDepthOnlyVertexShader.Get();
    inputs.forwardSurfaceDataPixel = m_forwardSurfaceDataPixelShader.Get();
    inputs.gBufferPixel = m_gBufferPixelShader.Get();
    inputs.skyboxLayout = m_skyboxPipelineLayout.Get();
    inputs.skyboxVertex = m_skyboxVertexShader.Get();
    inputs.skyboxPixel = m_skyboxPixelShader.Get();
    inputs.uiLayout = m_uiPipelineLayout.Get();
    inputs.uiVertex = m_uiVertexShader.Get();
    inputs.uiPixel = m_uiPixelShader.Get();
    inputs.rigidObjectVelocityVertex = m_rigidObjectVelocityVertexShader.Get();
    inputs.objectVelocityVertex = m_objectVelocityVertexShader.Get();
    inputs.objectVelocityPixel = m_objectVelocityPixelShader.Get();
    inputs.rigidMaskedObjectVelocityVertex = m_rigidMaskedObjectVelocityVertexShader.Get();
    inputs.maskedObjectVelocityVertex = m_maskedObjectVelocityVertexShader.Get();
    inputs.maskedObjectVelocityPixel = m_maskedObjectVelocityPixelShader.Get();
    inputs.weightedOITAccumulationPixel = m_weightedBlendedOITAccumulationPixelShader.Get();
    inputs.skyboxSetLayout = m_skyboxSetLayout.Get();
    inputs.uiSetLayout = m_uiTextureSetLayout.Get();
    inputs.weightedAccumulationFormat = GetWeightedBlendedOITAccumulationFormat();
    inputs.weightedRevealageFormat = GetWeightedBlendedOITRevealageFormat();
    return inputs;
}

RasterPipelineBinding PipelineCache::GetRasterPipelineBinding(const RHIPipeline* pipeline) const
{
    return m_rasterPipelines ? m_rasterPipelines->FindBinding(pipeline) : RasterPipelineBinding{};
}

void PipelineCache::ObserveRasterPipelineFeedback(
    const RasterPipelineFeedback& feedback, MaterialPipelineVariant variant)
{
    if (feedback.stateHash)
    {
        if (feedback.primaryVariantUpdated)
        {
            StoreVariantHash(variant, *feedback.stateHash);
        }
        m_stats.lastPipelineStateHash = *feedback.stateHash;
    }
    if (feedback.cacheHit)
    {
        ++m_stats.pipelineCacheHitCount;
    }
    if (feedback.cacheMiss)
    {
        ++m_stats.pipelineCacheMissCount;
    }
    if (feedback.created)
    {
        ++m_stats.pipelineCreateCount;
    }
    if (!feedback.error.empty())
    {
        SetLastError(feedback.error);
    }
}

RHIGraphicsPipelineDesc PipelineCache::BuildDefaultLitPipelineDesc(const char* debugName,
                                                                   const RHIDepthStencilState& depthStencilState,
                                                                   const RHIBlendState& blendState,
                                                                   RHIFormat renderTargetFormat,
                                                                   DefaultLitDirectVertexInputMode inputMode,
                                                                   MaterialCullMode cullMode,
                                                                   bool reverseWinding) const
{
    if (!m_rasterPipelines)
    {
        return {};
    }
    return m_rasterPipelines->BuildDefaultLitPipelineDesc(
        GetRasterPipelineInputs(), debugName, depthStencilState, blendState, renderTargetFormat, inputMode, cullMode, reverseWinding);
}

RHIGraphicsPipelineDesc PipelineCache::BuildGPUDrivenDefaultLitPipelineDesc(
    const char* debugName,
    const RHIDepthStencilState& depthStencilState,
    const RHIBlendState& blendState,
    RHIFormat renderTargetFormat,
    MaterialCullMode cullMode,
    bool reverseWinding) const
{
    if (!m_rasterPipelines)
    {
        return {};
    }
    return m_rasterPipelines->BuildGPUDrivenDefaultLitPipelineDesc(
        GetRasterPipelineInputs(), debugName, depthStencilState, blendState, renderTargetFormat, cullMode, reverseWinding);
}

RHIGraphicsPipelineDesc PipelineCache::BuildDepthOnlyPipelineDesc(
    MaterialCullMode cullMode,
    bool reverseWinding) const
{
    if (!m_rasterPipelines)
    {
        return {};
    }
    return m_rasterPipelines->BuildDepthOnlyPipelineDesc(
        GetRasterPipelineInputs(), cullMode, reverseWinding);
}

RHIGraphicsPipelineDesc PipelineCache::BuildInstancedMaterialDefaultLitPipelineDesc(
    const char* debugName,
    const RHIDepthStencilState& depthStencilState,
    const RHIBlendState& blendState,
    RHIFormat renderTargetFormat,
    MaterialCullMode cullMode,
    bool reverseWinding) const
{
    if (!m_rasterPipelines)
    {
        return {};
    }
    return m_rasterPipelines->BuildInstancedMaterialDefaultLitPipelineDesc(
        GetRasterPipelineInputs(), debugName, depthStencilState, blendState, renderTargetFormat, cullMode, reverseWinding);
}

RHIGraphicsPipelineDesc PipelineCache::BuildRigidDepthOnlyPipelineDesc(
    MaterialCullMode cullMode,
    bool reverseWinding) const
{
    if (!m_rasterPipelines)
    {
        return {};
    }
    return m_rasterPipelines->BuildRigidDepthOnlyPipelineDesc(
        GetRasterPipelineInputs(), cullMode, reverseWinding);
}

RHIGraphicsPipelineDesc PipelineCache::BuildGPUSceneDefaultLitPipelineDesc(
    const char* debugName,
    const RHIDepthStencilState& depthStencilState,
    const RHIBlendState& blendState,
    RHIFormat renderTargetFormat,
    bool instancedMaterial,
    MaterialCullMode cullMode,
    bool reverseWinding) const
{
    if (!m_rasterPipelines)
    {
        return {};
    }
    return m_rasterPipelines->BuildGPUSceneDefaultLitPipelineDesc(
        GetRasterPipelineInputs(), debugName, depthStencilState, blendState, renderTargetFormat, instancedMaterial, cullMode, reverseWinding);
}

RHIGraphicsPipelineDesc PipelineCache::BuildMaskedDepthOnlyPipelineDesc(
    DefaultLitDirectVertexInputMode inputMode,
    MaterialCullMode cullMode,
    bool reverseWinding) const
{
    if (!m_rasterPipelines)
    {
        return {};
    }
    return m_rasterPipelines->BuildMaskedDepthOnlyPipelineDesc(
        GetRasterPipelineInputs(), inputMode, cullMode, reverseWinding);
}

RHIGraphicsPipelineDesc PipelineCache::BuildGPUDrivenDepthOnlyPipelineDesc(
    MaterialCullMode cullMode,
    bool reverseWinding) const
{
    if (!m_rasterPipelines)
    {
        return {};
    }
    return m_rasterPipelines->BuildGPUDrivenDepthOnlyPipelineDesc(
        GetRasterPipelineInputs(), cullMode, reverseWinding);
}

RHIGraphicsPipelineDesc PipelineCache::BuildShadowDepthPipelineDesc(
    const ShadowDepthBiasState& biasState,
    DefaultLitDirectVertexInputMode inputMode,
    MaterialCullMode cullMode,
    bool reverseWinding,
    ShadowDepthPipelineUsage usage) const
{
    if (!m_rasterPipelines)
    {
        return {};
    }
    return m_rasterPipelines->BuildShadowDepthPipelineDesc(
        GetRasterPipelineInputs(), biasState, inputMode, cullMode, reverseWinding, usage);
}

RHIGraphicsPipelineDesc PipelineCache::BuildMaskedShadowDepthPipelineDesc(
    const ShadowDepthBiasState& biasState,
    DefaultLitDirectVertexInputMode inputMode,
    MaterialCullMode cullMode,
    bool reverseWinding,
    ShadowDepthPipelineUsage usage) const
{
    if (!m_rasterPipelines)
    {
        return {};
    }
    return m_rasterPipelines->BuildMaskedShadowDepthPipelineDesc(
        GetRasterPipelineInputs(), biasState, inputMode, cullMode, reverseWinding, usage);
}

RHIGraphicsPipelineDesc PipelineCache::BuildSkyboxPipelineDesc(RHIFormat outputFormat, bool depthTest) const
{
    if (!m_rasterPipelines)
    {
        return {};
    }
    return m_rasterPipelines->BuildSkyboxPipelineDesc(
        GetRasterPipelineInputs(), outputFormat, depthTest);
}

RHIGraphicsPipelineDesc PipelineCache::BuildObjectVelocityPipelineDesc(
    RHIFormat outputFormat,
    DefaultLitDirectVertexInputMode inputMode,
    MaterialCullMode cullMode,
    bool reverseWinding) const
{
    if (!m_rasterPipelines)
    {
        return {};
    }
    return m_rasterPipelines->BuildObjectVelocityPipelineDesc(
        GetRasterPipelineInputs(), outputFormat, inputMode, cullMode, reverseWinding);
}

RHIGraphicsPipelineDesc PipelineCache::BuildMaskedObjectVelocityPipelineDesc(
    RHIFormat outputFormat,
    DefaultLitDirectVertexInputMode inputMode,
    MaterialCullMode cullMode,
    bool reverseWinding) const
{
    if (!m_rasterPipelines)
    {
        return {};
    }
    return m_rasterPipelines->BuildMaskedObjectVelocityPipelineDesc(
        GetRasterPipelineInputs(), outputFormat, inputMode, cullMode, reverseWinding);
}

RHIGraphicsPipelineDesc PipelineCache::BuildInstancedShadowDepthPipelineDesc(
    const ShadowDepthBiasState& biasState,
    MaterialCullMode cullMode,
    bool reverseWinding,
    ShadowDepthPipelineUsage usage) const
{
    if (!m_rasterPipelines)
    {
        return {};
    }
    return m_rasterPipelines->BuildInstancedShadowDepthPipelineDesc(
        GetRasterPipelineInputs(), biasState, cullMode, reverseWinding, usage);
}

RHIGraphicsPipelineDesc PipelineCache::BuildGPUSceneDepthOnlyPipelineDesc(
    MaterialCullMode cullMode,
    bool reverseWinding) const
{
    if (!m_rasterPipelines)
    {
        return {};
    }
    return m_rasterPipelines->BuildGPUSceneDepthOnlyPipelineDesc(
        GetRasterPipelineInputs(), cullMode, reverseWinding);
}

RHIGraphicsPipelineDesc PipelineCache::BuildUIPipelineDesc(RHIFormat outputFormat) const
{
    if (!m_rasterPipelines)
    {
        return {};
    }
    return m_rasterPipelines->BuildUIPipelineDesc(
        GetRasterPipelineInputs(), outputFormat);
}

uint64 PipelineCache::StoreVariantHash(MaterialPipelineVariant variant, uint64 hash)
{
    switch (variant)
    {
        case MaterialPipelineVariant::Masked:
            m_stats.maskedPipelineHash = hash;
            break;
        case MaterialPipelineVariant::Transparent:
            m_stats.transparentPipelineHash = hash;
            break;
        case MaterialPipelineVariant::Opaque:
        default:
            m_stats.opaquePipelineHash = hash;
            break;
    }

    return hash;
}

uint64 PipelineCache::ComputeShaderHash(const ShaderProgramMetadata* result) const
{
    return ComputeShaderProgramHash(result);
}

uint64 PipelineCache::ComputePipelineStateHash(const RHIGraphicsPipelineDesc& desc,
                                               MaterialPipelineVariant variant) const
{
    return ComputePipelineStateHash(desc, variant, RVX_PIPELINE_PURPOSE_DEFAULT);
}

uint64 PipelineCache::ComputePipelineStateHash(const RHIGraphicsPipelineDesc& desc,
                                               MaterialPipelineVariant variant,
                                               uint32 purposeSalt) const
{
    std::array<GraphicsPipelineLayoutHashExtension, 4> extensions{};
    size_t extensionCount = 0;
    if (desc.pipelineLayout == m_skyboxPipelineLayout.Get() && m_skyboxSetLayout)
        extensions[extensionCount++].entries = m_skyboxSetLayout->GetEntries();
    if (desc.pipelineLayout == m_gpuSceneRasterPipelineLayout.Get() && m_gpuSceneRasterObjectSetLayout)
    {
        auto& extension = extensions[extensionCount++];
        extension.entries = m_gpuSceneRasterObjectSetLayout->GetEntries();
        extension.includeResourceDataVolatility = true;
    }
    if (desc.pipelineLayout == m_uiPipelineLayout.Get() && m_uiTextureSetLayout)
    {
        auto& extension = extensions[extensionCount++];
        extension.entries = m_uiTextureSetLayout->GetEntries();
        extension.includePushConstants = true;
        extension.pushConstantSize = 16;
        extension.pushConstantStages = static_cast<uint32>(RHIShaderStage::Vertex | RHIShaderStage::Pixel);
    }
    if (desc.pipelineLayout == GetWeightedBlendedOITCompositeLayout() && GetWeightedBlendedOITCompositeSetLayout())
        extensions[extensionCount++].entries = GetWeightedBlendedOITCompositeSetLayout()->GetEntries();
    const GraphicsPipelineShaderIdentity shaderIdentity{
        GetGraphicsShaderProgramHash(desc.vertexShader),
        GetGraphicsShaderProgramHash(desc.pixelShader)};
    return ComputeGraphicsPipelineStateHash(desc,
        m_device ? m_device->GetBackendType() : RHIBackendType::None,
        variant, purposeSalt, shaderIdentity,
        std::span<const GraphicsPipelineLayoutHashExtension>(extensions.data(), extensionCount));
}




bool PipelineCache::UpdateObjectConstants(const Mat4& worldMatrix, const Mat4& normalMatrix)
{
    return UpdateObjectConstants(
        worldMatrix, normalMatrix, Mat4Identity(), Mat4Identity(), false, true, {}, {});
}

bool PipelineCache::UpdateObjectConstants(
    const Mat4& worldMatrix,
    const Mat4& normalMatrix,
    const Mat4& previousWorldMatrix,
    const Mat4& previousViewProjectionMatrix,
    bool previousWorldViewProjectionValid)
{
    return UpdateObjectConstants(worldMatrix,
                                 normalMatrix,
                                 previousWorldMatrix,
                                 previousViewProjectionMatrix,
                                 previousWorldViewProjectionValid,
                                 true,
                                 {},
                                 {});
}

bool PipelineCache::UpdateObjectConstants(
    const Mat4& worldMatrix,
    const Mat4& normalMatrix,
    const Mat4& previousWorldMatrix,
    const Mat4& previousViewProjectionMatrix,
    bool previousWorldViewProjectionValid,
    bool receivesShadow)
{
    return UpdateObjectConstants(worldMatrix,
                                 normalMatrix,
                                 previousWorldMatrix,
                                 previousViewProjectionMatrix,
                                 previousWorldViewProjectionValid,
                                 receivesShadow,
                                 {},
                                 {});
}

bool PipelineCache::UpdateObjectConstants(const Mat4& worldMatrix,
                                          const Mat4& normalMatrix,
    const Mat4& previousWorldMatrix,
    const Mat4& previousViewProjectionMatrix,
    bool previousWorldViewProjectionValid,
    const SkinningPaletteBufferBinding& skinningPalettes,
    const SkinningPaletteSliceBinding& skinningSlice)
{
    return UpdateObjectConstants(worldMatrix,
                                 normalMatrix,
                                 previousWorldMatrix,
                                 previousViewProjectionMatrix,
                                 previousWorldViewProjectionValid,
                                 true,
                                 skinningPalettes,
                                 skinningSlice);
}

bool PipelineCache::UpdateObjectConstants(const Mat4& worldMatrix,
                                          const Mat4& normalMatrix,
                                          const Mat4& previousWorldMatrix,
    const Mat4& previousViewProjectionMatrix,
    bool previousWorldViewProjectionValid,
    bool receivesShadow,
    const SkinningPaletteBufferBinding& skinningPalettes,
    const SkinningPaletteSliceBinding& skinningSlice)
{
    return m_objectBindings && m_objectBindings->UpdateObjectConstants(
        worldMatrix, normalMatrix, previousWorldMatrix, previousViewProjectionMatrix,
        previousWorldViewProjectionValid, receivesShadow, skinningPalettes, skinningSlice);
}

void PipelineCache::ResetFrameResourceBindings()
{
    m_frameBindings->ResetFrameResourceBindings();
}

DirectionalShadowFrameBindingResult PipelineCache::UpdateDirectionalShadowFrameResources(
    const DirectionalShadowFrameResources& resources)
{
    return m_frameBindings->UpdateDirectionalShadowFrameResources(resources);
}

RayTracedShadowFrameBindingResult PipelineCache::UpdateRayTracedShadowFrameResources(
    const RayTracedShadowFrameResources& resources)
{
    return m_frameBindings->UpdateRayTracedShadowFrameResources(resources);
}

EnvironmentIBLFrameBindingResult PipelineCache::UpdateEnvironmentIBLFrameResources(
    const EnvironmentIBLFrameResources& resources)
{
    return m_frameBindings->UpdateEnvironmentIBLFrameResources(resources);
}

FrameLightBindingResult PipelineCache::UpdateFrameLightResources(const FrameLightResources& resources)
{
    return m_frameBindings->UpdateFrameLightResources(resources);
}

bool PipelineCache::UpdateFrameExposureStateBuffer(RHIBuffer* exposureStateBuffer)
{
    return m_frameBindings->UpdateFrameExposureStateBuffer(exposureStateBuffer);
}

void PipelineCache::UpdateViewConstants(const ViewData& view)
{
    m_frameBindings->UpdateViewConstants(view);
}

bool PipelineCache::CreateLightingBindingSnapshot(
    const ViewData& view,
    const LightingBindingSnapshotRequest& request,
    LightingBindingSnapshot& outSnapshot)
{
    return CreateLightingBindingSnapshot(view, request, outSnapshot, nullptr);
}

bool PipelineCache::CreateLightingBindingSnapshot(
    const ViewData& view,
    const LightingBindingSnapshotRequest& request,
    LightingBindingSnapshot& outSnapshot,
    const RenderGraphPassContext* recording)
{
    if (!m_initialized)
    {
        SetLastError(request.lightingPlanIdentity == 0
            ? "Lighting binding snapshot requires a non-zero lighting plan identity"
            : "Lighting binding snapshot requires an initialized frame descriptor layout");
        return false;
    }
    std::string error;
    if (!m_frameBindings->CreateLightingBindingSnapshot(view, request, outSnapshot, error, recording))
    {
        SetLastError(std::move(error));
        return false;
    }
    m_lastError.clear();
    return true;
}

bool PipelineCache::FreezeFrameLightResources(
    const FrameLightResources& source,
    FrozenFrameLightResources& outFrozenResources)
{
    return FreezeFrameLightResources(source, outFrozenResources, nullptr);
}

bool PipelineCache::FreezeFrameLightResources(
    const FrameLightResources& source,
    FrozenFrameLightResources& outFrozenResources,
    const ClusteredLighting* uploadedClusters)
{
    if (!m_initialized)
    {
        SetLastError("Freezing frame light resources requires an initialized pipeline cache");
        return false;
    }
    std::string error;
    if (!m_frameBindings->FreezeFrameLightResources(source, outFrozenResources, error, uploadedClusters))
    {
        SetLastError(std::move(error));
        return false;
    }
    m_lastError.clear();
    return true;
}

RHIDescriptorSetRef PipelineCache::GetFrameDescriptorSetSnapshot() const
{
    return m_frameBindings->GetFrameDescriptorSet();
}

RHITextureRef PipelineCache::GetFallbackEnvironmentIBLCubemapTexture() const
{
    return m_frameBindings->GetFallbackEnvironmentIBLCubemapTexture();
}

RHISamplerRef PipelineCache::GetEnvironmentIBLSamplerRef() const
{
    return m_frameBindings->GetEnvironmentIBLSampler();
}

RHITextureViewRef PipelineCache::GetNeutralVolumetricLightingView() const
{
    return m_frameBindings->GetFallbackFroxelVolumetricLightingView();
}

RHIBuffer* PipelineCache::GetFrameExposureStateBuffer() const noexcept
{
    return m_frameBindings->GetCurrentExposureStateBuffer().Get();
}

const DirectionalShadowFrameBindingResult& PipelineCache::GetLastDirectionalShadowFrameBindingResult() const
{
    return m_frameBindings->GetLastDirectionalShadowFrameBindingResult();
}

const RayTracedShadowFrameBindingResult& PipelineCache::GetLastRayTracedShadowFrameBindingResult() const
{
    return m_frameBindings->GetLastRayTracedShadowFrameBindingResult();
}

const EnvironmentIBLFrameBindingResult& PipelineCache::GetLastEnvironmentIBLFrameBindingResult() const
{
    return m_frameBindings->GetLastEnvironmentIBLFrameBindingResult();
}

const FrameLightBindingResult& PipelineCache::GetLastFrameLightBindingResult() const
{
    return m_frameBindings->GetLastFrameLightBindingResult();
}

RHIPipelineLayout* PipelineCache::GetPostProcessLayout() const
{
    return m_postProcessPipelines
        ? m_postProcessPipelines->GetLayout(PostProcessLayout::Fullscreen).layout.Get() : nullptr;
}

RHIDescriptorSetLayout* PipelineCache::GetPostProcessSetLayout() const
{
    return m_postProcessPipelines
        ? m_postProcessPipelines->GetLayout(PostProcessLayout::Fullscreen).setLayout.Get() : nullptr;
}

RHIPipelineLayout* PipelineCache::GetTAALayout() const
{
    return m_postProcessPipelines
        ? m_postProcessPipelines->GetLayout(PostProcessLayout::TAA).layout.Get() : nullptr;
}

RHIDescriptorSetLayout* PipelineCache::GetTAASetLayout() const
{
    return m_postProcessPipelines
        ? m_postProcessPipelines->GetLayout(PostProcessLayout::TAA).setLayout.Get() : nullptr;
}

RHIPipelineLayout* PipelineCache::GetSSRLayout() const
{
    return m_postProcessPipelines
        ? m_postProcessPipelines->GetLayout(PostProcessLayout::SSR).layout.Get() : nullptr;
}

RHIDescriptorSetLayout* PipelineCache::GetSSRSetLayout() const
{
    return m_postProcessPipelines
        ? m_postProcessPipelines->GetLayout(PostProcessLayout::SSR).setLayout.Get() : nullptr;
}

RHIPipelineLayout* PipelineCache::GetScreenSpaceOutlineLayout() const
{
    return m_postProcessPipelines
        ? m_postProcessPipelines->GetLayout(PostProcessLayout::Outline).layout.Get() : nullptr;
}

RHIDescriptorSetLayout* PipelineCache::GetScreenSpaceOutlineSetLayout() const
{
    return m_postProcessPipelines
        ? m_postProcessPipelines->GetLayout(PostProcessLayout::Outline).setLayout.Get() : nullptr;
}

RHIPipelineLayout* PipelineCache::GetScreenSpaceOutlineVerifierLayout() const
{
    return m_postProcessPipelines
        ? m_postProcessPipelines->GetLayout(PostProcessLayout::OutlineVerifier).layout.Get() : nullptr;
}

RHIDescriptorSetLayout* PipelineCache::GetScreenSpaceOutlineVerifierSetLayout() const
{
    return m_postProcessPipelines
        ? m_postProcessPipelines->GetLayout(PostProcessLayout::OutlineVerifier).setLayout.Get() : nullptr;
}

RHIPipelineLayout* PipelineCache::GetOpaqueSceneColorPyramidLayout() const
{
    return m_postProcessPipelines
        ? m_postProcessPipelines->GetLayout(PostProcessLayout::OpaqueSceneColorPyramid).layout.Get() : nullptr;
}

RHIDescriptorSetLayout* PipelineCache::GetOpaqueSceneColorPyramidSetLayout() const
{
    return m_postProcessPipelines
        ? m_postProcessPipelines->GetLayout(PostProcessLayout::OpaqueSceneColorPyramid).setLayout.Get() : nullptr;
}

RHIPipelineLayout* PipelineCache::GetWeightedBlendedOITCompositeLayout() const
{
    return m_postProcessPipelines
        ? m_postProcessPipelines->GetLayout(PostProcessLayout::WeightedOITComposite).layout.Get() : nullptr;
}

RHIDescriptorSetLayout* PipelineCache::GetWeightedBlendedOITCompositeSetLayout() const
{
    return m_postProcessPipelines
        ? m_postProcessPipelines->GetLayout(PostProcessLayout::WeightedOITComposite).setLayout.Get() : nullptr;
}

RHIPipeline* PipelineCache::GetColorGradingPipeline() const
{
    return m_postProcessPipelines
        ? m_postProcessPipelines->GetDefault(PostProcessEffect::ColorGrading).pipeline.Get()
        : nullptr;
}

RHIPipeline* PipelineCache::GetChromaticAberrationPipeline() const
{
    return m_postProcessPipelines
        ? m_postProcessPipelines->GetDefault(PostProcessEffect::ChromaticAberration).pipeline.Get()
        : nullptr;
}

RHIPipeline* PipelineCache::GetFXAAPipeline() const
{
    return m_postProcessPipelines
        ? m_postProcessPipelines->GetDefault(PostProcessEffect::FXAA).pipeline.Get()
        : nullptr;
}

RHIPipeline* PipelineCache::GetTAAResolvePipeline() const
{
    return m_postProcessPipelines
        ? m_postProcessPipelines->GetDefault(PostProcessEffect::TAA).pipeline.Get()
        : nullptr;
}

RHIPipeline* PipelineCache::GetFilmGrainPipeline() const
{
    return m_postProcessPipelines
        ? m_postProcessPipelines->GetDefault(PostProcessEffect::FilmGrain).pipeline.Get()
        : nullptr;
}

RHIPipeline* PipelineCache::GetVignettePipeline() const
{
    return m_postProcessPipelines
        ? m_postProcessPipelines->GetDefault(PostProcessEffect::Vignette).pipeline.Get()
        : nullptr;
}

RHIPipeline* PipelineCache::GetSSRHiZBasePipeline() const
{
    return m_postProcessPipelines
        ? m_postProcessPipelines->GetDefault(PostProcessEffect::SSRHiZBase).pipeline.Get()
        : nullptr;
}

RHIPipeline* PipelineCache::GetSSRHiZReducePipeline() const
{
    return m_postProcessPipelines
        ? m_postProcessPipelines->GetDefault(PostProcessEffect::SSRHiZReduce).pipeline.Get()
        : nullptr;
}

RHIPipeline* PipelineCache::GetSSRTracePipeline() const
{
    return m_postProcessPipelines
        ? m_postProcessPipelines->GetDefault(PostProcessEffect::SSRTrace).pipeline.Get()
        : nullptr;
}

RHIPipeline* PipelineCache::GetSSRResolvePipeline() const
{
    return m_postProcessPipelines
        ? m_postProcessPipelines->GetDefault(PostProcessEffect::SSRResolve).pipeline.Get()
        : nullptr;
}

RHIPipeline* PipelineCache::GetCameraVelocityPipeline() const
{
    return m_postProcessPipelines
        ? m_postProcessPipelines->GetDefault(PostProcessEffect::CameraVelocity).pipeline.Get()
        : nullptr;
}

bool PipelineCache::IsExposureComputePipelineReady() const noexcept
{
    return m_postProcessPipelines && m_postProcessPipelines->IsExposureComputePipelineReady();
}

RHIDescriptorSetLayout* PipelineCache::GetExposureComputeSetLayout() const
{
    return m_postProcessPipelines ? m_postProcessPipelines->GetExposureComputeSetLayout() : nullptr;
}

RHIDescriptorSetLayout* PipelineCache::GetTransparentTemporalCandidateResolveSetLayout() const
{
    return m_postProcessPipelines ? m_postProcessPipelines->GetTransparentTemporalCandidateResolveSetLayout() : nullptr;
}

RHIDescriptorSetLayout* PipelineCache::GetTransparentTemporalResolveSetLayout() const
{
    return m_postProcessPipelines ? m_postProcessPipelines->GetTransparentTemporalResolveSetLayout() : nullptr;
}
} // namespace RVX
