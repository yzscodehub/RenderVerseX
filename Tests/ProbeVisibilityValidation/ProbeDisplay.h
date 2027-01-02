#pragma once

#include "Render/Graph/RenderGraph.h"

namespace RVX
{
    class RenderContext;

    namespace Test
    {
        class ProbeDisplay final
        {
        public:
            void Initialize(RenderContext& context);
            void Record(RenderGraph& graph, RenderContext& context, RGBufferHandle resolved);

        private:
            RHIDescriptorSetLayoutRef m_descriptorLayout;
            RHIPipelineLayoutRef m_pipelineLayout;
            RHIPipelineRef m_pipeline;
            RHIFormat m_format = RHIFormat::Unknown;
        };
    }
}
