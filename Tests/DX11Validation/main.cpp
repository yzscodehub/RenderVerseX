#include "Core/Core.h"
#include "RHI/RHI.h"
#include "RHI_BackendFactory/RHIBackendFactory.h"
#include "Common/GpuTestUtils.h"
#include "ShaderCompiler/ShaderCompiler.h"
#include "DX11BindingRemapper.h"
#include "DX11Device.h"
#include "DX11Resources.h"

#include <gtest/gtest.h>

#include <array>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

using namespace RVX;

// =============================================================================
// DX11 Validation Tests
// =============================================================================

TEST(DX11Validation, DeviceCreation)
{
    RHIDeviceDesc desc;
    desc.enableDebugLayer = true;

    auto device = CreateRHIDevice(RHIBackendType::DX11, desc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX11);
    EXPECT_EQ(device->GetBackendType(), RHIBackendType::DX11);
}

TEST(DX11Validation, Capabilities)
{
    RHIDeviceDesc deviceDesc;
    auto device = CreateRHIDevice(RHIBackendType::DX11, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX11);

    const auto& caps = device->GetCapabilities();

    // DX11 should NOT support bindless or raytracing
    EXPECT_FALSE(caps.supportsBindless);
    EXPECT_FALSE(caps.supportsRaytracing);

    // Should have an adapter name
    EXPECT_FALSE(caps.adapterName.empty());

    RVX_CORE_INFO("DX11 Adapter: {}", caps.adapterName);
}

TEST(DX11Validation, RepairSurfaceRetainedBackBufferPreservesOldGeneration)
{
    RHIDeviceDesc deviceDesc;
    auto device = CreateRHIDevice(RHIBackendType::DX11, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX11);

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

    // DXGI cannot resize while this intrusive reference still owns its
    // native resource. The ordinary failure must leave the device healthy.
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

TEST(DX11Validation, IndependentFloatBlendCapabilitiesMatchNativeQueries)
{
    RHIDeviceDesc deviceDesc;
    auto device = CreateRHIDevice(RHIBackendType::DX11, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX11);
    auto* dx11Device = dynamic_cast<DX11Device*>(device.get());
    ASSERT_NE(dx11Device, nullptr);

    const RHICapabilities& capabilities = device->GetCapabilities();
    EXPECT_TRUE(capabilities.supportsIndependentColorAttachmentBlend);

    constexpr std::array<std::pair<RHIFormat, DXGI_FORMAT>, 2> formats = {{
        {RHIFormat::R16_FLOAT, DXGI_FORMAT_R16_FLOAT},
        {RHIFormat::RGBA16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT},
    }};
    for (const auto& [format, nativeFormat] : formats)
    {
        UINT nativeSupport = 0;
        ASSERT_TRUE(SUCCEEDED(dx11Device->GetD3DDevice()->CheckFormatSupport(
            nativeFormat, &nativeSupport)));
        EXPECT_EQ(
            capabilities.SupportsColorAttachment(format),
            (nativeSupport & D3D11_FORMAT_SUPPORT_RENDER_TARGET) != 0);
        EXPECT_EQ(
            capabilities.SupportsColorAttachmentBlend(format),
            (nativeSupport & D3D11_FORMAT_SUPPORT_RENDER_TARGET) != 0 &&
                (nativeSupport & D3D11_FORMAT_SUPPORT_BLENDABLE) != 0);
    }
}

TEST(DX11Validation, BufferCreation)
{
    RHIDeviceDesc deviceDesc;
    auto device = CreateRHIDevice(RHIBackendType::DX11, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX11);

    RHIBufferDesc bufferDesc;
    bufferDesc.size = 1024;
    bufferDesc.usage = RHIBufferUsage::Vertex;
    bufferDesc.memoryType = RHIMemoryType::Default;
    bufferDesc.debugName = "TestVertexBuffer";

    auto buffer = device->CreateBuffer(bufferDesc);
    ASSERT_NE(nullptr, buffer.Get());
    EXPECT_EQ(buffer->GetSize(), 1024u);
}

TEST(DX11Validation, VertexBufferCreationAllowsInputAssemblerStride)
{
    RHIDeviceDesc deviceDesc;
    auto device = CreateRHIDevice(RHIBackendType::DX11, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX11);

    RHIBufferDesc bufferDesc;
    bufferDesc.size = 36;
    bufferDesc.usage = RHIBufferUsage::Vertex;
    bufferDesc.memoryType = RHIMemoryType::Default;
    bufferDesc.stride = 12;
    bufferDesc.debugName = "TestVertexBufferWithStride";

    auto buffer = device->CreateBuffer(bufferDesc);
    ASSERT_NE(nullptr, buffer.Get());
    EXPECT_EQ(buffer->GetStride(), 12u);
}

TEST(DX11Validation, RegisterSpaceShaderIsRuntimeCompatible)
{
    RHIDeviceDesc deviceDesc;
    auto device = CreateRHIDevice(RHIBackendType::DX11, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX11);

    const char* source = R"(
cbuffer Camera : register(b0, space0)
{
    float4x4 gViewProjection;
};

struct VSInput
{
    float3 position : POSITION;
};

struct VSOutput
{
    float4 position : SV_POSITION;
};

VSOutput main(VSInput input)
{
    VSOutput output;
    output.position = mul(gViewProjection, float4(input.position, 1.0));
    return output;
}
)";

    auto compiler = CreateShaderCompiler();
    ASSERT_NE(nullptr, compiler);

    ShaderCompileOptions options;
    options.stage = RHIShaderStage::Vertex;
    options.entryPoint = "main";
    options.sourceCode = source;
    options.sourcePath = "DX11RegisterSpaceRuntimeTest.hlsl";
    options.targetBackend = RHIBackendType::DX11;
    options.enableOptimization = false;

    ShaderCompileResult result = compiler->Compile(options);
    ASSERT_TRUE(result.success) << result.errorMessage;
    ASSERT_FALSE(result.bytecode.empty());

    RHIShaderDesc shaderDesc;
    shaderDesc.stage = RHIShaderStage::Vertex;
    shaderDesc.bytecode = result.bytecode.data();
    shaderDesc.bytecodeSize = result.bytecode.size();
    shaderDesc.debugName = "DX11RegisterSpaceRuntimeShader";

    auto shader = device->CreateShader(shaderDesc);
    ASSERT_NE(nullptr, shader.Get());
}

