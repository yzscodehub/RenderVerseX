#include "Common/AmbientProjectionNative.h"
#include "Common/CameraVelocityNative.h"
#include "Common/GpuTestUtils.h"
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
#include "Render/Context/RenderContext.h"
#include "Render/Graph/RenderGraph.h"
#include "Render/GPUUploadService.h"
#include "Render/Material/MaterialGPUData.h"
#include "Render/PipelineCache.h"
#include "Render/PostProcess/Exposure.h"
#include "Render/Submission/RasterInstanceStream.h"
#include "RenderContracts/RenderExposure.h"
#include "RenderContracts/ResourceUploadRequest.h"
#include "RHI/RHI.h"
#include "RHI_BackendFactory/RHIBackendFactory.h"
#include "ShaderCompiler/ShaderCompiler.h"
#include "VulkanCommandContext.h"
#include "VulkanCommon.h"
#include "VulkanDevice.h"
#include "VulkanPipeline.h"
#include "VulkanRayTracing.h"
#include "VulkanResources.h"
#include "VulkanSwapChain.h"

#define GLFW_INCLUDE_VULKAN
#include <GLFW/glfw3.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

using namespace RVX;

namespace
{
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

    class HiddenVulkanPresentationWindow final
    {
    public:
        HiddenVulkanPresentationWindow() = default;

        ~HiddenVulkanPresentationWindow()
        {
            Shutdown();
        }

        HiddenVulkanPresentationWindow(const HiddenVulkanPresentationWindow&) = delete;
        HiddenVulkanPresentationWindow& operator=(const HiddenVulkanPresentationWindow&) = delete;

        [[nodiscard]] bool Initialize(uint32 width, uint32 height)
        {
            // The vcpkg Vulkan loader can be outside GLFW's default dynamic
            // loader search path in CI, so register the linked loader before
            // GLFW performs its first Vulkan query.
            glfwInitVulkanLoader(vkGetInstanceProcAddr);
            if (glfwInit() != GLFW_TRUE)
            {
                return false;
            }
            m_glfwInitialized = true;
            glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
            glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
            glfwWindowHint(GLFW_RESIZABLE, GLFW_FALSE);
            m_window = glfwCreateWindow(static_cast<int>(width),
                                        static_cast<int>(height),
                                        "RenderVerseX Vulkan Abort Validation",
                                        nullptr,
                                        nullptr);
            return m_window != nullptr;
        }

        [[nodiscard]] HAL::NativeSurfaceDesc Capture(uint64 generation) const
        {
            HAL::NativeSurfaceDesc surface;
            if (m_window == nullptr)
            {
                return surface;
            }

            int width = 0;
            int height = 0;
            glfwGetFramebufferSize(m_window, &width, &height);
            surface.platform = HAL::NativeSurfacePlatform::GLFW;
            surface.backendWindow = reinterpret_cast<uintptr_t>(m_window);
            surface.width = static_cast<uint32>(width);
            surface.height = static_cast<uint32>(height);
            surface.contentScale = 1.0f;
            surface.generation = generation;
            return surface;
        }

    private:
        void Shutdown()
        {
            if (m_window != nullptr)
            {
                glfwDestroyWindow(m_window);
                m_window = nullptr;
            }
            if (m_glfwInitialized)
            {
                glfwTerminate();
                m_glfwInitialized = false;
            }
        }

        GLFWwindow* m_window = nullptr;
        bool m_glfwInitialized = false;
    };

    class LegacyMappedBuffer : public RHIBuffer
    {
    public:
        uint64 GetSize() const override { return m_storage.size(); }
        RHIBufferUsage GetUsage() const override { return RHIBufferUsage::CopyDst; }
        RHIMemoryType GetMemoryType() const override { return RHIMemoryType::Upload; }
        uint32 GetStride() const override { return sizeof(uint32); }

        void* Map() override
        {
            ++m_mapCount;
            return m_storage.data();
        }

        void Unmap() override
        {
            ++m_unmapCount;
        }

        std::array<uint8, 16> m_storage{};
        uint32 m_mapCount = 0;
        uint32 m_unmapCount = 0;
    };

    class FailingCommitBuffer final : public LegacyMappedBuffer
    {
    public:
        bool CommitMappedWrite() override
        {
            ++m_commitCount;
            if (m_failNextCommit)
            {
                m_failNextCommit = false;
                return false;
            }

            Unmap();
            return true;
        }

        uint32 m_commitCount = 0;
        bool m_failNextCommit = true;
    };

    RHIShaderRef CompileInlineVulkanGraphicsShader(IRHIDevice& device,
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
        options.targetBackend = RHIBackendType::Vulkan;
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

    RHIShaderRef CompileVulkanSurfaceMaterialValidationShader(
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
        options.targetBackend = RHIBackendType::Vulkan;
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

    RHIBufferRef CreateVulkanUploadBuffer(IRHIDevice& device,
                                          RHIBufferUsage usage,
                                          uint32 stride,
                                          const void* data,
                                          uint64 dataSize,
                                          const char* debugName)
    {
        RHIBufferDesc bufferDesc;
        bufferDesc.size = dataSize;
        bufferDesc.usage = usage;
        bufferDesc.memoryType = RHIMemoryType::Upload;
        bufferDesc.stride = stride;
        bufferDesc.debugName = debugName;
        RHIBufferRef buffer = device.CreateBuffer(bufferDesc);
        if (!buffer)
        {
            ADD_FAILURE() << "Failed to create upload buffer " << debugName;
            return {};
        }

        void* mapped = buffer->Map();
        if (!mapped)
        {
            ADD_FAILURE() << "Failed to map upload buffer " << debugName;
            return {};
        }
        std::memcpy(mapped, data, static_cast<size_t>(dataSize));
        buffer->Unmap();
        return buffer;
    }

    RHITextureViewRef CreateVulkanRenderTargetView(IRHIDevice& device,
                                                    RHITexture* texture)
    {
        RHITextureViewDesc viewDesc;
        viewDesc.type = RHITextureViewType::RenderTarget;
        viewDesc.format = RHIFormat::RGBA8_UNORM;
        viewDesc.dimension = RHITextureDimension::Texture2D;
        viewDesc.debugName = "VulkanNativeIndexedIndirectRTV";
        return device.CreateTextureView(texture, viewDesc);
    }

    RHITextureViewRef CreateVulkanDepthStencilView(IRHIDevice& device,
                                                    RHITexture* texture)
    {
        RHITextureViewDesc viewDesc;
        viewDesc.type = RHITextureViewType::DepthStencil;
        viewDesc.format = RHIFormat::D32_FLOAT;
        viewDesc.dimension = RHITextureDimension::Texture2D;
        viewDesc.debugName = "VulkanDynamicRenderingDSV";
        return device.CreateTextureView(texture, viewDesc);
    }

    RHITextureViewRef CreateVulkanTextureView(IRHIDevice& device,
                                               RHITexture* texture,
                                               RHITextureViewType type,
                                               RHIFormat format,
                                               RHITextureDimension dimension,
                                               const char* debugName)
    {
        RHITextureViewDesc viewDesc;
        viewDesc.type = type;
        viewDesc.format = format;
        viewDesc.dimension = dimension;
        viewDesc.debugName = debugName;
        return device.CreateTextureView(texture, viewDesc);
    }

    /**
     * @brief Keep the required native suite executable on software adapters
     * that do not expose the optional multi-draw/count path.
     *
     * The full raster parity qualification runs whenever all of its hardware
     * prerequisites are published.  Otherwise this branch proves that the
     * backend's public fallback contract remains honest rather than marking
     * the required test as skipped.
     */
    bool CanRunOptionalIndexedIndirectQualification(
        const RHICapabilities& capabilities)
    {
        const RHIIndexedIndirectExecutionCapabilities& indirect =
            capabilities.indexedIndirectExecution;
        if (indirect.supportsFirstInstance &&
            indirect.supportsCountBuffer &&
            indirect.maxDrawCount >= 3u)
        {
            return true;
        }

        EXPECT_TRUE(indirect.supportsFixedCount);
        EXPECT_EQ(capabilities.supportsIndirectDrawCount,
                  indirect.supportsCountBuffer);
        if (!indirect.supportsCountBuffer)
        {
            // Count-buffer dispatch is a distinct optional path.  The
            // single-command fixed-count fallback must not advertise it.
            EXPECT_FALSE(capabilities.supportsIndirectDrawCount);
        }
        if (!indirect.supportsFirstInstance)
        {
            RHIIndexedIndirectExecutionDesc descriptor;
            descriptor.mode = RHIIndirectExecutionMode::CountBuffer;
            descriptor.maxDrawCount = 1u;
            descriptor.requiresFirstInstance = true;
            const RHIIndexedIndirectExecutionValidationResult validation =
                ValidateRHIIndexedIndirectExecutionDesc(capabilities,
                                                        descriptor);
            if (indirect.supportsCountBuffer)
            {
                EXPECT_EQ(validation.code,
                          RHIIndexedIndirectExecutionValidationCode::FirstInstanceUnsupported);
            }
            else
            {
                EXPECT_EQ(validation.code,
                          RHIIndexedIndirectExecutionValidationCode::CapabilityUnsupported);
            }
        }
        if (indirect.maxDrawCount < 3u)
        {
            EXPECT_LT(indirect.maxDrawCount, 3u);
        }
        return false;
    }

    /**
     * @brief Verify the graphics-queue fallback when no dedicated compute
     * family is present instead of skipping the required native test.
     */
    bool CanRunOptionalDedicatedComputeQualification(
        const VulkanDevice& device,
        const RHICapabilities& capabilities)
    {
        if (device.GetComputeQueueFamily() != device.GetGraphicsQueueFamily())
        {
            return true;
        }

        EXPECT_FALSE(capabilities.supportsAsyncCompute);
        EXPECT_EQ(capabilities.queueTopology.logicalQueueDomains[1],
                  GPUQueueDomain::Graphics);
        return false;
    }

    struct NativeCullRasterReadback
    {
        std::array<uint8, 4> centerPixel{};
        bool completed = false;
    };

    /**
     * @brief Submit one real Vulkan raster draw and read back its center pixel.
     *
     * The raster cases mirror the production surface policy: the shader applies
     * the same clip-Y negation as ApplyBackendClipConvention(), so canonical
     * counter-clockwise engine geometry remains counter-clockwise at the RHI
     * contract and a negative determinant reverses it.
     */
    NativeCullRasterReadback ExecuteNativeCullRasterScenario(
        IRHIDevice& device,
        VulkanDevice& vulkanDevice,
        RHIFrontFace frontFace,
        RHICullMode cullMode,
        bool reverseIndices,
        const char* debugName)
    {
        NativeCullRasterReadback result;
        const VulkanValidationMessageCounts messagesBefore =
            vulkanDevice.GetValidationMessageCounts();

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
                // Production Vulkan view constants negate the output clip-Y
                // row in ApplyBackendClipConvention(). Keep that transform in
                // this native proof so it validates the composed policy rather
                // than raw Vulkan viewport semantics in isolation.
                output.position = float4(position.x, -position.y, 0.0, 1.0);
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

        RHIShaderRef vertexShader = CompileInlineVulkanGraphicsShader(
            device, RHIShaderStage::Vertex, "VSMain", kVertexShaderSource,
            "vs_6_0", "VulkanNativeCullRasterVS");
        RHIShaderRef pixelShader = CompileInlineVulkanGraphicsShader(
            device, RHIShaderStage::Pixel, "PSMain", kPixelShaderSource,
            "ps_6_0", "VulkanNativeCullRasterPS");
        if (!vertexShader || !pixelShader)
        {
            return result;
        }

        RHIPipelineLayoutDesc layoutDesc;
        layoutDesc.debugName = "VulkanNativeCullRasterLayout";
        RHIPipelineLayoutRef pipelineLayout = device.CreatePipelineLayout(layoutDesc);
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
        pipelineDesc.debugName = "VulkanNativeCullRasterPipeline";
        RHIPipelineRef pipeline = device.CreateGraphicsPipeline(pipelineDesc);
        if (!pipeline)
        {
            ADD_FAILURE() << debugName << " failed to create a raster pipeline";
            return result;
        }

        const std::array<uint32, 3> indices = reverseIndices
            ? std::array<uint32, 3>{0u, 2u, 1u}
            : std::array<uint32, 3>{0u, 1u, 2u};
        RHIBufferRef indexBuffer = CreateVulkanUploadBuffer(
            device,
            RHIBufferUsage::Index,
            sizeof(uint32),
            indices.data(),
            sizeof(indices),
            "VulkanNativeCullRasterIndices");

        constexpr uint32 kExtent = 32u;
        constexpr uint32 kRowPitch = 256u;
        RHITextureDesc renderTargetDesc = RHITextureDesc::Texture2D(
            kExtent,
            kExtent,
            RHIFormat::RGBA8_UNORM,
            RHITextureUsage::RenderTarget | RHITextureUsage::CopySrc);
        renderTargetDesc.debugName = "VulkanNativeCullRasterRenderTarget";
        RHITextureRef renderTarget = device.CreateTexture(renderTargetDesc);
        RHITextureViewRef renderTargetView = CreateVulkanRenderTargetView(
            device, renderTarget.Get());

        RHIBufferDesc readbackDesc;
        readbackDesc.size = static_cast<uint64>(kRowPitch) * kExtent;
        readbackDesc.usage = RHIBufferUsage::CopyDst;
        readbackDesc.memoryType = RHIMemoryType::Readback;
        readbackDesc.debugName = "VulkanNativeCullRasterReadback";
        RHIBufferRef readbackBuffer = device.CreateBuffer(readbackDesc);
        if (!indexBuffer || !renderTarget || !renderTargetView || !readbackBuffer)
        {
            ADD_FAILURE() << debugName << " failed to create raster resources";
            return result;
        }

        RHICommandContextRef context = device.CreateCommandContext(
            RHICommandQueueType::Graphics);
        RHIFenceRef fence = device.CreateFence(0);
        if (!context || !fence)
        {
            ADD_FAILURE() << debugName << " failed to create a context or fence";
            return result;
        }

        context->Begin();
        context->TextureBarrier({renderTarget.Get(), RHIResourceState::Undefined,
                                 RHIResourceState::RenderTarget});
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
        context->TextureBarrier({renderTarget.Get(), RHIResourceState::RenderTarget,
                                 RHIResourceState::CopySource});
        context->BufferBarrier({readbackBuffer.Get(), RHIResourceState::Common,
                                RHIResourceState::CopyDest});
        RHIBufferTextureCopyDesc readbackCopy;
        readbackCopy.bufferRowPitch = kRowPitch;
        readbackCopy.textureRegion = {0, 0, kExtent, kExtent};
        context->CopyTextureToBuffer(renderTarget.Get(), readbackBuffer.Get(), readbackCopy);
        context->BufferBarrier({readbackBuffer.Get(), RHIResourceState::CopyDest,
                                RHIResourceState::Common});
        context->End();

        const uint64 submittedValue = device.SubmitCommandContext(context.Get(), fence.Get());
        if (submittedValue == 0)
        {
            ADD_FAILURE() << debugName << " failed to submit raster work";
            return result;
        }
        device.WaitForFence(fence.Get(), submittedValue);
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

        device.WaitIdle();
        const VulkanValidationMessageCounts messagesAfter =
            vulkanDevice.GetValidationMessageCounts();
        if (messagesAfter.errors != messagesBefore.errors ||
            messagesAfter.warnings != messagesBefore.warnings)
        {
            ADD_FAILURE() << debugName << " emitted Vulkan validation messages; errors "
                          << messagesBefore.errors << " -> " << messagesAfter.errors
                          << ", warnings " << messagesBefore.warnings << " -> "
                          << messagesAfter.warnings;
            return result;
        }

        result.completed = true;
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

    struct NativeSurfaceAlphaMaskReadback
    {
        static constexpr uint32 Extent = 32u;
        std::array<uint8, Extent * Extent> coverage{};
        std::array<uint8, 4> centerPixel{};
        bool completed = false;
    };

    struct NativeNormalMapReadbackCase
    {
        std::array<uint8, 3> texel;
        RHIFormat format;
        float normalScale = 1.0f;
    };

    NativeSurfaceAlphaMaskReadback ExecuteNativeSurfaceAlphaMaskScenario(
        IRHIDevice& device,
        VulkanDevice& vulkanDevice,
        const char* sourceFile,
        const char* pixelEntry,
        bool useUV1,
        const char* debugName,
        const NativeNormalMapReadbackCase* normalReadback = nullptr)
    {
        NativeSurfaceAlphaMaskReadback result;
        const char* phase = "initialization";
        try
        {
        const VulkanValidationMessageCounts messagesBefore =
            vulkanDevice.GetValidationMessageCounts();
        phase = "shader source discovery";
        const std::filesystem::path shaderDirectory = FindRenderShaderDirectory();
        if (shaderDirectory.empty())
        {
            ADD_FAILURE() << debugName << " could not locate Render/Shaders";
            return result;
        }

        // The vertex shims only provide the semantic contract consumed by the
        // production PS entries. They deliberately contain no alpha, UV-set,
        // transform, or material policy.
        constexpr const char* kMainVertexShaderSource = R"(
            struct VSInput { float2 Position : POSITION; float2 TexCoord : TEXCOORD0; float2 TexCoord1 : TEXCOORD1; };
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
                output.Position = float4(input.Position.x, -input.Position.y, 0.5, 1.0);
                output.WorldPos = float3(0.0, 0.0, 1.0);
                output.WorldNormal = float3(0.0, 0.0, 1.0);
                output.TexCoord = input.TexCoord;
                output.TexCoord1 = input.TexCoord1;
                output.WorldTangent = float4(1.0, 0.0, 0.0, 1.0);
                output.ReceivesShadowValue = 0.0;
                output.MaterialParameterSlot = 0xffffffffu;
                return output;
            }
        )";
        constexpr const char* kDepthVertexShaderSource = R"(
            struct VSInput { float2 Position : POSITION; float2 TexCoord : TEXCOORD0; float2 TexCoord1 : TEXCOORD1; };
            struct PSInput { float4 Position : SV_POSITION; float2 TexCoord : TEXCOORD0; float2 TexCoord1 : TEXCOORD1; };
            PSInput VSMain(VSInput input)
            {
                PSInput output;
                output.Position = float4(input.Position.x, -input.Position.y, 0.5, 1.0);
                output.TexCoord = input.TexCoord;
                output.TexCoord1 = input.TexCoord1;
                return output;
            }
        )";
        constexpr const char* kVelocityVertexShaderSource = R"(
            struct VSInput { float2 Position : POSITION; float2 TexCoord : TEXCOORD0; float2 TexCoord1 : TEXCOORD1; };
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
                output.Position = float4(input.Position.x, -input.Position.y, 0.5, 1.0);
                output.CurrentClip = output.Position;
                output.PreviousClip = output.Position;
                output.HistoryValid = 1.0;
                output.TexCoord = input.TexCoord;
                output.TexCoord1 = input.TexCoord1;
                output.NdcYScale = -1.0;
                return output;
            }
        )";
        // Vulkan's current RHI copy path deliberately supports color images
        // only. Read depth through a native sampled-depth pass, preserving the
        // actual production depth-only draw and avoiding a software readback.
        constexpr const char* kDepthReadbackVertexShaderSource = R"(
            struct Output { float4 Position : SV_POSITION; float2 UV : TEXCOORD0; };
            Output VSMain(uint vertexId : SV_VertexID)
            {
                const float2 position = vertexId == 0 ? float2(-1.0, -1.0) :
                    (vertexId == 1 ? float2(-1.0, 3.0) : float2(3.0, -1.0));
                Output output;
                output.Position = float4(position.x, -position.y, 0.0, 1.0);
                // Position has the production Vulkan clip-Y conversion. Keep
                // the sampled-depth coordinate in framebuffer orientation.
                output.UV = float2(position.x * 0.5 + 0.5,
                                   0.5 - position.y * 0.5);
                return output;
            }
        )";
        constexpr const char* kDepthReadbackPixelShaderSource = R"(
            Texture2D<float> SourceDepth : register(t0);
            SamplerState SourceSampler : register(s1);
            float4 PSMain(float2 uv : TEXCOORD0) : SV_Target0
            {
                return SourceDepth.SampleLevel(SourceSampler, uv, 0.0) < 0.75
                    ? float4(1.0, 1.0, 1.0, 1.0)
                    : float4(0.0, 0.0, 0.0, 1.0);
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
                    // Retain the production vertex/fragment interface. The
                    // shim sets ReceivesShadowValue to zero for this probe.
                    return float4(surface.normal * 0.5f + 0.5f, 1.0f - input.ReceivesShadowValue);
                }
            )";
        }
        const bool isDepthOnly = std::string_view(sourceFile) == "DepthOnly.hlsl";
        const bool isVelocity = std::string_view(sourceFile) == "ObjectVelocity.hlsl";
        phase = "production shader compilation";
        const char* vertexSource = isDepthOnly
            ? kDepthVertexShaderSource
            : (isVelocity ? kVelocityVertexShaderSource : kMainVertexShaderSource);
        RHIShaderRef vertexShader = CompileVulkanSurfaceMaterialValidationShader(
            device, RHIShaderStage::Vertex, "VSMain", vertexSource, virtualSourcePath,
            "VulkanNativeSurfaceMaterialSilhouetteVS");
        RHIShaderRef pixelShader = CompileVulkanSurfaceMaterialValidationShader(
            device, RHIShaderStage::Pixel, pixelEntry, productionPixelSource.c_str(),
            productionShaderPath, debugName);
        if (!vertexShader || !pixelShader)
        {
            return result;
        }

        phase = "production descriptor layouts";
        RHIDescriptorSetLayoutDesc frameLayoutDesc;
        frameLayoutDesc.debugName = "VulkanNativeSurfaceAlphaFrameSet";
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
        frameLayoutDesc.AddBinding(
            PipelineCache::DefaultLitLocalShadowAtlasBinding,
            RHIBindingType::SampledTexture,
            RHIShaderStage::Pixel);
        // DefaultLit always declares its fixed froxel Texture3D binding. Keep
        // this native fixture ABI-complete even though the coverage scenario
        // consumes the exact neutral volume.
        frameLayoutDesc.AddBinding(
            PipelineCache::DefaultLitFroxelVolumetricLightingBinding,
            RHIBindingType::SampledTexture,
            RHIShaderStage::Pixel);
        RHIDescriptorSetLayoutRef frameLayout = device.CreateDescriptorSetLayout(frameLayoutDesc);
        RHIDescriptorSetLayoutDesc emptyLayoutDesc;
        emptyLayoutDesc.debugName = "VulkanNativeSurfaceAlphaEmptySet";
        RHIDescriptorSetLayoutRef emptySet1 = device.CreateDescriptorSetLayout(emptyLayoutDesc);
        RHIDescriptorSetLayoutDesc materialLayoutDesc;
        materialLayoutDesc.debugName = "VulkanNativeSurfaceAlphaMaterialSet";
        materialLayoutDesc.AddBinding(0, RHIBindingType::UniformBuffer, RHIShaderStage::AllGraphics);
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
        RHIDescriptorSetLayoutRef materialLayout = device.CreateDescriptorSetLayout(materialLayoutDesc);
        if (!frameLayout || !emptySet1 || !materialLayout)
        {
            ADD_FAILURE() << debugName << " failed to create descriptor layouts";
            return result;
        }
        RHIPipelineLayoutDesc pipelineLayoutDesc;
        pipelineLayoutDesc.setLayouts = {frameLayout.Get(), emptySet1.Get(), materialLayout.Get()};
        pipelineLayoutDesc.debugName = "VulkanNativeSurfaceAlphaPipelineLayout";
        RHIPipelineLayoutRef pipelineLayout = device.CreatePipelineLayout(pipelineLayoutDesc);
        if (!pipelineLayout)
        {
            ADD_FAILURE() << debugName << " failed to create a pipeline layout";
            return result;
        }

        phase = "surface resources";
        struct NativeSurfaceVertex { float32 position[2]; float32 uv0[2]; float32 uv1[2]; };
        const std::array<NativeSurfaceVertex, 3> vertices{{
            {{-1.0f, -1.0f}, {0.05f, 0.05f}, {0.10f, 0.90f}},
            {{-1.0f,  3.0f}, {0.05f, 0.05f}, {0.20f, 1.40f}},
            {{ 3.0f, -1.0f}, {0.05f, 0.05f}, {1.30f, 0.80f}},
        }};
        RHIBufferRef vertexBuffer = CreateVulkanUploadBuffer(
            device, RHIBufferUsage::Vertex, sizeof(NativeSurfaceVertex), vertices.data(),
            sizeof(vertices), "VulkanNativeSurfaceAlphaVertices");
        MaterialGPUConstants material;
        material.baseColorFactor = {1.0f, 1.0f, 1.0f, 1.0f};
        material.textureFlags = static_cast<uint32>(MaterialTextureFlags::HasBaseColor);
        material.alphaMode = static_cast<uint32>(MaterialGPUAlphaMode::Mask);
        material.alphaCutoff = 0.5f;
        material.workflow = static_cast<uint32>(MaterialGPUWorkflow::Unlit);
        material.shadingModel =
            static_cast<uint32>(MaterialGPUShadingModel::Unlit);
        material.blendMode =
            static_cast<uint32>(MaterialGPUBlendMode::Masked);
        material.uvTransforms[0].scaleOffset = {1.37f, 0.71f, 0.18f, -0.22f};
        material.uvTransforms[0].rotationUVSet = {0.6f, 0.8f, useUV1 ? 1.0f : 0.0f, 0.0f};
        if (normalReadback)
        {
            material.textureFlags = static_cast<uint32>(MaterialTextureFlags::HasNormal);
            material.alphaMode = static_cast<uint32>(MaterialGPUAlphaMode::Opaque);
            material.shadingModel = static_cast<uint32>(MaterialGPUShadingModel::StandardLit);
            material.workflow = static_cast<uint32>(MaterialGPUWorkflow::MetallicRoughness);
            material.blendMode = static_cast<uint32>(MaterialGPUBlendMode::Opaque);
            material.normalScale = normalReadback->normalScale;
            material.uvTransforms[static_cast<size_t>(MaterialUploadTextureSlot::Normal)]
                .rotationUVSet.w = static_cast<float>(
                    GetMaterialNormalMapEncoding(normalReadback->format));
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
        std::array<uint8, kMaterialConstantBufferSize> materialBytes{};
        std::memcpy(materialBytes.data(), &material, sizeof(material));
        RHIBufferRef materialBuffer = CreateVulkanUploadBuffer(
            device, RHIBufferUsage::Constant, 0, materialBytes.data(), materialBytes.size(),
            "VulkanNativeSurfaceAlphaMaterialConstants");
        std::array<uint8, 16> alphaTexels{{
            255u, 255u, 255u, 0u, 255u, 255u, 255u, 255u,
            255u, 255u, 255u, 255u, 255u, 255u, 255u, 0u,
        }};
        const bool bc5 = normalReadback && normalReadback->format == RHIFormat::BC5_UNORM;
        if (normalReadback)
        {
            const auto& texel = normalReadback->texel;
            if (bc5)
            {
                // Select endpoint zero for every texel in each BC4 channel.
                alphaTexels.fill(0u);
                alphaTexels[0] = texel[0];
                alphaTexels[8] = texel[1];
            }
            else
            {
                for (size_t i = 0; i < alphaTexels.size(); i += 4u)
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
        std::array<uint8, kRowPitch * 2u> alphaUploadBytes{};
        if (bc5)
        {
            std::memcpy(alphaUploadBytes.data(), alphaTexels.data(), alphaTexels.size());
        }
        else
        {
            std::memcpy(alphaUploadBytes.data(), alphaTexels.data(), 8u);
            std::memcpy(alphaUploadBytes.data() + kRowPitch, alphaTexels.data() + 8u, 8u);
        }
        RHIBufferRef textureUpload = CreateVulkanUploadBuffer(
            device, RHIBufferUsage::CopySrc, 0, alphaUploadBytes.data(), alphaUploadBytes.size(),
            "VulkanNativeSurfaceAlphaTextureUpload");
        RHITextureDesc sourceTextureDesc = RHITextureDesc::Texture2D(
            textureExtent, textureExtent, textureFormat,
            RHITextureUsage::ShaderResource | RHITextureUsage::CopyDst);
        sourceTextureDesc.debugName = "VulkanNativeSurfaceAlphaTexture";
        RHITextureRef sourceTexture = device.CreateTexture(sourceTextureDesc);
        RHITextureViewRef sourceTextureView = CreateVulkanTextureView(
            device, sourceTexture.Get(), RHITextureViewType::ShaderResource,
            textureFormat, RHITextureDimension::Texture2D,
            "VulkanNativeSurfaceAlphaTextureSRV");
        RHITextureDesc directionalShadowArrayDesc = RHITextureDesc::Texture2D(
            1u, 1u, RHIFormat::R32_FLOAT, RHITextureUsage::ShaderResource);
        directionalShadowArrayDesc.arraySize = 4u;
        directionalShadowArrayDesc.debugName = "VulkanNativeSurfaceAlphaDirectionalShadowArray";
        RHITextureRef directionalShadowArray = device.CreateTexture(directionalShadowArrayDesc);
        RHITextureViewRef directionalShadowArrayView = CreateVulkanTextureView(
            device, directionalShadowArray.Get(), RHITextureViewType::ShaderResource,
            RHIFormat::R32_FLOAT, RHITextureDimension::Texture2D,
            "VulkanNativeSurfaceAlphaDirectionalShadowArraySRV");
        RHITextureDesc environmentCubeDesc = RHITextureDesc::Texture2D(
            1u, 1u, RHIFormat::RGBA8_UNORM, RHITextureUsage::ShaderResource);
        environmentCubeDesc.dimension = RHITextureDimension::TextureCube;
        environmentCubeDesc.arraySize = 1u;
        environmentCubeDesc.debugName = "VulkanNativeSurfaceAlphaEnvironmentCube";
        RHITextureRef environmentCube = device.CreateTexture(environmentCubeDesc);
        RHITextureViewRef environmentCubeView = CreateVulkanTextureView(
            device, environmentCube.Get(), RHITextureViewType::ShaderResource,
            RHIFormat::RGBA8_UNORM, RHITextureDimension::TextureCube,
            "VulkanNativeSurfaceAlphaEnvironmentCubeSRV");
        // Match PipelineCache's fallback exactly: zero in-scattering and unit
        // transmittance in a real 1x1x1 RGBA16F Texture3D.
        RHITextureDesc froxelVolumeDesc = RHITextureDesc::Texture2D(
            1u, 1u, RHIFormat::RGBA16_FLOAT,
            RHITextureUsage::ShaderResource | RHITextureUsage::CopyDst);
        froxelVolumeDesc.dimension = RHITextureDimension::Texture3D;
        froxelVolumeDesc.depth = 1u;
        froxelVolumeDesc.arraySize = 1u;
        froxelVolumeDesc.mipLevels = 1u;
        froxelVolumeDesc.debugName = "VulkanNativeSurfaceAlphaFroxelVolume";
        RHITextureRef froxelVolume = device.CreateTexture(froxelVolumeDesc);
        RHITextureViewRef froxelVolumeView = CreateVulkanTextureView(
            device, froxelVolume.Get(), RHITextureViewType::ShaderResource,
            RHIFormat::RGBA16_FLOAT, RHITextureDimension::Texture3D,
            "VulkanNativeSurfaceAlphaFroxelVolumeSRV");
        const std::array<uint16, 4> neutralFroxelTexel = {
            0u, 0u, 0u, 0x3c00u};
        std::array<uint8, kRowPitch> froxelUploadBytes{};
        std::memcpy(froxelUploadBytes.data(), neutralFroxelTexel.data(),
                    sizeof(neutralFroxelTexel));
        RHIBufferRef froxelVolumeUpload = CreateVulkanUploadBuffer(
            device, RHIBufferUsage::CopySrc, 0, froxelUploadBytes.data(),
            froxelUploadBytes.size(),
            "VulkanNativeSurfaceAlphaFroxelVolumeUpload");
        RHISamplerDesc samplerDesc = RHISamplerDesc::PointClamp();
        samplerDesc.debugName = "VulkanNativeSurfaceAlphaPointClamp";
        RHISamplerRef sampler = device.CreateSampler(samplerDesc);
        const std::array<uint8, 512> zeroedFrameConstants{};
        RHIBufferRef frameConstantsBuffer = CreateVulkanUploadBuffer(
            device, RHIBufferUsage::Constant, 0, zeroedFrameConstants.data(),
            zeroedFrameConstants.size(), "VulkanNativeSurfaceAlphaFrameConstants");
        const std::array<uint8, 256> zeroedStructuredElements{};
        RHIBufferRef dummyStructuredBuffer = CreateVulkanUploadBuffer(
            device, RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource, 16u,
            zeroedStructuredElements.data(), zeroedStructuredElements.size(),
            "VulkanNativeSurfaceAlphaDummyStructuredBuffer");
        struct alignas(16) NativeSurfaceExposureState
        {
            float32 exposureValues[4] = {1.0f, 1.0f, 1.0f, 0.0f};
            uint32 targetAndNonce[4] = {};
            uint32 stateMeta[4] = {
                1u,
                0u,
                static_cast<uint32>(RenderExposureMode::ManualEV100),
                1u};
        };
        static_assert(sizeof(NativeSurfaceExposureState) ==
                      RVX_EXPOSURE_STATE_STRIDE);
        const NativeSurfaceExposureState exposureState{};
        RHIBufferRef exposureStateBuffer = CreateVulkanUploadBuffer(
            device, RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource,
            sizeof(NativeSurfaceExposureState), &exposureState,
            sizeof(exposureState), "VulkanNativeSurfaceAlphaExposureState");

        RHIDescriptorSetDesc frameSetDesc;
        frameSetDesc.layout = frameLayout.Get();
        frameSetDesc.debugName = "VulkanNativeSurfaceAlphaFrameDescriptorSet";
        frameSetDesc.BindBuffer(0, frameConstantsBuffer.Get());
        frameSetDesc.BindTexture(1, directionalShadowArrayView.Get());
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
        frameSetDesc.BindSampler(13, sampler.Get());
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
            directionalShadowArrayView.Get());
        frameSetDesc.BindTexture(
            PipelineCache::DefaultLitFroxelVolumetricLightingBinding,
            froxelVolumeView.Get());
        RHIDescriptorSetRef frameSet = device.CreateDescriptorSet(frameSetDesc);
        RHIDescriptorSetDesc materialSetDesc;
        materialSetDesc.layout = materialLayout.Get();
        materialSetDesc.debugName = "VulkanNativeSurfaceAlphaMaterialDescriptorSet";
        materialSetDesc.BindBuffer(0, materialBuffer.Get(), 0,
                                  kMaterialConstantBufferSize);
        for (uint32 binding = 1; binding <= RVX_MATERIAL_GPU_TEXTURE_SLOT_COUNT; ++binding) materialSetDesc.BindTexture(binding, sourceTextureView.Get());
        for (uint32 binding = 1 + RVX_MATERIAL_GPU_TEXTURE_SLOT_COUNT; binding <= RVX_MATERIAL_GPU_TEXTURE_SLOT_COUNT * 2; ++binding) materialSetDesc.BindSampler(binding, sampler.Get());
        materialSetDesc.BindBuffer(1 + RVX_MATERIAL_GPU_TEXTURE_SLOT_COUNT * 2, dummyStructuredBuffer.Get());
        RHIDescriptorSetRef materialSet = device.CreateDescriptorSet(materialSetDesc);

        RHITextureDesc renderTargetDesc = RHITextureDesc::Texture2D(
            NativeSurfaceAlphaMaskReadback::Extent, NativeSurfaceAlphaMaskReadback::Extent,
            RHIFormat::RGBA8_UNORM, RHITextureUsage::RenderTarget | RHITextureUsage::CopySrc);
        renderTargetDesc.debugName = "VulkanNativeSurfaceAlphaRenderTarget";
        RHITextureRef renderTarget = device.CreateTexture(renderTargetDesc);
        RHITextureViewRef renderTargetView = CreateVulkanTextureView(
            device, renderTarget.Get(), RHITextureViewType::RenderTarget,
            RHIFormat::RGBA8_UNORM, RHITextureDimension::Texture2D,
            "VulkanNativeSurfaceAlphaRTV");
        RHITextureRef depthTarget;
        RHITextureViewRef depthTargetView;
        RHITextureViewRef depthTargetSRV;
        if (isDepthOnly)
        {
            RHITextureDesc depthTargetDesc = RHITextureDesc::DepthStencil(
                NativeSurfaceAlphaMaskReadback::Extent, NativeSurfaceAlphaMaskReadback::Extent,
                RHIFormat::D32_FLOAT);
            depthTargetDesc.debugName = "VulkanNativeSurfaceAlphaDepthTarget";
            depthTarget = device.CreateTexture(depthTargetDesc);
            depthTargetView = CreateVulkanTextureView(
                device, depthTarget.Get(), RHITextureViewType::DepthStencil, RHIFormat::D32_FLOAT,
                RHITextureDimension::Texture2D, "VulkanNativeSurfaceAlphaDSV");
            depthTargetSRV = CreateVulkanTextureView(
                device, depthTarget.Get(), RHITextureViewType::ShaderResource, RHIFormat::D32_FLOAT,
                RHITextureDimension::Texture2D, "VulkanNativeSurfaceAlphaDepthSRV");
        }
        RHIBufferDesc readbackDesc;
        readbackDesc.size = static_cast<uint64>(kRowPitch) * NativeSurfaceAlphaMaskReadback::Extent;
        readbackDesc.usage = RHIBufferUsage::CopyDst;
        readbackDesc.memoryType = RHIMemoryType::Readback;
        readbackDesc.debugName = "VulkanNativeSurfaceAlphaReadback";
        RHIBufferRef readbackBuffer = device.CreateBuffer(readbackDesc);
        if (!vertexBuffer || !materialBuffer || !textureUpload || !sourceTexture ||
            !sourceTextureView || !directionalShadowArray || !directionalShadowArrayView ||
            !environmentCube || !environmentCubeView || !froxelVolume ||
            !froxelVolumeView || !froxelVolumeUpload || !sampler ||
            !frameConstantsBuffer || !dummyStructuredBuffer ||
            !exposureStateBuffer || !frameSet || !materialSet ||
            !renderTarget || !renderTargetView || !readbackBuffer ||
            (isDepthOnly && (!depthTarget || !depthTargetView || !depthTargetSRV)))
        {
            ADD_FAILURE() << debugName << " failed to create surface alpha resources";
            return result;
        }

        phase = "production graphics pipeline";
        RHIGraphicsPipelineDesc pipelineDesc;
        pipelineDesc.vertexShader = vertexShader.Get();
        pipelineDesc.pixelShader = pixelShader.Get();
        pipelineDesc.pipelineLayout = pipelineLayout.Get();
        pipelineDesc.inputLayout.AddElement("POSITION", RHIFormat::RG32_FLOAT, 0);
        pipelineDesc.inputLayout.AddElement("TEXCOORD", RHIFormat::RG32_FLOAT, 0);
        pipelineDesc.inputLayout.AddElement("TEXCOORD", RHIFormat::RG32_FLOAT, 0);
        pipelineDesc.inputLayout.elements.back().semanticIndex = 1;
        pipelineDesc.rasterizerState = RHIRasterizerState::NoCull();
        pipelineDesc.depthStencilState = isDepthOnly ? RHIDepthStencilState::Default()
                                                     : RHIDepthStencilState::Disabled();
        pipelineDesc.numRenderTargets = isDepthOnly ? 0u : 1u;
        pipelineDesc.renderTargetFormats[0] = isDepthOnly ? RHIFormat::Unknown
                                                           : RHIFormat::RGBA8_UNORM;
        pipelineDesc.depthStencilFormat = isDepthOnly ? RHIFormat::D32_FLOAT : RHIFormat::Unknown;
        pipelineDesc.primitiveTopology = RHIPrimitiveTopology::TriangleList;
        pipelineDesc.debugName = debugName;
        RHIPipelineRef pipeline = device.CreateGraphicsPipeline(pipelineDesc);
        if (!pipeline)
        {
            ADD_FAILURE() << debugName << " failed to create a production pipeline";
            return result;
        }

        phase = "depth readback pipeline";
        RHIPipelineRef depthReadbackPipeline;
        RHIDescriptorSetRef depthReadbackSet;
        RHIDescriptorSetLayoutRef depthReadbackLayout;
        RHIPipelineLayoutRef depthReadbackPipelineLayout;
        if (isDepthOnly)
        {
            RHIDescriptorSetLayoutDesc readbackLayoutDesc;
            readbackLayoutDesc.debugName = "VulkanNativeSurfaceAlphaDepthReadbackSet";
            readbackLayoutDesc.AddBinding(0, RHIBindingType::SampledTexture, RHIShaderStage::Pixel);
            readbackLayoutDesc.AddBinding(1, RHIBindingType::Sampler, RHIShaderStage::Pixel);
            depthReadbackLayout = device.CreateDescriptorSetLayout(readbackLayoutDesc);
            RHIPipelineLayoutDesc readbackPipelineLayoutDesc;
            readbackPipelineLayoutDesc.setLayouts = {depthReadbackLayout.Get()};
            readbackPipelineLayoutDesc.debugName = "VulkanNativeSurfaceAlphaDepthReadbackLayout";
            depthReadbackPipelineLayout = device.CreatePipelineLayout(readbackPipelineLayoutDesc);
            RHIShaderRef readbackVS = CompileInlineVulkanGraphicsShader(
                device, RHIShaderStage::Vertex, "VSMain", kDepthReadbackVertexShaderSource,
                "vs_6_0", "VulkanNativeSurfaceAlphaDepthReadbackVS");
            RHIShaderRef readbackPS = CompileInlineVulkanGraphicsShader(
                device, RHIShaderStage::Pixel, "PSMain", kDepthReadbackPixelShaderSource,
                "ps_6_0", "VulkanNativeSurfaceAlphaDepthReadbackPS");
            if (!depthReadbackLayout || !depthReadbackPipelineLayout || !readbackVS || !readbackPS)
            {
                ADD_FAILURE() << debugName << " failed to create depth readback resources";
                return result;
            }
            RHIGraphicsPipelineDesc readbackPipelineDesc;
            readbackPipelineDesc.vertexShader = readbackVS.Get();
            readbackPipelineDesc.pixelShader = readbackPS.Get();
            readbackPipelineDesc.pipelineLayout = depthReadbackPipelineLayout.Get();
            readbackPipelineDesc.rasterizerState = RHIRasterizerState::NoCull();
            readbackPipelineDesc.depthStencilState = RHIDepthStencilState::Disabled();
            readbackPipelineDesc.numRenderTargets = 1;
            readbackPipelineDesc.renderTargetFormats[0] = RHIFormat::RGBA8_UNORM;
            readbackPipelineDesc.depthStencilFormat = RHIFormat::Unknown;
            readbackPipelineDesc.primitiveTopology = RHIPrimitiveTopology::TriangleList;
            readbackPipelineDesc.debugName = "VulkanNativeSurfaceAlphaDepthReadbackPipeline";
            depthReadbackPipeline = device.CreateGraphicsPipeline(readbackPipelineDesc);
            RHIDescriptorSetDesc readbackSetDesc;
            readbackSetDesc.layout = depthReadbackLayout.Get();
            readbackSetDesc.debugName = "VulkanNativeSurfaceAlphaDepthReadbackDescriptorSet";
            readbackSetDesc.BindTexture(0, depthTargetSRV.Get());
            readbackSetDesc.BindSampler(1, sampler.Get());
            depthReadbackSet = device.CreateDescriptorSet(readbackSetDesc);
            if (!depthReadbackPipeline || !depthReadbackSet)
            {
                ADD_FAILURE() << debugName << " failed to create a depth readback pipeline";
                return result;
            }
        }

        phase = "native command recording";
        RHICommandContextRef context = device.CreateCommandContext(RHICommandQueueType::Graphics);
        RHIFenceRef fence = device.CreateFence(0);
        if (!context || !fence)
        {
            ADD_FAILURE() << debugName << " failed to create a command context or fence";
            return result;
        }
        context->Begin();
        phase = "alpha texture upload";
        context->TextureBarrier({sourceTexture.Get(), RHIResourceState::Undefined, RHIResourceState::CopyDest});
        RHIBufferTextureCopyDesc uploadCopy;
        uploadCopy.bufferRowPitch = kRowPitch;
        uploadCopy.textureRegion = {0, 0, textureExtent, textureExtent};
        context->CopyBufferToTexture(textureUpload.Get(), sourceTexture.Get(), uploadCopy);
        context->TextureBarrier({sourceTexture.Get(), RHIResourceState::CopyDest, RHIResourceState::ShaderResource});
        context->TextureBarrier({directionalShadowArray.Get(), RHIResourceState::Undefined,
                                 RHIResourceState::ShaderResource});
        context->TextureBarrier({environmentCube.Get(), RHIResourceState::Undefined, RHIResourceState::ShaderResource});
        context->TextureBarrier({froxelVolume.Get(), RHIResourceState::Undefined,
                                 RHIResourceState::CopyDest});
        RHIBufferTextureCopyDesc froxelUploadCopy;
        froxelUploadCopy.bufferRowPitch = kRowPitch;
        froxelUploadCopy.bufferImageHeight = 1u;
        froxelUploadCopy.textureRegion = {0, 0, 1, 1};
        froxelUploadCopy.textureDepthSlice = 0u;
        context->CopyBufferToTexture(
            froxelVolumeUpload.Get(), froxelVolume.Get(), froxelUploadCopy);
        context->TextureBarrier({froxelVolume.Get(), RHIResourceState::CopyDest,
                                 RHIResourceState::ShaderResource});
        phase = "production target transition";
        if (isDepthOnly)
        {
            context->TextureBarrier({depthTarget.Get(), RHIResourceState::Undefined, RHIResourceState::DepthWrite});
        }
        else
        {
            context->TextureBarrier({renderTarget.Get(), RHIResourceState::Undefined, RHIResourceState::RenderTarget});
        }
        phase = "production render pass";
        RHIRenderPassDesc renderPass;
        if (isDepthOnly)
        {
            renderPass.SetDepthStencil(depthTargetView.Get(), RHILoadOp::Clear, RHIStoreOp::Store, 1.0f);
        }
        else
        {
            const RHIClearColor clearColor = isVelocity ? RHIClearColor{1.0f, 0.0f, 0.0f, 1.0f}
                                                        : RHIClearColor{0.0f, 0.0f, 0.0f, 1.0f};
            renderPass.AddColorAttachment(renderTargetView.Get(), RHILoadOp::Clear,
                                          RHIStoreOp::Store, clearColor);
        }
        context->BeginRenderPass(renderPass);
        phase = "production draw";
        context->SetViewport({0.0f, 0.0f, static_cast<float>(NativeSurfaceAlphaMaskReadback::Extent),
                              static_cast<float>(NativeSurfaceAlphaMaskReadback::Extent), 0.0f, 1.0f});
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
            phase = "depth readback transition";
            context->TextureBarrier({depthTarget.Get(), RHIResourceState::DepthWrite, RHIResourceState::ShaderResource});
            context->TextureBarrier({renderTarget.Get(), RHIResourceState::Undefined, RHIResourceState::RenderTarget});
            RHIRenderPassDesc depthReadbackPass;
            depthReadbackPass.AddColorAttachment(renderTargetView.Get(), RHILoadOp::Clear,
                                                  RHIStoreOp::Store, {0.0f, 0.0f, 0.0f, 1.0f});
            phase = "depth sampled readback BeginRenderPass";
            context->BeginRenderPass(depthReadbackPass);
            context->SetViewport({0.0f, 0.0f, static_cast<float>(NativeSurfaceAlphaMaskReadback::Extent),
                                  static_cast<float>(NativeSurfaceAlphaMaskReadback::Extent), 0.0f, 1.0f});
            context->SetScissor({0, 0, NativeSurfaceAlphaMaskReadback::Extent,
                                 NativeSurfaceAlphaMaskReadback::Extent});
            phase = "depth sampled readback SetPipeline";
            context->SetPipeline(depthReadbackPipeline.Get());
            phase = "depth sampled readback SetDescriptorSet";
            context->SetDescriptorSet(0, depthReadbackSet.Get());
            phase = "depth sampled readback Draw";
            context->Draw(3u, 1u, 0u, 0u);
            context->EndRenderPass();
        }
        phase = "color readback copy";
        context->TextureBarrier({renderTarget.Get(), RHIResourceState::RenderTarget, RHIResourceState::CopySource});
        context->BufferBarrier({readbackBuffer.Get(), RHIResourceState::Common, RHIResourceState::CopyDest});
        RHIBufferTextureCopyDesc readbackCopy;
        readbackCopy.bufferRowPitch = kRowPitch;
        readbackCopy.textureRegion = {0, 0, NativeSurfaceAlphaMaskReadback::Extent,
                                      NativeSurfaceAlphaMaskReadback::Extent};
        context->CopyTextureToBuffer(renderTarget.Get(), readbackBuffer.Get(), readbackCopy);
        context->BufferBarrier({readbackBuffer.Get(), RHIResourceState::CopyDest, RHIResourceState::Common});
        context->End();

        phase = "native command submission";
        const uint64 submittedValue = device.SubmitCommandContext(context.Get(), fence.Get());
        if (submittedValue == 0u)
        {
            ADD_FAILURE() << debugName << " failed to submit surface alpha work";
            return result;
        }
        device.WaitForFence(fence.Get(), submittedValue);
        if (fence->GetCompletedValue() < submittedValue)
        {
            ADD_FAILURE() << debugName << " did not complete its surface alpha fence";
            return result;
        }
        phase = "native readback";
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
                result.coverage[y * NativeSurfaceAlphaMaskReadback::Extent + x] =
                    isVelocity ? (bytes[offset] < 32u ? 1u : 0u)
                               : (bytes[offset] > 200u ? 1u : 0u);
            }
        }
        std::memcpy(result.centerPixel.data(),
                    bytes + (NativeSurfaceAlphaMaskReadback::Extent / 2u) * kRowPitch +
                        (NativeSurfaceAlphaMaskReadback::Extent / 2u) * 4u, 4u);
        readbackBuffer->Unmap();
        device.WaitIdle();
        const VulkanValidationMessageCounts messagesAfter = vulkanDevice.GetValidationMessageCounts();
        if (messagesAfter.errors != messagesBefore.errors ||
            messagesAfter.warnings != messagesBefore.warnings)
        {
            ADD_FAILURE() << debugName << " emitted Vulkan validation messages; errors "
                          << messagesBefore.errors << " -> " << messagesAfter.errors
                          << ", warnings " << messagesBefore.warnings << " -> "
                          << messagesAfter.warnings;
            return result;
        }
        result.completed = true;
        return result;
        }
        catch (const std::exception& error)
        {
            ADD_FAILURE() << debugName << " threw during " << phase << ": " << error.what();
            return result;
        }
    }
} // namespace

