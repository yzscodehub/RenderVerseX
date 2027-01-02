#pragma once

#include "Common/GpuTestUtils.h"
#include "Render/Sky/AtmosphericScattering.h"
#include "ShaderCompiler/ShaderCompiler.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <locale>
#include <numbers>
#include <sstream>
#include <string>
#include <vector>

namespace RVX::Test::AtmosphereReference
{
    // The curved direct beam and the scattering slab are two different
    // experiments. The latter closes unit incident energy at black boundaries.
    // It discretizes collision altitude at optical midpoints and integrates out
    // azimuth. It does not model sky radiance at a camera or a ground bounce.
    inline constexpr uint32 RVX_LAYERS = 32;
    inline constexpr uint32 RVX_ORDERS = 8;
    inline constexpr uint32 RVX_BANDS = 3;
    inline constexpr uint32 RVX_DIRECTIONS = 8;
    using Float4 = std::array<float32, 4>;
    using Packet = std::array<double, RVX_DIRECTIONS>;
    using Density = std::array<double, 3>;

    struct Input
    {
        Float4 coefficients{}; // inverse metres
        Float4 heights{};
        Float4 geometry{};
    };

    struct State
    {
        Float4 optical{};
        Float4 down{};
        Float4 up{};
        Float4 flux{};
        std::array<uint32, 4> stamp{};
    };

    static_assert(sizeof(Input) == 48 && sizeof(State) == 80 &&
                  offsetof(State, flux) == 48 && offsetof(State, stamp) == 64);

    struct Scenario
    {
        const char* name;
        float32 cosine;
        float32 thickness;
        float32 gas;
        float32 aerosol;
        float32 absorption;
        bool isotropic = false;
    };

    inline constexpr std::array<Scenario, 12> RVX_SCENARIOS{{
        {"Vacuum",     0.50f, 100000, 0, 0, 0},
        {"Zenith",     1.00f, 100000, 1, 1, 1},
        {"Oblique",    0.50f, 100000, 1, 1, 1},
        {"Grazing",    0.10f, 100000, 1, 1, 1},
        {"Dense",      0.50f, 100000, 4, 4, 4},
        {"Thin",       0.50f, 100000, 0.15f, 0.15f, 0.15f},
        {"Low",        0.50f,   2000, 1, 1, 1},
        {"OzoneSlope", 0.50f,  22000, 1, 1, 1},
        {"AbsorbOnly", 0.50f, 100000, 0, 0, 5},
        {"Lossless",   0.50f, 100000, 2, 2, 0},
        {"MieUniform", 1.00f, 100000, 0, 5, 0, true},
        {"MieForward", 1.00f, 100000, 0, 5, 0},
    }};
    inline constexpr uint32 RVX_COLUMNS = static_cast<uint32>(RVX_SCENARIOS.size()) * RVX_BANDS;
    inline constexpr uint32 RVX_CELLS = RVX_LAYERS * RVX_COLUMNS;
    using Specs = std::array<Input, RVX_COLUMNS>;

    inline Specs Specifications()
    {
        const AtmosphericScatteringConfig earth;
        Specs specs{};
        for (uint32 i = 0; i < RVX_COLUMNS; ++i)
        {
            const Scenario& s = RVX_SCENARIOS[i / RVX_BANDS];
            const int band = static_cast<int>(i % RVX_BANDS);
            specs[i] = {
                {earth.rayleighScattering[band] * s.gas, earth.mieScattering[band] * s.aerosol,
                 earth.mieAbsorption[band] * s.absorption, earth.ozoneAbsorption[band] * s.absorption},
                {earth.rayleighScaleHeight, earth.mieScaleHeight, earth.ozoneHeight, earth.ozoneWidth},
                {earth.planetRadius, s.thickness, s.cosine, s.isotropic ? 0.0f : earth.mieAnisotropy}};
        }
        return specs;
    }

    inline double Sum(const Density& d) { return d[0] + d[1] + d[2]; }

    inline Density AtAltitude(const Input& in, double z)
    {
        const auto& c = in.coefficients;
        const auto& h = in.heights;
        const double aerosol = std::exp(-z / h[1]);
        const double ozone = std::max(0.0, 1.0 - std::abs(z - h[2]) / h[3]);
        return {c[0] * std::exp(-z / h[0]), c[1] * aerosol, c[2] * aerosol + c[3] * ozone};
    }

