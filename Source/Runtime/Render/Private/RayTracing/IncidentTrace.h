#pragma once

#include "RayTracing/IncidentObserver.h"
#include "RayTracing/SceneGITables.h"
#include "Render/Pipelines/RasterBindingTypes.h"
#include "Render/Pipelines/RayTracingPipelines.h"

#include <array>
#include <memory>
#include <optional>
#include <vector>

namespace RVX
{
    namespace SceneGISurface { struct Recording; }

    // Owned by the frame that imported these resources. No per-dispatch
    // texture views or mutable execution flags belong to the shared scene.
    struct IncidentScene
    {
        RHIAccelerationStructureRef accelerationStructure;
        RHISamplerRef sampler;
        RHIBufferRef materials;
        RHIBufferRef geometry;
        std::vector<RHITextureViewRef> textures;
        std::array<std::vector<RHIBufferRef>, 4> meshBuffers;
        RGBufferHandle asStorage{}, materialHandle{}, geometryHandle{}, exposure{};
        RGTextureHandle depth{}, normal{}, environment{}, reflectionGuide{}, specularResponse{};
        std::vector<RGTextureHandle> textureHandles;
        std::array<std::vector<RGBufferHandle>, 4> meshHandles;
        RHITextureViewDesc environmentDesc{};
        uint32 width = 0, height = 0;
        bool sceneTransport = false;
        Ref<SceneGIStaticTables> sceneTables;
        FrozenFrameLightResources sceneLights;
        RGBufferHandle lightConstantHandle{}, pointLightHandle{}, spotLightHandle{}, supplementHandle{};
        RHIBufferRef supplement;
        struct ScreenInputs
        {
            RGTextureHandle baseColor{}, emission{}, identity{};
            RGBufferHandle slotHandle{};
            RHIBufferRef slots;
            uint32 rowCount = 0;
        };
        std::optional<ScreenInputs> screen;
        std::shared_ptr<SceneGISurface::Recording> surface;
    };

    struct IncidentDispatch
    {
        const char* name = nullptr;
        RHIPipelineRef pipeline;
        RHIShaderTableRef table;
        RHIDescriptorSetLayoutRef layout;
        RayTracingPipelineDependencies dependencies;
        RHIBufferRef constants;
        RHIBufferRef counters;
        RGBufferHandle constantHandle{}, counterHandle{};
        RGTextureHandle response{}, output{}, pointOutput{};
        std::shared_ptr<IIncidentObserver> observer;
        // Compact dispatch, independent of the primary view's resolution.
        struct ProbeGrid
        {
            uint32 width = 0;
            uint32 height = 0;
            uint32 atlasHeight = 0;
            uint64 counterBytes = 0;
            bool adaptive = false;
        };
        std::optional<ProbeGrid> probeGrid{};
        // Only the Vulkan full-density lit program can consume a row band.
        std::optional<uint32> bandIndex{};
    };

    // Each pass has its own descriptor inputs, even when recorded against
    // the same TLAS and mesh tables. The graph retains the scene owner separately.
    class IncidentTrace final : public RefCounted
    {
    public:
        explicit IncidentTrace(const IncidentDispatch& dispatch);
        void Declare(RenderGraphBuilder& builder, const IncidentScene& scene);
        [[nodiscard]] bool Execute(RenderGraphPassContext& context, const IncidentScene& scene,
                                   IRHIDevice& device, uint64 sequence);

    private:
        IncidentDispatch m_dispatch;
        bool m_sceneTransport = false;
        bool m_screenTrace = false;
        std::shared_ptr<SceneGISurface::Recording> m_surface;
        std::array<RGTextureViewHandle, 3> m_screenViews{};
        Ref<SceneGIStaticTables> m_recordedTables;
        RGTextureViewHandle m_depth{}, m_normal{}, m_environment{}, m_response{};
        RGTextureViewHandle m_guide{}, m_specular{}, m_output{}, m_pointOutput{};
    };
}