// =============================================================================
// Vulkan Validation Tests
// =============================================================================

TEST(VulkanValidation, RenderContextSubmitsTrackedGraphicsFrameWithoutSurface)
{
    RenderContextConfig config;
    config.backendType = RHIBackendType::Vulkan;
    config.enableValidation = true;
    config.allowSoftwareAdapter = RVX::Test::NativeAllowsSoftwareAdapter();
    config.frameBuffering = 2;
    config.appName = "VulkanRenderContextValidation";

    RenderContext context;
    if (!context.Initialize(config))
    {
        GTEST_SKIP() << "Vulkan RenderContext is not available";
    }
    auto* vulkanDevice = dynamic_cast<VulkanDevice*>(context.GetDevice());
    ASSERT_NE(vulkanDevice, nullptr);
    const VulkanValidationMessageCounts messagesBefore =
        vulkanDevice->GetValidationMessageCounts();

    constexpr uint32 frameCount = 4;
    for (uint32 frame = 0; frame < frameCount; ++frame)
    {
        const uint32 frameSlot = context.GetFrameIndex();
        ASSERT_TRUE(context.BeginFrame());
        const GPUCompletionPoint submittedPoint = context.EndFrame();

        EXPECT_EQ(submittedPoint.domain, GPUQueueDomain::Graphics);
        EXPECT_GT(submittedPoint.value, 0u);
        ASSERT_NE(context.GetFrameSynchronizer(), nullptr);
        EXPECT_EQ(context.GetFrameSynchronizer()->GetFrameCompletionPoint(frameSlot),
                  submittedPoint);
    }

    ASSERT_NE(context.GetFrameSynchronizer(), nullptr);
    context.WaitIdle();
    EXPECT_TRUE(context.GetFrameSynchronizer()->IsFrameComplete(context.GetFrameIndex()));
    const VulkanValidationMessageCounts messagesAfter =
        vulkanDevice->GetValidationMessageCounts();
    EXPECT_EQ(messagesAfter.errors, messagesBefore.errors);
    EXPECT_EQ(messagesAfter.warnings, messagesBefore.warnings);
    context.Shutdown();
}

TEST(VulkanValidation, RenderContextFramesQueueDagWithRecordingGraphicsGateway)
{
    RenderContextConfig config;
    config.backendType = RHIBackendType::Vulkan;
    config.enableValidation = true;
    config.allowSoftwareAdapter = RVX::Test::NativeAllowsSoftwareAdapter();
    config.frameBuffering = 2;
    config.appName = "VulkanRenderContextQueueGatewayValidation";

    RenderContext context;
    if (!context.Initialize(config))
    {
        GTEST_SKIP() << "Vulkan RenderContext is not available";
    }
    ASSERT_TRUE(
        context.GetDevice()->GetCapabilities().supportsQueueSubmissionPlan);
    auto* vulkanDevice = dynamic_cast<VulkanDevice*>(context.GetDevice());
    ASSERT_NE(vulkanDevice, nullptr);
    const VulkanValidationMessageCounts messagesBefore =
        vulkanDevice->GetValidationMessageCounts();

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
    bufferDesc.debugName = "VulkanQueueGatewayBarrierBuffer";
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

    const VulkanValidationMessageCounts messagesAfter =
        vulkanDevice->GetValidationMessageCounts();
    EXPECT_EQ(messagesAfter.errors, messagesBefore.errors);
    EXPECT_EQ(messagesAfter.warnings, messagesBefore.warnings);
    barrierBuffer.Reset();
    context.Shutdown();
}

TEST(VulkanValidation, RenderContextAbortFrameDoesNotStarveHeadlessFrameFence)
{
    RenderContextConfig config;
    config.backendType = RHIBackendType::Vulkan;
    config.enableValidation = true;
    config.allowSoftwareAdapter = RVX::Test::NativeAllowsSoftwareAdapter();
    config.frameBuffering = 2;
    config.appName = "VulkanRenderContextAbortValidation";

    RenderContext context;
    if (!context.Initialize(config))
    {
        GTEST_SKIP() << "Vulkan RenderContext is not available";
    }
    auto* vulkanDevice = dynamic_cast<VulkanDevice*>(context.GetDevice());
    ASSERT_NE(vulkanDevice, nullptr);
    const VulkanValidationMessageCounts messagesBefore =
        vulkanDevice->GetValidationMessageCounts();

    ASSERT_TRUE(context.BeginFrame());
    EXPECT_TRUE(context.AbortFrame());

    constexpr uint32 completedFrameCount = 4;
    for (uint32 frame = 0; frame < completedFrameCount; ++frame)
    {
        ASSERT_TRUE(context.BeginFrame());
        const GPUCompletionPoint submittedPoint = context.EndFrame();
        EXPECT_EQ(submittedPoint.domain, GPUQueueDomain::Graphics);
        EXPECT_GT(submittedPoint.value, 0u);
    }

    context.WaitIdle();
    const VulkanValidationMessageCounts messagesAfter =
        vulkanDevice->GetValidationMessageCounts();
    EXPECT_EQ(messagesAfter.errors, messagesBefore.errors);
    EXPECT_EQ(messagesAfter.warnings, messagesBefore.warnings);
    context.Shutdown();
}