    // CPU quadrature uses sampled local densities in both experiments. No
    // shader optical depths, transmission values or angle kernels are uploaded.
    template<typename Altitude>
    inline Density Integrate(const Input& spec, double lo, double hi, uint32 steps, Altitude altitude)
    {
        const double delta = (hi - lo) / steps;
        Density result{};
        for (uint32 i = 0; i <= steps; ++i)
        {
            const double weight = i == 0 || i == steps ? 1.0 : (i % 2 ? 4.0 : 2.0);
            const auto density = AtAltitude(spec, altitude(lo + delta * i));
            for (size_t c = 0; c < result.size(); ++c)
                result[c] += weight * density[c];
        }
        for (auto& value : result)
            value *= delta / 3.0;
        return result;
    }

    struct Profile
    {
        std::array<Density, RVX_LAYERS> cells{};
        std::array<double, RVX_LAYERS> above{};
        double depth = 0;
        double distance = 0;
        double curvedDepth = 0;
    };

    inline Profile BuildProfile(const Input& spec)
    {
        Profile out;
        const double radius = spec.geometry[0], top = spec.geometry[1], sun = spec.geometry[2];
        const double b = radius * sun;
        out.distance = std::sqrt((radius + top) * (radius + top) - radius * radius + b * b) - b;
        // Uniform arc-length Simpson integration versus the GPU's nonlinear midpoint rule.
        out.curvedDepth = Sum(Integrate(spec, 0.0, out.distance, 16384, [=](double s)
        {
            return std::sqrt(radius * radius + 2.0 * b * s + s * s) - radius;
        }));
        const double center = spec.heights[2], width = spec.heights[3];
        for (int i = static_cast<int>(RVX_LAYERS) - 1; i >= 0; --i)
        {
            const double low = top * i * i / (RVX_LAYERS * RVX_LAYERS);
            const double high = top * (i + 1) * (i + 1) / (RVX_LAYERS * RVX_LAYERS);
            double start = low;
            Density& cell = out.cells[i];
            // Split the tent at its three corners to avoid a reference error near ozone.
            for (const double cut : {center - width, center, center + width, high})
            {
                const double end = std::min(high, cut);
                if (end <= start) continue;
                const auto part = Integrate(spec, start, end, 128, [](double z) { return z; });
                for (size_t c = 0; c < cell.size(); ++c) cell[c] += part[c];
                start = end;
            }
            out.above[i] = out.depth;
            out.depth += Sum(cell);
        }
        return out;
    }

    inline constexpr std::array<double, 4> RVX_MU{
        .1834346424956498, .5255324099163290, .7966664774136267, .9602898564975363};
    inline constexpr std::array<double, 4> RVX_WEIGHT{
        .3626837833783620, .3137066458778873, .2223810344533745, .1012285362903763};

    inline double Direction(uint32 index)
    {
        return (index < 4 ? 1.0 : -1.0) * RVX_MU[index % 4];
    }

    struct Phase
    {
        Packet rayleigh{};
        Packet mie{};
    };

    inline Phase AngularWeights(double incident, double g)
    {
        // Full 16-point azimuth quadrature. GPU uses the analytic Rayleigh
        // azimuth average and an eight-point half-circle HG quadrature.
        Phase phase;
        double sumR = 0, sumM = 0;
        for (uint32 d = 0; d < RVX_DIRECTIONS; ++d)
        {
            const double mu = Direction(d);
            const double transverse = std::sqrt((1.0 - incident * incident) * (1.0 - mu * mu));
            for (uint32 j = 0; j < 16; ++j)
            {
                const double phi = 2.0 * std::numbers::pi * (j + .5) / 16.0;
                const double cosine = incident * mu + transverse * std::cos(phi);
                phase.rayleigh[d] += RVX_WEIGHT[d % 4] * (1.0 + cosine * cosine);
                phase.mie[d] += RVX_WEIGHT[d % 4] * (1.0 - g * g) /
                    std::pow(1.0 + g * g - 2.0 * g * cosine, 1.5);
            }
            sumR += phase.rayleigh[d];
            sumM += phase.mie[d];
        }
        for (uint32 d = 0; d < RVX_DIRECTIONS; ++d)
        {
            phase.rayleigh[d] /= sumR;
            phase.mie[d] /= sumM;
        }
        return phase;
    }

