#pragma once

#include "Core/MathTypes.h"
#include "Render/Graph/RenderGraph.h"
#include "RenderContracts/RenderIdentity.h"

#include <memory>

namespace RVX
{
    class IShaderProgramProvider;
    class RenderResourceRegistry;
    struct VirtualGeometryRecording;

    struct VirtualGeometryRasterOutput
    {
        RGBufferHandle visibility{};
        RGBufferHandle indices{};
        RGBufferHandle arguments{};
        uint32 blockCount = 0;
        uint32 triangleCount = 0;
        uint32 leafCount = 0;

        // Check in the dependent Graphics callback before consuming either
        // output. This proves command recording, not GPU completion.
        [[nodiscard]] bool ReadyForDraw() const noexcept;

    private:
        friend class VirtualGeometryRaster;
        std::shared_ptr<VirtualGeometryRecording> m_recording;
    };

    class VirtualGeometryRaster final
    {
    public:
        // The rigid raster path stores three affine rows. A projective
        // fourth row cannot participate in the V6 object-space bound.
        [[nodiscard]] static bool SupportsWorld(const Mat4& world) noexcept
        {
            return world[0][3] == 0.0f && world[1][3] == 0.0f &&
                   world[2][3] == 0.0f && world[3][3] == 1.0f;
        }

        [[nodiscard]] bool Initialize(IRHIDevice& device, IShaderProgramProvider& provider);
        [[nodiscard]] bool IsReady() const noexcept;

        // One exact-generation mesh and one view per recording. The caller
        // declares IndexBuffer and IndirectArgument reads in the consuming pass.
        [[nodiscard]] bool AddPasses(RenderGraph& graph, const RenderResourceRegistry& registry,
                                     RenderResourceHandle mesh, uint64 expectedContentRevision,
                                     const Mat4& world, const Mat4& viewProjection,
                                     VirtualGeometryRasterOutput& out);

    private:
        struct Pipelines;
        std::shared_ptr<const Pipelines> m_pipelines;
    };
}
