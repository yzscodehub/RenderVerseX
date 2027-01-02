#pragma once

/**
 * @file SurfaceRenderer.h
 * @brief What water and rivers have in common when they are drawn.
 *
 * Their shaders read the finished opaque scene and write the finished pixel: the liquid
 * already contains what lies behind it. Depth is only tested.
 *
 * The bindings are the same for all: b0 constants, t1 scene color, t2 scene depth, s3 linear sampler,
 * t4 volumetric lighting, t5 exposure, t6 environment.
 */

#include "Render/Features/IRenderFeature.h"
#include "Render/Features/RenderFeatureServices.h"

#include <array>
#include <cstddef>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace RVX
{
    struct ViewData;
} // namespace RVX

namespace RVX::Water
{
    class SurfaceRenderer final
    {
    public:
        /** Room for the constants of one item. Constant buffers start at multiples of 256 bytes. */
        static constexpr uint32 ConstantsStride = 1024;
        static constexpr uint32 MaxItems = 64;

        struct Desc
        {
            /** Of the feature, its pass and its resources. */
            const char* name = nullptr;
            const char* shader = nullptr;
            RHIInputLayoutDesc inputLayout;
            RHIPrimitiveTopology topology = RHIPrimitiveTopology::TriangleList;
        };

        struct Item
        {
            RHIBufferRef vertices;
            /** 32-bit. Without them the vertices are drawn in their order. */
            RHIBufferRef indices;
            /** Of the indices, or of the vertices if there are none. */
            uint32 count = 0;
        };

        /** Writes the constants of one item. The scene color is shifted by @p rasterToColorUV. */
        using WriteConstants = std::function<void(size_t item, Vec2 rasterToColorUV, std::span<std::byte> block)>;

        SurfaceRenderer(const RenderFeatureServices& services, Desc desc);

        [[nodiscard]] RenderFeatureDescriptor Describe() const;
        [[nodiscard]] RenderFeatureReadiness GetReadiness(bool hasWork) const;
        [[nodiscard]] RenderFeatureId GetId() const { return m_id; }

        void AddPass(RenderFeatureGraphBuilder& builder, RenderGraphBlackboard& blackboard,
                     std::shared_ptr<const ViewData> view, std::vector<Item> items,
                     const WriteConstants& writeConstants);

        /** @brief A buffer that is filled once, null if that failed. */
        template<typename Value>
        [[nodiscard]] RHIBufferRef CreateFilledBuffer(RHIBufferUsage usage, std::span<const Value> values,
                                                      const char* name) const
        {
            return CreateFilledBuffer(usage, std::as_bytes(values), sizeof(Value), name);
        }

    private:
        struct PassData;

        [[nodiscard]] std::string CreatePipeline(IShaderProgramProvider& shaderPrograms);
        [[nodiscard]] RHIBufferRef CreateFilledBuffer(RHIBufferUsage usage, std::span<const std::byte> bytes,
                                                      uint32 stride, const char* name) const;
        void Draw(const PassData& data, RenderGraphPassContext& context) const;

        RenderFeatureId m_id;
        IRHIDevice& m_device;
        PipelineCache& m_pipelineCache;
        bool m_reverseZ = false;
        Desc m_desc;
        std::string m_problem;

        RHIDescriptorSetLayoutRef m_setLayout;
        RHIPipelineLayoutRef m_pipelineLayout;
        RHIShaderRef m_vertexShader;
        RHIShaderRef m_pixelShader;
        RHISamplerRef m_sampler;
        RHIPipelineRef m_pipeline;
        /** Each frame in flight has its own. */
        std::array<RHIBufferRef, RVX_MAX_FRAME_COUNT> m_constants;
    };
} // namespace RVX::Water