    struct Layer
    {
        Packet scattered{};
        std::array<double, 4> flux{};
    };
    using Field = std::array<Layer, RVX_LAYERS>;

    // Scatter each old packet through consecutive slabs on the CPU. Unlike the
    // shader's destination gather this never subtracts cumulative optical depths.
    inline void Trace(const Profile& profile, Field& next, int start, double energy,
                      double mu, const Phase& phase, bool fromSun)
    {
        const int step = mu > 0 ? -1 : 1;
        for (int layer = start; layer >= 0 && layer < static_cast<int>(RVX_LAYERS); layer += step)
        {
            const auto& density = profile.cells[layer];
            const double depth = Sum(density);
            if (depth == 0.0) continue;
            const double fraction = !fromSun && layer == start ? .5 : 1.0;
            const double intercepted = -energy * std::expm1(-fraction * depth / std::abs(mu));
            const double scale = intercepted / depth;
            energy -= intercepted;
            auto& receiver = next[layer];
            receiver.flux[0] += scale * density[2];
            receiver.flux[3] += intercepted;
            for (uint32 d = 0; d < RVX_DIRECTIONS; ++d)
                receiver.scattered[d] += scale * (density[0] * phase.rayleigh[d] + density[1] * phase.mie[d]);
        }
        // Keep escape at the originating layer for an independent check of each packet sum.
        next[fromSun ? 0 : start].flux[mu > 0 ? 2 : 1] += energy;
    }

    inline Field Next(const Input& input, const Profile& profile, const Field& old,
                      const std::array<Phase, RVX_DIRECTIONS + 1>& phases, uint32 order)
    {
        Field field{};
        if (order == 1)
        {
            Trace(profile, field, RVX_LAYERS - 1, 1.0, input.geometry[2], phases.back(), true);
            return field;
        }
        for (uint32 layer = 0; layer < RVX_LAYERS; ++layer)
            for (uint32 d = 0; d < RVX_DIRECTIONS; ++d)
                if (old[layer].scattered[d] > 0)
                    Trace(profile, field, static_cast<int>(layer), old[layer].scattered[d],
                          Direction(d), phases[d], false);
        return field;
    }

