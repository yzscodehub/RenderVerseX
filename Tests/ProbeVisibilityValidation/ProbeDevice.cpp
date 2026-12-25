#include "ProbeDevice.h"

#include "Common/GpuTestUtils.h"
#include "ShaderCompiler/ShaderCompiler.h"

#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <string>
#include <utility>

#include <windows.h>

namespace RVX::Test
{
    class ProbeWindow final
    {
    public:
        ProbeWindow() = default;
        ProbeWindow(const ProbeWindow&) = delete;
        ProbeWindow& operator=(const ProbeWindow&) = delete;
        ~ProbeWindow()
        {
            if (m_window)
                DestroyWindow(m_window);
        }

        [[nodiscard]] HAL::NativeSurfaceDesc Open()
        {
            constexpr int RVX_PROBE_WIDTH = 2560;
            constexpr int RVX_PROBE_HEIGHT = 1440;
            m_window = CreateWindowExW(
                WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"STATIC", L"RenderVerseX Probe Validation",
                WS_POPUP, 0, 0, RVX_PROBE_WIDTH, RVX_PROBE_HEIGHT,
                nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
            RECT client{};
            if (!m_window || !GetClientRect(m_window, &client) ||
                client.right - client.left != RVX_PROBE_WIDTH ||
                client.bottom - client.top != RVX_PROBE_HEIGHT)
            {
                return {};
            }
            return {
                .platform = HAL::NativeSurfacePlatform::Win32,
                .nativeWindow = reinterpret_cast<uintptr_t>(m_window),
                .width = RVX_PROBE_WIDTH,
                .height = RVX_PROBE_HEIGHT,
                .generation = 1,
            };
        }

    private:
        HWND m_window = nullptr;
    };

    namespace
    {
        constexpr uint64 RVX_PROBE_CONSTANT_BUFFER_BYTES = 256;
        constexpr uint32 RVX_PROBE_TILES = 32 * 32;
        constexpr size_t RVX_PROBE_MAX_RECEIVERS = 17 * 17;
        // D3D12 permits at most 2^30 rays per DispatchRays.
        constexpr uint64 RVX_PROBE_MAX_DISPATCH_RAYS = uint64{1} << 30;

        RHIBufferRef CreateBuffer(IRHIDevice& device, uint64 bytes, RHIBufferUsage usage,
                                  RHIMemoryType memoryType, uint32 stride = 0)
        {
            RHIBufferDesc desc;
            desc.size = bytes;
            desc.usage = usage;
            desc.memoryType = memoryType;
            desc.stride = stride;
            return device.CreateBuffer(desc);
        }

        bool WriteUpload(RHIBuffer& buffer, const void* data, size_t bytes)
        {
            void* mapped = buffer.Map();
            if (!mapped)
                return false;
            std::memcpy(mapped, data, bytes);
            buffer.Unmap();
            return true;
        }

        RHIShaderRef CompileProbeShader(IRHIDevice& device, IShaderCompiler& compiler,
                                        const std::filesystem::path& file, const std::string& source,
                                        RHIShaderStage stage, const char* entry)
        {
            const std::string path = file.string();
            ShaderCompileOptions options;
            options.stage = stage;
            options.entryPoint = entry;
            options.sourceCode = source.c_str();
            options.sourcePath = path.c_str();
            options.targetProfile = stage == RHIShaderStage::Compute ? "cs_6_0" : "lib_6_3";
            options.targetBackend = RHIBackendType::DX12;
            const auto result = compiler.Compile(options);
            if (!result.success)
            {
                ADD_FAILURE() << entry << "\n" << result.errorMessage;
                return {};
            }
            RHIShaderDesc shader;
            shader.stage = stage;
            shader.entryPoint = entry;
            shader.bytecode = result.bytecode.data();
            shader.bytecodeSize = result.bytecode.size();
            return device.CreateShader(shader);
        }
    }

    ProbeDevice::ProbeDevice() = default;

