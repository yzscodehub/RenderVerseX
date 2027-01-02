#include "Render/PipelineCache.h"
#include "Render/Pipelines/PostProcessPipelines.h"
#include "Render/Pipelines/RasterPipelines.h"
#include "Render/Pipelines/DeferredLightingPipelines.h"
#include "Render/Pipelines/RayTracingPipelines.h"
#include "Render/Pipelines/ToneBloomPipelines.h"

namespace RVX
{
    PipelineCache::PipelineCache()
        : PipelineCache(CreateToneBloomPipelines(), CreateDeferredLightingPipelines(), CreateRayTracingPipelines(), CreateRasterPipelines(), CreatePostProcessPipelines())
    {
    }

    PipelineCache::PipelineCache(IShaderProgramProvider& shaderProgramProvider)
        : PipelineCache(shaderProgramProvider, CreateToneBloomPipelines(), CreateDeferredLightingPipelines(), CreateRayTracingPipelines(), CreateRasterPipelines(), CreatePostProcessPipelines())
    {
    }
} // namespace RVX