    inline void Execute(IRHIDevice& device, const Specs& specs, std::vector<State>& observations)
    {
        const auto path = std::filesystem::path(__FILE__).parent_path() / "AtmosphereTransfer.hlsl";
        const auto name = path.string();
        std::ifstream file(path, std::ios::binary);
        ASSERT_TRUE(file) << name;
        const std::string source{std::istreambuf_iterator<char>(file), {}};
        ASSERT_FALSE(source.empty());
        auto compiler = CreateShaderCompiler();
        ASSERT_TRUE(compiler);
        ShaderCompileOptions options;
        options.stage = RHIShaderStage::Compute;
        options.entryPoint = "CSAtmosphereTransfer";
        options.sourceCode = source.c_str();
        options.sourcePath = name.c_str();
        options.targetProfile = "cs_6_0";
        options.targetBackend = device.GetBackendType();
        const auto compiled = compiler->Compile(options);
        ASSERT_TRUE(compiled.success) << compiled.errorMessage;
        ASSERT_FALSE(compiled.bytecode.empty());
        RHIShaderDesc shaderDesc;
        shaderDesc.stage = options.stage;
        shaderDesc.bytecode = compiled.bytecode.data();
        shaderDesc.bytecodeSize = compiled.bytecode.size();
        shaderDesc.entryPoint = options.entryPoint;
        shaderDesc.debugName = "Sky83Transfer";
        auto shader = device.CreateShader(shaderDesc);
        ASSERT_TRUE(shader);
        RHIDescriptorSetLayoutDesc bindings;
        bindings.AddBinding(0, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Compute);
        bindings.AddBinding(1, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Compute);
        bindings.AddBinding(2, RHIBindingType::StorageBuffer, RHIShaderStage::Compute);
        auto layout = device.CreateDescriptorSetLayout(bindings);
        ASSERT_TRUE(layout);
        RHIPipelineLayoutDesc layoutDesc;
        layoutDesc.setLayouts = {layout.Get()};
        auto pipelineLayout = device.CreatePipelineLayout(layoutDesc);
        ASSERT_TRUE(pipelineLayout);
        RHIComputePipelineDesc pipelineDesc;
        pipelineDesc.computeShader = shader.Get();
        pipelineDesc.pipelineLayout = pipelineLayout.Get();
        pipelineDesc.debugName = "Sky83Orders";
        auto pipeline = device.CreateComputePipeline(pipelineDesc);
        ASSERT_TRUE(pipeline);

        constexpr uint64 bytes = RVX_CELLS * sizeof(State);
        RHIBufferDesc upload;
        upload.size = sizeof(specs);
        upload.stride = sizeof(Input);
        upload.memoryType = RHIMemoryType::Upload;
        upload.usage = RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource;
        auto inputs = device.CreateBuffer(upload);
        ASSERT_TRUE(inputs);
        void* mapped = inputs->Map();
        ASSERT_NE(mapped, nullptr);
        std::memcpy(mapped, specs.data(), sizeof(specs));
        ASSERT_TRUE(inputs->CommitMappedWrite());
        upload.size = bytes;
        upload.stride = sizeof(State);
        auto seed = device.CreateBuffer(upload);
        ASSERT_TRUE(seed);
        mapped = seed->Map();
        ASSERT_NE(mapped, nullptr);
        std::memset(mapped, 0, static_cast<size_t>(bytes));
        ASSERT_TRUE(seed->CommitMappedWrite());

        RHIBufferDesc output;
        output.size = bytes;
        output.stride = sizeof(State);
        output.usage = RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource |
                       RHIBufferUsage::UnorderedAccess | RHIBufferUsage::CopySrc;
        RHIBufferDesc read;
        read.size = bytes * (RVX_ORDERS + 1u);
        read.usage = RHIBufferUsage::CopyDst;
        read.memoryType = RHIMemoryType::Readback;
        auto readback = device.CreateBuffer(read);
        ASSERT_TRUE(readback);
        // Each descriptor references distinct immutable predecessor and output
        // buffers. Keep all resources alive through the exact submission fence.
        std::array<RHIBufferRef, RVX_ORDERS + 1> states;
        std::array<RHIDescriptorSetRef, RVX_ORDERS + 1> sets;
        for (uint32 pass = 0; pass <= RVX_ORDERS; ++pass)
        {
            states[pass] = device.CreateBuffer(output);
            ASSERT_TRUE(states[pass]);
            RHIDescriptorSetDesc set;
            set.SetLayout(layout.Get()).BindBuffer(0, inputs.Get())
                .BindBuffer(1, pass == 0 ? seed.Get() : states[pass-1].Get())
                .BindBuffer(2, states[pass].Get());
            sets[pass] = device.CreateDescriptorSet(set);
            ASSERT_TRUE(sets[pass] && sets[pass]->IsReadyForBinding(layout.Get()));
        }
        auto commands = device.CreateCommandContext(RHICommandQueueType::Graphics);
        auto fence = device.CreateFence(0);
        ASSERT_TRUE(commands && fence);
        commands->Begin();
        commands->SetPipeline(pipeline.Get());
        for (uint32 pass = 0; pass <= RVX_ORDERS; ++pass)
        {
            auto* current = states[pass].Get();
            commands->BufferBarrier(current, RHIResourceState::Common, RHIResourceState::UnorderedAccess);
            commands->SetDescriptorSet(0, sets[pass].Get());
            commands->Dispatch(1, RVX_COLUMNS, 1);
            commands->BufferBarrier(current, RHIResourceState::UnorderedAccess, RHIResourceState::ShaderResource);
        }
        for (uint32 pass = 0; pass <= RVX_ORDERS; ++pass)
        {
            auto* current = states[pass].Get();
            commands->BufferBarrier(current, RHIResourceState::ShaderResource, RHIResourceState::CopySource);
            commands->CopyBuffer(current, readback.Get(), 0, bytes * pass, bytes);
        }
        commands->End();
        const auto submitted = device.SubmitCommandContext(commands.Get(), fence.Get());
        ASSERT_NE(submitted, 0u);
        device.WaitForFence(fence.Get(), submitted);
        ASSERT_GE(fence->GetCompletedValue(), submitted);
        ASSERT_EQ(device.QueryRuntimeStatus(), RHIDeviceRuntimeStatus::Ready);
        observations.resize(RVX_CELLS * (RVX_ORDERS + 1));
        const void* result = readback->Map();
        ASSERT_NE(result, nullptr);
        std::memcpy(observations.data(), result, static_cast<size_t>(read.size));
        readback->Unmap();
    }