namespace
{
    struct UnconsumedAcquire
    {
        VkFence fallback = VK_NULL_HANDLE;
        VkFence observed = VK_NULL_HANDLE;
        uint32 failedSubmits = 0;
        bool firstWaitFailed = false;
        bool waited = false;
    };
    thread_local UnconsumedAcquire* s_acquire = nullptr;

    VKAPI_ATTR VkResult VKAPI_CALL AcquireForRejectedSubmit(
        VkDevice device, VkSwapchainKHR chain, uint64 timeout, VkSemaphore semaphore,
        VkFence fence, uint32* index)
    {
        s_acquire->observed = fence;
        // The pre-fix path has no acquire fence. Keep an independent guard so
        // the regression is safe even when the driver has not signalled yet.
        return vkAcquireNextImageKHR(device, chain, timeout, semaphore,
                                     fence ? fence : s_acquire->fallback, index);
    }

    VKAPI_ATTR VkResult VKAPI_CALL RejectFirstGraphics(
        VkQueue, uint32, const VkSubmitInfo2*, VkFence)
    {
        ++s_acquire->failedSubmits;
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }

    VKAPI_ATTR VkResult VKAPI_CALL ObserveAcquireWait(
        VkDevice device, uint32 count, const VkFence* fences, VkBool32 all, uint64 timeout)
    {
        const bool containsAcquire = s_acquire && s_acquire->observed &&
            std::find(fences, fences + count, s_acquire->observed) != fences + count;
        if (containsAcquire && !s_acquire->firstWaitFailed)
        {
            s_acquire->firstWaitFailed = true;
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        const auto result = vkWaitForFences(device, count, fences, all, timeout);
        if (containsAcquire && result == VK_SUCCESS && (all || count == 1))
            s_acquire->waited = true;
        return result;
    }
}

TEST(VulkanValidation, F3RawPresentThenIdleCanAcquireAgainWithoutAFrameSlot)
{
    HiddenVulkanPresentationWindow window;
    if (!window.Initialize(64u, 64u))
        GTEST_SKIP() << "A hidden Vulkan presentation surface is unavailable";
    RHIDeviceDesc desc;
    desc.initialSurface = window.Capture(1u);
    desc.enableDebugLayer = true;
    auto owner = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, desc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(owner, RHIBackendType::Vulkan);
    RHISwapChainDesc swap;
    swap.surface = desc.initialSurface;
    auto chain = owner->CreateSwapChain(swap);
    ASSERT_TRUE(chain);
    auto completion = owner->CreateFence(0);
    ASSERT_TRUE(completion);
    auto* backend = dynamic_cast<VulkanDevice*>(owner.get());
    ASSERT_NE(backend, nullptr);
    struct DiscardMarker
    {
        VkDevice device;
        VkEvent event = VK_NULL_HANDLE;
        ~DiscardMarker()
        {
            if (event)
            {
                (void)vkDeviceWaitIdle(device);
                vkDestroyEvent(device, event, nullptr);
            }
        }
    } discarded{backend->GetDevice()};
    const VkEventCreateInfo eventInfo{VK_STRUCTURE_TYPE_EVENT_CREATE_INFO};
    ASSERT_EQ(vkCreateEvent(discarded.device, &eventInfo, nullptr, &discarded.event), VK_SUCCESS);
    for (uint32 iteration = 0; iteration < 3; ++iteration)
    {
        SCOPED_TRACE(iteration);
        ASSERT_NE(chain->GetCurrentBackBuffer(), nullptr);
        auto command = owner->CreateCommandContext(RHICommandQueueType::Graphics);
        ASSERT_TRUE(command);
        command->Begin();
        auto* native = dynamic_cast<VulkanCommandContext*>(command.Get());
        ASSERT_NE(native, nullptr);
        // Both the prefix of a cut recording and an abandoned recording
        // that never reached its first cut must stay off the native queue.
        if (iteration < 2u)
            vkCmdSetEvent(native->GetCommandBuffer(), discarded.event, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
        if (iteration == 1u)
        {
            ASSERT_TRUE(command->TryFinishSubmissionSegment());
            ASSERT_EQ(native->GetSubmissionSegments().size(), 1u);
        }
        ASSERT_TRUE(chain->RecordAbortPresentationImageRetirement(*command));
        EXPECT_TRUE(native->GetSubmissionSegments().empty());
        EXPECT_FALSE(native->HasAttemptedSubmissionSegmentation());
        command->End();
        const auto submitted = owner->SubmitCommandContext(command.Get(), completion.Get());
        ASSERT_NE(submitted, 0u);
        const auto presented = chain->Present();
        ASSERT_TRUE(presented == RHIPresentResult::Presented ||
                    presented == RHIPresentResult::PresentedSuboptimal);
        owner->WaitIdle();
        EXPECT_EQ(vkGetEventStatus(discarded.device, discarded.event), VK_EVENT_RESET);
        EXPECT_EQ(completion->GetCompletedValue(), submitted);
        EXPECT_EQ(owner->QueryRuntimeStatus(), RHIDeviceRuntimeStatus::Ready);
    }
    chain.Reset();
    const auto diagnostics = owner->GetNativeValidationDiagnostics();
    if (diagnostics.enabled)
    {
        EXPECT_TRUE(diagnostics.readComplete);
        EXPECT_EQ(diagnostics.warningCount, 0u);
        EXPECT_EQ(diagnostics.errorCount, 0u);
    }
}

TEST(VulkanValidation, RepairSurfaceDistinguishesTransientAndUnsupportedExtents)
{
    using Resize = RHISwapChainResizeResult;
    VkSurfaceCapabilitiesKHR caps{};
    caps.currentExtent = {512, 384};
    EXPECT_EQ(VulkanSwapChain::ClassifyExtent(caps, 512, 384), Resize::Applied);
    EXPECT_EQ(VulkanSwapChain::ClassifyExtent(caps, 513, 384), Resize::Retry);
    caps.currentExtent = {UINT32_MAX, UINT32_MAX};
    EXPECT_EQ(VulkanSwapChain::ClassifyExtent(caps, 512, 384), Resize::Retry);
    caps.minImageExtent = {32, 32};
    caps.maxImageExtent = {1024, 768};
    EXPECT_EQ(VulkanSwapChain::ClassifyExtent(caps, 0, 768), Resize::Retry);
    EXPECT_EQ(VulkanSwapChain::ClassifyExtent(caps, 31, 768), Resize::Failed);
    EXPECT_EQ(VulkanSwapChain::ClassifyExtent(caps, 1024, 769), Resize::Failed);
    EXPECT_EQ(VulkanSwapChain::ClassifyExtent(caps, 32, 768), Resize::Applied);
}

TEST(VulkanValidation, RepairSurfaceFixedExtentRejectsMismatchedResize)
{
    HiddenVulkanPresentationWindow window;
    if (!window.Initialize(64u, 64u))
    {
        GTEST_SKIP() << "A hidden Vulkan presentation surface is unavailable";
    }
    RHIDeviceDesc desc;
    desc.initialSurface = window.Capture(1u);
    desc.enableDebugLayer = true;
    auto owner = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, desc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(owner, RHIBackendType::Vulkan);
    auto* backend = dynamic_cast<VulkanDevice*>(owner.get());
    ASSERT_NE(backend, nullptr);

    // Query this platform's native extent contract without taking ownership
    // of a renderable image. Some window systems allow client-chosen extents.
    VkSurfaceKHR probeSurface = VK_NULL_HANDLE;
    ASSERT_EQ(glfwCreateWindowSurface(
                  backend->GetInstance(),
                  reinterpret_cast<GLFWwindow*>(desc.initialSurface.backendWindow),
                  nullptr, &probeSurface), VK_SUCCESS);
    VkSurfaceCapabilitiesKHR caps{};
    const VkResult query = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(
        backend->GetPhysicalDevice(), probeSurface, &caps);
    vkDestroySurfaceKHR(backend->GetInstance(), probeSurface, nullptr);
    ASSERT_EQ(query, VK_SUCCESS);

    RHISwapChainDesc swap;
    swap.surface = desc.initialSurface;
    auto chain = owner->CreateSwapChain(swap);
    ASSERT_TRUE(chain);
    auto* native = dynamic_cast<VulkanSwapChain*>(chain.Get());
    ASSERT_NE(native, nullptr);
    const VkSwapchainKHR previous = native->GetSwapchain();
    const uint32 width = chain->GetWidth();
    const uint32 height = chain->GetHeight();
    const uint32 bufferCount = chain->GetBufferCount();
    ASSERT_GT(bufferCount, 0u);

    EXPECT_EQ(chain->Resize(0u, height), RHISwapChainResizeResult::Retry);
    EXPECT_EQ(native->GetSwapchain(), previous);
    EXPECT_EQ(chain->GetWidth(), width);
    EXPECT_EQ(chain->GetHeight(), height);
    EXPECT_EQ(chain->GetBufferCount(), bufferCount);

    if (caps.currentExtent.width != std::numeric_limits<uint32>::max())
    {
        EXPECT_EQ(chain->Resize(width + 1u, height), RHISwapChainResizeResult::Retry);
        EXPECT_TRUE(chain->NeedsSurfaceRebuild());
        EXPECT_EQ(native->GetSwapchain(), previous);
        EXPECT_EQ(chain->GetWidth(), width);
        EXPECT_EQ(chain->GetHeight(), height);
        EXPECT_EQ(chain->GetBufferCount(), bufferCount);
        EXPECT_FALSE(chain->HasAcquiredPresentationImage());
        EXPECT_EQ(owner->QueryRuntimeStatus(), RHIDeviceRuntimeStatus::Ready);
    }

    EXPECT_EQ(chain->Resize(width, height), RHISwapChainResizeResult::Applied);
    EXPECT_FALSE(chain->NeedsSurfaceRebuild());
    EXPECT_EQ(chain->GetWidth(), width);
    EXPECT_EQ(chain->GetHeight(), height);
    EXPECT_GT(chain->GetBufferCount(), 0u);
    ASSERT_NE(chain->GetCurrentBackBuffer(), nullptr);
    ASSERT_NE(chain->GetCurrentBackBufferView(), nullptr);
    ASSERT_NE(native->GetCurrentRenderFinishedSemaphore(), VK_NULL_HANDLE);

    // An applied extent has an image and a synchronization slot. An in-flight
    // acquisition survives a competing resize until the original frame retires.
    const VkSwapchainKHR acquiredChain = native->GetSwapchain();
    EXPECT_EQ(chain->Resize(width, height), RHISwapChainResizeResult::Retry);
    EXPECT_TRUE(chain->HasAcquiredPresentationImage());
    EXPECT_EQ(native->GetSwapchain(), acquiredChain);
    auto command = owner->CreateCommandContext(RHICommandQueueType::Graphics);
    auto completion = owner->CreateFence(0);
    ASSERT_TRUE(command && completion);
    command->Begin();
    ASSERT_TRUE(chain->RecordAbortPresentationImageRetirement(*command));
    command->End();
    ASSERT_NE(owner->SubmitCommandContext(command.Get(), completion.Get()), 0u);
    EXPECT_TRUE(IsRHIPresentAccepted(chain->Present()));
    owner->WaitIdle();
    command.Reset();
    completion.Reset();
    EXPECT_FALSE(chain->HasAcquiredPresentationImage());
    EXPECT_EQ(chain->Resize(width, height), RHISwapChainResizeResult::Applied);
    chain.Reset();
    const auto diagnostics = owner->GetNativeValidationDiagnostics();
    if (diagnostics.enabled)
    {
        EXPECT_TRUE(diagnostics.readComplete);
        EXPECT_EQ(diagnostics.warningCount, 0u);
        EXPECT_EQ(diagnostics.errorCount, 0u);
    }
}

TEST(VulkanValidation, F3InvalidDeviceCannotOpenANewRenderFrame)
{
    HiddenVulkanPresentationWindow window;
    if (!window.Initialize(64u, 64u))
        GTEST_SKIP() << "A hidden Vulkan presentation surface is unavailable";
    RenderContextConfig config;
    config.backendType = RHIBackendType::Vulkan;
    config.enableValidation = true;
    config.allowSoftwareAdapter = RVX::Test::NativeAllowsSoftwareAdapter();
    const auto surface = window.Capture(1u);
    RenderContext context;
    ASSERT_TRUE(context.Initialize(config, surface));
    ASSERT_TRUE(context.CreateSwapChain(surface));
    auto* device = static_cast<VulkanDevice*>(context.GetDevice());
    device->ReportRuntimeFailure(VK_ERROR_OUT_OF_HOST_MEMORY, RHIDeviceFaultOperation::FencePoll,
                                 "Controlled terminal fault before a new frame");
    ASSERT_EQ(device->QueryRuntimeStatus(), RHIDeviceRuntimeStatus::FatalError);
    EXPECT_FALSE(context.BeginFrame());
    EXPECT_FALSE(context.HasAcquiredPresentationImage());
    context.Shutdown(false);
}

TEST(VulkanValidation, F3AcquireWithoutAcceptedGraphicsRetainsSignalUntilProven)
{
    HiddenVulkanPresentationWindow window;
    if (!window.Initialize(64u, 64u))
        GTEST_SKIP() << "A hidden Vulkan presentation surface is unavailable";

    RHIDeviceDesc desc;
    desc.initialSurface = window.Capture(1u);
    desc.enableDebugLayer = true;
    desc.allowSoftwareAdapter = RVX::Test::NativeAllowsSoftwareAdapter();
    VulkanQueueDispatch dispatch;
    dispatch.acquireNextImage = AcquireForRejectedSubmit;
    dispatch.queueSubmit2 = RejectFirstGraphics;
    dispatch.waitForFences = ObserveAcquireWait;
    VulkanDevice device(desc, dispatch);
    ASSERT_NE(device.GetDevice(), VK_NULL_HANDLE);
    RHISwapChainDesc swap;
    swap.surface = desc.initialSurface;
    auto chain = device.CreateSwapChain(swap);
    ASSERT_TRUE(chain);
    auto ctx = device.CreateCommandContext(RHICommandQueueType::Graphics);
    auto completion = device.CreateFence(0);
    ASSERT_TRUE(ctx && completion);
    ctx->Begin();
    ctx->End();
    RHIQueueSubmissionPlan plan;
    RHIQueueSubmissionBatch batch;
    batch.queueType = RHICommandQueueType::Graphics;
    batch.contexts.push_back(ctx.Get());
    plan.batches.push_back(std::move(batch));
    plan.terminalGraphicsBatchIndex = 0;
    ASSERT_TRUE(ValidateRHIQueueSubmissionPlan(plan));

    UnconsumedAcquire probe;
    VkFenceCreateInfo info{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    ASSERT_EQ(vkCreateFence(device.GetDevice(), &info, nullptr, &probe.fallback), VK_SUCCESS);
    s_acquire = &probe;
    device.BeginFrame();
    const bool acquired = chain->GetCurrentBackBuffer() != nullptr;
    const auto value = acquired ? device.SubmitQueuePlan(plan, completion.Get()) : 0;
    s_acquire = nullptr;
    const VkFence guard = probe.observed ? probe.observed : probe.fallback;
    // A successful intercepted wait is already proof. Recycling may have
    // reset the slot fence, so only guard paths that missed that wait.
    if (acquired && !probe.waited &&
        vkWaitForFences(device.GetDevice(), 1, &guard, VK_TRUE, 5'000'000'000ull) != VK_SUCCESS)
        std::abort();
    vkDestroyFence(device.GetDevice(), probe.fallback, nullptr);
    ASSERT_TRUE(acquired);
    EXPECT_EQ(probe.failedSubmits, 1u);
    EXPECT_EQ(value, 0u);
    EXPECT_NE(probe.observed, VK_NULL_HANDLE);
    EXPECT_TRUE(probe.firstWaitFailed);
    EXPECT_TRUE(probe.waited);
    EXPECT_EQ(device.GetLastDeviceFault().operation, RHIDeviceFaultOperation::CommandSubmission);
    EXPECT_EQ(device.QueryRuntimeStatus(), RHIDeviceRuntimeStatus::FatalError);
    device.EndFrame();
    ctx.Reset();
    completion.Reset();
    chain.Reset();
    const auto diagnostics = device.GetNativeValidationDiagnostics();
    if (diagnostics.enabled)
    {
        EXPECT_TRUE(diagnostics.readComplete);
        EXPECT_EQ(diagnostics.warningCount, 0u);
        EXPECT_EQ(diagnostics.errorCount, 0u);
    }
}

TEST(VulkanValidation,
     RenderContextAbortFrameRetiresAcquiredPresentationImageBeforeNextFrame)
{
    HiddenVulkanPresentationWindow window;
    if (!window.Initialize(64u, 64u))
    {
        GTEST_SKIP() << "A hidden GLFW Vulkan presentation surface is unavailable";
    }

    const HAL::NativeSurfaceDesc surface = window.Capture(1u);
    ASSERT_TRUE(IsNativeSurfaceValidFor(surface, RHIBackendType::Vulkan));

    RenderContextConfig config;
    config.backendType = RHIBackendType::Vulkan;
    config.enableValidation = true;
    config.allowSoftwareAdapter = RVX::Test::NativeAllowsSoftwareAdapter();
    config.frameBuffering = 2;
    config.appName = "VulkanRenderContextAcquireAbortValidation";

    RenderContext context;
    if (!context.Initialize(config, surface))
    {
        GTEST_SKIP() << "Vulkan RenderContext is not available for presentation";
    }
    ASSERT_TRUE(context.CreateSwapChain(surface));

    auto* vulkanDevice = dynamic_cast<VulkanDevice*>(context.GetDevice());
    ASSERT_NE(vulkanDevice, nullptr);
    const VulkanValidationMessageCounts messagesBefore =
        vulkanDevice->GetValidationMessageCounts();

    ASSERT_TRUE(context.BeginFrame());
    ASSERT_NE(context.GetCurrentBackBuffer(), nullptr);
    ASSERT_TRUE(context.HasAcquiredPresentationImage());

    // AbortFrame must submit the discard-to-present transition, present the
    // acquired image, and consume the acquire semaphore before reusing the
    // frame slot.
    ASSERT_TRUE(context.AbortFrame());
    EXPECT_FALSE(context.HasAcquiredPresentationImage());

    ASSERT_TRUE(context.BeginFrame());
    EXPECT_FALSE(context.HasAcquiredPresentationImage());
    EXPECT_TRUE(context.AbortFrame());
    context.WaitIdle();

    const VulkanValidationMessageCounts messagesAfter =
        vulkanDevice->GetValidationMessageCounts();
    EXPECT_EQ(messagesAfter.errors, messagesBefore.errors);
    EXPECT_EQ(messagesAfter.warnings, messagesBefore.warnings);
    context.Shutdown();
}

TEST(VulkanValidation, PresentResultSeparatesSuboptimalFromOutOfDate)
{
    EXPECT_EQ(VulkanSwapChain::ClassifyPresentResult(VK_SUCCESS),
              RHIPresentResult::Presented);

    const RHIPresentResult suboptimal =
        VulkanSwapChain::ClassifyPresentResult(VK_SUBOPTIMAL_KHR);
    EXPECT_EQ(suboptimal, RHIPresentResult::PresentedSuboptimal);
    EXPECT_TRUE(IsRHIPresentAccepted(suboptimal));

    const RHIPresentResult outOfDate =
        VulkanSwapChain::ClassifyPresentResult(VK_ERROR_OUT_OF_DATE_KHR);
    EXPECT_EQ(outOfDate, RHIPresentResult::OutOfDate);
    EXPECT_FALSE(IsRHIPresentAccepted(outOfDate));

    EXPECT_EQ(VulkanSwapChain::ClassifyPresentResult(VK_ERROR_DEVICE_LOST),
              RHIPresentResult::Failed);
    EXPECT_EQ(VulkanSwapChain::ClassifyPresentResult(VK_ERROR_SURFACE_LOST_KHR),
              RHIPresentResult::Failed);
}

TEST(VulkanValidation, NativeRoughSSRSpatialResolvePreservesEdgesAndMisses)
{
    RHIDeviceDesc desc;
    desc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, desc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);
    const auto root = FindRenderShaderDirectory();
    ASSERT_FALSE(root.empty());
    const auto before = device->GetNativeValidationDiagnostics();
    RVX::Test::ValidateSSRSpatialResolveNative(*device, root);
    const auto after = device->GetNativeValidationDiagnostics();
    RecordProperty("validationLayer", after.enabled ? 1 : 0);
    if (before.enabled)
    {
        EXPECT_TRUE(after.enabled && after.readComplete);
        EXPECT_EQ(after.warningCount, before.warningCount);
        EXPECT_EQ(after.errorCount, before.errorCount);
    }
}

TEST(VulkanValidation, DeviceCreation)
{
    RHIDeviceDesc desc;
    desc.enableDebugLayer = true;

    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, desc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);
    EXPECT_EQ(device->GetBackendType(), RHIBackendType::Vulkan);
}

TEST(VulkanValidation, DriverIdentityMatchesPhysicalDeviceDriverEvidence)
{
    RHIDeviceDesc desc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, desc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);

    auto* vulkanDevice = dynamic_cast<VulkanDevice*>(device.get());
    ASSERT_NE(vulkanDevice, nullptr);

    VkPhysicalDeviceDriverProperties driverProperties = {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
    VkPhysicalDeviceProperties2 properties2 = {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
    properties2.pNext = &driverProperties;
    vkGetPhysicalDeviceProperties2(vulkanDevice->GetPhysicalDevice(),
                                   &properties2);
    const VkPhysicalDeviceProperties& properties = properties2.properties;
    ASSERT_GE(properties.apiVersion, VK_API_VERSION_1_3);

    std::string expectedVersion;
    const auto appendEvidence = [&expectedVersion](const char* label,
                                                    const std::string& value)
    {
        if (value.empty())
        {
            return;
        }

        if (!expectedVersion.empty())
        {
            expectedVersion += "; ";
        }
        expectedVersion += label;
        expectedVersion += "=";
        expectedVersion += value;
    };
    appendEvidence("driverName", driverProperties.driverName);
    appendEvidence("driverInfo", driverProperties.driverInfo);
    if (properties.driverVersion != 0)
    {
        std::array<char, 11> rawDriverVersion = {};
        std::snprintf(rawDriverVersion.data(),
                      rawDriverVersion.size(),
                      "0x%08x",
                      static_cast<unsigned int>(properties.driverVersion));
        appendEvidence("rawDriverVersion",
                       rawDriverVersion.data());
    }

    ASSERT_FALSE(expectedVersion.empty());
    const std::string& reportedVersion =
        device->GetCapabilities().driverVersion;
    EXPECT_FALSE(reportedVersion.empty());
    EXPECT_EQ(reportedVersion, expectedVersion);
}

TEST(VulkanValidation,
     RayTracingCapabilitiesPublishCompleteOrDisabledLogicalDeviceState)
{
    RHIDeviceDesc desc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, desc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);

    auto* vulkanDevice = dynamic_cast<VulkanDevice*>(device.get());
    ASSERT_NE(vulkanDevice, nullptr);

    const RHICapabilities& caps = device->GetCapabilities();
    EXPECT_FALSE(caps.supportsMeshShaders);
    EXPECT_FALSE(caps.supportsRayQuery);
    EXPECT_EQ(caps.supportsAccelerationStructureCompaction,
              caps.supportsRaytracing);

    // Ray tracing is an all-or-nothing logical-device capability. A raster-only
    // adapter must remain usable, while an enabled RT path cannot publish a
    // partial API surface with missing pipeline/update support or entry points.
    EXPECT_EQ(caps.supportsRaytracing, caps.supportsRaytracingPipeline);
    EXPECT_EQ(caps.supportsRaytracing,
              caps.supportsAccelerationStructureUpdate);
    EXPECT_EQ(caps.supportsRaytracing, vulkanDevice->IsRayTracingEnabled());

    if (caps.supportsRaytracing)
    {
        EXPECT_TRUE(vulkanDevice->IsBufferDeviceAddressEnabled());
        EXPECT_TRUE(vulkanDevice->GetRayTracingFunctions().IsComplete());
        EXPECT_TRUE(caps.supportsAccelerationStructureCompaction);
        EXPECT_GT(vulkanDevice->GetAccelerationStructureProperties()
                      .minAccelerationStructureScratchOffsetAlignment,
                  0u);
        EXPECT_GT(caps.maxRayRecursionDepth, 0u);
        EXPECT_GT(caps.shaderGroupHandleSize, 0u);
        EXPECT_GT(caps.shaderGroupHandleAlignment, 0u);
        EXPECT_GT(caps.shaderTableBaseAlignment, 0u);

        RHIBufferDesc unsupportedVertexBufferDesc;
        unsupportedVertexBufferDesc.size = 12u;
        unsupportedVertexBufferDesc.usage =
            RHIBufferUsage::AccelerationStructureInput |
            RHIBufferUsage::DeviceAddress;
        unsupportedVertexBufferDesc.memoryType = RHIMemoryType::Upload;
        unsupportedVertexBufferDesc.stride = 4u;
        unsupportedVertexBufferDesc.debugName =
            "VulkanUnsupportedRayTracingVertexFormat";
        RHIBufferRef unsupportedVertexBuffer =
            device->CreateBuffer(unsupportedVertexBufferDesc);
        ASSERT_NE(unsupportedVertexBuffer.Get(), nullptr);

        RHIRayTracingGeometryDesc unsupportedGeometry;
        unsupportedGeometry.type = RHIRayTracingGeometryType::Triangles;
        unsupportedGeometry.triangles.vertexBuffer =
            unsupportedVertexBuffer.Get();
        unsupportedGeometry.triangles.vertexCount = 3u;
        unsupportedGeometry.triangles.vertexStride = 4u;
        unsupportedGeometry.triangles.vertexFormat = RHIFormat::RGBA8_UNORM;
        RHIBottomLevelASDesc unsupportedBlasDesc;
        unsupportedBlasDesc.geometries.push_back(unsupportedGeometry);
        EXPECT_FALSE(
            device->GetBottomLevelASBuildSizes(unsupportedBlasDesc).IsValid())
            << "Vulkan must reject formats outside the declared RGB32_FLOAT "
               "BLAS position contract before reaching a native build";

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
        queryDesc.debugName = "VulkanCompactedSizeQuery";
        auto compactedSizeQuery =
            device->CreateAccelerationStructureCompactedSizeQuery(queryDesc);
        ASSERT_NE(compactedSizeQuery.Get(), nullptr);
        EXPECT_EQ(compactedSizeQuery->GetCount(), queryDesc.count);
        EXPECT_EQ(compactedSizeQuery->GetQueueType(), queryDesc.queueType);
    }
    else
    {
        EXPECT_FALSE(vulkanDevice->GetRayTracingFunctions().IsComplete());
        EXPECT_EQ(caps.maxRayRecursionDepth, 0u);
        EXPECT_EQ(caps.shaderGroupHandleSize, 0u);
        EXPECT_EQ(caps.shaderGroupHandleAlignment, 0u);
        EXPECT_EQ(caps.shaderTableBaseAlignment, 0u);
    }
}

TEST(VulkanValidation,
     RayTracingAccelerationStructureDeviceLimitsRejectExcessiveInputs)
{
    VkPhysicalDeviceAccelerationStructurePropertiesKHR properties = {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR};
    properties.maxGeometryCount = 2;
    properties.maxPrimitiveCount = 4;
    properties.maxInstanceCount = 2;

    const auto MakeTriangleGeometry = [](uint32 vertexCount)
    {
        RHIRayTracingGeometryDesc geometry;
        geometry.type = RHIRayTracingGeometryType::Triangles;
        geometry.triangles.vertexCount = vertexCount;
        return geometry;
    };

    RHIBottomLevelASDesc validBlas;
    validBlas.geometries.push_back(MakeTriangleGeometry(6));
    validBlas.geometries.push_back(MakeTriangleGeometry(6));
    EXPECT_TRUE(ValidateVulkanBottomLevelASDeviceLimits(
        properties, validBlas, "test BLAS limit"));

    RHIBottomLevelASDesc tooManyGeometries = validBlas;
    tooManyGeometries.geometries.push_back(MakeTriangleGeometry(3));
    EXPECT_FALSE(ValidateVulkanBottomLevelASDeviceLimits(
        properties, tooManyGeometries, "test BLAS limit"));

    RHIBottomLevelASDesc tooManyPrimitives = validBlas;
    tooManyPrimitives.geometries[1] = MakeTriangleGeometry(9);
    EXPECT_FALSE(ValidateVulkanBottomLevelASDeviceLimits(
        properties, tooManyPrimitives, "test BLAS limit"));

    RHIBottomLevelASDesc tooManyAABBs;
    RHIRayTracingGeometryDesc aabbs;
    aabbs.type = RHIRayTracingGeometryType::AABBs;
    aabbs.aabbs.count = 5;
    tooManyAABBs.geometries.push_back(aabbs);
    EXPECT_FALSE(ValidateVulkanBottomLevelASDeviceLimits(
        properties, tooManyAABBs, "test BLAS limit"));

    RHITopLevelASDesc validTlas;
    validTlas.instances.resize(2);
    EXPECT_TRUE(ValidateVulkanTopLevelASDeviceLimits(
        properties, validTlas, "test TLAS limit"));

    RHITopLevelASDesc tooManyInstances = validTlas;
    tooManyInstances.instances.resize(3);
    EXPECT_FALSE(ValidateVulkanTopLevelASDeviceLimits(
        properties, tooManyInstances, "test TLAS limit"));
}

TEST(VulkanValidation,
     RayTracingUpdateSignatureRejectsEveryVulkanInvariantDifference)
{
    using Compatibility =
        VulkanAccelerationStructureUpdateCompatibility;

    VulkanAccelerationStructureBuildSignature triangleSource;
    triangleSource.type = RHIAccelerationStructureType::BottomLevel;
    triangleSource.buildFlags =
        RHIAccelerationStructureBuildFlags::AllowUpdate |
        RHIAccelerationStructureBuildFlags::PreferFastTrace;
    VulkanAccelerationStructureGeometryBuildSignature triangle;
    triangle.type =
        VulkanAccelerationStructureSignatureGeometryType::Triangles;
    triangle.flags = RHIRayTracingGeometryFlags::Opaque;
    triangle.primitiveCount = 1;
    triangle.vertexFormat = RHIFormat::RGB32_FLOAT;
    triangle.maxVertex = 2;
    triangle.indexFormat = RHIFormat::Unknown;
    triangle.hasTransform = false;
    triangleSource.geometries.push_back(triangle);

    EXPECT_EQ(GetVulkanAccelerationStructureUpdateCompatibility(
                  triangleSource, triangleSource),
              Compatibility::Compatible);

    const auto ExpectTriangleMismatch =
        [&triangleSource](auto&& mutate,
                          Compatibility expected,
                          const char* field)
    {
        SCOPED_TRACE(field);
        VulkanAccelerationStructureBuildSignature update = triangleSource;
        mutate(update);
        EXPECT_EQ(GetVulkanAccelerationStructureUpdateCompatibility(
                      triangleSource, update),
                  expected);
    };

    ExpectTriangleMismatch(
        [](auto& update)
        {
            update.type = RHIAccelerationStructureType::TopLevel;
        },
        Compatibility::AccelerationStructureTypeMismatch,
        "acceleration-structure type");
    ExpectTriangleMismatch(
        [](auto& update)
        {
            update.buildFlags =
                RHIAccelerationStructureBuildFlags::AllowUpdate |
                RHIAccelerationStructureBuildFlags::PreferFastBuild;
        },
        Compatibility::BuildFlagsMismatch,
        "build flags");
    ExpectTriangleMismatch(
        [](auto& update) { update.geometries.clear(); },
        Compatibility::GeometryCountMismatch,
        "geometry count");
    ExpectTriangleMismatch(
        [](auto& update)
        {
            update.geometries[0].type =
                VulkanAccelerationStructureSignatureGeometryType::AABBs;
        },
        Compatibility::GeometryTypeMismatch,
        "geometry type");
    ExpectTriangleMismatch(
        [](auto& update)
        {
            update.geometries[0].flags = RHIRayTracingGeometryFlags::None;
        },
        Compatibility::GeometryFlagsMismatch,
        "geometry flags");
    ExpectTriangleMismatch(
        [](auto& update) { update.geometries[0].primitiveCount = 2; },
        Compatibility::PrimitiveCountMismatch,
        "primitive count");
    ExpectTriangleMismatch(
        [](auto& update)
        {
            update.geometries[0].vertexFormat = RHIFormat::RG32_FLOAT;
        },
        Compatibility::TriangleVertexFormatMismatch,
        "triangle vertex format");
    ExpectTriangleMismatch(
        [](auto& update) { update.geometries[0].maxVertex = 5; },
        Compatibility::TriangleMaxVertexMismatch,
        "triangle max vertex");
    ExpectTriangleMismatch(
        [](auto& update)
        {
            update.geometries[0].indexFormat = RHIFormat::R16_UINT;
        },
        Compatibility::TriangleIndexFormatMismatch,
        "triangle index type");
    ExpectTriangleMismatch(
        [](auto& update) { update.geometries[0].hasTransform = true; },
        Compatibility::TriangleTransformPresenceMismatch,
        "triangle transform presence");

    VulkanAccelerationStructureBuildSignature aabbSource = triangleSource;
    aabbSource.geometries[0] = {};
    aabbSource.geometries[0].type =
        VulkanAccelerationStructureSignatureGeometryType::AABBs;
    aabbSource.geometries[0].flags = RHIRayTracingGeometryFlags::Opaque;
    aabbSource.geometries[0].primitiveCount = 1;
    aabbSource.geometries[0].aabbStride = 24;
    VulkanAccelerationStructureBuildSignature aabbUpdate = aabbSource;
    aabbUpdate.geometries[0].aabbStride = 32;
    EXPECT_EQ(GetVulkanAccelerationStructureUpdateCompatibility(
                  aabbSource, aabbUpdate),
              Compatibility::AABBStrideMismatch);

    VulkanAccelerationStructureBuildSignature instanceSource;
    instanceSource.type = RHIAccelerationStructureType::TopLevel;
    instanceSource.buildFlags = triangleSource.buildFlags;
    VulkanAccelerationStructureGeometryBuildSignature instances;
    instances.type =
        VulkanAccelerationStructureSignatureGeometryType::Instances;
    instances.primitiveCount = 1;
    instances.instancesArrayOfPointers = false;
    instanceSource.geometries.push_back(instances);
    VulkanAccelerationStructureBuildSignature instanceUpdate = instanceSource;
    instanceUpdate.geometries[0].instancesArrayOfPointers = true;
    EXPECT_EQ(GetVulkanAccelerationStructureUpdateCompatibility(
                  instanceSource, instanceUpdate),
              Compatibility::InstancesArrayOfPointersMismatch);
}

TEST(VulkanValidation, OptionalShaderBarrierStagesRequireEnabledCapabilities)
{
    const RHIExecutionScope optionalScopes =
        RHIExecutionScope::MeshShader |
        RHIExecutionScope::AmplificationShader |
        RHIExecutionScope::RayTracingShader;

    const VulkanPipelineStageSupport disabledStages{};
    EXPECT_EQ(ToVkPipelineStageFlags2(optionalScopes, disabledStages),
              VK_PIPELINE_STAGE_2_NONE);

    const VkPipelineStageFlags2 coreGraphicsStages =
        ToVkPipelineStageFlags2(
            GetRHIExecutionScope(RHIShaderStage::AllGraphics),
            disabledStages);
    EXPECT_NE(coreGraphicsStages & VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT, 0u);
    EXPECT_NE(coreGraphicsStages & VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0u);
    EXPECT_EQ(coreGraphicsStages & VK_PIPELINE_STAGE_2_GEOMETRY_SHADER_BIT, 0u);
    EXPECT_EQ(coreGraphicsStages & VK_PIPELINE_STAGE_2_TESSELLATION_CONTROL_SHADER_BIT,
              0u);
    EXPECT_EQ(coreGraphicsStages & VK_PIPELINE_STAGE_2_TESSELLATION_EVALUATION_SHADER_BIT,
              0u);
    EXPECT_EQ(coreGraphicsStages & VK_PIPELINE_STAGE_2_MESH_SHADER_BIT_EXT, 0u);
    EXPECT_EQ(coreGraphicsStages & VK_PIPELINE_STAGE_2_TASK_SHADER_BIT_EXT, 0u);

    VulkanPipelineStageSupport geometryStages{};
    geometryStages.geometryShaderEnabled = true;
    const VkPipelineStageFlags2 geometryStageMask = ToVkPipelineStageFlags2(
        RHIExecutionScope::GeometryShader |
            RHIExecutionScope::HullShader |
            RHIExecutionScope::DomainShader,
        geometryStages);
    EXPECT_NE(geometryStageMask & VK_PIPELINE_STAGE_2_GEOMETRY_SHADER_BIT, 0u);
    EXPECT_EQ(geometryStageMask & VK_PIPELINE_STAGE_2_TESSELLATION_CONTROL_SHADER_BIT,
              0u);
    EXPECT_EQ(geometryStageMask & VK_PIPELINE_STAGE_2_TESSELLATION_EVALUATION_SHADER_BIT,
              0u);

    VulkanPipelineStageSupport tessellationStages{};
    tessellationStages.tessellationShaderEnabled = true;
    const VkPipelineStageFlags2 tessellationStageMask = ToVkPipelineStageFlags2(
        RHIExecutionScope::GeometryShader |
            RHIExecutionScope::HullShader |
            RHIExecutionScope::DomainShader,
        tessellationStages);
    EXPECT_EQ(tessellationStageMask & VK_PIPELINE_STAGE_2_GEOMETRY_SHADER_BIT, 0u);
    EXPECT_NE(tessellationStageMask & VK_PIPELINE_STAGE_2_TESSELLATION_CONTROL_SHADER_BIT,
              0u);
    EXPECT_NE(tessellationStageMask & VK_PIPELINE_STAGE_2_TESSELLATION_EVALUATION_SHADER_BIT,
              0u);

    EXPECT_EQ(ToVkPipelineStageFlags2(RHIExecutionScope::AllCommands,
                                       disabledStages),
              VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT);

    VulkanPipelineStageSupport meshSupport{};
    meshSupport.meshShadersEnabled = true;
    const VkPipelineStageFlags2 meshStages =
        ToVkPipelineStageFlags2(optionalScopes, meshSupport);
    EXPECT_NE(meshStages & VK_PIPELINE_STAGE_2_MESH_SHADER_BIT_EXT, 0u);
    EXPECT_NE(meshStages & VK_PIPELINE_STAGE_2_TASK_SHADER_BIT_EXT, 0u);
    EXPECT_EQ(meshStages & VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR, 0u);

    VulkanPipelineStageSupport rayTracingSupport{};
    rayTracingSupport.rayTracingEnabled = true;
    const VkPipelineStageFlags2 rayTracingStages =
        ToVkPipelineStageFlags2(optionalScopes, rayTracingSupport);
    EXPECT_EQ(rayTracingStages & VK_PIPELINE_STAGE_2_MESH_SHADER_BIT_EXT, 0u);
    EXPECT_EQ(rayTracingStages & VK_PIPELINE_STAGE_2_TASK_SHADER_BIT_EXT, 0u);
    EXPECT_NE(
        rayTracingStages & VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR,
        0u);
}

TEST(VulkanValidation, IndexedIndirectCountDispatchSelectionFailsClosed)
{
    VulkanIndexedIndirectCountDispatchInput coreInput;
    coreInput.apiVersion = VK_API_VERSION_1_2;
    coreInput.drawIndirectCountFeatureEnabled = true;
    coreInput.coreEntryPointLoaded = true;
    EXPECT_EQ(SelectVulkanIndexedIndirectCountDispatch(coreInput),
              VulkanIndexedIndirectCountDispatch::Core12);

    VulkanIndexedIndirectCountDispatchInput khrInput;
    khrInput.apiVersion = VK_API_VERSION_1_1;
    khrInput.khrExtensionEnabled = true;
    khrInput.khrEntryPointLoaded = true;
    EXPECT_EQ(SelectVulkanIndexedIndirectCountDispatch(khrInput),
              VulkanIndexedIndirectCountDispatch::KHR);

    // Vulkan 1.2+ never falls back to KHR when the core feature is disabled.
    VulkanIndexedIndirectCountDispatchInput disabledCore = khrInput;
    disabledCore.apiVersion = VK_API_VERSION_1_2;
    EXPECT_EQ(SelectVulkanIndexedIndirectCountDispatch(disabledCore),
              VulkanIndexedIndirectCountDispatch::None);

    VulkanIndexedIndirectCountDispatchInput missingEntry = coreInput;
    missingEntry.coreEntryPointLoaded = false;
    EXPECT_EQ(SelectVulkanIndexedIndirectCountDispatch(missingEntry),
              VulkanIndexedIndirectCountDispatch::None);
}

TEST(VulkanValidation, RequiredDeviceConfigurationSelectionFailsClosed)
{
    VulkanRequiredDeviceFeatureSupport supported;
    supported.apiVersion = VK_API_VERSION_1_3;
    supported.independentBlend = true;
    supported.timelineSemaphore = true;
    supported.dynamicRendering = true;
    supported.synchronization2 = true;
    EXPECT_TRUE(IsVulkanRequiredDeviceConfigurationSupported(supported));

    VulkanRequiredDeviceFeatureSupport missingApi = supported;
    missingApi.apiVersion = VK_API_VERSION_1_2;
    EXPECT_FALSE(IsVulkanRequiredDeviceConfigurationSupported(missingApi));

    VulkanRequiredDeviceFeatureSupport missingIndependentBlend = supported;
    missingIndependentBlend.independentBlend = false;
    EXPECT_FALSE(
        IsVulkanRequiredDeviceConfigurationSupported(missingIndependentBlend));

    VulkanRequiredDeviceFeatureSupport missingTimeline = supported;
    missingTimeline.timelineSemaphore = false;
    EXPECT_FALSE(IsVulkanRequiredDeviceConfigurationSupported(missingTimeline));

    VulkanRequiredDeviceFeatureSupport missingDynamicRendering = supported;
    missingDynamicRendering.dynamicRendering = false;
    EXPECT_FALSE(
        IsVulkanRequiredDeviceConfigurationSupported(missingDynamicRendering));

    VulkanRequiredDeviceFeatureSupport missingSynchronization2 = supported;
    missingSynchronization2.synchronization2 = false;
    EXPECT_FALSE(
        IsVulkanRequiredDeviceConfigurationSupported(missingSynchronization2));
}

TEST(VulkanValidation,
     ProductionRayTracingFeatureSelectionRequiresDescriptorIndexingContract)
{
    VulkanRayTracingFeatureSupport supported;
    supported.extensionsAvailable = true;
    supported.bufferDeviceAddress = true;
    supported.descriptorIndexing = true;
    supported.descriptorBindingPartiallyBound = true;
    supported.runtimeDescriptorArray = true;
    supported.shaderSampledImageArrayNonUniformIndexing = true;
    supported.shaderStorageBufferArrayNonUniformIndexing = true;
    supported.accelerationStructure = true;
    supported.rayTracingPipeline = true;
    EXPECT_TRUE(IsVulkanRayTracingFeatureSetSupported(supported));

    const auto expectRejectedWhenMissing =
        [&supported](bool VulkanRayTracingFeatureSupport::* feature,
                     const char* featureName)
    {
        SCOPED_TRACE(featureName);
        VulkanRayTracingFeatureSupport missing = supported;
        missing.*feature = false;
        EXPECT_FALSE(IsVulkanRayTracingFeatureSetSupported(missing));
    };

    expectRejectedWhenMissing(
        &VulkanRayTracingFeatureSupport::extensionsAvailable,
        "extensionsAvailable");
    expectRejectedWhenMissing(
        &VulkanRayTracingFeatureSupport::bufferDeviceAddress,
        "bufferDeviceAddress");
    expectRejectedWhenMissing(
        &VulkanRayTracingFeatureSupport::descriptorIndexing,
        "descriptorIndexing");
    expectRejectedWhenMissing(
        &VulkanRayTracingFeatureSupport::descriptorBindingPartiallyBound,
        "descriptorBindingPartiallyBound");
    expectRejectedWhenMissing(
        &VulkanRayTracingFeatureSupport::runtimeDescriptorArray,
        "runtimeDescriptorArray");
    expectRejectedWhenMissing(
        &VulkanRayTracingFeatureSupport::
            shaderSampledImageArrayNonUniformIndexing,
        "shaderSampledImageArrayNonUniformIndexing");
    expectRejectedWhenMissing(
        &VulkanRayTracingFeatureSupport::
            shaderStorageBufferArrayNonUniformIndexing,
        "shaderStorageBufferArrayNonUniformIndexing");
    expectRejectedWhenMissing(
        &VulkanRayTracingFeatureSupport::accelerationStructure,
        "accelerationStructure");
    expectRejectedWhenMissing(
        &VulkanRayTracingFeatureSupport::rayTracingPipeline,
        "rayTracingPipeline");
}

TEST(VulkanValidation, BlendAttachmentSelectionHonorsIndependentBlendContract)
{
    EXPECT_EQ(SelectVulkanBlendAttachmentStateIndex(false, 0u), 0u);
    EXPECT_EQ(SelectVulkanBlendAttachmentStateIndex(false, 3u), 0u);
    EXPECT_EQ(SelectVulkanBlendAttachmentStateIndex(true, 0u), 0u);
    EXPECT_EQ(SelectVulkanBlendAttachmentStateIndex(true, 3u), 3u);
}

TEST(VulkanValidation, OptionalMemoryBudgetExtensionSelectionReflectsAvailability)
{
    EXPECT_TRUE(SelectVulkanMemoryBudgetExtensionEnabled(true));
    EXPECT_FALSE(SelectVulkanMemoryBudgetExtensionEnabled(false));
}

TEST(VulkanValidation, IndexedIndirectExecutionSelectionFailsClosedWithoutMultiDraw)
{
    VulkanIndexedIndirectExecutionSelectionInput input;
    input.multiDrawIndirectEnabled = true;
    input.countDispatch = VulkanIndexedIndirectCountDispatch::Core12;
    input.hardwareMaxDrawCount = 4096;
    VulkanIndexedIndirectExecutionSelection selection =
        SelectVulkanIndexedIndirectExecutionSelection(input);
    EXPECT_TRUE(selection.supportsFixedCount);
    EXPECT_TRUE(selection.supportsCountBuffer);
    EXPECT_EQ(selection.maxDrawCount, 4096u);

    input.multiDrawIndirectEnabled = false;
    selection = SelectVulkanIndexedIndirectExecutionSelection(input);
    EXPECT_TRUE(selection.supportsFixedCount);
    EXPECT_FALSE(selection.supportsCountBuffer);
    EXPECT_EQ(selection.maxDrawCount, 1u);
}

TEST(VulkanValidation, IndexedIndirectCountCapabilityReflectsEnabledDispatch)
{
    RHIDeviceDesc deviceDesc;
    deviceDesc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);

    auto* vulkanDevice = dynamic_cast<VulkanDevice*>(device.get());
    ASSERT_NE(vulkanDevice, nullptr);
    const VulkanIndexedIndirectCountDispatch dispatch =
        vulkanDevice->GetIndexedIndirectCountDispatch();
    EXPECT_EQ(device->GetCapabilities().indexedIndirectExecution.supportsCountBuffer,
              dispatch != VulkanIndexedIndirectCountDispatch::None);

    if (device->GetCapabilities().vulkan.apiVersion >= VK_API_VERSION_1_2)
    {
        EXPECT_NE(dispatch, VulkanIndexedIndirectCountDispatch::KHR);
    }
    if (dispatch == VulkanIndexedIndirectCountDispatch::Core12)
    {
        EXPECT_NE(vulkanDevice->GetCmdDrawIndexedIndirectCount(), nullptr);
    }
    if (dispatch == VulkanIndexedIndirectCountDispatch::KHR)
    {
        EXPECT_NE(vulkanDevice->GetCmdDrawIndexedIndirectCountKHR(), nullptr);
    }
}

TEST(VulkanValidation, IndependentFloatBlendCapabilitiesMatchNativeQueries)
{
    RHIDeviceDesc deviceDesc;
    deviceDesc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(
        RHIBackendType::Vulkan, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);
    auto* vulkanDevice = dynamic_cast<VulkanDevice*>(device.get());
    ASSERT_NE(vulkanDevice, nullptr);

    const RHICapabilities& capabilities = device->GetCapabilities();
    EXPECT_TRUE(capabilities.supportsIndependentColorAttachmentBlend);

    constexpr std::array<std::pair<RHIFormat, VkFormat>, 2> formats = {{
        {RHIFormat::R16_FLOAT, VK_FORMAT_R16_SFLOAT},
        {RHIFormat::RGBA16_FLOAT, VK_FORMAT_R16G16B16A16_SFLOAT},
    }};
    for (const auto& [format, nativeFormat] : formats)
    {
        VkFormatProperties nativeProperties{};
        vkGetPhysicalDeviceFormatProperties(
            vulkanDevice->GetPhysicalDevice(),
            nativeFormat,
            &nativeProperties);
        EXPECT_EQ(
            capabilities.SupportsColorAttachment(format),
            (nativeProperties.optimalTilingFeatures &
             VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) != 0);
        EXPECT_EQ(
            capabilities.SupportsColorAttachmentBlend(format),
            (nativeProperties.optimalTilingFeatures &
             VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) != 0 &&
                (nativeProperties.optimalTilingFeatures &
                 VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT) != 0);
    }
}

TEST(VulkanValidation, PublishedCapabilitiesReflectEnabledVulkanImplementationState)
{
    RHIDeviceDesc deviceDesc;
    deviceDesc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);

    auto* vulkanDevice = dynamic_cast<VulkanDevice*>(device.get());
    ASSERT_NE(vulkanDevice, nullptr);
    const RHICapabilities& capabilities = device->GetCapabilities();

    EXPECT_FALSE(capabilities.supportsBindless);
    EXPECT_FALSE(capabilities.supportsDepthBounds);
    EXPECT_FALSE(capabilities.supportsDynamicLineWidth);
    EXPECT_FALSE(capabilities.supportsSecondaryCommandBuffer);
    EXPECT_EQ(capabilities.supportsMemoryBudgetQuery,
              vulkanDevice->IsMemoryBudgetEnabled());

    const bool nativeCountDispatch =
        vulkanDevice->GetIndexedIndirectCountDispatch() !=
        VulkanIndexedIndirectCountDispatch::None;
    EXPECT_EQ(capabilities.indexedIndirectExecution.supportsCountBuffer,
              vulkanDevice->IsMultiDrawIndirectEnabled() && nativeCountDispatch);
    if (!vulkanDevice->IsMultiDrawIndirectEnabled())
    {
        EXPECT_EQ(capabilities.indexedIndirectExecution.maxDrawCount, 1u);
    }
}

TEST(VulkanValidation, ValidationLayerCleanForRawGraphicsSubmitAndPlacedBuffer)
{
    RHIDeviceDesc deviceDesc;
    deviceDesc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);
    auto* vulkanDevice = dynamic_cast<VulkanDevice*>(device.get());
    ASSERT_NE(vulkanDevice, nullptr);

