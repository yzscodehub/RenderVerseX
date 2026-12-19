#include "Common/GpuTestUtils.h"
#include "ShaderCompiler/ShaderCompiler.h"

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

TEST(RayTracedDiffuseGIValidation, HardwareOneBouncePreservesEnergyAndVisibility)
{
    RHIDeviceDesc desc;
    desc.enableDebugLayer = true;
    auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, desc);
    ASSERT_TRUE(device) << "This opt-in qualification requires a DX12 hardware device";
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
        options.targetBackend = RHIBackendType::DX12;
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
    vd.size = sizeof(positions); vd.stride = 12;
    vd.usage = RHIBufferUsage::Vertex | RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource |
        RHIBufferUsage::AccelerationStructureInput | RHIBufferUsage::DeviceAddress;
    vd.memoryType = RHIMemoryType::Upload;
    auto vertices = device->CreateBuffer(vd); ASSERT_TRUE(vertices);
    void* mapped = vertices->Map(); ASSERT_TRUE(mapped);
    std::memcpy(mapped, positions.data(), sizeof(positions)); vertices->Unmap();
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
    std::memcpy(mapped, records.data(), sizeof(records)); instances->Unmap();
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
    build->BufferBarrier(blasScratch.Get(), RHIResourceState::Common, RHIResourceState::UnorderedAccess);
    build->BuildBottomLevelAccelerationStructure(blas.Get(), bd, blasScratch.Get());
    build->BufferBarrier(tlasScratch.Get(), RHIResourceState::Common, RHIResourceState::UnorderedAccess);
    build->BuildTopLevelAccelerationStructure(tlas.Get(), td, tlasScratch.Get()); build->End();
    auto fence = device->CreateFence(0); ASSERT_TRUE(fence);
    const auto built = device->SubmitCommandContext(build.Get(), fence.Get()); ASSERT_NE(built, 0u);
    device->WaitForFence(fence.Get(), built);

    struct Constants
    {
        std::array<float32, 4> environment{1,1,1,0};
        std::array<float32, 4> reflectance[2]{{0.8f,0.2f,0.1f,1},{0,0,0,1}};
        std::array<float32, 4> emission[2]{{0,0,0,0.5f},{0,0,0,0.5f}};
        std::array<uint32, 4> options{32,17,1,0};
        std::array<float32, 4> compositeScene{10,20,30,2};
        std::array<float32, 4> compositeBaseline{2,3,4,0};
        std::array<float32, 4> compositeReflectance{0.5f,0.25f,0.125f,0};
    };
    static_assert(sizeof(Constants) == 144);
    struct Result { std::array<float32,4> irradiance{}; std::array<uint32,4> counters{}; };
    static_assert(sizeof(Result) == 32);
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
        RHIBufferDesc cbd; cbd.size = 256; cbd.usage = RHIBufferUsage::Constant; cbd.memoryType = RHIMemoryType::Upload;
        auto cb = device->CreateBuffer(cbd); ASSERT_TRUE(cb);
        mapped = cb->Map(); ASSERT_TRUE(mapped); std::memset(mapped,0,256);
        std::memcpy(mapped,&constants,sizeof(constants)); cb->Unmap();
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
        commands->BufferBarrier(output.Get(),RHIResourceState::Common,RHIResourceState::UnorderedAccess);
        commands->SetPipeline(pipeline.Get()); commands->SetDescriptorSet(0,set.Get());
        commands->DispatchRays({table.Get(),1,1,1});
        commands->BufferBarrier(output.Get(),RHIResourceState::UnorderedAccess,RHIResourceState::CopySource);
        commands->CopyBuffer(output.Get(),readback.Get(),0,0,sizeof(Result)); commands->End();
        const auto submitted = device->SubmitCommandContext(commands.Get(),fence.Get()); ASSERT_NE(submitted,0u);
        device->WaitForFence(fence.Get(),submitted); ASSERT_GE(fence->GetCompletedValue(),submitted);
        Result result; mapped = readback->Map(); ASSERT_TRUE(mapped);
        std::memcpy(&result,mapped,sizeof(result)); readback->Unmap();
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
    EXPECT_EQ(device->QueryRuntimeStatus(),RHIDeviceRuntimeStatus::Ready);
    const auto diagnostics = device->GetNativeValidationDiagnostics();
    EXPECT_TRUE(diagnostics.available && diagnostics.enabled && diagnostics.readComplete);
    EXPECT_EQ(diagnostics.warningCount,0u); EXPECT_EQ(diagnostics.errorCount,0u); EXPECT_EQ(diagnostics.corruptionCount,0u);
}