    struct Result
    {
        double spherical = 0, slab = 0, opticalDepth = 0;
        std::array<double, RVX_ORDERS> scattered{}, absorbed{}, space{}, ground{};
        double firstDown = 0;
    };

    struct Errors
    {
        double curved = 0, curvedDepth = 0, column = 0;
        double packet = 0, order = 0, conservation = 0;
        uint32 checkedPackets = 0, checkedBalances = 0;
    };

    inline void CompareColumn(const Input& spec, uint32 id, const std::vector<State>& observed,
                              Result& result, Errors& errors)
    {
        const auto profile = BuildProfile(spec);
        const State* initial = observed.data() + id * RVX_LAYERS;
        const auto& beam = initial[0].flux;
        result.opticalDepth = beam[0];
        result.spherical = beam[1];
        result.slab = beam[2];
        const double spherical = std::exp(-profile.curvedDepth);
        const double slab = std::exp(-profile.depth / spec.geometry[2]);
        for (const auto v : beam) ASSERT_TRUE(std::isfinite(v) && v >= 0);
        ASSERT_LE(result.spherical, 1.0);
        ASSERT_LE(result.slab, 1.0);
        // Sphere: quadrature truncation plus 1024 positive FP32 additions.
        // The slab has no curved-path discretization error.
        EXPECT_NEAR(beam[3], profile.distance, .02 + 2.e-6 * profile.distance);
        EXPECT_NEAR(result.opticalDepth, profile.curvedDepth, 2.e-5 + 6.e-5 * profile.curvedDepth);
        EXPECT_NEAR(result.spherical, spherical, 4.e-5);
        EXPECT_NEAR(result.spherical, std::exp(-result.opticalDepth), 2.e-6);
        EXPECT_NEAR(result.slab, slab, 2.e-6);
        errors.curved = std::max(errors.curved, std::abs(result.spherical - spherical));
        errors.curvedDepth = std::max(errors.curvedDepth, std::abs(result.opticalDepth - profile.curvedDepth));
        std::array<Phase, RVX_DIRECTIONS + 1> phases;
        for (uint32 d = 0; d < RVX_DIRECTIONS; ++d)
            phases[d] = AngularWeights(Direction(d), spec.geometry[3]);
        phases.back() = AngularWeights(spec.geometry[2], spec.geometry[3]);
        Field previous{};
        double available = 1.0;
        double exited = 0.0;
        for (uint32 pass = 0; pass <= RVX_ORDERS; ++pass)
        {
            SCOPED_TRACE(pass);
            const Field cpu = pass ? Next(spec, profile, previous, phases, pass) : Field{};
            double intercepted = 0, expectedOrder = 0;
            for (uint32 i = 0; i < RVX_LAYERS; ++i)
            {
                SCOPED_TRACE(i);
                const auto& gpu = initial[pass * RVX_CELLS + i];
                const std::array<uint32, 4> stamp{pass + 1u, id, i, 0x534B5938u};
                ASSERT_EQ(gpu.stamp, stamp);
                ASSERT_EQ(gpu.optical, initial[i].optical);
                for (uint32 k = 0; k < 4; ++k)
                {
                    const double depth = k < 3 ? profile.cells[i][k] : profile.above[i];
                    const double value = gpu.optical[k];
                    ASSERT_TRUE(std::isfinite(value) && value >= 0);
                    EXPECT_NEAR(value, depth, 5.e-7 + 3.e-6 * depth);
                    errors.column = std::max(errors.column, std::abs(value - depth));
                    if (pass)
                    {
                        const double flux = gpu.flux[k];
                        ASSERT_TRUE(std::isfinite(flux) && flux >= 0);
                        EXPECT_NEAR(flux, cpu[i].flux[k], 6.e-7 + 3.e-5 * cpu[i].flux[k]);
                    }
                    else if (i != 0) EXPECT_EQ(gpu.flux[k], 0.f);
                }
                if (!pass)
                {
                    EXPECT_EQ(gpu.down, Float4{});
                    EXPECT_EQ(gpu.up, Float4{});
                    continue;
                }
                double source = 0;
                for (uint32 d = 0; d < RVX_DIRECTIONS; ++d)
                {
                    const double packet = d < 4 ? gpu.down[d] : gpu.up[d-4];
                    const double target = cpu[i].scattered[d];
                    ASSERT_TRUE(std::isfinite(packet) && packet >= 0);
                    EXPECT_NEAR(packet, target, 3.e-7 + 4.e-5 * target) << "direction " << d;
                    errors.packet = std::max(errors.packet, std::abs(packet - target));
                    ++errors.checkedPackets;
                    source += packet;
                    expectedOrder += target;
                    if (pass == 1 && d < 4) result.firstDown += packet;
                }
                // Partition extinction once at each collision, with no energy
                // credited for a packet that has already reached a boundary.
                EXPECT_NEAR(source + gpu.flux[0], gpu.flux[3], 3.e-7 + 3.e-6 * gpu.flux[3]);
                result.scattered[pass-1] += source;
                result.absorbed[pass-1] += gpu.flux[0];
                result.space[pass-1] += gpu.flux[1];
                result.ground[pass-1] += gpu.flux[2];
                intercepted += gpu.flux[3];
            }
            if (!pass) continue;
            const auto n = pass - 1;
            const double escaped = result.space[n] + result.ground[n];
            const double scattered = result.scattered[n];
            const double balance = scattered + result.absorbed[n] + escaped;
            EXPECT_NEAR(intercepted + escaped, available, 4.e-6);
            EXPECT_NEAR(balance, available, 4.e-6);
            EXPECT_LE(scattered, available + 1.e-6);
            // A relative term keeps deep, small orders accountable. The floor
            // covers roundoff in differences of very small optical columns.
            EXPECT_NEAR(scattered, expectedOrder, 2.e-9 + 8.e-5 * expectedOrder);
            errors.order = std::max(errors.order, std::abs(scattered - expectedOrder));
            exited += result.absorbed[n] + escaped;
            errors.conservation = std::max({errors.conservation, std::abs(balance - available),
                                            std::abs(exited + scattered - 1.0)});
            EXPECT_NEAR(exited + scattered, 1.0, 8.e-6);
            ++errors.checkedBalances;
            available = scattered;
            previous = cpu;
        }
    }