    auto context = device->CreateCommandContext(RHICommandQueueType::Graphics);
    ASSERT_NE(context.Get(), nullptr);
    context->Begin();
    context->End();
    EXPECT_EQ(device->SubmitCommandContext(context.Get(), nullptr), 0u);
    device->WaitIdle();

    RHIHeapDesc heapDesc;
    heapDesc.size = 2u * 1024u * 1024u;
    heapDesc.type = RHIHeapType::Default;
    heapDesc.flags = RHIHeapFlags::AllowBuffers;
    auto heap = device->CreateHeap(heapDesc);
    ASSERT_NE(heap.Get(), nullptr);

    RHIBufferDesc bufferDesc;
    bufferDesc.size = 1024u * 1024u;
    bufferDesc.usage = RHIBufferUsage::Structured | RHIBufferUsage::UnorderedAccess;
    bufferDesc.memoryType = RHIMemoryType::Default;
    bufferDesc.stride = 16;
    auto buffer = device->CreatePlacedBuffer(heap.Get(), 0, bufferDesc);
    ASSERT_NE(buffer.Get(), nullptr);

    const VulkanValidationMessageCounts messages =
        vulkanDevice->GetValidationMessageCounts();
    EXPECT_EQ(messages.errors, 0u);
    EXPECT_EQ(messages.warnings, 0u);
}