TEST(DX11Validation, SSRResolveShaderIsRuntimeCompatible)
{
    RHIDeviceDesc desc;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX11, desc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX11);
    const auto root = std::filesystem::path(__FILE__).parent_path().parent_path().parent_path();
    const auto path = root / "Source" / "Runtime" / "Render" / "Shaders" /
        "Reflection" / "HiZScreenSpaceReflection.hlsl";
    std::ifstream file(path);
    ASSERT_TRUE(file.is_open()) << path.string();
    const std::string source{std::istreambuf_iterator<char>(file), {}};
    const std::string sourcePath = path.string();

    auto compiler = CreateShaderCompiler();
    ASSERT_TRUE(compiler);
    ShaderCompileOptions options;
    options.stage = RHIShaderStage::Pixel;
    options.entryPoint = "PSResolve";
    options.sourceCode = source.c_str();
    options.sourcePath = sourcePath.c_str();
    options.targetBackend = RHIBackendType::DX11;
    options.enableOptimization = true;
    const auto compiled = compiler->Compile(options);
    ASSERT_TRUE(compiled.success) << compiled.errorMessage;
    ASSERT_FALSE(compiled.bytecode.empty());

    const auto shaderInterface = BuildRHIShaderInterface(options.stage, compiled.reflection);
    ASSERT_TRUE(shaderInterface.available);
    RHIShaderDesc shader;
    shader.shaderInterface = &shaderInterface;
    shader.stage = RHIShaderStage::Pixel;
    shader.bytecode = compiled.bytecode.data();
    shader.bytecodeSize = compiled.bytecode.size();
    shader.entryPoint = options.entryPoint;
    shader.debugName = "DX11SSRResolve";
    auto result = device->CreateShader(shader);
    ASSERT_TRUE(result);
    EXPECT_TRUE(result->HasInterface());
}

TEST(DX11Validation, ReflectedTextureArrayAtT7DrawsEveryDescriptorElement)
{
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX11, {});
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX11);
    auto compiler = CreateShaderCompiler();
    ASSERT_TRUE(compiler);

    // Match the SM5 LocalProbes register range and constant-index switch.
    // Load from 1x1 textures to isolate SRV selection from sampler remapping.
    constexpr const char* source = R"(