    inline std::string Decimal(double value)
    {
        std::ostringstream text;
        text.imbue(std::locale::classic());
        text << std::scientific << std::setprecision(9) << value;
        return text.str();
    }

    inline std::string Series(const std::array<double, RVX_ORDERS>& values)
    {
        std::string out;
        for (const double v : values)
        {
            if (!out.empty()) out += ',';
            out += Decimal(v);
        }
        return out;
    }

    inline void CheckPhysics(const Specs& specs, const std::array<Result, RVX_COLUMNS>& results)
    {
        using ::testing::Test;
        const std::array<const char*, RVX_BANDS> channels{"Red", "Green", "Blue"};
        for (uint32 i = 0; i < RVX_COLUMNS; ++i)
        {
            const auto& value = results[i];
            const auto label = std::string("Sky83") + RVX_SCENARIOS[i/RVX_BANDS].name + channels[i%RVX_BANDS];
            Test::RecordProperty(label + "SphericalT", Decimal(value.spherical));
            Test::RecordProperty(label + "SphericalTau", Decimal(value.opticalDepth));
            Test::RecordProperty(label + "SlabT", Decimal(value.slab));
            Test::RecordProperty(label + "Scattered", Series(value.scattered));
            // The nth entry records losses on the flight *before* collision n.
            // Uncollided sunlight is the first ground entry. Do not add the
            // untraced last-order residual to any of the boundary fluxes.
            Test::RecordProperty(label + "Ground", Series(value.ground));
            Test::RecordProperty(label + "Space", Series(value.space));
            Test::RecordProperty(label + "Absorbed", Series(value.absorbed));
        }

        for (uint32 band = 0; band < RVX_BANDS; ++band)
        {
            SCOPED_TRACE(channels[band]);
            const auto get = [&](uint32 scenario) -> const Result&
            {
                return results[scenario * RVX_BANDS + band];
            };
            const auto& vacuum = get(0);
            EXPECT_EQ(vacuum.spherical, 1.0);
            EXPECT_EQ(vacuum.slab, 1.0);
            EXPECT_EQ(vacuum.ground[0], 1.0);
            EXPECT_NEAR(get(8).ground[0] + get(8).absorbed[0], 1.0, 4.e-6);
            EXPECT_GT(get(8).absorbed[0], 0.0);
            EXPECT_NEAR(get(9).ground[0] + get(9).scattered[0], 1.0, 4.e-6);
            for (uint32 k = 0; k < RVX_ORDERS; ++k)
            {
                EXPECT_EQ(vacuum.scattered[k], 0.0);
                EXPECT_EQ(vacuum.absorbed[k], 0.0);
                EXPECT_EQ(get(8).scattered[k], 0.0);
                EXPECT_EQ(get(9).absorbed[k], 0.0);
                if (k)
                {
                    EXPECT_GT(get(4).scattered[k], 0.0);
                    EXPECT_LT(get(4).scattered[k], get(4).scattered[k-1]);
                    EXPECT_GT(get(4).space[k], 0.0);
                    EXPECT_GT(get(4).ground[k], 0.0);
                }
            }
            const auto& zenith = get(1);
            const auto& oblique = get(2);
            const auto& grazing = get(3);
            EXPECT_NEAR(zenith.spherical, zenith.slab, 4.e-5);
            EXPECT_GT(zenith.spherical, oblique.spherical);
            EXPECT_GT(oblique.spherical, grazing.spherical);
            EXPECT_GT(grazing.spherical, grazing.slab);
            EXPECT_GT(get(5).spherical, oblique.spherical);
            EXPECT_GT(oblique.spherical, get(4).spherical);
            EXPECT_GT(get(6).spherical, get(7).spherical);
            EXPECT_GT(get(7).spherical, oblique.spherical);
            EXPECT_NEAR(get(4).opticalDepth, 4.0 * oblique.opticalDepth, 1.e-5);
            EXPECT_NEAR(get(4).spherical, std::pow(oblique.spherical, 4.0), 3.e-6);
            EXPECT_NEAR(oblique.slab, zenith.slab * zenith.slab, 2.e-6);
            EXPECT_GT(oblique.scattered[1], 0.0);
            EXPECT_GT(oblique.scattered[2], 0.0);
            EXPECT_GT(oblique.space[2], 0.0);
            EXPECT_GT(oblique.ground[2], 0.0);
            const auto& isotropic = get(10);
            const auto& forward = get(11);
            EXPECT_NEAR(isotropic.slab, forward.slab, 1.e-7);
            EXPECT_NEAR(isotropic.scattered[0], forward.scattered[0], 1.e-6);
            EXPECT_NEAR(isotropic.firstDown, .5 * isotropic.scattered[0], 1.e-6);
            EXPECT_GT(forward.firstDown, .75 * forward.scattered[0]);
            EXPECT_GT(forward.ground[1], isotropic.ground[1]);
            EXPECT_LT(forward.space[1], isotropic.space[1]);
        }
        EXPECT_GT(results[RVX_BANDS].spherical, results[RVX_BANDS+1].spherical);
        EXPECT_GT(results[RVX_BANDS+1].spherical, results[RVX_BANDS+2].spherical);

        // Record the existing single average-altitude approximation separately.
        // Neither its expected bias nor any fixture result enables a runtime LUT.
        AtmosphericScattering analytic;
        const AtmosphericScatteringConfig earth;
        analytic.SetConfig(earth);
        for (uint32 index : {1u, 2u, 3u})
        {
            const auto& spec = specs[index * RVX_BANDS];
            const float32 mu = spec.geometry[2];
            const Vec3 direction(std::sqrt(1.f - mu * mu), mu, 0.f);
            const float32 length = static_cast<float32>(BuildProfile(spec).distance);
            const auto estimate = analytic.GetTransmittance(Vec3(0.f, earth.planetRadius, 0.f), direction, length);
            for (uint32 band = 0; band < RVX_BANDS; ++band)
            {
                const auto t = estimate[static_cast<int>(band)];
                EXPECT_TRUE(std::isfinite(t) && t >= 0.f && t <= 1.f);
                Test::RecordProperty(std::string("Sky83") + RVX_SCENARIOS[index].name + channels[band] +
                                     "AnalyticT", Decimal(t));
            }
        }
    }
} // namespace RVX::Test::AtmosphereReference