TEST(VulkanValidation, DynamicDepthAttachmentFollowsBarrierLayout)
{
    RHIDepthStencilAttachment attachment;
    attachment.clearValue.depth = 0.375f;
    VkRenderingAttachmentInfo native{};
    ASSERT_TRUE(BuildVulkanDepthAttachment(attachment, native));
    EXPECT_EQ(native.sType, VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO);
    EXPECT_EQ(native.imageLayout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    EXPECT_EQ(native.imageLayout, ToVkImageLayout(RHIResourceState::DepthWrite));
    EXPECT_EQ(native.loadOp, VK_ATTACHMENT_LOAD_OP_CLEAR);
    EXPECT_EQ(native.storeOp, VK_ATTACHMENT_STORE_OP_STORE);
    EXPECT_FLOAT_EQ(native.clearValue.depthStencil.depth, 0.375f);

    attachment.readOnly = true;
    attachment.depthLoadOp = RHILoadOp::Load;
    ASSERT_TRUE(BuildVulkanDepthAttachment(attachment, native));
    EXPECT_EQ(native.imageLayout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
    EXPECT_EQ(native.imageLayout, ToVkImageLayout(RHIResourceLayout::DepthStencilRead));
    EXPECT_EQ(native.loadOp, VK_ATTACHMENT_LOAD_OP_LOAD);
    EXPECT_EQ(native.storeOp, VK_ATTACHMENT_STORE_OP_NONE);
    attachment.depthStoreOp = RHIStoreOp::DontCare;
    ASSERT_TRUE(BuildVulkanDepthAttachment(attachment, native));
    EXPECT_EQ(native.storeOp, VK_ATTACHMENT_STORE_OP_NONE);

    attachment.depthLoadOp = RHILoadOp::Clear;
    EXPECT_FALSE(BuildVulkanDepthAttachment(attachment, native));
    attachment.depthLoadOp = RHILoadOp::DontCare;
    EXPECT_FALSE(BuildVulkanDepthAttachment(attachment, native));
    attachment.readOnly = false;
    attachment.depthLoadOp = RHILoadOp::DontCare;
    attachment.depthStoreOp = RHIStoreOp::DontCare;
    ASSERT_TRUE(BuildVulkanDepthAttachment(attachment, native));
    EXPECT_EQ(native.imageLayout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    EXPECT_EQ(native.loadOp, VK_ATTACHMENT_LOAD_OP_DONT_CARE);
    EXPECT_EQ(native.storeOp, VK_ATTACHMENT_STORE_OP_DONT_CARE);
}

TEST(VulkanValidation, ReadOnlyDepthPassPreservesD32AfterClear)
{
    RHIDeviceDesc desc;
    desc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, desc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);
    constexpr uint32 width = 16;
    constexpr uint32 height = 8;
    constexpr uint32 pitch = 256;
    constexpr float clearDepth = 0.375f;
    auto depthDesc = RHITextureDesc::DepthStencil(width, height, RHIFormat::D32_FLOAT);
    depthDesc.usage = depthDesc.usage | RHITextureUsage::CopySrc;
    auto depth = device->CreateTexture(depthDesc);
    ASSERT_NE(depth.Get(), nullptr);
    auto dsv = CreateVulkanDepthStencilView(*device, depth.Get());
    ASSERT_NE(dsv.Get(), nullptr);

    RHIBufferDesc bufferDesc;
    bufferDesc.size = pitch * height;
    bufferDesc.memoryType = RHIMemoryType::Readback;
    bufferDesc.usage = RHIBufferUsage::CopyDst;
    bufferDesc.debugName = "VulkanReadOnlyDepthContents";
    auto buffer = device->CreateBuffer(bufferDesc);
    auto commands = device->CreateCommandContext(RHICommandQueueType::Graphics);
    auto fence = device->CreateFence(0);
    ASSERT_NE(buffer.Get(), nullptr);
    ASSERT_NE(commands.Get(), nullptr);
    ASSERT_NE(fence.Get(), nullptr);

    RHIRenderPassDesc write;
    write.SetDepthStencil(dsv.Get(), RHILoadOp::Clear, RHIStoreOp::Store, clearDepth);
    RHIRenderPassDesc read;
    read.SetDepthStencil(dsv.Get(), RHILoadOp::Load, RHIStoreOp::Store);
    read.depthStencilAttachment.readOnly = true;
    auto* native = dynamic_cast<VulkanCommandContext*>(commands.Get());
    ASSERT_NE(native, nullptr);
    // A read-only clear must not leave a submittable recording, even when
    // normal draw calls follow the rejected BeginRenderPass.
    RHIRenderPassDesc invalid = write;
    invalid.depthStencilAttachment.readOnly = true;
    commands->Begin();
    commands->BeginRenderPass(invalid);
    ASSERT_TRUE(native->HasFailedRecording());
    commands->Draw(3, 1, 0, 0);
    commands->DrawIndexed(3, 1, 0, 0, 0);
    commands->EndRenderPass();
    commands->End();
    EXPECT_TRUE(native->HasFailedRecording());
    EXPECT_EQ(device->SubmitCommandContext(commands.Get(), fence.Get()), 0u);
    EXPECT_EQ(fence->GetCompletedValue(), 0u);
    EXPECT_EQ(device->QueryRuntimeStatus(), RHIDeviceRuntimeStatus::Ready);

    commands->Begin();
    ASSERT_FALSE(native->HasFailedRecording());
    commands->TextureBarrier(depth.Get(), RHIResourceState::Undefined, RHIResourceState::DepthWrite);
    commands->BeginRenderPass(write);
    commands->EndRenderPass();
    commands->TextureBarrier(depth.Get(), RHIResourceState::DepthWrite, RHIResourceState::DepthRead);
    commands->BeginRenderPass(read);
    commands->EndRenderPass();
    commands->TextureBarrier(depth.Get(), RHIResourceState::DepthRead, RHIResourceState::CopySource);
    commands->BufferBarrier({buffer.Get(), RHIResourceState::Common, RHIResourceState::CopyDest});
    RHIBufferTextureCopyDesc copy;
    copy.bufferRowPitch = pitch;
    copy.textureRegion = {0, 0, width, height};
    commands->CopyTextureToBuffer(depth.Get(), buffer.Get(), copy);
    commands->BufferBarrier({buffer.Get(), RHIResourceState::CopyDest, RHIResourceState::Common});
    commands->End();
    const uint64 value = device->SubmitCommandContext(commands.Get(), fence.Get());
    ASSERT_NE(value, 0u);
    device->WaitForFence(fence.Get(), value);
    ASSERT_GE(fence->GetCompletedValue(), value);

    const auto* bytes = static_cast<const uint8*>(buffer->Map());
    ASSERT_NE(bytes, nullptr);
    for (uint32 y = 0; y < height; ++y)
    {
        for (uint32 x = 0; x < width; ++x)
        {
            float actual = 0.0f;
            std::memcpy(&actual, bytes + y * pitch + x * sizeof(float), sizeof(actual));
            EXPECT_EQ(actual, clearDepth) << x << ", " << y;
        }
    }
    buffer->Unmap();
    const auto validation = device->GetNativeValidationDiagnostics();
    ASSERT_TRUE(validation.available && validation.enabled && validation.readComplete);
    EXPECT_EQ(validation.errorCount, 0u);
    EXPECT_EQ(validation.warningCount, 0u);
    EXPECT_EQ(validation.corruptionCount, 0u);
}

TEST(VulkanValidation, DynamicRenderingHonorsAndBoundsChecksRenderArea)
{
    RHIDeviceDesc deviceDesc;
    deviceDesc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);
    auto* vulkanDevice = dynamic_cast<VulkanDevice*>(device.get());
    ASSERT_NE(vulkanDevice, nullptr);

    auto createColorTarget = [&]()
    {
        auto texture = device->CreateTexture(
            RHITextureDesc::RenderTarget(32, 32, RHIFormat::RGBA8_UNORM));
        EXPECT_NE(texture.Get(), nullptr);
        return texture;
    };
    auto createDepthTarget = [&]()
    {
        auto texture = device->CreateTexture(
            RHITextureDesc::DepthStencil(16, 16, RHIFormat::D32_FLOAT));
        EXPECT_NE(texture.Get(), nullptr);
        return texture;
    };

    const VulkanValidationMessageCounts messagesBefore =
        vulkanDevice->GetValidationMessageCounts();

    // The explicit 16x16 area is valid for the smaller depth attachment. The
    // previous Vulkan path ignored it and used the 32x32 color extent instead.
    RHITextureRef boundedColor = createColorTarget();
    RHITextureRef boundedDepth = createDepthTarget();
    ASSERT_NE(boundedColor.Get(), nullptr);
    ASSERT_NE(boundedDepth.Get(), nullptr);
    RHITextureViewRef boundedColorView =
        CreateVulkanRenderTargetView(*device, boundedColor.Get());
    RHITextureViewRef boundedDepthView =
        CreateVulkanDepthStencilView(*device, boundedDepth.Get());
    ASSERT_NE(boundedColorView.Get(), nullptr);
    ASSERT_NE(boundedDepthView.Get(), nullptr);

    auto boundedContext = device->CreateCommandContext(RHICommandQueueType::Graphics);
    ASSERT_NE(boundedContext.Get(), nullptr);
    boundedContext->Begin();
    boundedContext->TextureBarrier(
        {boundedColor.Get(), RHIResourceState::Undefined, RHIResourceState::RenderTarget});
    boundedContext->TextureBarrier(
        {boundedDepth.Get(), RHIResourceState::Undefined, RHIResourceState::DepthWrite});
    RHIRenderPassDesc boundedPass;
    boundedPass.AddColorAttachment(boundedColorView.Get());
    boundedPass.SetDepthStencil(boundedDepthView.Get());
    boundedPass.SetRenderArea(0, 0, 16, 16);
    boundedContext->BeginRenderPass(boundedPass);
    boundedContext->EndRenderPass();
    boundedContext->End();
    EXPECT_EQ(device->SubmitCommandContext(boundedContext.Get(), nullptr), 0u);
    device->WaitIdle();

    const VulkanValidationMessageCounts messagesAfterBoundedPass =
        vulkanDevice->GetValidationMessageCounts();
    EXPECT_EQ(messagesAfterBoundedPass.errors, messagesBefore.errors);
    EXPECT_EQ(messagesAfterBoundedPass.warnings, messagesBefore.warnings);

    // An area that exceeds the depth attachment must be rejected before
    // vkCmdBeginRendering so it cannot produce an invalid command buffer.
    RHITextureRef rejectedColor = createColorTarget();
    RHITextureRef rejectedDepth = createDepthTarget();
    ASSERT_NE(rejectedColor.Get(), nullptr);
    ASSERT_NE(rejectedDepth.Get(), nullptr);
    RHITextureViewRef rejectedColorView =
        CreateVulkanRenderTargetView(*device, rejectedColor.Get());
    RHITextureViewRef rejectedDepthView =
        CreateVulkanDepthStencilView(*device, rejectedDepth.Get());
    ASSERT_NE(rejectedColorView.Get(), nullptr);
    ASSERT_NE(rejectedDepthView.Get(), nullptr);

    auto rejectedContext = device->CreateCommandContext(RHICommandQueueType::Graphics);
    ASSERT_NE(rejectedContext.Get(), nullptr);
    rejectedContext->Begin();
    rejectedContext->TextureBarrier(
        {rejectedColor.Get(), RHIResourceState::Undefined, RHIResourceState::RenderTarget});
    rejectedContext->TextureBarrier(
        {rejectedDepth.Get(), RHIResourceState::Undefined, RHIResourceState::DepthWrite});
    RHIRenderPassDesc rejectedPass;
    rejectedPass.AddColorAttachment(rejectedColorView.Get());
    rejectedPass.SetDepthStencil(rejectedDepthView.Get());
    rejectedPass.SetRenderArea(0, 0, 17, 16);
    rejectedContext->BeginRenderPass(rejectedPass);
    rejectedContext->EndRenderPass();
    rejectedContext->End();
    EXPECT_EQ(device->SubmitCommandContext(rejectedContext.Get(), nullptr), 0u);
    device->WaitIdle();

    const VulkanValidationMessageCounts messagesAfterRejectedPass =
        vulkanDevice->GetValidationMessageCounts();
    EXPECT_EQ(messagesAfterRejectedPass.errors, messagesBefore.errors);
    EXPECT_EQ(messagesAfterRejectedPass.warnings, messagesBefore.warnings);
}

TEST(VulkanValidation, NativeIndexedIndirectCommandsRecordOnAvailablePath)
{
    RHIDeviceDesc deviceDesc;
    deviceDesc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);
    auto* vulkanDevice = dynamic_cast<VulkanDevice*>(device.get());
    ASSERT_NE(vulkanDevice, nullptr);

    constexpr const char* kVertexShaderSource = R"(
        struct Output { float4 position : SV_Position; };
        Output VSMain(uint vertexId : SV_VertexID)
        {
            const float2 position = vertexId == 0
                ? float2(-0.5, -0.5)
                : (vertexId == 1 ? float2(0.5, -0.5) : float2(0.0, 0.5));
            Output output;
            output.position = float4(position, 0.0, 1.0);
            return output;
        }
    )";
    constexpr const char* kPixelShaderSource = R"(
        float4 PSMain() : SV_Target0 { return float4(0.2, 0.8, 0.1, 1.0); }
    )";

    RHIShaderRef vertexShader = CompileInlineVulkanGraphicsShader(
        *device, RHIShaderStage::Vertex, "VSMain", kVertexShaderSource,
        "vs_6_0", "VulkanNativeIndexedIndirectVS");
    RHIShaderRef pixelShader = CompileInlineVulkanGraphicsShader(
        *device, RHIShaderStage::Pixel, "PSMain", kPixelShaderSource,
        "ps_6_0", "VulkanNativeIndexedIndirectPS");
    ASSERT_NE(vertexShader.Get(), nullptr);
    ASSERT_NE(pixelShader.Get(), nullptr);

    RHIPipelineLayoutDesc layoutDesc;
    layoutDesc.debugName = "VulkanNativeIndexedIndirectLayout";
    auto pipelineLayout = device->CreatePipelineLayout(layoutDesc);
    ASSERT_NE(pipelineLayout.Get(), nullptr);

    RHIGraphicsPipelineDesc pipelineDesc;
    pipelineDesc.vertexShader = vertexShader.Get();
    pipelineDesc.pixelShader = pixelShader.Get();
    pipelineDesc.pipelineLayout = pipelineLayout.Get();
    pipelineDesc.rasterizerState = RHIRasterizerState::NoCull();
    pipelineDesc.depthStencilState = RHIDepthStencilState::Disabled();
    pipelineDesc.numRenderTargets = 1;
    pipelineDesc.renderTargetFormats[0] = RHIFormat::RGBA8_UNORM;
    pipelineDesc.depthStencilFormat = RHIFormat::Unknown;
    pipelineDesc.primitiveTopology = RHIPrimitiveTopology::TriangleList;
    pipelineDesc.debugName = "VulkanNativeIndexedIndirectPipeline";
    auto pipeline = device->CreateGraphicsPipeline(pipelineDesc);
    ASSERT_NE(pipeline.Get(), nullptr);

    const std::array<uint32, 3> indices{0u, 1u, 2u};
    auto indexBuffer = CreateVulkanUploadBuffer(
        *device, RHIBufferUsage::Index, sizeof(uint32), indices.data(),
        sizeof(indices), "VulkanNativeIndexedIndirectIndices");
    const std::array<uint32, 5> command{3u, 1u, 0u, 0u, 0u};
    auto argumentBuffer = CreateVulkanUploadBuffer(
        *device, RHIBufferUsage::IndirectArgs, sizeof(command), command.data(),
        sizeof(command), "VulkanNativeIndexedIndirectArguments");
    const uint32 drawCount = 1;
    auto countBuffer = CreateVulkanUploadBuffer(
        *device, RHIBufferUsage::IndirectArgs, sizeof(uint32), &drawCount,
        sizeof(drawCount), "VulkanNativeIndexedIndirectCount");
    ASSERT_NE(indexBuffer.Get(), nullptr);
    ASSERT_NE(argumentBuffer.Get(), nullptr);
    ASSERT_NE(countBuffer.Get(), nullptr);

    constexpr uint32 kRenderTargetWidth = 32u;
    constexpr uint32 kRenderTargetHeight = 32u;
    constexpr uint32 kReadbackRowPitch = kRenderTargetWidth * 4u;
    constexpr uint32 kTopWideSampleX = 11u;
    constexpr uint32 kTopWideSampleY = 10u;
    constexpr uint32 kMirroredBottomSampleY =
        kRenderTargetHeight - 1u - kTopWideSampleY;

    auto renderTarget = device->CreateTexture(
        RHITextureDesc::RenderTarget(kRenderTargetWidth,
                                     kRenderTargetHeight,
                                     RHIFormat::RGBA8_UNORM));
    ASSERT_NE(renderTarget.Get(), nullptr);
    auto renderTargetView = CreateVulkanRenderTargetView(*device, renderTarget.Get());
    ASSERT_NE(renderTargetView.Get(), nullptr);

    RHIBufferDesc readbackDesc;
    readbackDesc.size = static_cast<uint64>(kReadbackRowPitch) *
                        kRenderTargetHeight;
    readbackDesc.usage = RHIBufferUsage::CopyDst;
    readbackDesc.memoryType = RHIMemoryType::Readback;
    readbackDesc.debugName = "VulkanNativeIndexedIndirectReadback";
    RHIBufferRef readbackBuffer = device->CreateBuffer(readbackDesc);
    ASSERT_NE(readbackBuffer.Get(), nullptr);

    auto context = device->CreateCommandContext(RHICommandQueueType::Graphics);
    auto fence = device->CreateFence(0);
    ASSERT_NE(context.Get(), nullptr);
    ASSERT_NE(fence.Get(), nullptr);

    const VulkanValidationMessageCounts messagesBefore =
        vulkanDevice->GetValidationMessageCounts();
    context->Begin();
    context->BufferBarrier(
        {indexBuffer.Get(), RHIResourceState::Common, RHIResourceState::IndexBuffer});
    context->BufferBarrier({argumentBuffer.Get(), RHIResourceState::Common,
                            RHIResourceState::IndirectArgument});
    context->BufferBarrier({countBuffer.Get(), RHIResourceState::Common,
                            RHIResourceState::IndirectArgument});
    context->TextureBarrier({renderTarget.Get(), RHIResourceState::Undefined,
                             RHIResourceState::RenderTarget});

    RHIRenderPassDesc renderPass;
    renderPass.AddColorAttachment(renderTargetView.Get(), RHILoadOp::Clear,
                                  RHIStoreOp::Store, {0.0f, 0.0f, 0.0f, 1.0f});
    context->BeginRenderPass(renderPass);
    context->SetViewport({0.0f,
                          0.0f,
                          static_cast<float>(kRenderTargetWidth),
                          static_cast<float>(kRenderTargetHeight),
                          0.0f,
                          1.0f});
    context->SetScissor({0, 0, kRenderTargetWidth, kRenderTargetHeight});
    context->SetPipeline(pipeline.Get());
    context->SetIndexBuffer(indexBuffer.Get(), RHIFormat::R32_UINT);
    context->DrawIndexedIndirect(argumentBuffer.Get(), 0, 1, sizeof(command));
    if (device->GetCapabilities().indexedIndirectExecution.supportsCountBuffer)
    {
        context->DrawIndexedIndirectCount(argumentBuffer.Get(),
                                          0,
                                          countBuffer.Get(),
                                          0,
                                          1,
                                          sizeof(command));
    }
    context->EndRenderPass();
    context->TextureBarrier({renderTarget.Get(), RHIResourceState::RenderTarget,
                             RHIResourceState::CopySource});
    context->BufferBarrier({readbackBuffer.Get(), RHIResourceState::Common,
                            RHIResourceState::CopyDest});
    RHIBufferTextureCopyDesc readbackCopy;
    readbackCopy.bufferRowPitch = kReadbackRowPitch;
    readbackCopy.textureRegion = {0, 0, kRenderTargetWidth, kRenderTargetHeight};
    context->CopyTextureToBuffer(renderTarget.Get(), readbackBuffer.Get(),
                                 readbackCopy);
    context->BufferBarrier({readbackBuffer.Get(), RHIResourceState::CopyDest,
                            RHIResourceState::Common});
    context->End();

    const uint64 submittedValue = device->SubmitCommandContext(context.Get(), fence.Get());
    ASSERT_NE(submittedValue, 0u);
    device->WaitForFence(fence.Get(), submittedValue);
    EXPECT_GE(fence->GetCompletedValue(), submittedValue);

    const auto* readbackPixels =
        static_cast<const uint8*>(readbackBuffer->Map());
    ASSERT_NE(readbackPixels, nullptr);
    const auto* topWidePixel = readbackPixels +
        static_cast<size_t>(kTopWideSampleY) * kReadbackRowPitch +
        static_cast<size_t>(kTopWideSampleX) * 4u;
    const auto* mirroredBottomPixel = readbackPixels +
        static_cast<size_t>(kMirroredBottomSampleY) * kReadbackRowPitch +
        static_cast<size_t>(kTopWideSampleX) * 4u;

    // Native Vulkan's positive-height viewport maps clip -Y to top raster
    // rows, and CopyTextureToBuffer preserves those rows top-to-bottom. The
    // production fullscreen helper converts the engine's upper-left texture
    // UV contract to this backend-native raster convention.
    EXPECT_GT(topWidePixel[1], 128u)
        << "Expected top-wide sample at (" << kTopWideSampleX << ", "
        << kTopWideSampleY << ") to be green; observed RGBA=("
        << static_cast<uint32>(topWidePixel[0]) << ", "
        << static_cast<uint32>(topWidePixel[1]) << ", "
        << static_cast<uint32>(topWidePixel[2]) << ", "
        << static_cast<uint32>(topWidePixel[3]) << ")";
    EXPECT_GT(topWidePixel[1], topWidePixel[0]);
    EXPECT_GT(topWidePixel[1], topWidePixel[2]);
    EXPECT_EQ(topWidePixel[3], 255u);
    EXPECT_EQ(mirroredBottomPixel[0], 0u)
        << "Expected vertically mirrored clear sample at ("
        << kTopWideSampleX << ", " << kMirroredBottomSampleY
        << "); observed RGBA=(" << static_cast<uint32>(mirroredBottomPixel[0])
        << ", " << static_cast<uint32>(mirroredBottomPixel[1]) << ", "
        << static_cast<uint32>(mirroredBottomPixel[2]) << ", "
        << static_cast<uint32>(mirroredBottomPixel[3]) << ")";
    EXPECT_EQ(mirroredBottomPixel[1], 0u);
    EXPECT_EQ(mirroredBottomPixel[2], 0u);
    EXPECT_EQ(mirroredBottomPixel[3], 255u);
    readbackBuffer->Unmap();
    device->WaitIdle();

    const VulkanValidationMessageCounts messagesAfter =
        vulkanDevice->GetValidationMessageCounts();
    EXPECT_EQ(messagesAfter.errors, messagesBefore.errors);
    EXPECT_EQ(messagesAfter.warnings, messagesBefore.warnings);
}

TEST(VulkanValidation,
     NativeBackCullMirroringAndNoCullFrontFaceProduceExpectedPixels)
{
    RHIDeviceDesc deviceDesc;
    deviceDesc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(
        RHIBackendType::Vulkan, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);
    auto* vulkanDevice = dynamic_cast<VulkanDevice*>(device.get());
    ASSERT_NE(vulkanDevice, nullptr);

    // PipelineCache resolves this exact policy for Vulkan. The engine's
    // explicit Vulkan clip-Y convention restores the cross-backend canonical
    // counter-clockwise RHI contract, and mirrored transforms invert it.
    const NativeCullRasterReadback canonicalBack = ExecuteNativeCullRasterScenario(
        *device,
        *vulkanDevice,
        RHIFrontFace::CounterClockwise,
        RHICullMode::Back,
        false,
        "VulkanCanonicalBackCull");
    ASSERT_TRUE(canonicalBack.completed);
    EXPECT_TRUE(IsNativeCullRasterGreen(canonicalBack));

    const NativeCullRasterReadback mirroredBack = ExecuteNativeCullRasterScenario(
        *device,
        *vulkanDevice,
        RHIFrontFace::Clockwise,
        RHICullMode::Back,
        true,
        "VulkanMirroredBackCull");
    ASSERT_TRUE(mirroredBack.completed);
    EXPECT_TRUE(IsNativeCullRasterGreen(mirroredBack));

    const NativeCullRasterReadback noCullFront = ExecuteNativeCullRasterScenario(
        *device,
        *vulkanDevice,
        RHIFrontFace::CounterClockwise,
        RHICullMode::None,
        false,
        "VulkanNoCullFrontFace");
    ASSERT_TRUE(noCullFront.completed);
    EXPECT_TRUE(IsNativeCullRasterGreen(noCullFront));

    const NativeCullRasterReadback noCullBack = ExecuteNativeCullRasterScenario(
        *device,
        *vulkanDevice,
        RHIFrontFace::CounterClockwise,
        RHICullMode::None,
        true,
        "VulkanNoCullBackFace");
    ASSERT_TRUE(noCullBack.completed);
    EXPECT_TRUE(IsNativeCullRasterRed(noCullBack));
}

TEST(VulkanValidation, NativeMaterialConstantReconstructionCopiesEveryField)
{
    RHIDeviceDesc desc;
    desc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, desc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);
    auto* native = dynamic_cast<VulkanDevice*>(device.get());
    ASSERT_NE(native, nullptr);
    const auto correct = ExecuteNativeSurfaceAlphaMaskScenario(
        *device, *native, "DefaultLit.hlsl", "PSMaterialCopyProbe", false, "VulkanMaterialCopy");
    const auto missing = ExecuteNativeSurfaceAlphaMaskScenario(
        *device, *native, "DefaultLit.hlsl", "PSMaterialCopyMissingFieldProbe", false, "VulkanMaterialCopyMissing");
    ASSERT_TRUE(correct.completed);
    ASSERT_TRUE(missing.completed);
    EXPECT_EQ(correct.centerPixel, (std::array<uint8, 4>{255, 255, 255, 255}));
    EXPECT_EQ(missing.centerPixel, (std::array<uint8, 4>{0, 255, 0, 255}));
}

TEST(VulkanValidation,
     NativeSurfaceMaterialAlphaSilhouetteMatchesMainDepthShadowAndVelocityConsumers)
{
    RHIDeviceDesc deviceDesc;
    deviceDesc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(
        RHIBackendType::Vulkan, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);
    auto* vulkanDevice = dynamic_cast<VulkanDevice*>(device.get());
    ASSERT_NE(vulkanDevice, nullptr);

    NativeSurfaceAlphaMaskReadback main;
    NativeSurfaceAlphaMaskReadback depth;
    NativeSurfaceAlphaMaskReadback shadow;
    NativeSurfaceAlphaMaskReadback velocity;
    NativeSurfaceAlphaMaskReadback uv0Control;
    try
    {
        main = ExecuteNativeSurfaceAlphaMaskScenario(
            *device, *vulkanDevice, "DefaultLit.hlsl", "PSMain", true,
            "VulkanSurfaceAlphaMain");
    }
    catch (const std::exception& error)
    {
        FAIL() << "Vulkan main surface alpha path threw: " << error.what();
    }
    try
    {
        depth = ExecuteNativeSurfaceAlphaMaskScenario(
            *device, *vulkanDevice, "DepthOnly.hlsl", "PSMainMasked", true,
            "VulkanSurfaceAlphaDepth");
    }
    catch (const std::exception& error)
    {
        FAIL() << "Vulkan depth surface alpha path threw: " << error.what();
    }
    // Shadow shares the exact production masked-depth contract. Execute it as
    // a separate native submission so its evidence remains independently named.
    try
    {
        shadow = ExecuteNativeSurfaceAlphaMaskScenario(
            *device, *vulkanDevice, "DepthOnly.hlsl", "PSMainMasked", true,
            "VulkanSurfaceAlphaShadow");
    }
    catch (const std::exception& error)
    {
        FAIL() << "Vulkan shadow surface alpha path threw: " << error.what();
    }
    try
    {
        velocity = ExecuteNativeSurfaceAlphaMaskScenario(
            *device, *vulkanDevice, "ObjectVelocity.hlsl", "PSMainMasked", true,
            "VulkanSurfaceAlphaVelocity");
    }
    catch (const std::exception& error)
    {
        FAIL() << "Vulkan velocity surface alpha path threw: " << error.what();
    }
    try
    {
        uv0Control = ExecuteNativeSurfaceAlphaMaskScenario(
            *device, *vulkanDevice, "DefaultLit.hlsl", "PSMain", false,
            "VulkanSurfaceAlphaUV0Control");
    }
    catch (const std::exception& error)
    {
        FAIL() << "Vulkan UV0 control surface alpha path threw: " << error.what();
    }

    ASSERT_TRUE(main.completed);
    ASSERT_TRUE(depth.completed);
    ASSERT_TRUE(shadow.completed);
    ASSERT_TRUE(velocity.completed);
    ASSERT_TRUE(uv0Control.completed);
    EXPECT_EQ(main.coverage, depth.coverage);
    EXPECT_EQ(main.coverage, shadow.coverage);
    EXPECT_EQ(main.coverage, velocity.coverage);
    EXPECT_NE(main.coverage, uv0Control.coverage);
    const size_t coveredPixelCount = static_cast<size_t>(std::count(
        main.coverage.begin(), main.coverage.end(), static_cast<uint8>(1u)));
    EXPECT_GT(coveredPixelCount, NativeSurfaceAlphaMaskReadback::Extent);
    EXPECT_LT(coveredPixelCount,
              NativeSurfaceAlphaMaskReadback::Extent *
                  (NativeSurfaceAlphaMaskReadback::Extent - 1u));
}

TEST(VulkanValidation, NativeSceneMaterialTablesPreserveHighIndicesAndGenerations)
{
    RHIDeviceDesc desc;
    desc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, desc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);
    if (!SupportsSceneGI(device->GetCapabilities()))
        GTEST_SKIP() << "Device cannot admit the full scene transport layout";
    RVX::Test::ValidateSceneMaterialTablesNative(*device);
}