Texture2D<float4> LocalProbes[8] : register(t7, space0);
float4 VSMain(uint id : SV_VertexID) : SV_Position
{
    return float4(id == 1 ? 3.0 : -1.0, id == 2 ? 3.0 : -1.0, 0.0, 1.0);
}
float4 PSMain(float4 position : SV_Position) : SV_Target0
{
    switch ((uint)position.x)
    {
        case 0: return LocalProbes[0].Load(int3(0, 0, 0));
        case 1: return LocalProbes[1].Load(int3(0, 0, 0));
        case 2: return LocalProbes[2].Load(int3(0, 0, 0));
        case 3: return LocalProbes[3].Load(int3(0, 0, 0));
        case 4: return LocalProbes[4].Load(int3(0, 0, 0));
        case 5: return LocalProbes[5].Load(int3(0, 0, 0));
        case 6: return LocalProbes[6].Load(int3(0, 0, 0));
        case 7: return LocalProbes[7].Load(int3(0, 0, 0));
        default: return 0;
    }
}
)";
    const auto makeShader = [&](RHIShaderStage stage, const char* entry, RHIShaderRef& shader)
    {
        ShaderCompileOptions options;
        options.sourcePath = "DX11TextureArrayProbe.hlsl";
        options.sourceCode = source;
        options.entryPoint = entry;
        options.stage = stage;
        options.targetBackend = RHIBackendType::DX11;
        options.enableOptimization = true;
        const auto compiled = compiler->Compile(options);
        ASSERT_TRUE(compiled.success) << entry << ": " << compiled.errorMessage;
        ASSERT_FALSE(compiled.bytecode.empty());
        const auto shaderInterface = BuildRHIShaderInterface(stage, compiled.reflection);
        ASSERT_TRUE(shaderInterface.available) << entry;
        if (stage == RHIShaderStage::Pixel)
        {
            EXPECT_EQ(shaderInterface.bindings.size(), 1u);
            ASSERT_FALSE(shaderInterface.bindings.empty());
            const auto& array = shaderInterface.bindings.front();
            EXPECT_EQ(array.set, 0u);
            EXPECT_EQ(array.binding, 7u);
            EXPECT_EQ(array.type, RHIBindingType::SampledTexture);
            EXPECT_EQ(array.count, 8u);
        }
        RHIShaderDesc desc;
        desc.stage = stage;
        desc.entryPoint = entry;
        desc.bytecode = compiled.bytecode.data();
        desc.bytecodeSize = compiled.bytecode.size();
        desc.shaderInterface = &shaderInterface;
        shader = device->CreateShader(desc);
        ASSERT_TRUE(shader) << entry;
        ASSERT_TRUE(shader->HasInterface());
    };
    RHIShaderRef vertex, pixel;
    ASSERT_NO_FATAL_FAILURE(makeShader(RHIShaderStage::Vertex, "VSMain", vertex));
    ASSERT_NO_FATAL_FAILURE(makeShader(RHIShaderStage::Pixel, "PSMain", pixel));

    constexpr uint32 count = 8;
    constexpr auto format = RHIFormat::RGBA8_UNORM;
    RHIDescriptorSetLayoutDesc layoutDesc;
    layoutDesc.AddBinding(7, RHIBindingType::SampledTexture, RHIShaderStage::Pixel, count);
    auto layout = device->CreateDescriptorSetLayout(layoutDesc);
    ASSERT_TRUE(layout);
    RHIPipelineLayoutDesc pipelineLayoutDesc;
    pipelineLayoutDesc.setLayouts = {layout.Get()};
    auto pipelineLayout = device->CreatePipelineLayout(pipelineLayoutDesc);
    ASSERT_TRUE(pipelineLayout);
    RHIGraphicsPipelineDesc pipelineDesc;
    pipelineDesc.vertexShader = vertex.Get();
    pipelineDesc.pixelShader = pixel.Get();
    pipelineDesc.pipelineLayout = pipelineLayout.Get();
    pipelineDesc.rasterizerState = RHIRasterizerState::NoCull();
    pipelineDesc.depthStencilState = RHIDepthStencilState::Disabled();
    pipelineDesc.numRenderTargets = 1;
    pipelineDesc.renderTargetFormats[0] = format;
    pipelineDesc.depthStencilFormat = RHIFormat::Unknown;
    pipelineDesc.primitiveTopology = RHIPrimitiveTopology::TriangleList;
    auto pipeline = device->CreateGraphicsPipeline(pipelineDesc);
    ASSERT_TRUE(pipeline);

    RHITextureViewDesc rtv;
    rtv.format = format;
    rtv.type = RHITextureViewType::RenderTarget;
    RHITextureViewDesc srv;
    srv.format = format;
    srv.type = RHITextureViewType::ShaderResource;
    std::array<RHITextureRef, count> inputs;
    std::array<RHITextureViewRef, count> targets, views;
    RHIDescriptorSetDesc setDesc;
    setDesc.SetLayout(layout.Get());
    // Out-of-order writes must select arrayElement, not insertion order.
    for (uint32 i : {6u, 1u, 4u, 0u, 3u, 7u, 2u, 5u})
    {
        inputs[i] = device->CreateTexture(RHITextureDesc::Texture2D(
            1, 1, format, RHITextureUsage::RenderTarget | RHITextureUsage::ShaderResource));
        ASSERT_TRUE(inputs[i]);
        targets[i] = device->CreateTextureView(inputs[i].Get(), rtv);
        views[i] = device->CreateTextureView(inputs[i].Get(), srv);
        ASSERT_TRUE(targets[i]);
        ASSERT_TRUE(views[i]);
        setDesc.BindTexture(7, views[i].Get(), i);
    }
    auto set = device->CreateDescriptorSet(setDesc);
    ASSERT_TRUE(set);
    auto output = device->CreateTexture(RHITextureDesc::Texture2D(
        count, 1, format, RHITextureUsage::RenderTarget | RHITextureUsage::CopySrc));
    ASSERT_TRUE(output);
    auto outputView = device->CreateTextureView(output.Get(), rtv);
    ASSERT_TRUE(outputView);

    // DX11 CopyTextureToBuffer writes its destination through a CPU map.
    // Use read/write staging for that step, then copy into a read-only buffer.
    RHIBufferDesc buffer;
    buffer.size = count * 4;
    buffer.usage = RHIBufferUsage::CopyDst | RHIBufferUsage::CopySrc;
    buffer.memoryType = RHIMemoryType::Upload;
    auto staging = device->CreateBuffer(buffer);
    ASSERT_TRUE(staging);
    buffer.usage = RHIBufferUsage::CopyDst;
    buffer.memoryType = RHIMemoryType::Readback;
    auto readback = device->CreateBuffer(buffer);
    ASSERT_TRUE(readback);
    auto context = device->CreateCommandContext(RHICommandQueueType::Graphics);
    auto fence = device->CreateFence(0);
    ASSERT_TRUE(context);
    ASSERT_TRUE(fence);
    context->Begin();
    for (uint32 i = 0; i < count; ++i)
    {
        context->TextureBarrier({inputs[i].Get(), RHIResourceState::Undefined,
                                 RHIResourceState::RenderTarget});
        RHIRenderPassDesc clear;
        clear.AddColorAttachment(targets[i].Get(), RHILoadOp::Clear, RHIStoreOp::Store,
                                 {(16.0f + 32.0f * i) / 255.0f, 0.0f, 1.0f, 1.0f});
        context->BeginRenderPass(clear);
        context->EndRenderPass();
        context->TextureBarrier({inputs[i].Get(), RHIResourceState::RenderTarget,
                                 RHIResourceState::ShaderResource});
    }
    context->TextureBarrier({output.Get(), RHIResourceState::Undefined, RHIResourceState::RenderTarget});
    RHIRenderPassDesc draw;
    draw.AddColorAttachment(outputView.Get(), RHILoadOp::Clear, RHIStoreOp::Store,
                            {0.0f, 1.0f, 0.0f, 1.0f});
    context->BeginRenderPass(draw);
    context->SetViewport({0.0f, 0.0f, 8.0f, 1.0f, 0.0f, 1.0f});
    context->SetScissor({0, 0, count, 1});
    context->SetPipeline(pipeline.Get());
    context->SetDescriptorSet(0, set.Get());
    context->Draw(3);
    context->EndRenderPass();
    context->TextureBarrier({output.Get(), RHIResourceState::RenderTarget, RHIResourceState::CopySource});
    context->BufferBarrier({staging.Get(), RHIResourceState::Common, RHIResourceState::CopyDest});
    RHIBufferTextureCopyDesc copy;
    copy.bufferRowPitch = count * 4;
    copy.textureRegion = {0, 0, count, 1};
    context->CopyTextureToBuffer(output.Get(), staging.Get(), copy);
    context->BufferBarrier({staging.Get(), RHIResourceState::CopyDest, RHIResourceState::CopySource});
    context->BufferBarrier({readback.Get(), RHIResourceState::Common, RHIResourceState::CopyDest});
    context->CopyBuffer(staging.Get(), readback.Get(), 0, 0, buffer.size);
    context->BufferBarrier({readback.Get(), RHIResourceState::CopyDest, RHIResourceState::Common});
    context->End();
    const uint64 submitted = device->SubmitCommandContext(context.Get(), fence.Get());
    ASSERT_NE(submitted, 0u);
    device->WaitForFence(fence.Get(), submitted);
    ASSERT_GE(fence->GetCompletedValue(), submitted);
    const auto* bytes = static_cast<const uint8*>(readback->Map());
    ASSERT_NE(bytes, nullptr);
    for (uint32 i = 0; i < count; ++i)
    {
        SCOPED_TRACE(i);
        EXPECT_EQ(bytes[4 * i], 16u + 32u * i);
        EXPECT_EQ(bytes[4 * i + 1], 0u);
        EXPECT_EQ(bytes[4 * i + 2], 255u);
        EXPECT_EQ(bytes[4 * i + 3], 255u);
    }
    readback->Unmap();
}

