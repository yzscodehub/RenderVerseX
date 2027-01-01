#pragma once

#include "RHI/RHI.h"
#include "ShaderCompiler/ShaderCompiler.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <limits>
#include <string>
#include <vector>

namespace RVX::Test
{
    /** Native compute check of certified box transport, in world metres.
     * This does not certify a mesh, exercise the raster blend, or trace arbitrary solids. */
    inline void ValidateSolidVolumeNative(
        IRHIDevice& device, const std::filesystem::path& shaderDirectory)
    {
        using F4 = std::array<float32, 4>;
        using D3 = std::array<double, 3>;
        struct Input
        {
            F4 minimumVersion{-0.5f, -0.5f, 0, 1};
            F4 maximumOrientation{0.5f, 0.5f, 0.04f, 1};
            F4 row0{1, 0, 0, 0}, row1{0, 1, 0, 0}, row2{0, 0, 1, 0};
            F4 eyeIor{0, 0, -1, 1.5f};
            F4 entry{};
        };
        struct Output
        {
            F4 positionPath{};
            F4 directionTransmission{};
            F4 entryNormalValid{};
            F4 exitNormalOrdinal{};
        };
        static_assert(sizeof(Input) == 112 && offsetof(Input, eyeIor) == 80);
        static_assert(sizeof(Output) == 64);
        struct Expected
        {
            std::string label;
            bool valid = false;
            D3 position{}, direction{}, entryNormal{}, exitNormal{};
            double path = 0, transmission = 0;
        };
        std::vector<Input> inputs;
        std::vector<Expected> expected;
        const auto add = [&](const Input& input, const Expected& control)
        {
            inputs.push_back(input);
            expected.push_back(control);
            return inputs.size() - 1;
        };
        const auto reject = [&](const char* label, const Input& input)
        {
            return add(input, Expected{label});
        };

        // At 60 degrees from air into n=1.5, sin(theta_t) = 1/sqrt(3).
        // Thus the internal distance is sqrt(3/2) times the plate thickness,
        // and lateral displacement is thickness/sqrt(2). Parallel interfaces
        // restore the incident direction. The unpolarized Fresnel reflectance
        // is 0.0891867128022 at either face; no absorption is included.
        constexpr double sin60 = 0.86602540378443864676;
        constexpr double normalT = 0.9216;
        constexpr double obliqueT = 0.8295808441360388;
        constexpr D3 front{0, 0, -1}, rear{0, 0, 1};
        // The local plane is only 2.5 mm from the origin. Reversing a
        // half-metre translation in a quantized interpolator loses precision.
        Input close;
        close.minimumVersion[2] = -0.0025f;
        close.maximumOrientation[2] = 0.0025f;
        close.row2[3] = 0.51f;
        close.entry[2] = -0.51249987f;
        add(close, {"translated 5 mm, interpolated inside", true, {0, 0, -0.5075},
                    rear, front, rear, 0.005, normalT});
        close.entry[2] = -0.51250017f;
        add(close, {"translated 5 mm, interpolated outside", true, {0, 0, -0.5075},
                    rear, front, rear, 0.005, normalT});
        close.entry[2] = -0.51249f;
        reject("translated 5 mm, actual interior", close);
        close.entry[2] = -0.51251f;
        reject("translated 5 mm, actual exterior", close);
        const std::array<unsigned, 4> millimetres{5, 10, 20, 40};
        std::array<size_t, 4> normal{}, oblique{};
        for (size_t i = 0; i < millimetres.size(); ++i)
        {
            const auto label = std::to_string(millimetres[i]) + " mm";
            const double depth = millimetres[i] * 0.001;
            Input slab;
            slab.maximumOrientation[2] = static_cast<float32>(depth);
            normal[i] = add(slab, {label + " normal", true, {0, 0, depth},
                                   rear, front, rear, depth, normalT});
            slab.eyeIor = {-static_cast<float32>(sin60), 0, -0.5f, 1.5f};
            oblique[i] = add(slab, {label + " oblique", true, {depth / std::sqrt(2.0), 0, depth},
                                     {sin60, 0, 0.5}, front, rear, depth * std::sqrt(1.5), obliqueT});
        }

        // Prescribed moving poses of the same unit-depth local shape. World
        // axes are X=(.8,0,-.6), Y=(0,1,0), Z=(.6,0,.8); scale=(.5,2,.02).
        // Reflect local Z about its middle in the final pose. This changes
        // the entry face and determinant sign without changing the world slab.
        for (unsigned pose = 0; pose < 3; ++pose)
        {
            const bool mirror = pose == 2;
            const float32 x = pose ? 1.0f : -0.5f;
            const float32 z = pose ? -2.0f : 0.25f;
            const float32 sign = mirror ? -1.0f : 1.0f;
            Input posed;
            posed.maximumOrientation = {0.5f, 0.5f, 1, sign};
            posed.row0 = {1.6f, 0, -1.2f, -1.6f*x + 1.2f*z};
            posed.row1 = {0, 0.5f, 0, -0.25f};
            posed.row2 = {30*sign, 0, 40*sign, (mirror ? 1.0f : 0.0f) - sign*(30*x + 40*z)};
            posed.entry = {x, 0.625f, z, 0};
            const D3 incident{0.3 + 0.8*sin60, 0, 0.4 - 0.6*sin60};
            posed.eyeIor = {static_cast<float32>(x - incident[0]), 0.625f,
                            static_cast<float32>(z - incident[2]), 1.5f};
            const double shift = 0.02 / std::sqrt(2.0);
            add(posed, {mirror ? "mirrored rotated slab" : pose ? "moved rotated slab" : "rotated slab",
                        true, {x + 0.012 + 0.8*shift, 0.625, z + 0.016 - 0.6*shift}, incident,
                        {-0.6, 0, -0.8}, {0.6, 0, 0.8}, 0.02*std::sqrt(1.5), obliqueT});
        }

        Input reverse;
        reverse.entry = {0, 0, 0.04f, 0};
        reverse.eyeIor = {0, 0, 1.04f, 1.5f};
        add(reverse, {"reverse Z incidence", true, {0, 0, 0}, front, rear, front, 0.04, normalT});
        Input vertical;
        vertical.entry = {0, -0.5f, 0.02f, 0};
        vertical.eyeIor = {0, -1.5f, 0.02f, 1.5f};
        add(vertical, {"Y-axis traversal", true, {0, 0.5, 0.02}, {0, 1, 0},
                       {0, -1, 0}, {0, 1, 0}, 1.0, normalT});

        // Non-parallel exit: n=1.2, incident (.96,0,.28), interior (.8,0,.6).
        // The +X wall is 10 mm away along X. At that face the outgoing Z
        // component is 1.2*.6=.72, and X follows from unit length.
        Input side;
        side.entry = {0.49f, 0, 0, 0};
        side.eyeIor = {-0.47f, 0, -0.28f, 1.2f};
        const auto lateral = add(side, {"refracting side exit", true,
            {0.5, 0, 0.0075}, {0.6939740629158989, 0, 0.72}, front, {1, 0, 0},
            0.0125, 0.8520814170902123});
        side.eyeIor = {-0.11f, 0, -0.8f, 1.5f};
        // This ray encounters the same +X wall at cos(theta_i)=0.4,
        // below the critical cosine sqrt(5)/3. No transmitted exit exists.
        const auto tir = reject("side total internal reflection", side);
        side.entry = {0.46875f, 0, 0, 0};
        side.eyeIor = {-0.49125f, 0, -0.28f, 1.2f};
        side.maximumOrientation[2] = 0.0234375f;
        reject("simultaneous +X and +Z exits", side);

        Input bad;
        bad.minimumVersion[3] = 0;
        reject("absent box proof", bad);
        bad.minimumVersion[3] = 2;
        reject("unknown proof version", bad);
        bad = {};
        bad.maximumOrientation[3] = 0;
        reject("absent handedness", bad);
        bad.maximumOrientation[3] = -1;
        reject("sign contradicts inverse transform", bad);
        bad = {};
        bad.row1 = bad.row0;
        reject("singular inverse", bad);
        bad = {};
        bad.maximumOrientation[2] = 0;
        reject("zero thickness", bad);
        bad.maximumOrientation[2] = -0.01f;
        reject("inverted bounds", bad);
        bad = {};
        bad.eyeIor[3] = 0;
        reject("zero IOR", bad);
        bad.eyeIor[3] = std::numeric_limits<float32>::quiet_NaN();
        reject("nonfinite IOR", bad);
        bad = {};
        bad.eyeIor[2] = 0.02f;
        reject("camera inside", bad);
        bad.eyeIor[2] = 0;
        reject("eye equals entry", bad);
        bad.eyeIor[0] = -1;
        reject("ray parallel to front plane", bad);
        bad = {};
        bad.entry[0] = 0.5f;
        reject("entry edge", bad);
        bad.entry[1] = 0.5f;
        reject("entry corner", bad);
        bad.entry[0] = 0.6f;
        reject("outside face rectangle", bad);
        bad = {};
        bad.entry[2] = 0.02f;
        reject("interior point is not a boundary", bad);
        bad.entry[2] = 0.04f;
        reject("rear face cannot be entry from front", bad);
        bad = {};
        bad.row2[1] = std::numeric_limits<float32>::infinity();
        reject("nonfinite transform", bad);
        bad = {};
        bad.entry[1] = std::numeric_limits<float32>::quiet_NaN();
        reject("nonfinite intersection", bad);

        const auto includePath = shaderDirectory / "Include" / "SolidBoxTransport.hlsli";
        ASSERT_TRUE(std::filesystem::is_regular_file(includePath)) << includePath;
        const auto elements = static_cast<uint32>(inputs.size());
        const std::string source = "#include \"" + includePath.generic_string() + "\"\n" +
            "#define TEST_COUNT " + std::to_string(elements) + "u\n" + R"(
struct BoxQuery
{
    float4 minimumVersion, maximumOrientation;
    float4 row0, row1, row2;
    float4 eyeIor, entry;
};
struct BoxResponse
{
    float4 positionPath, directionTransmission;
    float4 entryNormalValid, exitNormalOrdinal;
};
StructuredBuffer<BoxQuery> Queries : register(t0);
RWStructuredBuffer<BoxResponse> Results : register(u1);
[numthreads(64,1,1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= TEST_COUNT) return;
    BoxQuery q = Queries[id.x];
    RVXSolidBox box;
    box.minimumVersion = q.minimumVersion;
    box.maximumOrientation = q.maximumOrientation;
    box.worldToLocal[0] = q.row0;
    box.worldToLocal[1] = q.row1;
    box.worldToLocal[2] = q.row2;
    RVXSolidExit hit;
    BoxResponse value = (BoxResponse)0;
    if (RVXTraceSolidBox(box, q.eyeIor.xyz, q.entry.xyz, q.eyeIor.w, hit))
    {
        value.positionPath = float4(hit.position, hit.pathLength);
        value.directionTransmission = float4(hit.direction, hit.transmission);
        value.entryNormalValid = float4(hit.entryNormal, 1.0);
        value.exitNormalOrdinal.xyz = hit.exitNormal;
    }
    value.exitNormalOrdinal.w = float(id.x + 1u);
    Results[id.x] = value;
}
)";
        auto compiler = CreateShaderCompiler();
        ASSERT_TRUE(compiler);
        ShaderCompileOptions options;
        options.stage = RHIShaderStage::Compute;
        options.entryPoint = "CSMain";
        options.sourceCode = source.c_str();
        options.sourcePath = "SolidVolumeNative.hlsl";
        options.targetProfile = "cs_6_0";
        options.targetBackend = device.GetBackendType();
        options.enableDebugInfo = true;
        const auto compiled = compiler->Compile(options);
        ASSERT_TRUE(compiled.success) << compiled.errorMessage;

