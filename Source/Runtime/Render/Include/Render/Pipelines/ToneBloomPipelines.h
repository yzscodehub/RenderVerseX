#pragma once

#include "RHI/RHI.h"

#include <functional>
#include <memory>
#include <string>

namespace RVX
{
    class PipelineStateStore;
    class RenderGraphPassContext;
    class RenderShaderProgramLoader;
    struct RenderShaderLoadDesc;

    enum class ToneBloomEffect : uint8
    {
        ToneMapping,
        Bloom
    };

    struct ToneBloomPipelineBinding
    {
        RHIPipelineRef pipeline;
        RHIPipelineLayoutRef layout;
        RHIDescriptorSetLayoutRef setLayout;
        RHIShaderRef vertexShader;
        RHIShaderRef pixelShader;

        [[nodiscard]] bool IsComplete() const noexcept
        {
            return pipeline && layout && setLayout && vertexShader && pixelShader;
        }

        [[nodiscard]] bool RetainForSubmission(RenderGraphPassContext& context) const;
    };

    class IToneBloomPipelineProvider
    {
    public:
        virtual ~IToneBloomPipelineProvider() = default;
        [[nodiscard]] virtual bool IsReady() const noexcept = 0;
        [[nodiscard]] virtual ToneBloomPipelineBinding GetDefault(
            ToneBloomEffect effect) const = 0;
        [[nodiscard]] virtual ToneBloomPipelineBinding Acquire(
            ToneBloomEffect effect, RHIFormat outputFormat) = 0;
    };

    enum class ToneBloomLookupOutcome : uint8
    {
        Invalid,
        Hit,
        Created,
        CreationFailed
    };

    struct ToneBloomLookupEvent
    {
        ToneBloomEffect effect;
        ToneBloomLookupOutcome outcome;
        uint64 stateHash = 0;
        const char* error = nullptr;
    };

    // Lifecycle entry points preserve the shared renderer's shader, layout,
    // and pipeline initialization order.
    class IToneBloomPipelines : public IToneBloomPipelineProvider
    {
    public:
        virtual void Configure(
            IRHIDevice& device, PipelineStateStore& store,
            std::function<void(const ToneBloomLookupEvent&)> onLookup) = 0;
        [[nodiscard]] virtual bool LoadPrograms(
            RenderShaderProgramLoader& loader, const RenderShaderLoadDesc& fullscreenVertex,
            const RHIShaderRef& sharedVertex, uint64 sharedVertexHash,
            const std::string& bloomPath, std::string& error) = 0;
        [[nodiscard]] virtual bool CreateLayout(ToneBloomEffect effect, std::string& error) = 0;
        [[nodiscard]] virtual bool Prewarm(ToneBloomEffect effect, RHIFormat outputFormat) = 0;
        [[nodiscard]] virtual uint64 GetVertexProgramHash(ToneBloomEffect effect) const = 0;
        [[nodiscard]] virtual uint64 GetPixelProgramHash(ToneBloomEffect effect) const = 0;
        virtual void SetReady() noexcept = 0;
        virtual void Reset() noexcept = 0;
    };

    [[nodiscard]] std::unique_ptr<IToneBloomPipelines> CreateToneBloomPipelines();
} // namespace RVX
