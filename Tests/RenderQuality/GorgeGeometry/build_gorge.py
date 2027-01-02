"""Link a disposable Gorge query host from verified stock Release inputs."""
import argparse
from pathlib import Path
import sys

HERE = Path(__file__).resolve().parent
SHARED = HERE.parents[1] / "ProbeVisibilityValidation/RoomCamera"
sys.path.insert(0, str(SHARED))
from build import ROOT, build_host, require

GORGE = "Samples/RenderVerseSamples/Scenes/RainfallGorgeSample.cpp"
RENDER = "Source/Runtime/Render"
UNITS = (
    (GORGE, "Samples/RenderVerseSamples", "RVX_Gfx25SampleScenarios", "?Setup@RainfallGorgeSample@"),
    (RENDER + "/Private/RenderSubsystem.cpp", RENDER, "RVX_Render", "?Initialize@RenderSubsystem@RVX@@"),
    (RENDER + "/Private/Passes/DepthPrepass.cpp", RENDER, "RVX_RenderSurface", "?TryDrawPlannedDirect@DepthPrepass@"),
    (RENDER + "/Private/Passes/OpaquePass.cpp", RENDER, "RVX_RenderSurface", "?TryDrawPlannedDirect@OpaquePass@"),
    (RENDER + "/Private/Passes/ShadowPass.cpp", RENDER, "RVX_RenderLighting", "?RenderCascade@ShadowPass@"),
)


def replace(source, anchor, replacement):
    require(source.count(anchor) == 1, ("Gorge instrumentation source drift", anchor))
    return source.replace(anchor, replacement)


def adopted(source):
    anchor = "    const auto finestEnd = meshIds.begin() + RVX_CHUNK_COUNT;"
    return '#include "GorgeRocks.h"\n#include "RenderExtraction/EcsFrozenSceneBridge.h"\n' + replace(
        source, anchor, """    if (meshIds.size() <= 212 || GorgeLab::adopted.load())
        return false;
    for (const auto& row : m_model.status.entityMappings)
    {
        const auto* mesh = context.scene.GetRegistry().TryGet<SceneECS::Mesh>(row.entity);
        if (!mesh || (mesh->meshAssetId != meshIds[211] && mesh->meshAssetId != meshIds[212]))
            continue;
        const auto id = SceneECS::MakeFrozenSceneObjectId(
            context.scene.GetSceneRuntimeId(), row.entity, SceneECS::FrozenSceneObjectType::Mesh);
        GorgeLab::sources.Add({mesh->meshAssetId.value, EcsFrozenSceneBridge::DeriveRenderId(id),
                              row.sourceNodeIdentity.value, mesh->meshAssetId == meshIds[211] ? 211U : 212U});
    }
    GorgeLab::sources.Validate();
    GorgeLab::adopted.store(true);
""" + anchor)


def owner(source):
    begin = "            const auto frameBeginAcquireStart = std::chrono::steady_clock::now();"
    source = replace(source, begin, """            std::unique_ptr<GorgeLab::Frame> gorge;
            if (!GorgeLab::failed && captureRequest.requestId && captureRequest.kind == RenderFrameCaptureKind::Color &&
                GorgeLab::GetMode() != GorgeLab::Mode::None)
                gorge = std::make_unique<GorgeLab::Frame>(*m_context->GetDevice(), frameSequence,
                                                          captureRequest.requestId);
""" + begin)
    finish = "            RecordFirstPresent(frameSequence);"
    return replace(source, finish, """            if (gorge)
            {
                try
                {
                    auto* tracker = RenderContextInternalAccess::GetSubmissionTracker(*m_context);
                    GorgeLab::Check(frameQualificationAccepted && tracker &&
                                        submittedPoint.domain == GPUQueueDomain::Graphics &&
                                        tracker->Query(submittedPoint) == GPUCompletionStatus::Completed &&
                                        m_lastCaptureResult.IsComplete() &&
                                        m_lastCaptureResult.requestId == captureRequest.requestId &&
                                        m_lastCaptureResult.frameSequence == frameSequence,
                                    "Gorge readback requires completed submission and presented capture");
                    gorge->Complete(submittedPoint.value, phases);
                }
                catch (const std::exception& exception)
                {
                    std::fprintf(stderr, "[RENDER] [error] Gorge readback failed: %s\\n", exception.what());
                }
            }
""" + finish)