        RHIShaderDesc shaderDesc;
        shaderDesc.stage = RHIShaderStage::Compute;
        shaderDesc.bytecode = compiled.bytecode.data();
        shaderDesc.bytecodeSize = compiled.bytecode.size();
        shaderDesc.entryPoint = "CSMain";
        shaderDesc.debugName = "SolidVolumeNative";
        auto shader = device.CreateShader(shaderDesc);
        ASSERT_TRUE(shader);
        RHIDescriptorSetLayoutDesc setLayoutDesc;
        setLayoutDesc.AddBinding(0, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Compute);
        setLayoutDesc.AddBinding(1, RHIBindingType::StorageBuffer, RHIShaderStage::Compute);
        auto setLayout = device.CreateDescriptorSetLayout(setLayoutDesc);
        ASSERT_TRUE(setLayout);
        RHIPipelineLayoutDesc pipelineLayoutDesc;
        pipelineLayoutDesc.setLayouts = {setLayout.Get()};
        auto pipelineLayout = device.CreatePipelineLayout(pipelineLayoutDesc);
        ASSERT_TRUE(pipelineLayout);
        RHIComputePipelineDesc pipelineDesc;
        pipelineDesc.computeShader = shader.Get();
        pipelineDesc.pipelineLayout = pipelineLayout.Get();
        pipelineDesc.debugName = "SolidVolumeNative";
        auto pipeline = device.CreateComputePipeline(pipelineDesc);
        ASSERT_TRUE(pipeline);

