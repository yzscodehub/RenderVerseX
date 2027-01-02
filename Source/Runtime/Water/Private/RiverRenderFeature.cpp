#include "RiverRenderFeature.h"

#include "RHI/RHIDevice.h"
#include "Render/Features/SceneInputs.h"
#include "Render/Renderer/RenderClipConvention.h"
#include "Render/Renderer/ViewData.h"
#include "SurfaceRenderer.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>

namespace RVX::Water
{
namespace
{
    /** RiverConstants in River.hlsl, which explains the values. */
    struct alignas(16) Constants
    {
        Mat4 viewProjection{1.0f};
        Mat4 inverseProjection{1.0f};
        Mat4 inverseViewProjection{1.0f};
        Vec4 cameraPositionAndTime{0.0f};
        Vec4 inverseExtentAndColorUV{0.0f};
        Vec4 viewParameters{0.0f};
        Vec4 cameraForward{0.0f};
        Vec4 colorAndSpeed{0.0f};
        Vec4 environment{0.0f};
    };
    static_assert(sizeof(Constants) <= SurfaceRenderer::ConstantsStride);

    [[nodiscard]] SurfaceRenderer::Desc GetDesc()
    {
        SurfaceRenderer::Desc desc{
            .name = "River", .shader = "Water/River.hlsl", .topology = RHIPrimitiveTopology::TriangleStrip};
        desc.inputLayout.AddElementAtLocation(0, "POSITION", 0, RHIFormat::RGBA32_FLOAT);
        desc.inputLayout.AddElementAtLocation(1, "TEXCOORD", 0, RHIFormat::RGBA32_FLOAT);
        desc.inputLayout.AddElementAtLocation(2, "TEXCOORD", 1, RHIFormat::RGBA32_FLOAT);
        return desc;
    }

    class RiverRenderFeature final : public IRenderFeature
    {
    public:
        explicit RiverRenderFeature(const RenderFeatureServices& services)
            : m_device(services.device), m_reverseZ(services.reverseZ), m_surfaces(services, GetDesc())
        {
        }

        RenderFeatureDescriptor Describe() const override { return m_surfaces.Describe(); }

        void Prepare(const RenderFeatureContext& context) override
        {
            m_view = context.view;
            m_seconds = context.effectTime.simulationSeconds;
            std::vector<Drawn> drawn;
            for (const RenderChannelItem<RiverRenderItem>& item : context.channels.Get<RiverRenderItem>())
            {
                if (item.value.ribbon != nullptr && drawn.size() < SurfaceRenderer::MaxItems)
                {
                    drawn.push_back({item.value, GetVertices(item.value)});
                }
            }
            // Rivers that are gone give their buffers back. The graph keeps those that the GPU still reads.
            std::erase_if(drawn, [](const Drawn& river) { return !river.vertices; });
            m_rivers = std::move(drawn);
        }

        RenderFeatureReadiness ResolveReadiness() const override
        {
            return m_surfaces.GetReadiness(!m_rivers.empty() && m_view != nullptr);
        }

        bool NeedsSceneDepthSnapshot() const override { return !m_rivers.empty(); }

        void AddPasses(RenderFeatureGraphBuilder& builder, RenderGraphBlackboard& blackboard) override
        {
            std::vector<SurfaceRenderer::Item> items;
            items.reserve(m_rivers.size());
            for (const Drawn& river : m_rivers)
            {
                items.push_back({.vertices = river.vertices, .count = static_cast<uint32>(river.item.ribbon->size())});
            }
            m_surfaces.AddPass(builder, blackboard, m_view, std::move(items),
                               [this](size_t index, Vec2 rasterToColorUV, std::span<std::byte> block)
                               {
                                   const Constants constants = MakeConstants(m_rivers[index].item, rasterToColorUV);
                                   std::memcpy(block.data(), &constants, sizeof(constants));
                               });
        }

        RenderFeatureExecutionReceipt CollectReceipt() const override { return {.featureId = m_surfaces.GetId()}; }

    private:
        struct Drawn
        {
            RiverRenderItem item;
            RHIBufferRef vertices;
        };

        /** A river that did not change keeps its ribbon, and with it its buffer. */
        [[nodiscard]] RHIBufferRef GetVertices(const RiverRenderItem& item) const
        {
            const auto known =
                std::ranges::find_if(m_rivers, [&](const Drawn& river) { return river.item.ribbon == item.ribbon; });
            return known != m_rivers.end()
                ? known->vertices
                : m_surfaces.CreateFilledBuffer<RiverVertex>(RHIBufferUsage::Vertex, *item.ribbon, "River.Vertices");
        }