TEST(DX11Validation, SampledTextureArrayRejectsSlotOverlapAndOverflow)
{
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX11, {});
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX11);
    const auto accepts = [&](const RHIDescriptorSetLayoutDesc& desc) {
        auto set = device->CreateDescriptorSetLayout(desc);
        if (!set) return false;
        RHIPipelineLayoutDesc layout;
        layout.setLayouts.push_back(set.Get());
        return device->CreatePipelineLayout(layout).Get() != nullptr;
    };

    RHIDescriptorSetLayoutDesc probes;
    probes.AddBinding(7, RHIBindingType::SampledTexture, RHIShaderStage::Pixel, 8);
    auto adjacent = probes;
    adjacent.AddBinding(15, RHIBindingType::SampledTexture, RHIShaderStage::Pixel);
    adjacent.AddBinding(16, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Pixel);
    adjacent.AddBinding(19, RHIBindingType::Sampler, RHIShaderStage::Pixel);
    EXPECT_TRUE(accepts(adjacent));
    auto overlap = probes;
    overlap.AddBinding(14, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Pixel);
    EXPECT_FALSE(accepts(overlap));
    auto crossing = probes;
    crossing.AddBinding(5, RHIBindingType::SampledTexture, RHIShaderStage::Pixel, 3);
    EXPECT_FALSE(accepts(crossing));

    RHIDescriptorSetLayoutDesc edge;
    edge.AddBinding(30, RHIBindingType::SampledTexture, RHIShaderStage::Pixel, 2);
    EXPECT_TRUE(accepts(edge));
    edge.entries.front().binding = 31;
    EXPECT_FALSE(accepts(edge));
    edge.entries.front().binding = UINT32_MAX;
    EXPECT_FALSE(accepts(edge));

    // Set 1's logical t7[8] occupies physical t39..46. No out-of-range
    // scalar in a later set may fall back to a physical slot in that range.
    RHIDescriptorSetLayoutDesc frame;
    frame.AddBinding(1, RHIBindingType::UniformBuffer);
    auto frameSet = device->CreateDescriptorSetLayout(frame);
    auto probeSet = device->CreateDescriptorSetLayout(probes);
    ASSERT_TRUE(frameSet && probeSet);
    for (const auto type : {RHIBindingType::SampledTexture, RHIBindingType::ShaderResourceBuffer})
    {
        RHIDescriptorSetLayoutDesc material;
        material.AddBinding(40, type, RHIShaderStage::Pixel);
        auto unsafe = device->CreateDescriptorSetLayout(material);
        if (unsafe)
        {
            RHIPipelineLayoutDesc alias;
            alias.setLayouts = {frameSet.Get(), probeSet.Get(), unsafe.Get()};
            EXPECT_FALSE(device->CreatePipelineLayout(alias));
        }
        material.entries.front().binding = 7;
        auto legal = device->CreateDescriptorSetLayout(material);
        ASSERT_TRUE(legal);
        RHIPipelineLayoutDesc separated;
        separated.setLayouts = {frameSet.Get(), probeSet.Get(), legal.Get()};
        EXPECT_TRUE(device->CreatePipelineLayout(separated));
    }
}