        RHIBufferDesc inputDesc;
        inputDesc.size = inputs.size() * sizeof(Input);
        inputDesc.stride = sizeof(Input);
        inputDesc.usage = RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource;
        inputDesc.memoryType = RHIMemoryType::Upload;
        auto inputBuffer = device.CreateBuffer(inputDesc);
        ASSERT_TRUE(inputBuffer);
        void* inputBytes = inputBuffer->Map();
        ASSERT_NE(inputBytes, nullptr);
        std::memcpy(inputBytes, inputs.data(), inputs.size() * sizeof(Input));
        ASSERT_TRUE(inputBuffer->CommitMappedWrite());

        RHIBufferDesc outputDesc;
        outputDesc.size = elements * sizeof(Output);
        outputDesc.stride = sizeof(Output);
        outputDesc.usage = RHIBufferUsage::Structured | RHIBufferUsage::UnorderedAccess |
            RHIBufferUsage::CopySrc;
        auto outputBuffer = device.CreateBuffer(outputDesc);
        ASSERT_TRUE(outputBuffer);
        RHIBufferDesc readbackDesc;
        readbackDesc.size = outputDesc.size;
        readbackDesc.usage = RHIBufferUsage::CopyDst;
        readbackDesc.memoryType = RHIMemoryType::Readback;
        auto readback = device.CreateBuffer(readbackDesc);
        ASSERT_TRUE(readback);
        RHIDescriptorSetDesc setDesc;
        setDesc.SetLayout(setLayout.Get()).BindBuffer(0, inputBuffer.Get())
            .BindBuffer(1, outputBuffer.Get());
        auto descriptorSet = device.CreateDescriptorSet(setDesc);
        ASSERT_TRUE(descriptorSet && descriptorSet->IsReadyForBinding(setLayout.Get()));
        auto commands = device.CreateCommandContext(RHICommandQueueType::Graphics);
        ASSERT_TRUE(commands);
        commands->Begin();
        commands->BufferBarrier(outputBuffer.Get(), RHIResourceState::Common,
            RHIResourceState::UnorderedAccess);
        commands->SetPipeline(pipeline.Get());
        commands->SetDescriptorSet(0, descriptorSet.Get());
        commands->Dispatch((elements + 63u) / 64u, 1, 1);
        commands->BufferBarrier(outputBuffer.Get(), RHIResourceState::UnorderedAccess,
            RHIResourceState::CopySource);
        commands->CopyBuffer(outputBuffer.Get(), readback.Get(), 0, 0, outputDesc.size);
        commands->End();
        auto fence = device.CreateFence(0);
        ASSERT_TRUE(fence);
        const uint64 submitted = device.SubmitCommandContext(commands.Get(), fence.Get());
        ASSERT_NE(submitted, 0u);
        device.WaitForFence(fence.Get(), submitted);
        ASSERT_EQ(device.QueryRuntimeStatus(), RHIDeviceRuntimeStatus::Ready);
        ASSERT_NE(fence->GetCompletedValue(), (std::numeric_limits<uint64>::max)());
        ASSERT_GE(fence->GetCompletedValue(), submitted);

