"""Add raw CSM summaries to the isolated Gorge attachment host."""
from build_gorge import replace


def shadow(source):
    source = replace(source, '    shadowDesc.debugName = "DirectionalShadowCascadeArray";',
                     '''    if (GorgeLab::currentCascadeReadback.load())
        shadowDesc.usage = shadowDesc.usage | RHITextureUsage::CopySrc;
    shadowDesc.debugName = "DirectionalShadowCascadeArray";''')
    return replace(source, "    if (!localShadowWorkRequested || results == nullptr)",
                   """    if (auto* capture = GorgeLab::currentCascadeReadback.load())
    {
        GorgeLab::Check(primaryLight.IsShadowEligible() && results && sharedState->contextValid &&
                            sharedState->recorder && pipelineCache,
                        "Missing Gorge directional cascade recording");
        const auto& recorder = *sharedState->recorder;
        capture->Record(graph, execution.identity, recorder.GetCascadeTextureHandles(),
                        recorder.GetConfig().shadowMapSize, pipelineCache->GetDepthClearValue());
    }

    if (!localShadowWorkRequested || results == nullptr)""")


def owner(source):
    source = replace(source, "            const auto frameBeginAcquireStart = std::chrono::steady_clock::now();",
                     """            std::unique_ptr<GorgeLab::CascadeReadback> gorgeCascades;
            if (gorgeAttachments)
                gorgeCascades = std::make_unique<GorgeLab::CascadeReadback>(
                    *m_context->GetDevice(), frameSequence, captureRequest.requestId);
            const auto frameBeginAcquireStart = std::chrono::steady_clock::now();""")
    return replace(source, "                        gorgeAttachments->Complete();",
                   """                        gorgeAttachments->Complete();
                        gorgeCascades->Complete();""")


def transform(path, source):
    """Extend the ShadowPass and RenderSubsystem attachment transformations."""
    if path.name == "ShadowPass.cpp":
        source = shadow(source)
    elif path.name == "RenderSubsystem.cpp":
        source = owner(source)
    else:
        return source
    return '#include "GorgeCascadeReadback.h"\n' + source
