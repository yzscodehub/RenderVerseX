"""Link a private DX12 Gorge host with source-order per-node raster index selection."""

import argparse
from functools import partial
from pathlib import Path
import sys

HERE = Path(__file__).resolve().parent
GEO = HERE.parent
VELOCITY = HERE.parents[1]/"Velocity"
sys.path.insert(0, str(GEO))
import attachment_build
import build_gorge as base
import index_upload

sys.path.insert(0, str(VELOCITY))
import velocity_build

HEADER = '#include "ClusterReplay.h"\n'


def upload(path, source):
    instrumented = index_upload.transform(path, source)
    exact = """        if (recording && semantic == RenderMeshBufferSemantic::Index)
        {"""
    return base.replace(
        base.replace(instrumented, '#include "GorgeIndex.h"', '#include "ClusterUpload.h"'),
        exact, """        if (recording && (semantic == RenderMeshBufferSemantic::Position ||
                          semantic == RenderMeshBufferSemantic::UV))
        {
            try
            {
                if (semantic == RenderMeshBufferSemantic::Position)
                    ReadPositions(handle, original, range.stride);
                else
                    CheckUV(handle, original, range.stride);
            }
            catch (const std::exception& exception)
            {
                std::fprintf(stderr, "[RENDER] [error] Gorge cluster vertex streams: %s\\n", exception.what());
                Reject("The proven Gorge vertex streams did not upload");
                return false;
            }
        }
""" + exact)


def owner(source):
    begin = "            const auto frameBeginAcquireStart = std::chrono::steady_clock::now();"
    source = base.replace(source, begin, """            GorgeLab::Cluster::FrameGuard clusterFrame(frameSequence);
""" + begin)
    end = "            RecordFirstPresent(frameSequence);"
    source = base.replace(source, end, """            clusterFrame.Presented(submittedPoint, frameQualificationAccepted);
""" + end)
    shutdown = "                        m_sceneRenderer->Shutdown(bypassCompletion);"
    return base.replace(source, shutdown, shutdown + """
                        GorgeLab::Cluster::Flush(!bypassCompletion);""")


def opaque(source):
    field = """        std::unique_ptr<OpaquePass> recorder;
        bool contextValid = false;"""
    source = base.replace(source, field, field + "\n        RGBufferHandle clusterReplayIndex;")
    anchor = """    graph.AddPass<GraphPassData>(
        outputFamily == OpaqueRasterOutputFamily::DeferredGBuffer"""
    source = base.replace(source, anchor, """    const bool clusterRaster = contextValid && resultOwnershipValid && !gpuPlanned &&
        outputFamily == OpaqueRasterOutputFamily::DeferredGBuffer &&
        surfaceRoute == OpaqueRasterSurfaceRoute::DeferredOpaque;
    const auto clusterReplayIndex = GorgeLab::Cluster::Import(graph, clusterRaster);
""" + anchor)
    anchor = """         forwardSurfaceTargets,
         results](RenderGraphBuilder& builder, GraphPassData& data)"""
    source = base.replace(source, anchor, """         forwardSurfaceTargets,
         clusterReplayIndex,
         results](RenderGraphBuilder& builder, GraphPassData& data)""")
    anchor = "            data.recorder->Setup(builder, data.execution.view);"
    source = base.replace(source, anchor, """            data.clusterReplayIndex = GorgeLab::Cluster::Declare(builder, clusterReplayIndex);
""" + anchor)
    anchor = """            data.recorder->Execute(
                context, data.execution.view, results.get());"""
    source = base.replace(source, anchor, """            auto* clusterReplayBuffer = data.clusterReplayIndex.IsValid()
                ? context.GetBuffer(data.clusterReplayIndex) : nullptr;
            if (data.clusterReplayIndex.IsValid() && !clusterReplayBuffer)
            {
                context.MarkExecutionFailed("Gorge replay index binding is unavailable");
                return;
            }
            GorgeLab::Cluster::RasterScope clusterScope(data.execution.view, clusterReplayBuffer,
                surfaceRoute == OpaqueRasterSurfaceRoute::DeferredOpaque);
""" + anchor)
    anchor = """        if (boundIndexBuffer != planned.buffers.indexBuffer)
        {
            ctx.SetIndexBuffer(planned.buffers.indexBuffer, RHIFormat::R32_UINT);
            boundIndexBuffer = planned.buffers.indexBuffer;
        }"""
    source = base.replace(source, anchor, """        const auto clusterChoice = GorgeLab::Cluster::Select(
            planned.packet, planned.buffers.indexBuffer, *m_renderScene,
            m_recordIdentity.frameSequence, planned.instanced, planned.skinned);
        if (boundIndexBuffer != clusterChoice.buffer)
        {
            ctx.SetIndexBuffer(clusterChoice.buffer, RHIFormat::R32_UINT);
            boundIndexBuffer = clusterChoice.buffer;
        }""")
    anchor = """        request.directIndexed = {
            args.indexCount,
            args.instanceCount,
            args.firstIndex,
            args.vertexOffset,
            args.firstInstance};"""
    source = base.replace(source, anchor, """        request.directIndexed = {
            clusterChoice.draw.submittedCount,
            args.instanceCount,
            clusterChoice.draw.firstIndex,
            args.vertexOffset,
            args.firstInstance};""")
    anchor = "            recordedTableDraw |= planned.instanced && planned.usesMaterialParameterTable;"
    return base.replace(source, anchor, """            GorgeLab::Cluster::Recorded(clusterChoice, request.directIndexed.indexCount,
                                       request.directIndexed.firstIndex);
""" + anchor)