        const void* readbackBytes = readback->Map();
        ASSERT_NE(readbackBytes, nullptr);
        std::vector<Output> outputs(elements);
        std::memcpy(outputs.data(), readbackBytes, outputs.size() * sizeof(Output));
        readback->Unmap();

        // World-distance tolerances are 3 micrometres or better at the
        // rigid poses above. Directions and normals are component-wise.
        constexpr double distanceLimit = 3.0e-6;
        constexpr double directionLimit = 2.0e-5;
        constexpr double normalLimit = 3.0e-6;
        constexpr double transmissionLimit = 2.0e-5;
        double maxPathError = 0, maxPositionError = 0, maxDirectionError = 0;
        double maxNormalError = 0, maxTransmissionError = 0;
        unsigned accepted = 0, rejected = 0;
        for (size_t i = 0; i < outputs.size(); ++i)
        {
            const auto& control = expected[i];
            const auto& result = outputs[i];
            SCOPED_TRACE(control.label);
            ASSERT_EQ(result.exitNormalOrdinal[3], static_cast<float32>(i + 1));
            EXPECT_EQ(result.entryNormalValid[3], control.valid ? 1.0f : 0.0f);
            if (result.entryNormalValid[3] != 1.0f)
            {
                ++rejected;
                continue;
            }
            ++accepted;
            if (!control.valid)
                continue;
            const auto compare = [](const char* metric, double actual, double target,
                                    double tolerance, double& maximum)
            {
                EXPECT_TRUE(std::isfinite(actual)) << metric;
                EXPECT_NEAR(actual, target, tolerance) << metric;
                maximum = (std::max)(maximum, std::abs(actual - target));
            };
            EXPECT_GT(result.positionPath[3], 0.0f);
            EXPECT_GT(result.directionTransmission[3], 0.0f);
            EXPECT_LE(result.directionTransmission[3], 1.0f);
            compare("path (m)", result.positionPath[3], control.path, distanceLimit, maxPathError);
            compare("two unpolarized interfaces", result.directionTransmission[3],
                    control.transmission, transmissionLimit, maxTransmissionError);
            for (size_t axis = 0; axis < 3; ++axis)
            {
                SCOPED_TRACE(axis);
                compare("exit (m)", result.positionPath[axis], control.position[axis],
                        distanceLimit, maxPositionError);
                compare("outgoing direction", result.directionTransmission[axis],
                        control.direction[axis], directionLimit, maxDirectionError);
                compare("outward entry normal", result.entryNormalValid[axis],
                        control.entryNormal[axis], normalLimit, maxNormalError);
                compare("outward exit normal", result.exitNormalOrdinal[axis],
                        control.exitNormal[axis], normalLimit, maxNormalError);
            }
        }