TEST(DX11Validation, StorageUavMayShareAnIndexButSrvFallbackCannotAliasTextureArray)
{
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX11, {});
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX11);
    RHIDescriptorSetLayoutDesc entries;
    entries.AddBinding(0, RHIBindingType::SampledTexture, RHIShaderStage::Compute, 2);
    entries.AddBinding(1, RHIBindingType::StorageBuffer, RHIShaderStage::Compute);
    auto layout = device->CreateDescriptorSetLayout(entries);
    ASSERT_TRUE(layout);
    RHIPipelineLayoutDesc pipeline;
    pipeline.setLayouts.push_back(layout.Get());
    EXPECT_TRUE(device->CreatePipelineLayout(pipeline));

    const auto format = RHIFormat::RGBA8_UNORM;
    auto texture = device->CreateTexture(RHITextureDesc::Texture2D(
        1, 1, format, RHITextureUsage::ShaderResource));
    ASSERT_TRUE(texture);
    RHITextureViewDesc viewDesc;
    viewDesc.type = RHITextureViewType::ShaderResource;
    viewDesc.format = format;
    auto view = device->CreateTextureView(texture.Get(), viewDesc);
    ASSERT_TRUE(view);
    RHIBufferDesc desc;
    desc.size = 64;
    desc.stride = 16;
    desc.usage = RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource;
    auto readOnly = device->CreateBuffer(desc);
    ASSERT_TRUE(readOnly);
    desc.usage = desc.usage | RHIBufferUsage::UnorderedAccess;
    auto writable = device->CreateBuffer(desc);
    ASSERT_TRUE(writable);
    RHIDescriptorSetDesc set;
    set.SetLayout(layout.Get())
        .BindTexture(0, view.Get(), 0)
        .BindTexture(0, view.Get(), 1)
        .BindBuffer(1, writable.Get());
    EXPECT_TRUE(device->CreateDescriptorSet(set));
    set.bindings.back().buffer = readOnly.Get();
    EXPECT_FALSE(device->CreateDescriptorSet(set));
}

TEST(DX11Validation, SamplerABIRemapperIsLosslessAndFailClosed)
{
    const DX11BindingRemapper& remapper = DX11BindingRemapper::Get();

    constexpr std::array<uint32, 8> frameLogicalBindings = {
        0u, 1u, 2u, 5u, 7u, 9u, 13u, 19u};
    for (uint32 physicalSlot = 0;
         physicalSlot < frameLogicalBindings.size();
         ++physicalSlot)
    {
        EXPECT_EQ(remapper.GetSamplerSlot(0u, frameLogicalBindings[physicalSlot]),
                  physicalSlot);
    }

    for (uint32 logicalBinding = 14u; logicalBinding <= 21u; ++logicalBinding)
    {
        EXPECT_EQ(remapper.GetSamplerSlot(2u, logicalBinding),
                  8u + logicalBinding - 14u);
    }

    for (uint32 frameLogicalBinding : frameLogicalBindings)
    {
        const uint32 framePhysical = remapper.GetSamplerSlot(
            0u, frameLogicalBinding);
        for (uint32 materialLogicalBinding = 14u;
             materialLogicalBinding <= 21u;
             ++materialLogicalBinding)
        {
            EXPECT_NE(framePhysical,
                      remapper.GetSamplerSlot(2u, materialLogicalBinding));
        }
    }

    EXPECT_EQ(remapper.GetSamplerSlot(0u, 6u), UINT32_MAX);
    EXPECT_EQ(remapper.GetSamplerSlot(0u, 8u), UINT32_MAX);
    EXPECT_EQ(remapper.GetSamplerSlot(1u, 9u), UINT32_MAX);
    EXPECT_EQ(remapper.GetSamplerSlot(2u, 13u), UINT32_MAX);
    EXPECT_EQ(remapper.GetSamplerSlot(2u, 22u), UINT32_MAX);
    EXPECT_EQ(remapper.GetSamplerSlot(3u, 9u), UINT32_MAX);
}