def transform(path, source, *, attachments):
    name = path.name
    if name == "RenderUploadProcessor.cpp":
        return '#include <cstdio>\n' + upload(path, source)

    if attachments:
        if name in ("ObjectVelocityPass.cpp", "SceneRenderer.cpp"):
            return velocity_build.transform(path, source)
        source = attachment_build.transform(path, source)
        if name == "RenderSubsystem.cpp":
            source = velocity_build.transform(path, source)
        if name == "ShadowPass.cpp" or name == "RenderSubsystem.cpp":
            import cascade_capture
            source = cascade_capture.transform(path, source)
    elif name == "RainfallGorgeSample.cpp":
        source = base.adopted(source)

    if name == "OpaquePass.cpp":
        if attachments:
            call = "GorgeLab::active->BeginDraw(ctx, planned.packet, *m_renderScene, request.directIndexed.indexCount);"
            source = base.replace(source, call, call[:-2] + ", request.directIndexed.firstIndex);")
        return HEADER + opaque(source)
    if name == "RenderSubsystem.cpp":
        return HEADER + owner(source)
    return source


def settings(attachments):
    if attachments:
        import cascade_capture
        names = ("build_gorge.py", "GorgeRocks.h", "attachment_build.py", "GorgeAttachments.h",
                 "GorgeQueries.h", "GorgeCascadeReadback.h")
        sources = [Path(cascade_capture.__file__).resolve(), VELOCITY/"velocity_build.py", VELOCITY/"VelocityReadback.h"]
        units = (*attachment_build.UNITS, *velocity_build.UNITS[:2])
    else:
        names = ("build_gorge.py", "GorgeRocks.h")
        sources = []
        chosen = {"RainfallGorgeSample", "RenderSubsystem", "OpaquePass"}
        units = tuple(row for row in base.UNITS if Path(row[0]).stem in chosen)
    sources += [GEO / name for name in (*names, "index_upload.py")]
    units = (*units, index_upload.SPEC)
    includes = {row[0]: (GEO, VELOCITY) + ((base.ROOT/"Source/Runtime/RenderExtraction/Include",)
                                         if row[0] == base.GORGE else ()) for row in units}
    return units, sources, includes


def check_transforms(attachments):
    units, _, _ = settings(attachments)
    for path, *_ in units:
        source = base.ROOT/path
        original = source.read_text(encoding="utf-8-sig")
        converted = transform(source, original, attachments=attachments)
        base.require(original != converted, ("Missing private substitution", path))
        print(path)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--kind", choices=("attachments", "profile"), default="attachments")
    options = parser.parse_args()
    attachments = options.kind == "attachments"
    units, sources, includes = settings(attachments)
    base.build_host(options.tag, base=base.ROOT/"build/N0", image_stem="GorgeCluster",
                    schema="RVX.GorgeGeometry.Host.v1", unit_suffix="gorgecluster",
                    replacements=units, source_transform=partial(transform, attachments=attachments), include_dir=HERE,
                    source_files=[Path(__file__).resolve(), base.SHARED/"build.py", HERE/"ClusterReplay.h",
                                  HERE/"ClusterUpload.h", *sources], extra_includes=includes)


if __name__ == "__main__":
    main()
