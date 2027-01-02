#include "WaterRenderFeature.h"

#include "RHI/RHIDevice.h"
#include "Render/Features/SceneInputs.h"
#include "Render/Renderer/RenderClipConvention.h"
#include "Render/Renderer/ViewData.h"
#include "SurfaceRenderer.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace RVX::Water
{
namespace
{
    /** Squares along one side of the grid that all surfaces share. */
    constexpr uint32 GridResolution = 64;

    struct Ripple
    {
        float32 length = 1.0f;
        /** Turned from the direction of the first wave, in radians. */
        float32 turn = 0.0f;
        float32 slope = 0.0f;
    };
    /** Waves that are smaller than a square of the grid. The pixel shader adds them. */
    constexpr std::array<Ripple, 8> Ripples{{{1.9f, 0.3f, 0.05f},
                                             {1.27f, -0.7f, 0.055f},
                                             {0.86f, 1.2f, 0.05f},
                                             {0.61f, -1.5f, 0.05f},
                                             {0.43f, 0.9f, 0.045f},
                                             {0.31f, -0.2f, 0.045f},
                                             {0.22f, 2.1f, 0.04f},
                                             {0.16f, -2.4f, 0.035f}}};

    /** WaterConstants in Water.hlsl, which explains the values. */
    struct alignas(16) Constants
    {
        Mat4 viewProjection{1.0f};
        Mat4 inverseProjection{1.0f};
        Mat4 inverseViewProjection{1.0f};
        Vec4 cameraPosition{0.0f};
        Vec4 inverseExtentAndColorUV{0.0f};
        Vec4 viewParameters{0.0f};
        Vec4 positionAndDepth{0.0f};
        Vec4 sizeRoughnessReflection{0.0f};
        Vec4 shallowColorAndRefraction{0.0f};
        Vec4 deepColorAndFoam{0.0f};
        Vec4 foamColorAndHeight{0.0f};
        Vec4 absorptionAndEnvironment{0.0f};
        Vec4 sunDirectionAndMips{0.0f};
        Vec4 sunIlluminance{0.0f};
        std::array<Vec4, MaxWaves> waveDirectionAmplitude{};
        std::array<Vec4, MaxWaves> waveSteepnessNumberPhase{};
        std::array<Vec4, Ripples.size()> ripples{};
    };
    static_assert(sizeof(Constants) <= SurfaceRenderer::ConstantsStride);

    [[nodiscard]] SurfaceRenderer::Desc GetDesc()
    {
        SurfaceRenderer::Desc desc{.name = "Water", .shader = "Water/Water.hlsl"};
        desc.inputLayout.AddElement("POSITION", RHIFormat::RG32_FLOAT);
        return desc;
    }

    class WaterRenderFeature final : public IRenderFeature
    {
    public:
        explicit WaterRenderFeature(const RenderFeatureServices& services)
            : m_device(services.device), m_reverseZ(services.reverseZ), m_surfaces(services, GetDesc())
        {
            CreateGrid();
        }

        RenderFeatureDescriptor Describe() const override { return m_surfaces.Describe(); }

        void Prepare(const RenderFeatureContext& context) override
        {
            m_view = context.view;
            m_seconds = context.effectTime.simulationSeconds;
            m_items.clear();
            for (const RenderChannelItem<WaterRenderItem>& item : context.channels.Get<WaterRenderItem>())
            {
                if (item.value.surface.size.x > 0.0f && m_items.size() < SurfaceRenderer::MaxItems)
                {
                    m_items.push_back(item.value);
                }
            }
        }

        RenderFeatureReadiness ResolveReadiness() const override
        {
            return m_surfaces.GetReadiness(!m_items.empty() && m_view != nullptr && m_grid.vertices && m_grid.indices);
        }

        bool NeedsSceneDepthSnapshot() const override { return !m_items.empty(); }

        void AddPasses(RenderFeatureGraphBuilder& builder, RenderGraphBlackboard& blackboard) override
        {
            m_surfaces.AddPass(builder, blackboard, m_view, std::vector(m_items.size(), m_grid),
                               [this](size_t index, Vec2 rasterToColorUV, std::span<std::byte> block)
                               {
                                   const Constants constants = MakeConstants(m_items[index], rasterToColorUV);
                                   std::memcpy(block.data(), &constants, sizeof(constants));
                               });
        }

        RenderFeatureExecutionReceipt CollectReceipt() const override { return {.featureId = m_surfaces.GetId()}; }

    private:
        /** A flat square with sides of one meter around the origin. */
        void CreateGrid()
        {
            constexpr uint32 Stride = GridResolution + 1;
            std::vector<Vec2> vertices;
            std::vector<uint32> indices;
            for (uint32 z = 0; z <= GridResolution; ++z)
            {
                for (uint32 x = 0; x <= GridResolution; ++x)
                {
                    vertices.emplace_back(static_cast<float32>(x) / GridResolution - 0.5f,
                                          static_cast<float32>(z) / GridResolution - 0.5f);
                    if (x < GridResolution && z < GridResolution)
                    {
                        const uint32 corner = z * Stride + x;
                        indices.insert(
                            indices.end(),
                            {corner, corner + Stride, corner + 1, corner + 1, corner + Stride, corner + Stride + 1});
                    }
                }
            }
            m_grid.vertices = m_surfaces.CreateFilledBuffer<Vec2>(RHIBufferUsage::Vertex, vertices, "Water.Vertices");
            m_grid.indices = m_surfaces.CreateFilledBuffer<uint32>(RHIBufferUsage::Index, indices, "Water.Indices");
            m_grid.count = static_cast<uint32>(indices.size());
        }

        [[nodiscard]] Constants MakeConstants(const WaterRenderItem& item, Vec2 rasterToColorUV) const
        {
            const ViewData& view = *m_view;
            const WaterSurface& surface = item.surface;
            const RHIBackendType backend = m_device.GetBackendType();
            const float32 nearPlane = std::max(view.nearPlane, 0.001f);
            Constants constants;
            constants.viewProjection = ApplyBackendClipConvention(view.jitteredViewProjectionMatrix, backend);
            constants.inverseProjection = inverse(view.jitteredProjectionMatrix);
            constants.inverseViewProjection = view.inverseJitteredViewProjectionMatrix;
            constants.cameraPosition = Vec4(view.cameraPosition, 0.0f);
            constants.inverseExtentAndColorUV =
                Vec4(1.0f / static_cast<float32>(view.viewportWidth), 1.0f / static_cast<float32>(view.viewportHeight),
                     rasterToColorUV.x, rasterToColorUV.y);
            constants.viewParameters =
                Vec4(m_reverseZ ? 1.0f : 0.0f, -0.5f * RasterClipYSign(backend), nearPlane, view.froxelFarDepthMeters);
            constants.positionAndDepth = Vec4(item.position, surface.depth);
            constants.sizeRoughnessReflection =
                Vec4(surface.size.x, surface.size.y, surface.roughness, surface.reflection);
            constants.shallowColorAndRefraction = Vec4(surface.shallowColor, surface.refraction);
            constants.deepColorAndFoam = Vec4(surface.deepColor, surface.foam);
            constants.foamColorAndHeight = Vec4(surface.foamColor, surface.foamHeight);
            constants.absorptionAndEnvironment = Vec4(surface.absorption, SceneInputs::GetEnvironmentIntensity(view));
            constants.sunDirectionAndMips = Vec4(normalize(-view.directionalLightDirection),
                                                 static_cast<float32>(view.textureIBLPrefilteredMipLevels));
            constants.sunIlluminance = Vec4(view.directionalLightColor * view.directionalLightIntensity, 0.0f);
            for (uint32 i = 0; i < surface.waveCount; ++i)
            {
                const Wave& wave = surface.waves[i];
                const WaveAtTime now = EvaluateWave(wave, m_seconds);
                constants.waveDirectionAmplitude[i] = Vec4(now.direction, wave.amplitude, 0.0f);
                constants.waveSteepnessNumberPhase[i] =
                    Vec4(wave.steepness, static_cast<float32>(now.waveNumber), static_cast<float32>(now.phase), 1.0f);
            }
            const Vec2 wind = surface.waveCount != 0 ? surface.waves[0].direction : Vec2(1.0f, 0.0f);
            for (size_t i = 0; i < Ripples.size(); ++i)
            {
                const Ripple& ripple = Ripples[i];
                const float32 angle = std::atan2(wind.y, wind.x) + ripple.turn;
                const WaveAtTime now = EvaluateWave(
                    {.direction = Vec2(std::cos(angle), std::sin(angle)), .length = ripple.length}, m_seconds);
                constants.ripples[i] = Vec4(now.direction * static_cast<float32>(now.waveNumber),
                                            static_cast<float32>(now.phase), ripple.slope * surface.rippleStrength);
            }
            return constants;
        }

        IRHIDevice& m_device;
        bool m_reverseZ = false;
        SurfaceRenderer m_surfaces;
        /** All surfaces share it. */
        SurfaceRenderer::Item m_grid;

        // The current frame.
        std::shared_ptr<const ViewData> m_view;
        float64 m_seconds = 0.0;
        std::vector<WaterRenderItem> m_items;
    };
} // namespace

std::unique_ptr<IRenderFeature> CreateWaterRenderFeature(const RenderFeatureServices& services)
{
    return std::make_unique<WaterRenderFeature>(services);
}
} // namespace RVX::Water