def direct(source, opaque):
    begin = "        ctx.BeginRenderPass(rpDesc);"
    layer = "0"
    if opaque:
        layer = ("m_surfaceRoute == OpaqueRasterSurfaceRoute::DeferredOpaque ? 1U : "
                 "m_surfaceRoute == OpaqueRasterSurfaceRoute::ForwardSpecialOpaque ? 5U : 99U")
    guard = ('        if (GorgeLab::current.load()) GorgeLab::Check(depthTargetView != nullptr, '
             '"Missing Deferred depth view");\n' if opaque else '')
    source = replace(source, begin, guard +
                     f"        GorgeLab::Recording recording(context, m_recordIdentity, {layer});\n" + begin)
    # Only wrap Direct. A GPU-driven lane would fail the capture driver's
    # Direct-only evidence checks even if it happened to output the same image.
    anchor = """            args.firstInstance};
        const RenderSubmissionResult submission = strategy.Submit(ctx, request);"""
    source = replace(source, anchor, """            args.firstInstance};
        if (GorgeLab::active)
            GorgeLab::active->BeginDraw(ctx, planned.packet, *m_renderScene, request.directIndexed.indexCount);
        const RenderSubmissionResult submission = strategy.Submit(ctx, request);
        if (GorgeLab::active)
            GorgeLab::active->EndDraw(ctx, submission.recorded);""")
    end = "        ctx.EndRenderPass();"
    return replace(source, end, end + """
        if (GorgeLab::active)
            GorgeLab::active->Resolve(ctx);""")


def directional(source):
    begin = "    ctx.BeginRenderPass(rpDesc);"
    source = replace(source, begin,
                     "    GorgeLab::Recording recording(context, m_recordIdentity, 2U + cascadeIndex);\n" + begin)
    start = source.index("        ctx.DrawIndexed(", source.index("void ShadowPass::RenderCascade("))
    end = source.index("        ++m_stats.drawCount;", start)
    source = source[:start] + """        if (GorgeLab::active)
            GorgeLab::active->BeginDraw(ctx, planned.packet, *m_renderScene, arguments.indexCount);
""" + source[start:end] + """        if (GorgeLab::active)
            GorgeLab::active->EndDraw(ctx, true);
""" + source[end:]
    return replace(source, "\n    ctx.EndRenderPass();\n}", """
    ctx.EndRenderPass();
    if (GorgeLab::active)
        GorgeLab::active->Resolve(ctx);
}""")


def transform(path, source):
    if path.name == "RainfallGorgeSample.cpp":
        return adopted(source)
    if path.name == "RenderSubsystem.cpp":
        code = owner(source)
    elif path.name == "ShadowPass.cpp":
        code = directional(source)
    else:
        require(path.stem in ("DepthPrepass", "OpaquePass"), path)
        code = direct(source, path.stem == "OpaquePass")
    return '#include "GorgeQueries.h"\n' + code


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    options = parser.parse_args()
    files = [Path(__file__).resolve(), HERE / "GorgeQueries.h", HERE / "GorgeRocks.h", SHARED / "build.py"]
    build_host(options.tag, base=ROOT / "build/N0", image_stem="GorgeQueries",
               schema="RVX.GorgeGeometry.Host.v1", unit_suffix="gorge", replacements=UNITS,
               source_transform=transform, include_dir=HERE, source_files=files,
               extra_includes={GORGE: (ROOT / "Source/Runtime/RenderExtraction/Include",)})


if __name__ == "__main__":
    main()