TEST(DX11Validation, UploadBuffer)
{
    RHIDeviceDesc deviceDesc;
    auto device = CreateRHIDevice(RHIBackendType::DX11, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX11);

    RHIBufferDesc bufferDesc;
    bufferDesc.size = 256;
    bufferDesc.usage = RHIBufferUsage::Constant;
    bufferDesc.memoryType = RHIMemoryType::Upload;
    bufferDesc.debugName = "TestUploadBuffer";

    auto buffer = device->CreateBuffer(bufferDesc);
    ASSERT_NE(nullptr, buffer.Get());

    void* mappedData = buffer->Map();
    ASSERT_NE(nullptr, mappedData);

    float testData[4] = {1.0f, 2.0f, 3.0f, 4.0f};
    std::memcpy(mappedData, testData, sizeof(testData));
    buffer->Unmap();
}

TEST(DX11Validation, UploadCopySourceBufferMaps)
{
    RHIDeviceDesc deviceDesc;
    auto device = CreateRHIDevice(RHIBackendType::DX11, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX11);

    RHIBufferDesc bufferDesc;
    bufferDesc.size = 16;
    bufferDesc.usage = RHIBufferUsage::CopySrc;
    bufferDesc.memoryType = RHIMemoryType::Upload;
    bufferDesc.debugName = "TestUploadCopySourceBuffer";

    auto buffer = device->CreateBuffer(bufferDesc);
    ASSERT_NE(nullptr, buffer.Get());

    void* mappedData = buffer->Map();
    ASSERT_NE(nullptr, mappedData);

    uint32 testData[4] = {0xFFFFFFFFu, 0x8080FFFFu, 0x000000FFu, 0x12345678u};
    std::memcpy(mappedData, testData, sizeof(testData));
    buffer->Unmap();
}

TEST(DX11Validation, TextureCreation)
{
    RHIDeviceDesc deviceDesc;
    auto device = CreateRHIDevice(RHIBackendType::DX11, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX11);

    auto textureDesc = RHITextureDesc::Texture2D(512, 512, RHIFormat::RGBA8_UNORM);
    textureDesc.debugName = "TestTexture";
    auto texture = device->CreateTexture(textureDesc);
    ASSERT_NE(nullptr, texture.Get());
    EXPECT_EQ(texture->GetWidth(), 512u);
    EXPECT_EQ(texture->GetHeight(), 512u);
}

TEST(DX11Validation, RenderTargetTexture)
{
    RHIDeviceDesc deviceDesc;
    auto device = CreateRHIDevice(RHIBackendType::DX11, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX11);

    auto textureDesc = RHITextureDesc::RenderTarget(1920, 1080, RHIFormat::RGBA16_FLOAT);
    textureDesc.debugName = "TestRenderTarget";
    auto texture = device->CreateTexture(textureDesc);
    ASSERT_NE(nullptr, texture.Get());
    EXPECT_TRUE(HasFlag(texture->GetUsage(), RHITextureUsage::RenderTarget));
}

TEST(DX11Validation, DepthStencilTexture)
{
    RHIDeviceDesc deviceDesc;
    auto device = CreateRHIDevice(RHIBackendType::DX11, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX11);

    auto textureDesc = RHITextureDesc::DepthStencil(1920, 1080, RHIFormat::D24_UNORM_S8_UINT);
    textureDesc.debugName = "TestDepthStencil";
    auto texture = device->CreateTexture(textureDesc);
    ASSERT_NE(nullptr, texture.Get());
    EXPECT_TRUE(HasFlag(texture->GetUsage(), RHITextureUsage::DepthStencil));
}

TEST(DX11Validation, TextureView)
{
    RHIDeviceDesc deviceDesc;
    auto device = CreateRHIDevice(RHIBackendType::DX11, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX11);

    auto textureDesc = RHITextureDesc::Texture2D(256, 256, RHIFormat::RGBA8_UNORM);
    auto texture = device->CreateTexture(textureDesc);
    ASSERT_NE(nullptr, texture.Get());

    RHITextureViewDesc viewDesc;
    viewDesc.format = RHIFormat::RGBA8_UNORM;
    auto view = device->CreateTextureView(texture.Get(), viewDesc);
    ASSERT_NE(nullptr, view.Get());
}