        [[nodiscard]] Constants MakeConstants(const RiverRenderItem& item, Vec2 rasterToColorUV) const
        {
            const ViewData& view = *m_view;
            const RHIBackendType backend = m_device.GetBackendType();
            Constants constants;
            constants.viewProjection = ApplyBackendClipConvention(view.jitteredViewProjectionMatrix, backend);
            constants.inverseProjection = inverse(view.jitteredProjectionMatrix);
            constants.inverseViewProjection = view.inverseJitteredViewProjectionMatrix;
            // The pattern drifts with the time. Starting over from time to time keeps it exact.
            constants.cameraPositionAndTime =
                Vec4(view.cameraPosition, static_cast<float32>(std::fmod(m_seconds, 4096.0)));
            constants.inverseExtentAndColorUV =
                Vec4(1.0f / static_cast<float32>(view.viewportWidth), 1.0f / static_cast<float32>(view.viewportHeight),
                     rasterToColorUV.x, rasterToColorUV.y);
            constants.viewParameters = Vec4(m_reverseZ ? 1.0f : 0.0f, -0.5f * RasterClipYSign(backend),
                                            std::max(view.nearPlane, 0.001f), view.froxelFarDepthMeters);
            constants.cameraForward = Vec4(view.cameraForward, 0.0f);
            constants.colorAndSpeed = Vec4(item.color, item.speed);
            constants.environment = Vec4(SceneInputs::GetEnvironmentIntensity(view), 0.0f, 0.0f, 0.0f);
            return constants;
        }

        IRHIDevice& m_device;
        bool m_reverseZ = false;
        SurfaceRenderer m_surfaces;

        // The current frame.
        std::shared_ptr<const ViewData> m_view;
        float64 m_seconds = 0.0;
        std::vector<Drawn> m_rivers;
    };
} // namespace

std::vector<RiverVertex> BuildRiverRibbon(const River& river, const Mat4& transform)
{
    const std::vector<RiverPoint> path = SampleCenterline(river);
    std::vector<RiverVertex> vertices;
    vertices.reserve(path.size() * 2);
    float32 distance = 0.0f;
    float32 travel = 0.0f;
    float32 previousFactor = 1.0f;
    float32 energy = 0.0f;
    for (size_t i = 0; i < path.size(); ++i)
    {
        const RiverPoint& point = path[i];
        const Vec3 tangent = path[std::min(i + 1, path.size() - 1)].position - path[i > 0 ? i - 1 : i].position;
        const float32 run = length(Vec2(tangent.x, tangent.z));
        const Vec2 flow(tangent.x / run, tangent.z / run);
        const float32 grade = -tangent.y / run;
        const float32 speedFactor = 1.0f + std::clamp(grade * 2.5f, 0.0f, 0.8f);
        const float32 segment = i > 0 ? length(point.position - path[i - 1].position) : 0.0f;
        distance += segment;
        travel += segment * 0.5f * (1.0f / previousFactor + 1.0f / speedFactor);
        previousFactor = speedFactor;
        // A drop stirs up the water for some way behind it.
        energy = std::max(energy * std::exp(-segment / 3.5f), std::clamp((grade - 0.03f) / 0.22f, 0.0f, 1.0f));

        const Vec3 worldFlow = Mat3(transform) * Vec3(flow.x, 0.0f, flow.y);
        for (const float32 bank : {-1.0f, 1.0f})
        {
            // The cross section is cut along x, oblique to the flow. In meters along and
            // across the flow the ripples keep their size where the river gets wider.
            const float32 offset = bank * point.halfWidth;
            const float32 along = offset * flow.x;
            const float32 across = offset * flow.y;
            vertices.push_back(
                {.positionAndBank = Vec4(Vec3(transform * Vec4(point.position + Vec3(offset, 0.0f, 0.0f), 1.0f)), bank),
                 .flowGradeDistance = Vec4(worldFlow.x, worldFlow.z, grade, distance + along),
                 .acrossTravelEnergy = Vec4(across, travel + along / speedFactor, energy, 0.0f)});
        }
    }
    return vertices;
}

std::unique_ptr<IRenderFeature> CreateRiverRenderFeature(const RenderFeatureServices& services)
{
    return std::make_unique<RiverRenderFeature>(services);
}
} // namespace RVX::Water