        ::testing::Test::RecordProperty("solidValidExits", static_cast<int>(accepted));
        ::testing::Test::RecordProperty("solidRejectedQueries", static_cast<int>(rejected));
        const auto record = [](const std::string& name, double value)
        {
            ::testing::Test::RecordProperty(name, std::to_string(value));
        };
        for (size_t i = 0; i < millimetres.size(); ++i)
        {
            const auto suffix = std::to_string(millimetres[i]) + "mm";
            record("solidNormalPathMm_" + suffix, 1000.0 * outputs[normal[i]].positionPath[3]);
            record("solidObliquePathMm_" + suffix, 1000.0 * outputs[oblique[i]].positionPath[3]);
        }
        record("solidNormalTransmission", outputs[normal[0]].directionTransmission[3]);
        record("solidObliqueTransmission", outputs[oblique[0]].directionTransmission[3]);
        record("solidSideTransmission", outputs[lateral].directionTransmission[3]);
        record("solidSideExitZmm", 1000.0 * outputs[lateral].positionPath[2]);
        record("solidTirRejected", outputs[tir].entryNormalValid[3] == 0.0f ? 1.0 : 0.0);
        record("solidMaxPathErrorUm", maxPathError * 1.0e6);
        record("solidMaxPositionComponentErrorUm", maxPositionError * 1.0e6);
        record("solidMaxDirectionComponentErrorPpm", maxDirectionError * 1.0e6);
        record("solidMaxNormalComponentErrorPpm", maxNormalError * 1.0e6);
        record("solidMaxTransmissionErrorPpm", maxTransmissionError * 1.0e6);

        const auto validation = device.GetNativeValidationDiagnostics();
        EXPECT_TRUE(validation.enabled);
        EXPECT_TRUE(validation.available);
        EXPECT_TRUE(validation.readComplete);
        EXPECT_EQ(validation.warningCount, 0u);
        EXPECT_EQ(validation.errorCount, 0u);
        EXPECT_EQ(validation.corruptionCount, 0u);
    }
} // namespace RVX::Test
