#include "Common/AmbientProjectionNative.h"
#include "Common/CameraVelocityNative.h"
#include "Common/DiffuseIrradianceNative.h"
#include "Common/GpuTestUtils.h"
#include "Common/IndirectRadianceFilterNative.h"
#include "Common/LayeredSpecularNative.h"
#include "Common/MaterialCopyProbe.h"
#include "Common/RenderGraphConstantRangeNative.h"
#include "Common/RenderGraphValidationAccess.h"
#include "Common/SSRSpatialResolveNative.h"
#include "Common/SceneGIAdaptiveNative.h"
#include "Common/SceneGIGatherNative.h"
#include "Common/SceneGIProbeNative.h"
#include "Common/SceneGIRadianceCacheNative.h"
#include "Common/SceneGIScreenRayNative.h"
#include "Common/SceneGIStorageNative.h"
#include "Common/SceneGISurfaceCacheNative.h"
#include "Common/SceneGITransportNative.h"
#include "Common/SceneMaterialTablesNative.h"
#include "Common/BufferRangeNative.h"
#include "Common/SolidVolumeNative.h"
#include "Common/SurfaceTransportNative.h"
#include "Core/Core.h"
#include "DX12CommandContext.h"
#include "DX12DescriptorHeap.h"
#include "DX12Device.h"
#include "DX12IndirectExecution.h"
#include "DX12Pipeline.h"
#include "DX12Resources.h"
#include "DX12SwapChain.h"
#include "EngineDevelopmentComposition/EngineDevelopmentComposition.h"
#include "GPUScene/GPUSceneDatabase.h"
#include "GPUScene/GPUSceneUploader.h"
#include "Render/Context/RenderContext.h"
#include "Render/GPUUploadService.h"
#include "Render/Graph/RenderGraph.h"
#include "Render/Material/MaterialGPUData.h"
#include "Render/PipelineCache.h"
#include "Render/PostProcess/Exposure.h"
#include "Render/RayTracing/RayTracingResourceBindings.h"
#include "Render/Submission/RasterInstanceStream.h"
#include "RenderContracts/RenderExposure.h"
#include "RenderContracts/ResourceUploadRequest.h"
#include "Resources/RenderRetirementQueue.h"
#include "Resources/RenderSubmissionResourceBatch.h"
#include "Resources/RenderSubmissionTracker.h"
#include "RHI/RHI.h"
#include "RHI_BackendFactory/RHIBackendFactory.h"
#include "ShaderCompiler/ShaderCompiler.h"

#include <gtest/gtest.h>
#include <spdlog/sinks/ostream_sink.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace RVX;

namespace
{
    namespace RTShadowBindings = RayTracingResourceBindings::Shadow;
    namespace RTReflectionBindings = RayTracingResourceBindings::Reflection;

    class IndirectValidationBuffer final : public RHIBuffer
    {
    public:
        explicit IndirectValidationBuffer(RHIBufferDesc desc)
            : m_desc(std::move(desc))
        {
        }

        uint64 GetSize() const override { return m_desc.size; }
        RHIBufferUsage GetUsage() const override { return m_desc.usage; }
        RHIMemoryType GetMemoryType() const override { return m_desc.memoryType; }
        uint32 GetStride() const override { return m_desc.stride; }
        void* Map() override { return nullptr; }
        void Unmap() override {}

    private:
        RHIBufferDesc m_desc;
    };

    std::filesystem::path FindRenderShaderDirectory()
    {
        std::filesystem::path current = std::filesystem::current_path();
        for (uint32 i = 0; i < 8; ++i)
        {
            const std::filesystem::path candidate =
                current / "Source" / "Runtime" / "Render" / "Shaders";
            if (std::filesystem::exists(candidate / "DefaultLit.hlsl"))
            {
                return candidate;
            }

            if (!current.has_parent_path() || current.parent_path() == current)
            {
                break;
            }
            current = current.parent_path();
        }

        return {};
    }

    const RHIBindingLayoutEntry* FindLayoutEntry(const RHIDescriptorSetLayout* layout, uint32 binding)
    {
        if (!layout)
            return nullptr;

        for (const RHIBindingLayoutEntry& entry : layout->GetEntries())
        {
            if (entry.binding == binding)
            {
                return &entry;
            }
        }

        return nullptr;
    }

    RHIShaderRef CompileInlineDXRShader(IRHIDevice& device,
                                        RHIShaderStage stage,
                                        const char* entryPoint,
                                        const char* source,
                                        const char* debugName)
    {
        std::unique_ptr<IShaderCompiler> compiler = CreateShaderCompiler();
        if (!compiler)
        {
            ADD_FAILURE() << "Shader compiler is unavailable";
            return {};
        }

        ShaderCompileOptions options;
        options.stage = stage;
        options.entryPoint = entryPoint;
        options.sourceCode = source;
        options.sourcePath = debugName;
        options.targetProfile = "lib_6_3";
        options.targetBackend = RHIBackendType::DX12;
        options.enableDebugInfo = true;

        ShaderCompileResult result = compiler->Compile(options);
        if (!result.success)
        {
            ADD_FAILURE() << "Failed to compile inline DXR shader: " << result.errorMessage;
            return {};
        }

        RHIShaderDesc shaderDesc;
        shaderDesc.stage = stage;
        shaderDesc.bytecode = result.bytecode.data();
        shaderDesc.bytecodeSize = static_cast<uint64>(result.bytecode.size());
        shaderDesc.entryPoint = entryPoint;
        shaderDesc.debugName = debugName;
        return device.CreateShader(shaderDesc);
    }

    uint64 AlignUp(uint64 value, uint64 alignment)
    {
        return (value + alignment - 1) & ~(alignment - 1);
    }

    /**
     * @brief Keep the baseline native suite fail-closed without pretending
     * optional DXR hardware exists on WARP or pre-DXR adapters.
     *
     * Dedicated RT jobs require the supported branch. The ordinary native
     * lane still validates that an unavailable pipeline reports zero limits
     * and never registers a skipped test in required JUnit evidence.
     */
    bool CanRunOptionalDXRQualification(const RHICapabilities& capabilities)
    {
        if (capabilities.supportsRaytracingPipeline)
        {
            EXPECT_GT(capabilities.maxRayRecursionDepth, 0u);
            return true;
        }

        EXPECT_FALSE(capabilities.supportsRaytracing);
        EXPECT_EQ(capabilities.maxRayRecursionDepth, 0u);
        EXPECT_EQ(capabilities.shaderGroupHandleSize, 0u);
        EXPECT_EQ(capabilities.shaderGroupHandleAlignment, 0u);
        EXPECT_EQ(capabilities.shaderTableBaseAlignment, 0u);
        return false;
    }

    struct RayTracingTestAlphaMetadata
    {
        uint32 flags = 0;
        uint32 baseColorUVSet = 0;
        float alphaCutoff = 0.5f;
        float baseColorAlpha = 1.0f;
        uint32 baseColorTextureIdLow = 0;
        uint32 baseColorTextureIdHigh = 0;
        uint32 baseColorTextureTableIndex = RVX_INVALID_INDEX;
        uint32 indexBufferTableIndex = RVX_INVALID_INDEX;
        uint32 uvBufferTableIndex = RVX_INVALID_INDEX;
        uint32 indexElementOffset = 0;
        uint32 baseVertex = 0;
        uint32 baseColorSamplerFlags = 0;
        uint32 normalBufferTableIndex = RVX_INVALID_INDEX;
        uint32 tangentBufferTableIndex = RVX_INVALID_INDEX;
        Vec2 baseColorUVOffset{0.0f, 0.0f};
        Vec2 baseColorUVScale{1.0f, 1.0f};
        float baseColorUVRotation = 0.0f;
        float reserved2 = 0.0f;
    };

    static_assert(sizeof(RayTracingTestAlphaMetadata) == 80,
                  "RayTracingTestAlphaMetadata must match RayTracedShadow.hlsl alpha metadata layout");

    struct RayTracingTestTextureSamplingMetadata
    {
        Vec2 uvOffset{0.0f, 0.0f};
        Vec2 uvScale{1.0f, 1.0f};
        float uvRotation = 0.0f;
        uint32 uvSet = 0;
        uint32 samplerFlags = 0;
        uint32 reserved = 0;
    };

    static_assert(sizeof(RayTracingTestTextureSamplingMetadata) == 32,
                  "RayTracingTestTextureSamplingMetadata must match RayTracedShadow.hlsl sampling layout");

    struct RayTracingTestMaterialMetadata
    {
        Vec4 baseColorFactor{1.0f, 1.0f, 1.0f, 1.0f};
        Vec4 emissiveFactor{0.0f, 0.0f, 0.0f, 1.0f};
        Vec4 materialFactors{1.0f, 1.0f, 0.5f, 1.0f};
        uint32 flags = 0;
        uint32 materialIdLow = 0;
        uint32 materialIdHigh = 0;
        uint32 workflow = 0;
        uint32 baseColorTextureTableIndex = RVX_INVALID_INDEX;
        uint32 metallicRoughnessTextureTableIndex = RVX_INVALID_INDEX;
        uint32 normalTextureTableIndex = RVX_INVALID_INDEX;
        uint32 emissiveTextureTableIndex = RVX_INVALID_INDEX;
        RayTracingTestTextureSamplingMetadata baseColorTextureSampling;
        RayTracingTestTextureSamplingMetadata metallicRoughnessTextureSampling;
        RayTracingTestTextureSamplingMetadata normalTextureSampling;
        RayTracingTestTextureSamplingMetadata emissiveTextureSampling;
        Vec4 specularColorAndFactor{1.0f, 1.0f, 1.0f, 1.0f};
        Vec4 clearcoatAndTransmission{0.0f, 0.0f, 1.0f, 0.0f};
        Vec4 volumeParameters{1.5f, 0.0f, 0.0f, 0.0f};
        Vec4 attenuationColor{1.0f, 1.0f, 1.0f, 0.0f};
        uint32 sourceTextureFlags = 0;
        uint32 sourceMaterialValid = 1;
        uint32 shadingModel = 0;
        MaterialNormalMapEncoding normalMapEncoding = MaterialNormalMapEncoding::RGBUnorm;
    };

    static_assert(sizeof(RayTracingTestMaterialMetadata) == 288,
                  "RayTracingTestMaterialMetadata must match RayTracedShadow.hlsl material metadata layout");

    struct alignas(16) NativeSurfaceExposureState
    {
        float32 exposureValues[4] = {1.0f, 1.0f, 1.0f, 0.0f};
        uint32 targetAndNonce[4] = {0u, 0u, 0u, 0u};
        uint32 stateMeta[4] = {
            0u,
            0u,
            static_cast<uint32>(RenderExposureMode::ManualEV100),
            1u};
    };

    static_assert(sizeof(NativeSurfaceExposureState) == RVX_EXPOSURE_STATE_STRIDE,
                  "Native exposure state must match Exposure.hlsli");

    RHIBufferRef CreateUploadBufferWithData(IRHIDevice& device,
                                            uint64 bufferSize,
                                            RHIBufferUsage usage,
                                            uint32 stride,
                                            const void* initialData,
                                            uint64 initialDataSize,
                                            const char* debugName)
    {
        if (bufferSize < initialDataSize)
        {
            ADD_FAILURE() << "Upload buffer is smaller than the initial payload: " << debugName;
            return {};
        }

        RHIBufferDesc bufferDesc;
        bufferDesc.size = bufferSize;
        bufferDesc.usage = usage;
        bufferDesc.memoryType = RHIMemoryType::Upload;
        bufferDesc.stride = stride;
        bufferDesc.debugName = debugName;
        RHIBufferRef buffer = device.CreateBuffer(bufferDesc);
        if (!buffer)
        {
            ADD_FAILURE() << "Failed to create upload buffer: " << debugName;
            return {};
        }

        void* mapped = buffer->Map();
        if (!mapped)
        {
            ADD_FAILURE() << "Failed to map upload buffer: " << debugName;
            return {};
        }

        std::memset(mapped, 0, static_cast<size_t>(bufferSize));
        if (initialData && initialDataSize > 0)
        {
            std::memcpy(mapped, initialData, static_cast<size_t>(initialDataSize));
        }
        buffer->Unmap();
        return buffer;
    }

    RHITextureViewRef CreateTestTextureView(IRHIDevice& device,
                                            RHITexture* texture,
                                            RHITextureViewType type,
                                            RHIFormat format,
                                            const char* debugName)
    {
        RHITextureViewDesc viewDesc;
        viewDesc.type = type;
        viewDesc.format = format;
        viewDesc.dimension = RHITextureDimension::Texture2D;
        viewDesc.debugName = debugName;
        RHITextureViewRef view = device.CreateTextureView(texture, viewDesc);
        if (!view)
        {
            ADD_FAILURE() << "Failed to create texture view: " << debugName;
        }
        return view;
    }

    RHIBufferRef CreateTextureUploadBuffer2D(IRHIDevice& device,
                                             const void* pixels,
                                             uint32 width,
                                             uint32 height,
                                             uint32 bytesPerPixel,
                                             uint32 rowPitch,
                                             const char* debugName)
    {
        const uint32 rowBytes = width * bytesPerPixel;
        if (rowPitch < rowBytes)
        {
            ADD_FAILURE() << "Texture upload row pitch is smaller than a source row: " << debugName;
            return {};
        }

        std::vector<uint8> uploadBytes(static_cast<size_t>(rowPitch) * height, 0u);
        const uint8* srcBytes = static_cast<const uint8*>(pixels);
        for (uint32 y = 0; y < height; ++y)
        {
            std::memcpy(uploadBytes.data() + static_cast<size_t>(y) * rowPitch,
                        srcBytes + static_cast<size_t>(y) * rowBytes,
                        rowBytes);
        }

        return CreateUploadBufferWithData(device,
                                          static_cast<uint64>(uploadBytes.size()),
                                          RHIBufferUsage::CopySrc,
                                          0,
                                          uploadBytes.data(),
                                          static_cast<uint64>(uploadBytes.size()),
                                          debugName);
    }

    RHIShaderRef CompileInlineDX12GraphicsShader(IRHIDevice& device,
                                                   RHIShaderStage stage,
                                                   const char* entryPoint,
                                                   const char* source,
                                                   const char* targetProfile,
                                                   const char* debugName)
    {
        std::unique_ptr<IShaderCompiler> compiler = CreateShaderCompiler();
        if (!compiler)
        {
            ADD_FAILURE() << "Shader compiler is unavailable for " << debugName;
            return {};
        }

        ShaderCompileOptions options;
        options.stage = stage;
        options.entryPoint = entryPoint;
        options.sourceCode = source;
        options.sourcePath = debugName;
        options.targetProfile = targetProfile;
        options.targetBackend = RHIBackendType::DX12;
        options.enableDebugInfo = true;

        ShaderCompileResult compiled = compiler->Compile(options);
        if (!compiled.success)
        {
            ADD_FAILURE() << "Failed to compile " << debugName << ": "
                          << compiled.errorMessage;
            return {};
        }

        RHIShaderDesc shaderDesc;
        shaderDesc.stage = stage;
        shaderDesc.bytecode = compiled.bytecode.data();
        shaderDesc.bytecodeSize = static_cast<uint64>(compiled.bytecode.size());
        shaderDesc.entryPoint = entryPoint;
        shaderDesc.debugName = debugName;
        return device.CreateShader(shaderDesc);
    }

    bool ClearDX12InfoQueue(DX12Device& device, const char* gateName)
    {
        ComPtr<ID3D12InfoQueue> infoQueue;
        if (FAILED(device.GetD3DDevice()->QueryInterface(IID_PPV_ARGS(&infoQueue))) ||
            !infoQueue)
        {
            ADD_FAILURE() << gateName << " requires the DX12 InfoQueue";
            return false;
        }
        infoQueue->ClearStoredMessages();
        return true;
    }

    bool VerifyDX12InfoQueueClean(DX12Device& device, const char* gateName)
    {
        ComPtr<ID3D12InfoQueue> infoQueue;
        if (FAILED(device.GetD3DDevice()->QueryInterface(IID_PPV_ARGS(&infoQueue))) ||
            !infoQueue)
        {
            ADD_FAILURE() << gateName << " requires the DX12 InfoQueue";
            return false;
        }

        uint64 errorCount = 0;
        uint64 corruptionCount = 0;
        const UINT64 messageCount = infoQueue->GetNumStoredMessages();
        for (UINT64 index = 0; index < messageCount; ++index)
        {
            SIZE_T messageSize = 0;
            if (FAILED(infoQueue->GetMessage(index, nullptr, &messageSize)) ||
                messageSize == 0)
            {
                continue;
            }
            std::vector<uint8> bytes(messageSize);
            auto* message = reinterpret_cast<D3D12_MESSAGE*>(bytes.data());
            if (FAILED(infoQueue->GetMessage(index, message, &messageSize)))
            {
                continue;
            }
            errorCount += message->Severity == D3D12_MESSAGE_SEVERITY_ERROR;
            corruptionCount += message->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION;
            if (message->Severity == D3D12_MESSAGE_SEVERITY_ERROR ||
                message->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION)
            {
                ADD_FAILURE() << gateName << " DX12 message id=" << message->ID
                              << ": " << message->pDescription;
            }
        }
        infoQueue->ClearStoredMessages();
        if (errorCount != 0 || corruptionCount != 0)
        {
            ADD_FAILURE() << gateName << " emitted DX12 InfoQueue errors=" << errorCount
                          << " corruption=" << corruptionCount;
            return false;
        }
        return true;
    }

    GPUSceneObjectData MakeGPUSceneLeaseObject(uint64 objectId, float32 marker)
    {
        GPUSceneObjectData object;
        object.objectId = objectId;
        object.bounds.minimum = {marker, 0.0F, 0.0F, 0.0F};
        object.bounds.maximum = {marker + 1.0F, 1.0F, 1.0F, 0.0F};
        object.draws.resize(1);
        object.draws[0].draw.indexCount = 3;
        object.draws[0].draw.instanceCount = 1;
        object.draws[0].geometry.indexCount = 3;
        return object;
    }

    struct GPUSceneLeaseReadPassData
    {
        std::array<RGBufferHandle, GPU_SCENE_RESIDENT_TABLE_COUNT> handles;
        RGBufferHandle completionBridge;
    };

    struct GPUSceneLeaseTerminalPassData
    {
        RGBufferHandle completionBridge;
    };

    bool SubmitGPUSceneUpload(GPUSceneUploader& uploader,
                              IRHIDevice& device,
                              RenderSubmissionTracker& tracker,
                              RenderRetirementQueue& retirement,
                              GPUCompletionToken& outToken)
    {
        outToken = {};
        RenderGraph graph;
        RenderGraphValidationAccess::SetDevice(graph, &device);
        RenderSubmissionResourceBatch batch;
        const auto releaseUnsubmitted = [&uploader, &batch, &retirement]()
        {
            uploader.ReleaseUnsubmittedFrame();
            batch.ReleaseUnsubmitted(retirement);
        };
        uploader.BuildRenderGraph(graph, &batch);

        RenderGraphCompileOptions compileOptions;
        compileOptions.queuePolicy = RGQueuePolicy::PreferMultiQueue;
        compileOptions.capabilities = device.GetCapabilities();
        compileOptions.hasCapabilitySnapshot = true;
        RenderGraphValidationAccess::Compile(graph, compileOptions);
        if (!graph.GetCompileStats().compileValid)
        {
            releaseUnsubmitted();
            return false;
        }

        RenderGraph::RecordedQueueSubmission recorded;
        if (!RenderGraphValidationAccess::RecordQueueSubmission(graph, recorded))
        {
            releaseUnsubmitted();
            return false;
        }
        uploader.CommitRealizedAccess(graph);

        const GPUCompletionPoint point = tracker.Submit(recorded.plan);
        if (point.value == 0 || !InsertGPUCompletionPoint(outToken, point))
        {
            releaseUnsubmitted();
            return false;
        }
        if (!uploader.NotifySubmission(outToken))
        {
            return false;
        }
        batch.SealAndTransfer(outToken, retirement);
        return uploader.GetDiagnostics().failureReason ==
            GPUSceneUploadFailureReason::None;
    }

    std::optional<GPUSceneResidentGraphLease> SubmitGPUSceneLeaseRead(
        GPUSceneUploader& uploader,
        IRHIDevice& device,
        RenderSubmissionTracker& tracker,
        RenderRetirementQueue& retirement,
        uint64 requiredVersion,
        GPUCompletionToken& outToken)
    {
        outToken = {};
        RenderGraph graph;
        RenderGraphValidationAccess::SetDevice(graph, &device);
        RenderSubmissionResourceBatch batch;
        std::optional<GPUSceneResidentGraphLease> lease =
            uploader.AcquireCurrentGraphLease(graph, &batch, requiredVersion);
        const auto releaseUnsubmitted = [&uploader, &batch, &retirement]()
        {
            uploader.ReleaseUnsubmittedFrame();
            batch.ReleaseUnsubmitted(retirement);
        };
        if (!lease)
        {
            releaseUnsubmitted();
            return std::nullopt;
        }

        RHIBufferDesc completionBridgeDesc;
        completionBridgeDesc.size = sizeof(uint32);
        completionBridgeDesc.usage = RHIBufferUsage::Structured |
                                    RHIBufferUsage::UnorderedAccess;
        completionBridgeDesc.memoryType = RHIMemoryType::Default;
        completionBridgeDesc.stride = sizeof(uint32);
        completionBridgeDesc.debugName = "GPUSceneLeaseCompletionBridge";
        RHIBufferRef completionBridge = device.CreateBuffer(completionBridgeDesc);
        if (!completionBridge ||
            !batch.Retain(completionBridge, completionBridge->GetSize()))
        {
            releaseUnsubmitted();
            return std::nullopt;
        }
        const RGBufferHandle completionBridgeHandle = graph.ImportBuffer(
            std::move(completionBridge),
            MakeRHIBufferAccessSnapshot(RHIResourceState::Common,
                                        RHIShaderStage::None,
                                        GPUQueueDomain::Compute,
                                        RHIContentValidity::Valid));
        if (!completionBridgeHandle.IsValid())
        {
            releaseUnsubmitted();
            return std::nullopt;
        }

        const auto addReader = [&graph, &lease, completionBridgeHandle](const char* name)
        {
            graph.AddPass<GPUSceneLeaseReadPassData>(
                name,
                RenderGraphPassType::Compute,
                [lease, completionBridgeHandle](RenderGraphBuilder& builder,
                                                GPUSceneLeaseReadPassData& data)
                {
                    for (uint32 tableIndex = 0;
                         tableIndex < GPU_SCENE_RESIDENT_TABLE_COUNT;
                         ++tableIndex)
                    {
                        data.handles[tableIndex] = builder.Read(
                            lease->handles[tableIndex],
                            MakeRHIAccessSnapshot(RHIResourceState::ShaderResource,
                                                  RHIShaderStage::Compute));
                    }
                    data.completionBridge = builder.Write(
                        completionBridgeHandle,
                        MakeRHIAccessSnapshot(RHIResourceState::UnorderedAccess,
                                              RHIShaderStage::Compute));
                },
                [](const GPUSceneLeaseReadPassData&, RHICommandContext&) {});
        };
        // One frozen lease is deliberately shared by two independent consumers,
        // mirroring the Depth/Opaque multi-reader contract.
        addReader("GPUSceneLeaseRead.Depth");
        addReader("GPUSceneLeaseRead.Opaque");
        // A production frame ends at a Graphics gateway that joins prior
        // queue work. Make that ownership boundary explicit so its exact
        // Graphics token covers both lease readers.
        graph.AddPass<GPUSceneLeaseTerminalPassData>(
            "GPUSceneLeaseRead.TerminalGraphicsGateway",
            RenderGraphPassType::Graphics,
            [completionBridgeHandle](RenderGraphBuilder& builder,
                                     GPUSceneLeaseTerminalPassData& data)
            {
                data.completionBridge = builder.ReadWrite(
                    completionBridgeHandle,
                    MakeRHIAccessSnapshot(RHIResourceState::UnorderedAccess,
                                          RHIShaderStage::AllGraphics));
            },
            [](const GPUSceneLeaseTerminalPassData&, RHICommandContext&) {});
        RenderGraphCompileOptions compileOptions;
        compileOptions.queuePolicy = RGQueuePolicy::PreferMultiQueue;
        compileOptions.capabilities = device.GetCapabilities();
        compileOptions.hasCapabilitySnapshot = true;
        RenderGraphValidationAccess::Compile(graph, compileOptions);
        if (!graph.GetCompileStats().compileValid)
        {
            releaseUnsubmitted();
            return std::nullopt;
        }

        RenderGraph::RecordedQueueSubmission recorded;
        if (!RenderGraphValidationAccess::RecordQueueSubmission(graph, recorded))
        {
            releaseUnsubmitted();
            return std::nullopt;
        }
        uploader.CommitRealizedAccess(graph);

        const GPUCompletionPoint point = tracker.Submit(recorded.plan);
        if (point.value == 0 || !InsertGPUCompletionPoint(outToken, point))
        {
            releaseUnsubmitted();
            return std::nullopt;
        }
        if (!uploader.NotifySubmission(outToken))
        {
            return std::nullopt;
        }
        batch.SealAndTransfer(outToken, retirement);
        if (uploader.GetDiagnostics().failureReason !=
            GPUSceneUploadFailureReason::None)
        {
            return std::nullopt;
        }
        return lease;
    }

    constexpr uint32 kNativeIndirectWidth = 96;
    constexpr uint32 kNativeIndirectHeight = 32;
    constexpr uint32 kNativeIndirectRowPitch = 512;

    struct NativeIndexedIndirectReadback
    {
        std::vector<uint8> pixels;
        bool completed = false;
    };

    NativeIndexedIndirectReadback ExecuteNativeIndexedIndirectScenario(
        uint32 drawCount,
        uint32 maxDrawCount,
        const char* debugName)
    {
        NativeIndexedIndirectReadback result;

        RHIDeviceDesc deviceDesc;
        deviceDesc.enableDebugLayer = true;
        auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, deviceDesc);
        if (!device || device->GetBackendType() != RHIBackendType::DX12)
        {
            ADD_FAILURE() << debugName << " failed to realize a DX12 device";
            return result;
        }

        auto* dx12Device = dynamic_cast<DX12Device*>(device.get());
        if (!dx12Device || !dx12Device->GetD3DDevice() ||
            !ClearDX12InfoQueue(*dx12Device, debugName))
        {
            return result;
        }

        constexpr const char* kVertexShaderSource = R"(
            struct Output { float4 position : SV_Position; };
            Output VSMain(uint drawIndex : DRAWID,
                          uint vertexId : SV_VertexID)
            {
                float2 vertexPosition = vertexId == 0
                    ? float2(-0.18, -0.42)
                    : (vertexId == 1
                        ? float2(0.18, -0.42)
                        : float2(0.00, 0.42));
                Output output;
                const float xOffset = -0.6666667 + 0.6666667 * drawIndex;
                output.position = float4(vertexPosition + float2(xOffset, 0.0),
                                         0.0,
                                         1.0);
                return output;
            }
        )";
        constexpr const char* kPixelShaderSource = R"(
            float4 PSMain() : SV_Target0 { return float4(1.0, 0.0, 0.0, 1.0); }
        )";

        RHIShaderRef vertexShader = CompileInlineDX12GraphicsShader(
            *device, RHIShaderStage::Vertex, "VSMain", kVertexShaderSource,
            "vs_6_0", "NativeIndexedIndirectVS");
        RHIShaderRef pixelShader = CompileInlineDX12GraphicsShader(
            *device, RHIShaderStage::Pixel, "PSMain", kPixelShaderSource,
            "ps_6_0", "NativeIndexedIndirectPS");
        if (!vertexShader || !pixelShader)
        {
            return result;
        }

        RHIPipelineLayoutDesc layoutDesc;
        layoutDesc.debugName = "NativeIndexedIndirectLayout";
        RHIPipelineLayoutRef pipelineLayout = device->CreatePipelineLayout(layoutDesc);
        RHIGraphicsPipelineDesc pipelineDesc;
        pipelineDesc.vertexShader = vertexShader.Get();
        pipelineDesc.pixelShader = pixelShader.Get();
        pipelineDesc.pipelineLayout = pipelineLayout.Get();
        pipelineDesc.inputLayout.AddElement("DRAWID", RHIFormat::R32_UINT, 0);
        pipelineDesc.inputLayout.elements.back().perInstance = true;
        pipelineDesc.inputLayout.elements.back().instanceDataStepRate = 1;
        pipelineDesc.rasterizerState = RHIRasterizerState::NoCull();
        pipelineDesc.depthStencilState = RHIDepthStencilState::Disabled();
        pipelineDesc.numRenderTargets = 1;
        pipelineDesc.renderTargetFormats[0] = RHIFormat::RGBA8_UNORM;
        pipelineDesc.depthStencilFormat = RHIFormat::Unknown;
        pipelineDesc.primitiveTopology = RHIPrimitiveTopology::TriangleList;
        pipelineDesc.debugName = "NativeIndexedIndirectPipeline";
        RHIPipelineRef pipeline = pipelineLayout
            ? device->CreateGraphicsPipeline(pipelineDesc)
            : RHIPipelineRef{};
        if (!pipeline)
        {
            ADD_FAILURE() << debugName << " failed to create the graphics pipeline";
            return result;
        }

        const std::array<uint32, 3> indices{0u, 1u, 2u};
        RHIBufferRef indexBuffer = CreateUploadBufferWithData(
            *device, sizeof(indices), RHIBufferUsage::Index, sizeof(uint32),
            indices.data(), sizeof(indices), "NativeIndexedIndirectIndices");
        const std::array<uint32, 3> drawIndices{0u, 1u, 2u};
        RHIBufferRef drawIndexBuffer = CreateUploadBufferWithData(
            *device, sizeof(drawIndices), RHIBufferUsage::Vertex, sizeof(uint32),
            drawIndices.data(), sizeof(drawIndices),
            "NativeIndexedIndirectDrawIndices");
        const std::array<IndirectDrawIndexedCommand, 3> commands
        {{
            {3u, 1u, 0u, 0, 0u},
            {3u, 1u, 0u, 0, 1u},
            {3u, 1u, 0u, 0, 2u},
        }};
        RHIBufferRef argumentUpload = CreateUploadBufferWithData(
            *device, sizeof(commands), RHIBufferUsage::CopySrc,
            sizeof(IndirectDrawIndexedCommand), commands.data(), sizeof(commands),
            "NativeIndexedIndirectArgumentUpload");
        RHIBufferDesc argumentDesc;
        argumentDesc.size = sizeof(commands);
        argumentDesc.usage = RHIBufferUsage::IndirectArgs | RHIBufferUsage::CopyDst;
        argumentDesc.memoryType = RHIMemoryType::Default;
        argumentDesc.stride = sizeof(IndirectDrawIndexedCommand);
        argumentDesc.debugName = "NativeIndexedIndirectArguments";
        RHIBufferRef argumentBuffer = device->CreateBuffer(argumentDesc);

        RHIBufferRef countUpload = CreateUploadBufferWithData(
            *device, sizeof(drawCount), RHIBufferUsage::CopySrc, sizeof(uint32),
            &drawCount, sizeof(drawCount), "NativeIndexedIndirectCountUpload");
        RHIBufferDesc countDesc;
        countDesc.size = sizeof(uint32);
        countDesc.usage = RHIBufferUsage::IndirectArgs | RHIBufferUsage::CopyDst;
        countDesc.memoryType = RHIMemoryType::Default;
        countDesc.stride = sizeof(uint32);
        countDesc.debugName = "NativeIndexedIndirectCount";
        RHIBufferRef countBuffer = device->CreateBuffer(countDesc);

        RHITextureDesc renderTargetDesc = RHITextureDesc::Texture2D(
            kNativeIndirectWidth, kNativeIndirectHeight, RHIFormat::RGBA8_UNORM,
            RHITextureUsage::RenderTarget | RHITextureUsage::CopySrc);
        renderTargetDesc.debugName = "NativeIndexedIndirectRenderTarget";
        RHITextureRef renderTarget = device->CreateTexture(renderTargetDesc);
        RHITextureViewRef renderTargetView = CreateTestTextureView(
            *device, renderTarget.Get(), RHITextureViewType::RenderTarget,
            RHIFormat::RGBA8_UNORM, "NativeIndexedIndirectRTV");

        RHIBufferDesc readbackDesc;
        readbackDesc.size = static_cast<uint64>(kNativeIndirectRowPitch) *
                            kNativeIndirectHeight;
        readbackDesc.usage = RHIBufferUsage::CopyDst;
        readbackDesc.memoryType = RHIMemoryType::Readback;
        readbackDesc.debugName = "NativeIndexedIndirectReadback";
        RHIBufferRef readbackBuffer = device->CreateBuffer(readbackDesc);
        if (!indexBuffer || !drawIndexBuffer || !argumentUpload ||
            !argumentBuffer || !countUpload || !countBuffer || !renderTarget ||
            !renderTargetView || !readbackBuffer)
        {
            ADD_FAILURE() << debugName << " failed to create native indirect resources";
            return result;
        }

        RHICommandContextRef context = device->CreateCommandContext(
            RHICommandQueueType::Graphics);
        RHIFenceRef fence = device->CreateFence(0);
        if (!context || !fence)
        {
            ADD_FAILURE() << debugName << " failed to create context or fence";
            return result;
        }

        context->Begin();
        context->BufferBarrier(argumentBuffer.Get(), RHIResourceState::Common,
                               RHIResourceState::CopyDest);
        context->BufferBarrier(countBuffer.Get(), RHIResourceState::Common,
                               RHIResourceState::CopyDest);
        context->CopyBuffer(argumentUpload.Get(), argumentBuffer.Get(), 0, 0,
                            sizeof(commands));
        context->CopyBuffer(countUpload.Get(), countBuffer.Get(), 0, 0,
                            sizeof(drawCount));
        context->BufferBarrier(argumentBuffer.Get(), RHIResourceState::CopyDest,
                               RHIResourceState::IndirectArgument);
        context->BufferBarrier(countBuffer.Get(), RHIResourceState::CopyDest,
                               RHIResourceState::IndirectArgument);
        context->TextureBarrier(renderTarget.Get(), RHIResourceState::Common,
                                RHIResourceState::RenderTarget);

        RHIRenderPassDesc renderPass;
        renderPass.AddColorAttachment(renderTargetView.Get(), RHILoadOp::Clear,
                                      RHIStoreOp::Store, {0.0f, 0.0f, 0.0f, 1.0f});
        context->BeginRenderPass(renderPass);
        context->SetViewport({0.0f, 0.0f,
                              static_cast<float>(kNativeIndirectWidth),
                              static_cast<float>(kNativeIndirectHeight),
                              0.0f, 1.0f});
        context->SetScissor({0, 0, kNativeIndirectWidth, kNativeIndirectHeight});
        context->SetPipeline(pipeline.Get());
        context->SetVertexBuffer(0, drawIndexBuffer.Get());
        context->SetIndexBuffer(indexBuffer.Get(), RHIFormat::R32_UINT);
        context->DrawIndexedIndirectCount(argumentBuffer.Get(), 0, countBuffer.Get(),
                                          0, maxDrawCount,
                                          sizeof(IndirectDrawIndexedCommand));
        context->EndRenderPass();
        context->TextureBarrier(renderTarget.Get(), RHIResourceState::RenderTarget,
                                RHIResourceState::CopySource);
        RHIBufferTextureCopyDesc readbackCopy;
        readbackCopy.bufferRowPitch = kNativeIndirectRowPitch;
        readbackCopy.textureRegion = {0, 0, kNativeIndirectWidth, kNativeIndirectHeight};
        context->CopyTextureToBuffer(renderTarget.Get(), readbackBuffer.Get(), readbackCopy);
        context->End();

        const uint64 submittedValue = device->SubmitCommandContext(context.Get(), fence.Get());
        if (submittedValue == 0)
        {
            ADD_FAILURE() << debugName << " failed to submit native indirect work";
            return result;
        }
        device->WaitForFence(fence.Get(), submittedValue);
        if (fence->GetCompletedValue() < submittedValue)
        {
            ADD_FAILURE() << debugName << " did not complete its native indirect fence";
            return result;
        }

        void* mappedReadback = readbackBuffer->Map();
        if (!mappedReadback)
        {
            ADD_FAILURE() << debugName << " failed to map the native indirect readback";
            return result;
        }
        result.pixels.resize(static_cast<size_t>(readbackDesc.size));
        std::memcpy(result.pixels.data(), mappedReadback, result.pixels.size());
        readbackBuffer->Unmap();

        device->WaitIdle();
        result.completed = VerifyDX12InfoQueueClean(*dx12Device, debugName);
        return result;
    }

    bool IsNativeIndirectRegionRed(const NativeIndexedIndirectReadback& result,
                                   uint32 x,
                                   uint32 y)
    {
        if (result.pixels.size() <
            static_cast<size_t>(kNativeIndirectRowPitch) * kNativeIndirectHeight ||
            x >= kNativeIndirectWidth || y >= kNativeIndirectHeight)
        {
            return false;
        }
        const uint8* pixel = result.pixels.data() +
            static_cast<size_t>(y) * kNativeIndirectRowPitch +
            static_cast<size_t>(x) * 4u;
        return pixel[0] > 200u && pixel[1] < 32u && pixel[2] < 32u;
    }

    struct NativeCullRasterReadback
    {
        std::array<uint8, 4> centerPixel{};
        bool completed = false;
    };

    /**
     * @brief Draw an object-space counter-clockwise triangle through an
     * explicitly selected front-face policy and read back its center pixel.
     *
     * The caller supplies the backend's canonical front-face state. The
     * reversed index order represents a negative-determinant world transform
     * without adding a shader-side special case to this native evidence path.
     */
    NativeCullRasterReadback ExecuteNativeCullRasterScenario(
        RHIFrontFace frontFace,
        RHICullMode cullMode,
        bool reverseIndices,
        const char* debugName)
    {
        NativeCullRasterReadback result;

        RHIDeviceDesc deviceDesc;
        deviceDesc.enableDebugLayer = true;
        auto device = RVX::Test::CreateNativeValidationDevice(
            RHIBackendType::DX12, deviceDesc);
        if (!device || device->GetBackendType() != RHIBackendType::DX12)
        {
            ADD_FAILURE() << debugName << " failed to realize a DX12 device";
            return result;
        }

        auto* dx12Device = dynamic_cast<DX12Device*>(device.get());
        if (!dx12Device || !dx12Device->GetD3DDevice() ||
            !ClearDX12InfoQueue(*dx12Device, debugName))
        {
            return result;
        }

        constexpr const char* kVertexShaderSource = R"(
            struct Output { float4 position : SV_Position; };
            Output VSMain(uint vertexId : SV_VertexID)
            {
                const float2 position = vertexId == 0
                    ? float2(-0.55, -0.55)
                    : (vertexId == 1
                        ? float2(0.55, -0.55)
                        : float2(0.00, 0.55));
                Output output;
                output.position = float4(position, 0.0, 1.0);
                return output;
            }
        )";
        constexpr const char* kPixelShaderSource = R"(
            float4 PSMain(bool isFrontFace : SV_IsFrontFace) : SV_Target0
            {
                return isFrontFace
                    ? float4(0.0, 1.0, 0.0, 1.0)
                    : float4(1.0, 0.0, 0.0, 1.0);
            }
        )";

        RHIShaderRef vertexShader = CompileInlineDX12GraphicsShader(
            *device, RHIShaderStage::Vertex, "VSMain", kVertexShaderSource,
            "vs_6_0", "NativeCullRasterVS");
        RHIShaderRef pixelShader = CompileInlineDX12GraphicsShader(
            *device, RHIShaderStage::Pixel, "PSMain", kPixelShaderSource,
            "ps_6_0", "NativeCullRasterPS");
        if (!vertexShader || !pixelShader)
        {
            return result;
        }

        RHIPipelineLayoutDesc layoutDesc;
        layoutDesc.debugName = "NativeCullRasterLayout";
        RHIPipelineLayoutRef pipelineLayout = device->CreatePipelineLayout(layoutDesc);
        if (!pipelineLayout)
        {
            ADD_FAILURE() << debugName << " failed to create a pipeline layout";
            return result;
        }

        RHIGraphicsPipelineDesc pipelineDesc;
        pipelineDesc.vertexShader = vertexShader.Get();
        pipelineDesc.pixelShader = pixelShader.Get();
        pipelineDesc.pipelineLayout = pipelineLayout.Get();
        pipelineDesc.rasterizerState = RHIRasterizerState::Default();
        pipelineDesc.rasterizerState.cullMode = cullMode;
        pipelineDesc.rasterizerState.frontFace = frontFace;
        pipelineDesc.depthStencilState = RHIDepthStencilState::Disabled();
        pipelineDesc.numRenderTargets = 1;
        pipelineDesc.renderTargetFormats[0] = RHIFormat::RGBA8_UNORM;
        pipelineDesc.depthStencilFormat = RHIFormat::Unknown;
        pipelineDesc.primitiveTopology = RHIPrimitiveTopology::TriangleList;
        pipelineDesc.debugName = "NativeCullRasterPipeline";
        RHIPipelineRef pipeline = device->CreateGraphicsPipeline(pipelineDesc);
        if (!pipeline)
        {
            ADD_FAILURE() << debugName << " failed to create a raster pipeline";
            return result;
        }

        const std::array<uint32, 3> indices = reverseIndices
            ? std::array<uint32, 3>{0u, 2u, 1u}
            : std::array<uint32, 3>{0u, 1u, 2u};
        RHIBufferRef indexBuffer = CreateUploadBufferWithData(
            *device, sizeof(indices), RHIBufferUsage::Index, sizeof(uint32),
            indices.data(), sizeof(indices), "NativeCullRasterIndices");

        constexpr uint32 kExtent = 32u;
        constexpr uint32 kRowPitch = 256u;
        RHITextureDesc renderTargetDesc = RHITextureDesc::Texture2D(
            kExtent,
            kExtent,
            RHIFormat::RGBA8_UNORM,
            RHITextureUsage::RenderTarget | RHITextureUsage::CopySrc);
        renderTargetDesc.debugName = "NativeCullRasterRenderTarget";
        RHITextureRef renderTarget = device->CreateTexture(renderTargetDesc);
        RHITextureViewRef renderTargetView = CreateTestTextureView(
            *device,
            renderTarget.Get(),
            RHITextureViewType::RenderTarget,
            RHIFormat::RGBA8_UNORM,
            "NativeCullRasterRTV");

        RHIBufferDesc readbackDesc;
        readbackDesc.size = static_cast<uint64>(kRowPitch) * kExtent;
        readbackDesc.usage = RHIBufferUsage::CopyDst;
        readbackDesc.memoryType = RHIMemoryType::Readback;
        readbackDesc.debugName = "NativeCullRasterReadback";
        RHIBufferRef readbackBuffer = device->CreateBuffer(readbackDesc);
        if (!indexBuffer || !renderTarget || !renderTargetView || !readbackBuffer)
        {
            ADD_FAILURE() << debugName << " failed to create raster resources";
            return result;
        }

        RHICommandContextRef context = device->CreateCommandContext(
            RHICommandQueueType::Graphics);
        RHIFenceRef fence = device->CreateFence(0);
        if (!context || !fence)
        {
            ADD_FAILURE() << debugName << " failed to create a context or fence";
            return result;
        }

        context->Begin();
        context->TextureBarrier(renderTarget.Get(), RHIResourceState::Common,
                                RHIResourceState::RenderTarget);
        RHIRenderPassDesc renderPass;
        renderPass.AddColorAttachment(renderTargetView.Get(), RHILoadOp::Clear,
                                      RHIStoreOp::Store, {0.0f, 0.0f, 0.0f, 1.0f});
        context->BeginRenderPass(renderPass);
        context->SetViewport({0.0f, 0.0f, static_cast<float>(kExtent),
                              static_cast<float>(kExtent), 0.0f, 1.0f});
        context->SetScissor({0, 0, kExtent, kExtent});
        context->SetPipeline(pipeline.Get());
        context->SetIndexBuffer(indexBuffer.Get(), RHIFormat::R32_UINT);
        context->DrawIndexed(3u, 1u, 0u, 0, 0u);
        context->EndRenderPass();
        context->TextureBarrier(renderTarget.Get(), RHIResourceState::RenderTarget,
                                RHIResourceState::CopySource);
        RHIBufferTextureCopyDesc readbackCopy;
        readbackCopy.bufferRowPitch = kRowPitch;
        readbackCopy.textureRegion = {0, 0, kExtent, kExtent};
        context->CopyTextureToBuffer(renderTarget.Get(), readbackBuffer.Get(), readbackCopy);
        context->End();

        const uint64 submittedValue = device->SubmitCommandContext(context.Get(), fence.Get());
        if (submittedValue == 0)
        {
            ADD_FAILURE() << debugName << " failed to submit raster work";
            return result;
        }
        device->WaitForFence(fence.Get(), submittedValue);
        if (fence->GetCompletedValue() < submittedValue)
        {
            ADD_FAILURE() << debugName << " did not complete its raster fence";
            return result;
        }

        const auto* mappedReadback = static_cast<const uint8*>(readbackBuffer->Map());
        if (!mappedReadback)
        {
            ADD_FAILURE() << debugName << " failed to map raster readback";
            return result;
        }
        const size_t pixelOffset = static_cast<size_t>(kExtent / 2u) * kRowPitch +
            static_cast<size_t>(kExtent / 2u) * 4u;
        std::memcpy(result.centerPixel.data(), mappedReadback + pixelOffset,
                    result.centerPixel.size());
        readbackBuffer->Unmap();

        device->WaitIdle();
        result.completed = VerifyDX12InfoQueueClean(*dx12Device, debugName);
        return result;
    }

    bool IsNativeCullRasterGreen(const NativeCullRasterReadback& readback)
    {
        return readback.centerPixel[0] < 32u && readback.centerPixel[1] > 200u &&
            readback.centerPixel[2] < 32u && readback.centerPixel[3] == 255u;
    }

    bool IsNativeCullRasterRed(const NativeCullRasterReadback& readback)
    {
        return readback.centerPixel[0] > 200u && readback.centerPixel[1] < 32u &&
            readback.centerPixel[2] < 32u && readback.centerPixel[3] == 255u;
    }

    /**
     * @brief Pixel coverage captured from a real native raster submission.
     *
     * Each pipeline executes the shared on-disk SurfaceMaterial.hlsli alpha
     * path with a production-shaped MaterialGPUConstants cbuffer.  The four
     * entry points represent the Main, Depth, Shadow, and Velocity consumers;
     * their marker differs only after RVXApplyAlphaMask has accepted a pixel.
     */
    struct NativeSurfaceAlphaMaskReadback
    {
        static constexpr uint32 Extent = 32u;
        std::array<uint8, Extent * Extent> coverage{};
        std::array<uint8, 4> centerPixel{};
        uint8 reactiveCenter = 0u;
        bool completed = false;
    };

    struct NativeNormalMapReadbackCase
    {
        std::array<uint8, 3> texel;
        RHIFormat format;
        bool clearcoat = false;
        float normalScale = 1.0f;
    };

    RHIShaderRef CompileDX12SurfaceMaterialValidationShader(
        IRHIDevice& device,
        RHIShaderStage stage,
        const char* entryPoint,
        const char* source,
        const std::filesystem::path& sourcePath,
        const char* debugName)
    {
        std::unique_ptr<IShaderCompiler> compiler = CreateShaderCompiler();
        if (!compiler)
        {
            ADD_FAILURE() << "Shader compiler is unavailable for " << debugName;
            return {};
        }

        const std::string sourcePathText = sourcePath.string();
        ShaderCompileOptions options;
        options.stage = stage;
        options.entryPoint = entryPoint;
        options.sourceCode = source;
        options.sourcePath = sourcePathText.c_str();
        options.targetProfile = stage == RHIShaderStage::Vertex ? "vs_6_0" : "ps_6_0";
        options.targetBackend = RHIBackendType::DX12;
        options.enableDebugInfo = true;

        ShaderCompileResult compiled = compiler->Compile(options);
        if (!compiled.success)
        {
            ADD_FAILURE() << "Failed to compile " << debugName << ": "
                          << compiled.errorMessage;
            return {};
        }

        RHIShaderDesc shaderDesc;
        shaderDesc.stage = stage;
        shaderDesc.bytecode = compiled.bytecode.data();
        shaderDesc.bytecodeSize = static_cast<uint64>(compiled.bytecode.size());
        shaderDesc.entryPoint = entryPoint;
        shaderDesc.debugName = debugName;
        return device.CreateShader(shaderDesc);
    }

    NativeSurfaceAlphaMaskReadback ExecuteNativeSurfaceAlphaMaskScenario(
        const char* sourceFile,
        const char* pixelEntry,
        bool useUV1,
        const char* debugName,
        bool normalMapProbe = false,
        Vec4 authoredTangent = {1.0f, 0.0f, 0.0f, 1.0f},
        bool thinTransmissionProbe = false,
        const NativeNormalMapReadbackCase* normalReadback = nullptr)
    {
        NativeSurfaceAlphaMaskReadback result;

        RHIDeviceDesc deviceDesc;
        deviceDesc.enableDebugLayer = true;
        auto device = RVX::Test::CreateNativeValidationDevice(
            RHIBackendType::DX12, deviceDesc);
        if (!device || device->GetBackendType() != RHIBackendType::DX12)
        {
            ADD_FAILURE() << debugName << " failed to realize a DX12 device";
            return result;
        }

        auto* dx12Device = dynamic_cast<DX12Device*>(device.get());
        if (!dx12Device || !dx12Device->GetD3DDevice() ||
            !ClearDX12InfoQueue(*dx12Device, debugName))
        {
            return result;
        }

        const std::filesystem::path shaderDirectory = FindRenderShaderDirectory();
        if (shaderDirectory.empty())
        {
            ADD_FAILURE() << debugName << " could not locate Render/Shaders";
            return result;
        }

        // These vertex shims exist only to provide the semantic contract each
        // production pixel entry consumes.  Alpha policy itself is never
        // reimplemented here: every scenario compiles the on-disk production
        // pixel entry below.
        constexpr const char* kMainVertexShaderSource = R"(
            struct VSInput
            {
                float2 Position : POSITION;
                float2 TexCoord : TEXCOORD0;
                float2 TexCoord1 : TEXCOORD1;
                float4 Tangent : TANGENT;
            };
            struct PSInput
            {
                float4 Position : SV_POSITION;
                float3 WorldPos : TEXCOORD0;
                float3 WorldNormal : TEXCOORD1;
                float2 TexCoord : TEXCOORD2;
                float4 WorldTangent : TEXCOORD3;
                nointerpolation float ReceivesShadowValue : TEXCOORD4;
                nointerpolation uint MaterialParameterSlot : TEXCOORD5;
                float2 TexCoord1 : TEXCOORD6;
            };
            PSInput VSMain(VSInput input)
            {
                PSInput output;
                output.Position = float4(input.Position, 0.0, 1.0);
                output.WorldPos = float3(0.0, 0.0, 1.0);
                output.WorldNormal = float3(0.0, 0.0, 1.0);
                output.TexCoord = input.TexCoord;
                output.TexCoord1 = input.TexCoord1;
                output.WorldTangent = input.Tangent;
                output.ReceivesShadowValue = 0.0;
                output.MaterialParameterSlot = 0xffffffffu;
                return output;
            }
        )";

        constexpr const char* kDepthVertexShaderSource = R"(
            struct VSInput
            {
                float2 Position : POSITION;
                float2 TexCoord : TEXCOORD0;
                float2 TexCoord1 : TEXCOORD1;
            };
            struct PSInput
            {
                float4 Position : SV_POSITION;
                float2 TexCoord : TEXCOORD0;
                float2 TexCoord1 : TEXCOORD1;
            };
            PSInput VSMain(VSInput input)
            {
                PSInput output;
                output.Position = float4(input.Position, 0.5, 1.0);
                output.TexCoord = input.TexCoord;
                output.TexCoord1 = input.TexCoord1;
                return output;
            }
        )";
        constexpr const char* kVelocityVertexShaderSource = R"(
            struct VSInput
            {
                float2 Position : POSITION;
                float2 TexCoord : TEXCOORD0;
                float2 TexCoord1 : TEXCOORD1;
            };
            struct PSInput
            {
                float4 Position : SV_POSITION;
                float4 CurrentClip : TEXCOORD0;
                float4 PreviousClip : TEXCOORD1;
                float HistoryValid : TEXCOORD2;
                float2 TexCoord : TEXCOORD3;
                float2 TexCoord1 : TEXCOORD4;
                nointerpolation float NdcYScale : TEXCOORD5;
            };
            PSInput VSMain(VSInput input)
            {
                PSInput output;
                output.Position = float4(input.Position, 0.5, 1.0);
                output.CurrentClip = output.Position;
                output.PreviousClip = output.Position;
                output.HistoryValid = 1.0;
                output.TexCoord = input.TexCoord;
                output.TexCoord1 = input.TexCoord1;
                output.NdcYScale = 1.0;
                return output;
            }
        )";

        const std::filesystem::path virtualSourcePath =
            shaderDirectory / "NativeSurfaceMaterialSilhouetteValidation.hlsl";
        const std::filesystem::path productionShaderPath = shaderDirectory / sourceFile;
        std::ifstream productionShaderFile(productionShaderPath, std::ios::binary);
        std::string productionPixelSource{
            std::istreambuf_iterator<char>(productionShaderFile),
            std::istreambuf_iterator<char>()};
        if (productionPixelSource.empty())
        {
            ADD_FAILURE() << debugName << " could not read " << productionShaderPath.string();
            return result;
        }
        if (RVX::Test::IsMaterialCopyProbe(pixelEntry))
        {
            RVX::Test::AppendMaterialCopyProbe(productionPixelSource, shaderDirectory);
        }
        if (normalReadback)
        {
            productionPixelSource += R"(
                float4 PSReadSurfaceNormal(PSInput input, bool front : SV_IsFrontFace) : SV_Target0
                {
                    const ResolvedForwardSurfaceData surface = ResolveForwardSurfaceData(input, front);
                    const float3 normal = (surface.material.TextureFlags & MATERIAL_TEXTURE_CLEARCOAT_NORMAL)
                        ? surface.clearcoatNormal : surface.normal;
                    return float4(normal * 0.5f + 0.5f, 1.0f);
                }
            )";
        }
        if (std::string_view(pixelEntry) == "PSReadShadowQualityMath")
        {
            productionPixelSource += R"(
                float4 PSReadShadowQualityMath(PSInput input) : SV_Target0
                {
                    const float4x4 cascade = float4x4(
                        1.0, 0.0, 0.0, 0.0,
                        0.0, 1.0, 0.0, 0.0,
                        0.0, 0.0, 0.01, 0.0,
                        0.0, 0.0, 0.0, 1.0);
                    const float2 scale = GetDirectionalPenumbraScale(cascade, 0.01);
                    const float nearPenumbra = GetDirectionalPenumbraRadius(
                        scale, 0.501, 0.5, 0.001).x;
                    const float farPenumbra = GetDirectionalPenumbraRadius(
                        scale, 0.51, 0.5, 0.001).x;
                    const float variance = EstimateNormalVariance(
                        float3(0.2, 0.0, 0.0), float3(0.0, 0.0, 0.0));
                    const float packed = PackDeferredShadowReceiver(1.0, variance);
                    const float roughness = FilterSpecularRoughness(
                        0.2, DecodeDeferredCoatVariance(packed));
                    return float4(nearPenumbra / 0.012, farPenumbra / 0.012,
                                  roughness, packed > 0.5 ? 1.0 : 0.0);
                }
            )";
        }
        const bool isDepthOnly = std::string_view(sourceFile) == "DepthOnly.hlsl";
        const bool isVelocity = std::string_view(sourceFile) == "ObjectVelocity.hlsl";
        const bool isThinTransmission = thinTransmissionProbe;
        if (normalMapProbe && (isDepthOnly || isVelocity))
        {
            ADD_FAILURE() << debugName << " normal-map probe requires DefaultLit::PSMain";
            return result;
        }
        const char* vertexSource = isDepthOnly
            ? kDepthVertexShaderSource
            : (isVelocity ? kVelocityVertexShaderSource : kMainVertexShaderSource);
        RHIShaderRef vertexShader = CompileDX12SurfaceMaterialValidationShader(
            *device, RHIShaderStage::Vertex, "VSMain", vertexSource,
            virtualSourcePath, "NativeSurfaceMaterialSilhouetteVS");
        RHIShaderRef pixelShader = CompileDX12SurfaceMaterialValidationShader(
            *device, RHIShaderStage::Pixel, pixelEntry, productionPixelSource.c_str(),
            productionShaderPath, debugName);
        if (!vertexShader || !pixelShader)
        {
            return result;
        }

        RHIDescriptorSetLayoutDesc frameLayoutDesc;
        frameLayoutDesc.debugName = "NativeSurfaceAlphaFrameSet";
        frameLayoutDesc.AddBinding(0, RHIBindingType::UniformBuffer, RHIShaderStage::AllGraphics);
        frameLayoutDesc.AddBinding(1, RHIBindingType::SampledTexture, RHIShaderStage::Pixel);
        frameLayoutDesc.AddBinding(2, RHIBindingType::Sampler, RHIShaderStage::Pixel);
        frameLayoutDesc.AddBinding(3, RHIBindingType::UniformBuffer, RHIShaderStage::Pixel);
        frameLayoutDesc.AddBinding(4, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Pixel);
        frameLayoutDesc.AddBinding(5, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Pixel);
        frameLayoutDesc.AddBinding(6, RHIBindingType::SampledTexture, RHIShaderStage::Pixel);
        frameLayoutDesc.AddBinding(7, RHIBindingType::UniformBuffer, RHIShaderStage::Pixel);
        frameLayoutDesc.AddBinding(8, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Pixel);
        frameLayoutDesc.AddBinding(9, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Pixel);
        frameLayoutDesc.AddBinding(10, RHIBindingType::SampledTexture, RHIShaderStage::Pixel);
        frameLayoutDesc.AddBinding(11, RHIBindingType::SampledTexture, RHIShaderStage::Pixel);
        frameLayoutDesc.AddBinding(12, RHIBindingType::SampledTexture, RHIShaderStage::Pixel);
        frameLayoutDesc.AddBinding(13, RHIBindingType::Sampler, RHIShaderStage::Pixel);
        frameLayoutDesc.AddBinding(PipelineCache::DefaultLitExposureStateBinding,
                                   RHIBindingType::ShaderResourceBuffer,
                                   RHIShaderStage::Pixel);
        frameLayoutDesc.AddBinding(
            PipelineCache::DefaultLitAmbientOcclusionBinding,
            RHIBindingType::SampledTexture,
            RHIShaderStage::Pixel);
        frameLayoutDesc.AddBinding(PipelineCache::DefaultLitTransmissionDepthPyramidBinding,
                                   RHIBindingType::SampledTexture, RHIShaderStage::Pixel);
        frameLayoutDesc.AddBinding(
            PipelineCache::DefaultLitOpaqueSceneColorPyramidBinding,
            RHIBindingType::SampledTexture,
            RHIShaderStage::Pixel);
        // DefaultLit always declares the local-shadow atlas in space0.  Keep
        // the native fixture ABI-complete even when its frozen light data has
        // zero local-shadow pages and the shader takes the fully-lit path.
        frameLayoutDesc.AddBinding(
            PipelineCache::DefaultLitLocalShadowAtlasBinding,
            RHIBindingType::SampledTexture,
            RHIShaderStage::Pixel);
        // Keep the native fixture aligned with DefaultLit's fixed frame-set
        // ABI. PSMain samples this Texture3D through the existing s13
        // linear-clamp sampler even when the scenario renders only opaque
        // material coverage.
        frameLayoutDesc.AddBinding(
            PipelineCache::DefaultLitFroxelVolumetricLightingBinding,
            RHIBindingType::SampledTexture,
            RHIShaderStage::Pixel);
        RHIDescriptorSetLayoutRef frameLayout = device->CreateDescriptorSetLayout(frameLayoutDesc);
        RHIDescriptorSetLayoutDesc emptyLayoutDesc;
        emptyLayoutDesc.debugName = "NativeSurfaceAlphaEmptySet";
        RHIDescriptorSetLayoutRef emptySet1 = device->CreateDescriptorSetLayout(emptyLayoutDesc);
        RHIDescriptorSetLayoutDesc materialLayoutDesc;
        materialLayoutDesc.debugName = "NativeSurfaceAlphaMaterialSet";
        materialLayoutDesc.AddBinding(0, RHIBindingType::UniformBuffer,
                                      RHIShaderStage::AllGraphics);
        for (uint32 binding = 1;
             binding <= RVX_MATERIAL_GPU_TEXTURE_SLOT_COUNT;
             ++binding)
        {
            materialLayoutDesc.AddBinding(binding, RHIBindingType::SampledTexture,
                                          RHIShaderStage::Pixel);
        }
        for (uint32 binding = 1 + RVX_MATERIAL_GPU_TEXTURE_SLOT_COUNT;
             binding <= RVX_MATERIAL_GPU_TEXTURE_SLOT_COUNT * 2;
             ++binding)
        {
            materialLayoutDesc.AddBinding(binding, RHIBindingType::Sampler,
                                          RHIShaderStage::Pixel);
        }
        materialLayoutDesc.AddBinding(1 + RVX_MATERIAL_GPU_TEXTURE_SLOT_COUNT * 2,
                                      RHIBindingType::ShaderResourceBuffer,
                                      RHIShaderStage::Pixel);
        RHIDescriptorSetLayoutRef materialLayout =
            device->CreateDescriptorSetLayout(materialLayoutDesc);
        if (!frameLayout || !emptySet1 || !materialLayout)
        {
            ADD_FAILURE() << debugName << " failed to create descriptor layouts";
            return result;
        }

        RHIPipelineLayoutDesc pipelineLayoutDesc;
        pipelineLayoutDesc.setLayouts = {frameLayout.Get(), emptySet1.Get(), materialLayout.Get()};
        pipelineLayoutDesc.debugName = "NativeSurfaceAlphaPipelineLayout";
        RHIPipelineLayoutRef pipelineLayout = device->CreatePipelineLayout(pipelineLayoutDesc);
        if (!pipelineLayout)
        {
            ADD_FAILURE() << debugName << " failed to create a pipeline layout";
            return result;
        }

        struct NativeSurfaceVertex
        {
            float32 position[2];
            float32 uv0[2];
            float32 uv1[2];
            float32 tangent[4];
        };
        const std::array<NativeSurfaceVertex, 3> vertices
        {{
            {{-1.0f, -1.0f}, {0.05f, 0.05f}, {0.10f, 0.90f},
             {authoredTangent.x, authoredTangent.y, authoredTangent.z, authoredTangent.w}},
            {{-1.0f,  3.0f}, {0.05f, 0.05f}, {0.20f, 1.40f},
             {authoredTangent.x, authoredTangent.y, authoredTangent.z, authoredTangent.w}},
            {{ 3.0f, -1.0f}, {0.05f, 0.05f}, {1.30f, 0.80f},
             {authoredTangent.x, authoredTangent.y, authoredTangent.z, authoredTangent.w}},
        }};
        RHIBufferRef vertexBuffer = CreateUploadBufferWithData(
            *device, sizeof(vertices), RHIBufferUsage::Vertex,
            sizeof(NativeSurfaceVertex), vertices.data(), sizeof(vertices),
            "NativeSurfaceAlphaVertices");

        MaterialGPUConstants material;
        material.baseColorFactor = {1.0f, 1.0f, 1.0f, 1.0f};
        material.textureFlags = normalMapProbe
            ? static_cast<uint32>(MaterialTextureFlags::HasNormal)
            : (isThinTransmission ? 0u
                                  : static_cast<uint32>(MaterialTextureFlags::HasBaseColor));
        material.alphaMode = static_cast<uint32>(isThinTransmission
            ? MaterialGPUAlphaMode::Blend
            : (normalMapProbe
            ? MaterialGPUAlphaMode::Opaque
            : MaterialGPUAlphaMode::Mask));
        material.alphaCutoff = 0.5f;
        material.workflow = static_cast<uint32>((normalMapProbe || isThinTransmission)
            ? MaterialGPUWorkflow::MetallicRoughness
            : MaterialGPUWorkflow::Unlit);
        // DefaultLit rejects a workflow/shading-model disagreement before
        // producing color. The alpha-silhouette fixture deliberately uses the
        // Unlit branch, while the normal-map probe exercises StandardLit.
        material.shadingModel = static_cast<uint32>(isThinTransmission
            ? MaterialGPUShadingModel::ThinTransmission
            : (normalMapProbe
            ? MaterialGPUShadingModel::StandardLit
            : MaterialGPUShadingModel::Unlit));
        material.blendMode = static_cast<uint32>(isThinTransmission
            ? MaterialGPUBlendMode::AlphaBlend
            : (normalMapProbe
            ? MaterialGPUBlendMode::Opaque
            : MaterialGPUBlendMode::Masked));
        material.metallicFactor = 0.0f;
        material.roughnessFactor = 1.0f;
        material.normalScale = 1.0f;
        if (isThinTransmission)
        {
            material.baseColorFactor = {0.8f, 0.8f, 0.8f, 1.0f};
            material.thinTransmissionParams = {1.0f, 1.5f, 1.0f, 1.0f};
            material.attenuationColor = {0.5f, 0.5f, 0.5f, 0.0f};
        }
        material.uvTransforms[0].scaleOffset = {1.37f, 0.71f, 0.18f, -0.22f};
        material.uvTransforms[0].rotationUVSet = {0.6f, 0.8f, useUV1 ? 1.0f : 0.0f, 0.0f};
        if (normalReadback)
        {
            const auto slot = normalReadback->clearcoat
                ? MaterialUploadTextureSlot::ClearcoatNormal : MaterialUploadTextureSlot::Normal;
            material.textureFlags = static_cast<uint32>(normalReadback->clearcoat
                ? MaterialTextureFlags::HasClearcoatNormal : MaterialTextureFlags::HasNormal);
            if (normalReadback->clearcoat)
            {
                material.clearcoatParams.z = normalReadback->normalScale;
            }
            else
            {
                material.normalScale = normalReadback->normalScale;
            }
            material.uvTransforms[static_cast<size_t>(slot)].rotationUVSet.w =
                static_cast<float>(GetMaterialNormalMapEncoding(normalReadback->format));
        }
        if (RVX::Test::IsMaterialCopyProbe(pixelEntry))
        {
            RVX::Test::FillMaterialCopySentinels(material);
        }
        constexpr uint32 kConstantBufferAlignment = 256u;
        constexpr uint32 kMaterialConstantBufferSize =
            (static_cast<uint32>(sizeof(MaterialGPUConstants)) +
             kConstantBufferAlignment - 1u) /
            kConstantBufferAlignment * kConstantBufferAlignment;
        RHIBufferRef materialBuffer = CreateUploadBufferWithData(
            *device, kMaterialConstantBufferSize, RHIBufferUsage::Constant,
            0, &material, sizeof(material), "NativeSurfaceAlphaMaterialConstants");

        std::array<uint8, 16> alphaTexels = normalMapProbe
            ? std::array<uint8, 16>{{
                  // Tangent-space (+X, 0, +Z), deliberately non-flat.
                  255u, 128u, 160u, 255u,
                  255u, 128u, 160u, 255u,
                  255u, 128u, 160u, 255u,
                  255u, 128u, 160u, 255u,
              }}
            : std::array<uint8, 16>{{
                  255u, 255u, 255u,   0u,
                  255u, 255u, 255u, 255u,
                  255u, 255u, 255u, 255u,
                  255u, 255u, 255u,   0u,
              }};
        const bool bc5 = normalReadback && normalReadback->format == RHIFormat::BC5_UNORM;
        if (normalReadback)
        {
            const auto& texel = normalReadback->texel;
            if (bc5)
            {
                // One BC5 block holds two BC4 blocks. Selector zero
                // replicates the first endpoint across each channel.
                alphaTexels.fill(0u);
                alphaTexels[0] = texel[0];
                alphaTexels[8] = texel[1];
            }
            else
            {
                for (size_t i = 0; i < alphaTexels.size(); i += 4)
                {
                    alphaTexels[i] = texel[0];
                    alphaTexels[i + 1] = texel[1];
                    alphaTexels[i + 2] = texel[2];
                    alphaTexels[i + 3] = 255u;
                }
            }
        }
        const uint32 textureExtent = bc5 ? 4u : 2u;
        const RHIFormat textureFormat = bc5 ? RHIFormat::BC5_UNORM : RHIFormat::RGBA8_UNORM;
        constexpr uint32 kRowPitch = 256u;
        RHIBufferRef textureUpload = CreateTextureUploadBuffer2D(
            *device, alphaTexels.data(), bc5 ? 1u : 2u, bc5 ? 1u : 2u,
            bc5 ? 16u : 4u, kRowPitch,
            "NativeSurfaceAlphaTextureUpload");
        RHITextureDesc sourceTextureDesc = RHITextureDesc::Texture2D(
            textureExtent, textureExtent, textureFormat,
            RHITextureUsage::ShaderResource | RHITextureUsage::CopyDst);
        sourceTextureDesc.debugName = "NativeSurfaceAlphaTexture";
        RHITextureRef sourceTexture = device->CreateTexture(sourceTextureDesc);
        RHITextureViewRef sourceTextureView = CreateTestTextureView(
            *device, sourceTexture.Get(), RHITextureViewType::ShaderResource,
            textureFormat, "NativeSurfaceAlphaTextureSRV");
        RHITextureDesc environmentCubeDesc = RHITextureDesc::Texture2D(
            1u, 1u, RHIFormat::RGBA8_UNORM, RHITextureUsage::ShaderResource);
        environmentCubeDesc.dimension = RHITextureDimension::TextureCube;
        environmentCubeDesc.arraySize = 1u;
        environmentCubeDesc.debugName = "NativeSurfaceAlphaEnvironmentCube";
        RHITextureRef environmentCube = device->CreateTexture(environmentCubeDesc);
        RHITextureViewDesc environmentCubeViewDesc;
        environmentCubeViewDesc.type = RHITextureViewType::ShaderResource;
        environmentCubeViewDesc.format = RHIFormat::RGBA8_UNORM;
        environmentCubeViewDesc.dimension = RHITextureDimension::TextureCube;
        environmentCubeViewDesc.debugName = "NativeSurfaceAlphaEnvironmentCubeSRV";
        RHITextureViewRef environmentCubeView = device->CreateTextureView(
            environmentCube.Get(), environmentCubeViewDesc);
        // Use a true D32 Texture2DArray SRV for DefaultLit t17 rather than
        // binding an unrelated 2D fallback.  The zeroed frame constants set
        // LocalShadowPageCount to zero, so this resource must be valid for
        // binding but is intentionally not sampled by these surface tests.
        RHITextureDesc localShadowAtlasDesc = RHITextureDesc::DepthStencil(
            1u, 1u, RHIFormat::D32_FLOAT);
        localShadowAtlasDesc.arraySize = 1u;
        localShadowAtlasDesc.debugName = "NativeSurfaceAlphaLocalShadowAtlas";
        RHITextureRef localShadowAtlas = device->CreateTexture(localShadowAtlasDesc);
        RHITextureViewDesc localShadowAtlasViewDesc;
        localShadowAtlasViewDesc.type = RHITextureViewType::ShaderResource;
        localShadowAtlasViewDesc.format = RHIFormat::D32_FLOAT;
        localShadowAtlasViewDesc.dimension = RHITextureDimension::Texture2D;
        localShadowAtlasViewDesc.subresourceRange = RHISubresourceRange::All();
        localShadowAtlasViewDesc.subresourceRange.aspect = RHITextureAspect::Depth;
        localShadowAtlasViewDesc.debugName = "NativeSurfaceAlphaLocalShadowAtlasSRV";
        RHITextureViewRef localShadowAtlasView = device->CreateTextureView(
            localShadowAtlas.Get(), localShadowAtlasViewDesc);
        // Match PipelineCache's identity fallback: a real 1x1x1 RGBA16F
        // Texture3D whose scattering is zero and transmittance is one. A 2D
        // placeholder would satisfy neither DefaultLit's reflection nor its
        // sampled surface-extinction contract.
        RHITextureDesc froxelVolumeDesc = RHITextureDesc::Texture2D(
            1u, 1u, RHIFormat::RGBA16_FLOAT,
            RHITextureUsage::ShaderResource | RHITextureUsage::CopyDst);
        froxelVolumeDesc.dimension = RHITextureDimension::Texture3D;
        froxelVolumeDesc.depth = 1u;
        froxelVolumeDesc.arraySize = 1u;
        froxelVolumeDesc.mipLevels = 1u;
        froxelVolumeDesc.debugName = "NativeSurfaceAlphaFroxelVolume";
        RHITextureRef froxelVolume = device->CreateTexture(froxelVolumeDesc);
        RHITextureViewDesc froxelVolumeViewDesc;
        froxelVolumeViewDesc.type = RHITextureViewType::ShaderResource;
        froxelVolumeViewDesc.format = RHIFormat::RGBA16_FLOAT;
        froxelVolumeViewDesc.dimension = RHITextureDimension::Texture3D;
        froxelVolumeViewDesc.subresourceRange = RHISubresourceRange::All();
        froxelVolumeViewDesc.debugName = "NativeSurfaceAlphaFroxelVolumeSRV";
        RHITextureViewRef froxelVolumeView = device->CreateTextureView(
            froxelVolume.Get(), froxelVolumeViewDesc);
        const std::array<uint16, 4> neutralFroxelTexel = {
            0u, 0u, 0u, 0x3c00u}; // (0, 0, 0, 1) in RGBA16F.
        RHIBufferRef froxelVolumeUpload = CreateTextureUploadBuffer2D(
            *device, neutralFroxelTexel.data(), 1u, 1u,
            static_cast<uint32>(sizeof(neutralFroxelTexel)), kRowPitch,
            "NativeSurfaceAlphaFroxelVolumeUpload");
        RHISamplerDesc samplerDesc = RHISamplerDesc::PointClamp();
        samplerDesc.debugName = "NativeSurfaceAlphaPointClamp";
        RHISamplerRef sampler = device->CreateSampler(samplerDesc);
        RHISamplerDesc froxelSamplerDesc = RHISamplerDesc::LinearClamp();
        froxelSamplerDesc.debugName = "NativeSurfaceAlphaFroxelLinearClamp";
        RHISamplerRef froxelSampler = device->CreateSampler(froxelSamplerDesc);

        std::array<uint8, 512> zeroedFrameConstants{};
        if (isThinTransmission)
        {
            // The production projection guard requires a valid camera. The
            // surface at z=1 exits at z=0 and sees canonical background depth 1.
            const Mat4 viewProjection(1.0f);
            const Vec4 cameraPositionAndTime = {0.0f, 0.0f, 4.0f, 0.0f};
            std::memcpy(zeroedFrameConstants.data(),
                        &viewProjection, sizeof(viewProjection));
            std::memcpy(zeroedFrameConstants.data() + 64u,
                        &cameraPositionAndTime, sizeof(cameraPositionAndTime));
        }
        if (normalMapProbe)
        {
            const Vec4 cameraPositionAndTime = {0.0f, 0.0f, 4.0f, 0.0f};
            const Vec4 lightDirectionAndIntensity = {-1.0f, 0.0f, -0.20f, 6.0f};
            const Vec4 directionalLightColor = {1.0f, 1.0f, 1.0f, 0.0f};
            // Match DefaultLit::ViewConstants: VP at 0, camera at 64,
            // direction/intensity at 80, and light color at 96 bytes.
            std::memcpy(zeroedFrameConstants.data() + 64u,
                        &cameraPositionAndTime, sizeof(cameraPositionAndTime));
            std::memcpy(zeroedFrameConstants.data() + 80u,
                        &lightDirectionAndIntensity, sizeof(lightDirectionAndIntensity));
            std::memcpy(zeroedFrameConstants.data() + 96u,
                        &directionalLightColor, sizeof(directionalLightColor));
        }
        RHIBufferRef frameConstantsBuffer = CreateUploadBufferWithData(
            *device, zeroedFrameConstants.size(), RHIBufferUsage::Constant,
            0, zeroedFrameConstants.data(), zeroedFrameConstants.size(),
            "NativeSurfaceAlphaFrameConstants");
        const std::array<uint8, 256> zeroedStructuredElements{};
        RHIBufferRef dummyStructuredBuffer = CreateUploadBufferWithData(
            *device, zeroedStructuredElements.size(),
            RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource,
            16u, zeroedStructuredElements.data(), zeroedStructuredElements.size(),
            "NativeSurfaceAlphaDummyStructuredBuffer");
        const NativeSurfaceExposureState exposureState{};
        RHIBufferRef exposureStateBuffer = CreateUploadBufferWithData(
            *device, sizeof(exposureState),
            RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource,
            sizeof(exposureState), &exposureState, sizeof(exposureState),
            "NativeSurfaceAlphaExposureState");

        RHIDescriptorSetDesc frameSetDesc;
        frameSetDesc.layout = frameLayout.Get();
        frameSetDesc.debugName = "NativeSurfaceAlphaFrameDescriptorSet";
        frameSetDesc.BindBuffer(0, frameConstantsBuffer.Get());
        frameSetDesc.BindTexture(1, sourceTextureView.Get());
        frameSetDesc.BindSampler(2, sampler.Get());
        frameSetDesc.BindBuffer(3, frameConstantsBuffer.Get());
        frameSetDesc.BindBuffer(4, dummyStructuredBuffer.Get());
        frameSetDesc.BindBuffer(5, dummyStructuredBuffer.Get());
        frameSetDesc.BindTexture(6, sourceTextureView.Get());
        frameSetDesc.BindBuffer(7, frameConstantsBuffer.Get());
        frameSetDesc.BindBuffer(8, dummyStructuredBuffer.Get());
        frameSetDesc.BindBuffer(9, dummyStructuredBuffer.Get());
        frameSetDesc.BindTexture(10, environmentCubeView.Get());
        frameSetDesc.BindTexture(11, environmentCubeView.Get());
        frameSetDesc.BindTexture(12, sourceTextureView.Get());
        frameSetDesc.BindSampler(13, froxelSampler.Get());
        frameSetDesc.BindBuffer(PipelineCache::DefaultLitExposureStateBinding,
                                exposureStateBuffer.Get());
        frameSetDesc.BindTexture(
            PipelineCache::DefaultLitAmbientOcclusionBinding,
            sourceTextureView.Get());
        frameSetDesc.BindTexture(PipelineCache::DefaultLitTransmissionDepthPyramidBinding,
                                 sourceTextureView.Get());
        frameSetDesc.BindTexture(
            PipelineCache::DefaultLitOpaqueSceneColorPyramidBinding,
            sourceTextureView.Get());
        frameSetDesc.BindTexture(
            PipelineCache::DefaultLitLocalShadowAtlasBinding,
            localShadowAtlasView.Get());
        frameSetDesc.BindTexture(
            PipelineCache::DefaultLitFroxelVolumetricLightingBinding,
            froxelVolumeView.Get());
        RHIDescriptorSetRef frameSet = device->CreateDescriptorSet(frameSetDesc);

        RHIDescriptorSetDesc materialSetDesc;
        materialSetDesc.layout = materialLayout.Get();
        materialSetDesc.debugName = "NativeSurfaceAlphaMaterialDescriptorSet";
        materialSetDesc.BindBuffer(0, materialBuffer.Get(), 0,
                                  kMaterialConstantBufferSize);
        for (uint32 binding = 1;
             binding <= RVX_MATERIAL_GPU_TEXTURE_SLOT_COUNT;
             ++binding)
        {
            materialSetDesc.BindTexture(binding, sourceTextureView.Get());
        }
        for (uint32 binding = 1 + RVX_MATERIAL_GPU_TEXTURE_SLOT_COUNT;
             binding <= RVX_MATERIAL_GPU_TEXTURE_SLOT_COUNT * 2;
             ++binding)
        {
            materialSetDesc.BindSampler(binding, sampler.Get());
        }
        materialSetDesc.BindBuffer(1 + RVX_MATERIAL_GPU_TEXTURE_SLOT_COUNT * 2,
                                   dummyStructuredBuffer.Get());
        RHIDescriptorSetRef materialSet = device->CreateDescriptorSet(materialSetDesc);

        RHITextureRef renderTarget;
        RHITextureViewRef renderTargetView;
        RHITextureRef reactiveTarget;
        RHITextureViewRef reactiveTargetView;
        RHITextureRef depthTarget;
        RHITextureViewRef depthTargetView;
        if (isDepthOnly)
        {
            RHITextureDesc depthTargetDesc = RHITextureDesc::DepthStencil(
                NativeSurfaceAlphaMaskReadback::Extent,
                NativeSurfaceAlphaMaskReadback::Extent,
                RHIFormat::D32_FLOAT);
            depthTargetDesc.usage = depthTargetDesc.usage | RHITextureUsage::CopySrc;
            depthTargetDesc.debugName = "NativeSurfaceAlphaDepthTarget";
            depthTarget = device->CreateTexture(depthTargetDesc);
            depthTargetView = CreateTestTextureView(
                *device, depthTarget.Get(), RHITextureViewType::DepthStencil,
                RHIFormat::D32_FLOAT, "NativeSurfaceAlphaDSV");
        }
        else
        {
            RHITextureDesc renderTargetDesc = RHITextureDesc::Texture2D(
                NativeSurfaceAlphaMaskReadback::Extent,
                NativeSurfaceAlphaMaskReadback::Extent,
                RHIFormat::RGBA8_UNORM,
                RHITextureUsage::RenderTarget | RHITextureUsage::CopySrc);
            renderTargetDesc.debugName = "NativeSurfaceAlphaRenderTarget";
            renderTarget = device->CreateTexture(renderTargetDesc);
            renderTargetView = CreateTestTextureView(
                *device, renderTarget.Get(), RHITextureViewType::RenderTarget,
                RHIFormat::RGBA8_UNORM, "NativeSurfaceAlphaRTV");
            if (isThinTransmission)
            {
                RHITextureDesc reactiveTargetDesc = RHITextureDesc::Texture2D(
                    NativeSurfaceAlphaMaskReadback::Extent,
                    NativeSurfaceAlphaMaskReadback::Extent,
                    RHIFormat::R8_UNORM,
                    RHITextureUsage::RenderTarget | RHITextureUsage::CopySrc);
                reactiveTargetDesc.debugName = "NativeThinTransmissionReactiveMask";
                reactiveTarget = device->CreateTexture(reactiveTargetDesc);
                reactiveTargetView = CreateTestTextureView(
                    *device, reactiveTarget.Get(), RHITextureViewType::RenderTarget,
                    RHIFormat::R8_UNORM, "NativeThinTransmissionReactiveMaskRTV");
            }
        }
        RHIBufferDesc readbackDesc;
        readbackDesc.size = static_cast<uint64>(kRowPitch) *
            NativeSurfaceAlphaMaskReadback::Extent;
        readbackDesc.usage = RHIBufferUsage::CopyDst;
        readbackDesc.memoryType = RHIMemoryType::Readback;
        readbackDesc.debugName = "NativeSurfaceAlphaReadback";
        RHIBufferRef readbackBuffer = device->CreateBuffer(readbackDesc);
        RHIBufferRef reactiveReadbackBuffer;
        if (isThinTransmission)
        {
            RHIBufferDesc reactiveReadbackDesc = readbackDesc;
            reactiveReadbackDesc.debugName = "NativeThinTransmissionReactiveMaskReadback";
            reactiveReadbackBuffer = device->CreateBuffer(reactiveReadbackDesc);
        }
        if (!vertexBuffer || !materialBuffer || !textureUpload || !sourceTexture ||
            !sourceTextureView || !environmentCube || !environmentCubeView ||
            !localShadowAtlas || !localShadowAtlasView || !froxelVolume ||
            !froxelVolumeView || !froxelVolumeUpload || !sampler || !froxelSampler ||
            !frameConstantsBuffer ||
            !dummyStructuredBuffer || !exposureStateBuffer || !frameSet ||
            !materialSet || !readbackBuffer ||
            (isThinTransmission && (!reactiveTarget || !reactiveTargetView ||
                                    !reactiveReadbackBuffer)) ||
            (isDepthOnly && (!depthTarget || !depthTargetView)) ||
            (!isDepthOnly && (!renderTarget || !renderTargetView)))
        {
            ADD_FAILURE() << debugName << " failed to create surface alpha resources";
            return result;
        }

        RHIGraphicsPipelineDesc pipelineDesc;
        pipelineDesc.vertexShader = vertexShader.Get();
        pipelineDesc.pixelShader = pixelShader.Get();
        pipelineDesc.pipelineLayout = pipelineLayout.Get();
        pipelineDesc.inputLayout.AddElement("POSITION", RHIFormat::RG32_FLOAT, 0);
        pipelineDesc.inputLayout.AddElement("TEXCOORD", RHIFormat::RG32_FLOAT, 0);
        pipelineDesc.inputLayout.AddElement("TEXCOORD", RHIFormat::RG32_FLOAT, 0);
        pipelineDesc.inputLayout.elements.back().semanticIndex = 1;
        pipelineDesc.inputLayout.AddElement("TANGENT", RHIFormat::RGBA32_FLOAT, 0);
        pipelineDesc.rasterizerState = RHIRasterizerState::NoCull();
        pipelineDesc.depthStencilState = isDepthOnly
            ? RHIDepthStencilState::Default()
            : RHIDepthStencilState::Disabled();
        pipelineDesc.numRenderTargets = isDepthOnly ? 0u : (isThinTransmission ? 2u : 1u);
        pipelineDesc.renderTargetFormats[0] = isDepthOnly
            ? RHIFormat::Unknown
            : RHIFormat::RGBA8_UNORM;
        pipelineDesc.renderTargetFormats[1] = isThinTransmission
            ? RHIFormat::R8_UNORM
            : RHIFormat::Unknown;
        pipelineDesc.depthStencilFormat = isDepthOnly
            ? RHIFormat::D32_FLOAT
            : RHIFormat::Unknown;
        pipelineDesc.primitiveTopology = RHIPrimitiveTopology::TriangleList;
        pipelineDesc.debugName = debugName;
        RHIPipelineRef pipeline = device->CreateGraphicsPipeline(pipelineDesc);
        if (!pipeline)
        {
            ADD_FAILURE() << debugName << " failed to create a graphics pipeline";
            return result;
        }

        RHICommandContextRef context = device->CreateCommandContext(RHICommandQueueType::Graphics);
        RHIFenceRef fence = device->CreateFence(0);
        if (!context || !fence)
        {
            ADD_FAILURE() << debugName << " failed to create a command context or fence";
            return result;
        }

        context->Begin();
        context->TextureBarrier(sourceTexture.Get(), RHIResourceState::Common,
                                RHIResourceState::CopyDest);
        RHIBufferTextureCopyDesc uploadCopy;
        uploadCopy.bufferRowPitch = kRowPitch;
        uploadCopy.textureRegion = {0, 0, textureExtent, textureExtent};
        context->CopyBufferToTexture(textureUpload.Get(), sourceTexture.Get(), uploadCopy);
        context->TextureBarrier(sourceTexture.Get(), RHIResourceState::CopyDest,
                                RHIResourceState::ShaderResource);
        context->TextureBarrier(froxelVolume.Get(), RHIResourceState::Common,
                                RHIResourceState::CopyDest);
        RHIBufferTextureCopyDesc froxelUploadCopy;
        froxelUploadCopy.bufferRowPitch = kRowPitch;
        froxelUploadCopy.bufferImageHeight = 1u;
        froxelUploadCopy.textureRegion = {0, 0, 1, 1};
        froxelUploadCopy.textureDepthSlice = 0u;
        context->CopyBufferToTexture(
            froxelVolumeUpload.Get(), froxelVolume.Get(), froxelUploadCopy);
        context->TextureBarrier(froxelVolume.Get(), RHIResourceState::CopyDest,
                                RHIResourceState::ShaderResource);
        if (isDepthOnly)
        {
            context->TextureBarrier(depthTarget.Get(), RHIResourceState::Common,
                                    RHIResourceState::DepthWrite);
        }
        else
        {
            context->TextureBarrier(renderTarget.Get(), RHIResourceState::Common,
                                    RHIResourceState::RenderTarget);
            if (isThinTransmission)
            {
                context->TextureBarrier(reactiveTarget.Get(), RHIResourceState::Common,
                                        RHIResourceState::RenderTarget);
            }
        }
        RHIRenderPassDesc renderPass;
        if (isDepthOnly)
        {
            renderPass.SetDepthStencil(depthTargetView.Get(), RHILoadOp::Clear,
                                       RHIStoreOp::Store, 1.0f);
        }
        else
        {
            const RHIClearColor clearColor = isVelocity
                ? RHIClearColor{1.0f, 0.0f, 0.0f, 1.0f}
                : RHIClearColor{0.0f, 0.0f, 0.0f, 1.0f};
            renderPass.AddColorAttachment(renderTargetView.Get(), RHILoadOp::Clear,
                                          RHIStoreOp::Store, clearColor);
            if (isThinTransmission)
            {
                renderPass.AddColorAttachment(
                    reactiveTargetView.Get(), RHILoadOp::Clear,
                    RHIStoreOp::Store, RHIClearColor{0.0f, 0.0f, 0.0f, 0.0f});
            }
        }
        context->BeginRenderPass(renderPass);
        context->SetViewport({0.0f, 0.0f,
                              static_cast<float>(NativeSurfaceAlphaMaskReadback::Extent),
                              static_cast<float>(NativeSurfaceAlphaMaskReadback::Extent),
                              0.0f, 1.0f});
        context->SetScissor({0, 0, NativeSurfaceAlphaMaskReadback::Extent,
                             NativeSurfaceAlphaMaskReadback::Extent});
        context->SetPipeline(pipeline.Get());
        context->SetDescriptorSet(0, frameSet.Get());
        context->SetDescriptorSet(2, materialSet.Get());
        context->SetVertexBuffer(0, vertexBuffer.Get());
        context->Draw(3u, 1u, 0u, 0u);
        context->EndRenderPass();
        if (isDepthOnly)
        {
            context->TextureBarrier(depthTarget.Get(), RHIResourceState::DepthWrite,
                                    RHIResourceState::CopySource);
        }
        else
        {
            context->TextureBarrier(renderTarget.Get(), RHIResourceState::RenderTarget,
                                    RHIResourceState::CopySource);
            if (isThinTransmission)
            {
                context->TextureBarrier(reactiveTarget.Get(), RHIResourceState::RenderTarget,
                                        RHIResourceState::CopySource);
            }
        }
        context->BufferBarrier({readbackBuffer.Get(), RHIResourceState::Common,
                                RHIResourceState::CopyDest});
        if (isThinTransmission)
        {
            context->BufferBarrier({reactiveReadbackBuffer.Get(), RHIResourceState::Common,
                                    RHIResourceState::CopyDest});
        }
        RHIBufferTextureCopyDesc readbackCopy;
        readbackCopy.bufferRowPitch = kRowPitch;
        readbackCopy.textureRegion = {0, 0, NativeSurfaceAlphaMaskReadback::Extent,
                                      NativeSurfaceAlphaMaskReadback::Extent};
        context->CopyTextureToBuffer(
            isDepthOnly ? depthTarget.Get() : renderTarget.Get(), readbackBuffer.Get(), readbackCopy);
        if (isThinTransmission)
        {
            context->CopyTextureToBuffer(
                reactiveTarget.Get(), reactiveReadbackBuffer.Get(), readbackCopy);
            context->BufferBarrier({reactiveReadbackBuffer.Get(), RHIResourceState::CopyDest,
                                    RHIResourceState::Common});
        }
        context->BufferBarrier({readbackBuffer.Get(), RHIResourceState::CopyDest,
                                RHIResourceState::Common});
        context->End();

        const uint64 submittedValue = device->SubmitCommandContext(context.Get(), fence.Get());
        if (submittedValue == 0u)
        {
            ADD_FAILURE() << debugName << " failed to submit surface alpha work";
            return result;
        }
        device->WaitForFence(fence.Get(), submittedValue);
        if (fence->GetCompletedValue() < submittedValue)
        {
            ADD_FAILURE() << debugName << " did not complete its surface alpha fence";
            return result;
        }

        const auto* bytes = static_cast<const uint8*>(readbackBuffer->Map());
        if (!bytes)
        {
            ADD_FAILURE() << debugName << " failed to map surface alpha readback";
            return result;
        }
        for (uint32 y = 0; y < NativeSurfaceAlphaMaskReadback::Extent; ++y)
        {
            for (uint32 x = 0; x < NativeSurfaceAlphaMaskReadback::Extent; ++x)
            {
                const size_t offset = static_cast<size_t>(y) * kRowPitch + x * 4u;
                if (isDepthOnly)
                {
                    float depth = 1.0f;
                    std::memcpy(&depth, bytes + offset, sizeof(depth));
                    result.coverage[y * NativeSurfaceAlphaMaskReadback::Extent + x] =
                        depth < 0.75f ? 1u : 0u;
                }
                else if (isVelocity)
                {
                    // ObjectVelocity writes zero motion for identical current and
                    // previous clip positions.  The render target starts red so a
                    // black pixel is unambiguously a surviving production PS call.
                    result.coverage[y * NativeSurfaceAlphaMaskReadback::Extent + x] =
                        bytes[offset] < 32u ? 1u : 0u;
                }
                else
                {
                    result.coverage[y * NativeSurfaceAlphaMaskReadback::Extent + x] =
                        bytes[offset] > (isThinTransmission ? 32u : 200u) ? 1u : 0u;
                }
            }
        }
        const size_t centerOffset =
            static_cast<size_t>(NativeSurfaceAlphaMaskReadback::Extent / 2u) * kRowPitch +
            static_cast<size_t>(NativeSurfaceAlphaMaskReadback::Extent / 2u) * 4u;
        std::memcpy(result.centerPixel.data(), bytes + centerOffset, result.centerPixel.size());
        readbackBuffer->Unmap();
        if (isThinTransmission)
        {
            const auto* reactiveBytes = static_cast<const uint8*>(
                reactiveReadbackBuffer->Map());
            if (!reactiveBytes)
            {
                ADD_FAILURE() << debugName << " failed to map ThinTransmission reactive readback";
                return result;
            }
            result.reactiveCenter = reactiveBytes[
                static_cast<size_t>(NativeSurfaceAlphaMaskReadback::Extent / 2u) *
                    kRowPitch + NativeSurfaceAlphaMaskReadback::Extent / 2u];
            reactiveReadbackBuffer->Unmap();
        }
        device->WaitIdle();
        result.completed = VerifyDX12InfoQueueClean(*dx12Device, debugName);
        return result;
    }

    class NativeBufferRetirementProbe final : public RefCounted
    {
    public:
        struct State
        {
            std::atomic_bool destroyed{false};
            std::atomic_bool releasedNativeBuffer{false};
        };

        NativeBufferRetirementProbe(RHIBufferRef buffer, std::shared_ptr<State> state)
            : m_buffer(std::move(buffer))
            , m_state(std::move(state))
        {
        }

        ~NativeBufferRetirementProbe() override
        {
            m_state->releasedNativeBuffer.store(m_buffer != nullptr,
                                                std::memory_order_release);
            m_state->destroyed.store(true, std::memory_order_release);
        }

    private:
        RHIBufferRef m_buffer;
        std::shared_ptr<State> m_state;
    };
} // namespace

// =============================================================================
// DX12 Validation Tests
// =============================================================================

TEST(DX12Validation, DeviceCreation)
{
    RHIDeviceDesc desc;
    desc.enableDebugLayer = true;

    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, desc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);
    EXPECT_EQ(device->GetBackendType(), RHIBackendType::DX12);
}

TEST(DX12Validation, SwapChainTearingFlagsAreCreationAndPresentCoherent)
{
    const UINT vsyncCreation =
        DX12SwapChain::ResolveCreationFlags(true, true);
    const UINT vsyncPresent =
        DX12SwapChain::ResolvePresentFlags(true, true);
    EXPECT_EQ(vsyncCreation & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING, 0U);
    EXPECT_EQ(vsyncPresent & DXGI_PRESENT_ALLOW_TEARING, 0U);

    const UINT unsupportedCreation =
        DX12SwapChain::ResolveCreationFlags(false, false);
    const UINT unsupportedPresent =
        DX12SwapChain::ResolvePresentFlags(false, false);
    EXPECT_EQ(unsupportedCreation & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING, 0U);
    EXPECT_EQ(unsupportedPresent & DXGI_PRESENT_ALLOW_TEARING, 0U);

    const UINT tearingCreation =
        DX12SwapChain::ResolveCreationFlags(false, true);
    const UINT tearingPresent =
        DX12SwapChain::ResolvePresentFlags(false, true);
    EXPECT_NE(tearingCreation & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING, 0U);
    EXPECT_NE(tearingPresent & DXGI_PRESENT_ALLOW_TEARING, 0U);
}

TEST(DX12Validation, CoveredWindowStillCountsAsPresented)
{
    EXPECT_EQ(DX12SwapChain::ClassifyPresentResult(S_OK),
              RHIPresentResult::Presented);

    EXPECT_TRUE(IsRHIPresentAccepted(DX12SwapChain::ClassifyPresentResult(DXGI_STATUS_OCCLUDED)));

    EXPECT_EQ(DX12SwapChain::ClassifyPresentResult(E_FAIL),
              RHIPresentResult::Failed);
    EXPECT_EQ(DX12SwapChain::ClassifyPresentResult(DXGI_ERROR_DEVICE_REMOVED),
              RHIPresentResult::Failed);
    EXPECT_EQ(DX12SwapChain::ClassifyPresentResult(DXGI_ERROR_DEVICE_RESET),
              RHIPresentResult::Failed);
}

TEST(DX12Validation, PresentIssueCorrelatesNativeStatusWithSubmittedFrame)
{
    std::ostringstream output;
    spdlog::logger logger("present-test",
        std::make_shared<spdlog::sinks::ostream_sink_mt>(output));
    logger.set_pattern("%l %v");
    const auto window = CreateWindowExW(0, L"STATIC", L"", WS_POPUP,
                                        0, 0, 96, 64, nullptr, nullptr,
                                        GetModuleHandleW(nullptr), nullptr);
    ASSERT_NE(window, nullptr);
    DX12SwapChain::LogPresentIssue(logger, window, DXGI_ERROR_INVALID_CALL, 0, DXGI_PRESENT_ALLOW_TEARING,
                                   0x100000273ULL, 0x100000002ULL, 2560, 1440);
    EXPECT_TRUE(DestroyWindow(window));
    const std::string first = output.str();
    EXPECT_NE(first.find("error DX12 Present failed frame=4294967923 "
                         "surfaceGeneration=4294967298 hr=0x887A0001"),
              std::string::npos);
    EXPECT_NE(first.find("syncInterval=0 flags=0x00000200 buffers=2560x1440"),
              std::string::npos);
    EXPECT_NE(first.find("windowKnown=true styleVisible=0 minimized=0 client=96x64"),
              std::string::npos);

    DX12SwapChain::LogPresentIssue(logger, nullptr, DXGI_ERROR_DEVICE_REMOVED,
                                   1, 0, 0, 3, 80, 64);
    const std::string second = output.str().substr(first.size());
    EXPECT_NE(second.find("error DX12 Present failed frame=0 surfaceGeneration=3 "
                          "hr=0x887A0005"), std::string::npos);
    EXPECT_NE(second.find("windowKnown=false styleVisible=-1 minimized=-1 client=-1x-1"),
              std::string::npos);
}

TEST(DX12Validation, RepairSurfaceRetainedBackBufferLeavesResizeRetryable)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);

    struct Window
    {
        HWND handle = CreateWindowExW(WS_EX_TOOLWINDOW, L"STATIC", L"", WS_POPUP,
                                      0, 0, 96, 64, nullptr, nullptr,
                                      GetModuleHandleW(nullptr), nullptr);
        ~Window() { if (handle) DestroyWindow(handle); }
    } window;
    ASSERT_NE(window.handle, nullptr);

    RHISwapChainDesc desc;
    desc.surface.platform = HAL::NativeSurfacePlatform::Win32;
    desc.surface.nativeWindow = reinterpret_cast<uintptr_t>(window.handle);
    desc.surface.width = 96;
    desc.surface.height = 64;
    desc.surface.generation = 1;
    auto swapChain = device->CreateSwapChain(desc);
    ASSERT_NE(swapChain.Get(), nullptr);
    RHITextureRef heldBuffer(swapChain->GetCurrentBackBuffer());
    ASSERT_NE(heldBuffer.Get(), nullptr);
    ASSERT_NE(swapChain->GetCurrentBackBufferView(), nullptr);

    EXPECT_EQ(swapChain->Resize(128, 80), RHISwapChainResizeResult::Retry);
    EXPECT_EQ(device->QueryRuntimeStatus(), RHIDeviceRuntimeStatus::Ready);
    EXPECT_EQ(swapChain->GetWidth(), 96u);
    EXPECT_EQ(swapChain->GetHeight(), 64u);
    EXPECT_NE(swapChain->GetCurrentBackBuffer(), nullptr);
    EXPECT_NE(swapChain->GetCurrentBackBufferView(), nullptr);

    heldBuffer.Reset();
    EXPECT_EQ(swapChain->Resize(128, 80), RHISwapChainResizeResult::Applied);
    EXPECT_EQ(swapChain->GetWidth(), 128u);
    EXPECT_EQ(swapChain->GetHeight(), 80u);
    ASSERT_NE(swapChain->GetCurrentBackBuffer(), nullptr);
    EXPECT_NE(swapChain->GetCurrentBackBufferView(), nullptr);
}

TEST(DX12Validation, PresentTagPreservesLegacyBackendDisposition)
{
    class LegacyChain final : public RHISwapChain
    {
    public:
        RHITexture* GetCurrentBackBuffer() override { return nullptr; }
        RHITextureView* GetCurrentBackBufferView() override { return nullptr; }
        uint32 GetCurrentBackBufferIndex() const override { return 0; }
        RHIPresentResult Present() override
        {
            ++calls;
            return RHIPresentResult::OutOfDate;
        }
        RHISwapChainResizeResult Resize(uint32, uint32) override { return RHISwapChainResizeResult::Failed; }
        uint32 GetWidth() const override { return 1; }
        uint32 GetHeight() const override { return 1; }
        RHIFormat GetFormat() const override { return RHIFormat::Unknown; }
        uint32 GetBufferCount() const override { return 1; }
        uint32 calls = 0;
    } chain;

    EXPECT_EQ(chain.PresentForFrame(627, 2), RHIPresentResult::OutOfDate);
    EXPECT_EQ(chain.calls, 1U);
}

TEST(DX12Validation, DriverIdentityMatchesSelectedAdapter)
{
    RHIDeviceDesc desc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, desc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);

    auto* dx12Device = dynamic_cast<DX12Device*>(device.get());
    ASSERT_NE(dx12Device, nullptr);
    IDXGIAdapter4* adapter = dx12Device->GetDXGIAdapter();
    ASSERT_NE(adapter, nullptr);

    LARGE_INTEGER nativeDriverVersion = {};
    ASSERT_TRUE(SUCCEEDED(adapter->CheckInterfaceSupport(
        __uuidof(IDXGIDevice), &nativeDriverVersion)));
    ASSERT_NE(nativeDriverVersion.QuadPart, 0);

    const uint32 highPart = static_cast<uint32>(nativeDriverVersion.HighPart);
    const uint32 lowPart = nativeDriverVersion.LowPart;
    const std::string expectedVersion =
        std::to_string((highPart >> 16U) & 0xFFFFU) + "." +
        std::to_string(highPart & 0xFFFFU) + "." +
        std::to_string((lowPart >> 16U) & 0xFFFFU) + "." +
        std::to_string(lowPart & 0xFFFFU);
    const std::string& reportedVersion =
        device->GetCapabilities().driverVersion;
    EXPECT_FALSE(reportedVersion.empty());
    EXPECT_EQ(reportedVersion, expectedVersion);
}

TEST(DX12Validation, IndependentFloatBlendCapabilitiesMatchNativeQueries)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(
        RHIBackendType::DX12, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);
    auto* dx12Device = dynamic_cast<DX12Device*>(device.get());
    ASSERT_NE(dx12Device, nullptr);

    const RHICapabilities& capabilities = device->GetCapabilities();
    EXPECT_TRUE(capabilities.supportsIndependentColorAttachmentBlend);

    constexpr std::array<std::pair<RHIFormat, DXGI_FORMAT>, 2> formats = {{
        {RHIFormat::R16_FLOAT, DXGI_FORMAT_R16_FLOAT},
        {RHIFormat::RGBA16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT},
    }};
    for (const auto& [format, nativeFormat] : formats)
    {
        D3D12_FEATURE_DATA_FORMAT_SUPPORT nativeSupport{};
        nativeSupport.Format = nativeFormat;
        ASSERT_TRUE(SUCCEEDED(
            dx12Device->GetD3DDevice()->CheckFeatureSupport(
                D3D12_FEATURE_FORMAT_SUPPORT,
                &nativeSupport,
                sizeof(nativeSupport))));
        EXPECT_EQ(
            capabilities.SupportsColorAttachment(format),
            (nativeSupport.Support1 &
             D3D12_FORMAT_SUPPORT1_RENDER_TARGET) != 0);
        EXPECT_EQ(
            capabilities.SupportsColorAttachmentBlend(format),
            (nativeSupport.Support1 &
             D3D12_FORMAT_SUPPORT1_RENDER_TARGET) != 0 &&
                (nativeSupport.Support1 &
                 D3D12_FORMAT_SUPPORT1_BLENDABLE) != 0);
    }
}

TEST(DX12Validation, CapabilitiesReflectNativeFeatureQueriesAndCreatePipelineLayout)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);

    auto* dx12Device = dynamic_cast<DX12Device*>(device.get());
    ASSERT_NE(dx12Device, nullptr);

    const RHICapabilities& capabilities = device->GetCapabilities();

    D3D12_FEATURE_DATA_D3D12_OPTIONS nativeOptions = {};
    const HRESULT optionsResult = dx12Device->GetD3DDevice()->CheckFeatureSupport(
        D3D12_FEATURE_D3D12_OPTIONS, &nativeOptions, sizeof(nativeOptions));
    ASSERT_TRUE(SUCCEEDED(optionsResult));

    const uint32 nativeBindingTier = static_cast<uint32>(nativeOptions.ResourceBindingTier);
    EXPECT_GE(nativeBindingTier, static_cast<uint32>(D3D12_RESOURCE_BINDING_TIER_1));
    EXPECT_LE(nativeBindingTier, static_cast<uint32>(D3D12_RESOURCE_BINDING_TIER_3));
    EXPECT_EQ(capabilities.dx12.resourceBindingTier, nativeBindingTier);
    EXPECT_EQ(capabilities.supportsBindless,
              nativeOptions.ResourceBindingTier >= D3D12_RESOURCE_BINDING_TIER_2);

    D3D12_FEATURE_DATA_ROOT_SIGNATURE nativeRootSignature = {};
    nativeRootSignature.HighestVersion = D3D_ROOT_SIGNATURE_VERSION_1_1;
    const HRESULT rootSignatureResult = dx12Device->GetD3DDevice()->CheckFeatureSupport(
        D3D12_FEATURE_ROOT_SIGNATURE, &nativeRootSignature, sizeof(nativeRootSignature));
    if (SUCCEEDED(rootSignatureResult))
    {
        EXPECT_EQ(capabilities.dx12.supportsRootSignature1_1,
                  nativeRootSignature.HighestVersion >= D3D_ROOT_SIGNATURE_VERSION_1_1);
    }
    else
    {
        EXPECT_FALSE(capabilities.dx12.supportsRootSignature1_1);
    }

    D3D12_FEATURE_DATA_SHADER_MODEL nativeShaderModel = { D3D_SHADER_MODEL_6_6 };
    HRESULT shaderModelResult = dx12Device->GetD3DDevice()->CheckFeatureSupport(
        D3D12_FEATURE_SHADER_MODEL, &nativeShaderModel, sizeof(nativeShaderModel));
    if (shaderModelResult == E_INVALIDARG)
    {
        nativeShaderModel = { D3D_SHADER_MODEL_6_0 };
        shaderModelResult = dx12Device->GetD3DDevice()->CheckFeatureSupport(
            D3D12_FEATURE_SHADER_MODEL, &nativeShaderModel, sizeof(nativeShaderModel));
    }

    if (SUCCEEDED(shaderModelResult))
    {
        EXPECT_EQ(capabilities.dx12.supportsSM6_0,
                  nativeShaderModel.HighestShaderModel >= D3D_SHADER_MODEL_6_0);
        EXPECT_EQ(capabilities.dx12.supportsSM6_6,
                  nativeShaderModel.HighestShaderModel >= D3D_SHADER_MODEL_6_6);
    }
    else
    {
        EXPECT_FALSE(capabilities.dx12.supportsSM6_0);
        EXPECT_FALSE(capabilities.dx12.supportsSM6_6);
    }
    EXPECT_FALSE(capabilities.dx12.supportsSM6_6 && !capabilities.dx12.supportsSM6_0);

    D3D12_FEATURE_DATA_D3D12_OPTIONS12 nativeOptions12 = {};
    const HRESULT options12Result = dx12Device->GetD3DDevice()->CheckFeatureSupport(
        D3D12_FEATURE_D3D12_OPTIONS12,
        &nativeOptions12,
        sizeof(nativeOptions12));
    EXPECT_EQ(capabilities.dx12.supportsEnhancedBarriers,
              SUCCEEDED(options12Result) && nativeOptions12.EnhancedBarriersSupported);
    EXPECT_EQ(capabilities.dx12.barrierDialect,
              capabilities.dx12.supportsEnhancedBarriers
                  ? DX12BarrierDialect::Enhanced
                  : DX12BarrierDialect::Legacy);
    EXPECT_EQ(capabilities.supportsBufferRangeBarriers,
              capabilities.dx12.barrierDialect ==
                  DX12BarrierDialect::Enhanced);

    if (SUCCEEDED(shaderModelResult) &&
        nativeShaderModel.HighestShaderModel >= D3D_SHADER_MODEL_6_0)
    {
        std::unique_ptr<IShaderCompiler> compiler = CreateShaderCompiler();
        if (compiler)
        {
            ShaderCompileOptions shaderOptions;
            shaderOptions.stage = RHIShaderStage::Vertex;
            shaderOptions.entryPoint = "VSMain";
            shaderOptions.sourceCode = "float4 VSMain() : SV_Position { return float4(0, 0, 0, 1); }";
            shaderOptions.sourcePath = "CapabilityProbeSM6.hlsl";
            shaderOptions.targetProfile = "vs_6_0";
            shaderOptions.targetBackend = RHIBackendType::DX12;

            if (compiler->QuerySupport(shaderOptions).IsSupported())
            {
                const ShaderCompileResult compiledShader = compiler->Compile(shaderOptions);
                ASSERT_TRUE(compiledShader.success) << compiledShader.errorMessage;

                RHIShaderDesc shaderDesc;
                shaderDesc.stage = shaderOptions.stage;
                shaderDesc.bytecode = compiledShader.bytecode.data();
                shaderDesc.bytecodeSize = static_cast<uint64>(compiledShader.bytecode.size());
                shaderDesc.entryPoint = shaderOptions.entryPoint;
                shaderDesc.debugName = "CapabilityProbeSM6";
                EXPECT_NE(device->CreateShader(shaderDesc).Get(), nullptr);
                EXPECT_TRUE(capabilities.dx12.supportsSM6_0);
            }
        }
    }

    RHIDescriptorSetLayoutDesc setLayoutDesc;
    setLayoutDesc.AddBinding(0, RHIBindingType::SampledTexture);
    setLayoutDesc.AddBinding(1, RHIBindingType::StorageBuffer);
    setLayoutDesc.AddBinding(2, RHIBindingType::Sampler);
    setLayoutDesc.debugName = "CapabilityProbeRootSignatureSet";
    RHIDescriptorSetLayoutRef setLayout = device->CreateDescriptorSetLayout(setLayoutDesc);
    ASSERT_NE(setLayout.Get(), nullptr);

    RHIPipelineLayoutDesc pipelineLayoutDesc;
    pipelineLayoutDesc.setLayouts.push_back(setLayout.Get());
    pipelineLayoutDesc.pushConstantSize = 16;
    pipelineLayoutDesc.debugName = "CapabilityProbeRootSignatureLayout";
    RHIPipelineLayoutRef pipelineLayout = device->CreatePipelineLayout(pipelineLayoutDesc);
    ASSERT_NE(pipelineLayout.Get(), nullptr);

    auto* dx12PipelineLayout = dynamic_cast<DX12PipelineLayout*>(pipelineLayout.Get());
    ASSERT_NE(dx12PipelineLayout, nullptr);
    EXPECT_NE(dx12PipelineLayout->GetRootSignature(), nullptr);
    EXPECT_NE(dx12PipelineLayout->GetSrvUavTableIndex(0), UINT32_MAX);
    EXPECT_NE(dx12PipelineLayout->GetSamplerTableIndex(0), UINT32_MAX);
    EXPECT_NE(dx12PipelineLayout->GetPushConstantRootIndex(), UINT32_MAX);
}

TEST(DX12Validation, BufferCreation)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);

    // Test Default buffer
    RHIBufferDesc bufferDesc;
    bufferDesc.size = 1024;
    bufferDesc.usage = RHIBufferUsage::Vertex | RHIBufferUsage::UnorderedAccess;
    bufferDesc.memoryType = RHIMemoryType::Default;
    bufferDesc.debugName = "TestVertexBuffer";

    auto buffer = device->CreateBuffer(bufferDesc);
    ASSERT_NE(nullptr, buffer.Get());
    EXPECT_EQ(buffer->GetSize(), 1024u);
    EXPECT_EQ(buffer->GetMemoryType(), RHIMemoryType::Default);
}

TEST(DX12Validation, UploadBuffer)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);

    // Test Upload buffer with data
    RHIBufferDesc bufferDesc;
    bufferDesc.size = 256;
    bufferDesc.usage = RHIBufferUsage::Constant;
    bufferDesc.memoryType = RHIMemoryType::Upload;
    bufferDesc.debugName = "TestUploadBuffer";

    auto buffer = device->CreateBuffer(bufferDesc);
    ASSERT_NE(nullptr, buffer.Get());

    // Map and write data
    void* mappedData = buffer->Map();
    ASSERT_NE(nullptr, mappedData);

    float testData[4] = {1.0f, 2.0f, 3.0f, 4.0f};
    std::memcpy(mappedData, testData, sizeof(testData));
    buffer->Unmap();
}

TEST(DX12Validation, RangeMappedWriteReportsCoherentUploadAndStagingRanges)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);

    RHIBufferDesc bufferDesc;
    bufferDesc.size = 64;
    bufferDesc.usage = RHIBufferUsage::CopySrc;
    bufferDesc.memoryType = RHIMemoryType::Upload;
    bufferDesc.debugName = "DX12RangeMappedWrite";
    RHIBufferRef buffer = device->CreateBuffer(bufferDesc);
    ASSERT_NE(buffer.Get(), nullptr);

    void* legacyAccess = buffer->Map();
    ASSERT_NE(legacyAccess, nullptr);
    EXPECT_FALSE(buffer->MapWriteRange(4, 4).IsValid());
    EXPECT_TRUE(buffer->CommitMappedWrite());

    EXPECT_FALSE(buffer->MapWriteRange(0, 0).IsValid());
    EXPECT_FALSE(buffer->MapWriteRange(60, 8).IsValid());
    auto access = buffer->MapWriteRange(12, 8);
    ASSERT_TRUE(access.IsValid());
    std::memset(access.GetData(), 0xA5, static_cast<size_t>(access.GetSize()));
    EXPECT_FALSE(buffer->MapWriteRange(24, 4).IsValid());
    EXPECT_EQ(buffer->Map(), nullptr);
    buffer->Unmap();
    EXPECT_FALSE(buffer->CommitMappedWrite());

    const RHIHostWriteReceipt receipt =
        buffer->CommitMappedWriteRange(std::move(access));
    EXPECT_TRUE(receipt.IsPublished());
    EXPECT_EQ(receipt.synchronization,
              RHIHostWriteSynchronization::CoherentNoExplicitSync);
    EXPECT_EQ(receipt.cpuWriteOffset, 12U);
    EXPECT_EQ(receipt.cpuWriteSize, 8U);
    EXPECT_FALSE(receipt.HasSynchronizedRange());
    EXPECT_EQ(receipt.synchronizedSize, 0U);
    EXPECT_FALSE(buffer->CommitMappedWriteRange(std::move(access)).IsPublished());

    auto cancelledAccess = buffer->MapWriteRange(24, 4);
    ASSERT_TRUE(cancelledAccess.IsValid());
    EXPECT_TRUE(buffer->CancelMappedWriteRange(std::move(cancelledAccess)));
    auto retryAccess = buffer->MapWriteRange(24, 4);
    ASSERT_TRUE(retryAccess.IsValid());
    EXPECT_TRUE(buffer->CommitMappedWriteRange(std::move(retryAccess)).IsPublished());

    const std::array<uint32, 2> uploadData = {0x10203040U, 0x50607080U};
    ASSERT_TRUE(buffer->Upload(uploadData.data(), uploadData.size(), 32));
    const auto* mappedData = static_cast<const uint8*>(buffer->Map());
    ASSERT_NE(mappedData, nullptr);
    EXPECT_EQ(0, std::memcmp(mappedData + 32, uploadData.data(), sizeof(uploadData)));
    buffer->Unmap();

    RHIStagingBufferDesc stagingDesc;
    stagingDesc.size = 64;
    stagingDesc.debugName = "DX12RangeMappedStaging";
    RHIStagingBufferRef staging = device->CreateStagingBuffer(stagingDesc);
    ASSERT_NE(staging.Get(), nullptr);
    void* legacyStagingAccess = staging->Map(0, 4);
    ASSERT_NE(legacyStagingAccess, nullptr);
    EXPECT_FALSE(staging->MapWriteRange(4, 4).IsValid());
    EXPECT_TRUE(staging->CommitMappedWrite());
    auto stagingAccess = staging->MapWriteRange(16, 12);
    ASSERT_TRUE(stagingAccess.IsValid());
    std::memset(stagingAccess.GetData(), 0x5A,
                static_cast<size_t>(stagingAccess.GetSize()));
    EXPECT_EQ(staging->Map(0, 4), nullptr);
    staging->Unmap();
    EXPECT_FALSE(staging->CommitMappedWrite());
    const RHIHostWriteReceipt stagingReceipt =
        staging->CommitMappedWriteRange(std::move(stagingAccess));
    EXPECT_TRUE(stagingReceipt.IsPublished());
    EXPECT_EQ(stagingReceipt.synchronization,
              RHIHostWriteSynchronization::CoherentNoExplicitSync);
    EXPECT_EQ(stagingReceipt.cpuWriteOffset, 16U);
    EXPECT_EQ(stagingReceipt.cpuWriteSize, 12U);
    EXPECT_FALSE(stagingReceipt.HasSynchronizedRange());
    EXPECT_EQ(stagingReceipt.synchronizedSize, 0U);
}

TEST(DX12Validation, TextureCreation)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);

    auto textureDesc = RHITextureDesc::Texture2D(512, 512, RHIFormat::RGBA8_UNORM);
    textureDesc.debugName = "TestTexture";
    auto texture = device->CreateTexture(textureDesc);
    ASSERT_NE(nullptr, texture.Get());
    EXPECT_EQ(texture->GetWidth(), 512u);
    EXPECT_EQ(texture->GetHeight(), 512u);
    EXPECT_EQ(texture->GetFormat(), RHIFormat::RGBA8_UNORM);
}

TEST(DX12Validation, RenderTargetTexture)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);

    auto textureDesc = RHITextureDesc::RenderTarget(1920, 1080, RHIFormat::RGBA16_FLOAT);
    textureDesc.debugName = "TestRenderTarget";
    auto texture = device->CreateTexture(textureDesc);
    ASSERT_NE(nullptr, texture.Get());
    EXPECT_TRUE(HasFlag(texture->GetUsage(), RHITextureUsage::RenderTarget));
}

TEST(DX12Validation, DepthStencilTexture)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);

    auto textureDesc = RHITextureDesc::DepthStencil(1920, 1080, RHIFormat::D24_UNORM_S8_UINT);
    textureDesc.debugName = "TestDepthStencil";
    auto texture = device->CreateTexture(textureDesc);
    ASSERT_NE(nullptr, texture.Get());
    EXPECT_TRUE(HasFlag(texture->GetUsage(), RHITextureUsage::DepthStencil));
    EXPECT_EQ(texture->GetFormat(), RHIFormat::D24_UNORM_S8_UINT);
}

TEST(DX12Validation, OptionalOptimizedClearUsesExactColorAndReverseDepthValues)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);

    RHITextureDesc absentDesc = RHITextureDesc::RenderTarget(
        64, 64, RHIFormat::RGBA16_FLOAT);
    absentDesc.debugName = "OptimizedClearAbsent";
    RHITextureRef absent = device->CreateTexture(absentDesc);
    ASSERT_NE(absent.Get(), nullptr);
    EXPECT_EQ(static_cast<DX12Texture*>(absent.Get())
                  ->GetDesc()
                  .optimizedClearValue.type,
              RHIOptimizedClearValueType::None);

    const RHIClearColor sceneClear = {0.1f, 0.1f, 0.15f, 1.0f};
    RHITextureDesc colorDesc = RHITextureDesc::RenderTarget(
        64, 64, RHIFormat::RGBA16_FLOAT);
    colorDesc.SetOptimizedClearColor(sceneClear);
    colorDesc.debugName = "OptimizedClearColor";
    RHITextureRef color = device->CreateTexture(colorDesc);
    ASSERT_NE(color.Get(), nullptr);
    EXPECT_TRUE(AreRHIClearColorsEqual(
        static_cast<DX12Texture*>(color.Get())
            ->GetDesc()
            .optimizedClearValue.color,
        sceneClear));

    const RHIClearDepthStencil reverseZClear = {0.0f, 0};
    RHITextureDesc depthDesc = RHITextureDesc::DepthStencil(
        64, 64, RHIFormat::D32_FLOAT);
    depthDesc.SetOptimizedClearDepthStencil(reverseZClear);
    depthDesc.debugName = "OptimizedClearReverseZDepth";
    RHITextureRef depth = device->CreateTexture(depthDesc);
    ASSERT_NE(depth.Get(), nullptr);
    EXPECT_TRUE(AreRHIClearDepthStencilValuesEqual(
        static_cast<DX12Texture*>(depth.Get())
            ->GetDesc()
            .optimizedClearValue.depthStencil,
        reverseZClear));
}

TEST(DX12Validation, TextureView)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);

    auto textureDesc = RHITextureDesc::Texture2D(256, 256, RHIFormat::RGBA8_UNORM);
    auto texture = device->CreateTexture(textureDesc);
    ASSERT_NE(nullptr, texture.Get());

    RHITextureViewDesc viewDesc;
    viewDesc.format = RHIFormat::RGBA8_UNORM;
    auto view = device->CreateTextureView(texture.Get(), viewDesc);
    ASSERT_NE(nullptr, view.Get());
    EXPECT_EQ(view->GetTexture(), texture.Get());
}

TEST(DX12Validation, TextureViewRolesAndStorageTextureBinding)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);

    auto sampledTextureDesc = RHITextureDesc::Texture2D(64, 64, RHIFormat::RGBA8_UNORM);
    auto sampledTexture = device->CreateTexture(sampledTextureDesc);
    ASSERT_NE(nullptr, sampledTexture.Get());

    RHITextureViewDesc sampledViewDesc;
    sampledViewDesc.format = RHIFormat::RGBA8_UNORM;
    sampledViewDesc.type = RHITextureViewType::ShaderResource;
    auto sampledView = device->CreateTextureView(sampledTexture.Get(), sampledViewDesc);
    ASSERT_NE(nullptr, sampledView.Get());

    RHITextureViewDesc invalidRTVDesc = sampledViewDesc;
    invalidRTVDesc.type = RHITextureViewType::RenderTarget;
    EXPECT_EQ(nullptr, device->CreateTextureView(sampledTexture.Get(), invalidRTVDesc).Get());

    auto renderTargetDesc = RHITextureDesc::RenderTarget(64, 64, RHIFormat::RGBA8_UNORM);
    auto renderTarget = device->CreateTexture(renderTargetDesc);
    ASSERT_NE(nullptr, renderTarget.Get());

    RHITextureViewDesc rtvDesc;
    rtvDesc.format = RHIFormat::RGBA8_UNORM;
    rtvDesc.type = RHITextureViewType::RenderTarget;
    auto rtv = device->CreateTextureView(renderTarget.Get(), rtvDesc);
    ASSERT_NE(nullptr, rtv.Get());

    auto storageTextureDesc = RHITextureDesc::Texture2D(
        64, 64, RHIFormat::R32_FLOAT,
        RHITextureUsage::ShaderResource | RHITextureUsage::UnorderedAccess);
    auto storageTexture = device->CreateTexture(storageTextureDesc);
    ASSERT_NE(nullptr, storageTexture.Get());

    RHITextureViewDesc storageSRVDesc;
    storageSRVDesc.format = RHIFormat::R32_FLOAT;
    storageSRVDesc.type = RHITextureViewType::ShaderResource;
    auto storageSRV = device->CreateTextureView(storageTexture.Get(), storageSRVDesc);
    ASSERT_NE(nullptr, storageSRV.Get());

    RHITextureViewDesc storageUAVDesc = storageSRVDesc;
    storageUAVDesc.type = RHITextureViewType::UnorderedAccess;
    auto storageUAV = device->CreateTextureView(storageTexture.Get(), storageUAVDesc);
    ASSERT_NE(nullptr, storageUAV.Get());

    RHIDescriptorSetLayoutDesc layoutDesc;
    layoutDesc.AddBinding(0, RHIBindingType::StorageTexture, RHIShaderStage::Compute);
    auto layout = device->CreateDescriptorSetLayout(layoutDesc);
    ASSERT_NE(nullptr, layout.Get());

    RHIDescriptorSetDesc setDesc;
    setDesc.SetLayout(layout.Get());
    EXPECT_EQ(nullptr, device->CreateDescriptorSet(setDesc).Get());

    RHIDescriptorSetDesc immutableSetDesc;
    immutableSetDesc.SetLayout(layout.Get()).BindTexture(0, storageUAV.Get());
    auto set = device->CreateDescriptorSet(immutableSetDesc);
    ASSERT_NE(nullptr, set.Get());
    EXPECT_TRUE(set->Update({}));
    EXPECT_FALSE(set->Update({RHIDescriptorBinding{0, nullptr, 0, 0, storageUAV.Get(), nullptr}}));
    EXPECT_FALSE(set->Update({RHIDescriptorBinding{0, nullptr, 0, 0, storageSRV.Get(), nullptr}}));

    RHIDescriptorSetDesc validInitialSetDesc;
    validInitialSetDesc.SetLayout(layout.Get()).BindTexture(0, storageUAV.Get());
    EXPECT_NE(nullptr, device->CreateDescriptorSet(validInitialSetDesc).Get());

    RHIDescriptorSetDesc invalidInitialSetDesc;
    invalidInitialSetDesc.SetLayout(layout.Get()).BindTexture(0, storageSRV.Get());
    EXPECT_EQ(nullptr, device->CreateDescriptorSet(invalidInitialSetDesc).Get());
}

TEST(DX12Validation, Texture2DArrayLayerViewsCreateNativeDescriptors)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);

    auto depthArrayDesc = RHITextureDesc::DepthStencil(64, 64, RHIFormat::D32_FLOAT);
    depthArrayDesc.arraySize = 3;
    depthArrayDesc.debugName = "TestDepthArray";
    auto depthArray = device->CreateTexture(depthArrayDesc);
    ASSERT_NE(nullptr, depthArray.Get());

    RHITextureViewDesc dsvDesc;
    dsvDesc.format = RHIFormat::D32_FLOAT;
    dsvDesc.type = RHITextureViewType::DepthStencil;
    dsvDesc.subresourceRange = RHISubresourceRange{0, 1, 2, 1, RHITextureAspect::Depth};
    auto dsv = device->CreateTextureView(depthArray.Get(), dsvDesc);
    ASSERT_NE(nullptr, dsv.Get());

    auto* dx12Dsv = dynamic_cast<DX12TextureView*>(dsv.Get());
    ASSERT_NE(nullptr, dx12Dsv);
    EXPECT_TRUE(dx12Dsv->GetDSVHandle().IsValid());

    RHITextureViewDesc srvDesc = dsvDesc;
    srvDesc.type = RHITextureViewType::ShaderResource;
    auto srv = device->CreateTextureView(depthArray.Get(), srvDesc);
    ASSERT_NE(nullptr, srv.Get());

    auto* dx12Srv = dynamic_cast<DX12TextureView*>(srv.Get());
    ASSERT_NE(nullptr, dx12Srv);
    EXPECT_TRUE(dx12Srv->GetSRVHandle().IsValid());
}

TEST(DX12Validation, PagedCpuDescriptorAllocatorIsLazyGenerationSafeAndBudgeted)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);

    auto* dx12Device = dynamic_cast<DX12Device*>(device.get());
    ASSERT_NE(nullptr, dx12Device);

    DX12PagedDescriptorAllocator allocator;
    ASSERT_TRUE(allocator.Initialize(
        dx12Device->GetD3DDevice(),
        D3D12_DESCRIPTOR_HEAP_TYPE_DSV,
        2,
        2));

    DX12DescriptorAllocatorStats stats = allocator.GetStats();
    EXPECT_EQ(0u, stats.currentPages);
    EXPECT_EQ(0u, stats.activeDescriptors);
    EXPECT_EQ(4u, stats.GetMaximumCapacity());

    const DX12DescriptorHandle first = allocator.Allocate();
    const DX12DescriptorHandle second = allocator.Allocate();
    ASSERT_TRUE(first.IsValid());
    ASSERT_TRUE(second.IsValid());
    EXPECT_EQ(0u, first.pageIndex);
    EXPECT_EQ(0u, first.slotIndex);
    EXPECT_EQ(0u, second.pageIndex);
    EXPECT_EQ(1u, second.slotIndex);
    EXPECT_EQ(1u, allocator.GetStats().currentPages);

    const DX12DescriptorHandle third = allocator.Allocate();
    const DX12DescriptorHandle fourth = allocator.Allocate();
    ASSERT_TRUE(third.IsValid());
    ASSERT_TRUE(fourth.IsValid());
    EXPECT_EQ(1u, third.pageIndex);
    EXPECT_EQ(1u, fourth.pageIndex);
    EXPECT_EQ(2u, allocator.GetStats().currentPages);

    const DX12DescriptorHandle overBudget = allocator.Allocate();
    EXPECT_FALSE(overBudget.IsValid());
    stats = allocator.GetStats();
    EXPECT_EQ(4u, stats.activeDescriptors);
    EXPECT_EQ(4u, stats.peakActiveDescriptors);
    EXPECT_EQ(1u, stats.allocationFailures);

    ASSERT_TRUE(allocator.Free(first));
    const DX12DescriptorHandle reused = allocator.Allocate();
    ASSERT_TRUE(reused.IsValid());
    EXPECT_EQ(first.pageIndex, reused.pageIndex);
    EXPECT_EQ(first.slotIndex, reused.slotIndex);
    EXPECT_NE(first.generation, reused.generation);
    EXPECT_FALSE(allocator.Free(first));

    DX12PagedDescriptorAllocator foreignAllocator;
    ASSERT_TRUE(foreignAllocator.Initialize(
        dx12Device->GetD3DDevice(),
        D3D12_DESCRIPTOR_HEAP_TYPE_DSV,
        1,
        1));
    const DX12DescriptorHandle foreign = foreignAllocator.Allocate();
    ASSERT_TRUE(foreign.IsValid());
    EXPECT_FALSE(allocator.Free(foreign));
    EXPECT_TRUE(foreignAllocator.Free(foreign));

    EXPECT_TRUE(allocator.Free(reused));
    EXPECT_FALSE(allocator.Free(reused));
    EXPECT_TRUE(allocator.Free(second));
    EXPECT_TRUE(allocator.Free(third));
    EXPECT_TRUE(allocator.Free(fourth));

    stats = allocator.GetStats();
    EXPECT_EQ(0u, stats.activeDescriptors);
    EXPECT_EQ(3u, stats.validationFailures);
}

TEST(DX12Validation, InvalidCpuDescriptorGateNeverInvokesNativeCreation)
{
    DX12DescriptorHandle invalidHandle;
    bool nativeCreateInvoked = false;
    const bool created = TryCreateDX12CpuDescriptor(
        invalidHandle,
        [&](D3D12_CPU_DESCRIPTOR_HANDLE) {
            nativeCreateInvoked = true;
        });

    EXPECT_FALSE(created);
    EXPECT_FALSE(nativeCreateInvoked);
}

TEST(DX12Validation, TexturesAllocateDescriptorsOnlyForExplicitViews)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);

    auto* dx12Device = dynamic_cast<DX12Device*>(device.get());
    ASSERT_NE(nullptr, dx12Device);
    DX12DescriptorHeapManager& heaps = dx12Device->GetDescriptorHeapManager();

    const DX12DescriptorAllocatorStats cpuBefore = heaps.GetCpuCbvSrvUavStats();
    const DX12DescriptorAllocatorStats samplerBefore = heaps.GetCpuSamplerStats();
    const DX12DescriptorAllocatorStats rtvBefore = heaps.GetRTVStats();
    const DX12DescriptorAllocatorStats dsvBefore = heaps.GetDSVStats();
    EXPECT_EQ(16384u, cpuBefore.pageSize);
    EXPECT_EQ(64u, cpuBefore.maxPages);
    EXPECT_EQ(256u, samplerBefore.pageSize);
    EXPECT_EQ(8u, samplerBefore.maxPages);
    EXPECT_EQ(512u, rtvBefore.pageSize);
    EXPECT_EQ(32u, rtvBefore.maxPages);
    EXPECT_EQ(256u, dsvBefore.pageSize);
    EXPECT_EQ(16u, dsvBefore.maxPages);

    RHITextureRef sampled = device->CreateTexture(
        RHITextureDesc::Texture2D(64, 64, RHIFormat::RGBA8_UNORM));
    RHITextureRef renderTarget = device->CreateTexture(
        RHITextureDesc::RenderTarget(64, 64, RHIFormat::RGBA8_UNORM));
    RHITextureRef depth = device->CreateTexture(
        RHITextureDesc::DepthStencil(64, 64, RHIFormat::D32_FLOAT));
    RHITextureRef storage = device->CreateTexture(RHITextureDesc::Texture2D(
        64,
        64,
        RHIFormat::R32_FLOAT,
        RHITextureUsage::ShaderResource | RHITextureUsage::UnorderedAccess));
    ASSERT_NE(nullptr, sampled.Get());
    ASSERT_NE(nullptr, renderTarget.Get());
    ASSERT_NE(nullptr, depth.Get());
    ASSERT_NE(nullptr, storage.Get());

    // Native textures carry no hidden default views or descriptor allocations.
    EXPECT_EQ(cpuBefore.activeDescriptors, heaps.GetCpuCbvSrvUavStats().activeDescriptors);
    EXPECT_EQ(rtvBefore.activeDescriptors, heaps.GetRTVStats().activeDescriptors);
    EXPECT_EQ(dsvBefore.activeDescriptors, heaps.GetDSVStats().activeDescriptors);

    RHITextureViewDesc srvDesc;
    srvDesc.type = RHITextureViewType::ShaderResource;
    srvDesc.format = RHIFormat::RGBA8_UNORM;
    RHITextureViewRef srv = device->CreateTextureView(sampled.Get(), srvDesc);

    RHITextureViewDesc rtvDesc;
    rtvDesc.type = RHITextureViewType::RenderTarget;
    rtvDesc.format = RHIFormat::RGBA8_UNORM;
    RHITextureViewRef rtv = device->CreateTextureView(renderTarget.Get(), rtvDesc);

    RHITextureViewDesc dsvDesc;
    dsvDesc.type = RHITextureViewType::DepthStencil;
    dsvDesc.format = RHIFormat::D32_FLOAT;
    dsvDesc.subresourceRange.aspect = RHITextureAspect::Depth;
    RHITextureViewRef dsv = device->CreateTextureView(depth.Get(), dsvDesc);

    RHITextureViewDesc uavDesc;
    uavDesc.type = RHITextureViewType::UnorderedAccess;
    uavDesc.format = RHIFormat::R32_FLOAT;
    RHITextureViewRef uav = device->CreateTextureView(storage.Get(), uavDesc);

    ASSERT_NE(nullptr, srv.Get());
    ASSERT_NE(nullptr, rtv.Get());
    ASSERT_NE(nullptr, dsv.Get());
    ASSERT_NE(nullptr, uav.Get());
    EXPECT_EQ(cpuBefore.activeDescriptors + 2u, heaps.GetCpuCbvSrvUavStats().activeDescriptors);
    EXPECT_EQ(rtvBefore.activeDescriptors + 1u, heaps.GetRTVStats().activeDescriptors);
    EXPECT_EQ(dsvBefore.activeDescriptors + 1u, heaps.GetDSVStats().activeDescriptors);
    const RHIDescriptorDiagnostics publicDiagnostics =
        device->GetDescriptorDiagnostics();
    EXPECT_EQ(cpuBefore.activeDescriptors + 2u,
              publicDiagnostics.resourceViews.activeDescriptors);
    EXPECT_EQ(rtvBefore.activeDescriptors + 1u,
              publicDiagnostics.renderTargets.activeDescriptors);
    EXPECT_EQ(dsvBefore.activeDescriptors + 1u,
              publicDiagnostics.depthStencils.activeDescriptors);

    srv.Reset();
    rtv.Reset();
    dsv.Reset();
    uav.Reset();
    EXPECT_EQ(cpuBefore.activeDescriptors, heaps.GetCpuCbvSrvUavStats().activeDescriptors);
    EXPECT_EQ(rtvBefore.activeDescriptors, heaps.GetRTVStats().activeDescriptors);
    EXPECT_EQ(dsvBefore.activeDescriptors, heaps.GetDSVStats().activeDescriptors);
}

TEST(DX12Validation, Sampler)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);

    RHISamplerDesc samplerDesc;
    samplerDesc.magFilter = RHIFilterMode::Linear;
    samplerDesc.minFilter = RHIFilterMode::Linear;
    samplerDesc.mipFilter = RHIFilterMode::Linear;
    samplerDesc.addressU = RHIAddressMode::Repeat;
    samplerDesc.addressV = RHIAddressMode::Repeat;
    samplerDesc.addressW = RHIAddressMode::Repeat;
    samplerDesc.debugName = "TestSampler";

    auto sampler = device->CreateSampler(samplerDesc);
    ASSERT_NE(nullptr, sampler.Get());
}

TEST(DX12Validation, EquivalentSamplerTablesShareShaderVisibleDescriptors)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);

    RHIDescriptorSetLayoutDesc layoutDesc;
    layoutDesc.AddBinding(3, RHIBindingType::Sampler, RHIShaderStage::Pixel, 2);
    auto layout = device->CreateDescriptorSetLayout(layoutDesc);
    ASSERT_TRUE(layout);

    RHISamplerDesc linearDesc = RHISamplerDesc::LinearClamp();
    linearDesc.debugName = "SamplerTableLinear";
    auto linear = device->CreateSampler(linearDesc);
    linearDesc.debugName = "SamplerTableEquivalentLinear";
    auto equivalentLinear = device->CreateSampler(linearDesc);
    auto point = device->CreateSampler(RHISamplerDesc::PointClamp());
    ASSERT_TRUE(linear);
    ASSERT_TRUE(equivalentLinear);
    ASSERT_TRUE(point);
    ASSERT_NE(linear.Get(), equivalentLinear.Get());

    const auto createSet = [&](RHISampler* first, RHISampler* second)
    {
        RHIDescriptorSetDesc desc;
        desc.SetLayout(layout.Get()).BindSampler(3, second, 1).BindSampler(3, first, 0);
        return device->CreateDescriptorSet(desc);
    };
    const auto samplerTable = [](const RHIDescriptorSetRef& set)
    {
        return static_cast<DX12DescriptorSet*>(set.Get())->GetSamplerGpuHandle().ptr;
    };

    // Keep enough snapshots live to exceed the native heap if every set
    // allocates its own immutable range.
    std::vector<RHIDescriptorSetRef> sets;
    const uint32 snapshotCount = DX12DescriptorHeapManager::SHADER_VISIBLE_SAMPLER_DESCRIPTORS / 2 + 1;
    sets.reserve(snapshotCount);
    for (uint32 index = 0; index < snapshotCount; ++index)
    {
        auto set = createSet(index % 2 ? linear.Get() : equivalentLinear.Get(), point.Get());
        ASSERT_TRUE(set) << "Failed to create snapshot " << index;
        sets.push_back(std::move(set));
    }

    const auto sharedTable = samplerTable(sets.front());
    ASSERT_NE(0u, sharedTable);
    for (const auto& set : sets)
    {
        EXPECT_EQ(sharedTable, samplerTable(set));
    }

    auto reversed = createSet(point.Get(), linear.Get());
    ASSERT_TRUE(reversed);
    EXPECT_NE(sharedTable, samplerTable(reversed));
    sets.resize(1);
    auto replacement = createSet(equivalentLinear.Get(), point.Get());
    ASSERT_TRUE(replacement);
    EXPECT_EQ(sharedTable, samplerTable(replacement));
    sets.clear();
    replacement.Reset();

    // The released two-entry range can be allocated immediately for a
    // different table, while the reversed table still pins its own range.
    auto different = createSet(point.Get(), point.Get());
    ASSERT_TRUE(different);
    EXPECT_EQ(sharedTable, samplerTable(different));
    EXPECT_NE(samplerTable(reversed), samplerTable(different));
}

TEST(DX12Validation, DynamicRootCBVsFollowPipelineLayoutAndBindingOrder)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);

    constexpr const char* source = R"(
        cbuffer Sparse : register(b31, space1) { uint payload; };
        cbuffer Dense : register(b0, space1) { uint destination; };
        RWStructuredBuffer<uint> results : register(u1, space1);
        [numthreads(1, 1, 1)]
        void CSMain() { results[destination & 1u] = payload + 100u * destination; }
    )";
    auto shader = CompileInlineDX12GraphicsShader(*device, RHIShaderStage::Compute,
        "CSMain", source, "cs_6_0", "DynamicRootCBVs.hlsl");
    ASSERT_TRUE(shader);

    // Offsets follow layout declaration order, not register or descriptor order.
    RHIDescriptorSetLayoutDesc sharedDesc;
    sharedDesc.AddDynamicBinding(31, RHIBindingType::UniformBuffer);
    sharedDesc.AddBinding(1, RHIBindingType::StorageBuffer);
    sharedDesc.AddDynamicBinding(0, RHIBindingType::UniformBuffer);
    auto sharedLayout = device->CreateDescriptorSetLayout(sharedDesc);
    auto empty = device->CreateDescriptorSetLayout({});
    RHIDescriptorSetLayoutDesc prefixDesc;
    prefixDesc.AddBinding(0, RHIBindingType::UniformBuffer);
    auto prefix = device->CreateDescriptorSetLayout(prefixDesc);
    ASSERT_TRUE(sharedLayout && empty && prefix);

    std::array<RHIPipelineLayoutRef, 2> layouts;
    std::array<RHIPipelineRef, 2> pipelines;
    for (uint32 i = 0; i < layouts.size(); ++i)
    {
        RHIPipelineLayoutDesc desc;
        desc.setLayouts = {i == 0 ? empty.Get() : prefix.Get(), sharedLayout.Get()};
        layouts[i] = device->CreatePipelineLayout(desc);
        ASSERT_TRUE(layouts[i]);
        const auto* layout = static_cast<const DX12PipelineLayout*>(layouts[i].Get());
        EXPECT_EQ(layout->GetRootCBVIndex(1, 31), i);
        EXPECT_EQ(layout->GetRootCBVIndex(1, 0), i + 1);
        EXPECT_EQ(layout->GetSrvUavTableIndex(1), i + 2);
        EXPECT_EQ(layout->GetSamplerTableIndex(1), UINT32_MAX);
        EXPECT_EQ(layout->GetRootCBVIndex(1, 1), UINT32_MAX);
        EXPECT_EQ(layout->GetRootCBVIndex(1, 32), UINT32_MAX);
        EXPECT_EQ(layout->GetRootCBVIndex(2, 0), UINT32_MAX);
        pipelines[i] = device->CreateComputePipeline({shader.Get(), layouts[i].Get()});
        ASSERT_TRUE(pipelines[i]);
    }

    constexpr uint32 stride = 256;
    std::array<uint32, 5 * stride / sizeof(uint32)> rows{};
    rows[2 * stride / sizeof(uint32)] = 1;
    rows[3 * stride / sizeof(uint32)] = 17;
    rows[4 * stride / sizeof(uint32)] = 29;
    auto constants = device->CreateBuffer({sizeof(rows), RHIBufferUsage::Constant, RHIMemoryType::Upload});
    ASSERT_TRUE(constants);
    auto write = constants->MapWriteRange(0, sizeof(rows));
    ASSERT_TRUE(write.IsValid());
    std::memcpy(write.GetData(), rows.data(), sizeof(rows));
    ASSERT_TRUE(constants->CommitMappedWriteRange(std::move(write)).IsPublished());

    constexpr uint64 bytes = 2 * sizeof(uint32);
    auto output = device->CreateBuffer({bytes, RHIBufferUsage::Structured |
        RHIBufferUsage::UnorderedAccess | RHIBufferUsage::CopySrc, RHIMemoryType::Default, sizeof(uint32)});
    auto readback = device->CreateBuffer({bytes, RHIBufferUsage::CopyDst, RHIMemoryType::Readback});
    ASSERT_TRUE(output && readback);
    RHIDescriptorSetDesc setDesc;
    setDesc.layout = sharedLayout.Get();
    setDesc.BindBuffer(0, constants.Get(), stride, stride);
    setDesc.BindBuffer(1, output.Get());
    setDesc.BindBuffer(31, constants.Get(), 0, stride);
    auto set = device->CreateDescriptorSet(setDesc);
    RHIDescriptorSetDesc prefixSetDesc;
    prefixSetDesc.layout = prefix.Get();
    prefixSetDesc.BindBuffer(0, constants.Get(), 0, stride);
    auto prefixSet = device->CreateDescriptorSet(prefixSetDesc);
    ASSERT_TRUE(set && prefixSet);

    auto commands = device->CreateCommandContext(RHICommandQueueType::Graphics);
    auto fence = device->CreateFence(0);
    ASSERT_TRUE(commands && fence);
    commands->Begin();
    commands->BufferBarrier(output.Get(), RHIResourceState::Common, RHIResourceState::UnorderedAccess);
    for (uint32 i = 0; i < pipelines.size(); ++i)
    {
        commands->SetPipeline(pipelines[i].Get());
        if (i != 0)
            commands->SetDescriptorSet(0, prefixSet.Get());
        const std::array<uint32, 2> offsets{(3 + i) * stride, i * stride};
        commands->SetDescriptorSet(1, set.Get(), offsets);
        commands->Dispatch(1, 1, 1);
    }
    commands->BufferBarrier(output.Get(), RHIResourceState::UnorderedAccess, RHIResourceState::CopySource);
    commands->CopyBuffer(output.Get(), readback.Get(), 0, 0, bytes);
    commands->End();
    const auto value = device->SubmitCommandContext(commands.Get(), fence.Get());
    ASSERT_GT(value, 0u);
    device->WaitForFence(fence.Get(), value);
    const auto* values = static_cast<const uint32*>(readback->Map());
    ASSERT_NE(values, nullptr);
    EXPECT_EQ(values[0], 17u);
    EXPECT_EQ(values[1], 129u);
    readback->Unmap();
}

TEST(DX12Validation, RenderGraphConstantRangesUseDistinctNonDynamicBindings)
{
    RVX::Test::RunRenderGraphConstantRangesNative(RHIBackendType::DX12);
}

TEST(DX12Validation, CommandContext)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);

    auto ctx = device->CreateCommandContext(RHICommandQueueType::Graphics);
    ASSERT_NE(nullptr, ctx.Get());

    ctx->Begin();
    ctx->End();

    device->SubmitCommandContext(ctx.Get(), nullptr);
    device->WaitIdle();
}

TEST(DX12Validation,
     GraphicsTimestampQueriesResolveAfterExactFenceCompletion)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);

    const RHICapabilities& capabilities = device->GetCapabilities();
    ASSERT_TRUE(ValidateRHICapabilities(capabilities));
    if (!capabilities.supportsTimestampQueries)
    {
        EXPECT_EQ(capabilities.timestampFrequency, 0u);
        RHIQueryPoolDesc unsupportedDesc;
        unsupportedDesc.type = RHIQueryType::Timestamp;
        unsupportedDesc.count = 2;
        EXPECT_EQ(device->CreateQueryPool(unsupportedDesc).Get(), nullptr);
        return;
    }

    ASSERT_GT(capabilities.timestampFrequency, 0u);
    RHIQueryPoolDesc queryDesc;
    queryDesc.type = RHIQueryType::Timestamp;
    queryDesc.queueType = RHICommandQueueType::Graphics;
    queryDesc.count = 2;
    queryDesc.debugName = "DX12ExactCompletionTimestampQueries";
    RHIQueryPoolRef queryPool = device->CreateQueryPool(queryDesc);
    ASSERT_NE(queryPool.Get(), nullptr);
    EXPECT_EQ(queryPool->GetQueueType(), RHICommandQueueType::Graphics);
    EXPECT_EQ(queryPool->GetTimestampValidBits(), 64);
    EXPECT_EQ(queryPool->GetTimestampFrequency(), capabilities.timestampFrequency);

    RHIQueryPoolDesc unsupportedQueueDesc = queryDesc;
    unsupportedQueueDesc.queueType = RHICommandQueueType::Compute;
    EXPECT_EQ(device->CreateQueryPool(unsupportedQueueDesc).Get(), nullptr);

    RHIBufferDesc readbackDesc;
    readbackDesc.size = sizeof(uint64) * 2;
    readbackDesc.usage = RHIBufferUsage::CopyDst;
    readbackDesc.memoryType = RHIMemoryType::Readback;
    readbackDesc.debugName = "DX12ExactCompletionTimestampReadback";
    RHIBufferRef readbackBuffer = device->CreateBuffer(readbackDesc);
    ASSERT_NE(readbackBuffer.Get(), nullptr);

    RHICommandContextRef context =
        device->CreateCommandContext(RHICommandQueueType::Graphics);
    ASSERT_NE(context.Get(), nullptr);
    RHIFenceRef completionFence = device->CreateFence(0);
    ASSERT_NE(completionFence.Get(), nullptr);

    context->Begin();
    context->WriteTimestamp(queryPool.Get(), 0);
    context->WriteTimestamp(queryPool.Get(), 1);
    context->ResolveQueries(queryPool.Get(), 0, 2, readbackBuffer.Get(), 0);
    context->End();

    const uint64 completionValue =
        device->SubmitCommandContext(context.Get(), completionFence.Get());
    ASSERT_GT(completionValue, 0u);
    device->WaitForFence(completionFence.Get(), completionValue);

    const auto* timestamps = static_cast<const uint64*>(readbackBuffer->Map());
    ASSERT_NE(timestamps, nullptr);
    EXPECT_NE(timestamps[0], 0u);
    EXPECT_NE(timestamps[1], 0u);
    EXPECT_GE(timestamps[1], timestamps[0]);
    EXPECT_LT(CalculateRHITimestampElapsedDelta(
                  timestamps[0],
                  timestamps[1],
                  queryPool->GetTimestampValidBits()),
              capabilities.timestampFrequency);
    readbackBuffer->Unmap();
}

TEST(DX12Validation, PipelineStatisticsAndOcclusionMeasureVisibleAndHiddenTriangles)
{
    constexpr const char* kGateName = "PipelineStatisticsAndOcclusionMeasureVisibleAndHiddenTriangles";
    RHIDeviceDesc deviceDesc;
    deviceDesc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);
    auto* dx12Device = dynamic_cast<DX12Device*>(device.get());
    ASSERT_NE(dx12Device, nullptr);
    ASSERT_TRUE(ClearDX12InfoQueue(*dx12Device, kGateName));

    const RHICapabilities& capabilities = device->GetCapabilities();
    ASSERT_TRUE(ValidateRHICapabilities(capabilities));
    ASSERT_TRUE(capabilities.supportsPipelineStatisticsQueries);
    ASSERT_TRUE(capabilities.supportsOcclusionQueries);

    constexpr const char* kSource = R"(
        float4 VSMain(float3 position : POSITION) : SV_Position
        {
            return float4(position, 1.0);
        }

        float4 PSMain() : SV_Target0
        {
            return float4(1.0, 0.0, 0.0, 1.0);
        }
    )";
    const auto vertexShader = CompileInlineDX12GraphicsShader(
        *device, RHIShaderStage::Vertex, "VSMain", kSource, "vs_6_0", "DX12QueryTriangleVS");
    const auto pixelShader = CompileInlineDX12GraphicsShader(
        *device, RHIShaderStage::Pixel, "PSMain", kSource, "ps_6_0", "DX12QueryTrianglePS");
    const auto layout = device->CreatePipelineLayout(RHIPipelineLayoutDesc{});
    ASSERT_TRUE(vertexShader && pixelShader && layout);

    constexpr uint32 kExtent = 16;
    constexpr auto kColorFormat = RHIFormat::RGBA8_UNORM;
    constexpr auto kDepthFormat = RHIFormat::D32_FLOAT;
    const auto color = device->CreateTexture(RHITextureDesc::RenderTarget(kExtent, kExtent, kColorFormat));
    const auto depth = device->CreateTexture(RHITextureDesc::DepthStencil(kExtent, kExtent, kDepthFormat));
    ASSERT_TRUE(color && depth);
    const auto colorView = CreateTestTextureView(
        *device, color.Get(), RHITextureViewType::RenderTarget, kColorFormat, "DX12QueryTriangleRTV");
    const auto depthView = CreateTestTextureView(
        *device, depth.Get(), RHITextureViewType::DepthStencil, kDepthFormat, "DX12QueryTriangleDSV");
    ASSERT_TRUE(colorView && depthView);

    constexpr std::array<float, 18> kPositions{
        -0.5f, -0.5f, 0.25f,   0.5f, -0.5f, 0.25f,   0.0f, 0.5f, 0.25f,
        -0.5f, -0.5f, 0.75f,   0.5f, -0.5f, 0.75f,   0.0f, 0.5f, 0.75f,
    };
    const auto vertices = CreateUploadBufferWithData(
        *device, sizeof(kPositions), RHIBufferUsage::Vertex, 3 * sizeof(float),
        kPositions.data(), sizeof(kPositions), "DX12QueryTrianglePositions");
    RHIGraphicsPipelineDesc pipelineDesc;
    pipelineDesc.vertexShader = vertexShader.Get();
    pipelineDesc.pixelShader = pixelShader.Get();
    pipelineDesc.pipelineLayout = layout.Get();
    pipelineDesc.inputLayout.AddElement("POSITION", RHIFormat::RGB32_FLOAT, 0);
    pipelineDesc.rasterizerState = RHIRasterizerState::NoCull();
    pipelineDesc.depthStencilState = RHIDepthStencilState::Default();
    pipelineDesc.numRenderTargets = 1;
    pipelineDesc.renderTargetFormats[0] = kColorFormat;
    pipelineDesc.depthStencilFormat = kDepthFormat;
    pipelineDesc.primitiveTopology = RHIPrimitiveTopology::TriangleList;
    const auto pipeline = device->CreateGraphicsPipeline(pipelineDesc);
    ASSERT_TRUE(vertices && pipeline);

    constexpr uint32 kVisible = 0, kHidden = 1, kEmpty = 2, kQueryCount = 3;
    RHIQueryPoolDesc queryDesc;
    queryDesc.queueType = RHICommandQueueType::Graphics;
    queryDesc.count = kQueryCount;
    queryDesc.type = RHIQueryType::PipelineStatistics;
    const auto statistics = device->CreateQueryPool(queryDesc);
    queryDesc.type = RHIQueryType::Occlusion;
    const auto occlusion = device->CreateQueryPool(queryDesc);
    ASSERT_TRUE(statistics && occlusion);

    RHIQueryPoolRef timestamps;
    if (capabilities.supportsTimestampQueries)
    {
        queryDesc.type = RHIQueryType::Timestamp;
        queryDesc.count = 2;
        timestamps = device->CreateQueryPool(queryDesc);
        ASSERT_TRUE(timestamps);
        ASSERT_GT(timestamps->GetTimestampFrequency(), 0u);
        EXPECT_EQ(timestamps->GetTimestampFrequency(), capabilities.timestampFrequency);
    }

    std::array<RHIPipelineStatistics, kQueryCount> counters{};
    std::array<uint64, kQueryCount> samples{};
    std::array<uint64, 2> ticks{};
    std::array<uint64, 2> reverseSamples{};
    constexpr uint64 kSamplesOffset = sizeof(counters);
    constexpr uint64 kTimestampOffset = kSamplesOffset + sizeof(samples);
    constexpr uint64 kReverseSamplesOffset = kTimestampOffset + sizeof(ticks);
    RHIBufferDesc readbackDesc;
    readbackDesc.size = kReverseSamplesOffset + sizeof(reverseSamples);
    readbackDesc.usage = RHIBufferUsage::CopyDst;
    readbackDesc.memoryType = RHIMemoryType::Readback;
    const auto readback = device->CreateBuffer(readbackDesc);
    const auto context = device->CreateCommandContext(RHICommandQueueType::Graphics);
    const auto fence = device->CreateFence(0);
    ASSERT_TRUE(readback && context && fence);

    context->Begin();
    context->TextureBarrier(color.Get(), RHIResourceState::Common, RHIResourceState::RenderTarget);
    context->TextureBarrier(depth.Get(), RHIResourceState::Common, RHIResourceState::DepthWrite);
    RHIRenderPassDesc renderPass;
    renderPass.AddColorAttachment(colorView.Get(), RHILoadOp::Clear, RHIStoreOp::Store, {});
    renderPass.SetDepthStencil(depthView.Get(), RHILoadOp::Clear, RHIStoreOp::Store, 1.0f);
    const auto beginTrianglePass = [&]()
    {
        context->BeginRenderPass(renderPass);
        context->SetViewport({0.0f, 0.0f, kExtent, kExtent, 0.0f, 1.0f});
        context->SetScissor({0, 0, kExtent, kExtent});
        context->SetPipeline(pipeline.Get());
        context->SetVertexBuffer(0, vertices.Get());
    };

    // Both slots must report samples when the far triangle draws first.
    beginTrianglePass();
    for (const uint32 query : {kHidden, kVisible})
    {
        context->BeginQuery(occlusion.Get(), query);
        context->Draw(3, 1, query * 3, 0);
        context->EndQuery(occlusion.Get(), query);
    }
    context->EndRenderPass();
    ASSERT_TRUE(context->TryResolveQueries(occlusion.Get(), 0, 2, readback.Get(), kReverseSamplesOffset));

    beginTrianglePass();
    ASSERT_TRUE(!timestamps || context->TryWriteTimestamp(timestamps.Get(), 0));
    for (uint32 query = 0; query < kQueryCount; ++query)
    {
        context->BeginQuery(statistics.Get(), query);
        context->BeginQuery(occlusion.Get(), query);
        // The near triangle writes depth over the far triangle's entire footprint.
        if (query != kEmpty)
            context->Draw(3, 1, query * 3, 0);
        context->EndQuery(occlusion.Get(), query);
        context->EndQuery(statistics.Get(), query);
    }
    ASSERT_TRUE(!timestamps || context->TryWriteTimestamp(timestamps.Get(), 1));
    context->EndRenderPass();
    ASSERT_TRUE(context->TryResolveQueries(statistics.Get(), 0, kQueryCount, readback.Get(), 0));
    ASSERT_TRUE(context->TryResolveQueries(occlusion.Get(), 0, kQueryCount, readback.Get(), kSamplesOffset));
    ASSERT_TRUE(!timestamps ||
        context->TryResolveQueries(timestamps.Get(), 0, 2, readback.Get(), kTimestampOffset));
    context->End();

    const uint64 submitted = device->SubmitCommandContext(context.Get(), fence.Get());
    ASSERT_GT(submitted, 0u);
    device->WaitForFence(fence.Get(), submitted);
    ASSERT_EQ(fence->GetCompletedValue(), submitted);
    const auto* bytes = static_cast<const uint8*>(readback->Map());
    ASSERT_NE(bytes, nullptr);
    std::memcpy(counters.data(), bytes, sizeof(counters));
    std::memcpy(samples.data(), bytes + kSamplesOffset, sizeof(samples));
    std::memcpy(reverseSamples.data(), bytes + kReverseSamplesOffset, sizeof(reverseSamples));
    if (timestamps)
        std::memcpy(ticks.data(), bytes + kTimestampOffset, sizeof(ticks));
    readback->Unmap();

    for (const uint32 query : {kVisible, kHidden})
    {
        EXPECT_EQ(counters[query].inputAssemblerVertices, 3u);
        EXPECT_EQ(counters[query].inputAssemblerPrimitives, 1u);
        EXPECT_GT(counters[query].vertexShaderInvocations, 0u);
    }
    EXPECT_GT(counters[kVisible].pixelShaderInvocations, 0u);
    EXPECT_GT(samples[kVisible], 0u);
    EXPECT_EQ(samples[kHidden], 0u);
    EXPECT_EQ(reverseSamples[kVisible], samples[kVisible]);
    EXPECT_EQ(reverseSamples[kHidden], samples[kVisible]);
    EXPECT_EQ(counters[kEmpty].inputAssemblerPrimitives, 0u);
    EXPECT_EQ(counters[kEmpty].vertexShaderInvocations, 0u);
    EXPECT_EQ(counters[kEmpty].pixelShaderInvocations, 0u);
    EXPECT_EQ(samples[kEmpty], 0u);
    if (timestamps)
    {
        EXPECT_NE(ticks[0], 0u);
        EXPECT_GE(ticks[1], ticks[0]);
    }
    EXPECT_TRUE(VerifyDX12InfoQueueClean(*dx12Device, kGateName));
}

TEST(DX12Validation, ClosedQueryCommandsDoNotReachNativeCommandList)
{
    constexpr const char* kGateName = "ClosedQueryCommandsDoNotReachNativeCommandList";
    RHIDeviceDesc deviceDesc;
    deviceDesc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);

    auto* dx12Device = dynamic_cast<DX12Device*>(device.get());
    ASSERT_NE(dx12Device, nullptr);

    RHIQueryPoolDesc queryDesc;
    queryDesc.type = RHIQueryType::Occlusion;
    queryDesc.queueType = RHICommandQueueType::Graphics;
    queryDesc.count = 1;
    queryDesc.debugName = "DX12ClosedQueryCommands";
    RHIQueryPoolRef queryPool = device->CreateQueryPool(queryDesc);
    ASSERT_NE(queryPool.Get(), nullptr);

    RHIBufferDesc readbackDesc;
    readbackDesc.size = sizeof(uint64);
    readbackDesc.usage = RHIBufferUsage::CopyDst;
    readbackDesc.memoryType = RHIMemoryType::Readback;
    readbackDesc.debugName = "DX12ClosedQueryCommandsReadback";
    RHIBufferRef readbackBuffer = device->CreateBuffer(readbackDesc);
    ASSERT_NE(readbackBuffer.Get(), nullptr);

    RHICommandContextRef context =
        device->CreateCommandContext(RHICommandQueueType::Graphics);
    ASSERT_NE(context.Get(), nullptr);
    ASSERT_TRUE(ClearDX12InfoQueue(*dx12Device, kGateName));
    // DX12CommandContext constructors leave the list closed. These calls must
    // stop at the shared recording preflight rather than issue EndQuery or
    // ResolveQueryData on a closed native command list.
    context->EndQuery(queryPool.Get(), 0);
    context->ResolveQueries(queryPool.Get(), 0, 1, readbackBuffer.Get(), 0);

    EXPECT_TRUE(VerifyDX12InfoQueueClean(*dx12Device, kGateName));
}

TEST(DX12Validation, TerminalDeviceLossHRESULTClassification)
{
    EXPECT_TRUE(IsDX12TerminalDeviceLossReason(DXGI_ERROR_DEVICE_HUNG));
    EXPECT_TRUE(IsDX12TerminalDeviceLossReason(DXGI_ERROR_DEVICE_REMOVED));
    EXPECT_TRUE(IsDX12TerminalDeviceLossReason(DXGI_ERROR_DEVICE_RESET));
    EXPECT_TRUE(IsDX12TerminalDeviceLossReason(DXGI_ERROR_DRIVER_INTERNAL_ERROR));
    EXPECT_TRUE(IsDX12TerminalDeviceLossReason(DXGI_ERROR_INVALID_CALL));
    EXPECT_FALSE(IsDX12TerminalDeviceLossReason(E_FAIL));
}

TEST(DX12Validation, DeviceRemovalDuringCapabilityDiscoveryUsesOwnedFaultPath)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);

    auto* dx12Device = dynamic_cast<DX12Device*>(device.get());
    ASSERT_NE(dx12Device, nullptr);
    dx12Device->HandleDeviceLost(
        DXGI_ERROR_DEVICE_REMOVED,
        RHIDeviceFaultOperation::Context);

    EXPECT_EQ(dx12Device->QueryRuntimeStatus(), RHIDeviceRuntimeStatus::DeviceLost);
    const RHIDeviceFault fault = dx12Device->GetLastDeviceFault();
    EXPECT_TRUE(fault.IsDeviceLost());
    EXPECT_EQ(fault.operation, RHIDeviceFaultOperation::Context);
    EXPECT_EQ(fault.nativeError, static_cast<uint32>(DXGI_ERROR_DEVICE_REMOVED));
}

TEST(DX12Validation, Fence)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);

    auto fence = device->CreateFence(0);
    ASSERT_NE(nullptr, fence.Get());
    EXPECT_EQ(fence->GetCompletedValue(), 0u);

    // Signal from CPU
    fence->Signal(1);
    fence->Wait(1);
    EXPECT_TRUE(fence->GetCompletedValue() >= 1u);
}

TEST(DX12Validation, SynchronizationCapabilities)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);

    const RHICapabilities& caps = device->GetCapabilities();
    EXPECT_FALSE(caps.supportsHostFenceSignal);
    EXPECT_TRUE(caps.supportsDefaultQueueFenceSignal);
    EXPECT_TRUE(caps.supportsExplicitQueueFenceSignal);
    EXPECT_TRUE(caps.supportsQueueFenceWait);
    EXPECT_TRUE(caps.supportsMultiQueueBatchSubmit);
    EXPECT_TRUE(caps.supportsQueueSubmissionPlan);
    EXPECT_FALSE(caps.emulatesQueueFences);
    EXPECT_EQ(caps.queueTopology.completionMode, RHIQueueCompletionMode::NativeTimeline);
    EXPECT_EQ(caps.queueTopology.activeDomainCount, 3);
    EXPECT_EQ(caps.queueTopology.logicalQueueDomains[0], GPUQueueDomain::Graphics);
    EXPECT_EQ(caps.queueTopology.logicalQueueDomains[1], GPUQueueDomain::Compute);
    EXPECT_EQ(caps.queueTopology.logicalQueueDomains[2], GPUQueueDomain::Copy);
    EXPECT_TRUE(ValidateRHICapabilities(caps));
}

TEST(DX12Validation, QueueSubmissionPlanExecutesCopyComputeGraphicsDag)
{
    RHIDeviceDesc deviceDesc;
    deviceDesc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);
    ASSERT_TRUE(device->GetCapabilities().supportsQueueSubmissionPlan);

    const std::array<RHICommandQueueType, 6> queueTypes = {
        RHICommandQueueType::Copy,
        RHICommandQueueType::Compute,
        RHICommandQueueType::Graphics,
        RHICommandQueueType::Compute,
        RHICommandQueueType::Graphics,
        RHICommandQueueType::Graphics,
    };
    std::array<RHICommandContextRef, 6> contexts;
    RHIQueueSubmissionPlan plan;
    for (uint32 index = 0; index < contexts.size(); ++index)
    {
        contexts[index] = device->CreateCommandContext(queueTypes[index]);
        ASSERT_NE(contexts[index].Get(), nullptr);
        contexts[index]->Begin();
        contexts[index]->End();
        RHIQueueSubmissionBatch batch;
        batch.queueType = queueTypes[index];
        batch.contexts.push_back(contexts[index].Get());
        if (index != 0)
        {
            batch.prerequisiteBatchIndices.push_back(index - 1u);
        }
        plan.batches.push_back(std::move(batch));
    }
    plan.terminalGraphicsBatchIndex = 5;
    ASSERT_TRUE(ValidateRHIQueueSubmissionPlan(plan));

    RHIFenceRef terminalFence = device->CreateFence(0);
    ASSERT_NE(terminalFence.Get(), nullptr);
    const uint64 submittedValue =
        device->SubmitQueuePlan(plan, terminalFence.Get());
    ASSERT_NE(submittedValue, 0u);
    device->WaitForFence(terminalFence.Get(), submittedValue);
    device->WaitIdle();
    EXPECT_EQ(device->QueryRuntimeStatus(), RHIDeviceRuntimeStatus::Ready);
}

TEST(DX12Validation, QueueSubmissionPlanTransitionsScopedShaderResourceAcrossGraphicsCompute)
{
    RHIDeviceDesc deviceDesc;
    deviceDesc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);
    ASSERT_TRUE(device->GetCapabilities().supportsQueueSubmissionPlan);
    auto* dx12Device = dynamic_cast<DX12Device*>(device.get());
    ASSERT_NE(dx12Device, nullptr);
    ASSERT_TRUE(ClearDX12InfoQueue(
        *dx12Device,
        "QueueSubmissionPlanTransitionsScopedShaderResourceAcrossGraphicsCompute"));

    RHIBufferDesc bufferDesc;
    bufferDesc.size = 256u;
    bufferDesc.usage = RHIBufferUsage::ShaderResource;
    bufferDesc.memoryType = RHIMemoryType::Default;
    bufferDesc.debugName = "DX12ScopedQueueShaderResource";
    RHIBufferRef buffer = device->CreateBuffer(bufferDesc);
    ASSERT_NE(buffer.Get(), nullptr);

    const RHIAccessSnapshot commonAccess = MakeRHIAccessSnapshot(
        RHIResourceState::Common,
        RHIShaderStage::None,
        GPUQueueDomain::Graphics);
    const RHIAccessSnapshot graphicsRead = MakeRHIAccessSnapshot(
        RHIResourceState::ShaderResource,
        RHIShaderStage::Pixel,
        GPUQueueDomain::Graphics);
    const RHIAccessSnapshot computeRead = MakeRHIAccessSnapshot(
        RHIResourceState::ShaderResource,
        RHIShaderStage::Compute,
        GPUQueueDomain::Compute);

    RHIFenceRef terminalFence = device->CreateFence(0);
    ASSERT_NE(terminalFence.Get(), nullptr);
    std::vector<RHICommandContextRef> retainedContexts;
    retainedContexts.reserve(24u);
    uint64 submittedValue = 0;
    for (uint32 submissionIndex = 0; submissionIndex < 8u; ++submissionIndex)
    {
        RHICommandContextRef graphicsRelease =
            device->CreateCommandContext(RHICommandQueueType::Graphics);
        RHICommandContextRef compute =
            device->CreateCommandContext(RHICommandQueueType::Compute);
        RHICommandContextRef graphicsAcquire =
            device->CreateCommandContext(RHICommandQueueType::Graphics);
        ASSERT_NE(graphicsRelease.Get(), nullptr);
        ASSERT_NE(compute.Get(), nullptr);
        ASSERT_NE(graphicsAcquire.Get(), nullptr);

        graphicsRelease->Begin();
        graphicsRelease->BufferBarrier(buffer.Get(), commonAccess, graphicsRead);
        graphicsRelease->BufferBarrier(buffer.Get(), graphicsRead, computeRead);
        graphicsRelease->End();

        compute->Begin();
        compute->BufferBarrier(buffer.Get(), graphicsRead, computeRead);
        compute->BufferBarrier(buffer.Get(), computeRead, graphicsRead);
        compute->End();

        graphicsAcquire->Begin();
        graphicsAcquire->BufferBarrier(buffer.Get(), computeRead, graphicsRead);
        graphicsAcquire->BufferBarrier(buffer.Get(), graphicsRead, commonAccess);
        graphicsAcquire->End();

        RHIQueueSubmissionPlan plan;
        plan.batches.push_back(
            {RHICommandQueueType::Graphics, {graphicsRelease.Get()}, {}});
        plan.batches.push_back(
            {RHICommandQueueType::Compute, {compute.Get()}, {0u}});
        plan.batches.push_back(
            {RHICommandQueueType::Graphics, {graphicsAcquire.Get()}, {1u}});
        plan.terminalGraphicsBatchIndex = 2u;
        ASSERT_TRUE(ValidateRHIQueueSubmissionPlan(plan));

        submittedValue = device->SubmitQueuePlan(plan, terminalFence.Get());
        ASSERT_NE(submittedValue, 0u);
        retainedContexts.push_back(std::move(graphicsRelease));
        retainedContexts.push_back(std::move(compute));
        retainedContexts.push_back(std::move(graphicsAcquire));
    }

    device->WaitForFence(terminalFence.Get(), submittedValue);
    device->WaitIdle();
    EXPECT_EQ(device->QueryRuntimeStatus(), RHIDeviceRuntimeStatus::Ready);
    EXPECT_TRUE(VerifyDX12InfoQueueClean(
        *dx12Device,
        "QueueSubmissionPlanTransitionsScopedShaderResourceAcrossGraphicsCompute"));
}

TEST(DX12Validation, UploadGatewayTransfersCopyOwnershipToGraphics)
{
    RHIDeviceDesc deviceDesc;
    deviceDesc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);

    GPUUploadService uploadService;
    uploadService.Initialize(device.get());
    ASSERT_TRUE(uploadService.IsInitialized());

    const std::array<uint32, 4> source = {1, 2, 3, 4};
    GPUUploadBufferDesc desc;
    desc.size = sizeof(source);
    desc.usage = RHIBufferUsage::Vertex;
    desc.stride = sizeof(uint32);
    desc.debugName = "DX12CopyOwnershipUpload";
    const GPUUploadBufferResult result =
        uploadService.UploadBufferDataWithResult(
            desc, source.data(), sizeof(source));
    ASSERT_TRUE(result.succeeded);
    ASSERT_TRUE(result.isPending);
    EXPECT_EQ(result.finalAccess.domain, GPUQueueDomain::Graphics);
    EXPECT_EQ(uploadService.FlushAndWaitForUploads(), 1U);
    EXPECT_TRUE(uploadService.IsUploadComplete(result.uploadId));

    uploadService.Shutdown();
    device->WaitIdle();
    EXPECT_EQ(device->QueryRuntimeStatus(), RHIDeviceRuntimeStatus::Ready);
}

TEST(DX12Validation, LargeMipTextureUploadKeepsCrossQueueTimelineAlive)
{
    RHIDeviceDesc deviceDesc;
    deviceDesc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);
    auto* dx12Device = static_cast<DX12Device*>(device.get());

    constexpr uint32 Width = 2048;
    constexpr uint32 Height = 2048;
    constexpr uint32 MipLevels = 12;
    size_t byteCount = 0;
    uint32 mipWidth = Width;
    uint32 mipHeight = Height;
    for (uint32 mip = 0; mip < MipLevels; ++mip)
    {
        byteCount += static_cast<size_t>(mipWidth) * mipHeight * 4U;
        mipWidth = mipWidth > 1U ? mipWidth / 2U : 1U;
        mipHeight = mipHeight > 1U ? mipHeight / 2U : 1U;
    }
    std::vector<uint8> pixels(byteCount, 127U);

    GPUUploadService uploadService;
    uploadService.Initialize(device.get());
    ASSERT_TRUE(uploadService.IsInitialized());

    GPUUploadTextureDesc desc;
    desc.textureDesc =
        RHITextureDesc::Texture2D(Width, Height, RHIFormat::RGBA8_UNORM);
    desc.textureDesc.mipLevels = MipLevels;
    desc.textureDesc.debugName = "DX12LargeMipOwnershipUpload";
    desc.dataSize = pixels.size();
    const GPUUploadTextureResult result =
        uploadService.UploadTextureDataWithResult(desc, pixels.data());
    ASSERT_TRUE(result.succeeded);
    ASSERT_TRUE(result.isPending);
    EXPECT_EQ(result.finalAccess.domain, GPUQueueDomain::Graphics);
    EXPECT_EQ(uploadService.FlushAndWaitForUploads(), 1U);
    EXPECT_TRUE(uploadService.IsUploadComplete(result.uploadId));

    uploadService.Shutdown();
    device->WaitIdle();
    EXPECT_EQ(device->QueryRuntimeStatus(), RHIDeviceRuntimeStatus::Ready);
    EXPECT_TRUE(VerifyDX12InfoQueueClean(
        *dx12Device,
        "LargeMipTextureUploadKeepsCrossQueueTimelineAlive"));
}

TEST(DX12Validation, BlockCompressedSmallMipsUseLegalCopyFootprints)
{
    RHIDeviceDesc deviceDesc;
    deviceDesc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);
    auto* dx12Device = static_cast<DX12Device*>(device.get());
    // Invalid top-level BC extents are rejected without triggering a native
    // assertion. Small mip tails of an aligned base remain legal below.
    for (const auto extent : {std::pair{2048u, 910u}, std::pair{1280u, 853u}, std::pair{365u, 271u}})
    {
        auto invalid = RHITextureDesc::Texture2D(extent.first, extent.second, RHIFormat::BC7_UNORM);
        EXPECT_FALSE(device->CreateTexture(invalid));
    }

    // BC7 stores one 16-byte block for every 4x4 texel region. The final 2x2
    // and 1x1 logical mips still require a 4x4-aligned D3D12 footprint.
    constexpr uint32 Width = 8;
    constexpr uint32 Height = 8;
    constexpr uint32 MipLevels = 4;
    constexpr size_t ByteCount = 64u + 16u + 16u + 16u;
    std::array<uint8, ByteCount> blocks{};

    GPUUploadService uploadService;
    uploadService.Initialize(device.get());
    ASSERT_TRUE(uploadService.IsInitialized());

    GPUUploadTextureDesc desc;
    desc.textureDesc =
        RHITextureDesc::Texture2D(Width, Height, RHIFormat::BC7_UNORM);
    desc.textureDesc.mipLevels = MipLevels;
    desc.textureDesc.debugName = "DX12BC7SmallMipUpload";
    desc.dataSize = blocks.size();
    const GPUUploadTextureResult result =
        uploadService.UploadTextureDataWithResult(desc, blocks.data());
    ASSERT_TRUE(result.succeeded);
    ASSERT_TRUE(result.isPending);
    EXPECT_EQ(uploadService.FlushAndWaitForUploads(), 1U);
    EXPECT_TRUE(uploadService.IsUploadComplete(result.uploadId));

    uploadService.Shutdown();
    device->WaitIdle();
    EXPECT_EQ(device->QueryRuntimeStatus(), RHIDeviceRuntimeStatus::Ready);
    EXPECT_TRUE(VerifyDX12InfoQueueClean(
        *dx12Device,
        "BlockCompressedSmallMipsUseLegalCopyFootprints"));
}

TEST(DX12Validation, RenderContextSubmitsTrackedGraphicsFrameWithoutSurface)
{
    RenderContextConfig config;
    config.backendType = RHIBackendType::DX12;
    config.enableValidation = false;
    config.allowSoftwareAdapter = RVX::Test::NativeAllowsSoftwareAdapter();
    config.frameBuffering = 2;
    config.appName = "DX12RenderContextValidation";

    RenderContext context;
    if (!context.Initialize(config))
    {
        GTEST_SKIP() << "DX12 RenderContext is not available";
    }
    const uint32 frameSlot = context.GetFrameIndex();
    ASSERT_TRUE(context.BeginFrame());
    const GPUCompletionPoint submittedPoint = context.EndFrame();

    EXPECT_EQ(submittedPoint.domain, GPUQueueDomain::Graphics);
    EXPECT_GT(submittedPoint.value, 0u);
    ASSERT_NE(context.GetFrameSynchronizer(), nullptr);
    EXPECT_EQ(context.GetFrameSynchronizer()->GetFrameCompletionPoint(frameSlot),
              submittedPoint);

    context.WaitIdle();
    EXPECT_TRUE(context.GetFrameSynchronizer()->IsFrameComplete(frameSlot));
    context.Shutdown();
}

TEST(DX12Validation, RenderContextFramesQueueDagWithRecordingGraphicsGateway)
{
    RenderContextConfig config;
    config.backendType = RHIBackendType::DX12;
    config.enableValidation = true;
    config.allowSoftwareAdapter = RVX::Test::NativeAllowsSoftwareAdapter();
    config.frameBuffering = 2;
    config.appName = "DX12RenderContextQueueGatewayValidation";

    RenderContext context;
    if (!context.Initialize(config))
    {
        GTEST_SKIP() << "DX12 RenderContext is not available";
    }
    ASSERT_TRUE(
        context.GetDevice()->GetCapabilities().supportsQueueSubmissionPlan);
    RHICommandContextRef computeContext =
        context.GetDevice()->CreateCommandContext(
            RHICommandQueueType::Compute);
    RHICommandContextRef graphTerminalContext =
        context.GetDevice()->CreateCommandContext(
            RHICommandQueueType::Graphics);
    ASSERT_NE(computeContext.Get(), nullptr);
    ASSERT_NE(graphTerminalContext.Get(), nullptr);
    computeContext->Reset();
    computeContext->Begin();
    computeContext->SetMarker("QueueGatewayCompute");
    computeContext->End();
    graphTerminalContext->Reset();
    graphTerminalContext->Begin();
    graphTerminalContext->SetMarker("QueueGatewayGraphTerminal");
    graphTerminalContext->End();

    RHIQueueSubmissionPlan plan;
    plan.batches.push_back(
        {RHICommandQueueType::Compute, {computeContext.Get()}, {}});
    plan.batches.push_back(
        {RHICommandQueueType::Graphics,
         {graphTerminalContext.Get()},
         {0u}});
    plan.terminalGraphicsBatchIndex = 1u;
    ASSERT_TRUE(ValidateRHIQueueSubmissionPlan(plan));

    RHIBufferDesc bufferDesc;
    bufferDesc.size = 256u;
    bufferDesc.usage = RHIBufferUsage::CopyDst;
    bufferDesc.memoryType = RHIMemoryType::Default;
    bufferDesc.debugName = "DX12QueueGatewayBarrierBuffer";
    RHIBufferRef barrierBuffer = context.GetDevice()->CreateBuffer(bufferDesc);
    ASSERT_NE(barrierBuffer.Get(), nullptr);

    ASSERT_TRUE(context.BeginFrame());
    RHICommandContext* graphicsPrelude = context.GetGraphicsContext();
    ASSERT_NE(graphicsPrelude, nullptr);
    std::vector<RHICommandContextRef> ownedContexts;
    ownedContexts.push_back(std::move(computeContext));
    ownedContexts.push_back(std::move(graphTerminalContext));
    size_t plannedContextCount = 0;
    for (const RHIQueueSubmissionBatch& batch : plan.batches)
    {
        plannedContextCount += batch.contexts.size();
    }
    ASSERT_EQ(ownedContexts.size(), plannedContextCount);
    for (const RHIQueueSubmissionBatch& batch : plan.batches)
    {
        for (RHICommandContext* plannedContext : batch.contexts)
        {
            const bool owned = std::any_of(
                ownedContexts.begin(),
                ownedContexts.end(),
                [plannedContext](const RHICommandContextRef& context)
                {
                    return context.Get() == plannedContext;
                });
            ASSERT_TRUE(owned);
        }
    }
    ASSERT_TRUE(context.AdoptQueueSubmission(std::move(plan),
                                             std::move(ownedContexts)));

    RHICommandContext* graphicsGateway = context.GetGraphicsContext();
    ASSERT_NE(graphicsGateway, nullptr);
    EXPECT_NE(graphicsGateway, graphicsPrelude);
    EXPECT_EQ(graphicsGateway->GetQueueType(),
              RHICommandQueueType::Graphics);
    graphicsGateway->BufferBarrier(barrierBuffer.Get(),
                                   RHIResourceState::Common,
                                   RHIResourceState::CopyDest);
    graphicsGateway->BufferBarrier(barrierBuffer.Get(),
                                   RHIResourceState::CopyDest,
                                   RHIResourceState::Common);

    const GPUCompletionPoint submittedPoint = context.EndFrame();
    EXPECT_EQ(submittedPoint.domain, GPUQueueDomain::Graphics);
    EXPECT_GT(submittedPoint.value, 0u);
    context.WaitIdle();
    EXPECT_EQ(context.GetDevice()->QueryRuntimeStatus(),
              RHIDeviceRuntimeStatus::Ready);
    barrierBuffer.Reset();
    context.Shutdown();
}

TEST(DX12Validation, DescriptorAndBarrierCapabilities)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);

    const RHICapabilities& caps = device->GetCapabilities();
    EXPECT_TRUE(caps.supportsDescriptorSets);
    EXPECT_TRUE(caps.supportsDynamicDescriptorOffsets);
    EXPECT_GE(caps.maxDescriptorSets, 4u);
    EXPECT_TRUE(caps.supportsExplicitResourceBarriers);
    EXPECT_TRUE(caps.supportsExplicitAliasingBarriers);
    EXPECT_FALSE(caps.emulatesResourceBarriers);
    EXPECT_TRUE(caps.supportsSplitBarrier);
}

TEST(DX12Validation, DescriptorValidationRejectsInvalidInputs)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);

    RHIDescriptorSetLayoutDesc duplicateLayout;
    duplicateLayout.AddBinding(0, RHIBindingType::UniformBuffer);
    duplicateLayout.AddBinding(0, RHIBindingType::SampledTexture);
    EXPECT_EQ(device->CreateDescriptorSetLayout(duplicateLayout).Get(), nullptr);

    RHIDescriptorSetDesc nullSetDesc;
    EXPECT_EQ(device->CreateDescriptorSet(nullSetDesc).Get(), nullptr);

    RHIDescriptorSetLayoutDesc validLayoutDesc;
    validLayoutDesc.AddBinding(0, RHIBindingType::UniformBuffer);
    auto layout = device->CreateDescriptorSetLayout(validLayoutDesc);
    ASSERT_NE(nullptr, layout.Get());

    RHIPipelineLayoutDesc invalidPipelineLayout;
    invalidPipelineLayout.setLayouts.push_back(nullptr);
    EXPECT_EQ(device->CreatePipelineLayout(invalidPipelineLayout).Get(), nullptr);

    RHIDescriptorSetDesc validSetDesc;
    RHIBufferDesc bufferDesc;
    bufferDesc.SetSize(256)
        .SetUsage(RHIBufferUsage::Constant)
        .SetMemoryType(RHIMemoryType::Upload);
    auto buffer = device->CreateBuffer(bufferDesc);
    ASSERT_NE(nullptr, buffer.Get());
    validSetDesc.SetLayout(layout.Get()).BindBuffer(0, buffer.Get(), 0, 256);
    auto set = device->CreateDescriptorSet(validSetDesc);
    ASSERT_NE(nullptr, set.Get());
    EXPECT_TRUE(set->Update({}));

    RHIDescriptorBinding unknownBinding;
    unknownBinding.binding = 99;
    EXPECT_FALSE(set->Update(std::vector<RHIDescriptorBinding>{unknownBinding}));

    RHIDescriptorBinding nullBufferBinding;
    nullBufferBinding.binding = 0;
    EXPECT_FALSE(set->Update(std::vector<RHIDescriptorBinding>{nullBufferBinding}));
}

TEST(DX12Validation, SubmitReturnsMonotonicFenceValues)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);

    auto fence = device->CreateFence(0);
    ASSERT_NE(nullptr, fence.Get());

    auto firstContext = device->CreateCommandContext(RHICommandQueueType::Graphics);
    ASSERT_NE(nullptr, firstContext.Get());
    firstContext->Begin();
    firstContext->End();
    uint64 firstValue = device->SubmitCommandContext(firstContext.Get(), fence.Get());

    auto secondContext = device->CreateCommandContext(RHICommandQueueType::Graphics);
    ASSERT_NE(nullptr, secondContext.Get());
    secondContext->Begin();
    secondContext->End();
    uint64 secondValue = device->SubmitCommandContext(secondContext.Get(), fence.Get());

    EXPECT_NE(firstValue, 0u);
    EXPECT_GT(secondValue, firstValue);

    device->WaitForFence(fence.Get(), secondValue);
    EXPECT_GE(fence->GetCompletedValue(), secondValue);
}

TEST(DX12Validation, BarrierNoWorkInputsAreSafe)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);

    auto ctx = device->CreateCommandContext(RHICommandQueueType::Graphics);
    ASSERT_NE(nullptr, ctx.Get());
    ctx->Begin();

    ctx->BufferBarrier({nullptr, RHIResourceState::Common, RHIResourceState::CopyDest});
    ctx->TextureBarrier({nullptr, RHIResourceState::Common, RHIResourceState::RenderTarget});

    RHIBufferDesc bufferDesc;
    bufferDesc.size = 256;
    bufferDesc.usage = RHIBufferUsage::Structured | RHIBufferUsage::UnorderedAccess;
    bufferDesc.memoryType = RHIMemoryType::Default;
    bufferDesc.stride = sizeof(float);
    auto buffer = device->CreateBuffer(bufferDesc);
    ASSERT_NE(nullptr, buffer.Get());
    ctx->BufferBarrier({buffer.Get(), RHIResourceState::Common, RHIResourceState::Common});
    ctx->BeginBarrier({buffer.Get(), RHIResourceState::Common, RHIResourceState::Common});
    ctx->EndBarrier({buffer.Get(), RHIResourceState::Common, RHIResourceState::Common});
    const RHIAccessSnapshot unorderedAccess = MakeRHIAccessSnapshot(
        RHIResourceState::UnorderedAccess,
        RHIShaderStage::Compute,
        GPUQueueDomain::Graphics,
        RHIContentValidity::Valid);
    ctx->BufferBarrier(buffer.Get(),
                       RHIResourceState::Common,
                       RHIResourceState::UnorderedAccess);
    ctx->BufferBarrier(MakeRHIBufferBarrier(
        buffer.Get(), unorderedAccess, unorderedAccess));

    ctx->End();
    EXPECT_EQ(device->SubmitCommandContext(ctx.Get(), nullptr), 0u);
    device->WaitIdle();
}

TEST(DX12Validation, IndirectRawValidationIsFailClosedAndPreservesZeroStrideCompatibility)
{
    const uint32 indexedStride =
        GetDX12IndirectCommandStride(RHIIndirectCommandSemantic::DrawIndexed);
    EXPECT_EQ(sizeof(IndirectDrawIndexedCommand), indexedStride);
    EXPECT_EQ(indexedStride,
              NormalizeDX12IndirectCommandStride(
                  RHIIndirectCommandSemantic::DrawIndexed, 0));

    RHIBufferDesc validDesc;
    validDesc.size = static_cast<uint64>(indexedStride) * 2u;
    validDesc.usage = RHIBufferUsage::IndirectArgs;
    IndirectValidationBuffer validBuffer(validDesc);

    EXPECT_EQ(DX12IndirectValidationCode::Success,
              ValidateDX12IndirectArgumentRange(
                  nullptr,
                  0,
                  0,
                  0,
                  RHIIndirectCommandSemantic::DrawIndexed).code);
    EXPECT_EQ(DX12IndirectValidationCode::Success,
              ValidateDX12IndirectArgumentRange(
                  &validBuffer,
                  0,
                  2,
                  indexedStride,
                  RHIIndirectCommandSemantic::DrawIndexed).code);
    EXPECT_EQ(DX12IndirectValidationCode::MissingArgumentBuffer,
              ValidateDX12IndirectArgumentRange(
                  nullptr,
                  0,
                  1,
                  indexedStride,
                  RHIIndirectCommandSemantic::DrawIndexed).code);

    RHIBufferDesc wrongUsageDesc = validDesc;
    wrongUsageDesc.usage = RHIBufferUsage::Structured;
    IndirectValidationBuffer wrongUsageBuffer(wrongUsageDesc);
    EXPECT_EQ(DX12IndirectValidationCode::ArgumentUsageMissing,
              ValidateDX12IndirectArgumentRange(
                  &wrongUsageBuffer,
                  0,
                  1,
                  indexedStride,
                  RHIIndirectCommandSemantic::DrawIndexed).code);
    EXPECT_EQ(DX12IndirectValidationCode::ArgumentOffsetMisaligned,
              ValidateDX12IndirectArgumentRange(
                  &validBuffer,
                  2,
                  1,
                  indexedStride,
                  RHIIndirectCommandSemantic::DrawIndexed).code);
    EXPECT_EQ(DX12IndirectValidationCode::CommandStrideInvalid,
              ValidateDX12IndirectArgumentRange(
                  &validBuffer,
                  0,
                  1,
                  indexedStride + 4u,
                  RHIIndirectCommandSemantic::DrawIndexed).code);
    EXPECT_EQ(DX12IndirectValidationCode::ArgumentRangeOutOfBounds,
              ValidateDX12IndirectArgumentRange(
                  &validBuffer,
                  indexedStride,
                  2,
                  indexedStride,
                  RHIIndirectCommandSemantic::DrawIndexed).code);
    EXPECT_EQ(DX12IndirectValidationCode::ArgumentRangeOverflow,
              ValidateDX12IndirectArgumentRange(
                  &validBuffer,
                  std::numeric_limits<uint64>::max() - 3u,
                  1,
                  indexedStride,
                  RHIIndirectCommandSemantic::DrawIndexed).code);

    RHIBufferDesc countDesc;
    countDesc.size = sizeof(uint32);
    countDesc.usage = RHIBufferUsage::IndirectArgs;
    IndirectValidationBuffer countBuffer(countDesc);
    EXPECT_EQ(DX12IndirectValidationCode::Success,
              ValidateDX12IndirectCountRange(&countBuffer, 0).code);
    EXPECT_EQ(DX12IndirectValidationCode::MissingCountBuffer,
              ValidateDX12IndirectCountRange(nullptr, 0).code);
    EXPECT_EQ(DX12IndirectValidationCode::CountOffsetMisaligned,
              ValidateDX12IndirectCountRange(&countBuffer, 2).code);
    EXPECT_EQ(DX12IndirectValidationCode::CountRangeOutOfBounds,
              ValidateDX12IndirectCountRange(&countBuffer, sizeof(uint32)).code);
    EXPECT_EQ(DX12IndirectValidationCode::CountRangeOverflow,
              ValidateDX12IndirectCountRange(
                  &countBuffer,
                  std::numeric_limits<uint64>::max() - 3u).code);

    const RHIIndirectCommandLayout standardLayout{
        RHIIndirectCommandSemantic::DrawIndexed,
        indexedStride,
        RHIIndirectCommandStateInvalidation::None};
    EXPECT_EQ(DX12IndirectValidationCode::Success,
              ValidateDX12IndirectCommandLayout(standardLayout).code);
    RHIIndirectCommandLayout rootInvalidatingLayout = standardLayout;
    rootInvalidatingLayout.stateInvalidation =
        RHIIndirectCommandStateInvalidation::RootConstants;
    EXPECT_EQ(DX12IndirectValidationCode::StateInvalidationUnsupported,
              ValidateDX12IndirectCommandLayout(rootInvalidatingLayout).code);

    RHICapabilities capabilities;
    capabilities.indexedIndirectExecution.supportsFixedCount = true;
    capabilities.indexedIndirectExecution.supportsCountBuffer = false;
    capabilities.indexedIndirectExecution.supportsFirstInstance = true;
    capabilities.indexedIndirectExecution.requiresExactCommandStride = true;
    capabilities.indexedIndirectExecution.indexedCommandSize = indexedStride;
    capabilities.indexedIndirectExecution.minCommandStride = indexedStride;
    capabilities.indexedIndirectExecution.commandStrideAlignment = 4;
    capabilities.indexedIndirectExecution.argumentOffsetAlignment = 4;
    capabilities.indexedIndirectExecution.countOffsetAlignment = 4;
    capabilities.indexedIndirectExecution.maxDrawCount = 1;
    capabilities.indexedIndirectExecution.countValueSize = sizeof(uint32);

    RHIIndexedIndirectExecutionDesc execution;
    execution.argumentBuffer = &validBuffer;
    execution.commandStride = indexedStride;
    execution.maxDrawCount = 2;
    EXPECT_EQ(RHIIndexedIndirectExecutionValidationCode::DrawCountExceedsCapability,
              ValidateRHIIndexedIndirectExecutionDesc(capabilities, execution).code);
    execution.mode = RHIIndirectExecutionMode::CountBuffer;
    execution.countBuffer = &countBuffer;
    execution.maxDrawCount = 1;
    EXPECT_EQ(RHIIndexedIndirectExecutionValidationCode::CapabilityUnsupported,
              ValidateRHIIndexedIndirectExecutionDesc(capabilities, execution).code);
}

TEST(DX12Validation, IndexedIndirectZeroCountExecutesNoDraw)
{
    const NativeIndexedIndirectReadback readback = ExecuteNativeIndexedIndirectScenario(
        0u,
        3u,
        "IndexedIndirectZeroCountExecutesNoDraw");
    ASSERT_TRUE(readback.completed);

    EXPECT_FALSE(IsNativeIndirectRegionRed(readback, 16u, 16u));
    EXPECT_FALSE(IsNativeIndirectRegionRed(readback, 48u, 16u));
    EXPECT_FALSE(IsNativeIndirectRegionRed(readback, 80u, 16u));
}

TEST(DX12Validation, IndexedIndirectMaximumCountStaysWithinValidatedRanges)
{
    const NativeIndexedIndirectReadback readback = ExecuteNativeIndexedIndirectScenario(
        3u,
        2u,
        "IndexedIndirectMaximumCountStaysWithinValidatedRanges");
    ASSERT_TRUE(readback.completed);

    EXPECT_TRUE(IsNativeIndirectRegionRed(readback, 16u, 16u));
    EXPECT_TRUE(IsNativeIndirectRegionRed(readback, 48u, 16u));
    EXPECT_FALSE(IsNativeIndirectRegionRed(readback, 80u, 16u));
}

TEST(DX12Validation,
     NativeBackCullMirroringAndNoCullFrontFaceProduceExpectedPixels)
{
    // D3D12's rasterizer identifies the engine's CCW object-space mesh data
    // as RHI counter-clockwise, despite its top-left viewport coordinates.
    // A negative world determinant reverses that state. The no-cull cases
    // additionally prove that SV_IsFrontFace follows the same policy for
    // double-sided surface lighting.
    const NativeCullRasterReadback canonicalBack = ExecuteNativeCullRasterScenario(
        RHIFrontFace::CounterClockwise,
        RHICullMode::Back,
        false,
        "DX12CanonicalBackCull");
    ASSERT_TRUE(canonicalBack.completed);
    EXPECT_TRUE(IsNativeCullRasterGreen(canonicalBack))
        << "canonical RGBA=(" << static_cast<uint32>(canonicalBack.centerPixel[0])
        << ", " << static_cast<uint32>(canonicalBack.centerPixel[1])
        << ", " << static_cast<uint32>(canonicalBack.centerPixel[2])
        << ", " << static_cast<uint32>(canonicalBack.centerPixel[3]) << ")";

    const NativeCullRasterReadback mirroredBack = ExecuteNativeCullRasterScenario(
        RHIFrontFace::Clockwise,
        RHICullMode::Back,
        true,
        "DX12MirroredBackCull");
    ASSERT_TRUE(mirroredBack.completed);
    EXPECT_TRUE(IsNativeCullRasterGreen(mirroredBack))
        << "mirrored RGBA=(" << static_cast<uint32>(mirroredBack.centerPixel[0])
        << ", " << static_cast<uint32>(mirroredBack.centerPixel[1])
        << ", " << static_cast<uint32>(mirroredBack.centerPixel[2])
        << ", " << static_cast<uint32>(mirroredBack.centerPixel[3]) << ")";

    const NativeCullRasterReadback noCullFront = ExecuteNativeCullRasterScenario(
        RHIFrontFace::CounterClockwise,
        RHICullMode::None,
        false,
        "DX12NoCullFrontFace");
    ASSERT_TRUE(noCullFront.completed);
    EXPECT_TRUE(IsNativeCullRasterGreen(noCullFront))
        << "no-cull front RGBA=(" << static_cast<uint32>(noCullFront.centerPixel[0])
        << ", " << static_cast<uint32>(noCullFront.centerPixel[1])
        << ", " << static_cast<uint32>(noCullFront.centerPixel[2])
        << ", " << static_cast<uint32>(noCullFront.centerPixel[3]) << ")";

    const NativeCullRasterReadback noCullBack = ExecuteNativeCullRasterScenario(
        RHIFrontFace::CounterClockwise,
        RHICullMode::None,
        true,
        "DX12NoCullBackFace");
    ASSERT_TRUE(noCullBack.completed);
    EXPECT_TRUE(IsNativeCullRasterRed(noCullBack))
        << "no-cull back RGBA=(" << static_cast<uint32>(noCullBack.centerPixel[0])
        << ", " << static_cast<uint32>(noCullBack.centerPixel[1])
        << ", " << static_cast<uint32>(noCullBack.centerPixel[2])
        << ", " << static_cast<uint32>(noCullBack.centerPixel[3]) << ")";
}

TEST(DX12Validation, NativeMaterialConstantReconstructionCopiesEveryField)
{
    const auto correct = ExecuteNativeSurfaceAlphaMaskScenario(
        "DefaultLit.hlsl", "PSMaterialCopyProbe", false, "DX12MaterialCopy");
    const auto missing = ExecuteNativeSurfaceAlphaMaskScenario(
        "DefaultLit.hlsl", "PSMaterialCopyMissingFieldProbe", false, "DX12MaterialCopyMissing");
    ASSERT_TRUE(correct.completed);
    ASSERT_TRUE(missing.completed);
    EXPECT_EQ(correct.centerPixel, (std::array<uint8, 4>{255, 255, 255, 255}));
    EXPECT_EQ(missing.centerPixel, (std::array<uint8, 4>{0, 255, 0, 255}));
}

TEST(DX12Validation,
     NativeSurfaceMaterialAlphaSilhouetteMatchesMainDepthShadowAndVelocityConsumers)
{
    const NativeSurfaceAlphaMaskReadback main = ExecuteNativeSurfaceAlphaMaskScenario(
        "DefaultLit.hlsl", "PSMain", true, "DX12SurfaceAlphaMain");
    const NativeSurfaceAlphaMaskReadback depth = ExecuteNativeSurfaceAlphaMaskScenario(
        "DepthOnly.hlsl", "PSMainMasked", true, "DX12SurfaceAlphaDepth");
    const NativeSurfaceAlphaMaskReadback shadow = ExecuteNativeSurfaceAlphaMaskScenario(
        "DepthOnly.hlsl", "PSMainMasked", true, "DX12SurfaceAlphaShadow");
    const NativeSurfaceAlphaMaskReadback velocity = ExecuteNativeSurfaceAlphaMaskScenario(
        "ObjectVelocity.hlsl", "PSMainMasked", true, "DX12SurfaceAlphaVelocity");
    const NativeSurfaceAlphaMaskReadback uv0Control = ExecuteNativeSurfaceAlphaMaskScenario(
        "DefaultLit.hlsl", "PSMain", false, "DX12SurfaceAlphaUV0Control");

    ASSERT_TRUE(main.completed);
    ASSERT_TRUE(depth.completed);
    ASSERT_TRUE(shadow.completed);
    ASSERT_TRUE(velocity.completed);
    ASSERT_TRUE(uv0Control.completed);

    EXPECT_EQ(main.coverage, depth.coverage);
    EXPECT_EQ(main.coverage, shadow.coverage);
    EXPECT_EQ(main.coverage, velocity.coverage);

    const uint32 coveredPixelCount = static_cast<uint32>(std::count(
        main.coverage.begin(), main.coverage.end(), static_cast<uint8>(1u)));
    EXPECT_GT(coveredPixelCount, NativeSurfaceAlphaMaskReadback::Extent);
    EXPECT_LT(coveredPixelCount,
              NativeSurfaceAlphaMaskReadback::Extent *
                  (NativeSurfaceAlphaMaskReadback::Extent - 1u));
    EXPECT_NE(main.coverage, uv0Control.coverage)
        << "UV1 plus the non-trivial material transform must affect the native silhouette";
}

TEST(DX12Validation,
     NativeThinTransmissionExecutesSceneColorBeerLambertAndReactiveMask)
{
    const NativeSurfaceAlphaMaskReadback thin = ExecuteNativeSurfaceAlphaMaskScenario(
        "DefaultLit.hlsl",
        "PSForwardTranslucencyGuarded",
        false,
        "DX12ThinTransmissionForward",
        false,
        {1.0f, 0.0f, 0.0f, 1.0f},
        true);

    ASSERT_TRUE(thin.completed);
    const uint32 coveredPixels = static_cast<uint32>(std::count(
        thin.coverage.begin(), thin.coverage.end(), static_cast<uint8>(1u)));
    EXPECT_GT(coveredPixels, NativeSurfaceAlphaMaskReadback::Extent);
    EXPECT_GT(thin.centerPixel[0], 32u)
        << "ThinTransmission must not discard before sampling the opaque scene pyramid";
    EXPECT_LT(thin.centerPixel[0], 240u)
        << "Beer-Lambert attenuation must alter the white scene-color pyramid input";
    EXPECT_GT(thin.reactiveCenter, 200u)
        << "PSForwardTranslucencyGuarded must write the reactive-mask MRT";
}

TEST(DX12Validation,
     NativeDefaultLitAuthoredTangentsDriveNormalMapLighting)
{
    // CPU reference for the test normal (+X, 0, +Z) under a (+X, 0, +Z)
    // light: an authored +X tangent must strongly face the light, while an
    // authored +Y tangent maps the same sample to +Y/+Z and must not. The
    // production DefaultLit::PSMain performs the actual TBN construction.
    constexpr float kNormalZ = 0.2549f;
    constexpr float kLightZ = 0.1961f;
    const float expectedTangentX =
        (1.0f + kNormalZ * kLightZ) /
        std::sqrt((1.0f + kNormalZ * kNormalZ) * (1.0f + kLightZ * kLightZ));
    const float expectedTangentY =
        (kNormalZ * kLightZ) /
        std::sqrt((1.0f + kNormalZ * kNormalZ) * (1.0f + kLightZ * kLightZ));
    ASSERT_GT(expectedTangentX, expectedTangentY + 0.8f);

    const NativeSurfaceAlphaMaskReadback tangentX =
        ExecuteNativeSurfaceAlphaMaskScenario(
            "DefaultLit.hlsl", "PSMain", false,
            "DX12DefaultLitAuthoredTangentX", true,
            {1.0f, 0.0f, 0.0f, 1.0f});
    const NativeSurfaceAlphaMaskReadback tangentY =
        ExecuteNativeSurfaceAlphaMaskScenario(
            "DefaultLit.hlsl", "PSMain", false,
            "DX12DefaultLitAuthoredTangentY", true,
            {0.0f, 1.0f, 0.0f, 1.0f});

    ASSERT_TRUE(tangentX.completed);
    ASSERT_TRUE(tangentY.completed);
    // A flat or derivative-reconstructed normal would make the two draws
    // nearly identical. The measured production output must follow the CPU
    // reference's authored-basis ordering by a visible margin.
    EXPECT_GT(tangentX.centerPixel[0], tangentY.centerPixel[0] + 24u);
    EXPECT_GT(tangentX.centerPixel[1], tangentY.centerPixel[1] + 24u);
    EXPECT_GT(tangentX.centerPixel[2], tangentY.centerPixel[2] + 24u);
}

TEST(DX12Validation, NativeDefaultLitDecodesBC5NormalsAndPreservesRGB)
{
    const NativeNormalMapReadbackCase cases[] = {
        {{128u, 128u, 0u}, RHIFormat::BC5_UNORM},
        {{204u, 128u, 0u}, RHIFormat::BC5_UNORM},
        {{204u, 128u, 0u}, RHIFormat::BC5_UNORM, true},
        {{255u, 128u, 0u}, RHIFormat::BC5_UNORM, false, 0.0f},
        {{204u, 128u, 160u}, RHIFormat::RGBA8_UNORM},
    };
    for (const auto& sample : cases)
    {
        SCOPED_TRACE(::testing::Message() << "sample X="
                     << static_cast<unsigned>(sample.texel[0])
                     << ", clearcoat=" << sample.clearcoat
                     << ", strength=" << sample.normalScale
                     << ", format=" << static_cast<unsigned>(sample.format));
        const auto result = ExecuteNativeSurfaceAlphaMaskScenario(
            "DefaultLit.hlsl", "PSReadSurfaceNormal", false,
            "DX12DefaultLitNormalReadback", true, {1.0f, 0.0f, 0.0f, 1.0f}, false, &sample);
        ASSERT_TRUE(result.completed);
        if (sample.normalScale == 0.0f)
        {
            EXPECT_NEAR(result.centerPixel[0], 128.0f, 2.0f);
            EXPECT_NEAR(result.centerPixel[1], 128.0f, 2.0f);
            EXPECT_NEAR(result.centerPixel[2], 255.0f, 2.0f);
            EXPECT_EQ(result.centerPixel[3], 255u);
            continue;
        }
        const float x = static_cast<float>(sample.texel[0]) / 127.5f - 1.0f;
        const float y = static_cast<float>(sample.texel[1]) / 127.5f - 1.0f;
        const float z = sample.format == RHIFormat::BC5_UNORM
            ? std::sqrt(1.0f - x * x - y * y)
            : static_cast<float>(sample.texel[2]) / 127.5f - 1.0f;
        const float length = std::sqrt(x * x + y * y + z * z);
        EXPECT_NEAR(result.centerPixel[0], 127.5f * (1.0f + x / length), 2.0f);
        EXPECT_NEAR(result.centerPixel[1], 127.5f * (1.0f + y / length), 2.0f);
        EXPECT_NEAR(result.centerPixel[2], 127.5f * (1.0f + z / length), 2.0f);
        EXPECT_EQ(result.centerPixel[3], 255u);
    }
}

TEST(DX12Validation, NativeShadowQualitySoftensPenumbraAndFiltersSpecular)
{
    const auto result = ExecuteNativeSurfaceAlphaMaskScenario(
        "DefaultLit.hlsl", "PSReadShadowQualityMath", false, "DX12ShadowQualityMath");
    ASSERT_TRUE(result.completed);
    EXPECT_NEAR(result.centerPixel[0], 255.0f * 0.0005f / 0.012f, 2.0f);
    EXPECT_NEAR(result.centerPixel[1], 255.0f * 0.005f / 0.012f, 2.0f);
    EXPECT_NEAR(result.centerPixel[2],
                255.0f * std::sqrt(std::sqrt(0.0016f + 0.02f)), 2.0f);
    EXPECT_EQ(result.centerPixel[3], 255u);
}

TEST(DX12Validation, NativeDiffuseIBLIrradianceMatchesLambertReference)
{
    constexpr const char* gateName = "NativeDiffuseIBLIrradianceMatchesLambertReference";
    RHIDeviceDesc deviceDesc;
    deviceDesc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, deviceDesc);
    ASSERT_TRUE(device) << "Diffuse IBL native validation requires a DX12 device";
    ASSERT_TRUE(RVX::Test::NativeAllowsSoftwareAdapter() ||
        RVX::Test::IsHardwareGpuDevice(device));
    auto* dx12Device = dynamic_cast<DX12Device*>(device.get());
    ASSERT_NE(dx12Device, nullptr);
    ASSERT_TRUE(ClearDX12InfoQueue(*dx12Device, gateName));
    const auto shaderDirectory = FindRenderShaderDirectory();
    ASSERT_FALSE(shaderDirectory.empty());

    RVX::Test::ValidateDiffuseIrradianceNative(*device, shaderDirectory);

    EXPECT_TRUE(VerifyDX12InfoQueueClean(*dx12Device, gateName));
}

TEST(DX12Validation, NativeIndirectRadianceFilterPreservesMaterialEdges)
{
    constexpr const char* gateName="NativeIndirectRadianceFilterPreservesMaterialEdges";
    RHIDeviceDesc desc;desc.enableDebugLayer=true;
    auto device=RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12,desc);
    ASSERT_TRUE(device);
    auto* dx12=dynamic_cast<DX12Device*>(device.get());ASSERT_NE(dx12,nullptr);
    ASSERT_TRUE(ClearDX12InfoQueue(*dx12,gateName));
    RVX::Test::ValidateIndirectRadianceFilterNative(*device,FindRenderShaderDirectory());
    EXPECT_TRUE(VerifyDX12InfoQueueClean(*dx12,gateName));
}

TEST(DX12Validation, NativeRoughSSRSpatialResolvePreservesEdgesAndMisses)
{
    constexpr const char* gateName = "NativeRoughSSRSpatialResolvePreservesEdgesAndMisses";
    RHIDeviceDesc desc; desc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, desc);
    ASSERT_TRUE(device);
    ASSERT_TRUE(RVX::Test::NativeAllowsSoftwareAdapter() || RVX::Test::IsHardwareGpuDevice(device));
    auto* dx12 = dynamic_cast<DX12Device*>(device.get()); ASSERT_NE(dx12, nullptr);
    ASSERT_TRUE(ClearDX12InfoQueue(*dx12, gateName));
    const auto root = FindRenderShaderDirectory(); ASSERT_FALSE(root.empty());
    RVX::Test::ValidateSSRSpatialResolveNative(*device, root);
    EXPECT_TRUE(VerifyDX12InfoQueueClean(*dx12, gateName));
}

TEST(DX12Validation, NativeSceneMaterialTablesPreserveHighIndicesAndGenerations)
{
    RHIDeviceDesc desc;
    desc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, desc);
    ASSERT_TRUE(device);
    ASSERT_TRUE(RVX::Test::NativeAllowsSoftwareAdapter() ||
                RVX::Test::IsHardwareGpuDevice(device));
    auto* native = dynamic_cast<DX12Device*>(device.get());
    ASSERT_NE(native, nullptr);
    constexpr const char* gate = "NativeSceneMaterialTablesPreserveHighIndicesAndGenerations";
    ASSERT_TRUE(ClearDX12InfoQueue(*native, gate));
    if (!SupportsSceneGI(device->GetCapabilities()))
        GTEST_SKIP() << "Device cannot admit the full scene transport layout";
    RVX::Test::ValidateSceneMaterialTablesNative(*device);
    EXPECT_TRUE(VerifyDX12InfoQueueClean(*native, gate));
}

TEST(DX12Validation, NativeSceneGIHalfStoragePreservesLinearTransport)
{
    constexpr const char* gateName = "NativeSceneGIHalfStoragePreservesLinearTransport";
    RHIDeviceDesc desc;
    desc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, desc);
    ASSERT_TRUE(device);
    ASSERT_TRUE(RVX::Test::NativeAllowsSoftwareAdapter() ||
                RVX::Test::IsHardwareGpuDevice(device));
    auto* native = dynamic_cast<DX12Device*>(device.get());
    ASSERT_NE(native, nullptr);
    ASSERT_TRUE(ClearDX12InfoQueue(*native, gateName));
    const auto directory = FindRenderShaderDirectory();
    ASSERT_FALSE(directory.empty());
    RVX::Test::ValidateSceneGIStorageNative(*device, directory);
    device->WaitIdle();
    EXPECT_TRUE(VerifyDX12InfoQueueClean(*native, gateName));
    const auto validation = device->GetNativeValidationDiagnostics();
    ASSERT_TRUE(validation.available && validation.enabled && validation.readComplete);
    EXPECT_EQ(validation.errorCount, 0u);
    EXPECT_EQ(validation.warningCount, 0u);
    EXPECT_EQ(validation.corruptionCount, 0u);
}

TEST(DX12Validation, NativeSceneGIAdaptivePlanAndDecisions)
{
    constexpr const char* gate = "NativeSceneGIAdaptivePlanAndDecisions";
    RHIDeviceDesc desc;
    desc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, desc);
    ASSERT_TRUE(RVX::Test::IsHardwareGpuDevice(device));
    auto* native = dynamic_cast<DX12Device*>(device.get());
    ASSERT_NE(native, nullptr);
    ASSERT_TRUE(ClearDX12InfoQueue(*native, gate));
    RVX::Test::ValidateSceneGIAdaptiveNative(*device, FindRenderShaderDirectory());
    EXPECT_TRUE(VerifyDX12InfoQueueClean(*native, gate));
}

TEST(DX12Validation, NativeSceneGIGatherPlanAndResolve)
{
    constexpr const char* gate = "NativeSceneGIGatherPlanAndResolve";
    RHIDeviceDesc desc;
    desc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, desc);
    ASSERT_TRUE(RVX::Test::IsHardwareGpuDevice(device));
    auto* native = dynamic_cast<DX12Device*>(device.get());
    ASSERT_NE(native, nullptr);
    ASSERT_TRUE(ClearDX12InfoQueue(*native, gate));
    RVX::Test::ValidateSceneGIGatherNative(*device, FindRenderShaderDirectory());
    EXPECT_TRUE(VerifyDX12InfoQueueClean(*native, gate));
}

TEST(DX12Validation, NativeSceneGIProbePlanAndRecovery)
{
    constexpr const char* gate = "NativeSceneGIProbePlanAndRecovery";
    RHIDeviceDesc desc;
    desc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, desc);
    ASSERT_TRUE(device);
    ASSERT_TRUE(RVX::Test::NativeAllowsSoftwareAdapter() ||
                RVX::Test::IsHardwareGpuDevice(device));
    auto* native = dynamic_cast<DX12Device*>(device.get());
    ASSERT_NE(native, nullptr);
    ASSERT_TRUE(ClearDX12InfoQueue(*native, gate));
    const auto directory = FindRenderShaderDirectory();
    ASSERT_FALSE(directory.empty());
    RVX::Test::ValidateSceneGIProbeNative(*device, directory);
    device->WaitIdle();
    EXPECT_TRUE(VerifyDX12InfoQueueClean(*native, gate));
    const auto validation = device->GetNativeValidationDiagnostics();
    ASSERT_TRUE(validation.available && validation.enabled && validation.readComplete);
    EXPECT_EQ(validation.errorCount, 0u);
    EXPECT_EQ(validation.warningCount, 0u);
    EXPECT_EQ(validation.corruptionCount, 0u);
}

TEST(DX12Validation, NativeSceneGIScreenFirstHitAndFallback)
{
    constexpr const char* gate = "NativeSceneGIScreenFirstHitAndFallback";
    RHIDeviceDesc desc;
    desc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, desc);
    ASSERT_TRUE(RVX::Test::IsHardwareGpuDevice(device));
    auto* native = dynamic_cast<DX12Device*>(device.get());
    ASSERT_NE(native, nullptr);
    ASSERT_TRUE(ClearDX12InfoQueue(*native, gate));
    RVX::Test::ValidateSceneGIScreenRayNative(*device, FindRenderShaderDirectory());
    EXPECT_TRUE(VerifyDX12InfoQueueClean(*native, gate));
}

TEST(DX12Validation, NativeSceneGIRadianceCacheDiffuseTails)
{
    constexpr const char* gate = "NativeSceneGIRadianceCacheDiffuseTails";
    RHIDeviceDesc desc;
    desc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, desc);
    ASSERT_TRUE(RVX::Test::IsHardwareGpuDevice(device));
    auto* native = dynamic_cast<DX12Device*>(device.get());
    ASSERT_NE(native, nullptr);
    ASSERT_TRUE(ClearDX12InfoQueue(*native, gate));
    RVX::Test::ValidateSceneGIRadianceCacheNative(*device, FindRenderShaderDirectory());
    EXPECT_TRUE(VerifyDX12InfoQueueClean(*native, gate));
}

TEST(DX12Validation, NativeSceneGISurfaceCacheTriangleHistory)
{
    constexpr const char* gate = "NativeSceneGISurfaceCacheTriangleHistory";
    RHIDeviceDesc desc;
    desc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, desc);
    ASSERT_TRUE(RVX::Test::IsHardwareGpuDevice(device));
    auto* native = dynamic_cast<DX12Device*>(device.get());
    ASSERT_NE(native, nullptr);
    ASSERT_TRUE(ClearDX12InfoQueue(*native, gate));
    RVX::Test::ValidateSceneGISurfaceCacheNative(*device, FindRenderShaderDirectory());
    EXPECT_TRUE(VerifyDX12InfoQueueClean(*native, gate));
}

TEST(DX12Validation, NativeAmbientProjection)
{
    constexpr const char* gateName = "NativeAmbientProjection";
    RHIDeviceDesc desc;
    desc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, desc);
    ASSERT_TRUE(device);
    ASSERT_TRUE(RVX::Test::NativeAllowsSoftwareAdapter() ||
                RVX::Test::IsHardwareGpuDevice(device));
    auto* native = dynamic_cast<DX12Device*>(device.get());
    ASSERT_NE(native, nullptr);
    ASSERT_TRUE(ClearDX12InfoQueue(*native, gateName));
    const auto directory = FindRenderShaderDirectory();
    ASSERT_FALSE(directory.empty());
    RVX::Test::ValidateAmbientProjectionNative(*device, directory);
    device->WaitIdle();
    EXPECT_TRUE(VerifyDX12InfoQueueClean(*native, gateName));
    const auto validation = device->GetNativeValidationDiagnostics();
    ASSERT_TRUE(validation.available && validation.enabled && validation.readComplete);
    EXPECT_EQ(validation.errorCount, 0u);
    EXPECT_EQ(validation.warningCount, 0u);
    EXPECT_EQ(validation.corruptionCount, 0u);
}

TEST(DX12Validation, NativeCameraVelocityProjection)
{
    constexpr const char* gateName = "NativeCameraVelocityProjection";
    RHIDeviceDesc desc;
    desc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, desc);
    ASSERT_TRUE(device);
    ASSERT_TRUE(RVX::Test::NativeAllowsSoftwareAdapter() ||
                RVX::Test::IsHardwareGpuDevice(device));
    auto* native = dynamic_cast<DX12Device*>(device.get());
    ASSERT_NE(native, nullptr);
    ASSERT_TRUE(ClearDX12InfoQueue(*native, gateName));
    const auto directory = FindRenderShaderDirectory();
    ASSERT_FALSE(directory.empty());
    RVX::Test::ValidateCameraVelocityNative(*device, directory);
    device->WaitIdle();
    EXPECT_TRUE(VerifyDX12InfoQueueClean(*native, gateName));
    const auto validation = device->GetNativeValidationDiagnostics();
    ASSERT_TRUE(validation.available && validation.enabled && validation.readComplete);
    EXPECT_EQ(validation.errorCount, 0u);
    EXPECT_EQ(validation.warningCount, 0u);
    EXPECT_EQ(validation.corruptionCount, 0u);
}

TEST(DX12Validation, NativeSceneGITransportSelectionAndShadows)
{
    constexpr const char* gateName = "NativeSceneGITransportSelectionAndShadows";
    RHIDeviceDesc desc;
    desc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, desc);
    ASSERT_TRUE(device);
    ASSERT_TRUE(RVX::Test::NativeAllowsSoftwareAdapter() ||
                RVX::Test::IsHardwareGpuDevice(device));
    auto* native = dynamic_cast<DX12Device*>(device.get());
    ASSERT_NE(native, nullptr);
    ASSERT_TRUE(ClearDX12InfoQueue(*native, gateName));
    const auto directory = FindRenderShaderDirectory();
    ASSERT_FALSE(directory.empty());
    RVX::Test::ValidateSceneGITransportNative(*device, directory);
    device->WaitIdle();
    EXPECT_TRUE(VerifyDX12InfoQueueClean(*native, gateName));
    const auto validation = device->GetNativeValidationDiagnostics();
    ASSERT_TRUE(validation.available && validation.enabled && validation.readComplete);
    EXPECT_EQ(validation.errorCount, 0u);
    EXPECT_EQ(validation.warningCount, 0u);
    EXPECT_EQ(validation.corruptionCount, 0u);
}

TEST(DX12Validation, AShaderSeesOnlyTheBoundPartOfABuffer)
{
    RHIDeviceDesc desc;
    desc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, desc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);
    RVX::Test::ValidateBufferRangesNative(*device);
    device->WaitIdle();
    const auto validation = device->GetNativeValidationDiagnostics();
    ASSERT_TRUE(validation.available && validation.enabled && validation.readComplete);
    EXPECT_EQ(validation.errorCount, 0u);
}

TEST(DX12Validation, NativeSolidVolumeUsesMeasuredExits)
{
    constexpr const char* gateName = "NativeSolidVolumeUsesMeasuredExits";
    RHIDeviceDesc desc;
    desc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, desc);
    ASSERT_TRUE(device);
    ASSERT_TRUE(RVX::Test::NativeAllowsSoftwareAdapter() ||
                RVX::Test::IsHardwareGpuDevice(device));
    auto* native = dynamic_cast<DX12Device*>(device.get());
    ASSERT_NE(native, nullptr);
    ASSERT_TRUE(ClearDX12InfoQueue(*native, gateName));
    const auto directory = FindRenderShaderDirectory();
    ASSERT_FALSE(directory.empty());
    RVX::Test::ValidateSolidVolumeNative(*device, directory);
    device->WaitIdle();
    EXPECT_TRUE(VerifyDX12InfoQueueClean(*native, gateName));
    const auto validation = device->GetNativeValidationDiagnostics();
    ASSERT_TRUE(validation.available && validation.enabled && validation.readComplete);
    EXPECT_EQ(validation.errorCount, 0u);
    EXPECT_EQ(validation.warningCount, 0u);
    EXPECT_EQ(validation.corruptionCount, 0u);
}

TEST(DX12Validation, NativeSurfaceTransportPreservesEnergyAndAttenuation)
{
    constexpr const char* gateName = "NativeSurfaceTransportPreservesEnergyAndAttenuation";
    RHIDeviceDesc desc;
    desc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, desc);
    ASSERT_TRUE(device);
    ASSERT_TRUE(RVX::Test::NativeAllowsSoftwareAdapter() ||
                RVX::Test::IsHardwareGpuDevice(device));
    auto* native = dynamic_cast<DX12Device*>(device.get());
    ASSERT_NE(native, nullptr);
    ASSERT_TRUE(ClearDX12InfoQueue(*native, gateName));
    const auto directory = FindRenderShaderDirectory();
    ASSERT_FALSE(directory.empty());
    RVX::Test::ValidateSurfaceTransportNative(*device, directory);
    device->WaitIdle();
    EXPECT_TRUE(VerifyDX12InfoQueueClean(*native, gateName));
    const auto validation = device->GetNativeValidationDiagnostics();
    ASSERT_TRUE(validation.available && validation.enabled && validation.readComplete);
    EXPECT_EQ(validation.errorCount, 0u);
    EXPECT_EQ(validation.warningCount, 0u);
    EXPECT_EQ(validation.corruptionCount, 0u);
}

TEST(DX12Validation, NativeLayeredIndirectSpecularPreservesIndependentLobes)
{
    constexpr const char* gateName = "NativeLayeredIndirectSpecularPreservesIndependentLobes";
    RHIDeviceDesc deviceDesc;
    deviceDesc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, deviceDesc);
    ASSERT_TRUE(device) << "Layered specular validation requires a DX12 device";
    ASSERT_TRUE(RVX::Test::NativeAllowsSoftwareAdapter() ||
        RVX::Test::IsHardwareGpuDevice(device));
    auto* dx12Device = dynamic_cast<DX12Device*>(device.get());
    ASSERT_NE(dx12Device, nullptr);
    ASSERT_TRUE(ClearDX12InfoQueue(*dx12Device, gateName));
    const auto shaderDirectory = FindRenderShaderDirectory();
    ASSERT_FALSE(shaderDirectory.empty());

    RVX::Test::ValidateLayeredSpecularNative(*device, shaderDirectory);

    EXPECT_TRUE(VerifyDX12InfoQueueClean(*dx12Device, gateName));
    const auto validation = device->GetNativeValidationDiagnostics();
    ASSERT_TRUE(validation.available && validation.enabled && validation.readComplete);
    EXPECT_EQ(validation.errorCount, 0u);
    EXPECT_EQ(validation.warningCount, 0u);
    EXPECT_EQ(validation.corruptionCount, 0u);
}

TEST(DX12Validation,
     IndexedIndirectCountFirstInstanceRasterMatchesDirectInstanceInput)
{
    constexpr const char* kGateName =
        "IndexedIndirectCountFirstInstanceRasterMatchesDirectInstanceInput";
    constexpr uint32 kWidth = 64;
    constexpr uint32 kHeight = 32;
    constexpr uint32 kRowPitch = kWidth * 4;
    constexpr uint32 kFirstInstance = 2;

    RHIDeviceDesc deviceDesc;
    deviceDesc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);

    auto* dx12Device = dynamic_cast<DX12Device*>(device.get());
    ASSERT_NE(dx12Device, nullptr);
    ASSERT_NE(dx12Device->GetD3DDevice(), nullptr);
    ASSERT_TRUE(ClearDX12InfoQueue(*dx12Device, kGateName));

    const RHIIndexedIndirectExecutionCapabilities& indirectCapabilities =
        device->GetCapabilities().indexedIndirectExecution;
    ASSERT_TRUE(indirectCapabilities.supportsCountBuffer);
    ASSERT_TRUE(indirectCapabilities.supportsFirstInstance);
    ASSERT_GE(indirectCapabilities.maxDrawCount, 3u);

    constexpr const char* kVertexShaderSource = R"(
        struct VertexInput
        {
            uint instanceIndex : INSTANCEINDEX;
            uint instancePadding : INSTANCEPADDING;
            uint vertexId : SV_VertexID;
        };
        struct VertexOutput
        {
            float4 position : SV_Position;
            nointerpolation float4 color : TEXCOORD0;
        };
        VertexOutput VSMain(VertexInput input)
        {
            const float2 localPosition = input.vertexId == 0
                ? float2(-0.17, -0.28)
                : (input.vertexId == 1
                    ? float2(0.17, -0.28)
                    : float2(0.00, 0.28));
            VertexOutput output;
            if (input.instanceIndex == 2u)
            {
                output.position = float4(localPosition + float2(-0.45, 0.0),
                                         0.0,
                                         1.0);
                output.color = float4(1.0, 0.0, 0.0, 1.0);
            }
            else if (input.instanceIndex == 3u)
            {
                output.position = float4(localPosition + float2(0.45, 0.0),
                                         0.0,
                                         1.0);
                output.color = float4(0.0, 1.0, 0.0, 1.0);
            }
            else if (input.instanceIndex == 4u)
            {
                // This row belongs to the second command in both paths. Its
                // center pixel proves the indirect command stride selected the
                // intended second payload rather than an adjacent field.
                output.position = float4(localPosition, 0.0, 1.0);
                output.color = float4(0.0, 0.0, 1.0, 1.0);
            }
            else if (input.instanceIndex == 5u)
            {
                // This row belongs only to the third indirect command. A
                // correct count of two must never expose it.
                output.position = float4(localPosition + float2(0.0, 0.60),
                                         0.0,
                                         1.0);
                output.color = float4(1.0, 0.0, 1.0, 1.0);
            }
            else
            {
                // The two rows before firstInstance are deliberate sentinels.
                // A backend that ignores firstInstance therefore cannot paint
                // either required foreground sample below.
                output.position = float4(4.0, 4.0, 0.0, 1.0);
                output.color = float4(0.0, 0.0, 1.0, 1.0);
            }
            if (input.instancePadding != 0u)
            {
                // The fixture initializes this production-ABI padding to zero.
                // A non-zero value must be visibly wrong, so the compiler keeps
                // the second slot-6 attribute live and validates the full stride.
                output.position = float4(localPosition + float2(0.0, -0.60),
                                         0.0,
                                         1.0);
                output.color = float4(1.0, 1.0, 0.0, 1.0);
            }
            return output;
        }
    )";
    constexpr const char* kPixelShaderSource = R"(
        struct VertexOutput
        {
            float4 position : SV_Position;
            nointerpolation float4 color : TEXCOORD0;
        };
        float4 PSMain(VertexOutput input) : SV_Target0
        {
            return input.color * saturate(input.position.w);
        }
    )";

    RHIShaderRef vertexShader = CompileInlineDX12GraphicsShader(
        *device, RHIShaderStage::Vertex, "VSMain", kVertexShaderSource,
        "vs_6_0", "DX12FirstInstanceParityVS");
    RHIShaderRef pixelShader = CompileInlineDX12GraphicsShader(
        *device, RHIShaderStage::Pixel, "PSMain", kPixelShaderSource,
        "ps_6_0", "DX12FirstInstanceParityPS");
    ASSERT_NE(vertexShader.Get(), nullptr);
    ASSERT_NE(pixelShader.Get(), nullptr);

    RHIPipelineLayoutDesc layoutDesc;
    layoutDesc.debugName = "DX12FirstInstanceParityLayout";
    RHIPipelineLayoutRef pipelineLayout = device->CreatePipelineLayout(layoutDesc);
    ASSERT_NE(pipelineLayout.Get(), nullptr);

    RHIGraphicsPipelineDesc pipelineDesc;
    pipelineDesc.vertexShader = vertexShader.Get();
    pipelineDesc.pixelShader = pixelShader.Get();
    pipelineDesc.pipelineLayout = pipelineLayout.Get();
    pipelineDesc.inputLayout.AddElement("INSTANCEINDEX", RHIFormat::R32_UINT, 6);
    pipelineDesc.inputLayout.elements.back().alignedByteOffset =
        static_cast<uint32>(offsetof(GPUInstanceData, sourceIndex));
    pipelineDesc.inputLayout.elements.back().perInstance = true;
    pipelineDesc.inputLayout.elements.back().instanceDataStepRate = 1;
    // Keep the native vertex-input stride equal to the production ABI instead
    // of letting a lone sourceIndex element truncate it to 200 bytes.
    pipelineDesc.inputLayout.AddElement("INSTANCEPADDING", RHIFormat::R32_UINT, 6);
    pipelineDesc.inputLayout.elements.back().alignedByteOffset =
        static_cast<uint32>(offsetof(GPUInstanceData, padding) + sizeof(uint32));
    pipelineDesc.inputLayout.elements.back().perInstance = true;
    pipelineDesc.inputLayout.elements.back().instanceDataStepRate = 1;
    pipelineDesc.rasterizerState = RHIRasterizerState::NoCull();
    pipelineDesc.depthStencilState = RHIDepthStencilState::Disabled();
    pipelineDesc.numRenderTargets = 1;
    pipelineDesc.renderTargetFormats[0] = RHIFormat::RGBA8_UNORM;
    pipelineDesc.depthStencilFormat = RHIFormat::Unknown;
    pipelineDesc.primitiveTopology = RHIPrimitiveTopology::TriangleList;
    pipelineDesc.debugName = "DX12FirstInstanceParityPipeline";
    RHIPipelineRef pipeline = device->CreateGraphicsPipeline(pipelineDesc);
    ASSERT_NE(pipeline.Get(), nullptr);

    const std::array<uint32, 3> indices{0u, 1u, 2u};
    const std::array<GPUInstanceData, 6> instanceRows = []
    {
        std::array<GPUInstanceData, 6> rows{};
        rows[0].sourceIndex = 0xA11CE001u;
        rows[1].sourceIndex = 0xA11CE002u;
        rows[2].sourceIndex = 2u;
        rows[3].sourceIndex = 3u;
        rows[4].sourceIndex = 4u;
        rows[5].sourceIndex = 5u;
        return rows;
    }();
    RHIBufferRef indexBuffer = CreateUploadBufferWithData(
        *device, sizeof(indices), RHIBufferUsage::Index, sizeof(uint32),
        indices.data(), sizeof(indices), "DX12FirstInstanceParityIndices");
    RHIBufferRef instanceBuffer = CreateUploadBufferWithData(
        *device, sizeof(instanceRows), RHIBufferUsage::Vertex,
        sizeof(GPUInstanceData), instanceRows.data(), sizeof(instanceRows),
        "DX12FirstInstanceParityGPUInstanceData");

    struct IndirectArgumentPayload
    {
        uint32 prefix = 0u;
        IndirectDrawIndexedCommand command{3u, 2u, 0u, 0, kFirstInstance};
        IndirectDrawIndexedCommand visibleSentinel{3u, 1u, 0u, 0, 4u};
        IndirectDrawIndexedCommand overflowSentinel{3u, 1u, 0u, 0, 5u};
    };
    static_assert(offsetof(IndirectArgumentPayload, command) == sizeof(uint32));
    static_assert(offsetof(IndirectArgumentPayload, visibleSentinel) ==
                  sizeof(uint32) + sizeof(IndirectDrawIndexedCommand));
    static_assert(offsetof(IndirectArgumentPayload, overflowSentinel) ==
                  sizeof(uint32) + 2u * sizeof(IndirectDrawIndexedCommand));
    const IndirectArgumentPayload argumentPayload;
    // argumentOffset zero decodes indexCount = 0 from prefix, so it cannot
    // paint. countOffset = sizeof(uint32) selects the first two real commands;
    // ignoring it reaches overflowSentinel.
    const std::array<uint32, 2> countPayload{0u, 2u};
    RHIBufferRef argumentUpload = CreateUploadBufferWithData(
        *device, sizeof(argumentPayload), RHIBufferUsage::CopySrc,
        sizeof(IndirectDrawIndexedCommand), &argumentPayload,
        sizeof(argumentPayload), "DX12FirstInstanceParityArgumentUpload");
    RHIBufferRef countUpload = CreateUploadBufferWithData(
        *device, sizeof(countPayload), RHIBufferUsage::CopySrc, sizeof(uint32),
        countPayload.data(), sizeof(countPayload),
        "DX12FirstInstanceParityCountUpload");

    RHIBufferDesc argumentDesc;
    argumentDesc.size = sizeof(argumentPayload);
    argumentDesc.usage = RHIBufferUsage::IndirectArgs | RHIBufferUsage::CopyDst;
    argumentDesc.memoryType = RHIMemoryType::Default;
    argumentDesc.stride = sizeof(IndirectDrawIndexedCommand);
    argumentDesc.debugName = "DX12FirstInstanceParityArguments";
    RHIBufferRef argumentBuffer = device->CreateBuffer(argumentDesc);
    RHIBufferDesc countDesc;
    countDesc.size = sizeof(countPayload);
    countDesc.usage = RHIBufferUsage::IndirectArgs | RHIBufferUsage::CopyDst;
    countDesc.memoryType = RHIMemoryType::Default;
    countDesc.stride = sizeof(uint32);
    countDesc.debugName = "DX12FirstInstanceParityCount";
    RHIBufferRef countBuffer = device->CreateBuffer(countDesc);

    const auto createTarget = [device = device.get()](const char* name)
    {
        RHITextureDesc desc = RHITextureDesc::Texture2D(
            kWidth, kHeight, RHIFormat::RGBA8_UNORM,
            RHITextureUsage::RenderTarget | RHITextureUsage::CopySrc);
        desc.debugName = name;
        return device->CreateTexture(desc);
    };
    RHITextureRef directTarget = createTarget("DX12FirstInstanceParityDirectTarget");
    RHITextureRef indirectTarget = createTarget("DX12FirstInstanceParityIndirectTarget");
    RHITextureViewRef directTargetView = CreateTestTextureView(
        *device, directTarget.Get(), RHITextureViewType::RenderTarget,
        RHIFormat::RGBA8_UNORM, "DX12FirstInstanceParityDirectRTV");
    RHITextureViewRef indirectTargetView = CreateTestTextureView(
        *device, indirectTarget.Get(), RHITextureViewType::RenderTarget,
        RHIFormat::RGBA8_UNORM, "DX12FirstInstanceParityIndirectRTV");
    RHIBufferDesc readbackDesc;
    readbackDesc.size = static_cast<uint64>(kRowPitch) * kHeight;
    readbackDesc.usage = RHIBufferUsage::CopyDst;
    readbackDesc.memoryType = RHIMemoryType::Readback;
    readbackDesc.debugName = "DX12FirstInstanceParityReadback";
    RHIBufferRef directReadback = device->CreateBuffer(readbackDesc);
    RHIBufferRef indirectReadback = device->CreateBuffer(readbackDesc);
    ASSERT_NE(indexBuffer.Get(), nullptr);
    ASSERT_NE(instanceBuffer.Get(), nullptr);
    ASSERT_NE(argumentUpload.Get(), nullptr);
    ASSERT_NE(countUpload.Get(), nullptr);
    ASSERT_NE(argumentBuffer.Get(), nullptr);
    ASSERT_NE(countBuffer.Get(), nullptr);
    ASSERT_NE(directTarget.Get(), nullptr);
    ASSERT_NE(indirectTarget.Get(), nullptr);
    ASSERT_NE(directTargetView.Get(), nullptr);
    ASSERT_NE(indirectTargetView.Get(), nullptr);
    ASSERT_NE(directReadback.Get(), nullptr);
    ASSERT_NE(indirectReadback.Get(), nullptr);

    RHICommandContextRef context = device->CreateCommandContext(
        RHICommandQueueType::Graphics);
    RHIFenceRef fence = device->CreateFence(0);
    ASSERT_NE(context.Get(), nullptr);
    ASSERT_NE(fence.Get(), nullptr);

    context->Begin();
    context->BufferBarrier(argumentBuffer.Get(), RHIResourceState::Common,
                           RHIResourceState::CopyDest);
    context->BufferBarrier(countBuffer.Get(), RHIResourceState::Common,
                           RHIResourceState::CopyDest);
    context->CopyBuffer(argumentUpload.Get(), argumentBuffer.Get(), 0, 0,
                        sizeof(argumentPayload));
    context->CopyBuffer(countUpload.Get(), countBuffer.Get(), 0, 0,
                        sizeof(countPayload));
    context->BufferBarrier(argumentBuffer.Get(), RHIResourceState::CopyDest,
                           RHIResourceState::IndirectArgument);
    context->BufferBarrier(countBuffer.Get(), RHIResourceState::CopyDest,
                           RHIResourceState::IndirectArgument);

    const auto beginTarget = [&context, &pipeline, &indexBuffer, &instanceBuffer](
                                 RHITexture* target,
                                 RHITextureView* targetView)
    {
        context->TextureBarrier(target, RHIResourceState::Common,
                                RHIResourceState::RenderTarget);
        RHIRenderPassDesc renderPass;
        renderPass.AddColorAttachment(targetView, RHILoadOp::Clear,
                                      RHIStoreOp::Store,
                                      {0.0f, 0.0f, 0.0f, 1.0f});
        context->BeginRenderPass(renderPass);
        context->SetViewport({0.0f, 0.0f, static_cast<float>(kWidth),
                              static_cast<float>(kHeight), 0.0f, 1.0f});
        context->SetScissor({0, 0, kWidth, kHeight});
        context->SetPipeline(pipeline.Get());
        context->SetVertexBuffer(6, instanceBuffer.Get());
        context->SetIndexBuffer(indexBuffer.Get(), RHIFormat::R32_UINT);
    };

    beginTarget(directTarget.Get(), directTargetView.Get());
    context->DrawIndexed(3, 2, 0, 0, kFirstInstance);
    context->DrawIndexed(3, 1, 0, 0, 4u);
    context->EndRenderPass();
    context->TextureBarrier(directTarget.Get(), RHIResourceState::RenderTarget,
                            RHIResourceState::CopySource);

    beginTarget(indirectTarget.Get(), indirectTargetView.Get());
    context->DrawIndexedIndirectCount(
        argumentBuffer.Get(), offsetof(IndirectArgumentPayload, command),
        countBuffer.Get(), sizeof(uint32), 3,
        sizeof(IndirectDrawIndexedCommand));
    context->EndRenderPass();
    context->TextureBarrier(indirectTarget.Get(), RHIResourceState::RenderTarget,
                            RHIResourceState::CopySource);

    RHIBufferTextureCopyDesc copyDesc;
    copyDesc.bufferRowPitch = kRowPitch;
    copyDesc.textureRegion = {0, 0, kWidth, kHeight};
    context->CopyTextureToBuffer(directTarget.Get(), directReadback.Get(), copyDesc);
    context->CopyTextureToBuffer(indirectTarget.Get(), indirectReadback.Get(), copyDesc);
    context->End();

    const uint64 submittedValue = device->SubmitCommandContext(context.Get(), fence.Get());
    ASSERT_NE(submittedValue, 0u);
    device->WaitForFence(fence.Get(), submittedValue);
    ASSERT_GE(fence->GetCompletedValue(), submittedValue);

    const auto* directPixels = static_cast<const uint8*>(directReadback->Map());
    const auto* indirectPixels = static_cast<const uint8*>(indirectReadback->Map());
    ASSERT_NE(directPixels, nullptr);
    ASSERT_NE(indirectPixels, nullptr);
    EXPECT_EQ(std::memcmp(directPixels, indirectPixels,
                          static_cast<size_t>(readbackDesc.size)),
              0);

    const auto pixelAt = [](const uint8* pixels, uint32 x, uint32 y)
    {
        return pixels + static_cast<size_t>(y) * kRowPitch +
            static_cast<size_t>(x) * 4u;
    };
    const uint8* redForeground = pixelAt(directPixels, 18u, 16u);
    const uint8* greenForeground = pixelAt(directPixels, 46u, 16u);
    const uint8* blueSecondCommand = pixelAt(directPixels, 32u, 16u);
    const uint8* clearBackground = pixelAt(directPixels, 32u, 2u);
    EXPECT_GT(redForeground[0], 200u);
    EXPECT_LT(redForeground[1], 32u);
    EXPECT_GT(greenForeground[1], 200u);
    EXPECT_LT(greenForeground[0], 32u);
    EXPECT_LT(blueSecondCommand[0], 32u);
    EXPECT_LT(blueSecondCommand[1], 32u);
    EXPECT_GT(blueSecondCommand[2], 200u);
    EXPECT_EQ(blueSecondCommand[3], 255u);
    EXPECT_EQ(clearBackground[0], 0u);
    EXPECT_EQ(clearBackground[1], 0u);
    EXPECT_EQ(clearBackground[2], 0u);
    EXPECT_EQ(clearBackground[3], 255u);
    directReadback->Unmap();
    indirectReadback->Unmap();

    device->WaitIdle();
    EXPECT_TRUE(VerifyDX12InfoQueueClean(*dx12Device, kGateName));
}

TEST(DX12Validation, IndexedIndirectResourcesRetireAfterFenceCompletion)
{
    RHIDeviceDesc deviceDesc;
    deviceDesc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);

    auto* dx12Device = dynamic_cast<DX12Device*>(device.get());
    ASSERT_NE(dx12Device, nullptr);
    ASSERT_NE(dx12Device->GetD3DDevice(), nullptr);
    ASSERT_NE(dx12Device->GetGraphicsQueue(), nullptr);
    ASSERT_TRUE(ClearDX12InfoQueue(*dx12Device,
                                   "IndexedIndirectResourcesRetireAfterFenceCompletion"));

    RenderSubmissionTracker tracker;
    ASSERT_TRUE(tracker.Initialize(device.get()));
    RenderRetirementQueue retirement;
    ASSERT_TRUE(retirement.Initialize(&tracker));

    ComPtr<ID3D12Fence> blocker;
    ASSERT_TRUE(SUCCEEDED(dx12Device->GetD3DDevice()->CreateFence(
        0,
        D3D12_FENCE_FLAG_NONE,
        IID_PPV_ARGS(&blocker))));
    ASSERT_TRUE(SUCCEEDED(dx12Device->GetGraphicsQueue()->Wait(blocker.Get(), 1u)));

    RHICommandContextRef context = device->CreateCommandContext(
        RHICommandQueueType::Graphics);
    ASSERT_NE(context.Get(), nullptr);
    context->Begin();
    context->End();
    const GPUCompletionPoint point = tracker.Submit(context.Get());
    ASSERT_EQ(point.domain, GPUQueueDomain::Graphics);
    ASSERT_NE(point.value, 0u);

    RHIBufferDesc bufferDesc;
    bufferDesc.size = 256;
    bufferDesc.usage = RHIBufferUsage::IndirectArgs;
    bufferDesc.memoryType = RHIMemoryType::Default;
    bufferDesc.debugName = "NativeIndexedIndirectRetirementBuffer";
    RHIBufferRef buffer = device->CreateBuffer(bufferDesc);
    ASSERT_NE(buffer.Get(), nullptr);

    auto state = std::make_shared<NativeBufferRetirementProbe::State>();
    GPUCompletionToken token;
    ASSERT_TRUE(InsertGPUCompletionPoint(token, point));
    RenderRetirementEntry entry;
    entry.completion = token;
    entry.object = Ref<RefCounted>(new NativeBufferRetirementProbe(
        std::move(buffer), state));
    entry.estimatedBytes = bufferDesc.size;
    ASSERT_TRUE(retirement.Enqueue(std::move(entry)));

    EXPECT_EQ(retirement.Poll(), GPUCompletionStatus::Pending);
    EXPECT_FALSE(state->destroyed.load(std::memory_order_acquire));
    EXPECT_EQ(retirement.GetDiagnostics().entryCount, 1u);

    ASSERT_TRUE(SUCCEEDED(blocker->Signal(1u)));
    EXPECT_EQ(tracker.Wait(token), GPUCompletionStatus::Completed);
    EXPECT_EQ(retirement.Poll(), GPUCompletionStatus::Completed);
    EXPECT_TRUE(state->destroyed.load(std::memory_order_acquire));
    EXPECT_TRUE(state->releasedNativeBuffer.load(std::memory_order_acquire));
    EXPECT_EQ(retirement.GetDiagnostics().entryCount, 0u);

    device->WaitIdle();
    EXPECT_TRUE(VerifyDX12InfoQueueClean(
        *dx12Device,
        "IndexedIndirectResourcesRetireAfterFenceCompletion"));
    tracker.Shutdown();
}

TEST(DX12Validation, GPUSceneExactLeaseRetirementAndFailureClosure)
{
    constexpr const char* kGateName =
        "GPUSceneExactLeaseRetirementAndFailureClosure";
    RHIDeviceDesc deviceDesc;
    deviceDesc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);

    auto* dx12Device = dynamic_cast<DX12Device*>(device.get());
    ASSERT_NE(dx12Device, nullptr);
    ASSERT_NE(dx12Device->GetD3DDevice(), nullptr);
    ASSERT_NE(dx12Device->GetGraphicsQueue(), nullptr);
    ASSERT_TRUE(ClearDX12InfoQueue(*dx12Device, kGateName));

    RenderSubmissionTracker tracker;
    ASSERT_TRUE(tracker.Initialize(device.get()));
    RenderRetirementQueue retirement;
    ASSERT_TRUE(retirement.Initialize(&tracker));
    GPUSceneUploader uploader;
    ASSERT_TRUE(uploader.Initialize(device.get(), &tracker));
    GPUSceneDatabase database;
    GPUSceneTransaction add;
    add.Add(MakeGPUSceneLeaseObject(1, 1.0F));
    ASSERT_TRUE(database.Commit(add).Succeeded());
    const uint64 versionOne = database.GetCommittedVersion();
    uploader.Observe(database.GetCommittedMirror(), database.GetLastChangeSet());

    GPUCompletionToken initialUpload;
    ASSERT_TRUE(SubmitGPUSceneUpload(
        uploader, *device, tracker, retirement, initialUpload));
    ASSERT_EQ(tracker.Wait(initialUpload), GPUCompletionStatus::Completed);
    EXPECT_EQ(retirement.Poll(), GPUCompletionStatus::Completed);
    ASSERT_TRUE(uploader.QueryExactVersionReadiness(versionOne).IsReady());

    // First prove that a graph rejected before recording releases an exact lease.
    RenderGraph rejectedGraph;
    RenderGraphValidationAccess::SetDevice(rejectedGraph, device.get());
    ASSERT_TRUE(uploader.AcquireCurrentGraphLease(
        rejectedGraph, nullptr, versionOne).has_value());
    uploader.ReleaseUnsubmittedFrame();
    ASSERT_TRUE(uploader.QueryExactVersionReadiness(versionOne).IsReady());

    ComPtr<ID3D12Fence> blocker;
    ASSERT_TRUE(SUCCEEDED(dx12Device->GetD3DDevice()->CreateFence(
        0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&blocker))));
    ASSERT_TRUE(SUCCEEDED(dx12Device->GetGraphicsQueue()->Wait(blocker.Get(), 1u)));

    GPUCompletionToken versionOneRead;
    const std::optional<GPUSceneResidentGraphLease> versionOneLease =
        SubmitGPUSceneLeaseRead(uploader,
                                *device,
                                tracker,
                                retirement,
                                versionOne,
                                versionOneRead);
    ASSERT_TRUE(versionOneLease.has_value());
    ASSERT_TRUE(versionOneLease->IsValid());
    EXPECT_EQ(tracker.Query(versionOneRead), GPUCompletionStatus::Pending);
    EXPECT_EQ(uploader.PollSafeReclaimVersion(), 0u);

    GPUSceneTransaction update;
    update.Update(database.FindPrimitive(1).value(),
                  MakeGPUSceneLeaseObject(1, 2.0F));
    ASSERT_TRUE(database.Commit(update).Succeeded());
    const uint64 versionTwo = database.GetCommittedVersion();
    uploader.Observe(database.GetCommittedMirror(), database.GetLastChangeSet());

    GPUCompletionToken versionTwoUpload;
    ASSERT_TRUE(SubmitGPUSceneUpload(
        uploader, *device, tracker, retirement, versionTwoUpload));
    EXPECT_EQ(tracker.Query(versionTwoUpload), GPUCompletionStatus::Pending);
    EXPECT_EQ(uploader.PollSafeReclaimVersion(), 0u);

    // A stalled V1 reader prevents in-place overwrite and retirement. Once the
    // real queue completes, V2 must be ready from a distinct six-table set.
    ASSERT_TRUE(SUCCEEDED(blocker->Signal(1u)));
    ASSERT_EQ(tracker.Wait(versionOneRead), GPUCompletionStatus::Completed);
    ASSERT_EQ(tracker.Wait(versionTwoUpload), GPUCompletionStatus::Completed);
    EXPECT_EQ(retirement.Poll(), GPUCompletionStatus::Completed);
    ASSERT_TRUE(uploader.QueryExactVersionReadiness(versionTwo).IsReady());
    EXPECT_GE(uploader.PollSafeReclaimVersion(), versionOne);

    RenderGraph versionTwoGraph;
    RenderGraphValidationAccess::SetDevice(versionTwoGraph, device.get());
    const std::optional<GPUSceneResidentGraphLease> versionTwoLease =
        uploader.AcquireCurrentGraphLease(versionTwoGraph, nullptr, versionTwo);
    ASSERT_TRUE(versionTwoLease.has_value());
    ASSERT_TRUE(versionTwoLease->IsValid());
    for (uint32 tableIndex = 0;
         tableIndex < GPU_SCENE_RESIDENT_TABLE_COUNT;
         ++tableIndex)
    {
        EXPECT_NE(versionOneLease->buffers[tableIndex].Get(),
                  versionTwoLease->buffers[tableIndex].Get());
    }
    uploader.ReleaseUnsubmittedFrame();

    // Invalid and omitted completion evidence must permanently close each
    // independent exact-lease uploader, even on the real DX12 submission path.
    const auto prepareReadyUploader = [&device, &tracker, &retirement](uint64 objectId)
        -> std::pair<std::unique_ptr<GPUSceneUploader>, std::unique_ptr<GPUSceneDatabase>>
    {
        auto preparedUploader = std::make_unique<GPUSceneUploader>();
        auto preparedDatabase = std::make_unique<GPUSceneDatabase>();
        if (!preparedUploader->Initialize(device.get(), &tracker))
        {
            return {};
        }
        GPUSceneTransaction transaction;
        transaction.Add(MakeGPUSceneLeaseObject(objectId, 1.0F));
        if (!preparedDatabase->Commit(transaction).Succeeded())
        {
            return {};
        }
        preparedUploader->Observe(preparedDatabase->GetCommittedMirror(),
                                  preparedDatabase->GetLastChangeSet());
        GPUCompletionToken upload;
        if (!SubmitGPUSceneUpload(*preparedUploader,
                                  *device,
                                  tracker,
                                  retirement,
                                  upload) ||
            tracker.Wait(upload) != GPUCompletionStatus::Completed)
        {
            return {};
        }
        static_cast<void>(retirement.Poll());
        return {std::move(preparedUploader), std::move(preparedDatabase)};
    };

    auto [invalidUploader, invalidDatabase] = prepareReadyUploader(2);
    ASSERT_NE(invalidUploader, nullptr);
    ASSERT_NE(invalidDatabase, nullptr);
    RenderGraph invalidGraph;
    RenderGraphValidationAccess::SetDevice(invalidGraph, device.get());
    ASSERT_TRUE(invalidUploader->AcquireCurrentGraphLease(
        invalidGraph, nullptr, invalidDatabase->GetCommittedVersion()).has_value());
    GPUCompletionToken invalidToken;
    invalidToken.count = 1;
    invalidToken.points[0] = {GPUQueueDomain::Graphics, 0};
    invalidUploader->NotifySubmission(invalidToken);
    EXPECT_EQ(invalidUploader->GetDiagnostics().failureReason,
              GPUSceneUploadFailureReason::InvalidCompletionToken);
    RenderGraph afterInvalid;
    RenderGraphValidationAccess::SetDevice(afterInvalid, device.get());
    EXPECT_FALSE(invalidUploader->AcquireCurrentGraphLease(
        afterInvalid, nullptr, invalidDatabase->GetCommittedVersion()).has_value());

    auto [omittedUploader, omittedDatabase] = prepareReadyUploader(3);
    ASSERT_NE(omittedUploader, nullptr);
    ASSERT_NE(omittedDatabase, nullptr);
    RenderGraph omittedGraph;
    RenderGraphValidationAccess::SetDevice(omittedGraph, device.get());
    ASSERT_TRUE(omittedUploader->AcquireCurrentGraphLease(
        omittedGraph, nullptr, omittedDatabase->GetCommittedVersion()).has_value());
    RHICommandContextRef omittedContext = device->CreateCommandContext(
        RHICommandQueueType::Graphics);
    ASSERT_NE(omittedContext, nullptr);
    omittedContext->Begin();
    omittedContext->End();
    GPUCompletionToken omittedToken;
    ASSERT_TRUE(InsertGPUCompletionPoint(
        omittedToken, tracker.Submit(omittedContext.Get())));
    // The graph lease was never realized; accepting its real submission token
    // would conceal missing ownership/state propagation and must fail closed.
    omittedUploader->NotifySubmission(omittedToken);
    EXPECT_EQ(omittedUploader->GetDiagnostics().failureReason,
              GPUSceneUploadFailureReason::InvalidCompletionToken);
    RenderGraph afterOmitted;
    RenderGraphValidationAccess::SetDevice(afterOmitted, device.get());
    EXPECT_FALSE(omittedUploader->AcquireCurrentGraphLease(
        afterOmitted, nullptr, omittedDatabase->GetCommittedVersion()).has_value());

    // A real device reset is intentionally not induced by a validation test.
    // The tracker loss channel models unavailable completion evidence and must
    // still make a warm, resident uploader fail closed before reuse.
    RenderSubmissionTracker lostTracker;
    ASSERT_TRUE(lostTracker.Initialize(device.get()));
    RenderRetirementQueue lostRetirement;
    ASSERT_TRUE(lostRetirement.Initialize(&lostTracker));
    GPUSceneUploader lostUploader;
    ASSERT_TRUE(lostUploader.Initialize(device.get(), &lostTracker));
    GPUSceneDatabase lostDatabase;
    GPUSceneTransaction lostAdd;
    lostAdd.Add(MakeGPUSceneLeaseObject(4, 1.0F));
    ASSERT_TRUE(lostDatabase.Commit(lostAdd).Succeeded());
    lostUploader.Observe(lostDatabase.GetCommittedMirror(),
                         lostDatabase.GetLastChangeSet());
    GPUCompletionToken lostUpload;
    ASSERT_TRUE(SubmitGPUSceneUpload(
        lostUploader, *device, lostTracker, lostRetirement, lostUpload));
    ASSERT_EQ(lostTracker.Wait(lostUpload), GPUCompletionStatus::Completed);
    EXPECT_EQ(lostRetirement.Poll(), GPUCompletionStatus::Completed);
    lostTracker.MarkDeviceLost();
    GPUSceneTransaction lostUpdate;
    lostUpdate.Update(lostDatabase.FindPrimitive(4).value(),
                      MakeGPUSceneLeaseObject(4, 2.0F));
    ASSERT_TRUE(lostDatabase.Commit(lostUpdate).Succeeded());
    lostUploader.Observe(lostDatabase.GetCommittedMirror(),
                         lostDatabase.GetLastChangeSet());
    RenderGraph lostGraph;
    RenderGraphValidationAccess::SetDevice(lostGraph, device.get());
    lostUploader.BuildRenderGraph(lostGraph, nullptr);
    EXPECT_EQ(lostUploader.GetDiagnostics().failureReason,
              GPUSceneUploadFailureReason::DeviceLost);
    EXPECT_FALSE(lostUploader.AcquireCurrentGraphLease(
        lostGraph, nullptr, lostDatabase.GetCommittedVersion()).has_value());

    device->WaitIdle();
    EXPECT_TRUE(VerifyDX12InfoQueueClean(*dx12Device, kGateName));
    lostTracker.Shutdown();
    tracker.Shutdown();
}

TEST(DX12Validation, Heap)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);

    RHIHeapDesc heapDesc;
    heapDesc.size = 64 * 1024 * 1024;  // 64 MB
    heapDesc.type = RHIHeapType::Default;
    heapDesc.flags = RHIHeapFlags::AllowRenderTargets;
    heapDesc.debugName = "TestHeap";

    auto heap = device->CreateHeap(heapDesc);
    ASSERT_NE(nullptr, heap.Get());
    EXPECT_EQ(heap->GetSize(), 64u * 1024u * 1024u);
    EXPECT_EQ(heap->GetType(), RHIHeapType::Default);
}

TEST(DX12Validation, PlacedTexture)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);

    // Create heap
    RHIHeapDesc heapDesc;
    heapDesc.size = 64 * 1024 * 1024;  // 64 MB
    heapDesc.type = RHIHeapType::Default;
    heapDesc.flags = RHIHeapFlags::AllowRenderTargets;

    auto heap = device->CreateHeap(heapDesc);
    ASSERT_NE(nullptr, heap.Get());

    // Create placed texture
    auto textureDesc = RHITextureDesc::RenderTarget(1024, 1024, RHIFormat::RGBA16_FLOAT);
    textureDesc.SetOptimizedClearColor({0.1f, 0.1f, 0.15f, 1.0f});
    textureDesc.debugName = "PlacedRenderTarget";

    auto memReq = device->GetTextureMemoryRequirements(textureDesc);
    EXPECT_TRUE(memReq.size > 0);
    EXPECT_TRUE(memReq.alignment > 0);

    auto texture = device->CreatePlacedTexture(heap.Get(), 0, textureDesc);
    ASSERT_NE(nullptr, texture.Get());
    EXPECT_EQ(texture->GetWidth(), 1024u);
    EXPECT_EQ(texture->GetHeight(), 1024u);
    EXPECT_TRUE(static_cast<DX12Texture*>(texture.Get())
                    ->GetDesc()
                    .optimizedClearValue.IsPresent());
}

TEST(DX12Validation, PlacedTextureAliasingBarrierRecordsOnNativeCommandList)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);

    RHITextureDesc textureDesc = RHITextureDesc::RenderTarget(
        64, 64, RHIFormat::RGBA16_FLOAT);
    textureDesc.SetOptimizedClearColor({0.1f, 0.1f, 0.15f, 1.0f});

    const IRHIDevice::MemoryRequirements requirements =
        device->GetTextureMemoryRequirements(textureDesc);
    ASSERT_GT(requirements.size, 0u);

    RHIHeapDesc heapDesc;
    heapDesc.size = requirements.size;
    heapDesc.alignment = requirements.alignment;
    heapDesc.type = RHIHeapType::Default;
    heapDesc.flags = RHIHeapFlags::AllowRenderTargets;
    heapDesc.debugName = "AliasingBarrierHeap";
    RHIHeapRef heap = device->CreateHeap(heapDesc);
    ASSERT_NE(heap.Get(), nullptr);

    RHITextureRef before = device->CreatePlacedTexture(
        heap.Get(), 0, textureDesc);
    RHITextureRef after = device->CreatePlacedTexture(
        heap.Get(), 0, textureDesc);
    ASSERT_NE(before.Get(), nullptr);
    ASSERT_NE(after.Get(), nullptr);

    RHICommandContextRef context = device->CreateCommandContext(
        RHICommandQueueType::Graphics);
    ASSERT_NE(context.Get(), nullptr);
    context->Begin();
    const RHIResourceAliasingBarrier aliasingBarrier = {
        before.Get(),
        after.Get()};
    context->AliasingBarriers(
        std::span<const RHIResourceAliasingBarrier>(&aliasingBarrier, 1));
    context->End();
    RHIFenceRef fence = device->CreateFence(0);
    ASSERT_NE(fence.Get(), nullptr);
    const uint64 submittedValue =
        device->SubmitCommandContext(context.Get(), fence.Get());
    ASSERT_GT(submittedValue, 0u);
    device->WaitForFence(fence.Get(), submittedValue);
    EXPECT_GE(fence->GetCompletedValue(), submittedValue);
    device->WaitIdle();
}

TEST(DX12Validation, PlacedBuffer)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);

    // Create heap for buffers
    RHIHeapDesc heapDesc;
    heapDesc.size = 16 * 1024 * 1024;  // 16 MB
    heapDesc.type = RHIHeapType::Default;
    heapDesc.flags = RHIHeapFlags::AllowBuffers;

    auto heap = device->CreateHeap(heapDesc);
    ASSERT_NE(nullptr, heap.Get());

    // Create placed buffer
    RHIBufferDesc bufferDesc;
    bufferDesc.size = 1024 * 1024;  // 1 MB
    bufferDesc.usage = RHIBufferUsage::UnorderedAccess | RHIBufferUsage::Structured;
    bufferDesc.memoryType = RHIMemoryType::Default;
    bufferDesc.stride = 16;
    bufferDesc.debugName = "PlacedStructuredBuffer";

    auto memReq = device->GetBufferMemoryRequirements(bufferDesc);
    EXPECT_TRUE(memReq.size > 0);

    auto buffer = device->CreatePlacedBuffer(heap.Get(), 0, bufferDesc);
    ASSERT_NE(nullptr, buffer.Get());
    EXPECT_EQ(buffer->GetSize(), 1024u * 1024u);
}

TEST(DX12Validation, MultipleBufferTypes)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);

    // Vertex buffer
    RHIBufferDesc vbDesc;
    vbDesc.size = 4096;
    vbDesc.usage = RHIBufferUsage::Vertex;
    vbDesc.memoryType = RHIMemoryType::Upload;
    vbDesc.stride = 32;
    auto vb = device->CreateBuffer(vbDesc);
    ASSERT_NE(nullptr, vb.Get());

    // Index buffer
    RHIBufferDesc ibDesc;
    ibDesc.size = 2048;
    ibDesc.usage = RHIBufferUsage::Index;
    ibDesc.memoryType = RHIMemoryType::Upload;
    auto ib = device->CreateBuffer(ibDesc);
    ASSERT_NE(nullptr, ib.Get());

    // Constant buffer
    RHIBufferDesc cbDesc;
    cbDesc.size = 256;
    cbDesc.usage = RHIBufferUsage::Constant;
    cbDesc.memoryType = RHIMemoryType::Upload;
    auto cb = device->CreateBuffer(cbDesc);
    ASSERT_NE(nullptr, cb.Get());

    // Structured buffer
    RHIBufferDesc sbDesc;
    sbDesc.size = 1024;
    sbDesc.usage = RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource;
    sbDesc.memoryType = RHIMemoryType::Default;
    sbDesc.stride = 16;
    auto sb = device->CreateBuffer(sbDesc);
    ASSERT_NE(nullptr, sb.Get());
}

TEST(DX12Validation, RayTracingCapabilitiesExposeOnlyImplementedDXRContracts)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);

    const RHICapabilities& caps = device->GetCapabilities();
    EXPECT_EQ(caps.supportsAccelerationStructureCompaction,
              caps.supportsRaytracing);

    if (!caps.supportsRaytracing)
    {
        EXPECT_FALSE(caps.supportsRaytracingPipeline);
        EXPECT_FALSE(caps.supportsRayQuery);
        EXPECT_FALSE(caps.supportsAccelerationStructureUpdate);
        EXPECT_EQ(caps.maxRayRecursionDepth, 0u);
        EXPECT_EQ(caps.shaderGroupHandleSize, 0u);
        EXPECT_EQ(caps.shaderGroupHandleAlignment, 0u);
        EXPECT_EQ(caps.shaderTableBaseAlignment, 0u);
        return;
    }

    EXPECT_TRUE(caps.supportsRaytracingPipeline);
    EXPECT_TRUE(caps.supportsAccelerationStructureUpdate);
    EXPECT_TRUE(caps.supportsAccelerationStructureCompaction);
    EXPECT_GT(caps.maxRayRecursionDepth, 0u);
    EXPECT_GT(caps.shaderGroupHandleSize, 0u);
    EXPECT_GT(caps.shaderGroupHandleAlignment, 0u);
    EXPECT_GT(caps.shaderTableBaseAlignment, 0u);

    RHIAccelerationStructureDesc zeroSizeASDesc;
    zeroSizeASDesc.type = RHIAccelerationStructureType::BottomLevel;
    zeroSizeASDesc.debugName = "InvalidZeroSizeAS";
    EXPECT_EQ(device->CreateAccelerationStructure(zeroSizeASDesc).Get(), nullptr);

    RHIAccelerationStructureDesc invalidTypeASDesc;
    invalidTypeASDesc.type = static_cast<RHIAccelerationStructureType>(0xFFu);
    invalidTypeASDesc.size = 4096;
    invalidTypeASDesc.debugName = "InvalidTypeAS";
    EXPECT_EQ(device->CreateAccelerationStructure(invalidTypeASDesc).Get(), nullptr);

    RHIAccelerationStructureCompactedSizeQueryDesc invalidQueryDesc;
    invalidQueryDesc.count = 0;
    EXPECT_EQ(device->CreateAccelerationStructureCompactedSizeQuery(
                  invalidQueryDesc).Get(),
              nullptr);

    invalidQueryDesc.count = 1;
    invalidQueryDesc.queueType = RHICommandQueueType::Copy;
    EXPECT_EQ(device->CreateAccelerationStructureCompactedSizeQuery(
                  invalidQueryDesc).Get(),
              nullptr);

    RHIAccelerationStructureCompactedSizeQueryDesc queryDesc;
    queryDesc.count = 2;
    queryDesc.queueType = RHICommandQueueType::Graphics;
    queryDesc.debugName = "DX12CompactedSizeQuery";
    auto compactedSizeQuery =
        device->CreateAccelerationStructureCompactedSizeQuery(queryDesc);
    ASSERT_NE(compactedSizeQuery.Get(), nullptr);
    EXPECT_EQ(compactedSizeQuery->GetCount(), queryDesc.count);
    EXPECT_EQ(compactedSizeQuery->GetQueueType(), queryDesc.queueType);

    RHIBufferDesc vertexBufferDesc;
    vertexBufferDesc.size = sizeof(float) * 9;
    vertexBufferDesc.usage = RHIBufferUsage::Vertex |
                             RHIBufferUsage::AccelerationStructureInput |
                             RHIBufferUsage::DeviceAddress;
    vertexBufferDesc.memoryType = RHIMemoryType::Upload;
    vertexBufferDesc.debugName = "CompactionBLASVertices";
    auto vertexBuffer = device->CreateBuffer(vertexBufferDesc);
    ASSERT_NE(vertexBuffer.Get(), nullptr);

    RHIRayTracingGeometryDesc geometryDesc;
    geometryDesc.type = RHIRayTracingGeometryType::Triangles;
    geometryDesc.triangles.vertexBuffer = vertexBuffer.Get();
    geometryDesc.triangles.vertexCount = 3;
    geometryDesc.triangles.vertexStride = sizeof(float) * 3;
    geometryDesc.triangles.vertexFormat = RHIFormat::RGB32_FLOAT;

    RHIBottomLevelASDesc blasDesc;
    blasDesc.geometries.push_back(geometryDesc);
    blasDesc.buildFlags = RHIAccelerationStructureBuildFlags::AllowCompaction |
                          RHIAccelerationStructureBuildFlags::PreferFastTrace;
    EXPECT_TRUE(device->GetBottomLevelASBuildSizes(blasDesc).IsValid());

    RHIBufferDesc instanceBufferDesc;
    instanceBufferDesc.size = sizeof(RHIRayTracingInstanceRecord);
    instanceBufferDesc.usage = RHIBufferUsage::ShaderResource |
                               RHIBufferUsage::AccelerationStructureInput |
                               RHIBufferUsage::DeviceAddress;
    instanceBufferDesc.memoryType = RHIMemoryType::Upload;
    instanceBufferDesc.debugName = "CompactionTLASInstances";
    auto instanceBuffer = device->CreateBuffer(instanceBufferDesc);
    ASSERT_NE(instanceBuffer.Get(), nullptr);

    RHITopLevelASDesc tlasDesc;
    tlasDesc.instanceBuffer = instanceBuffer.Get();
    tlasDesc.instanceCount = 1;
    tlasDesc.buildFlags = RHIAccelerationStructureBuildFlags::AllowCompaction |
                          RHIAccelerationStructureBuildFlags::PreferFastTrace;
    EXPECT_TRUE(device->GetTopLevelASBuildSizes(tlasDesc).IsValid());
}

TEST(DX12Validation, RayTracingCompactedSizeQueryAndCopySubmitNativeDXRWork)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(
        RHIBackendType::DX12, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);
    auto* dx12Device = dynamic_cast<DX12Device*>(device.get());
    ASSERT_NE(dx12Device, nullptr);

    ASSERT_TRUE(device->GetCapabilities().supportsAccelerationStructureCompaction)
        << "The required DX12 compaction validation needs the complete native path";
    ASSERT_TRUE(ClearDX12InfoQueue(*dx12Device, "DX12 AS compaction"));

    constexpr float kVertices[] = {
        0.0f, 0.0f, 0.0f,
        1.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f};
    RHIBufferDesc vertexDesc;
    vertexDesc.size = sizeof(kVertices);
    vertexDesc.usage = RHIBufferUsage::Vertex |
                       RHIBufferUsage::AccelerationStructureInput |
                       RHIBufferUsage::DeviceAddress;
    vertexDesc.memoryType = RHIMemoryType::Upload;
    vertexDesc.stride = sizeof(float) * 3;
    vertexDesc.debugName = "CompactionNativeVertices";
    RHIBufferRef vertices = device->CreateBuffer(vertexDesc);
    ASSERT_NE(vertices.Get(), nullptr);
    void* mappedVertices = vertices->Map();
    ASSERT_NE(mappedVertices, nullptr);
    std::memcpy(mappedVertices, kVertices, sizeof(kVertices));
    vertices->Unmap();

    RHIRayTracingGeometryDesc geometry;
    geometry.type = RHIRayTracingGeometryType::Triangles;
    geometry.flags = RHIRayTracingGeometryFlags::Opaque;
    geometry.triangles.vertexBuffer = vertices.Get();
    geometry.triangles.vertexCount = 3;
    geometry.triangles.vertexStride = sizeof(float) * 3;
    geometry.triangles.vertexFormat = RHIFormat::RGB32_FLOAT;

    RHIBottomLevelASDesc buildDesc;
    buildDesc.geometries.push_back(geometry);
    buildDesc.buildFlags =
        RHIAccelerationStructureBuildFlags::AllowCompaction |
        RHIAccelerationStructureBuildFlags::PreferFastTrace;
    buildDesc.debugName = "CompactionNativeBLASBuild";
    const RHIAccelerationStructureBuildSizes buildSizes =
        device->GetBottomLevelASBuildSizes(buildDesc);
    ASSERT_TRUE(buildSizes.IsValid());

    RHIAccelerationStructureDesc sourceDesc;
    sourceDesc.type = RHIAccelerationStructureType::BottomLevel;
    sourceDesc.size = buildSizes.accelerationStructureSize;
    sourceDesc.debugName = "CompactionNativeBLASSource";
    RHIAccelerationStructureRef source =
        device->CreateAccelerationStructure(sourceDesc);
    ASSERT_NE(source.Get(), nullptr);

    RHIBufferDesc scratchDesc;
    scratchDesc.size = buildSizes.buildScratchSize;
    scratchDesc.usage = RHIBufferUsage::UnorderedAccess |
                        RHIBufferUsage::DeviceAddress;
    scratchDesc.memoryType = RHIMemoryType::Default;
    scratchDesc.debugName = "CompactionNativeBLASScratch";
    RHIBufferRef scratch = device->CreateBuffer(scratchDesc);
    ASSERT_NE(scratch.Get(), nullptr);

    RHIAccelerationStructureCompactedSizeQueryDesc queryDesc;
    queryDesc.count = 1;
    queryDesc.queueType = RHICommandQueueType::Graphics;
    queryDesc.debugName = "CompactionNativeQuery";
    RHIAccelerationStructureCompactedSizeQueryRef query =
        device->CreateAccelerationStructureCompactedSizeQuery(queryDesc);
    ASSERT_NE(query.Get(), nullptr);

    RHIBufferDesc readbackDesc;
    readbackDesc.size = sizeof(uint64);
    readbackDesc.usage = RHIBufferUsage::CopyDst;
    readbackDesc.memoryType = RHIMemoryType::Readback;
    readbackDesc.debugName = "CompactionNativeReadback";
    RHIBufferRef readback = device->CreateBuffer(readbackDesc);
    ASSERT_NE(readback.Get(), nullptr);

    RHICommandContextRef buildContext =
        device->CreateCommandContext(RHICommandQueueType::Graphics);
    ASSERT_NE(buildContext.Get(), nullptr);
    buildContext->Begin();
    buildContext->BufferBarrier({
        scratch.Get(), RHIResourceState::Common, RHIResourceState::UnorderedAccess});
    buildContext->BuildBottomLevelAccelerationStructure(
        source.Get(), buildDesc, scratch.Get());
    RHIAccelerationStructure* sourceHandle = source.Get();
    buildContext->WriteAccelerationStructureCompactedSizes(
        query.Get(), 0, std::span<RHIAccelerationStructure* const>(
                            &sourceHandle, 1));
    buildContext->ResolveAccelerationStructureCompactedSizes(
        query.Get(), 0, 1, readback.Get());
    buildContext->End();

    RHIFenceRef fence = device->CreateFence(0);
    ASSERT_NE(fence.Get(), nullptr);
    const uint64 buildSubmission =
        device->SubmitCommandContext(buildContext.Get(), fence.Get());
    ASSERT_NE(buildSubmission, 0u);
    auto* dx12Source = dynamic_cast<DX12AccelerationStructure*>(source.Get());
    ASSERT_NE(dx12Source, nullptr);
    EXPECT_TRUE(dx12Source->SubmittedBuildWasOnQueue(
        RHICommandQueueType::Graphics));
    EXPECT_FALSE(dx12Source->SubmittedBuildWasOnQueue(
        RHICommandQueueType::Compute));
    device->WaitForFence(fence.Get(), buildSubmission);

    const auto* compactedSizeData = static_cast<const uint64*>(readback->Map());
    ASSERT_NE(compactedSizeData, nullptr);
    const uint64 compactedSize = compactedSizeData[0];
    readback->Unmap();
    ASSERT_GT(compactedSize, 0u);
    ASSERT_LE(compactedSize, buildSizes.accelerationStructureSize);

    RHIAccelerationStructureDesc compactedDesc;
    compactedDesc.type = RHIAccelerationStructureType::BottomLevel;
    compactedDesc.size = AlignUp(
        compactedSize,
        RVX_RAY_TRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT);
    compactedDesc.debugName = "CompactionNativeBLASDestination";
    RHIAccelerationStructureRef compacted =
        device->CreateAccelerationStructure(compactedDesc);
    ASSERT_NE(compacted.Get(), nullptr);

    RHIRayTracingInstanceDesc compactedInstance;
    compactedInstance.bottomLevel = compacted.Get();
    compactedInstance.instanceMask = 0xFFu;
    const RHIRayTracingInstanceRecord compactedInstanceRecord =
        PackRHIRayTracingInstanceRecord(
            compactedInstance, compacted->GetGPUVirtualAddress());
    RHIBufferDesc compactedInstanceBufferDesc;
    compactedInstanceBufferDesc.size = sizeof(compactedInstanceRecord);
    compactedInstanceBufferDesc.usage =
        RHIBufferUsage::AccelerationStructureInput |
        RHIBufferUsage::DeviceAddress;
    compactedInstanceBufferDesc.memoryType = RHIMemoryType::Upload;
    compactedInstanceBufferDesc.stride = sizeof(compactedInstanceRecord);
    compactedInstanceBufferDesc.debugName = "CompactionNativeInstance";
    RHIBufferRef compactedInstanceBuffer =
        device->CreateBuffer(compactedInstanceBufferDesc);
    ASSERT_NE(compactedInstanceBuffer.Get(), nullptr);
    void* compactedInstanceData = compactedInstanceBuffer->Map();
    ASSERT_NE(compactedInstanceData, nullptr);
    std::memcpy(compactedInstanceData,
                &compactedInstanceRecord,
                sizeof(compactedInstanceRecord));
    compactedInstanceBuffer->Unmap();

    RHITopLevelASDesc compactedTlasBuildDesc;
    compactedTlasBuildDesc.instanceBuffer = compactedInstanceBuffer.Get();
    compactedTlasBuildDesc.instanceCount = 1;
    compactedTlasBuildDesc.buildFlags =
        RHIAccelerationStructureBuildFlags::PreferFastTrace;
    compactedTlasBuildDesc.debugName = "CompactionNativeTLASBuild";
    const RHIAccelerationStructureBuildSizes compactedTlasSizes =
        device->GetTopLevelASBuildSizes(compactedTlasBuildDesc);
    ASSERT_TRUE(compactedTlasSizes.IsValid());
    RHIAccelerationStructureDesc compactedTlasDesc;
    compactedTlasDesc.type = RHIAccelerationStructureType::TopLevel;
    compactedTlasDesc.size = compactedTlasSizes.accelerationStructureSize;
    compactedTlasDesc.debugName = "CompactionNativeTLAS";
    RHIAccelerationStructureRef compactedTlas =
        device->CreateAccelerationStructure(compactedTlasDesc);
    ASSERT_NE(compactedTlas.Get(), nullptr);
    RHIBufferDesc compactedTlasScratchDesc;
    compactedTlasScratchDesc.size = compactedTlasSizes.buildScratchSize;
    compactedTlasScratchDesc.usage = RHIBufferUsage::UnorderedAccess |
                                     RHIBufferUsage::DeviceAddress;
    compactedTlasScratchDesc.memoryType = RHIMemoryType::Default;
    compactedTlasScratchDesc.debugName = "CompactionNativeTLASScratch";
    RHIBufferRef compactedTlasScratch =
        device->CreateBuffer(compactedTlasScratchDesc);
    ASSERT_NE(compactedTlasScratch.Get(), nullptr);

    RHICommandContextRef copyContext =
        device->CreateCommandContext(RHICommandQueueType::Graphics);
    ASSERT_NE(copyContext.Get(), nullptr);
    copyContext->Begin();
    copyContext->CopyAccelerationStructureCompact(
        compacted.Get(), source.Get(), compactedSize);
    copyContext->BufferBarrier({
        compactedInstanceBuffer.Get(), RHIResourceState::Common,
        RHIResourceState::AccelerationStructureBuildRead});
    copyContext->BufferBarrier({
        compactedTlasScratch.Get(), RHIResourceState::Common,
        RHIResourceState::UnorderedAccess});
    copyContext->BuildTopLevelAccelerationStructure(
        compactedTlas.Get(),
        compactedTlasBuildDesc,
        compactedTlasScratch.Get());
    copyContext->End();
    const uint64 copySubmission =
        device->SubmitCommandContext(copyContext.Get(), fence.Get());
    ASSERT_NE(copySubmission, 0u);
    device->WaitForFence(fence.Get(), copySubmission);
    EXPECT_GE(fence->GetCompletedValue(), copySubmission);
    auto* dx12CompactedTlas =
        dynamic_cast<DX12AccelerationStructure*>(compactedTlas.Get());
    ASSERT_NE(dx12CompactedTlas, nullptr);
    EXPECT_TRUE(dx12CompactedTlas->HasSubmittedBuild());
    EXPECT_TRUE(VerifyDX12InfoQueueClean(*dx12Device, "DX12 AS compaction"));
}

TEST(DX12Validation, RayTracedShadowPipelineCacheResources)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);

    if (!CanRunOptionalDXRQualification(device->GetCapabilities()))
    {
        return;
    }

    const std::filesystem::path shaderDir = FindRenderShaderDirectory();
    ASSERT_FALSE(shaderDir.empty()) << "Source/Runtime/Render/Shaders directory not found";

    ShaderProgramProviderFactory providerFactory =
        CreateDevelopmentShaderProgramProviderFactory(shaderDir);
    std::unique_ptr<IShaderProgramProvider> shaderProvider = providerFactory();
    ASSERT_NE(shaderProvider, nullptr);
    PipelineCache cache(*shaderProvider);
    ASSERT_TRUE(cache.Initialize(device.get(), shaderDir.string())) << cache.GetLastError();
    EXPECT_NE(cache.GetRayTracedShadowSetLayout(), nullptr);
    EXPECT_NE(cache.GetRayTracedShadowLayout(), nullptr);
    EXPECT_NE(cache.GetRayTracedShadowPipeline(), nullptr);
    EXPECT_NE(cache.GetRayTracedShadowShaderTable(), nullptr);
    EXPECT_NE(cache.GetRayTracedReflectionSetLayout(), nullptr);
    EXPECT_NE(cache.GetRayTracedReflectionLayout(), nullptr);
    EXPECT_NE(cache.GetRayTracedReflectionPipeline(), nullptr);
    EXPECT_NE(cache.GetRayTracedReflectionShaderTable(), nullptr);
    EXPECT_NE(cache.GetRayTracedReflectionCompositePipeline(RHIFormat::RGBA16_FLOAT), nullptr);
    EXPECT_NE(cache.GetRayTracedReflectionDenoiseSetLayout(), nullptr);
    EXPECT_NE(cache.GetRayTracedReflectionDenoiseLayout(), nullptr);
    EXPECT_NE(cache.GetRayTracedReflectionDenoisePipeline(RHIFormat::RGBA16_FLOAT), nullptr);

    const RHIDescriptorSetLayout* setLayout = cache.GetRayTracedShadowSetLayout();
    ASSERT_NE(setLayout, nullptr);
    ASSERT_EQ(setLayout->GetEntries().size(), 16u);
    const RHIBindingLayoutEntry* tlasBinding = FindLayoutEntry(setLayout, RTShadowBindings::RVX_RT_SHADOW_TLAS_BINDING);
    const RHIBindingLayoutEntry* outputMaskBinding = FindLayoutEntry(setLayout, RTShadowBindings::RVX_RT_SHADOW_OUTPUT_MASK_BINDING);
    const RHIBindingLayoutEntry* sceneDepthBinding = FindLayoutEntry(setLayout, RTShadowBindings::RVX_RT_SHADOW_SCENE_DEPTH_BINDING);
    const RHIBindingLayoutEntry* constantsBinding = FindLayoutEntry(setLayout, RTShadowBindings::RVX_RT_SHADOW_CONSTANTS_BINDING);
    const RHIBindingLayoutEntry* previousMaskBinding = FindLayoutEntry(setLayout, RTShadowBindings::RVX_RT_SHADOW_PREVIOUS_MASK_BINDING);
    const RHIBindingLayoutEntry* previousDepthBinding = FindLayoutEntry(setLayout, RTShadowBindings::RVX_RT_SHADOW_PREVIOUS_DEPTH_BINDING);
    const RHIBindingLayoutEntry* outputDepthBinding = FindLayoutEntry(setLayout, RTShadowBindings::RVX_RT_SHADOW_OUTPUT_DEPTH_BINDING);
    const RHIBindingLayoutEntry* previousNormalBinding = FindLayoutEntry(setLayout, RTShadowBindings::RVX_RT_SHADOW_PREVIOUS_NORMAL_BINDING);
    const RHIBindingLayoutEntry* outputNormalBinding = FindLayoutEntry(setLayout, RTShadowBindings::RVX_RT_SHADOW_OUTPUT_NORMAL_BINDING);
    const RHIBindingLayoutEntry* alphaMetadataBinding = FindLayoutEntry(setLayout, RTShadowBindings::RVX_RT_SHADOW_ALPHA_METADATA_BINDING);
    const RHIBindingLayoutEntry* alphaTexturesBinding = FindLayoutEntry(setLayout, RTShadowBindings::RVX_RT_SHADOW_ALPHA_TEXTURES_BINDING);
    const RHIBindingLayoutEntry* alphaIndexBuffersBinding = FindLayoutEntry(setLayout, RTShadowBindings::RVX_RT_SHADOW_ALPHA_INDEX_BUFFERS_BINDING);
    const RHIBindingLayoutEntry* alphaUVBuffersBinding = FindLayoutEntry(setLayout, RTShadowBindings::RVX_RT_SHADOW_ALPHA_UV_BUFFERS_BINDING);
    const RHIBindingLayoutEntry* materialMetadataBinding = FindLayoutEntry(setLayout, RTShadowBindings::RVX_RT_SHADOW_MATERIAL_METADATA_BINDING);
    const RHIBindingLayoutEntry* materialTexturesBinding = FindLayoutEntry(setLayout, RTShadowBindings::RVX_RT_SHADOW_MATERIAL_TEXTURES_BINDING);
    const RHIBindingLayoutEntry* sceneVelocityBinding = FindLayoutEntry(setLayout, RTShadowBindings::RVX_RT_SHADOW_SCENE_VELOCITY_BINDING);
    ASSERT_NE(tlasBinding, nullptr);
    ASSERT_NE(outputMaskBinding, nullptr);
    ASSERT_NE(sceneDepthBinding, nullptr);
    ASSERT_NE(constantsBinding, nullptr);
    ASSERT_NE(previousMaskBinding, nullptr);
    ASSERT_NE(previousDepthBinding, nullptr);
    ASSERT_NE(outputDepthBinding, nullptr);
    ASSERT_NE(previousNormalBinding, nullptr);
    ASSERT_NE(outputNormalBinding, nullptr);
    ASSERT_NE(alphaMetadataBinding, nullptr);
    ASSERT_NE(alphaTexturesBinding, nullptr);
    ASSERT_NE(alphaIndexBuffersBinding, nullptr);
    ASSERT_NE(alphaUVBuffersBinding, nullptr);
    ASSERT_NE(materialMetadataBinding, nullptr);
    ASSERT_NE(materialTexturesBinding, nullptr);
    ASSERT_NE(sceneVelocityBinding, nullptr);
    EXPECT_EQ(tlasBinding->type, RHIBindingType::AccelerationStructure);
    EXPECT_EQ(outputMaskBinding->type, RHIBindingType::StorageTexture);
    EXPECT_EQ(sceneDepthBinding->type, RHIBindingType::SampledTexture);
    EXPECT_EQ(constantsBinding->type, RHIBindingType::UniformBuffer);
    EXPECT_EQ(previousMaskBinding->type, RHIBindingType::SampledTexture);
    EXPECT_EQ(previousDepthBinding->type, RHIBindingType::SampledTexture);
    EXPECT_EQ(outputDepthBinding->type, RHIBindingType::StorageTexture);
    EXPECT_EQ(previousNormalBinding->type, RHIBindingType::SampledTexture);
    EXPECT_EQ(outputNormalBinding->type, RHIBindingType::StorageTexture);
    EXPECT_EQ(alphaMetadataBinding->type, RHIBindingType::ShaderResourceBuffer);
    EXPECT_EQ(alphaTexturesBinding->type, RHIBindingType::SampledTexture);
    EXPECT_EQ(alphaTexturesBinding->count, RTShadowBindings::RVX_RT_SHADOW_MAX_ALPHA_TEXTURES);
    EXPECT_EQ(alphaIndexBuffersBinding->type, RHIBindingType::ShaderResourceBuffer);
    EXPECT_EQ(alphaIndexBuffersBinding->count, RTShadowBindings::RVX_RT_SHADOW_MAX_ALPHA_GEOMETRY_BUFFERS);
    EXPECT_EQ(alphaUVBuffersBinding->type, RHIBindingType::ShaderResourceBuffer);
    EXPECT_EQ(alphaUVBuffersBinding->count, RTShadowBindings::RVX_RT_SHADOW_MAX_ALPHA_GEOMETRY_BUFFERS);
    EXPECT_EQ(materialMetadataBinding->type, RHIBindingType::ShaderResourceBuffer);
    EXPECT_EQ(materialTexturesBinding->type, RHIBindingType::SampledTexture);
    EXPECT_EQ(materialTexturesBinding->count, RTShadowBindings::RVX_RT_SHADOW_MAX_MATERIAL_TEXTURES);
    EXPECT_EQ(sceneVelocityBinding->type, RHIBindingType::SampledTexture);

    const RHIDescriptorSetLayout* reflectionSetLayout = cache.GetRayTracedReflectionSetLayout();
    ASSERT_NE(reflectionSetLayout, nullptr);
    ASSERT_EQ(reflectionSetLayout->GetEntries().size(), 19u);
    const RHIBindingLayoutEntry* reflectionTlasBinding = FindLayoutEntry(reflectionSetLayout, RTReflectionBindings::RVX_RT_REFLECTION_TLAS_BINDING);
    const RHIBindingLayoutEntry* reflectionOutputBinding = FindLayoutEntry(reflectionSetLayout, RTReflectionBindings::RVX_RT_REFLECTION_OUTPUT_BINDING);
    const RHIBindingLayoutEntry* reflectionSceneColorBinding = FindLayoutEntry(reflectionSetLayout, RTReflectionBindings::RVX_RT_REFLECTION_SCENE_COLOR_BINDING);
    const RHIBindingLayoutEntry* reflectionDepthBinding = FindLayoutEntry(reflectionSetLayout, RTReflectionBindings::RVX_RT_REFLECTION_SCENE_DEPTH_BINDING);
    const RHIBindingLayoutEntry* reflectionConstantsBinding = FindLayoutEntry(reflectionSetLayout, RTReflectionBindings::RVX_RT_REFLECTION_CONSTANTS_BINDING);
    const RHIBindingLayoutEntry* reflectionMaterialBinding = FindLayoutEntry(reflectionSetLayout, RTReflectionBindings::RVX_RT_REFLECTION_MATERIAL_METADATA_BINDING);
    const RHIBindingLayoutEntry* reflectionMaterialTexturesBinding = FindLayoutEntry(reflectionSetLayout, RTReflectionBindings::RVX_RT_REFLECTION_MATERIAL_TEXTURES_BINDING);
    const RHIBindingLayoutEntry* reflectionPreviousHistoryBinding = FindLayoutEntry(reflectionSetLayout, RTReflectionBindings::RVX_RT_REFLECTION_PREVIOUS_HISTORY_BINDING);
    const RHIBindingLayoutEntry* reflectionPreviousDepthHistoryBinding = FindLayoutEntry(reflectionSetLayout, RTReflectionBindings::RVX_RT_REFLECTION_PREVIOUS_DEPTH_BINDING);
    const RHIBindingLayoutEntry* reflectionCurrentDepthHistoryBinding = FindLayoutEntry(reflectionSetLayout, RTReflectionBindings::RVX_RT_REFLECTION_OUTPUT_DEPTH_BINDING);
    const RHIBindingLayoutEntry* reflectionPreviousNormalHistoryBinding = FindLayoutEntry(reflectionSetLayout, RTReflectionBindings::RVX_RT_REFLECTION_PREVIOUS_NORMAL_BINDING);
    const RHIBindingLayoutEntry* reflectionCurrentNormalHistoryBinding = FindLayoutEntry(reflectionSetLayout, RTReflectionBindings::RVX_RT_REFLECTION_OUTPUT_NORMAL_BINDING);
    const RHIBindingLayoutEntry* reflectionGeometryMetadataBinding = FindLayoutEntry(reflectionSetLayout, RTReflectionBindings::RVX_RT_REFLECTION_GEOMETRY_METADATA_BINDING);
    const RHIBindingLayoutEntry* reflectionIndexBuffersBinding = FindLayoutEntry(reflectionSetLayout, RTReflectionBindings::RVX_RT_REFLECTION_INDEX_BUFFERS_BINDING);
    const RHIBindingLayoutEntry* reflectionUVBuffersBinding = FindLayoutEntry(reflectionSetLayout, RTReflectionBindings::RVX_RT_REFLECTION_UV_BUFFERS_BINDING);
    const RHIBindingLayoutEntry* reflectionNormalBuffersBinding = FindLayoutEntry(reflectionSetLayout, RTReflectionBindings::RVX_RT_REFLECTION_NORMAL_BUFFERS_BINDING);
    const RHIBindingLayoutEntry* reflectionTangentBuffersBinding = FindLayoutEntry(reflectionSetLayout, RTReflectionBindings::RVX_RT_REFLECTION_TANGENT_BUFFERS_BINDING);
    const RHIBindingLayoutEntry* reflectionVelocityBinding = FindLayoutEntry(reflectionSetLayout, RTReflectionBindings::RVX_RT_REFLECTION_SCENE_VELOCITY_BINDING);
    const RHIBindingLayoutEntry* reflectionExposureStateBinding = FindLayoutEntry(reflectionSetLayout, RTReflectionBindings::RVX_RT_REFLECTION_EXPOSURE_STATE_BINDING);
    ASSERT_NE(reflectionTlasBinding, nullptr);
    ASSERT_NE(reflectionOutputBinding, nullptr);
    ASSERT_NE(reflectionSceneColorBinding, nullptr);
    ASSERT_NE(reflectionDepthBinding, nullptr);
    ASSERT_NE(reflectionConstantsBinding, nullptr);
    ASSERT_NE(reflectionMaterialBinding, nullptr);
    ASSERT_NE(reflectionMaterialTexturesBinding, nullptr);
    ASSERT_NE(reflectionPreviousHistoryBinding, nullptr);
    ASSERT_NE(reflectionPreviousDepthHistoryBinding, nullptr);
    ASSERT_NE(reflectionCurrentDepthHistoryBinding, nullptr);
    ASSERT_NE(reflectionPreviousNormalHistoryBinding, nullptr);
    ASSERT_NE(reflectionCurrentNormalHistoryBinding, nullptr);
    ASSERT_NE(reflectionGeometryMetadataBinding, nullptr);
    ASSERT_NE(reflectionIndexBuffersBinding, nullptr);
    ASSERT_NE(reflectionUVBuffersBinding, nullptr);
    ASSERT_NE(reflectionNormalBuffersBinding, nullptr);
    ASSERT_NE(reflectionTangentBuffersBinding, nullptr);
    ASSERT_NE(reflectionVelocityBinding, nullptr);
    ASSERT_NE(reflectionExposureStateBinding, nullptr);
    EXPECT_EQ(reflectionTlasBinding->type, RHIBindingType::AccelerationStructure);
    EXPECT_EQ(reflectionOutputBinding->type, RHIBindingType::StorageTexture);
    EXPECT_EQ(reflectionSceneColorBinding->type, RHIBindingType::SampledTexture);
    EXPECT_EQ(reflectionDepthBinding->type, RHIBindingType::SampledTexture);
    EXPECT_EQ(reflectionConstantsBinding->type, RHIBindingType::UniformBuffer);
    EXPECT_EQ(reflectionMaterialBinding->type, RHIBindingType::ShaderResourceBuffer);
    EXPECT_EQ(reflectionMaterialTexturesBinding->type, RHIBindingType::SampledTexture);
    EXPECT_EQ(reflectionMaterialTexturesBinding->count, RTReflectionBindings::RVX_RT_REFLECTION_MAX_MATERIAL_TEXTURES);
    EXPECT_EQ(reflectionPreviousHistoryBinding->type, RHIBindingType::SampledTexture);
    EXPECT_EQ(reflectionPreviousDepthHistoryBinding->type, RHIBindingType::SampledTexture);
    EXPECT_EQ(reflectionCurrentDepthHistoryBinding->type, RHIBindingType::StorageTexture);
    EXPECT_EQ(reflectionPreviousNormalHistoryBinding->type, RHIBindingType::SampledTexture);
    EXPECT_EQ(reflectionCurrentNormalHistoryBinding->type, RHIBindingType::StorageTexture);
    EXPECT_EQ(reflectionGeometryMetadataBinding->type, RHIBindingType::ShaderResourceBuffer);
    EXPECT_EQ(reflectionIndexBuffersBinding->type, RHIBindingType::ShaderResourceBuffer);
    EXPECT_EQ(reflectionIndexBuffersBinding->count, RTReflectionBindings::RVX_RT_REFLECTION_MAX_GEOMETRY_BUFFERS);
    EXPECT_EQ(reflectionUVBuffersBinding->type, RHIBindingType::ShaderResourceBuffer);
    EXPECT_EQ(reflectionUVBuffersBinding->count, RTReflectionBindings::RVX_RT_REFLECTION_MAX_GEOMETRY_BUFFERS);
    EXPECT_EQ(reflectionNormalBuffersBinding->type, RHIBindingType::ShaderResourceBuffer);
    EXPECT_EQ(reflectionNormalBuffersBinding->count, RTReflectionBindings::RVX_RT_REFLECTION_MAX_GEOMETRY_BUFFERS);
    EXPECT_EQ(reflectionTangentBuffersBinding->type, RHIBindingType::ShaderResourceBuffer);
    EXPECT_EQ(reflectionTangentBuffersBinding->count, RTReflectionBindings::RVX_RT_REFLECTION_MAX_GEOMETRY_BUFFERS);
    EXPECT_EQ(reflectionVelocityBinding->type, RHIBindingType::SampledTexture);
    EXPECT_EQ(reflectionExposureStateBinding->type, RHIBindingType::ShaderResourceBuffer);
    EXPECT_EQ(reflectionExposureStateBinding->visibility, RHIShaderStage::AllRayTracing);

    const RHIDescriptorSetLayout* reflectionDenoiseSetLayout = cache.GetRayTracedReflectionDenoiseSetLayout();
    ASSERT_NE(reflectionDenoiseSetLayout, nullptr);
    ASSERT_EQ(reflectionDenoiseSetLayout->GetEntries().size(), 4u);
    const RHIBindingLayoutEntry* denoiseConstantsBinding = FindLayoutEntry(reflectionDenoiseSetLayout, 0);
    const RHIBindingLayoutEntry* denoiseReflectionBinding = FindLayoutEntry(reflectionDenoiseSetLayout, 1);
    const RHIBindingLayoutEntry* denoiseDepthBinding = FindLayoutEntry(reflectionDenoiseSetLayout, 2);
    const RHIBindingLayoutEntry* denoiseNormalGuideBinding = FindLayoutEntry(reflectionDenoiseSetLayout, 3);
    ASSERT_NE(denoiseConstantsBinding, nullptr);
    ASSERT_NE(denoiseReflectionBinding, nullptr);
    ASSERT_NE(denoiseDepthBinding, nullptr);
    ASSERT_NE(denoiseNormalGuideBinding, nullptr);
    EXPECT_EQ(denoiseConstantsBinding->type, RHIBindingType::UniformBuffer);
    EXPECT_EQ(denoiseReflectionBinding->type, RHIBindingType::SampledTexture);
    EXPECT_EQ(denoiseDepthBinding->type, RHIBindingType::SampledTexture);
    EXPECT_EQ(denoiseNormalGuideBinding->type, RHIBindingType::SampledTexture);

    cache.Shutdown();
}

TEST(DX12Validation, RayTracingPipelineRejectsRecursionDepthAboveDeviceLimit)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);

    const RHICapabilities& caps = device->GetCapabilities();
    if (!CanRunOptionalDXRQualification(caps))
    {
        return;
    }

    ASSERT_GT(caps.maxRayRecursionDepth, 0u);

    constexpr const char* kRayGen = R"(
        [shader("raygeneration")]
        void RayGen()
        {
        }
    )";

    RHIShaderRef rayGenShader = CompileInlineDXRShader(*device,
                                                       RHIShaderStage::RayGeneration,
                                                       "RayGen",
                                                       kRayGen,
                                                       "RecursionLimitDXRRayGen");
    ASSERT_NE(rayGenShader.Get(), nullptr);

    RHIPipelineLayoutDesc pipelineLayoutDesc;
    pipelineLayoutDesc.debugName = "RecursionLimitDXRPipelineLayout";
    RHIPipelineLayoutRef pipelineLayout = device->CreatePipelineLayout(pipelineLayoutDesc);
    ASSERT_NE(pipelineLayout.Get(), nullptr);

    RHIRayTracingShaderGroupDesc rayGenGroup;
    rayGenGroup.type = RHIRayTracingShaderGroupType::General;
    rayGenGroup.exportName = "RayGen";
    rayGenGroup.generalShader = rayGenShader.Get();

    RHIRayTracingPipelineDesc pipelineDesc;
    pipelineDesc.pipelineLayout = pipelineLayout.Get();
    pipelineDesc.shaderGroups.push_back(rayGenGroup);
    pipelineDesc.maxRecursionDepth = caps.maxRayRecursionDepth + 1u;
    pipelineDesc.maxPayloadSize = sizeof(uint32);
    pipelineDesc.maxAttributeSize = sizeof(float) * 2;
    pipelineDesc.debugName = "RecursionLimitDXRPipeline";

    EXPECT_EQ(device->CreateRayTracingPipeline(pipelineDesc).Get(), nullptr);
}

TEST(DX12Validation, RayTracingMinimalPipelineBuildsASAndSubmitsDispatch)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);

    if (!CanRunOptionalDXRQualification(device->GetCapabilities()))
    {
        return;
    }

    constexpr const char* kMinimalRayGen = R"(
        [shader("raygeneration")]
        void RayGen()
        {
        }
    )";

    RHIShaderRef rayGenShader = CompileInlineDXRShader(*device,
                                                       RHIShaderStage::RayGeneration,
                                                       "RayGen",
                                                       kMinimalRayGen,
                                                       "MinimalDXRRayGen");
    ASSERT_NE(rayGenShader.Get(), nullptr);

    RHIPipelineLayoutDesc pipelineLayoutDesc;
    pipelineLayoutDesc.debugName = "MinimalDXRPipelineLayout";
    RHIPipelineLayoutRef pipelineLayout = device->CreatePipelineLayout(pipelineLayoutDesc);
    ASSERT_NE(pipelineLayout.Get(), nullptr);

    RHIRayTracingShaderGroupDesc rayGenGroup;
    rayGenGroup.type = RHIRayTracingShaderGroupType::General;
    rayGenGroup.exportName = "RayGen";
    rayGenGroup.generalShader = rayGenShader.Get();

    RHIRayTracingPipelineDesc pipelineDesc;
    pipelineDesc.pipelineLayout = pipelineLayout.Get();
    pipelineDesc.shaderGroups.push_back(rayGenGroup);
    pipelineDesc.maxRecursionDepth = 1;
    pipelineDesc.maxPayloadSize = 4;
    pipelineDesc.maxAttributeSize = 8;
    pipelineDesc.debugName = "MinimalDXRPipeline";
    RHIPipelineRef pipeline = device->CreateRayTracingPipeline(pipelineDesc);
    ASSERT_NE(pipeline.Get(), nullptr);
    EXPECT_TRUE(pipeline->IsRayTracing());
    EXPECT_EQ(pipeline->GetRayTracingShaderGroupCount(), 1u);

    RHIShaderTableDesc shaderTableDesc;
    shaderTableDesc.rayTracingPipelineOwner = pipeline;
    shaderTableDesc.rayGenerationRecords.push_back(RHIShaderTableRecord{0});
    shaderTableDesc.debugName = "MinimalDXRShaderTable";
    RHIShaderTableRef shaderTable = device->CreateShaderTable(shaderTableDesc);
    ASSERT_NE(shaderTable.Get(), nullptr);
    EXPECT_EQ(shaderTable->GetRayGenerationRecordCount(), 1u);

    const float vertices[9] =
    {
        0.0f, 0.0f, 0.0f,
        1.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f
    };

    RHIBufferDesc vertexBufferDesc;
    vertexBufferDesc.size = sizeof(vertices);
    vertexBufferDesc.usage = RHIBufferUsage::Vertex | RHIBufferUsage::ShaderResource | RHIBufferUsage::AccelerationStructureInput | RHIBufferUsage::DeviceAddress;
    vertexBufferDesc.memoryType = RHIMemoryType::Upload;
    vertexBufferDesc.stride = sizeof(float) * 3;
    vertexBufferDesc.debugName = "MinimalDXRVertices";
    RHIBufferRef vertexBuffer = device->CreateBuffer(vertexBufferDesc);
    ASSERT_NE(vertexBuffer.Get(), nullptr);
    void* vertexData = vertexBuffer->Map();
    ASSERT_NE(vertexData, nullptr);
    std::memcpy(vertexData, vertices, sizeof(vertices));
    vertexBuffer->Unmap();

    RHIRayTracingGeometryDesc geometryDesc;
    geometryDesc.type = RHIRayTracingGeometryType::Triangles;
    geometryDesc.flags = RHIRayTracingGeometryFlags::Opaque;
    geometryDesc.triangles.vertexBuffer = vertexBuffer.Get();
    geometryDesc.triangles.vertexStride = sizeof(float) * 3;
    geometryDesc.triangles.vertexFormat = RHIFormat::RGB32_FLOAT;
    geometryDesc.triangles.vertexCount = 3;

    RHIBottomLevelASDesc blasDesc;
    blasDesc.geometries.push_back(geometryDesc);
    blasDesc.buildFlags = RHIAccelerationStructureBuildFlags::PreferFastTrace;
    blasDesc.debugName = "MinimalDXRBLASBuild";
    RHIAccelerationStructureBuildSizes blasSizes = device->GetBottomLevelASBuildSizes(blasDesc);
    ASSERT_TRUE(blasSizes.IsValid());

    RHIAccelerationStructureDesc blasResourceDesc;
    blasResourceDesc.type = RHIAccelerationStructureType::BottomLevel;
    blasResourceDesc.size = blasSizes.accelerationStructureSize;
    blasResourceDesc.debugName = "MinimalDXRBLAS";
    RHIAccelerationStructureRef blas = device->CreateAccelerationStructure(blasResourceDesc);
    ASSERT_NE(blas.Get(), nullptr);
    ASSERT_NE(blas->GetGPUVirtualAddress(), 0u);

    RHIBufferDesc blasScratchDesc;
    blasScratchDesc.size = blasSizes.buildScratchSize;
    blasScratchDesc.usage = RHIBufferUsage::UnorderedAccess | RHIBufferUsage::DeviceAddress;
    blasScratchDesc.memoryType = RHIMemoryType::Default;
    blasScratchDesc.debugName = "MinimalDXRBLASScratch";
    RHIBufferRef blasScratch = device->CreateBuffer(blasScratchDesc);
    ASSERT_NE(blasScratch.Get(), nullptr);

    RHIRayTracingInstanceDesc instanceDesc;
    instanceDesc.bottomLevel = blas.Get();
    instanceDesc.instanceId = 0;
    instanceDesc.instanceMask = 0xFF;
    instanceDesc.instanceContributionToHitGroupIndex = 0;
    RHIRayTracingInstanceRecord instanceRecord = PackRHIRayTracingInstanceRecord(
        instanceDesc,
        blas->GetGPUVirtualAddress());

    RHIBufferDesc instanceBufferDesc;
    instanceBufferDesc.size = sizeof(instanceRecord);
    instanceBufferDesc.usage = RHIBufferUsage::ShaderResource | RHIBufferUsage::AccelerationStructureInput | RHIBufferUsage::DeviceAddress;
    instanceBufferDesc.memoryType = RHIMemoryType::Upload;
    instanceBufferDesc.stride = sizeof(instanceRecord);
    instanceBufferDesc.debugName = "MinimalDXRInstanceBuffer";
    RHIBufferRef instanceBuffer = device->CreateBuffer(instanceBufferDesc);
    ASSERT_NE(instanceBuffer.Get(), nullptr);
    void* instanceData = instanceBuffer->Map();
    ASSERT_NE(instanceData, nullptr);
    std::memcpy(instanceData, &instanceRecord, sizeof(instanceRecord));
    instanceBuffer->Unmap();

    RHITopLevelASDesc tlasDesc;
    tlasDesc.instanceBuffer = instanceBuffer.Get();
    tlasDesc.instanceCount = 1;
    tlasDesc.buildFlags = RHIAccelerationStructureBuildFlags::PreferFastTrace;
    tlasDesc.debugName = "MinimalDXRTLASBuild";
    RHIAccelerationStructureBuildSizes tlasSizes = device->GetTopLevelASBuildSizes(tlasDesc);
    ASSERT_TRUE(tlasSizes.IsValid());

    RHIAccelerationStructureDesc tlasResourceDesc;
    tlasResourceDesc.type = RHIAccelerationStructureType::TopLevel;
    tlasResourceDesc.size = tlasSizes.accelerationStructureSize;
    tlasResourceDesc.debugName = "MinimalDXRTLAS";
    RHIAccelerationStructureRef tlas = device->CreateAccelerationStructure(tlasResourceDesc);
    ASSERT_NE(tlas.Get(), nullptr);
    ASSERT_NE(tlas->GetGPUVirtualAddress(), 0u);

    RHIBufferDesc tlasScratchDesc;
    tlasScratchDesc.size = tlasSizes.buildScratchSize;
    tlasScratchDesc.usage = RHIBufferUsage::UnorderedAccess | RHIBufferUsage::DeviceAddress;
    tlasScratchDesc.memoryType = RHIMemoryType::Default;
    tlasScratchDesc.debugName = "MinimalDXRTLASScratch";
    RHIBufferRef tlasScratch = device->CreateBuffer(tlasScratchDesc);
    ASSERT_NE(tlasScratch.Get(), nullptr);

    RHICommandContextRef ctx = device->CreateCommandContext(RHICommandQueueType::Graphics);
    ASSERT_NE(ctx.Get(), nullptr);
    ctx->Begin();
    ctx->BufferBarrier({blasScratch.Get(), RHIResourceState::Common, RHIResourceState::UnorderedAccess});
    ctx->BuildBottomLevelAccelerationStructure(blas.Get(), blasDesc, blasScratch.Get());
    ctx->BufferBarrier({tlasScratch.Get(), RHIResourceState::Common, RHIResourceState::UnorderedAccess});
    ctx->BuildTopLevelAccelerationStructure(tlas.Get(), tlasDesc, tlasScratch.Get());
    ctx->SetPipeline(pipeline.Get());
    ctx->DispatchRays({shaderTable.Get(), 1, 1, 1});
    ctx->End();

    RHIFenceRef fence = device->CreateFence(0);
    ASSERT_NE(fence.Get(), nullptr);
    const uint64 submittedValue = device->SubmitCommandContext(ctx.Get(), fence.Get());
    ASSERT_NE(submittedValue, 0u);
    device->WaitForFence(fence.Get(), submittedValue);
    EXPECT_GE(fence->GetCompletedValue(), submittedValue);
    device->WaitIdle();
}

TEST(DX12Validation, RayTracingDescriptorSetWritesStorageTexture)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);

    if (!CanRunOptionalDXRQualification(device->GetCapabilities()))
    {
        return;
    }

    constexpr uint32 kExpectedPixel = 0x5A17C0DEu;
    constexpr uint32 kReadbackRowPitch = 256u;
    constexpr const char* kStorageTextureRayGen = R"(
        RWTexture2D<uint> gOutput : register(u0, space0);

        [shader("raygeneration")]
        void RayGen()
        {
            gOutput[DispatchRaysIndex().xy] = 0x5A17C0DEu;
        }
    )";

    RHIShaderRef rayGenShader = CompileInlineDXRShader(*device,
                                                       RHIShaderStage::RayGeneration,
                                                       "RayGen",
                                                       kStorageTextureRayGen,
                                                       "StorageTextureDXRRayGen");
    ASSERT_NE(rayGenShader.Get(), nullptr);

    RHIDescriptorSetLayoutDesc setLayoutDesc;
    setLayoutDesc.AddBinding(0, RHIBindingType::StorageTexture, RHIShaderStage::AllRayTracing);
    setLayoutDesc.debugName = "StorageTextureDXRSetLayout";
    RHIDescriptorSetLayoutRef setLayout = device->CreateDescriptorSetLayout(setLayoutDesc);
    ASSERT_NE(setLayout.Get(), nullptr);

    RHIPipelineLayoutDesc pipelineLayoutDesc;
    pipelineLayoutDesc.setLayouts.push_back(setLayout.Get());
    pipelineLayoutDesc.debugName = "StorageTextureDXRPipelineLayout";
    RHIPipelineLayoutRef pipelineLayout = device->CreatePipelineLayout(pipelineLayoutDesc);
    ASSERT_NE(pipelineLayout.Get(), nullptr);

    RHIRayTracingShaderGroupDesc rayGenGroup;
    rayGenGroup.type = RHIRayTracingShaderGroupType::General;
    rayGenGroup.exportName = "RayGen";
    rayGenGroup.generalShader = rayGenShader.Get();

    RHIRayTracingPipelineDesc pipelineDesc;
    pipelineDesc.pipelineLayout = pipelineLayout.Get();
    pipelineDesc.shaderGroups.push_back(rayGenGroup);
    pipelineDesc.maxRecursionDepth = 1;
    pipelineDesc.maxPayloadSize = 4;
    pipelineDesc.maxAttributeSize = 8;
    pipelineDesc.debugName = "StorageTextureDXRPipeline";
    RHIPipelineRef pipeline = device->CreateRayTracingPipeline(pipelineDesc);
    ASSERT_NE(pipeline.Get(), nullptr);
    ASSERT_TRUE(pipeline->IsRayTracing());

    RHIShaderTableDesc shaderTableDesc;
    shaderTableDesc.rayTracingPipelineOwner = pipeline;
    shaderTableDesc.rayGenerationRecords.push_back(RHIShaderTableRecord{0});
    shaderTableDesc.debugName = "StorageTextureDXRShaderTable";
    RHIShaderTableRef shaderTable = device->CreateShaderTable(shaderTableDesc);
    ASSERT_NE(shaderTable.Get(), nullptr);

    RHITextureDesc outputDesc = RHITextureDesc::Texture2D(
        1,
        1,
        RHIFormat::R32_UINT,
        RHITextureUsage::UnorderedAccess | RHITextureUsage::CopySrc);
    outputDesc.debugName = "StorageTextureDXROutput";
    RHITextureRef outputTexture = device->CreateTexture(outputDesc);
    ASSERT_NE(outputTexture.Get(), nullptr);

    RHITextureViewDesc outputViewDesc;
    outputViewDesc.type = RHITextureViewType::UnorderedAccess;
    outputViewDesc.format = RHIFormat::R32_UINT;
    outputViewDesc.dimension = RHITextureDimension::Texture2D;
    outputViewDesc.debugName = "StorageTextureDXROutputUAV";
    RHITextureViewRef outputView = device->CreateTextureView(outputTexture.Get(), outputViewDesc);
    ASSERT_NE(outputView.Get(), nullptr);

    RHIDescriptorSetDesc descriptorDesc;
    descriptorDesc.layout = setLayout.Get();
    descriptorDesc.debugName = "StorageTextureDXRDescriptorSet";
    descriptorDesc.BindTexture(0, outputView.Get());
    RHIDescriptorSetRef descriptorSet = device->CreateDescriptorSet(descriptorDesc);
    ASSERT_NE(descriptorSet.Get(), nullptr);

    RHIBufferDesc readbackDesc;
    readbackDesc.size = kReadbackRowPitch;
    readbackDesc.usage = RHIBufferUsage::CopyDst;
    readbackDesc.memoryType = RHIMemoryType::Readback;
    readbackDesc.debugName = "StorageTextureDXRReadback";
    RHIBufferRef readbackBuffer = device->CreateBuffer(readbackDesc);
    ASSERT_NE(readbackBuffer.Get(), nullptr);

    RHICommandContextRef ctx = device->CreateCommandContext(RHICommandQueueType::Graphics);
    ASSERT_NE(ctx.Get(), nullptr);
    ctx->Begin();
    ctx->TextureBarrier(outputTexture.Get(), RHIResourceState::Common, RHIResourceState::UnorderedAccess);
    ctx->SetPipeline(pipeline.Get());
    ctx->SetDescriptorSet(0, descriptorSet.Get());
    ctx->DispatchRays({shaderTable.Get(), 1, 1, 1});
    ctx->TextureBarrier(outputTexture.Get(), RHIResourceState::UnorderedAccess, RHIResourceState::CopySource);

    RHIBufferTextureCopyDesc copyDesc;
    copyDesc.bufferRowPitch = kReadbackRowPitch;
    copyDesc.textureRegion = RHIRect{0, 0, 1, 1};
    ctx->CopyTextureToBuffer(outputTexture.Get(), readbackBuffer.Get(), copyDesc);
    ctx->End();

    RHIFenceRef fence = device->CreateFence(0);
    ASSERT_NE(fence.Get(), nullptr);
    const uint64 submittedValue = device->SubmitCommandContext(ctx.Get(), fence.Get());
    ASSERT_NE(submittedValue, 0u);
    device->WaitForFence(fence.Get(), submittedValue);
    EXPECT_GE(fence->GetCompletedValue(), submittedValue);

    void* mappedReadback = readbackBuffer->Map();
    ASSERT_NE(mappedReadback, nullptr);
    const uint32 observedPixel = *static_cast<const uint32*>(mappedReadback);
    readbackBuffer->Unmap();
    EXPECT_EQ(observedPixel, kExpectedPixel);
    device->WaitIdle();
}

TEST(DX12Validation, RayTracingTraceRayHitsTriangleAndWritesClosestHitPayload)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);

    if (!CanRunOptionalDXRQualification(device->GetCapabilities()))
    {
        return;
    }

    constexpr uint32 kClosestHitValue = 0xA11CE123u;
    constexpr uint32 kReadbackRowPitch = 256u;
    constexpr const char* kTraceRayShader = R"(
        RaytracingAccelerationStructure gScene : register(t0, space0);
        RWTexture2D<uint> gOutput : register(u1, space0);

        struct Payload
        {
            uint value;
        };

        [shader("raygeneration")]
        void RayGen()
        {
            RayDesc ray;
            ray.Origin = float3(0.25f, 0.25f, -1.0f);
            ray.Direction = float3(0.0f, 0.0f, 1.0f);
            ray.TMin = 0.0f;
            ray.TMax = 10.0f;

            Payload payload;
            payload.value = 0u;
            TraceRay(gScene, RAY_FLAG_NONE, 0xFF, 0, 1, 0, ray, payload);
            gOutput[DispatchRaysIndex().xy] = payload.value;
        }

        [shader("miss")]
        void Miss(inout Payload payload)
        {
            payload.value = 0xBAD00000u;
        }

        [shader("closesthit")]
        void ClosestHit(inout Payload payload, BuiltInTriangleIntersectionAttributes attributes)
        {
            payload.value = 0xA11CE123u;
        }
    )";

    RHIShaderRef rayGenShader = CompileInlineDXRShader(*device,
                                                       RHIShaderStage::RayGeneration,
                                                       "RayGen",
                                                       kTraceRayShader,
                                                       "TraceRayHitRayGen");
    ASSERT_NE(rayGenShader.Get(), nullptr);
    RHIShaderRef missShader = CompileInlineDXRShader(*device,
                                                     RHIShaderStage::Miss,
                                                     "Miss",
                                                     kTraceRayShader,
                                                     "TraceRayHitMiss");
    ASSERT_NE(missShader.Get(), nullptr);
    RHIShaderRef closestHitShader = CompileInlineDXRShader(*device,
                                                           RHIShaderStage::ClosestHit,
                                                           "ClosestHit",
                                                           kTraceRayShader,
                                                           "TraceRayHitClosestHit");
    ASSERT_NE(closestHitShader.Get(), nullptr);

    RHIDescriptorSetLayoutDesc setLayoutDesc;
    setLayoutDesc.AddBinding(0, RHIBindingType::AccelerationStructure, RHIShaderStage::AllRayTracing);
    setLayoutDesc.AddBinding(1, RHIBindingType::StorageTexture, RHIShaderStage::AllRayTracing);
    setLayoutDesc.debugName = "TraceRayHitSetLayout";
    RHIDescriptorSetLayoutRef setLayout = device->CreateDescriptorSetLayout(setLayoutDesc);
    ASSERT_NE(setLayout.Get(), nullptr);

    RHIPipelineLayoutDesc pipelineLayoutDesc;
    pipelineLayoutDesc.setLayouts.push_back(setLayout.Get());
    pipelineLayoutDesc.debugName = "TraceRayHitPipelineLayout";
    RHIPipelineLayoutRef pipelineLayout = device->CreatePipelineLayout(pipelineLayoutDesc);
    ASSERT_NE(pipelineLayout.Get(), nullptr);

    RHIRayTracingShaderGroupDesc rayGenGroup;
    rayGenGroup.type = RHIRayTracingShaderGroupType::General;
    rayGenGroup.exportName = "RayGen";
    rayGenGroup.generalShader = rayGenShader.Get();

    RHIRayTracingShaderGroupDesc missGroup;
    missGroup.type = RHIRayTracingShaderGroupType::General;
    missGroup.exportName = "Miss";
    missGroup.generalShader = missShader.Get();

    RHIRayTracingShaderGroupDesc hitGroup;
    hitGroup.type = RHIRayTracingShaderGroupType::TrianglesHitGroup;
    hitGroup.exportName = "PrimaryHitGroup";
    hitGroup.closestHitShader = closestHitShader.Get();

    RHIRayTracingPipelineDesc pipelineDesc;
    pipelineDesc.pipelineLayout = pipelineLayout.Get();
    pipelineDesc.shaderGroups.push_back(rayGenGroup);
    pipelineDesc.shaderGroups.push_back(missGroup);
    pipelineDesc.shaderGroups.push_back(hitGroup);
    pipelineDesc.maxRecursionDepth = 1;
    pipelineDesc.maxPayloadSize = sizeof(uint32);
    pipelineDesc.maxAttributeSize = sizeof(float) * 2;
    pipelineDesc.debugName = "TraceRayHitPipeline";
    RHIPipelineRef pipeline = device->CreateRayTracingPipeline(pipelineDesc);
    ASSERT_NE(pipeline.Get(), nullptr);
    ASSERT_TRUE(pipeline->IsRayTracing());
    ASSERT_EQ(pipeline->GetRayTracingShaderGroupCount(), 3u);
    EXPECT_FALSE(pipeline->IsRayTracingHitGroup(0));
    EXPECT_FALSE(pipeline->IsRayTracingHitGroup(1));
    EXPECT_TRUE(pipeline->IsRayTracingHitGroup(2));

    RHIShaderTableDesc shaderTableDesc;
    shaderTableDesc.rayTracingPipelineOwner = pipeline;
    shaderTableDesc.rayGenerationRecords.push_back(RHIShaderTableRecord{0});
    shaderTableDesc.missRecords.push_back(RHIShaderTableRecord{1});
    shaderTableDesc.hitGroupRecords.push_back(RHIShaderTableRecord{2});
    shaderTableDesc.debugName = "TraceRayHitShaderTable";
    RHIShaderTableRef shaderTable = device->CreateShaderTable(shaderTableDesc);
    ASSERT_NE(shaderTable.Get(), nullptr);
    EXPECT_EQ(shaderTable->GetRayGenerationRecordCount(), 1u);
    EXPECT_EQ(shaderTable->GetMissRecordCount(), 1u);
    EXPECT_EQ(shaderTable->GetHitGroupRecordCount(), 1u);

    const float vertices[9] =
    {
        0.0f, 0.0f, 0.0f,
        1.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f
    };

    RHIBufferDesc vertexBufferDesc;
    vertexBufferDesc.size = sizeof(vertices);
    vertexBufferDesc.usage = RHIBufferUsage::Vertex | RHIBufferUsage::ShaderResource | RHIBufferUsage::AccelerationStructureInput | RHIBufferUsage::DeviceAddress;
    vertexBufferDesc.memoryType = RHIMemoryType::Upload;
    vertexBufferDesc.stride = sizeof(float) * 3;
    vertexBufferDesc.debugName = "TraceRayHitVertices";
    RHIBufferRef vertexBuffer = device->CreateBuffer(vertexBufferDesc);
    ASSERT_NE(vertexBuffer.Get(), nullptr);
    void* vertexData = vertexBuffer->Map();
    ASSERT_NE(vertexData, nullptr);
    std::memcpy(vertexData, vertices, sizeof(vertices));
    vertexBuffer->Unmap();

    RHIRayTracingGeometryDesc geometryDesc;
    geometryDesc.type = RHIRayTracingGeometryType::Triangles;
    geometryDesc.flags = RHIRayTracingGeometryFlags::Opaque;
    geometryDesc.triangles.vertexBuffer = vertexBuffer.Get();
    geometryDesc.triangles.vertexStride = sizeof(float) * 3;
    geometryDesc.triangles.vertexFormat = RHIFormat::RGB32_FLOAT;
    geometryDesc.triangles.vertexCount = 3;

    RHIBottomLevelASDesc blasDesc;
    blasDesc.geometries.push_back(geometryDesc);
    blasDesc.buildFlags = RHIAccelerationStructureBuildFlags::PreferFastTrace;
    blasDesc.debugName = "TraceRayHitBLASBuild";
    RHIAccelerationStructureBuildSizes blasSizes = device->GetBottomLevelASBuildSizes(blasDesc);
    ASSERT_TRUE(blasSizes.IsValid());

    RHIAccelerationStructureDesc blasResourceDesc;
    blasResourceDesc.type = RHIAccelerationStructureType::BottomLevel;
    blasResourceDesc.size = blasSizes.accelerationStructureSize;
    blasResourceDesc.debugName = "TraceRayHitBLAS";
    RHIAccelerationStructureRef blas = device->CreateAccelerationStructure(blasResourceDesc);
    ASSERT_NE(blas.Get(), nullptr);
    ASSERT_NE(blas->GetGPUVirtualAddress(), 0u);

    RHIBufferDesc blasScratchDesc;
    blasScratchDesc.size = blasSizes.buildScratchSize;
    blasScratchDesc.usage = RHIBufferUsage::UnorderedAccess | RHIBufferUsage::DeviceAddress;
    blasScratchDesc.memoryType = RHIMemoryType::Default;
    blasScratchDesc.debugName = "TraceRayHitBLASScratch";
    RHIBufferRef blasScratch = device->CreateBuffer(blasScratchDesc);
    ASSERT_NE(blasScratch.Get(), nullptr);

    RHIRayTracingInstanceDesc instanceDesc;
    instanceDesc.bottomLevel = blas.Get();
    instanceDesc.instanceId = 0;
    instanceDesc.instanceMask = 0xFF;
    instanceDesc.instanceContributionToHitGroupIndex = 0;
    RHIRayTracingInstanceRecord instanceRecord = PackRHIRayTracingInstanceRecord(
        instanceDesc,
        blas->GetGPUVirtualAddress());

    RHIBufferDesc instanceBufferDesc;
    instanceBufferDesc.size = sizeof(instanceRecord);
    instanceBufferDesc.usage = RHIBufferUsage::ShaderResource | RHIBufferUsage::AccelerationStructureInput | RHIBufferUsage::DeviceAddress;
    instanceBufferDesc.memoryType = RHIMemoryType::Upload;
    instanceBufferDesc.stride = sizeof(instanceRecord);
    instanceBufferDesc.debugName = "TraceRayHitInstanceBuffer";
    RHIBufferRef instanceBuffer = device->CreateBuffer(instanceBufferDesc);
    ASSERT_NE(instanceBuffer.Get(), nullptr);
    void* instanceData = instanceBuffer->Map();
    ASSERT_NE(instanceData, nullptr);
    std::memcpy(instanceData, &instanceRecord, sizeof(instanceRecord));
    instanceBuffer->Unmap();

    RHITopLevelASDesc tlasDesc;
    tlasDesc.instanceBuffer = instanceBuffer.Get();
    tlasDesc.instanceCount = 1;
    tlasDesc.buildFlags = RHIAccelerationStructureBuildFlags::PreferFastTrace;
    tlasDesc.debugName = "TraceRayHitTLASBuild";
    RHIAccelerationStructureBuildSizes tlasSizes = device->GetTopLevelASBuildSizes(tlasDesc);
    ASSERT_TRUE(tlasSizes.IsValid());

    RHIAccelerationStructureDesc tlasResourceDesc;
    tlasResourceDesc.type = RHIAccelerationStructureType::TopLevel;
    tlasResourceDesc.size = tlasSizes.accelerationStructureSize;
    tlasResourceDesc.debugName = "TraceRayHitTLAS";
    RHIAccelerationStructureRef tlas = device->CreateAccelerationStructure(tlasResourceDesc);
    ASSERT_NE(tlas.Get(), nullptr);
    ASSERT_NE(tlas->GetGPUVirtualAddress(), 0u);

    RHIBufferDesc tlasScratchDesc;
    tlasScratchDesc.size = tlasSizes.buildScratchSize;
    tlasScratchDesc.usage = RHIBufferUsage::UnorderedAccess | RHIBufferUsage::DeviceAddress;
    tlasScratchDesc.memoryType = RHIMemoryType::Default;
    tlasScratchDesc.debugName = "TraceRayHitTLASScratch";
    RHIBufferRef tlasScratch = device->CreateBuffer(tlasScratchDesc);
    ASSERT_NE(tlasScratch.Get(), nullptr);

    RHITextureDesc outputDesc = RHITextureDesc::Texture2D(
        1,
        1,
        RHIFormat::R32_UINT,
        RHITextureUsage::UnorderedAccess | RHITextureUsage::CopySrc);
    outputDesc.debugName = "TraceRayHitOutput";
    RHITextureRef outputTexture = device->CreateTexture(outputDesc);
    ASSERT_NE(outputTexture.Get(), nullptr);

    RHITextureViewDesc outputViewDesc;
    outputViewDesc.type = RHITextureViewType::UnorderedAccess;
    outputViewDesc.format = RHIFormat::R32_UINT;
    outputViewDesc.dimension = RHITextureDimension::Texture2D;
    outputViewDesc.debugName = "TraceRayHitOutputUAV";
    RHITextureViewRef outputView = device->CreateTextureView(outputTexture.Get(), outputViewDesc);
    ASSERT_NE(outputView.Get(), nullptr);

    RHIDescriptorSetDesc descriptorDesc;
    descriptorDesc.layout = setLayout.Get();
    descriptorDesc.debugName = "TraceRayHitDescriptorSet";
    descriptorDesc.BindAccelerationStructure(0, tlas.Get());
    descriptorDesc.BindTexture(1, outputView.Get());
    RHIDescriptorSetRef descriptorSet = device->CreateDescriptorSet(descriptorDesc);
    ASSERT_NE(descriptorSet.Get(), nullptr);

    RHIBufferDesc readbackDesc;
    readbackDesc.size = kReadbackRowPitch;
    readbackDesc.usage = RHIBufferUsage::CopyDst;
    readbackDesc.memoryType = RHIMemoryType::Readback;
    readbackDesc.debugName = "TraceRayHitReadback";
    RHIBufferRef readbackBuffer = device->CreateBuffer(readbackDesc);
    ASSERT_NE(readbackBuffer.Get(), nullptr);

    RHICommandContextRef ctx = device->CreateCommandContext(RHICommandQueueType::Graphics);
    ASSERT_NE(ctx.Get(), nullptr);
    ctx->Begin();
    ctx->BufferBarrier({blasScratch.Get(), RHIResourceState::Common, RHIResourceState::UnorderedAccess});
    ctx->BuildBottomLevelAccelerationStructure(blas.Get(), blasDesc, blasScratch.Get());
    ctx->BufferBarrier({tlasScratch.Get(), RHIResourceState::Common, RHIResourceState::UnorderedAccess});
    ctx->BuildTopLevelAccelerationStructure(tlas.Get(), tlasDesc, tlasScratch.Get());
    ctx->TextureBarrier(outputTexture.Get(), RHIResourceState::Common, RHIResourceState::UnorderedAccess);
    ctx->SetPipeline(pipeline.Get());
    ctx->SetDescriptorSet(0, descriptorSet.Get());
    ctx->DispatchRays({shaderTable.Get(), 1, 1, 1});
    ctx->TextureBarrier(outputTexture.Get(), RHIResourceState::UnorderedAccess, RHIResourceState::CopySource);

    RHIBufferTextureCopyDesc copyDesc;
    copyDesc.bufferRowPitch = kReadbackRowPitch;
    copyDesc.textureRegion = RHIRect{0, 0, 1, 1};
    ctx->CopyTextureToBuffer(outputTexture.Get(), readbackBuffer.Get(), copyDesc);
    ctx->End();

    RHIFenceRef fence = device->CreateFence(0);
    ASSERT_NE(fence.Get(), nullptr);
    const uint64 submittedValue = device->SubmitCommandContext(ctx.Get(), fence.Get());
    ASSERT_NE(submittedValue, 0u);
    device->WaitForFence(fence.Get(), submittedValue);
    EXPECT_GE(fence->GetCompletedValue(), submittedValue);

    void* mappedReadback = readbackBuffer->Map();
    ASSERT_NE(mappedReadback, nullptr);
    const uint32 observedPixel = *static_cast<const uint32*>(mappedReadback);
    readbackBuffer->Unmap();
    EXPECT_EQ(observedPixel, kClosestHitValue);
    device->WaitIdle();
}

TEST(DX12Validation, RayTracedShadowProductionShaderTracesTriangleAndWritesMask)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);

    if (!CanRunOptionalDXRQualification(device->GetCapabilities()))
    {
        return;
    }

    constexpr uint32 kReadbackRowPitch = 256u;
    constexpr uint64 kConstantBufferAlignment = 256u;
    constexpr uint32 kMaterialAlphaTestFlag = 1u << 0;
    constexpr uint32 kMaterialShadowCasterFlag = 1u << 8;
    constexpr uint32 kAlphaTestEnabledFlag = 1u << 0;
    constexpr uint32 kAlphaHasResolvedBaseColorTextureFlag = 1u << 2;
    constexpr uint32 kAlphaHasUVBufferFlag = 1u << 3;
    constexpr uint32 kAlphaHasIndexBufferFlag = 1u << 4;
    constexpr uint32 kAlphaIndexFormatUInt32Flag = 1u << 5;
    constexpr uint32 kAlphaMagNearestFlag = 1u << 2;

    struct RayTracedShadowTestConstants
    {
        Mat4 inverseViewProjection = Mat4Identity();
        Mat4 previousViewProjection = Mat4Identity();
        Vec4 lightDirectionAndTMax{0.0f, 0.0f, 1.0f, 10.0f};
        Vec4 viewportSizeAndInvSize{1.0f, 1.0f, 1.0f, 1.0f};
        Vec4 depthAndBiasParams{0.0f, 0.001f, 0.0f, 0.0f};
        Vec4 historyReprojectionParams{0.01f, 0.85f, 0.0f, 0.0f};
        Vec4 softShadowParams{0.0f, 0.0f, 1.0f, 0.0f};
        Vec4 rayOptions{255.0f, 0.0f, 0.0f, 0.0f};
    };
    static_assert(sizeof(RayTracedShadowTestConstants) == 224,
                  "RayTracedShadowTestConstants must match RayTracedShadow.hlsl cbuffer layout");

    const std::filesystem::path shaderDir = FindRenderShaderDirectory();
    ASSERT_FALSE(shaderDir.empty()) << "Source/Runtime/Render/Shaders directory not found";

    ShaderProgramProviderFactory providerFactory =
        CreateDevelopmentShaderProgramProviderFactory(shaderDir);
    std::unique_ptr<IShaderProgramProvider> shaderProvider = providerFactory();
    ASSERT_NE(shaderProvider, nullptr);
    PipelineCache cache(*shaderProvider);
    ASSERT_TRUE(cache.Initialize(device.get(), shaderDir.string())) << cache.GetLastError();
    RHIPipeline* pipeline = cache.GetRayTracedShadowPipeline();
    RHIShaderTable* shaderTable = cache.GetRayTracedShadowShaderTable();
    RHIDescriptorSetLayout* setLayout = cache.GetRayTracedShadowSetLayout();
    ASSERT_NE(pipeline, nullptr);
    ASSERT_NE(shaderTable, nullptr);
    ASSERT_NE(setLayout, nullptr);

    RayTracedShadowTestConstants constants;
    const uint64 constantBufferSize = AlignUp(static_cast<uint64>(sizeof(constants)), kConstantBufferAlignment);
    RHIBufferRef constantBuffer = CreateUploadBufferWithData(
        *device,
        constantBufferSize,
        RHIBufferUsage::Constant,
        0,
        &constants,
        sizeof(constants),
        "ProductionShadowConstants");
    ASSERT_NE(constantBuffer.Get(), nullptr);

    RayTracingTestAlphaMetadata alphaMetadata;
    RHIBufferRef alphaMetadataBuffer = CreateUploadBufferWithData(
        *device,
        sizeof(alphaMetadata),
        RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource,
        sizeof(RayTracingTestAlphaMetadata),
        &alphaMetadata,
        sizeof(alphaMetadata),
        "ProductionShadowAlphaMetadata");
    ASSERT_NE(alphaMetadataBuffer.Get(), nullptr);

    RayTracingTestMaterialMetadata materialMetadata;
    materialMetadata.baseColorFactor = Vec4(1.0f, 1.0f, 1.0f, 1.0f);
    materialMetadata.materialFactors = Vec4(1.0f, 1.0f, 0.5f, 1.0f);
    materialMetadata.flags = kMaterialAlphaTestFlag | kMaterialShadowCasterFlag;
    RHIBufferRef materialMetadataBuffer = CreateUploadBufferWithData(
        *device,
        sizeof(materialMetadata),
        RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource,
        sizeof(RayTracingTestMaterialMetadata),
        &materialMetadata,
        sizeof(materialMetadata),
        "ProductionShadowMaterialMetadata");
    ASSERT_NE(materialMetadataBuffer.Get(), nullptr);

    const uint32 fallbackRawBytes[64] = {};
    RHIBufferRef fallbackRawBuffer = CreateUploadBufferWithData(
        *device,
        sizeof(fallbackRawBytes),
        RHIBufferUsage::ShaderResource,
        0,
        fallbackRawBytes,
        sizeof(fallbackRawBytes),
        "ProductionShadowFallbackRawBuffer");
    ASSERT_NE(fallbackRawBuffer.Get(), nullptr);

    const uint32 alphaIndices[3] = {0u, 1u, 2u};
    RHIBufferRef alphaIndexBuffer = CreateUploadBufferWithData(
        *device,
        sizeof(alphaIndices),
        RHIBufferUsage::ShaderResource,
        0,
        alphaIndices,
        sizeof(alphaIndices),
        "ProductionShadowAlphaIndexBuffer");
    ASSERT_NE(alphaIndexBuffer.Get(), nullptr);

    const float alphaUVs[6] =
    {
        0.0f, 0.0f,
        0.0f, 0.0f,
        0.0f, 0.0f
    };
    RHIBufferRef alphaUVBuffer = CreateUploadBufferWithData(
        *device,
        sizeof(alphaUVs),
        RHIBufferUsage::ShaderResource,
        sizeof(float) * 2u,
        alphaUVs,
        sizeof(alphaUVs),
        "ProductionShadowAlphaUVBuffer");
    ASSERT_NE(alphaUVBuffer.Get(), nullptr);
    const float vertices[9] =
    {
        -1.0f, -1.0f, 2.0f,
         1.0f, -1.0f, 2.0f,
         0.0f,  1.0f, 2.0f
    };

    RHIBufferRef vertexBuffer = CreateUploadBufferWithData(
        *device,
        sizeof(vertices),
        RHIBufferUsage::Vertex | RHIBufferUsage::ShaderResource | RHIBufferUsage::AccelerationStructureInput | RHIBufferUsage::DeviceAddress,
        sizeof(float) * 3,
        vertices,
        sizeof(vertices),
        "ProductionShadowVertices");
    ASSERT_NE(vertexBuffer.Get(), nullptr);

    RHIRayTracingGeometryDesc geometryDesc;
    geometryDesc.type = RHIRayTracingGeometryType::Triangles;
    geometryDesc.flags = RHIRayTracingGeometryFlags::None;
    geometryDesc.triangles.vertexBuffer = vertexBuffer.Get();
    geometryDesc.triangles.vertexStride = sizeof(float) * 3;
    geometryDesc.triangles.vertexFormat = RHIFormat::RGB32_FLOAT;
    geometryDesc.triangles.vertexCount = 3;

    RHIBottomLevelASDesc blasDesc;
    blasDesc.geometries.push_back(geometryDesc);
    blasDesc.buildFlags = RHIAccelerationStructureBuildFlags::PreferFastTrace;
    blasDesc.debugName = "ProductionShadowBLASBuild";
    RHIAccelerationStructureBuildSizes blasSizes = device->GetBottomLevelASBuildSizes(blasDesc);
    ASSERT_TRUE(blasSizes.IsValid());

    RHIAccelerationStructureDesc blasResourceDesc;
    blasResourceDesc.type = RHIAccelerationStructureType::BottomLevel;
    blasResourceDesc.size = blasSizes.accelerationStructureSize;
    blasResourceDesc.debugName = "ProductionShadowBLAS";
    RHIAccelerationStructureRef blas = device->CreateAccelerationStructure(blasResourceDesc);
    ASSERT_NE(blas.Get(), nullptr);
    ASSERT_NE(blas->GetGPUVirtualAddress(), 0u);

    RHIBufferDesc blasScratchDesc;
    blasScratchDesc.size = blasSizes.buildScratchSize;
    blasScratchDesc.usage = RHIBufferUsage::UnorderedAccess | RHIBufferUsage::DeviceAddress;
    blasScratchDesc.memoryType = RHIMemoryType::Default;
    blasScratchDesc.debugName = "ProductionShadowBLASScratch";
    RHIBufferRef blasScratch = device->CreateBuffer(blasScratchDesc);
    ASSERT_NE(blasScratch.Get(), nullptr);

    RHIRayTracingInstanceDesc instanceDesc;
    instanceDesc.bottomLevel = blas.Get();
    instanceDesc.instanceId = 0;
    instanceDesc.instanceMask = 0xFF;
    instanceDesc.instanceContributionToHitGroupIndex = 0;
    instanceDesc.flags = RHIRayTracingInstanceFlags::TriangleCullDisable |
                         RHIRayTracingInstanceFlags::ForceNoOpaque;
    RHIRayTracingInstanceRecord instanceRecord = PackRHIRayTracingInstanceRecord(
        instanceDesc,
        blas->GetGPUVirtualAddress());

    RHIBufferRef instanceBuffer = CreateUploadBufferWithData(
        *device,
        sizeof(instanceRecord),
        RHIBufferUsage::ShaderResource | RHIBufferUsage::AccelerationStructureInput | RHIBufferUsage::DeviceAddress,
        sizeof(instanceRecord),
        &instanceRecord,
        sizeof(instanceRecord),
        "ProductionShadowInstanceBuffer");
    ASSERT_NE(instanceBuffer.Get(), nullptr);

    RHITopLevelASDesc tlasDesc;
    tlasDesc.instanceBuffer = instanceBuffer.Get();
    tlasDesc.instanceCount = 1;
    tlasDesc.buildFlags = RHIAccelerationStructureBuildFlags::PreferFastTrace;
    tlasDesc.debugName = "ProductionShadowTLASBuild";
    RHIAccelerationStructureBuildSizes tlasSizes = device->GetTopLevelASBuildSizes(tlasDesc);
    ASSERT_TRUE(tlasSizes.IsValid());

    RHIAccelerationStructureDesc tlasResourceDesc;
    tlasResourceDesc.type = RHIAccelerationStructureType::TopLevel;
    tlasResourceDesc.size = tlasSizes.accelerationStructureSize;
    tlasResourceDesc.debugName = "ProductionShadowTLAS";
    RHIAccelerationStructureRef tlas = device->CreateAccelerationStructure(tlasResourceDesc);
    ASSERT_NE(tlas.Get(), nullptr);
    ASSERT_NE(tlas->GetGPUVirtualAddress(), 0u);

    RHIBufferDesc tlasScratchDesc;
    tlasScratchDesc.size = tlasSizes.buildScratchSize;
    tlasScratchDesc.usage = RHIBufferUsage::UnorderedAccess | RHIBufferUsage::DeviceAddress;
    tlasScratchDesc.memoryType = RHIMemoryType::Default;
    tlasScratchDesc.debugName = "ProductionShadowTLASScratch";
    RHIBufferRef tlasScratch = device->CreateBuffer(tlasScratchDesc);
    ASSERT_NE(tlasScratch.Get(), nullptr);

    auto createTexture = [&](RHIFormat format, RHITextureUsage usage, const char* debugName) -> RHITextureRef
    {
        RHITextureDesc textureDesc = RHITextureDesc::Texture2D(1, 1, format, usage);
        textureDesc.debugName = debugName;
        RHITextureRef texture = device->CreateTexture(textureDesc);
        if (!texture)
        {
            ADD_FAILURE() << "Failed to create texture: " << debugName;
        }
        return texture;
    };

    RHITextureRef shadowMaskTexture = createTexture(
        RHIFormat::R32_FLOAT,
        RHITextureUsage::UnorderedAccess | RHITextureUsage::CopySrc,
        "ProductionShadowMask");
    RHITextureRef sceneDepthTexture = createTexture(
        RHIFormat::R32_FLOAT,
        RHITextureUsage::ShaderResource | RHITextureUsage::CopyDst,
        "ProductionShadowSceneDepth");
    RHITextureRef previousShadowTexture = createTexture(
        RHIFormat::R32_FLOAT,
        RHITextureUsage::ShaderResource | RHITextureUsage::CopyDst,
        "ProductionShadowPreviousMask");
    RHITextureRef previousDepthTexture = createTexture(
        RHIFormat::R32_FLOAT,
        RHITextureUsage::ShaderResource | RHITextureUsage::CopyDst,
        "ProductionShadowPreviousDepth");
    RHITextureRef currentDepthTexture = createTexture(
        RHIFormat::R32_FLOAT,
        RHITextureUsage::UnorderedAccess,
        "ProductionShadowCurrentDepth");
    RHITextureRef previousNormalTexture = createTexture(
        RHIFormat::RGBA32_FLOAT,
        RHITextureUsage::ShaderResource | RHITextureUsage::CopyDst,
        "ProductionShadowPreviousNormal");
    RHITextureRef currentNormalTexture = createTexture(
        RHIFormat::RGBA32_FLOAT,
        RHITextureUsage::UnorderedAccess,
        "ProductionShadowCurrentNormal");
    RHITextureRef velocityTexture = createTexture(
        RHIFormat::RG32_FLOAT,
        RHITextureUsage::ShaderResource | RHITextureUsage::CopyDst,
        "ProductionShadowVelocity");
    RHITextureRef fallbackTexture = createTexture(
        RHIFormat::RGBA32_FLOAT,
        RHITextureUsage::ShaderResource | RHITextureUsage::CopyDst,
        "ProductionShadowFallbackTexture");
    RHITextureRef alphaTexture = createTexture(
        RHIFormat::RGBA32_FLOAT,
        RHITextureUsage::ShaderResource | RHITextureUsage::CopyDst,
        "ProductionShadowAlphaTexture");
    ASSERT_NE(shadowMaskTexture.Get(), nullptr);
    ASSERT_NE(sceneDepthTexture.Get(), nullptr);
    ASSERT_NE(previousShadowTexture.Get(), nullptr);
    ASSERT_NE(previousDepthTexture.Get(), nullptr);
    ASSERT_NE(currentDepthTexture.Get(), nullptr);
    ASSERT_NE(previousNormalTexture.Get(), nullptr);
    ASSERT_NE(currentNormalTexture.Get(), nullptr);
    ASSERT_NE(velocityTexture.Get(), nullptr);
    ASSERT_NE(fallbackTexture.Get(), nullptr);
    ASSERT_NE(alphaTexture.Get(), nullptr);

    RHITextureViewRef shadowMaskUAV = CreateTestTextureView(
        *device,
        shadowMaskTexture.Get(),
        RHITextureViewType::UnorderedAccess,
        RHIFormat::R32_FLOAT,
        "ProductionShadowMaskUAV");
    RHITextureViewRef sceneDepthSRV = CreateTestTextureView(
        *device,
        sceneDepthTexture.Get(),
        RHITextureViewType::ShaderResource,
        RHIFormat::R32_FLOAT,
        "ProductionShadowSceneDepthSRV");
    RHITextureViewRef previousShadowSRV = CreateTestTextureView(
        *device,
        previousShadowTexture.Get(),
        RHITextureViewType::ShaderResource,
        RHIFormat::R32_FLOAT,
        "ProductionShadowPreviousMaskSRV");
    RHITextureViewRef previousDepthSRV = CreateTestTextureView(
        *device,
        previousDepthTexture.Get(),
        RHITextureViewType::ShaderResource,
        RHIFormat::R32_FLOAT,
        "ProductionShadowPreviousDepthSRV");
    RHITextureViewRef currentDepthUAV = CreateTestTextureView(
        *device,
        currentDepthTexture.Get(),
        RHITextureViewType::UnorderedAccess,
        RHIFormat::R32_FLOAT,
        "ProductionShadowCurrentDepthUAV");
    RHITextureViewRef previousNormalSRV = CreateTestTextureView(
        *device,
        previousNormalTexture.Get(),
        RHITextureViewType::ShaderResource,
        RHIFormat::RGBA32_FLOAT,
        "ProductionShadowPreviousNormalSRV");
    RHITextureViewRef currentNormalUAV = CreateTestTextureView(
        *device,
        currentNormalTexture.Get(),
        RHITextureViewType::UnorderedAccess,
        RHIFormat::RGBA32_FLOAT,
        "ProductionShadowCurrentNormalUAV");
    RHITextureViewRef velocitySRV = CreateTestTextureView(
        *device,
        velocityTexture.Get(),
        RHITextureViewType::ShaderResource,
        RHIFormat::RG32_FLOAT,
        "ProductionShadowVelocitySRV");
    RHITextureViewRef fallbackTextureSRV = CreateTestTextureView(
        *device,
        fallbackTexture.Get(),
        RHITextureViewType::ShaderResource,
        RHIFormat::RGBA32_FLOAT,
        "ProductionShadowFallbackTextureSRV");
    RHITextureViewRef alphaTextureSRV = CreateTestTextureView(
        *device,
        alphaTexture.Get(),
        RHITextureViewType::ShaderResource,
        RHIFormat::RGBA32_FLOAT,
        "ProductionShadowAlphaTextureSRV");
    ASSERT_NE(shadowMaskUAV.Get(), nullptr);
    ASSERT_NE(sceneDepthSRV.Get(), nullptr);
    ASSERT_NE(previousShadowSRV.Get(), nullptr);
    ASSERT_NE(previousDepthSRV.Get(), nullptr);
    ASSERT_NE(currentDepthUAV.Get(), nullptr);
    ASSERT_NE(previousNormalSRV.Get(), nullptr);
    ASSERT_NE(currentNormalUAV.Get(), nullptr);
    ASSERT_NE(velocitySRV.Get(), nullptr);
    ASSERT_NE(fallbackTextureSRV.Get(), nullptr);
    ASSERT_NE(alphaTextureSRV.Get(), nullptr);

    const float sceneDepth = 0.5f;
    const float previousShadow = 1.0f;
    const float previousDepth = 0.5f;
    const float previousNormal[4] = {0.5f, 0.5f, 1.0f, 1.0f};
    const float velocity[2] = {0.0f, 0.0f};
    const float fallbackTexel[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    const float alphaCutoutTexel[4] = {1.0f, 1.0f, 1.0f, 0.0f};
    RHIBufferRef sceneDepthUpload = CreateUploadBufferWithData(
        *device,
        kReadbackRowPitch,
        RHIBufferUsage::CopySrc,
        0,
        &sceneDepth,
        sizeof(sceneDepth),
        "ProductionShadowSceneDepthUpload");
    RHIBufferRef previousShadowUpload = CreateUploadBufferWithData(
        *device,
        kReadbackRowPitch,
        RHIBufferUsage::CopySrc,
        0,
        &previousShadow,
        sizeof(previousShadow),
        "ProductionShadowPreviousMaskUpload");
    RHIBufferRef previousDepthUpload = CreateUploadBufferWithData(
        *device,
        kReadbackRowPitch,
        RHIBufferUsage::CopySrc,
        0,
        &previousDepth,
        sizeof(previousDepth),
        "ProductionShadowPreviousDepthUpload");
    RHIBufferRef previousNormalUpload = CreateUploadBufferWithData(
        *device,
        kReadbackRowPitch,
        RHIBufferUsage::CopySrc,
        0,
        previousNormal,
        sizeof(previousNormal),
        "ProductionShadowPreviousNormalUpload");
    RHIBufferRef velocityUpload = CreateUploadBufferWithData(
        *device,
        kReadbackRowPitch,
        RHIBufferUsage::CopySrc,
        0,
        velocity,
        sizeof(velocity),
        "ProductionShadowVelocityUpload");
    RHIBufferRef fallbackTextureUpload = CreateUploadBufferWithData(
        *device,
        kReadbackRowPitch,
        RHIBufferUsage::CopySrc,
        0,
        fallbackTexel,
        sizeof(fallbackTexel),
        "ProductionShadowFallbackTextureUpload");
    RHIBufferRef alphaTextureUpload = CreateUploadBufferWithData(
        *device,
        kReadbackRowPitch,
        RHIBufferUsage::CopySrc,
        0,
        alphaCutoutTexel,
        sizeof(alphaCutoutTexel),
        "ProductionShadowAlphaTextureUpload");
    ASSERT_NE(sceneDepthUpload.Get(), nullptr);
    ASSERT_NE(previousShadowUpload.Get(), nullptr);
    ASSERT_NE(previousDepthUpload.Get(), nullptr);
    ASSERT_NE(previousNormalUpload.Get(), nullptr);
    ASSERT_NE(velocityUpload.Get(), nullptr);
    ASSERT_NE(fallbackTextureUpload.Get(), nullptr);
    ASSERT_NE(alphaTextureUpload.Get(), nullptr);

    RHIDescriptorSetDesc descriptorDesc;
    descriptorDesc.layout = setLayout;
    descriptorDesc.debugName = "ProductionShadowDescriptorSet";
    descriptorDesc.BindAccelerationStructure(RTShadowBindings::RVX_RT_SHADOW_TLAS_BINDING, tlas.Get());
    descriptorDesc.BindTexture(RTShadowBindings::RVX_RT_SHADOW_OUTPUT_MASK_BINDING, shadowMaskUAV.Get());
    descriptorDesc.BindTexture(RTShadowBindings::RVX_RT_SHADOW_SCENE_DEPTH_BINDING, sceneDepthSRV.Get());
    descriptorDesc.BindBuffer(RTShadowBindings::RVX_RT_SHADOW_CONSTANTS_BINDING, constantBuffer.Get(), 0, constantBufferSize);
    descriptorDesc.BindTexture(RTShadowBindings::RVX_RT_SHADOW_PREVIOUS_MASK_BINDING, previousShadowSRV.Get());
    descriptorDesc.BindTexture(RTShadowBindings::RVX_RT_SHADOW_PREVIOUS_DEPTH_BINDING, previousDepthSRV.Get());
    descriptorDesc.BindTexture(RTShadowBindings::RVX_RT_SHADOW_OUTPUT_DEPTH_BINDING, currentDepthUAV.Get());
    descriptorDesc.BindTexture(RTShadowBindings::RVX_RT_SHADOW_PREVIOUS_NORMAL_BINDING, previousNormalSRV.Get());
    descriptorDesc.BindTexture(RTShadowBindings::RVX_RT_SHADOW_OUTPUT_NORMAL_BINDING, currentNormalUAV.Get());
    descriptorDesc.BindBuffer(RTShadowBindings::RVX_RT_SHADOW_ALPHA_METADATA_BINDING, alphaMetadataBuffer.Get());
    for (uint32 textureIndex = 0; textureIndex < RTShadowBindings::RVX_RT_SHADOW_MAX_ALPHA_TEXTURES; ++textureIndex)
    {
        descriptorDesc.BindTexture(RTShadowBindings::RVX_RT_SHADOW_ALPHA_TEXTURES_BINDING,
                                   textureIndex == 0u ? alphaTextureSRV.Get() : fallbackTextureSRV.Get(),
                                   textureIndex);
    }
    for (uint32 bufferIndex = 0; bufferIndex < RTShadowBindings::RVX_RT_SHADOW_MAX_ALPHA_GEOMETRY_BUFFERS; ++bufferIndex)
    {
        descriptorDesc.BindBuffer(RTShadowBindings::RVX_RT_SHADOW_ALPHA_INDEX_BUFFERS_BINDING,
                                  bufferIndex == 0u ? alphaIndexBuffer.Get() : fallbackRawBuffer.Get(),
                                  0,
                                  RVX_WHOLE_SIZE,
                                  bufferIndex);
        descriptorDesc.BindBuffer(RTShadowBindings::RVX_RT_SHADOW_ALPHA_UV_BUFFERS_BINDING,
                                  bufferIndex == 0u ? alphaUVBuffer.Get() : fallbackRawBuffer.Get(),
                                  0,
                                  RVX_WHOLE_SIZE,
                                  bufferIndex);
    }
    descriptorDesc.BindBuffer(RTShadowBindings::RVX_RT_SHADOW_MATERIAL_METADATA_BINDING, materialMetadataBuffer.Get());
    for (uint32 textureIndex = 0; textureIndex < RTShadowBindings::RVX_RT_SHADOW_MAX_MATERIAL_TEXTURES; ++textureIndex)
    {
        descriptorDesc.BindTexture(RTShadowBindings::RVX_RT_SHADOW_MATERIAL_TEXTURES_BINDING, fallbackTextureSRV.Get(), textureIndex);
    }
    descriptorDesc.BindTexture(RTShadowBindings::RVX_RT_SHADOW_SCENE_VELOCITY_BINDING, velocitySRV.Get());
    RHIDescriptorSetRef descriptorSet = device->CreateDescriptorSet(descriptorDesc);
    ASSERT_NE(descriptorSet.Get(), nullptr);

    RHIBufferDesc readbackDesc;
    readbackDesc.size = kReadbackRowPitch;
    readbackDesc.usage = RHIBufferUsage::CopyDst;
    readbackDesc.memoryType = RHIMemoryType::Readback;
    readbackDesc.debugName = "ProductionShadowReadback";
    RHIBufferRef readbackBuffer = device->CreateBuffer(readbackDesc);
    ASSERT_NE(readbackBuffer.Get(), nullptr);

    auto writeMaterialMetadata = [&](float alpha, const char* debugName) -> bool
    {
        RayTracingTestMaterialMetadata updatedMaterialMetadata = materialMetadata;
        updatedMaterialMetadata.baseColorFactor = Vec4(1.0f, 1.0f, 1.0f, alpha);
        updatedMaterialMetadata.materialFactors = Vec4(1.0f, 1.0f, 0.5f, 1.0f);
        updatedMaterialMetadata.flags = kMaterialAlphaTestFlag | kMaterialShadowCasterFlag;

        void* mappedMaterial = materialMetadataBuffer->Map();
        if (!mappedMaterial)
        {
            ADD_FAILURE() << "Failed to map production shadow material metadata for " << debugName;
            return false;
        }

        std::memcpy(mappedMaterial, &updatedMaterialMetadata, sizeof(updatedMaterialMetadata));
        materialMetadataBuffer->Unmap();
        return true;
    };

    auto writeAlphaTextureMetadata = [&](bool enabled, const char* debugName) -> bool
    {
        RayTracingTestAlphaMetadata updatedAlphaMetadata = alphaMetadata;
        if (enabled)
        {
            updatedAlphaMetadata.flags = kAlphaTestEnabledFlag |
                                         kAlphaHasResolvedBaseColorTextureFlag |
                                         kAlphaHasUVBufferFlag |
                                         kAlphaHasIndexBufferFlag |
                                         kAlphaIndexFormatUInt32Flag;
            updatedAlphaMetadata.alphaCutoff = 0.5f;
            updatedAlphaMetadata.baseColorAlpha = 1.0f;
            updatedAlphaMetadata.baseColorTextureTableIndex = 0u;
            updatedAlphaMetadata.indexBufferTableIndex = 0u;
            updatedAlphaMetadata.uvBufferTableIndex = 0u;
            updatedAlphaMetadata.baseColorSamplerFlags = kAlphaMagNearestFlag;
        }

        void* mappedAlpha = alphaMetadataBuffer->Map();
        if (!mappedAlpha)
        {
            ADD_FAILURE() << "Failed to map production shadow alpha metadata for " << debugName;
            return false;
        }

        std::memcpy(mappedAlpha, &updatedAlphaMetadata, sizeof(updatedAlphaMetadata));
        alphaMetadataBuffer->Unmap();
        return true;
    };
    bool accelerationStructuresBuilt = false;
    RHIResourceState shadowMaskState = RHIResourceState::Common;
    auto dispatchAndReadVisibility = [&](const char* debugName) -> float
    {
        RHICommandContextRef ctx = device->CreateCommandContext(RHICommandQueueType::Graphics);
        if (!ctx)
        {
            ADD_FAILURE() << "Failed to create production shadow command context for " << debugName;
            return -1.0f;
        }

        auto copyUploadToTexture = [&](RHIBuffer* uploadBuffer, RHITexture* texture)
        {
            ctx->TextureBarrier(texture, RHIResourceState::Common, RHIResourceState::CopyDest);
            RHIBufferTextureCopyDesc copyDesc;
            copyDesc.bufferRowPitch = kReadbackRowPitch;
            copyDesc.textureRegion = RHIRect{0, 0, 1, 1};
            ctx->CopyBufferToTexture(uploadBuffer, texture, copyDesc);
            ctx->TextureBarrier(texture, RHIResourceState::CopyDest, RHIResourceState::ShaderResource);
        };

        ctx->Begin();
        if (!accelerationStructuresBuilt)
        {
            copyUploadToTexture(sceneDepthUpload.Get(), sceneDepthTexture.Get());
            copyUploadToTexture(previousShadowUpload.Get(), previousShadowTexture.Get());
            copyUploadToTexture(previousDepthUpload.Get(), previousDepthTexture.Get());
            copyUploadToTexture(previousNormalUpload.Get(), previousNormalTexture.Get());
            copyUploadToTexture(velocityUpload.Get(), velocityTexture.Get());
            copyUploadToTexture(fallbackTextureUpload.Get(), fallbackTexture.Get());
            copyUploadToTexture(alphaTextureUpload.Get(), alphaTexture.Get());
            ctx->TextureBarrier(shadowMaskTexture.Get(), shadowMaskState, RHIResourceState::UnorderedAccess);
            ctx->TextureBarrier(currentDepthTexture.Get(), RHIResourceState::Common, RHIResourceState::UnorderedAccess);
            ctx->TextureBarrier(currentNormalTexture.Get(), RHIResourceState::Common, RHIResourceState::UnorderedAccess);
            ctx->BufferBarrier({blasScratch.Get(), RHIResourceState::Common, RHIResourceState::UnorderedAccess});
            ctx->BuildBottomLevelAccelerationStructure(blas.Get(), blasDesc, blasScratch.Get());
            ctx->BufferBarrier({tlasScratch.Get(), RHIResourceState::Common, RHIResourceState::UnorderedAccess});
            ctx->BuildTopLevelAccelerationStructure(tlas.Get(), tlasDesc, tlasScratch.Get());
            accelerationStructuresBuilt = true;
        }
        else
        {
            ctx->TextureBarrier(shadowMaskTexture.Get(), shadowMaskState, RHIResourceState::UnorderedAccess);
        }

        ctx->SetPipeline(pipeline);
        ctx->SetDescriptorSet(0, descriptorSet.Get());
        ctx->DispatchRays({shaderTable, 1, 1, 1});
        ctx->TextureBarrier(shadowMaskTexture.Get(), RHIResourceState::UnorderedAccess, RHIResourceState::CopySource);
        shadowMaskState = RHIResourceState::CopySource;

        RHIBufferTextureCopyDesc readbackCopy;
        readbackCopy.bufferRowPitch = kReadbackRowPitch;
        readbackCopy.textureRegion = RHIRect{0, 0, 1, 1};
        ctx->CopyTextureToBuffer(shadowMaskTexture.Get(), readbackBuffer.Get(), readbackCopy);
        ctx->End();

        RHIFenceRef fence = device->CreateFence(0);
        if (!fence)
        {
            ADD_FAILURE() << "Failed to create production shadow fence for " << debugName;
            return -1.0f;
        }

        const uint64 submittedValue = device->SubmitCommandContext(ctx.Get(), fence.Get());
        if (submittedValue == 0u)
        {
            ADD_FAILURE() << "Failed to submit production shadow command context for " << debugName;
            return -1.0f;
        }

        device->WaitForFence(fence.Get(), submittedValue);
        EXPECT_GE(fence->GetCompletedValue(), submittedValue);

        void* mappedReadback = readbackBuffer->Map();
        if (!mappedReadback)
        {
            ADD_FAILURE() << "Failed to map production shadow readback for " << debugName;
            return -1.0f;
        }

        const float observedVisibility = *static_cast<const float*>(mappedReadback);
        readbackBuffer->Unmap();
        return observedVisibility;
    };

    ASSERT_TRUE(writeMaterialMetadata(1.0f, "alpha-pass"));
    EXPECT_NEAR(dispatchAndReadVisibility("alpha-pass"), 0.0f, 1.0e-4f);

    ASSERT_TRUE(writeMaterialMetadata(0.0f, "alpha-cutout"));
    EXPECT_NEAR(dispatchAndReadVisibility("alpha-cutout"), 1.0f, 1.0e-4f);

    ASSERT_TRUE(writeMaterialMetadata(1.0f, "texture-alpha-cutout"));
    ASSERT_TRUE(writeAlphaTextureMetadata(true, "texture-alpha-cutout"));
    EXPECT_NEAR(dispatchAndReadVisibility("texture-alpha-cutout"), 1.0f, 1.0e-4f);

    device->WaitIdle();
    cache.Shutdown();
}
TEST(DX12Validation, RayTracedReflectionProductionShaderTracesTriangleAndWritesMaterialResponse)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX12);

    if (!CanRunOptionalDXRQualification(device->GetCapabilities()))
    {
        return;
    }

    constexpr uint32 kUploadRowPitch = 256u;
    constexpr uint32 kSceneWidth = 3u;
    constexpr uint32 kSceneHeight = 3u;
    constexpr uint32 kMaterialAlphaTestFlag = 1u << 0;
    constexpr uint32 kMaterialBaseColorTextureFlag = 1u << 3;
    constexpr uint32 kMaterialMetallicRoughnessTextureFlag = 1u << 4;
    constexpr uint32 kMaterialNormalTextureFlag = 1u << 5;
    constexpr uint32 kMaterialEmissiveTextureFlag = 1u << 6;
    constexpr uint32 kAlphaHasUVBufferFlag = 1u << 3;
    constexpr uint32 kAlphaHasIndexBufferFlag = 1u << 4;
    constexpr uint32 kAlphaIndexFormatUInt32Flag = 1u << 5;
    constexpr uint32 kAlphaHasNormalBufferFlag = 1u << 7;
    constexpr uint32 kAlphaHasTangentBufferFlag = 1u << 8;
    constexpr uint32 kAlphaMagNearestFlag = 1u << 2;
    constexpr uint32 kPBRBaseColorTextureIndex = 0u;
    constexpr uint32 kPBRMetallicRoughnessTextureIndex = 1u;
    constexpr uint32 kPBRNormalTextureIndex = 2u;
    constexpr uint32 kPBREmissiveTextureIndex = 3u;
    constexpr uint32 kAlphaCutoutTextureIndex = 4u;
    constexpr uint32 kBC5NormalTextureIndex = 5u;
    constexpr float kBaseColorR = 0.8f;
    constexpr float kBaseColorG = 0.4f;
    constexpr float kBaseColorB = 0.2f;
    constexpr float kRoughness = 0.04f;
    constexpr float kSpecularVisibility = (1.0f - kRoughness) * (1.0f - kRoughness);
    constexpr float kExpectedSpecular = 0.04f * kSpecularVisibility;
    constexpr float kExpectedR = kBaseColorR * 0.96f + kExpectedSpecular;
    constexpr float kExpectedG = kBaseColorG * 0.96f + kExpectedSpecular;
    constexpr float kExpectedB = kBaseColorB * 0.96f + kExpectedSpecular;
    constexpr float kCurrentProducerPreExposure =
        0.5f / RVX_RENDER_EXPOSURE_PHYSICAL_CALIBRATION;
    constexpr float kPreviousProducerPreExposure =
        0.25f / RVX_RENDER_EXPOSURE_PHYSICAL_CALIBRATION;
    constexpr float kPreviousHistoryPreExposure =
        0.125f / RVX_RENDER_EXPOSURE_PHYSICAL_CALIBRATION;

    struct RayTracedReflectionTestConstants
    {
        Mat4 inverseViewProjection = Mat4Identity();
        Mat4 previousViewProjection = Mat4Identity();
        Vec4 cameraPositionAndTMax{0.0f, 0.0f, 1.5f, 10.0f};
        Vec4 outputSizeAndInvSize{1.0f, 1.0f, 1.0f, 1.0f};
        Vec4 sceneSizeAndInvSize{3.0f, 3.0f, 1.0f / 3.0f, 1.0f / 3.0f};
        Vec4 reflectionOptions{1.0f, 1.0f, 255.0f, 1.0f};
        Vec4 historyParams{0.0f, 0.85f, 0.01f, 0.85f};
        Vec4 stochasticParams{1.0f, 0.0f, 0.0f, 0.0f};
        Vec4 rayBiasParams{0.001f, 0.001f, 64.0f, 0.0f};
        Vec4 historyClampParams{4.0f, 0.05f, 0.0f, 8.0f};
    };
    static_assert(sizeof(RayTracedReflectionTestConstants) == 256,
                  "RayTracedReflectionTestConstants must match RayTracedReflection.hlsl cbuffer layout");

    struct RayTracedReflectionExposureState
    {
        float32 exposureValues[4] = {
            kCurrentProducerPreExposure,
            kPreviousProducerPreExposure,
            kPreviousHistoryPreExposure,
            1.0f};
        uint32 targetAndNonce[4] = {0u, 0u, 0u, 0u};
        uint32 stateMeta[4] = {
            0x6137a51fu,
            0x9c4e28d3u,
            static_cast<uint32>(RenderExposureMode::ManualEV100),
            1u};
    };
    static_assert(sizeof(RayTracedReflectionExposureState) ==
                  RVX_EXPOSURE_STATE_STRIDE);

    const std::filesystem::path shaderDir = FindRenderShaderDirectory();
    ASSERT_FALSE(shaderDir.empty()) << "Source/Runtime/Render/Shaders directory not found";

    ShaderProgramProviderFactory providerFactory =
        CreateDevelopmentShaderProgramProviderFactory(shaderDir);
    std::unique_ptr<IShaderProgramProvider> shaderProvider = providerFactory();
    ASSERT_NE(shaderProvider, nullptr);
    PipelineCache cache(*shaderProvider);
    ASSERT_TRUE(cache.Initialize(device.get(), shaderDir.string())) << cache.GetLastError();
    RHIPipeline* pipeline = cache.GetRayTracedReflectionPipeline();
    RHIShaderTable* shaderTable = cache.GetRayTracedReflectionShaderTable();
    RHIDescriptorSetLayout* setLayout = cache.GetRayTracedReflectionSetLayout();
    ASSERT_NE(pipeline, nullptr);
    ASSERT_NE(shaderTable, nullptr);
    ASSERT_NE(setLayout, nullptr);

    RayTracedReflectionTestConstants constants;
    RHIBufferRef constantBuffer = CreateUploadBufferWithData(
        *device,
        sizeof(constants),
        RHIBufferUsage::Constant,
        0,
        &constants,
        sizeof(constants),
        "ProductionReflectionConstants");
    ASSERT_NE(constantBuffer.Get(), nullptr);

    RayTracedReflectionExposureState exposureState;
    RHIBufferRef exposureStateBuffer = CreateUploadBufferWithData(
        *device,
        sizeof(exposureState),
        RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource,
        sizeof(exposureState),
        &exposureState,
        sizeof(exposureState),
        "ProductionReflectionExposureState");
    ASSERT_NE(exposureStateBuffer.Get(), nullptr);

    RayTracingTestMaterialMetadata materialMetadata;
    materialMetadata.baseColorFactor = Vec4(kBaseColorR, kBaseColorG, kBaseColorB, 1.0f);
    materialMetadata.materialFactors = Vec4(0.0f, kRoughness, 0.5f, 1.0f);
    materialMetadata.flags = kMaterialAlphaTestFlag;
    RHIBufferRef materialMetadataBuffer = CreateUploadBufferWithData(
        *device,
        sizeof(materialMetadata),
        RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource,
        sizeof(RayTracingTestMaterialMetadata),
        &materialMetadata,
        sizeof(materialMetadata),
        "ProductionReflectionMaterialMetadata");
    ASSERT_NE(materialMetadataBuffer.Get(), nullptr);

    RayTracingTestAlphaMetadata geometryMetadata;
    RHIBufferRef geometryMetadataBuffer = CreateUploadBufferWithData(
        *device,
        sizeof(geometryMetadata),
        RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource,
        sizeof(RayTracingTestAlphaMetadata),
        &geometryMetadata,
        sizeof(geometryMetadata),
        "ProductionReflectionGeometryMetadata");
    ASSERT_NE(geometryMetadataBuffer.Get(), nullptr);

    const uint32 fallbackRawBytes[64] = {};
    RHIBufferRef fallbackRawBuffer = CreateUploadBufferWithData(
        *device,
        sizeof(fallbackRawBytes),
        RHIBufferUsage::ShaderResource,
        0,
        fallbackRawBytes,
        sizeof(fallbackRawBytes),
        "ProductionReflectionFallbackRawBuffer");
    ASSERT_NE(fallbackRawBuffer.Get(), nullptr);

    const uint32 reflectionIndices[3] = {0u, 1u, 2u};
    RHIBufferRef reflectionIndexBuffer = CreateUploadBufferWithData(
        *device,
        sizeof(reflectionIndices),
        RHIBufferUsage::ShaderResource,
        0,
        reflectionIndices,
        sizeof(reflectionIndices),
        "ProductionReflectionIndexBuffer");
    ASSERT_NE(reflectionIndexBuffer.Get(), nullptr);

    const float reflectionUVs[6] =
    {
        0.0f, 0.0f,
        0.0f, 0.0f,
        0.0f, 0.0f
    };
    RHIBufferRef reflectionUVBuffer = CreateUploadBufferWithData(
        *device,
        sizeof(reflectionUVs),
        RHIBufferUsage::ShaderResource,
        sizeof(float) * 2u,
        reflectionUVs,
        sizeof(reflectionUVs),
        "ProductionReflectionUVBuffer");
    ASSERT_NE(reflectionUVBuffer.Get(), nullptr);

    const float reflectionNormals[9] =
    {
        0.0f, 0.0f, 1.0f,
        0.0f, 0.0f, 1.0f,
        0.0f, 0.0f, 1.0f
    };
    RHIBufferRef reflectionNormalBuffer = CreateUploadBufferWithData(
        *device,
        sizeof(reflectionNormals),
        RHIBufferUsage::ShaderResource,
        sizeof(float) * 3u,
        reflectionNormals,
        sizeof(reflectionNormals),
        "ProductionReflectionNormalBuffer");
    ASSERT_NE(reflectionNormalBuffer.Get(), nullptr);

    const float reflectionTangents[12] =
    {
        1.0f, 0.0f, 0.0f, 1.0f,
        1.0f, 0.0f, 0.0f, 1.0f,
        1.0f, 0.0f, 0.0f, 1.0f
    };
    RHIBufferRef reflectionTangentBuffer = CreateUploadBufferWithData(
        *device,
        sizeof(reflectionTangents),
        RHIBufferUsage::ShaderResource,
        sizeof(float) * 4u,
        reflectionTangents,
        sizeof(reflectionTangents),
        "ProductionReflectionTangentBuffer");
    ASSERT_NE(reflectionTangentBuffer.Get(), nullptr);
    const float vertices[9] =
    {
        -1.0f, -1.0f, 2.0f,
         1.0f, -1.0f, 2.0f,
         0.0f,  1.0f, 2.0f
    };

    RHIBufferRef vertexBuffer = CreateUploadBufferWithData(
        *device,
        sizeof(vertices),
        RHIBufferUsage::Vertex | RHIBufferUsage::ShaderResource | RHIBufferUsage::AccelerationStructureInput | RHIBufferUsage::DeviceAddress,
        sizeof(float) * 3,
        vertices,
        sizeof(vertices),
        "ProductionReflectionVertices");
    ASSERT_NE(vertexBuffer.Get(), nullptr);

    RHIRayTracingGeometryDesc geometryDesc;
    geometryDesc.type = RHIRayTracingGeometryType::Triangles;
    geometryDesc.flags = RHIRayTracingGeometryFlags::None;
    geometryDesc.triangles.vertexBuffer = vertexBuffer.Get();
    geometryDesc.triangles.vertexStride = sizeof(float) * 3;
    geometryDesc.triangles.vertexFormat = RHIFormat::RGB32_FLOAT;
    geometryDesc.triangles.vertexCount = 3;

    RHIBottomLevelASDesc blasDesc;
    blasDesc.geometries.push_back(geometryDesc);
    blasDesc.buildFlags = RHIAccelerationStructureBuildFlags::PreferFastTrace;
    blasDesc.debugName = "ProductionReflectionBLASBuild";
    RHIAccelerationStructureBuildSizes blasSizes = device->GetBottomLevelASBuildSizes(blasDesc);
    ASSERT_TRUE(blasSizes.IsValid());

    RHIAccelerationStructureDesc blasResourceDesc;
    blasResourceDesc.type = RHIAccelerationStructureType::BottomLevel;
    blasResourceDesc.size = blasSizes.accelerationStructureSize;
    blasResourceDesc.debugName = "ProductionReflectionBLAS";
    RHIAccelerationStructureRef blas = device->CreateAccelerationStructure(blasResourceDesc);
    ASSERT_NE(blas.Get(), nullptr);
    ASSERT_NE(blas->GetGPUVirtualAddress(), 0u);

    RHIBufferDesc blasScratchDesc;
    blasScratchDesc.size = blasSizes.buildScratchSize;
    blasScratchDesc.usage = RHIBufferUsage::UnorderedAccess | RHIBufferUsage::DeviceAddress;
    blasScratchDesc.memoryType = RHIMemoryType::Default;
    blasScratchDesc.debugName = "ProductionReflectionBLASScratch";
    RHIBufferRef blasScratch = device->CreateBuffer(blasScratchDesc);
    ASSERT_NE(blasScratch.Get(), nullptr);

    RHIRayTracingInstanceDesc instanceDesc;
    instanceDesc.bottomLevel = blas.Get();
    instanceDesc.instanceId = 0;
    instanceDesc.instanceMask = 0xFF;
    instanceDesc.instanceContributionToHitGroupIndex = 0;
    instanceDesc.flags = RHIRayTracingInstanceFlags::TriangleCullDisable |
                         RHIRayTracingInstanceFlags::ForceNoOpaque;
    RHIRayTracingInstanceRecord instanceRecord = PackRHIRayTracingInstanceRecord(
        instanceDesc,
        blas->GetGPUVirtualAddress());

    RHIBufferRef instanceBuffer = CreateUploadBufferWithData(
        *device,
        sizeof(instanceRecord),
        RHIBufferUsage::ShaderResource | RHIBufferUsage::AccelerationStructureInput | RHIBufferUsage::DeviceAddress,
        sizeof(instanceRecord),
        &instanceRecord,
        sizeof(instanceRecord),
        "ProductionReflectionInstanceBuffer");
    ASSERT_NE(instanceBuffer.Get(), nullptr);

    RHITopLevelASDesc tlasDesc;
    tlasDesc.instanceBuffer = instanceBuffer.Get();
    tlasDesc.instanceCount = 1;
    tlasDesc.buildFlags = RHIAccelerationStructureBuildFlags::PreferFastTrace;
    tlasDesc.debugName = "ProductionReflectionTLASBuild";
    RHIAccelerationStructureBuildSizes tlasSizes = device->GetTopLevelASBuildSizes(tlasDesc);
    ASSERT_TRUE(tlasSizes.IsValid());

    RHIAccelerationStructureDesc tlasResourceDesc;
    tlasResourceDesc.type = RHIAccelerationStructureType::TopLevel;
    tlasResourceDesc.size = tlasSizes.accelerationStructureSize;
    tlasResourceDesc.debugName = "ProductionReflectionTLAS";
    RHIAccelerationStructureRef tlas = device->CreateAccelerationStructure(tlasResourceDesc);
    ASSERT_NE(tlas.Get(), nullptr);
    ASSERT_NE(tlas->GetGPUVirtualAddress(), 0u);

    RHIBufferDesc tlasScratchDesc;
    tlasScratchDesc.size = tlasSizes.buildScratchSize;
    tlasScratchDesc.usage = RHIBufferUsage::UnorderedAccess | RHIBufferUsage::DeviceAddress;
    tlasScratchDesc.memoryType = RHIMemoryType::Default;
    tlasScratchDesc.debugName = "ProductionReflectionTLASScratch";
    RHIBufferRef tlasScratch = device->CreateBuffer(tlasScratchDesc);
    ASSERT_NE(tlasScratch.Get(), nullptr);

    auto createTexture = [&](uint32 width,
                             uint32 height,
                             RHIFormat format,
                             RHITextureUsage usage,
                             const char* debugName) -> RHITextureRef
    {
        RHITextureDesc textureDesc = RHITextureDesc::Texture2D(width, height, format, usage);
        textureDesc.debugName = debugName;
        RHITextureRef texture = device->CreateTexture(textureDesc);
        if (!texture)
        {
            ADD_FAILURE() << "Failed to create texture: " << debugName;
        }
        return texture;
    };

    RHITextureRef reflectionTexture = createTexture(
        1,
        1,
        RHIFormat::RGBA32_FLOAT,
        RHITextureUsage::UnorderedAccess | RHITextureUsage::CopySrc,
        "ProductionReflectionOutput");
    RHITextureRef sceneColorTexture = createTexture(
        kSceneWidth,
        kSceneHeight,
        RHIFormat::RGBA32_FLOAT,
        RHITextureUsage::ShaderResource | RHITextureUsage::CopyDst,
        "ProductionReflectionSceneColor");
    RHITextureRef sceneDepthTexture = createTexture(
        kSceneWidth,
        kSceneHeight,
        RHIFormat::R32_FLOAT,
        RHITextureUsage::ShaderResource | RHITextureUsage::CopyDst,
        "ProductionReflectionSceneDepth");
    RHITextureRef previousReflectionTexture = createTexture(
        1,
        1,
        RHIFormat::RGBA32_FLOAT,
        RHITextureUsage::ShaderResource | RHITextureUsage::CopyDst,
        "ProductionReflectionPreviousHistory");
    RHITextureRef previousDepthTexture = createTexture(
        1,
        1,
        RHIFormat::R32_FLOAT,
        RHITextureUsage::ShaderResource | RHITextureUsage::CopyDst,
        "ProductionReflectionPreviousDepth");
    RHITextureRef currentDepthTexture = createTexture(
        1,
        1,
        RHIFormat::R32_FLOAT,
        RHITextureUsage::UnorderedAccess,
        "ProductionReflectionCurrentDepth");
    RHITextureRef previousNormalTexture = createTexture(
        1,
        1,
        RHIFormat::RGBA32_FLOAT,
        RHITextureUsage::ShaderResource | RHITextureUsage::CopyDst,
        "ProductionReflectionPreviousNormal");
    RHITextureRef currentNormalTexture = createTexture(
        1,
        1,
        RHIFormat::RGBA32_FLOAT,
        RHITextureUsage::UnorderedAccess,
        "ProductionReflectionCurrentNormal");
    RHITextureRef velocityTexture = createTexture(
        kSceneWidth,
        kSceneHeight,
        RHIFormat::RG32_FLOAT,
        RHITextureUsage::ShaderResource | RHITextureUsage::CopyDst,
        "ProductionReflectionVelocity");
    RHITextureRef fallbackTexture = createTexture(
        1,
        1,
        RHIFormat::RGBA32_FLOAT,
        RHITextureUsage::ShaderResource | RHITextureUsage::CopyDst,
        "ProductionReflectionFallbackTexture");
    RHITextureRef pbrBaseColorTexture = createTexture(
        1,
        1,
        RHIFormat::RGBA32_FLOAT,
        RHITextureUsage::ShaderResource | RHITextureUsage::CopyDst,
        "ProductionReflectionPBRBaseColorTexture");
    RHITextureRef pbrMetallicRoughnessTexture = createTexture(
        1,
        1,
        RHIFormat::RGBA32_FLOAT,
        RHITextureUsage::ShaderResource | RHITextureUsage::CopyDst,
        "ProductionReflectionPBRMetallicRoughnessTexture");
    RHITextureRef pbrNormalTexture = createTexture(
        1,
        1,
        RHIFormat::RGBA32_FLOAT,
        RHITextureUsage::ShaderResource | RHITextureUsage::CopyDst,
        "ProductionReflectionPBRNormalTexture");
    RHITextureRef bc5NormalTexture = createTexture(
        4, 4, RHIFormat::BC5_UNORM,
        RHITextureUsage::ShaderResource | RHITextureUsage::CopyDst,
        "ProductionReflectionBC5NormalTexture");
    ASSERT_NE(bc5NormalTexture.Get(), nullptr);
    RHITextureRef pbrEmissiveTexture = createTexture(
        1,
        1,
        RHIFormat::RGBA32_FLOAT,
        RHITextureUsage::ShaderResource | RHITextureUsage::CopyDst,
        "ProductionReflectionPBREmissiveTexture");
    RHITextureRef alphaBaseColorTexture = createTexture(
        1,
        1,
        RHIFormat::RGBA32_FLOAT,
        RHITextureUsage::ShaderResource | RHITextureUsage::CopyDst,
        "ProductionReflectionAlphaBaseColorTexture");
    ASSERT_NE(reflectionTexture.Get(), nullptr);
    ASSERT_NE(sceneColorTexture.Get(), nullptr);
    ASSERT_NE(sceneDepthTexture.Get(), nullptr);
    ASSERT_NE(previousReflectionTexture.Get(), nullptr);
    ASSERT_NE(previousDepthTexture.Get(), nullptr);
    ASSERT_NE(currentDepthTexture.Get(), nullptr);
    ASSERT_NE(previousNormalTexture.Get(), nullptr);
    ASSERT_NE(currentNormalTexture.Get(), nullptr);
    ASSERT_NE(velocityTexture.Get(), nullptr);
    ASSERT_NE(fallbackTexture.Get(), nullptr);
    ASSERT_NE(pbrBaseColorTexture.Get(), nullptr);
    ASSERT_NE(pbrMetallicRoughnessTexture.Get(), nullptr);
    ASSERT_NE(pbrNormalTexture.Get(), nullptr);
    ASSERT_NE(pbrEmissiveTexture.Get(), nullptr);
    ASSERT_NE(alphaBaseColorTexture.Get(), nullptr);

    RHITextureViewRef reflectionUAV = CreateTestTextureView(
        *device,
        reflectionTexture.Get(),
        RHITextureViewType::UnorderedAccess,
        RHIFormat::RGBA32_FLOAT,
        "ProductionReflectionOutputUAV");
    RHITextureViewRef sceneColorSRV = CreateTestTextureView(
        *device,
        sceneColorTexture.Get(),
        RHITextureViewType::ShaderResource,
        RHIFormat::RGBA32_FLOAT,
        "ProductionReflectionSceneColorSRV");
    RHITextureViewRef sceneDepthSRV = CreateTestTextureView(
        *device,
        sceneDepthTexture.Get(),
        RHITextureViewType::ShaderResource,
        RHIFormat::R32_FLOAT,
        "ProductionReflectionSceneDepthSRV");
    RHITextureViewRef previousReflectionSRV = CreateTestTextureView(
        *device,
        previousReflectionTexture.Get(),
        RHITextureViewType::ShaderResource,
        RHIFormat::RGBA32_FLOAT,
        "ProductionReflectionPreviousHistorySRV");
    RHITextureViewRef previousDepthSRV = CreateTestTextureView(
        *device,
        previousDepthTexture.Get(),
        RHITextureViewType::ShaderResource,
        RHIFormat::R32_FLOAT,
        "ProductionReflectionPreviousDepthSRV");
    RHITextureViewRef currentDepthUAV = CreateTestTextureView(
        *device,
        currentDepthTexture.Get(),
        RHITextureViewType::UnorderedAccess,
        RHIFormat::R32_FLOAT,
        "ProductionReflectionCurrentDepthUAV");
    RHITextureViewRef previousNormalSRV = CreateTestTextureView(
        *device,
        previousNormalTexture.Get(),
        RHITextureViewType::ShaderResource,
        RHIFormat::RGBA32_FLOAT,
        "ProductionReflectionPreviousNormalSRV");
    RHITextureViewRef currentNormalUAV = CreateTestTextureView(
        *device,
        currentNormalTexture.Get(),
        RHITextureViewType::UnorderedAccess,
        RHIFormat::RGBA32_FLOAT,
        "ProductionReflectionCurrentNormalUAV");
    RHITextureViewRef velocitySRV = CreateTestTextureView(
        *device,
        velocityTexture.Get(),
        RHITextureViewType::ShaderResource,
        RHIFormat::RG32_FLOAT,
        "ProductionReflectionVelocitySRV");
    RHITextureViewRef fallbackTextureSRV = CreateTestTextureView(
        *device,
        fallbackTexture.Get(),
        RHITextureViewType::ShaderResource,
        RHIFormat::RGBA32_FLOAT,
        "ProductionReflectionFallbackTextureSRV");
    RHITextureViewRef pbrBaseColorTextureSRV = CreateTestTextureView(
        *device,
        pbrBaseColorTexture.Get(),
        RHITextureViewType::ShaderResource,
        RHIFormat::RGBA32_FLOAT,
        "ProductionReflectionPBRBaseColorTextureSRV");
    RHITextureViewRef pbrMetallicRoughnessTextureSRV = CreateTestTextureView(
        *device,
        pbrMetallicRoughnessTexture.Get(),
        RHITextureViewType::ShaderResource,
        RHIFormat::RGBA32_FLOAT,
        "ProductionReflectionPBRMetallicRoughnessTextureSRV");
    RHITextureViewRef pbrNormalTextureSRV = CreateTestTextureView(
        *device,
        pbrNormalTexture.Get(),
        RHITextureViewType::ShaderResource,
        RHIFormat::RGBA32_FLOAT,
        "ProductionReflectionPBRNormalTextureSRV");
    RHITextureViewRef pbrEmissiveTextureSRV = CreateTestTextureView(
        *device,
        pbrEmissiveTexture.Get(),
        RHITextureViewType::ShaderResource,
        RHIFormat::RGBA32_FLOAT,
        "ProductionReflectionPBREmissiveTextureSRV");
    RHITextureViewRef bc5NormalTextureSRV = CreateTestTextureView(
        *device, bc5NormalTexture.Get(), RHITextureViewType::ShaderResource,
        RHIFormat::BC5_UNORM, "ProductionReflectionBC5NormalTextureSRV");
    ASSERT_NE(bc5NormalTextureSRV.Get(), nullptr);
    RHITextureViewRef alphaBaseColorTextureSRV = CreateTestTextureView(
        *device,
        alphaBaseColorTexture.Get(),
        RHITextureViewType::ShaderResource,
        RHIFormat::RGBA32_FLOAT,
        "ProductionReflectionAlphaBaseColorTextureSRV");
    ASSERT_NE(reflectionUAV.Get(), nullptr);
    ASSERT_NE(sceneColorSRV.Get(), nullptr);
    ASSERT_NE(sceneDepthSRV.Get(), nullptr);
    ASSERT_NE(previousReflectionSRV.Get(), nullptr);
    ASSERT_NE(previousDepthSRV.Get(), nullptr);
    ASSERT_NE(currentDepthUAV.Get(), nullptr);
    ASSERT_NE(previousNormalSRV.Get(), nullptr);
    ASSERT_NE(currentNormalUAV.Get(), nullptr);
    ASSERT_NE(velocitySRV.Get(), nullptr);
    ASSERT_NE(fallbackTextureSRV.Get(), nullptr);
    ASSERT_NE(pbrBaseColorTextureSRV.Get(), nullptr);
    ASSERT_NE(pbrMetallicRoughnessTextureSRV.Get(), nullptr);
    ASSERT_NE(pbrNormalTextureSRV.Get(), nullptr);
    ASSERT_NE(pbrEmissiveTextureSRV.Get(), nullptr);
    ASSERT_NE(alphaBaseColorTextureSRV.Get(), nullptr);

    float sceneDepth[kSceneWidth * kSceneHeight] = {};
    for (float& depthValue : sceneDepth)
    {
        depthValue = 0.5f;
    }

    float sceneColor[kSceneWidth * kSceneHeight * 4u] = {};
    for (uint32 texel = 0; texel < kSceneWidth * kSceneHeight; ++texel)
    {
        sceneColor[texel * 4u + 0u] = 0.05f;
        sceneColor[texel * 4u + 1u] = 0.06f;
        sceneColor[texel * 4u + 2u] = 0.07f;
        sceneColor[texel * 4u + 3u] = 1.0f;
    }

    float velocity[kSceneWidth * kSceneHeight * 2u] = {};
    const float previousReflection[4] = {
        kExpectedR * kPreviousProducerPreExposure * 2.0f,
        kExpectedG * kPreviousProducerPreExposure * 2.0f,
        kExpectedB * kPreviousProducerPreExposure * 2.0f,
        1.0f};
    const float previousDepth = 0.5f;
    const float previousNormal[4] = {0.5f, 0.5f, 1.0f, 1.0f};
    const float fallbackTexel[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    const float pbrBaseColorTexel[4] = {0.5f, 0.25f, 0.75f, 1.0f};
    const float pbrMetallicRoughnessTexel[4] = {1.0f, 0.5f, 0.5f, 1.0f};
    const float pbrNormalTexel[4] = {1.0f, 0.5f, 0.5f, 1.0f};
    // Closest BC5 UNORM encoding to the RGB sample (+X, 0, 0).
    const std::array<uint8, 16> bc5NormalBlock{
        255, 0, 0, 0, 0, 0, 0, 0,
        128, 0, 0, 0, 0, 0, 0, 0};
    const float pbrEmissiveTexel[4] = {0.5f, 0.25f, 0.1f, 1.0f};
    const float alphaCutoutTexel[4] = {1.0f, 1.0f, 1.0f, 0.0f};

    RHIBufferRef sceneColorUpload = CreateTextureUploadBuffer2D(
        *device,
        sceneColor,
        kSceneWidth,
        kSceneHeight,
        sizeof(float) * 4u,
        kUploadRowPitch,
        "ProductionReflectionSceneColorUpload");
    RHIBufferRef sceneDepthUpload = CreateTextureUploadBuffer2D(
        *device,
        sceneDepth,
        kSceneWidth,
        kSceneHeight,
        sizeof(float),
        kUploadRowPitch,
        "ProductionReflectionSceneDepthUpload");
    RHIBufferRef previousReflectionUpload = CreateTextureUploadBuffer2D(
        *device,
        previousReflection,
        1,
        1,
        sizeof(float) * 4u,
        kUploadRowPitch,
        "ProductionReflectionPreviousHistoryUpload");
    RHIBufferRef previousDepthUpload = CreateTextureUploadBuffer2D(
        *device,
        &previousDepth,
        1,
        1,
        sizeof(float),
        kUploadRowPitch,
        "ProductionReflectionPreviousDepthUpload");
    RHIBufferRef previousNormalUpload = CreateTextureUploadBuffer2D(
        *device,
        previousNormal,
        1,
        1,
        sizeof(float) * 4u,
        kUploadRowPitch,
        "ProductionReflectionPreviousNormalUpload");
    RHIBufferRef velocityUpload = CreateTextureUploadBuffer2D(
        *device,
        velocity,
        kSceneWidth,
        kSceneHeight,
        sizeof(float) * 2u,
        kUploadRowPitch,
        "ProductionReflectionVelocityUpload");
    RHIBufferRef fallbackTextureUpload = CreateTextureUploadBuffer2D(
        *device,
        fallbackTexel,
        1,
        1,
        sizeof(float) * 4u,
        kUploadRowPitch,
        "ProductionReflectionFallbackTextureUpload");
    RHIBufferRef pbrBaseColorTextureUpload = CreateTextureUploadBuffer2D(
        *device,
        pbrBaseColorTexel,
        1,
        1,
        sizeof(float) * 4u,
        kUploadRowPitch,
        "ProductionReflectionPBRBaseColorTextureUpload");
    RHIBufferRef pbrMetallicRoughnessTextureUpload = CreateTextureUploadBuffer2D(
        *device,
        pbrMetallicRoughnessTexel,
        1,
        1,
        sizeof(float) * 4u,
        kUploadRowPitch,
        "ProductionReflectionPBRMetallicRoughnessTextureUpload");
    RHIBufferRef pbrNormalTextureUpload = CreateTextureUploadBuffer2D(
        *device,
        pbrNormalTexel,
        1,
        1,
        sizeof(float) * 4u,
        kUploadRowPitch,
        "ProductionReflectionPBRNormalTextureUpload");
    RHIBufferRef bc5NormalTextureUpload = CreateTextureUploadBuffer2D(
        *device, bc5NormalBlock.data(), 1, 1, 16, kUploadRowPitch,
        "ProductionReflectionBC5NormalTextureUpload");
    ASSERT_NE(bc5NormalTextureUpload.Get(), nullptr);
    RHIBufferRef pbrEmissiveTextureUpload = CreateTextureUploadBuffer2D(
        *device,
        pbrEmissiveTexel,
        1,
        1,
        sizeof(float) * 4u,
        kUploadRowPitch,
        "ProductionReflectionPBREmissiveTextureUpload");
    RHIBufferRef alphaBaseColorTextureUpload = CreateTextureUploadBuffer2D(
        *device,
        alphaCutoutTexel,
        1,
        1,
        sizeof(float) * 4u,
        kUploadRowPitch,
        "ProductionReflectionAlphaBaseColorTextureUpload");
    ASSERT_NE(sceneColorUpload.Get(), nullptr);
    ASSERT_NE(sceneDepthUpload.Get(), nullptr);
    ASSERT_NE(previousReflectionUpload.Get(), nullptr);
    ASSERT_NE(previousDepthUpload.Get(), nullptr);
    ASSERT_NE(previousNormalUpload.Get(), nullptr);
    ASSERT_NE(velocityUpload.Get(), nullptr);
    ASSERT_NE(fallbackTextureUpload.Get(), nullptr);
    ASSERT_NE(pbrBaseColorTextureUpload.Get(), nullptr);
    ASSERT_NE(pbrMetallicRoughnessTextureUpload.Get(), nullptr);
    ASSERT_NE(pbrNormalTextureUpload.Get(), nullptr);
    ASSERT_NE(pbrEmissiveTextureUpload.Get(), nullptr);
    ASSERT_NE(alphaBaseColorTextureUpload.Get(), nullptr);

    RHIDescriptorSetDesc descriptorDesc;
    descriptorDesc.layout = setLayout;
    descriptorDesc.debugName = "ProductionReflectionDescriptorSet";
    descriptorDesc.BindAccelerationStructure(RTReflectionBindings::RVX_RT_REFLECTION_TLAS_BINDING, tlas.Get());
    descriptorDesc.BindTexture(RTReflectionBindings::RVX_RT_REFLECTION_OUTPUT_BINDING, reflectionUAV.Get());
    descriptorDesc.BindTexture(RTReflectionBindings::RVX_RT_REFLECTION_SCENE_COLOR_BINDING, sceneColorSRV.Get());
    descriptorDesc.BindTexture(RTReflectionBindings::RVX_RT_REFLECTION_SCENE_DEPTH_BINDING, sceneDepthSRV.Get());
    descriptorDesc.BindBuffer(RTReflectionBindings::RVX_RT_REFLECTION_CONSTANTS_BINDING, constantBuffer.Get(), 0, sizeof(constants));
    descriptorDesc.BindBuffer(RTReflectionBindings::RVX_RT_REFLECTION_MATERIAL_METADATA_BINDING, materialMetadataBuffer.Get());
    descriptorDesc.BindBuffer(
        RTReflectionBindings::RVX_RT_REFLECTION_EXPOSURE_STATE_BINDING,
        exposureStateBuffer.Get());
    auto resolveMaterialTextureView = [&](uint32 textureIndex) -> RHITextureView*
    {
        switch (textureIndex)
        {
            case kPBRBaseColorTextureIndex:
                return pbrBaseColorTextureSRV.Get();
            case kPBRMetallicRoughnessTextureIndex:
                return pbrMetallicRoughnessTextureSRV.Get();
            case kPBRNormalTextureIndex:
                return pbrNormalTextureSRV.Get();
            case kBC5NormalTextureIndex:
                return bc5NormalTextureSRV.Get();
            case kPBREmissiveTextureIndex:
                return pbrEmissiveTextureSRV.Get();
            case kAlphaCutoutTextureIndex:
                return alphaBaseColorTextureSRV.Get();
            default:
                return fallbackTextureSRV.Get();
        }
    };

    for (uint32 textureIndex = 0; textureIndex < RTReflectionBindings::RVX_RT_REFLECTION_MAX_MATERIAL_TEXTURES; ++textureIndex)
    {
        descriptorDesc.BindTexture(RTReflectionBindings::RVX_RT_REFLECTION_MATERIAL_TEXTURES_BINDING, resolveMaterialTextureView(textureIndex), textureIndex);
    }
    descriptorDesc.BindTexture(RTReflectionBindings::RVX_RT_REFLECTION_PREVIOUS_HISTORY_BINDING, previousReflectionSRV.Get());
    descriptorDesc.BindTexture(RTReflectionBindings::RVX_RT_REFLECTION_PREVIOUS_DEPTH_BINDING, previousDepthSRV.Get());
    descriptorDesc.BindTexture(RTReflectionBindings::RVX_RT_REFLECTION_OUTPUT_DEPTH_BINDING, currentDepthUAV.Get());
    descriptorDesc.BindTexture(RTReflectionBindings::RVX_RT_REFLECTION_PREVIOUS_NORMAL_BINDING, previousNormalSRV.Get());
    descriptorDesc.BindTexture(RTReflectionBindings::RVX_RT_REFLECTION_OUTPUT_NORMAL_BINDING, currentNormalUAV.Get());
    descriptorDesc.BindBuffer(RTReflectionBindings::RVX_RT_REFLECTION_GEOMETRY_METADATA_BINDING, geometryMetadataBuffer.Get());
    for (uint32 bufferIndex = 0; bufferIndex < RTReflectionBindings::RVX_RT_REFLECTION_MAX_GEOMETRY_BUFFERS; ++bufferIndex)
    {
        descriptorDesc.BindBuffer(RTReflectionBindings::RVX_RT_REFLECTION_INDEX_BUFFERS_BINDING,
                                  bufferIndex == 0u ? reflectionIndexBuffer.Get() : fallbackRawBuffer.Get(),
                                  0,
                                  RVX_WHOLE_SIZE,
                                  bufferIndex);
        descriptorDesc.BindBuffer(RTReflectionBindings::RVX_RT_REFLECTION_UV_BUFFERS_BINDING,
                                  bufferIndex == 0u ? reflectionUVBuffer.Get() : fallbackRawBuffer.Get(),
                                  0,
                                  RVX_WHOLE_SIZE,
                                  bufferIndex);
        descriptorDesc.BindBuffer(RTReflectionBindings::RVX_RT_REFLECTION_NORMAL_BUFFERS_BINDING,
                                  bufferIndex == 0u ? reflectionNormalBuffer.Get() : fallbackRawBuffer.Get(),
                                  0,
                                  RVX_WHOLE_SIZE,
                                  bufferIndex);
        descriptorDesc.BindBuffer(RTReflectionBindings::RVX_RT_REFLECTION_TANGENT_BUFFERS_BINDING,
                                  bufferIndex == 0u ? reflectionTangentBuffer.Get() : fallbackRawBuffer.Get(),
                                  0,
                                  RVX_WHOLE_SIZE,
                                  bufferIndex);
    }
    descriptorDesc.BindTexture(RTReflectionBindings::RVX_RT_REFLECTION_SCENE_VELOCITY_BINDING, velocitySRV.Get());
    RHIDescriptorSetRef descriptorSet = device->CreateDescriptorSet(descriptorDesc);
    ASSERT_NE(descriptorSet.Get(), nullptr);

    RHIBufferDesc readbackDesc;
    readbackDesc.size = kUploadRowPitch;
    readbackDesc.usage = RHIBufferUsage::CopyDst;
    readbackDesc.memoryType = RHIMemoryType::Readback;
    readbackDesc.debugName = "ProductionReflectionReadback";
    RHIBufferRef readbackBuffer = device->CreateBuffer(readbackDesc);
    ASSERT_NE(readbackBuffer.Get(), nullptr);

    auto writeGeometryMetadata = [&](bool enableUV,
                                     bool enableNormalAndTangent,
                                     const char* debugName) -> bool
    {
        RayTracingTestAlphaMetadata updatedGeometryMetadata = geometryMetadata;
        if (enableUV || enableNormalAndTangent)
        {
            updatedGeometryMetadata.flags = kAlphaHasIndexBufferFlag | kAlphaIndexFormatUInt32Flag;
            updatedGeometryMetadata.indexBufferTableIndex = 0u;
        }
        if (enableUV)
        {
            updatedGeometryMetadata.flags |= kAlphaHasUVBufferFlag;
            updatedGeometryMetadata.uvBufferTableIndex = 0u;
            updatedGeometryMetadata.baseColorSamplerFlags = kAlphaMagNearestFlag;
        }
        if (enableNormalAndTangent)
        {
            updatedGeometryMetadata.flags |= kAlphaHasNormalBufferFlag | kAlphaHasTangentBufferFlag;
            updatedGeometryMetadata.normalBufferTableIndex = 0u;
            updatedGeometryMetadata.tangentBufferTableIndex = 0u;
        }

        void* mappedGeometry = geometryMetadataBuffer->Map();
        if (!mappedGeometry)
        {
            ADD_FAILURE() << "Failed to map production reflection geometry metadata for " << debugName;
            return false;
        }

        std::memcpy(mappedGeometry, &updatedGeometryMetadata, sizeof(updatedGeometryMetadata));
        geometryMetadataBuffer->Unmap();
        return true;
    };

    auto writeMaterialMetadataDetailed = [&](float alpha,
                                             uint32 textureFlags,
                                             uint32 baseColorTextureTableIndex,
                                             uint32 metallicRoughnessTextureTableIndex,
                                             uint32 normalTextureTableIndex,
                                             uint32 emissiveTextureTableIndex,
                                             float metallic,
                                             float roughness,
                                             float normalScale,
                                             Vec4 emissiveFactor,
                                             const char* debugName) -> bool
    {
        RayTracingTestMaterialMetadata updatedMaterialMetadata = materialMetadata;
        updatedMaterialMetadata.baseColorFactor = Vec4(kBaseColorR, kBaseColorG, kBaseColorB, alpha);
        updatedMaterialMetadata.emissiveFactor = emissiveFactor;
        updatedMaterialMetadata.materialFactors = Vec4(metallic, roughness, 0.5f, normalScale);
        updatedMaterialMetadata.flags = kMaterialAlphaTestFlag | textureFlags;
        if ((textureFlags & kMaterialBaseColorTextureFlag) != 0u)
        {
            updatedMaterialMetadata.baseColorTextureTableIndex = baseColorTextureTableIndex;
            updatedMaterialMetadata.baseColorTextureSampling.samplerFlags = kAlphaMagNearestFlag;
        }
        if ((textureFlags & kMaterialMetallicRoughnessTextureFlag) != 0u)
        {
            updatedMaterialMetadata.metallicRoughnessTextureTableIndex = metallicRoughnessTextureTableIndex;
            updatedMaterialMetadata.metallicRoughnessTextureSampling.samplerFlags = kAlphaMagNearestFlag;
        }
        if ((textureFlags & kMaterialNormalTextureFlag) != 0u)
        {
            updatedMaterialMetadata.normalTextureTableIndex = normalTextureTableIndex;
            updatedMaterialMetadata.normalTextureSampling.samplerFlags = kAlphaMagNearestFlag;
            updatedMaterialMetadata.normalMapEncoding = normalTextureTableIndex == kBC5NormalTextureIndex
                ? MaterialNormalMapEncoding::XYUnorm : MaterialNormalMapEncoding::RGBUnorm;
        }
        if ((textureFlags & kMaterialEmissiveTextureFlag) != 0u)
        {
            updatedMaterialMetadata.emissiveTextureTableIndex = emissiveTextureTableIndex;
            updatedMaterialMetadata.emissiveTextureSampling.samplerFlags = kAlphaMagNearestFlag;
        }

        void* mappedMaterial = materialMetadataBuffer->Map();
        if (!mappedMaterial)
        {
            ADD_FAILURE() << "Failed to map production reflection material metadata for " << debugName;
            return false;
        }

        std::memcpy(mappedMaterial, &updatedMaterialMetadata, sizeof(updatedMaterialMetadata));
        materialMetadataBuffer->Unmap();
        return true;
    };

    auto writeMaterialMetadata = [&](float alpha, bool useBaseColorTexture, const char* debugName) -> bool
    {
        return writeMaterialMetadataDetailed(
            alpha,
            useBaseColorTexture ? kMaterialBaseColorTextureFlag : 0u,
            useBaseColorTexture ? kAlphaCutoutTextureIndex : RVX_INVALID_INDEX,
            RVX_INVALID_INDEX,
            RVX_INVALID_INDEX,
            RVX_INVALID_INDEX,
            0.0f,
            kRoughness,
            1.0f,
            Vec4(0.0f, 0.0f, 0.0f, 1.0f),
            debugName);
    };

    bool accelerationStructuresBuilt = false;
    RHIResourceState reflectionState = RHIResourceState::Common;
    auto dispatchAndReadReflection = [&](const char* debugName, float* outObserved) -> bool
    {
        RHICommandContextRef ctx = device->CreateCommandContext(RHICommandQueueType::Graphics);
        if (!ctx)
        {
            ADD_FAILURE() << "Failed to create production reflection command context for " << debugName;
            return false;
        }

        auto copyUploadToTexture = [&](RHIBuffer* uploadBuffer, RHITexture* texture, uint32 width, uint32 height)
        {
            ctx->TextureBarrier(texture, RHIResourceState::Common, RHIResourceState::CopyDest);
            RHIBufferTextureCopyDesc copyDesc;
            copyDesc.bufferRowPitch = kUploadRowPitch;
            copyDesc.textureRegion = RHIRect{0, 0, width, height};
            ctx->CopyBufferToTexture(uploadBuffer, texture, copyDesc);
            ctx->TextureBarrier(texture, RHIResourceState::CopyDest, RHIResourceState::ShaderResource);
        };

        ctx->Begin();
        if (!accelerationStructuresBuilt)
        {
            copyUploadToTexture(sceneColorUpload.Get(), sceneColorTexture.Get(), kSceneWidth, kSceneHeight);
            copyUploadToTexture(sceneDepthUpload.Get(), sceneDepthTexture.Get(), kSceneWidth, kSceneHeight);
            copyUploadToTexture(previousReflectionUpload.Get(), previousReflectionTexture.Get(), 1, 1);
            copyUploadToTexture(previousDepthUpload.Get(), previousDepthTexture.Get(), 1, 1);
            copyUploadToTexture(previousNormalUpload.Get(), previousNormalTexture.Get(), 1, 1);
            copyUploadToTexture(velocityUpload.Get(), velocityTexture.Get(), kSceneWidth, kSceneHeight);
            copyUploadToTexture(fallbackTextureUpload.Get(), fallbackTexture.Get(), 1, 1);
            copyUploadToTexture(pbrBaseColorTextureUpload.Get(), pbrBaseColorTexture.Get(), 1, 1);
            copyUploadToTexture(pbrMetallicRoughnessTextureUpload.Get(), pbrMetallicRoughnessTexture.Get(), 1, 1);
            copyUploadToTexture(pbrNormalTextureUpload.Get(), pbrNormalTexture.Get(), 1, 1);
            copyUploadToTexture(bc5NormalTextureUpload.Get(), bc5NormalTexture.Get(), 4, 4);
            copyUploadToTexture(pbrEmissiveTextureUpload.Get(), pbrEmissiveTexture.Get(), 1, 1);
            copyUploadToTexture(alphaBaseColorTextureUpload.Get(), alphaBaseColorTexture.Get(), 1, 1);
            ctx->TextureBarrier(reflectionTexture.Get(), reflectionState, RHIResourceState::UnorderedAccess);
            ctx->TextureBarrier(currentDepthTexture.Get(), RHIResourceState::Common, RHIResourceState::UnorderedAccess);
            ctx->TextureBarrier(currentNormalTexture.Get(), RHIResourceState::Common, RHIResourceState::UnorderedAccess);
            ctx->BufferBarrier({blasScratch.Get(), RHIResourceState::Common, RHIResourceState::UnorderedAccess});
            ctx->BuildBottomLevelAccelerationStructure(blas.Get(), blasDesc, blasScratch.Get());
            ctx->BufferBarrier({tlasScratch.Get(), RHIResourceState::Common, RHIResourceState::UnorderedAccess});
            ctx->BuildTopLevelAccelerationStructure(tlas.Get(), tlasDesc, tlasScratch.Get());
            accelerationStructuresBuilt = true;
        }
        else
        {
            ctx->TextureBarrier(reflectionTexture.Get(), reflectionState, RHIResourceState::UnorderedAccess);
        }

        ctx->SetPipeline(pipeline);
        ctx->SetDescriptorSet(0, descriptorSet.Get());
        ctx->DispatchRays({shaderTable, 1, 1, 1});
        ctx->TextureBarrier(reflectionTexture.Get(), RHIResourceState::UnorderedAccess, RHIResourceState::CopySource);
        reflectionState = RHIResourceState::CopySource;

        RHIBufferTextureCopyDesc readbackCopy;
        readbackCopy.bufferRowPitch = kUploadRowPitch;
        readbackCopy.textureRegion = RHIRect{0, 0, 1, 1};
        ctx->CopyTextureToBuffer(reflectionTexture.Get(), readbackBuffer.Get(), readbackCopy);
        ctx->End();

        RHIFenceRef fence = device->CreateFence(0);
        if (!fence)
        {
            ADD_FAILURE() << "Failed to create production reflection fence for " << debugName;
            return false;
        }

        const uint64 submittedValue = device->SubmitCommandContext(ctx.Get(), fence.Get());
        if (submittedValue == 0u)
        {
            ADD_FAILURE() << "Failed to submit production reflection command context for " << debugName;
            return false;
        }

        device->WaitForFence(fence.Get(), submittedValue);
        EXPECT_GE(fence->GetCompletedValue(), submittedValue);

        void* mappedReadback = readbackBuffer->Map();
        if (!mappedReadback)
        {
            ADD_FAILURE() << "Failed to map production reflection readback for " << debugName;
            return false;
        }

        const float* observed = static_cast<const float*>(mappedReadback);
        std::memcpy(outObserved, observed, sizeof(float) * 4u);
        readbackBuffer->Unmap();
        return true;
    };

    float observedHit[4] = {};
    ASSERT_TRUE(writeMaterialMetadata(1.0f, false, "alpha-pass"));
    ASSERT_TRUE(dispatchAndReadReflection("alpha-pass", observedHit));
    EXPECT_NEAR(observedHit[0],
                kExpectedR * kCurrentProducerPreExposure,
                2.0e-3f);
    EXPECT_NEAR(observedHit[1],
                kExpectedG * kCurrentProducerPreExposure,
                2.0e-3f);
    EXPECT_NEAR(observedHit[2],
                kExpectedB * kCurrentProducerPreExposure,
                2.0e-3f);
    EXPECT_NEAR(observedHit[3], 1.0f, 1.0e-4f);

    float observedCutout[4] = {};
    ASSERT_TRUE(writeMaterialMetadata(0.0f, false, "alpha-cutout"));
    ASSERT_TRUE(dispatchAndReadReflection("alpha-cutout", observedCutout));
    EXPECT_NEAR(observedCutout[0], 0.0f, 1.0e-4f);
    EXPECT_NEAR(observedCutout[1], 0.0f, 1.0e-4f);
    EXPECT_NEAR(observedCutout[2], 0.0f, 1.0e-4f);
    EXPECT_NEAR(observedCutout[3], 0.0f, 1.0e-4f);

    float observedTextureCutout[4] = {};
    ASSERT_TRUE(writeGeometryMetadata(true, false, "texture-alpha-cutout"));
    ASSERT_TRUE(writeMaterialMetadata(1.0f, true, "texture-alpha-cutout"));
    ASSERT_TRUE(dispatchAndReadReflection("texture-alpha-cutout", observedTextureCutout));
    EXPECT_NEAR(observedTextureCutout[0], 0.0f, 1.0e-4f);
    EXPECT_NEAR(observedTextureCutout[1], 0.0f, 1.0e-4f);
    EXPECT_NEAR(observedTextureCutout[2], 0.0f, 1.0e-4f);
    EXPECT_NEAR(observedTextureCutout[3], 0.0f, 1.0e-4f);

    float observedPBRTextures[4] = {};
    ASSERT_TRUE(writeGeometryMetadata(true, false, "pbr-textures"));
    ASSERT_TRUE(writeMaterialMetadataDetailed(
        1.0f,
        kMaterialBaseColorTextureFlag |
            kMaterialMetallicRoughnessTextureFlag |
            kMaterialEmissiveTextureFlag,
        kPBRBaseColorTextureIndex,
        kPBRMetallicRoughnessTextureIndex,
        RVX_INVALID_INDEX,
        kPBREmissiveTextureIndex,
        1.0f,
        0.8f,
        1.0f,
        Vec4(0.2f, 0.1f, 0.05f, 2.0f),
        "pbr-textures"));
    ASSERT_TRUE(dispatchAndReadReflection("pbr-textures", observedPBRTextures));
    EXPECT_NEAR(observedPBRTextures[0],
                0.4352f * kCurrentProducerPreExposure,
                2.0e-3f);
    EXPECT_NEAR(observedPBRTextures[1],
                0.1217f * kCurrentProducerPreExposure,
                2.0e-3f);
    EXPECT_NEAR(observedPBRTextures[2],
                0.112075f * kCurrentProducerPreExposure,
                2.0e-3f);
    EXPECT_NEAR(observedPBRTextures[3], 1.0f, 1.0e-4f);

    float observedNormalMap[4] = {};
    ASSERT_TRUE(writeGeometryMetadata(true, true, "normal-map"));
    ASSERT_TRUE(writeMaterialMetadataDetailed(
        1.0f,
        kMaterialNormalTextureFlag,
        RVX_INVALID_INDEX,
        RVX_INVALID_INDEX,
        kPBRNormalTextureIndex,
        RVX_INVALID_INDEX,
        0.0f,
        kRoughness,
        1.0f,
        Vec4(0.0f, 0.0f, 0.0f, 1.0f),
        "normal-map"));
    ASSERT_TRUE(dispatchAndReadReflection("normal-map", observedNormalMap));
    EXPECT_NEAR(observedNormalMap[0],
                0.916235f * kCurrentProducerPreExposure,
                3.0e-3f);
    EXPECT_NEAR(observedNormalMap[1],
                0.898399f * kCurrentProducerPreExposure,
                3.0e-3f);
    EXPECT_NEAR(observedNormalMap[2],
                0.889481f * kCurrentProducerPreExposure,
                3.0e-3f);
    EXPECT_NEAR(observedNormalMap[3], 1.0f, 1.0e-4f);

    float observedBC5Normal[4] = {};
    ASSERT_TRUE(writeMaterialMetadataDetailed(
        1.0f, kMaterialNormalTextureFlag, RVX_INVALID_INDEX, RVX_INVALID_INDEX,
        kBC5NormalTextureIndex, RVX_INVALID_INDEX, 0.0f, kRoughness, 1.0f,
        Vec4(0.0f, 0.0f, 0.0f, 1.0f), "bc5-normal-map"));
    ASSERT_TRUE(dispatchAndReadReflection("bc5-normal-map", observedBC5Normal));
    for (size_t channel = 0; channel < 3; ++channel)
    {
        EXPECT_NEAR(observedBC5Normal[channel], observedNormalMap[channel],
                    0.02f * kCurrentProducerPreExposure);
    }
    EXPECT_NEAR(observedBC5Normal[3], 1.0f, 1.0e-4f);

    // Exercise the production shader's temporal exposure-domain conversion.
    // The stored history is authored at y and contains twice the physical hit
    // response.  Multiplying it by x/y therefore produces twice the current
    // pre-exposed response, and a fixed 0.85 history weight yields 1.85x.
    ASSERT_TRUE(writeGeometryMetadata(false, false, "pre-exposure-history"));
    ASSERT_TRUE(writeMaterialMetadata(1.0f, false, "pre-exposure-history"));
    constants.historyParams.x = 1.0f;
    constants.historyClampParams.x = 0.0f;
    void* mappedConstants = constantBuffer->Map();
    ASSERT_NE(mappedConstants, nullptr);
    std::memcpy(mappedConstants, &constants, sizeof(constants));
    constantBuffer->Unmap();

    float observedPreExposureHistory[4] = {};
    ASSERT_TRUE(dispatchAndReadReflection(
        "pre-exposure-history", observedPreExposureHistory));
    constexpr float kHistoryBlendScale = 1.85f;
    EXPECT_NEAR(observedPreExposureHistory[0],
                kExpectedR * kCurrentProducerPreExposure *
                    kHistoryBlendScale,
                3.0e-3f);
    EXPECT_NEAR(observedPreExposureHistory[1],
                kExpectedG * kCurrentProducerPreExposure *
                    kHistoryBlendScale,
                3.0e-3f);
    EXPECT_NEAR(observedPreExposureHistory[2],
                kExpectedB * kCurrentProducerPreExposure *
                    kHistoryBlendScale,
                3.0e-3f);
    EXPECT_NEAR(observedPreExposureHistory[3], 1.0f, 1.0e-4f);

    // A finite but shader-ABI-out-of-range exposure must not silently fall
    // back to unit exposure or reuse the valid history above.
    RayTracedReflectionExposureState invalidExposureState = exposureState;
    invalidExposureState.exposureValues[0] = std::nextafter(
        RVX_RENDER_EXPOSURE_MAX_SCALE,
        std::numeric_limits<float32>::infinity());
    void* mappedExposureState = exposureStateBuffer->Map();
    ASSERT_NE(mappedExposureState, nullptr);
    std::memcpy(mappedExposureState,
                &invalidExposureState,
                sizeof(invalidExposureState));
    exposureStateBuffer->Unmap();

    float observedInvalidExposure[4] = {};
    ASSERT_TRUE(dispatchAndReadReflection(
        "invalid-pre-exposure", observedInvalidExposure));
    EXPECT_NEAR(observedInvalidExposure[0], 0.0f, 1.0e-4f);
    EXPECT_NEAR(observedInvalidExposure[1], 0.0f, 1.0e-4f);
    EXPECT_NEAR(observedInvalidExposure[2], 0.0f, 1.0e-4f);
    EXPECT_NEAR(observedInvalidExposure[3], 0.0f, 1.0e-4f);

    device->WaitIdle();
    cache.Shutdown();
}
