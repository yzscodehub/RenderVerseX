#include "Common/GpuTestUtils.h"
#include "ShaderCompiler/ShaderCompiler.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <numbers>
#include <string>

using namespace RVX;

namespace
{
#if defined(RVX_TEST_VULKAN_GI) && RVX_TEST_VULKAN_GI
    constexpr auto TestBackend = RHIBackendType::Vulkan;
#else
    constexpr auto TestBackend = RHIBackendType::DX12;
#endif

    // Independent quadrature in receiver cosine u. Radius squared at the
    // bounce is 1/u^2 - 1. Irradiance from a point source is I*h/d^3.
    // Lambert reflection divides by pi and azimuth integration contributes 2*pi.
    double IntegratePointTransfer(double height)
    {
        constexpr int steps = 16384;
        double transfer = 0.0;
        for (int i = 0; i < steps; ++i)
        {
            const double u = (i + 0.5) / steps;
            const double distanceSquared = 1.0 / (u * u) - 1.0 + height * height;
            transfer += u / (distanceSquared * std::sqrt(distanceSquared));
        }
        return transfer * 2.0 * height / steps;
    }
}

#if defined(RVX_TEST_VULKAN_GI) && RVX_TEST_VULKAN_GI
TEST(VulkanDiffuseGITransportValidation, HardwareOneBouncePreservesEnergyAndVisibility)
#else
TEST(RayTracedDiffuseGIValidation, HardwareOneBouncePreservesEnergyAndVisibility)
#endif
{
    RHIDeviceDesc desc;
    desc.enableDebugLayer = true;
    desc.allowSoftwareAdapter = false;
    auto device = CreateRHIDevice(TestBackend, desc);
    ASSERT_TRUE(device) << "The opt-in transport qualification requires the selected hardware backend";
    ASSERT_TRUE(RVX::Test::IsHardwareGpuDevice(device));
    ASSERT_TRUE(device->GetCapabilities().supportsRaytracingPipeline);

    const auto file = std::filesystem::path(RVX_SOURCE_DIR) /
        "Tests/RayTracedDiffuseGIValidation/TransportFixture.hlsl";
    ASSERT_TRUE(std::filesystem::is_regular_file(file));
    std::ifstream input(file, std::ios::binary);
    ASSERT_TRUE(input);
    const std::string source{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    ASSERT_FALSE(source.empty());
    auto compiler = CreateShaderCompiler(); ASSERT_TRUE(compiler);
    const std::string path = file.string();
    const auto compile = [&](RHIShaderStage stage, const char* entry)
    {
        ShaderCompileOptions options;
        options.stage = stage; options.entryPoint = entry;
        options.sourceCode = source.c_str();
        options.sourcePath = path.c_str(); options.targetProfile = "lib_6_3";
        options.targetBackend = TestBackend;
        const auto result = compiler->Compile(options);
        if (!result.success) { ADD_FAILURE() << result.errorMessage; return RHIShaderRef{}; }
        RHIShaderDesc shaderDesc;
        shaderDesc.stage = stage; shaderDesc.entryPoint = entry;
        shaderDesc.bytecode = result.bytecode.data(); shaderDesc.bytecodeSize = result.bytecode.size();
        return device->CreateShader(shaderDesc);
    };
    auto rayGen = compile(RHIShaderStage::RayGeneration, "DiffuseGIRayGen");
    auto miss = compile(RHIShaderStage::Miss, "DiffuseGIMiss");
    auto closest = compile(RHIShaderStage::ClosestHit, "DiffuseGIClosestHit");
    auto any = compile(RHIShaderStage::AnyHit, "DiffuseGIAnyHit");
    ASSERT_TRUE(rayGen && miss && closest && any);
    RHIDescriptorSetLayoutDesc ld;
    ld.AddBinding(0, RHIBindingType::AccelerationStructure, RHIShaderStage::AllRayTracing);
    ld.AddBinding(1, RHIBindingType::StorageBuffer, RHIShaderStage::AllRayTracing);
    ld.AddBinding(2, RHIBindingType::UniformBuffer, RHIShaderStage::AllRayTracing);
    ld.AddBinding(3, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::AllRayTracing);
    auto layout = device->CreateDescriptorSetLayout(ld); ASSERT_TRUE(layout);
    RHIPipelineLayoutDesc pld; pld.setLayouts = {layout.Get()};
    auto pipelineLayout = device->CreatePipelineLayout(pld); ASSERT_TRUE(pipelineLayout);
    RHIRayTracingShaderGroupDesc rg, mg, hg;
    rg.type = RHIRayTracingShaderGroupType::General; rg.exportName = "DiffuseGIRayGen"; rg.generalShader = rayGen.Get();
    mg.type = RHIRayTracingShaderGroupType::General; mg.exportName = "DiffuseGIMiss"; mg.generalShader = miss.Get();
    hg.type = RHIRayTracingShaderGroupType::TrianglesHitGroup; hg.exportName = "DiffuseGIHitGroup";
    hg.closestHitShader = closest.Get(); hg.anyHitShader = any.Get();
    RHIRayTracingPipelineDesc pd;
    pd.pipelineLayout = pipelineLayout.Get(); pd.shaderGroups = {rg, mg, hg};
    pd.maxRecursionDepth = 1; // Both rays are sequential in ray generation.
    pd.maxPayloadSize = 64; pd.maxAttributeSize = 8;
    auto pipeline = device->CreateRayTracingPipeline(pd); ASSERT_TRUE(pipeline);
    RHIShaderTableDesc stdesc;
    stdesc.rayTracingPipelineOwner = pipeline;
    stdesc.rayGenerationRecords.push_back(RHIShaderTableRecord{0});
    stdesc.missRecords.push_back(RHIShaderTableRecord{1});
    stdesc.hitGroupRecords.push_back(RHIShaderTableRecord{2});
    auto table = device->CreateShaderTable(stdesc); ASSERT_TRUE(table);

    const std::array<float32, 9> positions{-1000,-1000,1, 0,1000,1, 1000,-1000,1};
    RHIBufferDesc vd;
    vd.size = sizeof(positions); vd.stride = sizeof(float32);
    // The closest-hit shader reads packed scalar positions. The AS consumes
    // three scalars per vertex through the independent triangle stride.
    vd.usage = RHIBufferUsage::Vertex | RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource |
        RHIBufferUsage::AccelerationStructureInput | RHIBufferUsage::DeviceAddress;
    vd.memoryType = RHIMemoryType::Upload;
    auto vertices = device->CreateBuffer(vd); ASSERT_TRUE(vertices);
    void* mapped = vertices->Map(); ASSERT_TRUE(mapped);
    std::memcpy(mapped, positions.data(), sizeof(positions));
    ASSERT_TRUE(vertices->CommitMappedWrite());
    RHIRayTracingGeometryDesc geometry;
    geometry.flags = RHIRayTracingGeometryFlags::None;
    geometry.triangles.vertexBuffer = vertices.Get(); geometry.triangles.vertexStride = 12;
    geometry.triangles.vertexFormat = RHIFormat::RGB32_FLOAT; geometry.triangles.vertexCount = 3;
    RHIBottomLevelASDesc bd; bd.geometries = {geometry};
    const auto bs = device->GetBottomLevelASBuildSizes(bd); ASSERT_TRUE(bs.IsValid());
    RHIAccelerationStructureDesc asd; asd.type = RHIAccelerationStructureType::BottomLevel;
    asd.size = bs.accelerationStructureSize;
    auto blas = device->CreateAccelerationStructure(asd); ASSERT_TRUE(blas);
    RHIBufferDesc scratchDesc; scratchDesc.size = bs.buildScratchSize;
    scratchDesc.usage = RHIBufferUsage::UnorderedAccess | RHIBufferUsage::DeviceAddress;
    auto blasScratch = device->CreateBuffer(scratchDesc); ASSERT_TRUE(blasScratch);
    std::array<RHIRayTracingInstanceRecord, 2> records;
    for (uint32 i = 0; i < 2; ++i)
    {
        RHIRayTracingInstanceDesc instance;
        instance.bottomLevel = blas.Get(); instance.instanceId = i; instance.instanceMask = 1u << i;
        instance.flags = RHIRayTracingInstanceFlags::TriangleCullDisable;
        instance.transform[11] = i == 0 ? 0.0f : -2.0f;
        records[i] = PackRHIRayTracingInstanceRecord(instance, blas->GetGPUVirtualAddress());
    }
    RHIBufferDesc id;
    id.size = sizeof(records); id.stride = sizeof(records[0]); id.memoryType = RHIMemoryType::Upload;
    id.usage = RHIBufferUsage::ShaderResource | RHIBufferUsage::AccelerationStructureInput | RHIBufferUsage::DeviceAddress;
    auto instances = device->CreateBuffer(id); ASSERT_TRUE(instances);
    mapped = instances->Map(); ASSERT_TRUE(mapped);
    std::memcpy(mapped, records.data(), sizeof(records));
    ASSERT_TRUE(instances->CommitMappedWrite());
    RHITopLevelASDesc td; td.instanceBuffer = instances.Get(); td.instanceCount = 2;
    const auto ts = device->GetTopLevelASBuildSizes(td);
    ASSERT_TRUE(ts.IsValid()) << "result=" << ts.accelerationStructureSize
        << " buildScratch=" << ts.buildScratchSize << " updateScratch=" << ts.updateScratchSize;
    asd.type = RHIAccelerationStructureType::TopLevel; asd.size = ts.accelerationStructureSize;
    auto tlas = device->CreateAccelerationStructure(asd); ASSERT_TRUE(tlas);
    scratchDesc.size = ts.buildScratchSize;
    auto tlasScratch = device->CreateBuffer(scratchDesc); ASSERT_TRUE(tlasScratch);
    auto build = device->CreateCommandContext(RHICommandQueueType::Graphics); ASSERT_TRUE(build);
    build->Begin();
    if constexpr (TestBackend == RHIBackendType::Vulkan)
    {
        build->BufferBarrier(vertices.Get(), RHIResourceState::Common,
                             RHIResourceState::AccelerationStructureBuildRead);
        build->BufferBarrier(instances.Get(), RHIResourceState::Common,
                             RHIResourceState::AccelerationStructureBuildRead);
    }
    build->BufferBarrier(blasScratch.Get(), RHIResourceState::Common, RHIResourceState::UnorderedAccess);
    build->BuildBottomLevelAccelerationStructure(blas.Get(), bd, blasScratch.Get());
    build->BufferBarrier(tlasScratch.Get(), RHIResourceState::Common, RHIResourceState::UnorderedAccess);
    build->BuildTopLevelAccelerationStructure(tlas.Get(), td, tlasScratch.Get());
    if constexpr (TestBackend == RHIBackendType::Vulkan)
        build->BufferBarrier(MakeRHIBufferBarrier(vertices.Get(),
            MakeRHIAccessSnapshot(RHIResourceState::AccelerationStructureBuildRead),
            MakeRHIAccessSnapshot(RHIResourceState::ShaderResource, RHIShaderStage::ClosestHit)));
    build->End();
    auto fence = device->CreateFence(0); ASSERT_TRUE(fence);
    const auto built = device->SubmitCommandContext(build.Get(), fence.Get()); ASSERT_NE(built, 0u);
    device->WaitForFence(fence.Get(), built);
    ASSERT_GE(fence->GetCompletedValue(), built);

    struct Constants
    {
        std::array<float32, 4> environment{1,1,1,0};
        std::array<float32, 4> reflectance[2]{{0.8f,0.2f,0.1f,1},{0,0,0,1}};
        std::array<float32, 4> emission[2]{{0,0,0,0.5f},{0,0,0,0.5f}};
        std::array<uint32, 4> options{32,17,1,0};
        std::array<float32, 4> compositeScene{10,20,30,2};
        std::array<float32, 4> compositeBaseline{2,3,4,0};
        std::array<float32, 4> compositeReflectance{0.5f,0.25f,0.125f,0};
        std::array<float32, 4> pointPosition[2]{};
        std::array<float32, 4> radiantIntensity[2]{};
    };
    static_assert(sizeof(Constants) == 208);
    struct Result { std::array<float32,4> irradiance{}; std::array<uint32,4> counters{}; };
    static_assert(sizeof(Result) == 32);
    const auto dispatch = [&](const Constants& constants, Result& result)
    {
        RHIBufferDesc cbd; cbd.size = 256; cbd.usage = RHIBufferUsage::Constant; cbd.memoryType = RHIMemoryType::Upload;
        auto cb = device->CreateBuffer(cbd); ASSERT_TRUE(cb);
        mapped = cb->Map(); ASSERT_TRUE(mapped); std::memset(mapped,0,256);
        std::memcpy(mapped,&constants,sizeof(constants));
        ASSERT_TRUE(cb->CommitMappedWrite());
        RHIBufferDesc od; od.size = sizeof(Result); od.stride = sizeof(Result);
        od.usage = RHIBufferUsage::Structured | RHIBufferUsage::UnorderedAccess | RHIBufferUsage::CopySrc;
        auto output = device->CreateBuffer(od); ASSERT_TRUE(output);
        RHIBufferDesc rd; rd.size = sizeof(Result); rd.usage = RHIBufferUsage::CopyDst; rd.memoryType = RHIMemoryType::Readback;
        auto readback = device->CreateBuffer(rd); ASSERT_TRUE(readback);
        RHIDescriptorSetDesc ds;
        ds.SetLayout(layout.Get()).BindAccelerationStructure(0,tlas.Get()).BindBuffer(1,output.Get())
            .BindBuffer(2,cb.Get(),0,256).BindBuffer(3,vertices.Get());
        auto set = device->CreateDescriptorSet(ds); ASSERT_TRUE(set);
        auto commands = device->CreateCommandContext(RHICommandQueueType::Graphics); ASSERT_TRUE(commands);
        commands->Begin();
        // The legacy Vulkan UAV state uses a compute scope. Use ray-generation
        // access for the dispatch-to-copy dependency on this graphics queue.
        const auto commonAccess = MakeRHIAccessSnapshot(RHIResourceState::Common);
        const auto rayOutputAccess = MakeRHIAccessSnapshot(
            RHIResourceState::UnorderedAccess, RHIShaderStage::RayGeneration);
        if constexpr (TestBackend == RHIBackendType::Vulkan)
        {
            commands->BufferBarrier(MakeRHIBufferBarrier(cb.Get(), commonAccess,
                MakeRHIAccessSnapshot(RHIResourceState::ConstantBuffer, RHIShaderStage::AllRayTracing)));
            commands->BufferBarrier(MakeRHIBufferBarrier(output.Get(), commonAccess, rayOutputAccess));
        }
        else
            commands->BufferBarrier(output.Get(),RHIResourceState::Common,RHIResourceState::UnorderedAccess);
        commands->SetPipeline(pipeline.Get()); commands->SetDescriptorSet(0,set.Get());
        commands->DispatchRays({table.Get(),1,1,1});
        if constexpr (TestBackend == RHIBackendType::Vulkan)
            commands->BufferBarrier(MakeRHIBufferBarrier(output.Get(), rayOutputAccess,
                MakeRHIAccessSnapshot(RHIResourceState::CopySource)));
        else
            commands->BufferBarrier(output.Get(),RHIResourceState::UnorderedAccess,RHIResourceState::CopySource);
        commands->CopyBuffer(output.Get(),readback.Get(),0,0,sizeof(Result)); commands->End();
        const auto submitted = device->SubmitCommandContext(commands.Get(),fence.Get()); ASSERT_NE(submitted,0u);
        device->WaitForFence(fence.Get(),submitted); ASSERT_GE(fence->GetCompletedValue(),submitted);
        mapped = readback->Map(); ASSERT_TRUE(mapped);
        std::memcpy(&result,mapped,sizeof(result)); readback->Unmap();
    };

    // Exact reference per case: constant illumination makes every cosine
    // sample identical. Geometry still controls whether the source is visible.
    const std::array<const char*, 21> names{
        "sky escape", "colored diffuse bounce", "no light", "enclosed sky",
        "primary emission", "terminal emitter bounce", "alpha cutout", "HDR", "invalid material",
        "diffuse replacement preserves other lighting", "occluded diffuse removes baseline",
        "invalid baseline rejected", "invalid pre-exposure rejected",
        "rough reflection open environment", "rough reflection enclosed dark sky",
        "rough reflection emissive hit", "combined indirect replacement", "combined excess baseline rejected",
        "MIS constant environment", "MIS bright azimuth sector", "MIS empty proposal"};
    for (uint32 test = 0; test < names.size(); ++test)
    {
        SCOPED_TRACE(names[test]);
        Constants constants;
        std::array<double,3> incoming{0.8,0.2,0.1};
        uint32 expectedPrimary = 32, expectedSecondary = 32, expectedEscapes = 0;
        if (test == 0) { constants.options[2] = 4; incoming = {1,1,1}; expectedPrimary = expectedSecondary = 0; expectedEscapes = 32; }
        if (test == 2) { constants.environment = {0,0,0,0}; incoming = {0,0,0}; }
        if (test == 3) { constants.options[2] = 3; incoming = {0,0,0}; }
        if (test == 4) { constants.environment = {0,0,0,0}; constants.emission[0] = {0.25f,0.5f,2,0.5f}; incoming = {0.25,0.5,2}; }
        if (test == 5) { constants.options[2] = 3; constants.emission[1] = {1,2,4,0.5f}; incoming = {0.8,0.4,0.4}; }
        if (test == 6) { constants.options[3] = 1; constants.reflectance[0][3] = 0;
            incoming = {1,1,1}; expectedPrimary = expectedSecondary = 0; expectedEscapes = 32; }
        if (test == 7) { constants.environment = {100,50,25,0}; incoming = {80,10,2.5}; }
        if (test == 8) constants.reflectance[0][0] = std::numeric_limits<float32>::quiet_NaN();
        if (test >= 9 && test < 13)
        {
            constants.options[3] = 2;
            constants.options[2] = test == 10 ? 3 : 4;
            expectedPrimary = expectedSecondary = test == 10 ? 32 : 0;
            expectedEscapes = test == 10 ? 0 : 32;
            incoming = test == 10 ? std::array<double,3>{8,17,26} :
                std::array<double,3>{9,17.5,26.25};
            if (test == 11) constants.compositeBaseline[0] = 11;
            if (test == 12) constants.compositeScene[3] = 0;
        }
        if (test >= 13 && test <= 15)
        {
            constants.options[3]=4;
            constants.options[2]=test==13 ? 4 : 3;
            incoming=test==13 ? std::array<double,3>{1,1,1} : std::array<double,3>{0,0,0};
            if(test==15)
            {
                constants.environment={0,0,0,0}; constants.emission[0]={0.25f,0.5f,2,0.5f};
                incoming={0.25,0.5,2};
            }
        }
        if (test >= 16 && test < 18)
        {
            constants.options[3]=8; constants.options[2]=4;
            incoming={7.5+std::numbers::pi,16.75+std::numbers::pi,25.875+std::numbers::pi};
            if(test==17) constants.compositeBaseline[0]=20;
        }
        if (test >= 18)
        {
            constants.options[3] = 16;
            constants.options[2] = test - 18;
        }
        Result result;
        ASSERT_NO_FATAL_FAILURE(dispatch(constants, result));
        if (test >= 18)
        {
            // The bright sector spans pi/2 azimuth over the entire hemisphere.
            // Integrate 16*y dy dphi to obtain 4*pi.
            const double expected = test == 19 ? 4.0 * std::numbers::pi : std::numbers::pi;
            const double expectedSectorSamples = 8192 * (test == 20
                ? 0.25 : 0.75 * 0.25 + 0.25 * 24.0 / 34.0);
            EXPECT_NEAR(result.counters[0], expectedSectorSamples, 3.0);
            EXPECT_EQ(result.counters[2], 0u);
            EXPECT_FLOAT_EQ(result.irradiance[3], 1.0f);
            for (size_t c = 0; c < 3; ++c)
                EXPECT_NEAR(result.irradiance[c], expected, expected * 0.02);
        }
        else if (test == 8 || test == 11 || test == 12 || test == 17)
        {
            EXPECT_EQ(result.counters[2],1u);
            for (float value : result.irradiance) EXPECT_FLOAT_EQ(value,0);
        }
        else
        {
            EXPECT_FLOAT_EQ(result.irradiance[3],1);
            if(test < 13)
            {
                EXPECT_EQ(result.counters[0],expectedPrimary); EXPECT_EQ(result.counters[1],expectedSecondary);
                EXPECT_EQ(result.counters[3],expectedEscapes);
            }
            else
            {
                EXPECT_GT(result.counters[0]+result.counters[3],0u);
                if(test==14 || test==15) EXPECT_EQ(result.counters[3],0u);
            }
            EXPECT_EQ(result.counters[2],0u);
            for (size_t c=0;c<3;++c)
            {
                const double expected = (test >= 9 ? 1.0 : std::numbers::pi) * incoming[c];
                EXPECT_NEAR(result.irradiance[c], expected, std::max(2.0e-5, expected*2.0e-5));
            }
        }
    }

    // A receiver at the origin looks along +Z at a diffuse plane at Z=1.
    // The point light is on the Z axis. Only the bounced contribution is
    // returned. The second instance at Z=-1 may shadow the light segment.
    struct PointCase
    {
        const char* name;
        float lightZ;
        float power = 1.0f;
        bool blocker = false;
        bool cutout = false;
        bool black = false;
    };
    constexpr PointCase cases[] = {
        {"unit separation", 0.0f},
        {"moving light farther away", -2.0f},
        {"opaque blocker", -2.0f, 1.0f, true},
        {"alpha cutout restores light", -2.0f, 1.0f, true, true},
        {"blocker behind the light", -0.5f, 1.0f, true},
        {"light behind bounce surface", 1.5f},
        {"light switched off", -0.5f, 0.0f},
        {"black bounce surface", -0.5f, 1.0f, false, false, true},
        {"doubled source power", -0.5f, 2.0f},
    };
    for (const auto& sample : cases)
    {
        SCOPED_TRACE(sample.name);
        constexpr uint32 sampleCount = 1024;
        Constants constants;
        constants.environment = {};
        constants.pointPosition[0] = {0, 0, sample.lightZ, 0};
        constants.radiantIntensity[0] = {3 * sample.power, 2 * sample.power, sample.power, 0};
        constants.options = {sampleCount, 17, sample.blocker ? 3u : 1u,
                             32u | (sample.cutout ? 1u : 0u)};
        if (sample.cutout)
            constants.reflectance[1][3] = 0;
        if (sample.black)
            constants.reflectance[0] = {0, 0, 0, 1};
        Result result;
        ASSERT_NO_FATAL_FAILURE(dispatch(constants, result));

        const double height = 1.0 - sample.lightZ;
        const bool traceShadow = height > 0.0 && sample.power > 0.0f;
        const bool occluded = sample.blocker && sample.lightZ < -1.0f && !sample.cutout;
        EXPECT_EQ(sampleCount, result.counters[0]);
        EXPECT_EQ(traceShadow ? sampleCount : 0u, result.counters[1]);
        EXPECT_EQ(0u, result.counters[2]);
        EXPECT_EQ(occluded ? sampleCount : 0u, result.counters[3]);
        EXPECT_FLOAT_EQ(1.0f, result.irradiance[3]);

        const double transfer = traceShadow && !occluded ? IntegratePointTransfer(height) : 0.0;
        if (height == 1.0)
            EXPECT_NEAR(transfer, 0.4, 1.0e-8);
        for (size_t channel = 0; channel < 3; ++channel)
        {
            const double expected = transfer * constants.reflectance[0][channel] *
                                    constants.radiantIntensity[0][channel];
            EXPECT_NEAR(expected, result.irradiance[channel], std::max(2.0e-6, expected * 0.001));
        }
    }
    {
        // Both lights share the very same first hit. The blocker divides
        // the two finite segments at Z=-1 and only shadows the blue source.
        constexpr uint32 sampleCount = 1024;
        constexpr uint32 nearLightBit = 1u;
        constexpr uint32 farLightBit = 2u;
        const double red = IntegratePointTransfer(1.5) * 0.8 * 3.0;
        const double blue = IntegratePointTransfer(3.0) * 0.1 * 2.0;
        const auto measure = [&](uint32 lights, bool blocker, bool cutout, Result& result)
        {
            Constants constants;
            constants.environment = {};
            constants.pointPosition[0] = {0, 0, -0.5f, 0};
            constants.pointPosition[1] = {0, 0, -2.0f, 0};
            if (lights & nearLightBit)
                constants.radiantIntensity[0] = {3, 0, 0, 0};
            if (lights & farLightBit)
                constants.radiantIntensity[1] = {0, 0, 2, 0};
            constants.options = {sampleCount, 17, blocker ? 3u : 1u, 32u | (cutout ? 1u : 0u)};
            if (cutout)
                constants.reflectance[1][3] = 0;
            ASSERT_NO_FATAL_FAILURE(dispatch(constants, result));

            const bool nearEnabled = (lights & nearLightBit) != 0;
            const bool farEnabled = (lights & farLightBit) != 0;
            const bool farOccluded = farEnabled && blocker && !cutout;
            EXPECT_EQ(sampleCount, result.counters[0]);
            EXPECT_EQ(sampleCount * (uint32(nearEnabled) + uint32(farEnabled)), result.counters[1]);
            EXPECT_EQ(0u, result.counters[2]);
            EXPECT_EQ(farOccluded ? sampleCount : 0u, result.counters[3]);
            EXPECT_FLOAT_EQ(1.0f, result.irradiance[3]);
            EXPECT_NEAR(result.irradiance[0], nearEnabled ? red : 0.0, red * 0.001);
            EXPECT_FLOAT_EQ(0.0f, result.irradiance[1]);
            EXPECT_NEAR(result.irradiance[2], farEnabled && !farOccluded ? blue : 0.0, blue * 0.001);
        };
        Result off, nearOnly, farOnly, both, blocked, cutout;
        ASSERT_NO_FATAL_FAILURE(measure(0, true, false, off));
        ASSERT_NO_FATAL_FAILURE(measure(nearLightBit, false, false, nearOnly));
        ASSERT_NO_FATAL_FAILURE(measure(farLightBit, false, false, farOnly));
        ASSERT_NO_FATAL_FAILURE(measure(nearLightBit | farLightBit, false, false, both));
        ASSERT_NO_FATAL_FAILURE(measure(nearLightBit | farLightBit, true, false, blocked));
        ASSERT_NO_FATAL_FAILURE(measure(nearLightBit | farLightBit, true, true, cutout));
        for (size_t c = 0; c < 3; ++c)
        {
            EXPECT_FLOAT_EQ(0.0f, off.irradiance[c]);
            EXPECT_FLOAT_EQ(nearOnly.irradiance[c] + farOnly.irradiance[c], both.irradiance[c]);
            EXPECT_FLOAT_EQ(nearOnly.irradiance[c], blocked.irradiance[c]);
            EXPECT_FLOAT_EQ(both.irradiance[c], cutout.irradiance[c]);
        }

        Constants malformed;
        malformed.options = {sampleCount, 17, 1, 32};
        malformed.radiantIntensity[0] = {3, 0, 0, 0};
        malformed.radiantIntensity[1] = {0, 0, std::numeric_limits<float32>::infinity(), 0};
        Result rejected;
        ASSERT_NO_FATAL_FAILURE(dispatch(malformed, rejected));
        EXPECT_EQ((std::array<uint32, 4>{0, 0, 1, 0}), rejected.counters);
        for (float value : rejected.irradiance)
            EXPECT_FLOAT_EQ(0.0f, value);
    }
    {
        // Finite samples can overflow their accumulated transport estimate.
        Constants extreme;
        extreme.options = {1024, 17, 1, 32};
        extreme.radiantIntensity[0] = {std::numeric_limits<float32>::max() / 2, 1, 1, 0};
        Result rejected;
        ASSERT_NO_FATAL_FAILURE(dispatch(extreme, rejected));
        EXPECT_EQ(1u, rejected.counters[2]);
        for (float value : rejected.irradiance)
            EXPECT_FLOAT_EQ(value, 0);
    }
    EXPECT_EQ(device->QueryRuntimeStatus(),RHIDeviceRuntimeStatus::Ready);
    const auto diagnostics = device->GetNativeValidationDiagnostics();
    EXPECT_TRUE(diagnostics.available && diagnostics.enabled && diagnostics.readComplete);
    EXPECT_EQ(diagnostics.warningCount,0u); EXPECT_EQ(diagnostics.errorCount,0u); EXPECT_EQ(diagnostics.corruptionCount,0u);
}
