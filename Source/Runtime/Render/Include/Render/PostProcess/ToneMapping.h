#pragma once

/**
 * @file ToneMapping.h
 * @brief Tone mapping post-process effect
 */

#include "Render/PostProcess/PostProcessStack.h"
#include "Render/PostProcess/ToneMappingTypes.h"
#include "Render/RenderDiagnostics.h"


namespace RVX
{
    class DisplayReadback;
    class IToneBloomPipelineProvider;
    class ResourceViewCache;

    /**
     * @brief Tone mapping post-process pass
     * 
     * Converts HDR scene color to LDR with gamma correction.
     */
    class ToneMappingPass : public IPostProcessPass
    {
    public:
        ToneMappingPass();
        ~ToneMappingPass() override = default;

        PostProcessPassDescriptor Describe() const override
        {
            const bool writesSRGB = m_outputColorSpace == ToneMappingOutputColorSpace::SRGB;
            return {PostProcessPassId::ToneMapping, "ToneMapping", PostProcessStage::ToneMap, 900,
                    PostProcessColorDomain::SceneLinearHDR,
                    writesSRGB ? PostProcessColorDomain::DisplayEncodedLDR
                               : PostProcessColorDomain::DisplayLinearLDR,
                    writesSRGB ? PostProcessTransfer::SceneLinearToDisplayEncoded
                               : PostProcessTransfer::SceneLinearToDisplayLinear};
        }
        const char* GetName() const override { return "ToneMapping"; }
        int32 GetPriority() const override { return 900; }  // Near the end

        void SetDisplayRequest(uint64 frame, uint64 request);
        [[nodiscard]] bool CompleteDisplayRequest(RenderFrameCaptureResult& result);

        void Configure(const PostProcessSettings& settings) override;
        void AddToGraph(RenderGraph& graph, RGTextureHandle input, RGTextureHandle output) override;
        void AddToGraph(RenderGraph& graph,
                        const PostProcessFrameInputs& frameInputs,
                        RGTextureHandle output) override;

        [[nodiscard]] uint64 GetLastExposureStateContentHash() const noexcept
        {
            return m_lastExposureStateContentHash;
        }

        /** @brief Arm an optional, one-frame raw input probe before graph build. */
        void SetPixelProbeRequest(const RenderFrameCaptureRequest& request,
                                  uint64 frameSequence,
                                  uint64 requiredSceneRevision,
                                  uint64 runtimeSurfaceGeneration);

        /**
         * @brief Map the raw probe after the carrying submission has completed.
         * @warning The caller must establish completion for frameSequence first.
         */
        [[nodiscard]] bool CompletePixelProbe(uint64 requestId,
                                              uint64 frameSequence,
                                              RenderFramePixelProbeResult& outResult);

        /**
         * @brief Provide GPU resources required by the fullscreen ToneMapping path
         */
        void SetResources(IRHIDevice* device, IToneBloomPipelineProvider* pipelines,
                          ResourceViewCache* viewCache);

        // =========================================================================
        // Configuration
        // =========================================================================

        void SetOperator(ToneMappingOperator op) { m_operator = op; }
        ToneMappingOperator GetOperator() const { return m_operator; }

        void SetGamma(float gamma) { m_gamma = gamma; }
        float GetGamma() const { return m_gamma; }

        void SetWhitePoint(float whitePoint) { m_whitePoint = whitePoint; }
        float GetWhitePoint() const { return m_whitePoint; }

        void SetOutputColorSpace(ToneMappingOutputColorSpace colorSpace) { m_outputColorSpace = colorSpace; }
        ToneMappingOutputColorSpace GetOutputColorSpace() const { return m_outputColorSpace; }

    private:
        struct PixelProbeReadback
        {
            RenderFramePixelProbeResult result{};
            RHIBufferRef buffer{};
            uint32 rowPitch = 0;
            bool armed = false;
            bool recorded = false;
        };

        bool EnsureRuntimeResources();
        void AddToGraphWithExposure(RenderGraph& graph,
                                    RGTextureHandle input,
                                    RGBufferHandle exposureState,
                                    uint64 exposureStateContentHash,
                                    RGTextureHandle output);

        ToneMappingOperator m_operator = ToneMappingOperator::ACES;
        ToneMappingOutputColorSpace m_outputColorSpace = ToneMappingOutputColorSpace::SRGB;
        float m_gamma = 2.2f;
        float m_whitePoint = 11.2f;
        IToneBloomPipelineProvider* m_pipelines = nullptr;
        ResourceViewCache* m_viewCache = nullptr;
        IRHIDevice* m_resourceDevice = nullptr;
        RHISamplerRef m_sampler;
        uint64 m_lastExposureStateContentHash = 0;
        PixelProbeReadback m_pixelProbe{};
        std::array<float32, 4> m_displayResponse{};
        uint64 m_displayFrame = 0;
        uint64 m_displayRequest = 0;
        std::shared_ptr<DisplayReadback> m_displayReadback;
    };

} // namespace RVX