    ProbeDevice::~ProbeDevice()
    {
        if (m_context.HasSwapChain())
        {
            // The test may exit while a frame is still recording. Drain
            // submitted work before releasing pipeline and scene resources.
            EXPECT_TRUE(m_context.AbortFrame());
            EXPECT_TRUE(m_context.DrainForShutdown());
        }
    }

    void ProbeDevice::Initialize()
    {
        ASSERT_FALSE(m_device);
        RenderContextConfig config;
        config.backendType = RHIBackendType::DX12;
        config.enableValidation = true;
        config.allowSoftwareAdapter = false;
        config.frameBuffering = 3;
        config.swapChain.vsync = false;
        ASSERT_TRUE(m_context.Initialize(config));
        m_device = m_context.GetDevice();
        ASSERT_TRUE(m_device) << "Probe visibility requires a DX12 hardware device";
        ASSERT_EQ(m_device->GetBackendType(), RHIBackendType::DX12);
        const auto& capabilities = m_device->GetCapabilities();
        ASSERT_FALSE(IsSoftwareAdapterName(capabilities.adapterName));
        ASSERT_TRUE(capabilities.supportsRaytracingPipeline);
        ASSERT_TRUE(capabilities.supportsTimestampQueries);
        ASSERT_GT(capabilities.timestampFrequency, 0U);

        const auto file = std::filesystem::path(RVX_SOURCE_DIR) /
                          "Tests/ProbeVisibilityValidation/ProbeVisibility.hlsl";
        std::ifstream input(file, std::ios::binary);
        ASSERT_TRUE(input) << file;
        const std::string source{
            std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
        ASSERT_FALSE(source.empty());
        auto compiler = CreateShaderCompiler();
        ASSERT_TRUE(compiler);
        const auto rayGen = CompileProbeShader(*m_device, *compiler, file, source,
                                               RHIShaderStage::RayGeneration, "ProbeRayGen");
        const auto miss = CompileProbeShader(*m_device, *compiler, file, source,
                                             RHIShaderStage::Miss, "ProbeMiss");
        const auto closestHit = CompileProbeShader(*m_device, *compiler, file, source,
                                                   RHIShaderStage::ClosestHit, "ProbeClosestHit");
        ASSERT_TRUE(rayGen && miss && closestHit);

        RHIDescriptorSetLayoutDesc layout;
        layout.AddBinding(0, RHIBindingType::AccelerationStructure, RHIShaderStage::AllRayTracing);
        layout.AddBinding(1, RHIBindingType::StorageBuffer, RHIShaderStage::AllRayTracing);
        layout.AddBinding(2, RHIBindingType::UniformBuffer, RHIShaderStage::AllRayTracing);
        layout.AddBinding(3, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::AllRayTracing);
        m_descriptorLayout = m_device->CreateDescriptorSetLayout(layout);
        ASSERT_TRUE(m_descriptorLayout);
        RHIPipelineLayoutDesc pipelineLayout;
        pipelineLayout.setLayouts = {m_descriptorLayout.Get()};
        m_pipelineLayout = m_device->CreatePipelineLayout(pipelineLayout);
        ASSERT_TRUE(m_pipelineLayout);

        RHIRayTracingShaderGroupDesc generationGroup;
        generationGroup.type = RHIRayTracingShaderGroupType::General;
        generationGroup.exportName = "ProbeRayGen";
        generationGroup.generalShader = rayGen.Get();
        RHIRayTracingShaderGroupDesc missGroup;
        missGroup.type = RHIRayTracingShaderGroupType::General;
        missGroup.exportName = "ProbeMiss";
        missGroup.generalShader = miss.Get();
        RHIRayTracingShaderGroupDesc hitGroup;
        hitGroup.type = RHIRayTracingShaderGroupType::TrianglesHitGroup;
        hitGroup.exportName = "ProbeHitGroup";
        hitGroup.closestHitShader = closestHit.Get();
        RHIRayTracingPipelineDesc pipeline;
        pipeline.pipelineLayout = m_pipelineLayout.Get();
        pipeline.shaderGroups = {generationGroup, missGroup, hitGroup};
        pipeline.maxRecursionDepth = 1;
        pipeline.maxPayloadSize = 16;
        pipeline.maxAttributeSize = 8;
        m_pipeline = m_device->CreateRayTracingPipeline(pipeline);
        ASSERT_TRUE(m_pipeline);

        RHIShaderTableDesc table;
        table.rayTracingPipelineOwner = m_pipeline;
        table.rayGenerationRecords.push_back(RHIShaderTableRecord{0});
        table.missRecords.push_back(RHIShaderTableRecord{1});
        table.hitGroupRecords.push_back(RHIShaderTableRecord{2});
        m_shaderTable = m_device->CreateShaderTable(table);
        ASSERT_TRUE(m_shaderTable);

        const auto reduceFile = file.parent_path() / "ProbeReduce.hlsl";
        std::ifstream reduceInput(reduceFile, std::ios::binary);
        ASSERT_TRUE(reduceInput) << reduceFile;
        const std::string reduceSource{
            std::istreambuf_iterator<char>(reduceInput), std::istreambuf_iterator<char>()};
        ASSERT_FALSE(reduceSource.empty());
        const auto reduce = CompileProbeShader(*m_device, *compiler, reduceFile, reduceSource,
                                               RHIShaderStage::Compute, "ReduceProbeTiles");
        ASSERT_TRUE(reduce);

        RHIDescriptorSetLayoutDesc reduceLayout;
        reduceLayout.AddBinding(0, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Compute);
        reduceLayout.AddBinding(1, RHIBindingType::StorageBuffer, RHIShaderStage::Compute);
        m_reduceDescriptorLayout = m_device->CreateDescriptorSetLayout(reduceLayout);
        ASSERT_TRUE(m_reduceDescriptorLayout);
        RHIPipelineLayoutDesc reducePipelineLayout;
        reducePipelineLayout.setLayouts = {m_reduceDescriptorLayout.Get()};
        m_reducePipelineLayout = m_device->CreatePipelineLayout(reducePipelineLayout);
        ASSERT_TRUE(m_reducePipelineLayout);
        m_reducePipeline = m_device->CreateComputePipeline({reduce.Get(), m_reducePipelineLayout.Get()});
        ASSERT_TRUE(m_reducePipeline);

        RHIQueryPoolDesc timestamps;
        timestamps.type = RHIQueryType::Timestamp;
        timestamps.queueType = RHICommandQueueType::Graphics;
        timestamps.count = 2;
        m_timestamps = m_device->CreateQueryPool(timestamps);
        ASSERT_TRUE(m_timestamps);
        ASSERT_EQ(m_timestamps->GetTimestampFrequency(), capabilities.timestampFrequency);
        ASSERT_GT(m_timestamps->GetTimestampValidBits(), 0U);
        m_fence = m_device->CreateFence(0);
        ASSERT_TRUE(m_fence);
    }

    void ProbeDevice::OpenSurface()
    {
        ASSERT_TRUE(m_device && m_pipeline && m_shaderTable && m_descriptorLayout);
        ASSERT_FALSE(m_window);
        const auto file = std::filesystem::path(RVX_SOURCE_DIR) /
                          "Tests/ProbeVisibilityValidation/ResidentProbe.hlsl";
        std::ifstream input(file, std::ios::binary);
        ASSERT_TRUE(input) << file;
        const std::string source{
            std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
        ASSERT_FALSE(source.empty());
        auto compiler = CreateShaderCompiler();
        ASSERT_TRUE(compiler);

        RHIDescriptorSetLayoutDesc layout;
        layout.AddBinding(0, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Compute);
        layout.AddBinding(1, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Compute);
        layout.AddBinding(2, RHIBindingType::StorageBuffer, RHIShaderStage::Compute);
        layout.AddBinding(3, RHIBindingType::UniformBuffer, RHIShaderStage::Compute);
        m_kernels.computeLayout = m_device->CreateDescriptorSetLayout(layout);
        ASSERT_TRUE(m_kernels.computeLayout);
        RHIPipelineLayoutDesc pipelineLayout;
        pipelineLayout.setLayouts = {m_kernels.computeLayout.Get()};
        m_residentPipelineLayout = m_device->CreatePipelineLayout(pipelineLayout);
        ASSERT_TRUE(m_residentPipelineLayout);

        const auto createPipeline = [&](const char* entry) -> RHIPipelineRef
        {
            const auto compute = CompileProbeShader(*m_device, *compiler, file, source,
                                                    RHIShaderStage::Compute, entry);
            return compute ? m_device->CreateComputePipeline({compute.Get(), m_residentPipelineLayout.Get()})
                           : RHIPipelineRef{};
        };
        m_invalidReduction = createPipeline("RejectProbeSites");
        ASSERT_TRUE(m_invalidReduction);
        m_kernels.plan = createPipeline("PlanProbeSites");
        m_kernels.reduce = createPipeline("ReduceProbeSites");
        m_kernels.resolve = createPipeline("ResolveProbeSites");
        m_kernels.compact = createPipeline("CompactProbeSites");
        m_kernels.scatter = createPipeline("ScatterProbeSites");
        ASSERT_TRUE(m_kernels.plan && m_kernels.reduce && m_kernels.resolve &&
                    m_kernels.compact && m_kernels.scatter);
        m_kernels.tracePipelineLayout = m_pipelineLayout;
        m_kernels.computePipelineLayout = m_residentPipelineLayout;
        m_kernels.traceLayout = m_descriptorLayout;
        m_kernels.trace = m_pipeline;
        m_kernels.table = m_shaderTable;

        m_window = std::make_unique<ProbeWindow>();
        const auto surface = m_window->Open();
        ASSERT_TRUE(surface.IsValid()) << "Could not create hidden 2560x1440 probe test surface";
        ASSERT_TRUE(m_context.CreateSwapChain(surface));
    }

    void ProbeDevice::SetGeometry(std::span<const std::array<float32, 3>> vertices)
    {
        static_assert(sizeof(std::array<float32, 3>) == 3 * sizeof(float32));
        ASSERT_TRUE(m_device && m_fence);
        ASSERT_FALSE(vertices.empty());
        ASSERT_EQ(vertices.size() % 3, 0U);
        ASSERT_LE(vertices.size(), std::numeric_limits<uint32>::max());

        const auto upload = CreateBuffer(
            *m_device, vertices.size_bytes(),
            RHIBufferUsage::Vertex | RHIBufferUsage::AccelerationStructureInput |
                RHIBufferUsage::DeviceAddress,
            RHIMemoryType::Upload, sizeof(vertices[0]));
        ASSERT_TRUE(upload);
        ASSERT_TRUE(WriteUpload(*upload, vertices.data(), vertices.size_bytes()));

        RHIRayTracingGeometryDesc geometry;
        geometry.flags = RHIRayTracingGeometryFlags::Opaque;
        geometry.triangles.vertexBuffer = upload.Get();
        geometry.triangles.vertexStride = sizeof(vertices[0]);
        geometry.triangles.vertexFormat = RHIFormat::RGB32_FLOAT;
        geometry.triangles.vertexCount = static_cast<uint32>(vertices.size());
        RHIBottomLevelASDesc bottomLevel;
        bottomLevel.geometries = {geometry};
        const auto bottomSize = m_device->GetBottomLevelASBuildSizes(bottomLevel);
        ASSERT_TRUE(bottomSize.IsValid());
        auto blas = m_device->CreateAccelerationStructure({
            .type = RHIAccelerationStructureType::BottomLevel,
            .size = bottomSize.accelerationStructureSize,
            .debugName = "ProbeVisibilityBLAS",
        });
        ASSERT_TRUE(blas);

        RHIRayTracingInstanceDesc instance;
        instance.bottomLevel = blas.Get();
        instance.flags = RHIRayTracingInstanceFlags::TriangleCullDisable;
        const auto record = PackRHIRayTracingInstanceRecord(instance, blas->GetGPUVirtualAddress());
        const auto instances = CreateBuffer(
            *m_device, sizeof(record),
            RHIBufferUsage::ShaderResource | RHIBufferUsage::AccelerationStructureInput |
                RHIBufferUsage::DeviceAddress,
            RHIMemoryType::Upload, sizeof(record));
        ASSERT_TRUE(instances);
        ASSERT_TRUE(WriteUpload(*instances, &record, sizeof(record)));

        RHITopLevelASDesc topLevel;
        topLevel.instanceBuffer = instances.Get();
        topLevel.instanceCount = 1;
        const auto topSize = m_device->GetTopLevelASBuildSizes(topLevel);
        ASSERT_TRUE(topSize.IsValid());
        auto tlas = m_device->CreateAccelerationStructure({
            .type = RHIAccelerationStructureType::TopLevel,
            .size = topSize.accelerationStructureSize,
            .debugName = "ProbeVisibilityTLAS",
        });
        ASSERT_TRUE(tlas);

        const auto scratchUsage = RHIBufferUsage::UnorderedAccess | RHIBufferUsage::DeviceAddress;
        const auto bottomScratch = CreateBuffer(
            *m_device, bottomSize.buildScratchSize, scratchUsage, RHIMemoryType::Default);
        const auto topScratch = CreateBuffer(
            *m_device, topSize.buildScratchSize, scratchUsage, RHIMemoryType::Default);
        ASSERT_TRUE(bottomScratch && topScratch);
        const auto commands = m_device->CreateCommandContext(RHICommandQueueType::Graphics);
        ASSERT_TRUE(commands);
        commands->Begin();
        commands->BufferBarrier(bottomScratch.Get(), RHIResourceState::Common, RHIResourceState::UnorderedAccess);
        commands->BuildBottomLevelAccelerationStructure(blas.Get(), bottomLevel, bottomScratch.Get());
        commands->BufferBarrier(topScratch.Get(), RHIResourceState::Common, RHIResourceState::UnorderedAccess);
        commands->BuildTopLevelAccelerationStructure(tlas.Get(), topLevel, topScratch.Get());
        commands->End();
        ASSERT_NO_FATAL_FAILURE(SubmitAndWait(*commands));
        m_tlas = std::move(tlas);
        m_blas = std::move(blas);
        ++m_geometryGeneration;
    }

    void ProbeDevice::Dispatch(std::span<const ProbeWord> input,
                               std::array<uint32, 4> constants,
                               std::span<ProbeWord> output,
                               double& gpuMs)
    {
        ASSERT_NO_FATAL_FAILURE(DispatchImpl(input, constants, output, gpuMs, false));
    }

    void ProbeDevice::DispatchReduced(std::span<const ProbeWord> input,
                                      std::array<uint32, 4> constants,
                                      std::span<ProbeWord> output,
                                      double& gpuMs)
    {
        gpuMs = 0.0;
        const std::array<uint32, 4> tiledMode{5, 32, 16, 0};
        ASSERT_EQ(constants, tiledMode);
        ASSERT_LE(output.size(), RVX_PROBE_MAX_RECEIVERS);
        ASSERT_EQ(input.size(), output.size() + 1);
        ASSERT_TRUE(m_reduceDescriptorLayout && m_reducePipeline);
        ASSERT_NO_FATAL_FAILURE(DispatchImpl(input, constants, output, gpuMs, true));
    }

    void ProbeDevice::DispatchImpl(std::span<const ProbeWord> input,
                                   std::array<uint32, 4> constants,
                                   std::span<ProbeWord> output,
                                   double& gpuMs, bool reduce)
    {
        static_assert(sizeof(ProbeWord) == 16 && sizeof(constants) == 16);
        gpuMs = 0.0;
        ASSERT_TRUE(m_device && m_fence && m_tlas && m_blas && m_shaderTable && m_timestamps);
        ASSERT_FALSE(input.empty());
        ASSERT_FALSE(output.empty());
        ASSERT_LE(input.size(), std::numeric_limits<uint32>::max());
        const uint64 tileCount = uint64{output.size()} * (reduce ? RVX_PROBE_TILES : 1U);
        ASSERT_LE(tileCount, RVX_PROBE_MAX_DISPATCH_RAYS);

        const auto inputBuffer = CreateBuffer(
            *m_device, input.size_bytes(), RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource,
            RHIMemoryType::Upload, sizeof(ProbeWord));
        const auto tiles = CreateBuffer(
            *m_device, tileCount * sizeof(ProbeWord),
            RHIBufferUsage::Structured | RHIBufferUsage::UnorderedAccess |
                (reduce ? RHIBufferUsage::ShaderResource : RHIBufferUsage::CopySrc),
            RHIMemoryType::Default, sizeof(ProbeWord));
        const auto params = CreateBuffer(
            *m_device, RVX_PROBE_CONSTANT_BUFFER_BYTES, RHIBufferUsage::Constant, RHIMemoryType::Upload);
        ASSERT_TRUE(inputBuffer && tiles && params);
        ASSERT_TRUE(WriteUpload(*inputBuffer, input.data(), input.size_bytes()));
        std::array<uint32, RVX_PROBE_CONSTANT_BUFFER_BYTES / sizeof(uint32)> padded{};
        std::memcpy(padded.data(), constants.data(), sizeof(constants));
        ASSERT_TRUE(WriteUpload(*params, padded.data(), sizeof(padded)));

        const auto readback = CreateBuffer(
            *m_device, output.size_bytes(), RHIBufferUsage::CopyDst, RHIMemoryType::Readback);
        std::array<uint64, 2> timing{};
        const auto timingReadback = CreateBuffer(
            *m_device, sizeof(timing), RHIBufferUsage::CopyDst, RHIMemoryType::Readback);
        ASSERT_TRUE(readback && timingReadback);

        RHIDescriptorSetDesc descriptor;
        descriptor.SetLayout(m_descriptorLayout.Get())
            .BindAccelerationStructure(0, m_tlas.Get())
            .BindBuffer(1, tiles.Get())
            .BindBuffer(2, params.Get(), 0, RVX_PROBE_CONSTANT_BUFFER_BYTES)
            .BindBuffer(3, inputBuffer.Get());
        const auto set = m_device->CreateDescriptorSet(descriptor);
        ASSERT_TRUE(set);

        RHIBufferRef reduced;
        RHIDescriptorSetRef reduceSet;
        if (reduce)
        {
            reduced = CreateBuffer(
                *m_device, output.size_bytes(),
                RHIBufferUsage::Structured | RHIBufferUsage::UnorderedAccess | RHIBufferUsage::CopySrc,
                RHIMemoryType::Default, sizeof(ProbeWord));
            ASSERT_TRUE(reduced);
            RHIDescriptorSetDesc reduceDescriptor;
            reduceDescriptor.SetLayout(m_reduceDescriptorLayout.Get())
                .BindBuffer(0, tiles.Get())
                .BindBuffer(1, reduced.Get());
            reduceSet = m_device->CreateDescriptorSet(reduceDescriptor);
            ASSERT_TRUE(reduceSet);
        }

        // DX12 batches transitions until a GPU command or End(). Submit the
        // initial transition separately to exclude it from the timestamps.
        const auto prepare = m_device->CreateCommandContext(RHICommandQueueType::Graphics);
        ASSERT_TRUE(prepare);
        prepare->Begin();
        prepare->BufferBarrier(tiles.Get(), RHIResourceState::Common, RHIResourceState::UnorderedAccess);
        if (reduce)
            prepare->BufferBarrier(reduced.Get(), RHIResourceState::Common, RHIResourceState::UnorderedAccess);
        prepare->End();
        ASSERT_NO_FATAL_FAILURE(SubmitAndWait(*prepare));

        const auto commands = m_device->CreateCommandContext(RHICommandQueueType::Graphics);
        ASSERT_TRUE(commands);
        commands->Begin();
        commands->SetPipeline(m_pipeline.Get());
        commands->SetDescriptorSet(0, set.Get());
        const bool started = commands->TryWriteTimestamp(m_timestamps.Get(), 0);
        commands->DispatchRays({m_shaderTable.Get(), static_cast<uint32>(tileCount), 1, 1});
        if (reduce)
        {
            commands->BufferBarrier(tiles.Get(), RHIResourceState::UnorderedAccess, RHIResourceState::ShaderResource);
            commands->SetPipeline(m_reducePipeline.Get());
            commands->SetDescriptorSet(0, reduceSet.Get());
            commands->Dispatch(static_cast<uint32>(output.size()), 1, 1);
        }
        const bool stopped = commands->TryWriteTimestamp(m_timestamps.Get(), 1);
        const bool resolved = started && stopped && commands->TryResolveQueries(
            m_timestamps.Get(), 0, 2, timingReadback.Get(), 0);
        auto* copySource = reduce ? reduced.Get() : tiles.Get();
        commands->BufferBarrier(copySource, RHIResourceState::UnorderedAccess, RHIResourceState::CopySource);
        commands->CopyBuffer(copySource, readback.Get(), 0, 0, output.size_bytes());
        commands->End();
        ASSERT_TRUE(resolved);
        ASSERT_NO_FATAL_FAILURE(SubmitAndWait(*commands));

        const void* mapped = timingReadback->Map();
        ASSERT_TRUE(mapped);
        std::memcpy(timing.data(), mapped, sizeof(timing));
        timingReadback->Unmap();
        ASSERT_NE(timing[0], 0U);
        ASSERT_NE(timing[1], 0U);
        const uint64 ticks = CalculateRHITimestampElapsedDelta(
            timing[0], timing[1], m_timestamps->GetTimestampValidBits());
        ASSERT_GT(ticks, 0U);

        mapped = readback->Map();
        ASSERT_TRUE(mapped);
        std::memcpy(output.data(), mapped, output.size_bytes());
        readback->Unmap();
        gpuMs = 1000.0 * static_cast<double>(ticks) /
                static_cast<double>(m_timestamps->GetTimestampFrequency());
    }

    void ProbeDevice::SubmitAndWait(RHICommandContext& commands)
    {
        const uint64 completion = m_device->SubmitCommandContext(&commands, m_fence.Get());
        if (completion != 0)
            m_device->WaitForFence(m_fence.Get(), completion);
        if (completion == 0 || m_fence->GetCompletedValue() < completion)
        {
            // Keep the caller's live resources in scope during cleanup.
            m_device->WaitIdle();
            FAIL() << "Could not confirm completion of the probe submission";
        }
        ASSERT_EQ(m_device->QueryRuntimeStatus(), RHIDeviceRuntimeStatus::Ready);
    }

    void ProbeDevice::Validate()
    {
        ASSERT_TRUE(m_device);
        EXPECT_EQ(m_device->QueryRuntimeStatus(), RHIDeviceRuntimeStatus::Ready);
        const auto diagnostics = m_device->GetNativeValidationDiagnostics();
        EXPECT_TRUE(diagnostics.available && diagnostics.enabled && diagnostics.readComplete);
        EXPECT_EQ(diagnostics.warningCount, 0U);
        EXPECT_EQ(diagnostics.errorCount, 0U);
        EXPECT_EQ(diagnostics.corruptionCount, 0U);
    }
}