TEST(DX11Validation, TextureViewRolesAreExplicit)
{
    RHIDeviceDesc deviceDesc;
    auto device = CreateRHIDevice(RHIBackendType::DX11, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX11);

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

TEST(DX11Validation, Texture2DArrayLayerViewsPreserveArraySlice)
{
    RHIDeviceDesc deviceDesc;
    auto device = CreateRHIDevice(RHIBackendType::DX11, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX11);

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

    auto* dx11Dsv = dynamic_cast<DX11TextureView*>(dsv.Get());
    ASSERT_NE(nullptr, dx11Dsv);
    ASSERT_NE(nullptr, dx11Dsv->GetDSV());
    D3D11_DEPTH_STENCIL_VIEW_DESC nativeDsv = {};
    dx11Dsv->GetDSV()->GetDesc(&nativeDsv);
    EXPECT_EQ(nativeDsv.ViewDimension, D3D11_DSV_DIMENSION_TEXTURE2DARRAY);
    EXPECT_EQ(nativeDsv.Texture2DArray.FirstArraySlice, 2u);
    EXPECT_EQ(nativeDsv.Texture2DArray.ArraySize, 1u);

    RHITextureViewDesc srvDesc = dsvDesc;
    srvDesc.type = RHITextureViewType::ShaderResource;
    auto srv = device->CreateTextureView(depthArray.Get(), srvDesc);
    ASSERT_NE(nullptr, srv.Get());

    auto* dx11Srv = dynamic_cast<DX11TextureView*>(srv.Get());
    ASSERT_NE(nullptr, dx11Srv);
    ASSERT_NE(nullptr, dx11Srv->GetSRV());
    D3D11_SHADER_RESOURCE_VIEW_DESC nativeSrv = {};
    dx11Srv->GetSRV()->GetDesc(&nativeSrv);
    EXPECT_EQ(nativeSrv.ViewDimension, D3D11_SRV_DIMENSION_TEXTURE2DARRAY);
    EXPECT_EQ(nativeSrv.Texture2DArray.FirstArraySlice, 2u);
    EXPECT_EQ(nativeSrv.Texture2DArray.ArraySize, 1u);
}

TEST(DX11Validation, Sampler)
{
    RHIDeviceDesc deviceDesc;
    auto device = CreateRHIDevice(RHIBackendType::DX11, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX11);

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

TEST(DX11Validation, CommandContext)
{
    RHIDeviceDesc deviceDesc;
    auto device = CreateRHIDevice(RHIBackendType::DX11, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX11);

    auto ctx = device->CreateCommandContext(RHICommandQueueType::Graphics);
    ASSERT_NE(nullptr, ctx.Get());

    ctx->Begin();
    ctx->End();

    device->SubmitCommandContext(ctx.Get(), nullptr);
    device->WaitIdle();
}

TEST(DX11Validation, RenderPassUnbindsShaderResourceAliasesForRenderTargets)
{
    RHIDeviceDesc deviceDesc;
    auto device = CreateRHIDevice(RHIBackendType::DX11, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX11);

    auto* dx11Device = dynamic_cast<DX11Device*>(device.get());
    ASSERT_NE(nullptr, dx11Device);
    ID3D11DeviceContext* nativeContext = dx11Device->GetImmediateContext();
    ASSERT_NE(nullptr, nativeContext);

    auto textureDesc = RHITextureDesc::RenderTarget(32, 32, RHIFormat::RGBA8_UNORM);
    textureDesc.debugName = "DX11AliasedRenderTarget";
    auto texture = device->CreateTexture(textureDesc);
    ASSERT_NE(nullptr, texture.Get());

    RHITextureViewDesc srvDesc;
    srvDesc.type = RHITextureViewType::ShaderResource;
    srvDesc.format = RHIFormat::RGBA8_UNORM;
    srvDesc.debugName = "DX11AliasedRenderTargetSRV";
    auto srvView = device->CreateTextureView(texture.Get(), srvDesc);
    ASSERT_NE(nullptr, srvView.Get());

    RHITextureViewDesc rtvDesc;
    rtvDesc.type = RHITextureViewType::RenderTarget;
    rtvDesc.format = RHIFormat::RGBA8_UNORM;
    rtvDesc.debugName = "DX11AliasedRenderTargetRTV";
    auto rtvView = device->CreateTextureView(texture.Get(), rtvDesc);
    ASSERT_NE(nullptr, rtvView.Get());

    auto* dx11SrvView = dynamic_cast<DX11TextureView*>(srvView.Get());
    ASSERT_NE(nullptr, dx11SrvView);
    ID3D11ShaderResourceView* nativeSrv = dx11SrvView->GetSRV();
    ASSERT_NE(nullptr, nativeSrv);

    nativeContext->VSSetShaderResources(1, 1, &nativeSrv);
    nativeContext->PSSetShaderResources(1, 1, &nativeSrv);
    nativeContext->CSSetShaderResources(1, 1, &nativeSrv);

    auto expectShaderResourceSlot = [](ID3D11ShaderResourceView* view, ID3D11ShaderResourceView* expected)
    {
        EXPECT_EQ(expected, view);
        if (view)
        {
            view->Release();
        }
    };

    ID3D11ShaderResourceView* boundVsSrv = nullptr;
    ID3D11ShaderResourceView* boundPsSrv = nullptr;
    ID3D11ShaderResourceView* boundCsSrv = nullptr;
    nativeContext->VSGetShaderResources(1, 1, &boundVsSrv);
    nativeContext->PSGetShaderResources(1, 1, &boundPsSrv);
    nativeContext->CSGetShaderResources(1, 1, &boundCsSrv);
    expectShaderResourceSlot(boundVsSrv, nativeSrv);
    expectShaderResourceSlot(boundPsSrv, nativeSrv);
    expectShaderResourceSlot(boundCsSrv, nativeSrv);

    auto commandContext = device->CreateCommandContext(RHICommandQueueType::Graphics);
    ASSERT_NE(nullptr, commandContext.Get());
    commandContext->Begin();

    RHIRenderPassDesc renderPassDesc;
    renderPassDesc.AddColorAttachment(
        rtvView.Get(),
        RHILoadOp::Clear,
        RHIStoreOp::Store,
        {0.0f, 0.0f, 0.0f, 1.0f});
    commandContext->BeginRenderPass(renderPassDesc);

    boundVsSrv = nullptr;
    boundPsSrv = nullptr;
    boundCsSrv = nullptr;
    nativeContext->VSGetShaderResources(1, 1, &boundVsSrv);
    nativeContext->PSGetShaderResources(1, 1, &boundPsSrv);
    nativeContext->CSGetShaderResources(1, 1, &boundCsSrv);
    expectShaderResourceSlot(boundVsSrv, nullptr);
    expectShaderResourceSlot(boundPsSrv, nullptr);
    expectShaderResourceSlot(boundCsSrv, nullptr);

    commandContext->EndRenderPass();
    commandContext->End();
    device->SubmitCommandContext(commandContext.Get(), nullptr);
    device->WaitIdle();
}

TEST(DX11Validation, SynchronizationCapabilities)
{
    RHIDeviceDesc deviceDesc;
    auto device = CreateRHIDevice(RHIBackendType::DX11, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX11);

    const RHICapabilities& caps = device->GetCapabilities();
    EXPECT_FALSE(caps.supportsHostFenceSignal);
    EXPECT_TRUE(caps.supportsDefaultQueueFenceSignal);
    EXPECT_FALSE(caps.supportsExplicitQueueFenceSignal);
    EXPECT_FALSE(caps.supportsQueueFenceWait);
    EXPECT_FALSE(caps.supportsMultiQueueBatchSubmit);
    EXPECT_TRUE(caps.emulatesQueueFences);
}

TEST(DX11Validation, DescriptorAndBarrierCapabilities)
{
    RHIDeviceDesc deviceDesc;
    auto device = CreateRHIDevice(RHIBackendType::DX11, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX11);

    const RHICapabilities& caps = device->GetCapabilities();
    EXPECT_TRUE(caps.supportsDescriptorSets);
    EXPECT_GE(caps.maxDescriptorSets, 4u);
    EXPECT_FALSE(caps.supportsExplicitResourceBarriers);
    EXPECT_TRUE(caps.emulatesResourceBarriers);
    EXPECT_FALSE(caps.supportsSplitBarrier);
}

TEST(DX11Validation, DescriptorValidationRejectsInvalidInputs)
{
    RHIDeviceDesc deviceDesc;
    auto device = CreateRHIDevice(RHIBackendType::DX11, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX11);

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

TEST(DX11Validation, SubmitReturnsMonotonicFenceValues)
{
    RHIDeviceDesc deviceDesc;
    auto device = CreateRHIDevice(RHIBackendType::DX11, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX11);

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

TEST(DX11Validation, BarrierNoWorkInputsAreSafe)
{
    RHIDeviceDesc deviceDesc;
    auto device = CreateRHIDevice(RHIBackendType::DX11, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX11);

    auto ctx = device->CreateCommandContext(RHICommandQueueType::Graphics);
    ASSERT_NE(nullptr, ctx.Get());
    ctx->Begin();

    ctx->BufferBarrier({nullptr, RHIResourceState::Common, RHIResourceState::CopyDest});
    ctx->TextureBarrier({nullptr, RHIResourceState::Common, RHIResourceState::ShaderResource});

    RHIBufferDesc bufferDesc;
    bufferDesc.size = 256;
    bufferDesc.usage = RHIBufferUsage::Vertex;
    bufferDesc.memoryType = RHIMemoryType::Default;
    bufferDesc.stride = sizeof(float);
    auto buffer = device->CreateBuffer(bufferDesc);
    ASSERT_NE(nullptr, buffer.Get());
    ctx->BufferBarrier({buffer.Get(), RHIResourceState::Common, RHIResourceState::Common});
    ctx->BeginBarrier({buffer.Get(), RHIResourceState::Common, RHIResourceState::Common});
    ctx->EndBarrier({buffer.Get(), RHIResourceState::Common, RHIResourceState::Common});

    ctx->End();
    EXPECT_EQ(device->SubmitCommandContext(ctx.Get(), nullptr), 0u);
    device->WaitIdle();
}

TEST(DX11Validation, MultipleBufferTypes)
{
    RHIDeviceDesc deviceDesc;
    auto device = CreateRHIDevice(RHIBackendType::DX11, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX11);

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
}

TEST(DX11Validation, BarrierOperations)
{
    RHIDeviceDesc deviceDesc;
    auto device = CreateRHIDevice(RHIBackendType::DX11, deviceDesc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::DX11);

    // DX11 doesn't have explicit barriers like DX12/Vulkan
    // But our abstraction should still accept them gracefully (as no-ops)

    auto rtDesc = RHITextureDesc::RenderTarget(512, 512, RHIFormat::RGBA8_UNORM);
    auto texture = device->CreateTexture(rtDesc);
    ASSERT_NE(nullptr, texture.Get());

    auto ctx = device->CreateCommandContext(RHICommandQueueType::Graphics);
    ctx->Begin();

    // These should be no-ops on DX11 but shouldn't crash
    ctx->TextureBarrier({texture.Get(), RHIResourceState::Undefined, RHIResourceState::RenderTarget});
    ctx->TextureBarrier({texture.Get(), RHIResourceState::RenderTarget, RHIResourceState::ShaderResource});

    ctx->End();
    device->SubmitCommandContext(ctx.Get(), nullptr);
    device->WaitIdle();
}