TEST(VulkanValidation, NativeSceneGIHalfStoragePreservesLinearTransport)
{
    RHIDeviceDesc desc;
    desc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, desc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);
    auto* native = dynamic_cast<VulkanDevice*>(device.get());
    ASSERT_NE(native, nullptr);
    const auto before = native->GetValidationMessageCounts();
    const auto directory = FindRenderShaderDirectory();
    ASSERT_FALSE(directory.empty());
    RVX::Test::ValidateSceneGIStorageNative(*device, directory);
    device->WaitIdle();
    const auto after = native->GetValidationMessageCounts();
    EXPECT_EQ(after.errors, before.errors);
    EXPECT_EQ(after.warnings, before.warnings);
    const auto validation = device->GetNativeValidationDiagnostics();
    ASSERT_TRUE(validation.available && validation.enabled && validation.readComplete);
    EXPECT_EQ(validation.errorCount, 0u);
    EXPECT_EQ(validation.warningCount, 0u);
    EXPECT_EQ(validation.corruptionCount, 0u);
}

TEST(VulkanValidation, NativeSceneGIAdaptivePlanAndDecisions)
{
    RHIDeviceDesc desc;
    desc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, desc);
    ASSERT_TRUE(RVX::Test::IsHardwareGpuDevice(device));
    RVX::Test::ValidateSceneGIAdaptiveNative(*device, FindRenderShaderDirectory());
}

TEST(VulkanValidation, NativeSceneGIGatherPlanAndResolve)
{
    RHIDeviceDesc desc;
    desc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, desc);
    ASSERT_TRUE(RVX::Test::IsHardwareGpuDevice(device));
    RVX::Test::ValidateSceneGIGatherNative(*device, FindRenderShaderDirectory());
}

TEST(VulkanValidation, NativeSceneGIProbePlanAndRecovery)
{
    RHIDeviceDesc desc;
    desc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, desc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);
    auto* native = dynamic_cast<VulkanDevice*>(device.get());
    ASSERT_NE(native, nullptr);
    const auto before = native->GetValidationMessageCounts();
    const auto directory = FindRenderShaderDirectory();
    ASSERT_FALSE(directory.empty());
    RVX::Test::ValidateSceneGIProbeNative(*device, directory);
    device->WaitIdle();
    const auto after = native->GetValidationMessageCounts();
    EXPECT_EQ(after.errors, before.errors);
    EXPECT_EQ(after.warnings, before.warnings);
    const auto validation = device->GetNativeValidationDiagnostics();
    ASSERT_TRUE(validation.available && validation.enabled && validation.readComplete);
    EXPECT_EQ(validation.errorCount, 0u);
    EXPECT_EQ(validation.warningCount, 0u);
    EXPECT_EQ(validation.corruptionCount, 0u);
}

TEST(VulkanValidation, NativeSceneGIScreenFirstHitAndFallback)
{
    RHIDeviceDesc desc;
    desc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, desc);
    ASSERT_TRUE(RVX::Test::IsHardwareGpuDevice(device));
    RVX::Test::ValidateSceneGIScreenRayNative(*device, FindRenderShaderDirectory());
}

TEST(VulkanValidation, NativeSceneGIRadianceCacheDiffuseTails)
{
    RHIDeviceDesc desc;
    desc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, desc);
    ASSERT_TRUE(RVX::Test::IsHardwareGpuDevice(device));
    RVX::Test::ValidateSceneGIRadianceCacheNative(*device, FindRenderShaderDirectory());
}

TEST(VulkanValidation, NativeSceneGISurfaceCacheTriangleHistory)
{
    RHIDeviceDesc desc;
    desc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, desc);
    ASSERT_TRUE(RVX::Test::IsHardwareGpuDevice(device));
    RVX::Test::ValidateSceneGISurfaceCacheNative(*device, FindRenderShaderDirectory());
}

TEST(VulkanValidation, NativeAmbientProjection)
{
    RHIDeviceDesc desc;
    desc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, desc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);
    auto* native = dynamic_cast<VulkanDevice*>(device.get());
    ASSERT_NE(native, nullptr);
    const auto before = native->GetValidationMessageCounts();
    const auto directory = FindRenderShaderDirectory();
    ASSERT_FALSE(directory.empty());
    RVX::Test::ValidateAmbientProjectionNative(*device, directory);
    device->WaitIdle();
    const auto after = native->GetValidationMessageCounts();
    EXPECT_EQ(after.errors, before.errors);
    EXPECT_EQ(after.warnings, before.warnings);
    const auto validation = device->GetNativeValidationDiagnostics();
    ASSERT_TRUE(validation.available && validation.enabled && validation.readComplete);
    EXPECT_EQ(validation.errorCount, 0u);
    EXPECT_EQ(validation.warningCount, 0u);
    EXPECT_EQ(validation.corruptionCount, 0u);
}

TEST(VulkanValidation, NativeCameraVelocityProjection)
{
    RHIDeviceDesc desc;
    desc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, desc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);
    auto* native = dynamic_cast<VulkanDevice*>(device.get());
    ASSERT_NE(native, nullptr);
    const auto before = native->GetValidationMessageCounts();
    const auto directory = FindRenderShaderDirectory();
    ASSERT_FALSE(directory.empty());
    RVX::Test::ValidateCameraVelocityNative(*device, directory);
    device->WaitIdle();
    const auto after = native->GetValidationMessageCounts();
    EXPECT_EQ(after.errors, before.errors);
    EXPECT_EQ(after.warnings, before.warnings);
    const auto validation = device->GetNativeValidationDiagnostics();
    ASSERT_TRUE(validation.available && validation.enabled && validation.readComplete);
    EXPECT_EQ(validation.errorCount, 0u);
    EXPECT_EQ(validation.warningCount, 0u);
    EXPECT_EQ(validation.corruptionCount, 0u);
}

TEST(VulkanValidation, NativeSceneGITransportSelectionAndShadows)
{
    RHIDeviceDesc desc;
    desc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, desc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);
    auto* native = dynamic_cast<VulkanDevice*>(device.get());
    ASSERT_NE(native, nullptr);
    const auto before = native->GetValidationMessageCounts();
    const auto directory = FindRenderShaderDirectory();
    ASSERT_FALSE(directory.empty());
    RVX::Test::ValidateSceneGITransportNative(*device, directory);
    device->WaitIdle();
    const auto after = native->GetValidationMessageCounts();
    EXPECT_EQ(after.errors, before.errors);
    EXPECT_EQ(after.warnings, before.warnings);
    const auto validation = device->GetNativeValidationDiagnostics();
    ASSERT_TRUE(validation.available && validation.enabled && validation.readComplete);
    EXPECT_EQ(validation.errorCount, 0u);
    EXPECT_EQ(validation.warningCount, 0u);
    EXPECT_EQ(validation.corruptionCount, 0u);
}

TEST(VulkanValidation, AShaderSeesOnlyTheBoundPartOfABuffer)
{
    RHIDeviceDesc desc;
    desc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, desc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);
    RVX::Test::ValidateBufferRangesNative(*device);
    device->WaitIdle();
    const auto validation = device->GetNativeValidationDiagnostics();
    ASSERT_TRUE(validation.available && validation.enabled && validation.readComplete);
    EXPECT_EQ(validation.errorCount, 0u);
}

TEST(VulkanValidation, NativeSolidVolumeUsesMeasuredExits)
{
    RHIDeviceDesc desc;
    desc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, desc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);
    auto* native = dynamic_cast<VulkanDevice*>(device.get());
    ASSERT_NE(native, nullptr);
    const auto before = native->GetValidationMessageCounts();
    const auto directory = FindRenderShaderDirectory();
    ASSERT_FALSE(directory.empty());
    RVX::Test::ValidateSolidVolumeNative(*device, directory);
    device->WaitIdle();
    const auto after = native->GetValidationMessageCounts();
    EXPECT_EQ(after.errors, before.errors);
    EXPECT_EQ(after.warnings, before.warnings);
    const auto validation = device->GetNativeValidationDiagnostics();
    ASSERT_TRUE(validation.available && validation.enabled && validation.readComplete);
    EXPECT_EQ(validation.errorCount, 0u);
    EXPECT_EQ(validation.warningCount, 0u);
    EXPECT_EQ(validation.corruptionCount, 0u);
}

TEST(VulkanValidation, NativeSurfaceTransportPreservesEnergyAndAttenuation)
{
    RHIDeviceDesc desc;
    desc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, desc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);
    auto* native = dynamic_cast<VulkanDevice*>(device.get());
    ASSERT_NE(native, nullptr);
    const auto before = native->GetValidationMessageCounts();
    const auto directory = FindRenderShaderDirectory();
    ASSERT_FALSE(directory.empty());
    RVX::Test::ValidateSurfaceTransportNative(*device, directory);
    device->WaitIdle();
    const auto after = native->GetValidationMessageCounts();
    EXPECT_EQ(after.errors, before.errors);
    EXPECT_EQ(after.warnings, before.warnings);
    const auto validation = device->GetNativeValidationDiagnostics();
    ASSERT_TRUE(validation.available && validation.enabled && validation.readComplete);
    EXPECT_EQ(validation.errorCount, 0u);
    EXPECT_EQ(validation.warningCount, 0u);
    EXPECT_EQ(validation.corruptionCount, 0u);
}

TEST(VulkanValidation, NativeLayeredIndirectSpecularPreservesIndependentLobes)
{
    RHIDeviceDesc desc;
    desc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, desc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);
    auto* native = dynamic_cast<VulkanDevice*>(device.get());
    ASSERT_NE(native, nullptr);
    const auto before = native->GetValidationMessageCounts();
    const auto directory = FindRenderShaderDirectory();
    ASSERT_FALSE(directory.empty());
    RVX::Test::ValidateLayeredSpecularNative(*device, directory);
    device->WaitIdle();
    const auto after = native->GetValidationMessageCounts();
    EXPECT_EQ(after.errors, before.errors);
    EXPECT_EQ(after.warnings, before.warnings);
    const auto validation = device->GetNativeValidationDiagnostics();
    ASSERT_TRUE(validation.available && validation.enabled && validation.readComplete);
    EXPECT_EQ(validation.errorCount, 0u);
    EXPECT_EQ(validation.warningCount, 0u);
    EXPECT_EQ(validation.corruptionCount, 0u);
}

TEST(VulkanValidation, NativeDefaultLitDecodesBC5NormalsAndPreservesRGB)
{
    RHIDeviceDesc deviceDesc;
    deviceDesc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);
    auto* vulkanDevice = dynamic_cast<VulkanDevice*>(device.get());
    ASSERT_NE(vulkanDevice, nullptr);

    struct Case
    {
        const char* name;
        NativeNormalMapReadbackCase input;
        std::array<uint8, 3> expected;
    };
    // Expected world normals encoded to RGB8 on a +Z surface with +X tangent.
    // The RGB control deliberately has a different Z from the BC5 reconstruction.
    const Case cases[] = {
        {"flat BC5", {{128u, 128u, 0u}, RHIFormat::BC5_UNORM}, {128u, 128u, 255u}},
        {"tilted BC5", {{204u, 128u, 0u}, RHIFormat::BC5_UNORM}, {204u, 128u, 230u}},
        {"zero-strength grazing BC5", {{255u, 128u, 0u}, RHIFormat::BC5_UNORM, 0.0f},
         {128u, 128u, 255u}},
        {"tilted RGB", {{204u, 128u, 160u}, RHIFormat::RGBA8_UNORM}, {245u, 128u, 177u}},
    };
    for (const Case& sample : cases)
    {
        SCOPED_TRACE(sample.name);
        const auto result = ExecuteNativeSurfaceAlphaMaskScenario(
            *device, *vulkanDevice, "DefaultLit.hlsl", "PSReadSurfaceNormal", false,
            "VulkanDefaultLitNormalReadback", &sample.input);
        ASSERT_TRUE(result.completed);
        for (size_t channel = 0; channel < sample.expected.size(); ++channel)
        {
            EXPECT_NEAR(result.centerPixel[channel], sample.expected[channel], 2.0f);
        }
        EXPECT_EQ(result.centerPixel[3], 255u);
    }
}

TEST(VulkanValidation,
     IndexedIndirectCountFirstInstanceRasterMatchesDirectInstanceInput)
{
    constexpr uint32 kWidth = 64;
    constexpr uint32 kHeight = 32;
    constexpr uint32 kRowPitch = kWidth * 4;
    constexpr uint32 kFirstInstance = 2;

    RHIDeviceDesc deviceDesc;
    deviceDesc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);
    auto* vulkanDevice = dynamic_cast<VulkanDevice*>(device.get());
    ASSERT_NE(vulkanDevice, nullptr);

    if (!CanRunOptionalIndexedIndirectQualification(
            device->GetCapabilities()))
    {
        return;
    }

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

    RHIShaderRef vertexShader = CompileInlineVulkanGraphicsShader(
        *device, RHIShaderStage::Vertex, "VSMain", kVertexShaderSource,
        "vs_6_0", "VulkanFirstInstanceParityVS");
    RHIShaderRef pixelShader = CompileInlineVulkanGraphicsShader(
        *device, RHIShaderStage::Pixel, "PSMain", kPixelShaderSource,
        "ps_6_0", "VulkanFirstInstanceParityPS");
    ASSERT_NE(vertexShader.Get(), nullptr);
    ASSERT_NE(pixelShader.Get(), nullptr);

    RHIPipelineLayoutDesc layoutDesc;
    layoutDesc.debugName = "VulkanFirstInstanceParityLayout";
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
    // Keep the Vulkan binding stride equal to the production GPUInstanceData
    // ABI instead of reducing it to sourceIndex's field end at byte 200.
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
    pipelineDesc.debugName = "VulkanFirstInstanceParityPipeline";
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
    auto indexBuffer = CreateVulkanUploadBuffer(
        *device, RHIBufferUsage::Index, sizeof(uint32), indices.data(),
        sizeof(indices), "VulkanFirstInstanceParityIndices");
    auto instanceBuffer = CreateVulkanUploadBuffer(
        *device, RHIBufferUsage::Vertex, sizeof(GPUInstanceData),
        instanceRows.data(), sizeof(instanceRows),
        "VulkanFirstInstanceParityGPUInstanceData");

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
    auto argumentBuffer = CreateVulkanUploadBuffer(
        *device, RHIBufferUsage::IndirectArgs,
        sizeof(IndirectDrawIndexedCommand), &argumentPayload,
        sizeof(argumentPayload), "VulkanFirstInstanceParityArguments");
    auto countBuffer = CreateVulkanUploadBuffer(
        *device, RHIBufferUsage::IndirectArgs, sizeof(uint32),
        countPayload.data(), sizeof(countPayload),
        "VulkanFirstInstanceParityCount");

    const auto createTarget = [device = device.get()](const char* name)
    {
        RHITextureDesc desc = RHITextureDesc::Texture2D(
            kWidth, kHeight, RHIFormat::RGBA8_UNORM,
            RHITextureUsage::RenderTarget | RHITextureUsage::CopySrc);
        desc.debugName = name;
        return device->CreateTexture(desc);
    };
    RHITextureRef directTarget = createTarget("VulkanFirstInstanceParityDirectTarget");
    RHITextureRef indirectTarget = createTarget("VulkanFirstInstanceParityIndirectTarget");
    RHITextureViewRef directTargetView =
        CreateVulkanRenderTargetView(*device, directTarget.Get());
    RHITextureViewRef indirectTargetView =
        CreateVulkanRenderTargetView(*device, indirectTarget.Get());
    RHIBufferDesc readbackDesc;
    readbackDesc.size = static_cast<uint64>(kRowPitch) * kHeight;
    readbackDesc.usage = RHIBufferUsage::CopyDst;
    readbackDesc.memoryType = RHIMemoryType::Readback;
    readbackDesc.debugName = "VulkanFirstInstanceParityReadback";
    RHIBufferRef directReadback = device->CreateBuffer(readbackDesc);
    RHIBufferRef indirectReadback = device->CreateBuffer(readbackDesc);
    ASSERT_NE(indexBuffer.Get(), nullptr);
    ASSERT_NE(instanceBuffer.Get(), nullptr);
    ASSERT_NE(argumentBuffer.Get(), nullptr);
    ASSERT_NE(countBuffer.Get(), nullptr);
    ASSERT_NE(directTarget.Get(), nullptr);
    ASSERT_NE(indirectTarget.Get(), nullptr);
    ASSERT_NE(directTargetView.Get(), nullptr);
    ASSERT_NE(indirectTargetView.Get(), nullptr);
    ASSERT_NE(directReadback.Get(), nullptr);
    ASSERT_NE(indirectReadback.Get(), nullptr);

    auto context = device->CreateCommandContext(RHICommandQueueType::Graphics);
    auto fence = device->CreateFence(0);
    ASSERT_NE(context.Get(), nullptr);
    ASSERT_NE(fence.Get(), nullptr);

    const VulkanValidationMessageCounts messagesBefore =
        vulkanDevice->GetValidationMessageCounts();
    context->Begin();
    context->BufferBarrier(
        {instanceBuffer.Get(), RHIResourceState::Common,
         RHIResourceState::VertexBuffer});
    context->BufferBarrier(
        {indexBuffer.Get(), RHIResourceState::Common, RHIResourceState::IndexBuffer});
    context->BufferBarrier(
        {argumentBuffer.Get(), RHIResourceState::Common,
         RHIResourceState::IndirectArgument});
    context->BufferBarrier(
        {countBuffer.Get(), RHIResourceState::Common,
         RHIResourceState::IndirectArgument});

    const auto beginTarget = [&context, &pipeline, &indexBuffer, &instanceBuffer](
                                 RHITexture* target,
                                 RHITextureView* targetView)
    {
        context->TextureBarrier(
            {target, RHIResourceState::Undefined, RHIResourceState::RenderTarget});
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
    context->TextureBarrier(
        {directTarget.Get(), RHIResourceState::RenderTarget,
         RHIResourceState::CopySource});

    beginTarget(indirectTarget.Get(), indirectTargetView.Get());
    context->DrawIndexedIndirectCount(
        argumentBuffer.Get(), offsetof(IndirectArgumentPayload, command),
        countBuffer.Get(), sizeof(uint32), 3,
        sizeof(IndirectDrawIndexedCommand));
    context->EndRenderPass();
    context->TextureBarrier(
        {indirectTarget.Get(), RHIResourceState::RenderTarget,
         RHIResourceState::CopySource});

    context->BufferBarrier(
        {directReadback.Get(), RHIResourceState::Common, RHIResourceState::CopyDest});
    context->BufferBarrier(
        {indirectReadback.Get(), RHIResourceState::Common,
         RHIResourceState::CopyDest});
    RHIBufferTextureCopyDesc copyDesc;
    copyDesc.bufferRowPitch = kRowPitch;
    copyDesc.textureRegion = {0, 0, kWidth, kHeight};
    context->CopyTextureToBuffer(directTarget.Get(), directReadback.Get(), copyDesc);
    context->CopyTextureToBuffer(indirectTarget.Get(), indirectReadback.Get(), copyDesc);
    context->BufferBarrier(
        {directReadback.Get(), RHIResourceState::CopyDest, RHIResourceState::Common});
    context->BufferBarrier(
        {indirectReadback.Get(), RHIResourceState::CopyDest, RHIResourceState::Common});
    context->End();

    const uint64 submittedValue = device->SubmitCommandContext(context.Get(), fence.Get());
    ASSERT_NE(submittedValue, 0u);
    device->WaitForFence(fence.Get(), submittedValue);
    ASSERT_GE(fence->GetCompletedValue(), submittedValue);

    const auto* directPixels =
        static_cast<const uint8*>(directReadback->Map());
    const auto* indirectPixels =
        static_cast<const uint8*>(indirectReadback->Map());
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

    const VulkanValidationMessageCounts messagesAfter =
        vulkanDevice->GetValidationMessageCounts();
    EXPECT_EQ(messagesAfter.errors, messagesBefore.errors);
    EXPECT_EQ(messagesAfter.warnings, messagesBefore.warnings);
}

TEST(VulkanValidation, InvalidIndexedIndirectCallsAreRejectedBeforeNativeRecording)
{
    RHIDeviceDesc deviceDesc;
    deviceDesc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);

    auto* vulkanDevice = dynamic_cast<VulkanDevice*>(device.get());
    ASSERT_NE(vulkanDevice, nullptr);

    const std::array<uint32, 5> command{3u, 1u, 0u, 0u, 0u};
    auto argumentBuffer = CreateVulkanUploadBuffer(
        *device, RHIBufferUsage::IndirectArgs, sizeof(command), command.data(),
        sizeof(command), "VulkanInvalidIndexedIndirectArguments");
    const uint32 drawCount = 1;
    auto countBuffer = CreateVulkanUploadBuffer(
        *device, RHIBufferUsage::IndirectArgs, sizeof(uint32), &drawCount,
        sizeof(drawCount), "VulkanInvalidIndexedIndirectCount");
    auto wrongUsageBuffer = CreateVulkanUploadBuffer(
        *device, RHIBufferUsage::Vertex, sizeof(command), command.data(),
        sizeof(command), "VulkanInvalidIndexedIndirectWrongUsage");
    ASSERT_NE(argumentBuffer.Get(), nullptr);
    ASSERT_NE(countBuffer.Get(), nullptr);
    ASSERT_NE(wrongUsageBuffer.Get(), nullptr);

    auto context = device->CreateCommandContext(RHICommandQueueType::Graphics);
    auto fence = device->CreateFence(0);
    ASSERT_NE(context.Get(), nullptr);
    ASSERT_NE(fence.Get(), nullptr);

    const VulkanValidationMessageCounts messagesBefore =
        vulkanDevice->GetValidationMessageCounts();
    context->Begin();

    // Zero work is a legal no-op and must not dereference either buffer.
    context->DrawIndexedIndirect(nullptr, 0, 0, 0);
    context->DrawIndexedIndirectCount(nullptr, 0, nullptr, 0, 0, 0);

    // Each non-zero call violates a public RHI contract. If any reaches the
    // native command buffer it is also invalid outside a render pass, which
    // the validation-layer counter below detects.
    context->DrawIndexedIndirect(wrongUsageBuffer.Get(), 0, 1,
                                 sizeof(command));
    context->DrawIndexedIndirect(argumentBuffer.Get(), 2, 1,
                                 sizeof(command));
    context->DrawIndexedIndirect(argumentBuffer.Get(), 0, 2,
                                 sizeof(command));

    if (device->GetCapabilities().indexedIndirectExecution.supportsCountBuffer)
    {
        context->DrawIndexedIndirectCount(argumentBuffer.Get(), 0, nullptr, 0,
                                          1, sizeof(command));
        context->DrawIndexedIndirectCount(argumentBuffer.Get(), 0,
                                          wrongUsageBuffer.Get(), 0, 1,
                                          sizeof(command));
        context->DrawIndexedIndirectCount(argumentBuffer.Get(), 0,
                                          countBuffer.Get(), sizeof(uint32), 1,
                                          sizeof(command));
        context->DrawIndexedIndirectCount(argumentBuffer.Get(), 0,
                                          countBuffer.Get(), 0, 1,
                                          sizeof(command) - sizeof(uint32));
    }
    context->End();

    const uint64 submittedValue =
        device->SubmitCommandContext(context.Get(), fence.Get());
    ASSERT_NE(submittedValue, 0u);
    device->WaitForFence(fence.Get(), submittedValue);
    device->WaitIdle();

    const VulkanValidationMessageCounts messagesAfter =
        vulkanDevice->GetValidationMessageCounts();
    EXPECT_EQ(messagesAfter.errors, messagesBefore.errors);
    EXPECT_EQ(messagesAfter.warnings, messagesBefore.warnings);
}

TEST(VulkanValidation, BufferCreation)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);

    RHIBufferDesc bufferDesc;
    bufferDesc.size = 1024;
    bufferDesc.usage = RHIBufferUsage::Vertex;
    bufferDesc.memoryType = RHIMemoryType::Default;
    bufferDesc.debugName = "TestVertexBuffer";

    auto buffer = device->CreateBuffer(bufferDesc);
    ASSERT_NE(nullptr, buffer.Get());
    EXPECT_EQ(buffer->GetSize(), 1024u);
}

TEST(VulkanValidation, RHIBufferUploadUsesObservableCommitAndPreflightsBounds)
{
    LegacyMappedBuffer legacyBuffer;
    const std::array<uint32, 2> source = {0x10203040U, 0x50607080U};

    EXPECT_TRUE(legacyBuffer.Upload(source.data(), source.size()));
    EXPECT_EQ(legacyBuffer.m_mapCount, 1u);
    EXPECT_EQ(legacyBuffer.m_unmapCount, 1u);
    EXPECT_EQ(0, std::memcmp(legacyBuffer.m_storage.data(), source.data(),
                             sizeof(source)));

    EXPECT_FALSE(legacyBuffer.Upload(source.data(), source.size(), 12));
    EXPECT_FALSE(legacyBuffer.Upload(source.data(),
                                     std::numeric_limits<uint64>::max()));
    EXPECT_FALSE(legacyBuffer.Upload<uint32>(nullptr, 1));
    EXPECT_TRUE(legacyBuffer.Upload<uint32>(nullptr, 0));
    EXPECT_EQ(legacyBuffer.m_mapCount, 1u);
    EXPECT_EQ(legacyBuffer.m_unmapCount, 1u);

    FailingCommitBuffer failingBuffer;
    EXPECT_FALSE(failingBuffer.Upload(source.data(), source.size()));
    EXPECT_EQ(failingBuffer.m_mapCount, 1u);
    EXPECT_EQ(failingBuffer.m_commitCount, 1u);
    EXPECT_EQ(failingBuffer.m_unmapCount, 1u);
    EXPECT_TRUE(failingBuffer.Upload(source.data(), source.size()));
    EXPECT_EQ(failingBuffer.m_mapCount, 2u);
    EXPECT_EQ(failingBuffer.m_commitCount, 2u);
    EXPECT_EQ(failingBuffer.m_unmapCount, 2u);
}

TEST(VulkanValidation, UploadBuffer)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);

    RHIBufferDesc bufferDesc;
    bufferDesc.size = 256;
    bufferDesc.usage = RHIBufferUsage::Constant;
    bufferDesc.memoryType = RHIMemoryType::Upload;
    bufferDesc.debugName = "TestUploadBuffer";

    auto buffer = device->CreateBuffer(bufferDesc);
    ASSERT_NE(nullptr, buffer.Get());

    float testData[4] = {1.0f, 2.0f, 3.0f, 4.0f};
    EXPECT_TRUE(buffer->Upload(testData, sizeof(testData) / sizeof(testData[0])));

    void* mappedData = buffer->Map();
    ASSERT_NE(nullptr, mappedData);
    std::memcpy(mappedData, testData, sizeof(testData));
    EXPECT_TRUE(buffer->CommitMappedWrite());
    EXPECT_TRUE(buffer->CommitMappedWrite()); // A completed commit is idempotent.
}

TEST(VulkanValidation, RangeMappedWriteReportsActualHostVisibility)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);

    RHIBufferDesc bufferDesc;
    bufferDesc.size = 64;
    bufferDesc.usage = RHIBufferUsage::CopySrc;
    bufferDesc.memoryType = RHIMemoryType::Upload;
    bufferDesc.debugName = "VulkanRangeMappedWrite";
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
    EXPECT_EQ(receipt.cpuWriteOffset, 12U);
    EXPECT_EQ(receipt.cpuWriteSize, 8U);
    if (receipt.synchronization ==
        RHIHostWriteSynchronization::CoherentNoExplicitSync)
    {
        EXPECT_FALSE(receipt.HasSynchronizedRange());
        EXPECT_EQ(receipt.synchronizedSize, 0U);
    }
    else
    {
        EXPECT_TRUE(receipt.synchronization ==
                        RHIHostWriteSynchronization::AtomAlignedRange ||
                    receipt.synchronization ==
                        RHIHostWriteSynchronization::WholeAllocation);
        EXPECT_TRUE(receipt.HasSynchronizedRange());
    }
    EXPECT_FALSE(buffer->CommitMappedWriteRange(std::move(access)).IsPublished());

    auto cancelledAccess = buffer->MapWriteRange(24, 4);
    ASSERT_TRUE(cancelledAccess.IsValid());
    EXPECT_TRUE(buffer->CancelMappedWriteRange(std::move(cancelledAccess)));
    auto retryAccess = buffer->MapWriteRange(24, 4);
    ASSERT_TRUE(retryAccess.IsValid());
    EXPECT_TRUE(buffer->CommitMappedWriteRange(std::move(retryAccess)).IsPublished());

    RHIStagingBufferDesc stagingDesc;
    stagingDesc.size = 64;
    stagingDesc.debugName = "VulkanRangeMappedStaging";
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
    EXPECT_FALSE(stagingReceipt.HasSynchronizedRange());
    EXPECT_EQ(stagingReceipt.synchronizedSize, 0U);
}