namespace RVX::Test
{
    inline void RunAtmosphereTransferReference(RHIBackendType backend)
    {
        namespace sky = AtmosphereReference;
        using ::testing::Test;
        RHIDeviceDesc desc;
        desc.enableDebugLayer = true;
        auto device = CreateNativeValidationDevice(backend, desc);
        RVX_GTEST_REQUIRE_GPU_DEVICE(device, backend);
        ASSERT_EQ(device->GetBackendType(), backend);
        Test::RecordProperty("Adapter", device->GetCapabilities().adapterName);
        Test::RecordProperty("Driver", device->GetCapabilities().driverVersion);
        Test::RecordProperty("Sky83Hardware", IsHardwareGpuDevice(device) ? "true" : "false");
        Test::RecordProperty("Sky83Scope", "Test-only spherical direct beam and plane-parallel collision orders");
        Test::RecordProperty("Sky83RuntimeLUT", "false");
        Test::RecordProperty("Sky83Cases", std::to_string(sky::RVX_SCENARIOS.size()));
        Test::RecordProperty("Sky83Columns", std::to_string(sky::RVX_COLUMNS));
        Test::RecordProperty("Sky83Layers", std::to_string(sky::RVX_LAYERS));
        Test::RecordProperty("Sky83Directions", std::to_string(sky::RVX_DIRECTIONS));
        Test::RecordProperty("Sky83Orders", std::to_string(sky::RVX_ORDERS));
        Test::RecordProperty("Sky83SphereSamples", "1024");
        Test::RecordProperty("Sky83GPUHalfCircleAzimuthSamples", "8");
        Test::RecordProperty("Sky83CPUFullCircleAzimuthSamples", "16");
        Test::RecordProperty("Sky83FluxConvention", "Entries 1..8 are fractions of unit incident energy. "
                             "Ground and space count escape before that collision. Scattered entry 8 is residual.");
        const auto inputs = sky::Specifications();
        std::vector<sky::State> observations;
        ASSERT_NO_FATAL_FAILURE(sky::Execute(*device, inputs, observations));
        ASSERT_EQ(observations.size(), sky::RVX_CELLS * (sky::RVX_ORDERS + 1));
        Test::RecordProperty("Sky83Dispatches", std::to_string(sky::RVX_ORDERS + 1));
        Test::RecordProperty("Sky83ReadbackBytes", std::to_string(observations.size() * sizeof(sky::State)));
        sky::Errors errors;
        std::array<sky::Result, sky::RVX_COLUMNS> results{};
        for (uint32 id = 0; id < sky::RVX_COLUMNS; ++id)
        {
            SCOPED_TRACE(sky::RVX_SCENARIOS[id / sky::RVX_BANDS].name);
            SCOPED_TRACE(id % sky::RVX_BANDS);
            ASSERT_NO_FATAL_FAILURE(sky::CompareColumn(inputs[id], id, observations, results[id], errors));
        }
        ASSERT_NO_FATAL_FAILURE(sky::CheckPhysics(inputs, results));
        EXPECT_EQ(errors.checkedPackets, sky::RVX_CELLS * sky::RVX_ORDERS * sky::RVX_DIRECTIONS);
        EXPECT_EQ(errors.checkedBalances, sky::RVX_COLUMNS * sky::RVX_ORDERS);
        Test::RecordProperty("Sky83PacketChecks", std::to_string(errors.checkedPackets));
        Test::RecordProperty("Sky83EnergyChecks", std::to_string(errors.checkedBalances));
        Test::RecordProperty("Sky83MaxTransmittanceError", sky::Decimal(errors.curved));
        Test::RecordProperty("Sky83MaxCurvedDepthError", sky::Decimal(errors.curvedDepth));
        Test::RecordProperty("Sky83MaxColumnError", sky::Decimal(errors.column));
        Test::RecordProperty("Sky83MaxPacketError", sky::Decimal(errors.packet));
        Test::RecordProperty("Sky83MaxOrderError", sky::Decimal(errors.order));
        Test::RecordProperty("Sky83MaxEnergyError", sky::Decimal(errors.conservation));
        device->WaitIdle();
        const auto validation = device->GetNativeValidationDiagnostics();
        Test::RecordProperty("NativeWarnings", std::to_string(validation.warningCount));
        Test::RecordProperty("NativeErrors", std::to_string(validation.errorCount));
        Test::RecordProperty("NativeCorruption", std::to_string(validation.corruptionCount));
        EXPECT_TRUE(validation.available && validation.enabled && validation.readComplete);
        EXPECT_EQ(validation.warningCount, 0u);
        EXPECT_EQ(validation.errorCount, 0u);
        EXPECT_EQ(validation.corruptionCount, 0u);
        EXPECT_EQ(device->QueryRuntimeStatus(), RHIDeviceRuntimeStatus::Ready);
    }
} // namespace RVX::Test