TEST(VulkanValidation, StagingCommitWriteRejectsInvalidAccessAndEndsMappedAccess)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);

    RHIStagingBufferDesc desc;
    desc.size = 64;
    desc.debugName = "VulkanStagingCommitContract";
    RHIStagingBufferRef staging = device->CreateStagingBuffer(desc);
    ASSERT_NE(staging.Get(), nullptr);

    EXPECT_FALSE(staging->CommitMappedWrite());
    void* mapped = staging->Map(0, 16);
    ASSERT_NE(mapped, nullptr);
    std::memset(mapped, 0xAB, 16);
    EXPECT_TRUE(staging->CommitMappedWrite());
    EXPECT_FALSE(staging->CommitMappedWrite());
}

TEST(VulkanValidation, StagingMapUsesAllocationBaseForUnalignedSubranges)
{
    RHIDeviceDesc deviceDesc;
    deviceDesc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);

    auto* vulkanDevice = static_cast<VulkanDevice*>(device.get());
    const VulkanValidationMessageCounts validationBefore =
        vulkanDevice->GetValidationMessageCounts();

    const std::array<uint8, 4> sourceData = {0x12U, 0x34U, 0x56U, 0x78U};
    RHIStagingBufferDesc stagingDesc;
    stagingDesc.size = 64;
    stagingDesc.debugName = "VulkanUnalignedStagingMap";
    RHIStagingBufferRef staging = device->CreateStagingBuffer(stagingDesc);
    ASSERT_NE(staging.Get(), nullptr);

    void* mappedData = staging->Map(1, sourceData.size());
    ASSERT_NE(mappedData, nullptr);
    std::memcpy(mappedData, sourceData.data(), sourceData.size());
    ASSERT_TRUE(staging->CommitMappedWrite());

    RHIBufferDesc readbackDesc;
    readbackDesc.size = stagingDesc.size;
    readbackDesc.usage = RHIBufferUsage::CopyDst;
    readbackDesc.memoryType = RHIMemoryType::Readback;
    readbackDesc.debugName = "VulkanUnalignedStagingReadback";
    RHIBufferRef readback = device->CreateBuffer(readbackDesc);
    ASSERT_NE(readback.Get(), nullptr);

    RHIBuffer* stagingBuffer = staging->GetBuffer();
    ASSERT_NE(stagingBuffer, nullptr);
    RHICommandContextRef context =
        device->CreateCommandContext(RHICommandQueueType::Copy);
    ASSERT_NE(context.Get(), nullptr);
    context->Begin();
    context->BufferBarrier(stagingBuffer,
                           RHIResourceState::Common,
                           RHIResourceState::CopySource);
    context->BufferBarrier(readback.Get(),
                           RHIResourceState::Common,
                           RHIResourceState::CopyDest);
    context->CopyBuffer(stagingBuffer,
                        readback.Get(),
                        1,
                        1,
                        sourceData.size());
    context->BufferBarrier(readback.Get(),
                           RHIResourceState::CopyDest,
                           RHIResourceState::Common);
    context->End();

    RHIFenceRef completionFence = device->CreateFence(0);
    ASSERT_NE(completionFence.Get(), nullptr);
    const uint64 completionValue =
        device->SubmitCommandContext(context.Get(), completionFence.Get());
    ASSERT_NE(completionValue, 0U);
    device->WaitForFence(completionFence.Get(), completionValue);

    const auto* readbackData = static_cast<const uint8*>(readback->Map());
    ASSERT_NE(readbackData, nullptr);
    EXPECT_EQ(0, std::memcmp(readbackData + 1,
                             sourceData.data(),
                             sourceData.size()));
    readback->Unmap();

    device->WaitIdle();
    const VulkanValidationMessageCounts validationAfter =
        vulkanDevice->GetValidationMessageCounts();
    EXPECT_EQ(validationAfter.errors, validationBefore.errors);
    EXPECT_EQ(validationAfter.warnings, validationBefore.warnings);
}

TEST(VulkanValidation, HostMemorySynchronizationContract)
{
    EXPECT_EQ(GetVulkanHostMemorySynchronization(RHIMemoryType::Default),
              VulkanHostMemorySynchronization::None);
    EXPECT_EQ(GetVulkanHostMemorySynchronization(RHIMemoryType::Upload),
              VulkanHostMemorySynchronization::Flush);
    EXPECT_EQ(GetVulkanHostMemorySynchronization(RHIMemoryType::Readback),
              VulkanHostMemorySynchronization::Invalidate);

    const VulkanMappedMemoryRange alignedRange = MakeVulkanMappedMemoryRange(
        130, 10, 1024, 64, 64);
    EXPECT_TRUE(alignedRange.valid);
    EXPECT_EQ(alignedRange.offset, 128u);
    EXPECT_EQ(alignedRange.size, 64u);
    EXPECT_EQ(alignedRange.resourceOffset, 2u);

    const VulkanMappedMemoryRange tailRange = MakeVulkanMappedMemoryRange(
        960, 40, 1000, 64, 64);
    EXPECT_TRUE(tailRange.valid);
    EXPECT_EQ(tailRange.offset, 960u);
    EXPECT_EQ(tailRange.size, VK_WHOLE_SIZE);
    EXPECT_EQ(tailRange.resourceOffset, 0u);

    const VulkanMappedMemoryRange unalignedTailRange =
        MakeVulkanMappedMemoryRange(130, 870, 1000, 64, 64);
    EXPECT_TRUE(unalignedTailRange.valid);
    EXPECT_EQ(unalignedTailRange.offset, 128u);
    EXPECT_EQ(unalignedTailRange.size, VK_WHOLE_SIZE);
    EXPECT_EQ(unalignedTailRange.resourceOffset, 2u);

    const VulkanMappedMemoryRange mapAlignedRange = MakeVulkanMappedMemoryRange(
        130, 10, 1024, 64, 256);
    EXPECT_TRUE(mapAlignedRange.valid);
    EXPECT_EQ(mapAlignedRange.offset, 0u);
    EXPECT_EQ(mapAlignedRange.size, 256u);
    EXPECT_EQ(mapAlignedRange.resourceOffset, 130u);

    EXPECT_FALSE(MakeVulkanMappedMemoryRange(1000, 1, 1000, 64, 64).valid);
    EXPECT_FALSE(MakeVulkanMappedMemoryRange(960, 41, 1000, 64, 64).valid);

    const VulkanMappedMemoryRange atomAlignedRange =
        MakeVulkanHostWriteSynchronizationRange(128, 5, 10, 1024, 64);
    EXPECT_TRUE(atomAlignedRange.valid);
    EXPECT_EQ(atomAlignedRange.offset, 128U);
    EXPECT_EQ(atomAlignedRange.size, 64U);
    EXPECT_EQ(atomAlignedRange.resourceOffset, 5U);

    const VulkanMappedMemoryRange tailSynchronizationRange =
        MakeVulkanHostWriteSynchronizationRange(960, 0, 40, 1000, 64);
    EXPECT_TRUE(tailSynchronizationRange.valid);
    EXPECT_EQ(tailSynchronizationRange.offset, 960U);
    EXPECT_EQ(tailSynchronizationRange.size, VK_WHOLE_SIZE);
    EXPECT_EQ(GetVulkanMappedMemoryRangeCoveredSize(tailSynchronizationRange, 1000),
              40U);
    EXPECT_FALSE(DoesVulkanMappedMemoryRangeCoverWholeAllocation(
        tailSynchronizationRange, 1000));

    const VulkanMappedMemoryRange fullAllocationRange =
        MakeVulkanHostWriteSynchronizationRange(0, 0, 1000, 1000, 64);
    EXPECT_TRUE(fullAllocationRange.valid);
    EXPECT_EQ(fullAllocationRange.offset, 0U);
    EXPECT_EQ(fullAllocationRange.size, VK_WHOLE_SIZE);
    EXPECT_EQ(GetVulkanMappedMemoryRangeCoveredSize(fullAllocationRange, 1000),
              1000U);
    EXPECT_TRUE(DoesVulkanMappedMemoryRangeCoverWholeAllocation(
        fullAllocationRange, 1000));
    EXPECT_FALSE(MakeVulkanHostWriteSynchronizationRange(1000, 0, 1, 1000, 64).valid);
}

TEST(VulkanValidation, HostVisibleBufferRoundTrip)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);

    auto* vulkanDevice = static_cast<VulkanDevice*>(device.get());
    const VulkanValidationMessageCounts validationBefore =
        vulkanDevice->GetValidationMessageCounts();

    const std::array<uint32, 4> sourceData = {0x1U, 0x2345U, 0x6789U, 0xABCDEFU};
    RHIBufferDesc uploadDesc;
    uploadDesc.size = sizeof(sourceData);
    uploadDesc.usage = RHIBufferUsage::CopySrc;
    uploadDesc.memoryType = RHIMemoryType::Upload;
    uploadDesc.stride = sizeof(uint32);
    uploadDesc.debugName = "HostVisibleUpload";
    RHIBufferRef upload = device->CreateBuffer(uploadDesc);
    ASSERT_NE(upload.Get(), nullptr);

    void* uploadData = upload->Map();
    ASSERT_NE(uploadData, nullptr);
    std::memcpy(uploadData, sourceData.data(), sizeof(sourceData));
    upload->Unmap();
    upload->Unmap(); // A completed persistent Map()/Unmap() pair is idempotent.

    RHIBufferDesc readbackDesc;
    readbackDesc.size = sizeof(sourceData);
    readbackDesc.usage = RHIBufferUsage::CopyDst;
    readbackDesc.memoryType = RHIMemoryType::Readback;
    readbackDesc.stride = sizeof(uint32);
    readbackDesc.debugName = "HostVisibleReadback";
    RHIBufferRef readback = device->CreateBuffer(readbackDesc);
    ASSERT_NE(readback.Get(), nullptr);

    RHICommandContextRef context =
        device->CreateCommandContext(RHICommandQueueType::Copy);
    ASSERT_NE(context.Get(), nullptr);
    context->Begin();
    context->BufferBarrier(upload.Get(),
                           RHIResourceState::Common,
                           RHIResourceState::CopySource);
    context->BufferBarrier(readback.Get(),
                           RHIResourceState::Common,
                           RHIResourceState::CopyDest);
    context->CopyBuffer(upload.Get(), readback.Get(), 0, 0, sizeof(sourceData));
    context->BufferBarrier(readback.Get(),
                           RHIResourceState::CopyDest,
                           RHIResourceState::Common);
    context->End();

    RHIFenceRef completionFence = device->CreateFence(0);
    ASSERT_NE(completionFence.Get(), nullptr);
    const uint64 completionValue =
        device->SubmitCommandContext(context.Get(), completionFence.Get());
    ASSERT_NE(completionValue, 0u);
    device->WaitForFence(completionFence.Get(), completionValue);

    const void* readbackData = readback->Map();
    ASSERT_NE(readbackData, nullptr);
    EXPECT_EQ(0, std::memcmp(readbackData, sourceData.data(), sizeof(sourceData)));
    readback->Unmap();
    readback->Unmap(); // A completed on-demand mapping must not be unmapped twice.

    device->WaitIdle();
    const VulkanValidationMessageCounts validationAfter =
        vulkanDevice->GetValidationMessageCounts();
    EXPECT_EQ(validationAfter.errors, validationBefore.errors);
    EXPECT_EQ(validationAfter.warnings, validationBefore.warnings);
}

TEST(VulkanValidation, PlacedHostVisibleBuffersShareTheirHeapMapping)
{
    RHIDeviceDesc deviceDesc;
    deviceDesc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);

    auto* vulkanDevice = static_cast<VulkanDevice*>(device.get());
    const VulkanValidationMessageCounts validationBefore =
        vulkanDevice->GetValidationMessageCounts();

    RHIBufferDesc bufferDesc;
    bufferDesc.size = 1024;
    bufferDesc.usage = RHIBufferUsage::CopySrc | RHIBufferUsage::CopyDst;
    bufferDesc.memoryType = RHIMemoryType::Upload;
    bufferDesc.stride = sizeof(uint32);
    const IRHIDevice::MemoryRequirements requirements =
        device->GetBufferMemoryRequirements(bufferDesc);
    ASSERT_NE(requirements.size, 0u);
    ASSERT_NE(requirements.alignment, 0u);

    const uint64 firstOffset = 0;
    const uint64 secondOffset =
        ((requirements.size + requirements.alignment - 1) / requirements.alignment) *
        requirements.alignment;
    ASSERT_GT(secondOffset, firstOffset);

    RHIHeapDesc uploadHeapDesc;
    uploadHeapDesc.size = secondOffset + requirements.size;
    uploadHeapDesc.type = RHIHeapType::Upload;
    uploadHeapDesc.flags = RHIHeapFlags::AllowBuffers;
    uploadHeapDesc.debugName = "PlacedUploadHeap";
    RHIHeapRef uploadHeap = device->CreateHeap(uploadHeapDesc);
    ASSERT_NE(uploadHeap.Get(), nullptr);

    RHIBufferRef firstUpload =
        device->CreatePlacedBuffer(uploadHeap.Get(), firstOffset, bufferDesc);
    RHIBufferRef secondUpload =
        device->CreatePlacedBuffer(uploadHeap.Get(), secondOffset, bufferDesc);
    ASSERT_NE(firstUpload.Get(), nullptr);
    ASSERT_NE(secondUpload.Get(), nullptr);

    auto firstUploadAccess = firstUpload->MapWriteRange(16, sizeof(uint32));
    auto secondUploadAccess = secondUpload->MapWriteRange(16, sizeof(uint32));
    ASSERT_TRUE(firstUploadAccess.IsValid());
    ASSERT_TRUE(secondUploadAccess.IsValid());
    EXPECT_NE(firstUploadAccess.GetData(), secondUploadAccess.GetData());
    EXPECT_EQ(static_cast<uint8*>(secondUploadAccess.GetData()) -
                  static_cast<uint8*>(firstUploadAccess.GetData()),
              static_cast<ptrdiff_t>(secondOffset - firstOffset));

    *static_cast<uint32*>(firstUploadAccess.GetData()) = 0x12345678U;
    *static_cast<uint32*>(secondUploadAccess.GetData()) = 0x87654321U;
    const RHIHostWriteReceipt firstUploadReceipt =
        firstUpload->CommitMappedWriteRange(std::move(firstUploadAccess));
    const RHIHostWriteReceipt secondUploadReceipt =
        secondUpload->CommitMappedWriteRange(std::move(secondUploadAccess));
    EXPECT_EQ(firstUploadReceipt.synchronization,
              RHIHostWriteSynchronization::CoherentNoExplicitSync);
    EXPECT_EQ(secondUploadReceipt.synchronization,
              RHIHostWriteSynchronization::CoherentNoExplicitSync);
    EXPECT_FALSE(firstUploadReceipt.HasSynchronizedRange());
    EXPECT_FALSE(secondUploadReceipt.HasSynchronizedRange());

    RHIHeapDesc readbackHeapDesc = uploadHeapDesc;
    readbackHeapDesc.type = RHIHeapType::Readback;
    readbackHeapDesc.debugName = "PlacedReadbackHeap";
    RHIHeapRef readbackHeap = device->CreateHeap(readbackHeapDesc);
    ASSERT_NE(readbackHeap.Get(), nullptr);

    bufferDesc.memoryType = RHIMemoryType::Readback;
    RHIBufferRef firstReadback =
        device->CreatePlacedBuffer(readbackHeap.Get(), firstOffset, bufferDesc);
    RHIBufferRef secondReadback =
        device->CreatePlacedBuffer(readbackHeap.Get(), secondOffset, bufferDesc);
    ASSERT_NE(firstReadback.Get(), nullptr);
    ASSERT_NE(secondReadback.Get(), nullptr);

    const void* firstReadbackData = firstReadback->Map();
    const void* secondReadbackData = secondReadback->Map();
    ASSERT_NE(firstReadbackData, nullptr);
    ASSERT_NE(secondReadbackData, nullptr);
    EXPECT_NE(firstReadbackData, secondReadbackData);
    EXPECT_EQ(reinterpret_cast<const uint8*>(secondReadbackData) -
                  reinterpret_cast<const uint8*>(firstReadbackData),
              static_cast<ptrdiff_t>(secondOffset - firstOffset));
    firstReadback->Unmap();
    secondReadback->Unmap();

    device->WaitIdle();
    const VulkanValidationMessageCounts validationAfter =
        vulkanDevice->GetValidationMessageCounts();
    EXPECT_EQ(validationAfter.errors, validationBefore.errors);
    EXPECT_EQ(validationAfter.warnings, validationBefore.warnings);
}

TEST(VulkanValidation, PlacedBufferRejectsMismatchedHeapAndMemoryTypes)
{
    RHIDeviceDesc deviceDesc;
    deviceDesc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);

    auto* vulkanDevice = static_cast<VulkanDevice*>(device.get());
    const VulkanValidationMessageCounts validationBefore =
        vulkanDevice->GetValidationMessageCounts();

    RHIBufferDesc bufferDesc;
    bufferDesc.size = 1024;
    bufferDesc.usage = RHIBufferUsage::CopySrc | RHIBufferUsage::CopyDst;
    bufferDesc.stride = sizeof(uint32);
    const IRHIDevice::MemoryRequirements requirements =
        device->GetBufferMemoryRequirements(bufferDesc);
    ASSERT_NE(requirements.size, 0u);

    RHIHeapDesc uploadHeapDesc;
    uploadHeapDesc.size = requirements.size;
    uploadHeapDesc.type = RHIHeapType::Upload;
    uploadHeapDesc.flags = RHIHeapFlags::AllowBuffers;
    RHIHeapRef uploadHeap = device->CreateHeap(uploadHeapDesc);
    ASSERT_NE(uploadHeap.Get(), nullptr);

    RHIHeapDesc readbackHeapDesc = uploadHeapDesc;
    readbackHeapDesc.type = RHIHeapType::Readback;
    RHIHeapRef readbackHeap = device->CreateHeap(readbackHeapDesc);
    ASSERT_NE(readbackHeap.Get(), nullptr);

    bufferDesc.memoryType = RHIMemoryType::Default;
    RHIBufferRef defaultOnUpload =
        device->CreatePlacedBuffer(uploadHeap.Get(), 0, bufferDesc);
    EXPECT_EQ(defaultOnUpload.Get(), nullptr);

    bufferDesc.memoryType = RHIMemoryType::Upload;
    RHIBufferRef uploadOnReadback =
        device->CreatePlacedBuffer(readbackHeap.Get(), 0, bufferDesc);
    EXPECT_EQ(uploadOnReadback.Get(), nullptr);

    bufferDesc.memoryType = RHIMemoryType::Readback;
    RHIBufferRef readbackOnUpload =
        device->CreatePlacedBuffer(uploadHeap.Get(), 0, bufferDesc);
    EXPECT_EQ(readbackOnUpload.Get(), nullptr);

    const VulkanValidationMessageCounts validationAfter =
        vulkanDevice->GetValidationMessageCounts();
    EXPECT_EQ(validationAfter.errors, validationBefore.errors);
    EXPECT_EQ(validationAfter.warnings, validationBefore.warnings);
}

TEST(VulkanValidation, PlacedBufferRejectsInvalidBindOffsets)
{
    RHIDeviceDesc deviceDesc;
    deviceDesc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);

    auto* vulkanDevice = static_cast<VulkanDevice*>(device.get());
    const VulkanValidationMessageCounts validationBefore =
        vulkanDevice->GetValidationMessageCounts();

    RHIBufferDesc bufferDesc;
    bufferDesc.size = 1024;
    bufferDesc.usage = RHIBufferUsage::CopySrc;
    bufferDesc.memoryType = RHIMemoryType::Upload;
    bufferDesc.stride = sizeof(uint32);
    const IRHIDevice::MemoryRequirements requirements =
        device->GetBufferMemoryRequirements(bufferDesc);
    ASSERT_NE(requirements.size, 0u);

    RHIHeapDesc heapDesc;
    heapDesc.size = requirements.size;
    heapDesc.type = RHIHeapType::Upload;
    heapDesc.flags = RHIHeapFlags::AllowBuffers;
    RHIHeapRef heap = device->CreateHeap(heapDesc);
    ASSERT_NE(heap.Get(), nullptr);

    RHIBufferRef unalignedOffset =
        device->CreatePlacedBuffer(heap.Get(), 1, bufferDesc);
    EXPECT_EQ(unalignedOffset.Get(), nullptr);

    RHIBufferRef outOfRangeOffset =
        device->CreatePlacedBuffer(heap.Get(), requirements.size, bufferDesc);
    EXPECT_EQ(outOfRangeOffset.Get(), nullptr);

    const VulkanValidationMessageCounts validationAfter =
        vulkanDevice->GetValidationMessageCounts();
    EXPECT_EQ(validationAfter.errors, validationBefore.errors);
    EXPECT_EQ(validationAfter.warnings, validationBefore.warnings);
}

TEST(VulkanValidation, HostVisibleHeapSynchronizationRejectsInvalidRange)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);

    RHIHeapDesc heapDesc;
    heapDesc.size = 1024;
    heapDesc.type = RHIHeapType::Upload;
    heapDesc.flags = RHIHeapFlags::AllowBuffers;
    RHIHeapRef heap = device->CreateHeap(heapDesc);
    ASSERT_NE(heap.Get(), nullptr);

    auto* vulkanHeap = static_cast<VulkanHeap*>(heap.Get());
    ASSERT_NE(vulkanHeap->GetMappedData(), nullptr);

    VulkanMappedMemoryRange invalidRange;
    invalidRange.offset = heapDesc.size;
    invalidRange.size = 1;
    invalidRange.valid = true;
    EXPECT_FALSE(vulkanHeap->SynchronizeMappedRange(
        invalidRange,
        VulkanHostMemorySynchronization::Flush));
}

TEST(VulkanValidation, TextureCreation)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);

    auto textureDesc = RHITextureDesc::Texture2D(512, 512, RHIFormat::RGBA8_UNORM);
    textureDesc.debugName = "TestTexture";
    auto texture = device->CreateTexture(textureDesc);
    ASSERT_NE(nullptr, texture.Get());
    EXPECT_EQ(texture->GetWidth(), 512u);
    EXPECT_EQ(texture->GetHeight(), 512u);
}

TEST(VulkanValidation, TextureCopyAspectContractFailsClosed)
{
    const VulkanTextureCopyContract colorCopy =
        ResolveVulkanTextureCopyContract(
            RHIFormat::RGBA8_UNORM,
            RHIFormat::RGBA8_UNORM);
    EXPECT_TRUE(colorCopy.IsValid());
    EXPECT_EQ(colorCopy.status, VulkanTextureCopyContractStatus::Compatible);
    EXPECT_EQ(colorCopy.aspectMask, VK_IMAGE_ASPECT_COLOR_BIT);

    const VulkanTextureCopyContract depthCopy =
        ResolveVulkanTextureCopyContract(
            RHIFormat::D32_FLOAT,
            RHIFormat::D32_FLOAT);
    EXPECT_TRUE(depthCopy.IsValid());
    EXPECT_EQ(depthCopy.status, VulkanTextureCopyContractStatus::Compatible);
    EXPECT_EQ(depthCopy.aspectMask, VK_IMAGE_ASPECT_DEPTH_BIT);

    const VulkanTextureCopyContract aspectMismatch =
        ResolveVulkanTextureCopyContract(
            RHIFormat::D32_FLOAT,
            RHIFormat::RGBA8_UNORM);
    EXPECT_FALSE(aspectMismatch.IsValid());
    EXPECT_EQ(aspectMismatch.status,
              VulkanTextureCopyContractStatus::AspectMismatch);
    EXPECT_EQ(aspectMismatch.aspectMask, 0u);

    const VulkanTextureCopyContract colorFormatMismatch =
        ResolveVulkanTextureCopyContract(
            RHIFormat::RGBA8_UNORM,
            RHIFormat::BGRA8_UNORM);
    EXPECT_FALSE(colorFormatMismatch.IsValid());
    EXPECT_EQ(colorFormatMismatch.status,
              VulkanTextureCopyContractStatus::FormatMismatch);

    const VulkanTextureCopyContract depthFormatMismatch =
        ResolveVulkanTextureCopyContract(
            RHIFormat::D16_UNORM,
            RHIFormat::D32_FLOAT);
    EXPECT_FALSE(depthFormatMismatch.IsValid());
    EXPECT_EQ(depthFormatMismatch.status,
              VulkanTextureCopyContractStatus::FormatMismatch);

    const VulkanTextureCopyContract unknownFormat =
        ResolveVulkanTextureCopyContract(
            RHIFormat::Unknown,
            RHIFormat::Unknown);
    EXPECT_FALSE(unknownFormat.IsValid());
    EXPECT_EQ(unknownFormat.status,
              VulkanTextureCopyContractStatus::UnknownFormat);

    const VulkanTextureCopyContract depthStencilCopy =
        ResolveVulkanTextureCopyContract(
            RHIFormat::D24_UNORM_S8_UINT,
            RHIFormat::D24_UNORM_S8_UINT);
    EXPECT_FALSE(depthStencilCopy.IsValid());
    EXPECT_EQ(depthStencilCopy.status,
              VulkanTextureCopyContractStatus::UnsupportedStencilAspect);
}

TEST(VulkanValidation, RenderTargetTexture)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);

    auto textureDesc = RHITextureDesc::RenderTarget(1920, 1080, RHIFormat::RGBA16_FLOAT);
    textureDesc.debugName = "TestRenderTarget";
    auto texture = device->CreateTexture(textureDesc);
    ASSERT_NE(nullptr, texture.Get());
    EXPECT_TRUE(HasFlag(texture->GetUsage(), RHITextureUsage::RenderTarget));
}

TEST(VulkanValidation, DepthStencilTexture)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);

    auto textureDesc = RHITextureDesc::DepthStencil(1920, 1080, RHIFormat::D24_UNORM_S8_UINT);
    textureDesc.debugName = "TestDepthStencil";
    auto texture = device->CreateTexture(textureDesc);
    ASSERT_NE(nullptr, texture.Get());
    EXPECT_TRUE(HasFlag(texture->GetUsage(), RHITextureUsage::DepthStencil));
}

TEST(VulkanValidation, TextureView)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);

    auto textureDesc = RHITextureDesc::Texture2D(256, 256, RHIFormat::RGBA8_UNORM);
    auto texture = device->CreateTexture(textureDesc);
    ASSERT_NE(nullptr, texture.Get());

    RHITextureViewDesc viewDesc;
    viewDesc.format = RHIFormat::RGBA8_UNORM;
    auto view = device->CreateTextureView(texture.Get(), viewDesc);
    ASSERT_NE(nullptr, view.Get());
}

TEST(VulkanValidation, TextureViewRolesAreExplicit)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);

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
}

TEST(VulkanValidation, Sampler)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);

    RHISamplerDesc samplerDesc;
    samplerDesc.magFilter = RHIFilterMode::Linear;
    samplerDesc.minFilter = RHIFilterMode::Linear;
    samplerDesc.debugName = "TestSampler";

    auto sampler = device->CreateSampler(samplerDesc);
    ASSERT_NE(nullptr, sampler.Get());
}

TEST(VulkanValidation, RenderGraphConstantRangesUseDistinctNonDynamicBindings)
{
    RVX::Test::RunRenderGraphConstantRangesNative(RHIBackendType::Vulkan);
}

TEST(VulkanValidation, CommandContext)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);

    auto ctx = device->CreateCommandContext(RHICommandQueueType::Graphics);
    ASSERT_NE(nullptr, ctx.Get());

    ctx->Begin();
    ctx->End();

    device->SubmitCommandContext(ctx.Get(), nullptr);
    device->WaitIdle();
}

TEST(VulkanValidation, GraphicsTimestampsResolveAfterExactFenceCompletion)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);

    const RHICapabilities& caps = device->GetCapabilities();
    EXPECT_FALSE(caps.supportsOcclusionQueries);
    EXPECT_FALSE(caps.supportsPipelineStatisticsQueries);
    ASSERT_TRUE(ValidateRHICapabilities(caps));

    RHIQueryPoolDesc queryDesc;
    queryDesc.type = RHIQueryType::Timestamp;
    queryDesc.queueType = RHICommandQueueType::Graphics;
    queryDesc.count = 2;
    queryDesc.debugName = "VulkanGraphicsTimestamps";
    EXPECT_TRUE(ValidateRHIQueryPoolDesc(queryDesc));
    if (!caps.supportsTimestampQueries)
    {
        EXPECT_EQ(caps.timestampFrequency, 0u);
        EXPECT_EQ(device->CreateQueryPool(queryDesc).Get(), nullptr);
        return;
    }

    auto* vulkanDevice = dynamic_cast<VulkanDevice*>(device.get());
    ASSERT_NE(vulkanDevice, nullptr);
    uint32 queueFamilyCount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(vulkanDevice->GetPhysicalDevice(),
        &queueFamilyCount, nullptr);
    std::vector<VkQueueFamilyProperties> families(queueFamilyCount);
    vkGetPhysicalDeviceQueueFamilyProperties(vulkanDevice->GetPhysicalDevice(),
        &queueFamilyCount, families.data());
    ASSERT_LT(vulkanDevice->GetGraphicsQueueFamily(), queueFamilyCount);

    auto pool = device->CreateQueryPool(queryDesc);
    ASSERT_NE(pool.Get(), nullptr);
    EXPECT_EQ(pool->GetTimestampFrequency(), caps.timestampFrequency);
    EXPECT_GT(pool->GetTimestampFrequency(), 0u);
    EXPECT_EQ(pool->GetTimestampValidBits(),
        families[vulkanDevice->GetGraphicsQueueFamily()].timestampValidBits);

    RHIBufferDesc readbackDesc;
    readbackDesc.size = 2 * sizeof(uint64);
    readbackDesc.usage = RHIBufferUsage::CopyDst;
    readbackDesc.memoryType = RHIMemoryType::Readback;
    readbackDesc.debugName = "VulkanTimestampReadback";
    auto readback = device->CreateBuffer(readbackDesc);
    auto commands = device->CreateCommandContext(RHICommandQueueType::Graphics);
    auto terminal = device->CreateCommandContext(RHICommandQueueType::Graphics);
    auto fence = device->CreateFence(0);
    ASSERT_NE(readback.Get(), nullptr);
    ASSERT_NE(commands.Get(), nullptr);
    ASSERT_NE(terminal.Get(), nullptr);
    ASSERT_NE(fence.Get(), nullptr);

    const auto validationBefore = vulkanDevice->GetValidationMessageCounts();
    // A resolve recorded in a separate context is allowed, but without
    // submitted reset/write work its WAIT flag must never reach Vulkan.
    terminal->Begin();
    ASSERT_TRUE(terminal->TryResolveQueries(pool.Get(), 0, 2, readback.Get(), 0));
    terminal->End();
    EXPECT_EQ(device->SubmitCommandContext(terminal.Get(), fence.Get()), 0u);

    for (int frame = 0; frame < 2; ++frame)
    {
        commands->Begin();
        ASSERT_TRUE(commands->TryResetQueries(pool.Get(), 0, 2));
        ASSERT_TRUE(commands->TryWriteTimestamp(pool.Get(), 0));
        commands->End();
        terminal->Begin();
        ASSERT_TRUE(terminal->TryWriteTimestamp(pool.Get(), 1));
        ASSERT_TRUE(terminal->TryResolveQueries(pool.Get(), 0, 2, readback.Get(), 0));
        terminal->End();
        RHIQueueSubmissionPlan plan;
        plan.batches.push_back({.queueType = RHICommandQueueType::Graphics,
                                .contexts = {commands.Get()}});
        plan.batches.push_back({.queueType = RHICommandQueueType::Graphics,
                                .contexts = {terminal.Get()},
                                .prerequisiteBatchIndices = {0u}});
        plan.terminalGraphicsBatchIndex = 1;
        const uint64 completion = device->SubmitQueuePlan(plan, fence.Get());
        ASSERT_GT(completion, 0u);
        device->WaitForFence(fence.Get(), completion);

        const auto* mapped = static_cast<const uint64*>(readback->Map());
        ASSERT_NE(mapped, nullptr);
        const uint64 ticks = CalculateRHITimestampElapsedDelta(
            mapped[0], mapped[1], pool->GetTimestampValidBits());
        EXPECT_GT(ticks, 0u);
        EXPECT_LT(ticks, caps.timestampFrequency);
        readback->Unmap();
    }
    const auto validationAfter = vulkanDevice->GetValidationMessageCounts();
    EXPECT_EQ(validationBefore.errors, validationAfter.errors);
    EXPECT_EQ(validationBefore.warnings, validationAfter.warnings);
}

TEST(VulkanValidation, SynchronizationCapabilities)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);

    const RHICapabilities& caps = device->GetCapabilities();
    EXPECT_TRUE(caps.supportsHostFenceSignal);
    EXPECT_TRUE(caps.supportsDefaultQueueFenceSignal);
    EXPECT_TRUE(caps.supportsExplicitQueueFenceSignal);
    EXPECT_FALSE(caps.supportsQueueFenceWait);
    EXPECT_TRUE(caps.supportsMultiQueueBatchSubmit);
    EXPECT_TRUE(caps.supportsQueueSubmissionPlan);
    EXPECT_FALSE(caps.emulatesQueueFences);
    EXPECT_EQ(caps.queueTopology.completionMode, RHIQueueCompletionMode::NativeTimeline);
    EXPECT_TRUE(ValidateRHICapabilities(caps));

    auto* vulkanDevice = dynamic_cast<VulkanDevice*>(device.get());
    ASSERT_NE(vulkanDevice, nullptr);
    const auto sameQueue = [](uint32 leftFamily,
                              VkQueue leftQueue,
                              uint32 rightFamily,
                              VkQueue rightQueue)
    {
        return leftFamily == rightFamily && leftQueue == rightQueue;
    };
    const bool computeAliasesGraphics = sameQueue(
        vulkanDevice->GetGraphicsQueueFamily(), vulkanDevice->GetGraphicsQueue(),
        vulkanDevice->GetComputeQueueFamily(), vulkanDevice->GetComputeQueue());
    const bool copyAliasesGraphics = sameQueue(
        vulkanDevice->GetGraphicsQueueFamily(), vulkanDevice->GetGraphicsQueue(),
        vulkanDevice->GetTransferQueueFamily(), vulkanDevice->GetTransferQueue());
    const bool copyAliasesCompute = sameQueue(
        vulkanDevice->GetComputeQueueFamily(), vulkanDevice->GetComputeQueue(),
        vulkanDevice->GetTransferQueueFamily(), vulkanDevice->GetTransferQueue());

    const GPUQueueDomain expectedCompute = computeAliasesGraphics
        ? GPUQueueDomain::Graphics
        : GPUQueueDomain::Compute;
    const GPUQueueDomain expectedCopy = copyAliasesGraphics
        ? GPUQueueDomain::Graphics
        : (copyAliasesCompute ? expectedCompute : GPUQueueDomain::Copy);
    EXPECT_EQ(caps.queueTopology.logicalQueueDomains[0], GPUQueueDomain::Graphics);
    EXPECT_EQ(caps.queueTopology.logicalQueueDomains[1], expectedCompute);
    EXPECT_EQ(caps.queueTopology.logicalQueueDomains[2], expectedCopy);
    uint8 expectedActiveDomainCount = 1;
    if (expectedCompute != GPUQueueDomain::Graphics)
    {
        ++expectedActiveDomainCount;
    }
    if (expectedCopy != GPUQueueDomain::Graphics &&
        expectedCopy != expectedCompute)
    {
        ++expectedActiveDomainCount;
    }
    EXPECT_EQ(caps.queueTopology.activeDomainCount,
              expectedActiveDomainCount);
    EXPECT_EQ(caps.supportsAsyncCompute, !computeAliasesGraphics);
}

TEST(VulkanValidation, QueueSubmissionPlanExecutesCopyComputeGraphicsDag)
{
    RHIDeviceDesc deviceDesc;
    deviceDesc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);
    ASSERT_TRUE(device->GetCapabilities().supportsQueueSubmissionPlan);

    auto* vulkanDevice = static_cast<VulkanDevice*>(device.get());
    const VulkanValidationMessageCounts validationBefore =
        vulkanDevice->GetValidationMessageCounts();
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

    const VulkanValidationMessageCounts validationAfter =
        vulkanDevice->GetValidationMessageCounts();
    EXPECT_EQ(validationAfter.errors, validationBefore.errors);
    EXPECT_EQ(validationAfter.warnings, validationBefore.warnings);
}

TEST(VulkanValidation,
     RenderGraphExportReleasesUntouchedComputeOwnedBufferRanges)
{
    RHIDeviceDesc deviceDesc;
    deviceDesc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);
    ASSERT_TRUE(device->GetCapabilities().supportsQueueSubmissionPlan);

    auto* vulkanDevice = static_cast<VulkanDevice*>(device.get());
    if (!CanRunOptionalDedicatedComputeQualification(
            *vulkanDevice,
            device->GetCapabilities()))
    {
        return;
    }
    const VulkanValidationMessageCounts validationBefore =
        vulkanDevice->GetValidationMessageCounts();

    constexpr uint64 bufferSize = 384;
    constexpr uint64 dirtyOffset = 96;
    constexpr uint64 dirtySize = 192;
    RHIBufferDesc bufferDesc;
    bufferDesc.size = bufferSize;
    bufferDesc.usage = RHIBufferUsage::CopyDst |
                       RHIBufferUsage::Structured;
    bufferDesc.memoryType = RHIMemoryType::Default;
    bufferDesc.stride = sizeof(uint32);
    bufferDesc.debugName = "VulkanExternalRangeExport";
    RHIBufferRef buffer = device->CreateBuffer(bufferDesc);
    ASSERT_NE(buffer.Get(), nullptr);

    const RHIAccessSnapshot undefinedCompute = MakeRHIAccessSnapshot(
        RHIResourceState::Undefined,
        RHIShaderStage::None,
        GPUQueueDomain::Compute,
        RHIContentValidity::Invalid);
    const RHIAccessSnapshot computeRead = MakeRHIAccessSnapshot(
        RHIResourceState::ShaderResource,
        RHIShaderStage::Compute,
        GPUQueueDomain::Compute,
        RHIContentValidity::Valid);
    RHICommandContextRef establishOwner =
        device->CreateCommandContext(RHICommandQueueType::Compute);
    ASSERT_NE(establishOwner.Get(), nullptr);
    establishOwner->Begin();
    establishOwner->BufferBarrier(MakeRHIBufferBarrier(
        buffer.Get(),
        undefinedCompute,
        computeRead,
        0,
        RVX_WHOLE_SIZE,
        RHIDiscardIntent::Discard));
    establishOwner->End();
    RHIFenceRef establishFence = device->CreateFence(0);
    ASSERT_NE(establishFence.Get(), nullptr);
    const uint64 establishValue =
        device->SubmitCommandContext(establishOwner.Get(),
                                     establishFence.Get());
    ASSERT_NE(establishValue, 0u);
    device->WaitForFence(establishFence.Get(), establishValue);

    RenderGraph graph;
    RenderGraphValidationAccess::SetDevice(graph, device.get());
    ASSERT_TRUE(RenderGraphValidationAccess::SetQueueExecutionMode(graph,
        RenderGraph::QueueExecutionMode::MultiQueue));
    const RGBufferHandle resource = RenderGraphValidationAccess::ImportBuffer(graph,
        buffer.Get(), RHIBufferAccessSnapshot{computeRead, {}});
    struct Data
    {
        RGBufferHandle buffer;
    };
    graph.AddPass<Data>(
        "VulkanPartialCopyUpdate",
        RenderGraphPassType::Copy,
        [resource](RenderGraphBuilder& builder, Data& data)
        {
            data.buffer = builder.Write(
                resource.Range(dirtyOffset, dirtySize),
                RHIResourceState::CopyDest);
        },
        [](const Data&, RHICommandContext&) {});
    graph.SetExportAccess(
        resource,
        MakeRHIAccessSnapshot(
            RHIResourceState::ShaderResource,
            RHIShaderStage::AllGraphics,
            GPUQueueDomain::Graphics,
            RHIContentValidity::Valid));
    RenderGraphValidationAccess::Compile(graph);
    ASSERT_TRUE(graph.GetCompileStats().compileValid);

    RenderGraph::RecordedQueueSubmission recorded;
    ASSERT_TRUE(RenderGraphValidationAccess::RecordQueueSubmission(
        graph,
        recorded));
    ASSERT_TRUE(ValidateRHIQueueSubmissionPlan(recorded.plan));
    RHIFenceRef terminalFence = device->CreateFence(0);
    ASSERT_NE(terminalFence.Get(), nullptr);
    const uint64 terminalValue =
        device->SubmitQueuePlan(recorded.plan, terminalFence.Get());
    ASSERT_NE(terminalValue, 0u);
    device->WaitForFence(terminalFence.Get(), terminalValue);
    device->WaitIdle();

    const VulkanValidationMessageCounts validationAfter =
        vulkanDevice->GetValidationMessageCounts();
    EXPECT_EQ(validationAfter.errors, validationBefore.errors);
    EXPECT_EQ(validationAfter.warnings, validationBefore.warnings);
}

TEST(VulkanValidation, UploadGatewayTransfersCopyOwnershipToGraphics)
{
    RHIDeviceDesc deviceDesc;
    deviceDesc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);

    auto* vulkanDevice = static_cast<VulkanDevice*>(device.get());
    const VulkanValidationMessageCounts messagesBefore =
        vulkanDevice->GetValidationMessageCounts();

    GPUUploadService uploadService;
    uploadService.Initialize(device.get());
    ASSERT_TRUE(uploadService.IsInitialized());

    const std::array<uint32, 4> source = {1, 2, 3, 4};
    GPUUploadBufferDesc desc;
    desc.size = sizeof(source);
    desc.usage = RHIBufferUsage::Vertex;
    desc.stride = sizeof(uint32);
    desc.debugName = "VulkanCopyOwnershipUpload";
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
    const VulkanValidationMessageCounts messagesAfter =
        vulkanDevice->GetValidationMessageCounts();
    EXPECT_EQ(messagesAfter.errors, messagesBefore.errors);
    EXPECT_EQ(messagesAfter.warnings, messagesBefore.warnings);
}

TEST(VulkanValidation, PairedBufferOwnershipTransferComputeToGraphics)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);

    auto* vulkanDevice = dynamic_cast<VulkanDevice*>(device.get());
    ASSERT_NE(vulkanDevice, nullptr);
    if (!CanRunOptionalDedicatedComputeQualification(
            *vulkanDevice,
            device->GetCapabilities()))
    {
        return;
    }

    const VulkanValidationMessageCounts validationBefore =
        vulkanDevice->GetValidationMessageCounts();

    std::array<uint32, 64> sourceData{};
    for (uint32 index = 0; index < sourceData.size(); ++index)
    {
        sourceData[index] = index + 1U;
    }
    RHIBufferRef source = CreateVulkanUploadBuffer(
        *device,
        RHIBufferUsage::CopySrc,
        sizeof(uint32),
        sourceData.data(),
        sizeof(sourceData),
        "QueueOwnershipSource");
    ASSERT_NE(source.Get(), nullptr);

    RHIBufferDesc destinationDesc;
    destinationDesc.size = sizeof(sourceData);
    destinationDesc.usage = RHIBufferUsage::CopyDst |
                            RHIBufferUsage::CopySrc |
                            RHIBufferUsage::Structured;
    destinationDesc.memoryType = RHIMemoryType::Default;
    destinationDesc.stride = sizeof(uint32);
    destinationDesc.debugName = "QueueOwnershipDestination";
    RHIBufferRef destination = device->CreateBuffer(destinationDesc);
    ASSERT_NE(destination.Get(), nullptr);

    const RHIAccessSnapshot computeCommon = MakeRHIAccessSnapshot(
        RHIResourceState::Common,
        RHIShaderStage::Compute,
        GPUQueueDomain::Compute,
        RHIContentValidity::Valid);
    const RHIAccessSnapshot computeCopyDestination = MakeRHIAccessSnapshot(
        RHIResourceState::CopyDest,
        RHIShaderStage::None,
        GPUQueueDomain::Compute,
        RHIContentValidity::Valid);
    const RHIAccessSnapshot graphicsCopySource = MakeRHIAccessSnapshot(
        RHIResourceState::CopySource,
        RHIShaderStage::None,
        GPUQueueDomain::Graphics,
        RHIContentValidity::Valid);
    const RHIBufferBarrier ownershipTransfer = MakeRHIBufferBarrier(
        destination.Get(),
        computeCopyDestination,
        graphicsCopySource);
    ASSERT_TRUE(HasDependencyKind(ownershipTransfer.dependencyKind,
                                  RHIDependencyKind::Ownership));

    RHICommandContextRef computeContext =
        device->CreateCommandContext(RHICommandQueueType::Compute);
    RHICommandContextRef graphicsContext =
        device->CreateCommandContext(RHICommandQueueType::Graphics);
    ASSERT_NE(computeContext.Get(), nullptr);
    ASSERT_NE(graphicsContext.Get(), nullptr);

    computeContext->Begin();
    computeContext->BufferBarrier(destination.Get(),
                                  computeCommon,
                                  computeCopyDestination);
    computeContext->CopyBuffer(source.Get(),
                               destination.Get(),
                               0,
                               0,
                               sizeof(sourceData));
    computeContext->BufferBarrier(ownershipTransfer);
    computeContext->End();

    graphicsContext->Begin();
    graphicsContext->BufferBarrier(ownershipTransfer);
    graphicsContext->End();

    RHIFenceRef completionFence = device->CreateFence(0);
    ASSERT_NE(completionFence.Get(), nullptr);
    std::array<RHICommandContext*, 2> contexts = {
        computeContext.Get(),
        graphicsContext.Get(),
    };
    const uint64 completionValue =
        device->SubmitCommandContexts(contexts, completionFence.Get());
    ASSERT_NE(completionValue, 0u);
    device->WaitForFence(completionFence.Get(), completionValue);
    device->WaitIdle();

    const VulkanValidationMessageCounts validationAfter =
        vulkanDevice->GetValidationMessageCounts();
    EXPECT_EQ(validationAfter.errors, validationBefore.errors);
    EXPECT_EQ(validationAfter.warnings, validationBefore.warnings);
}

TEST(VulkanValidation, DescriptorAndBarrierCapabilities)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);

    const RHICapabilities& caps = device->GetCapabilities();
    EXPECT_TRUE(caps.supportsDescriptorSets);
    EXPECT_TRUE(caps.supportsDynamicDescriptorOffsets);
    EXPECT_GE(caps.maxDescriptorSets, 4u);
    EXPECT_TRUE(caps.supportsExplicitResourceBarriers);
    EXPECT_TRUE(caps.supportsBufferRangeBarriers);
    EXPECT_FALSE(caps.emulatesResourceBarriers);
    EXPECT_FALSE(caps.supportsSplitBarrier);
}

TEST(VulkanValidation, DescriptorValidationRejectsInvalidInputs)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);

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

    auto* vulkanDevice = static_cast<VulkanDevice*>(device.get());
    const VulkanValidationMessageCounts validationBefore =
        vulkanDevice->GetValidationMessageCounts();

    RHIDescriptorSetDesc zeroRangeSetDesc;
    zeroRangeSetDesc.SetLayout(layout.Get()).BindBuffer(0, buffer.Get(), 0, 0);
    EXPECT_EQ(device->CreateDescriptorSet(zeroRangeSetDesc).Get(), nullptr);

    RHIDescriptorSetDesc offsetPastEndSetDesc;
    offsetPastEndSetDesc.SetLayout(layout.Get()).BindBuffer(0, buffer.Get(), 256);
    EXPECT_EQ(device->CreateDescriptorSet(offsetPastEndSetDesc).Get(), nullptr);

    RHIDescriptorSetDesc rangePastEndSetDesc;
    rangePastEndSetDesc.SetLayout(layout.Get()).BindBuffer(0, buffer.Get(), 128, 129);
    EXPECT_EQ(device->CreateDescriptorSet(rangePastEndSetDesc).Get(), nullptr);

    const VulkanValidationMessageCounts validationAfter =
        vulkanDevice->GetValidationMessageCounts();
    EXPECT_EQ(validationAfter.errors, validationBefore.errors);
    EXPECT_EQ(validationAfter.warnings, validationBefore.warnings);

    RHIDescriptorBinding unknownBinding;
    unknownBinding.binding = 99;
    EXPECT_FALSE(set->Update(std::vector<RHIDescriptorBinding>{unknownBinding}));

    RHIDescriptorBinding nullBufferBinding;
    nullBufferBinding.binding = 0;
    EXPECT_FALSE(set->Update(std::vector<RHIDescriptorBinding>{nullBufferBinding}));
}

TEST(VulkanValidation, SubmitReturnsMonotonicFenceValues)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);

    auto fence = device->CreateFence(0);
    ASSERT_NE(nullptr, fence.Get());

    auto firstContext = device->CreateCommandContext(RHICommandQueueType::Compute);
    ASSERT_NE(nullptr, firstContext.Get());
    firstContext->Begin();
    firstContext->End();
    uint64 firstValue = device->SubmitCommandContext(firstContext.Get(), fence.Get());

    auto secondContext = device->CreateCommandContext(RHICommandQueueType::Compute);
    ASSERT_NE(nullptr, secondContext.Get());
    secondContext->Begin();
    secondContext->End();
    uint64 secondValue = device->SubmitCommandContext(secondContext.Get(), fence.Get());

    EXPECT_NE(firstValue, 0u);
    EXPECT_GT(secondValue, firstValue);

    device->WaitForFence(fence.Get(), secondValue);
    EXPECT_GE(fence->GetCompletedValue(), secondValue);
}

TEST(VulkanValidation, BarrierNoWorkInputsAreSafe)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);

    auto ctx = device->CreateCommandContext(RHICommandQueueType::Compute);
    ASSERT_NE(nullptr, ctx.Get());
    ctx->Begin();

    ctx->BufferBarrier({nullptr, RHIResourceState::Common, RHIResourceState::CopyDest});
    ctx->TextureBarrier({nullptr, RHIResourceState::Common, RHIResourceState::ShaderResource});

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
    GPUQueueDomain computeDomain = GPUQueueDomain::Graphics;
    TryGetGPUQueueDomain(device->GetCapabilities().queueTopology,
                         RHICommandQueueType::Compute,
                         computeDomain);
    const RHIAccessSnapshot unorderedAccess = MakeRHIAccessSnapshot(
        RHIResourceState::UnorderedAccess,
        RHIShaderStage::Compute,
        computeDomain,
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

TEST(VulkanValidation, BarrierBatching)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);

    // Create multiple textures
    std::vector<RHITextureRef> textures;
    for (int i = 0; i < 5; ++i)
    {
        auto desc = RHITextureDesc::RenderTarget(256, 256, RHIFormat::RGBA8_UNORM);
        desc.debugName = "BarrierTestTexture";
        textures.push_back(device->CreateTexture(desc));
        ASSERT_NE(nullptr, textures.back().Get());
    }

    auto ctx = device->CreateCommandContext(RHICommandQueueType::Graphics);
    ctx->Begin();

    // Issue multiple barriers - should be batched internally
    for (auto& tex : textures)
    {
        ctx->TextureBarrier({tex.Get(), RHIResourceState::Undefined, RHIResourceState::RenderTarget});
    }

    // More barriers
    for (auto& tex : textures)
    {
        ctx->TextureBarrier({tex.Get(), RHIResourceState::RenderTarget, RHIResourceState::ShaderResource});
    }

    ctx->End();

    device->SubmitCommandContext(ctx.Get(), nullptr);
    device->WaitIdle();
}

TEST(VulkanValidation, Fence)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);

    auto fence = device->CreateFence(0);
    ASSERT_NE(nullptr, fence.Get());
    EXPECT_EQ(fence->GetCompletedValue(), 0u);

    fence->Signal(1);
    fence->Wait(1);
    EXPECT_TRUE(fence->GetCompletedValue() >= 1u);
}

TEST(VulkanValidation, Heap)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);

    RHIHeapDesc heapDesc;
    heapDesc.size = 64 * 1024 * 1024;
    heapDesc.type = RHIHeapType::Default;
    heapDesc.flags = RHIHeapFlags::AllowRenderTargets;
    heapDesc.debugName = "TestHeap";

    auto heap = device->CreateHeap(heapDesc);
    ASSERT_NE(nullptr, heap.Get());
    EXPECT_EQ(heap->GetSize(), 64u * 1024u * 1024u);
}

TEST(VulkanValidation, PlacedTexture)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);

    RHIHeapDesc heapDesc;
    heapDesc.size = 64 * 1024 * 1024;
    heapDesc.type = RHIHeapType::Default;
    heapDesc.flags = RHIHeapFlags::AllowRenderTargets;

    auto heap = device->CreateHeap(heapDesc);
    ASSERT_NE(nullptr, heap.Get());

    auto textureDesc = RHITextureDesc::RenderTarget(1024, 1024, RHIFormat::RGBA16_FLOAT);
    textureDesc.debugName = "PlacedRenderTarget";

    auto memReq = device->GetTextureMemoryRequirements(textureDesc);
    EXPECT_TRUE(memReq.size > 0);

    auto texture = device->CreatePlacedTexture(heap.Get(), 0, textureDesc);
    ASSERT_NE(nullptr, texture.Get());
}

TEST(VulkanValidation, PlacedBuffer)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);

    RHIHeapDesc heapDesc;
    heapDesc.size = 16 * 1024 * 1024;
    heapDesc.type = RHIHeapType::Default;
    heapDesc.flags = RHIHeapFlags::AllowBuffers;

    auto heap = device->CreateHeap(heapDesc);
    ASSERT_NE(nullptr, heap.Get());

    RHIBufferDesc bufferDesc;
    bufferDesc.size = 1024 * 1024;
    bufferDesc.usage = RHIBufferUsage::UnorderedAccess | RHIBufferUsage::Structured;
    bufferDesc.memoryType = RHIMemoryType::Default;
    bufferDesc.stride = 16;
    bufferDesc.debugName = "PlacedStructuredBuffer";

    auto buffer = device->CreatePlacedBuffer(heap.Get(), 0, bufferDesc);
    ASSERT_NE(nullptr, buffer.Get());
    EXPECT_EQ(buffer->GetSize(), 1024u * 1024u);
}

TEST(VulkanValidation, ComputeContext)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);

    auto ctx = device->CreateCommandContext(RHICommandQueueType::Compute);
    ASSERT_NE(nullptr, ctx.Get());

    ctx->Begin();
    ctx->End();

    device->SubmitCommandContext(ctx.Get(), nullptr);
    device->WaitIdle();
}

TEST(VulkanValidation, CopyContext)
{
    RHIDeviceDesc deviceDesc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Vulkan, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);

    auto ctx = device->CreateCommandContext(RHICommandQueueType::Copy);
    ASSERT_NE(nullptr, ctx.Get());

    ctx->Begin();
    ctx->End();

    device->SubmitCommandContext(ctx.Get(), nullptr);
    device->WaitIdle();
}
