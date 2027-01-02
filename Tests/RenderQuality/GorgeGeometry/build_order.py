"""Link the attested 211 index experiment without modifying any product file."""
import argparse
from functools import partial
from pathlib import Path

import attachment_build
import build_gorge as base
import build_profile
import index_upload


def opaque(source):
    source = base.replace(source, """        if (boundIndexBuffer != planned.buffers.indexBuffer)
        {
            ctx.SetIndexBuffer(planned.buffers.indexBuffer, RHIFormat::R32_UINT);
            boundIndexBuffer = planned.buffers.indexBuffer;
        }""", """        uint32 submittedCount = planned.packet.packet.arguments.indexCount;
        auto* const rasterIndex = m_surfaceRoute == OpaqueRasterSurfaceRoute::DeferredOpaque
            ? GorgeLab::SelectRasterIndex(planned.packet, planned.buffers.indexBuffer, 0,
                                          m_recordIdentity.frameSequence, &submittedCount)
            : planned.buffers.indexBuffer;
        if (boundIndexBuffer != rasterIndex)
        {
            ctx.SetIndexBuffer(rasterIndex, RHIFormat::R32_UINT);
            boundIndexBuffer = rasterIndex;
        }""")
    return base.replace(source, "request.directIndexed = {\n            args.indexCount,",
                        "request.directIndexed = {\n            submittedCount,")


def shadow(source):
    source = base.replace(source, "RHIDescriptorSet* frameSet, BindingState& bound) const",
                          "RHIDescriptorSet* frameSet, BindingState& bound, uint32 layer = 0, uint64 frame = 0) const")
    source = base.replace(source, "planned.Bind(ctx, planned.pipeline, frameSet, bound);",
                          "planned.Bind(ctx, planned.pipeline, frameSet, bound, 1U + cascadeIndex, m_recordIdentity.frameSequence);")
    return base.replace(source, """        if (bound.indices != buffers.indexBuffer)
        {
            ctx.SetIndexBuffer(buffers.indexBuffer, RHIFormat::R32_UINT);
            bound.indices = buffers.indexBuffer;
        }""", """        auto* const rasterIndex = layer
            ? GorgeLab::SelectRasterIndex(packet, buffers.indexBuffer, layer, frame)
            : buffers.indexBuffer;
        if (bound.indices != rasterIndex)
        {
            ctx.SetIndexBuffer(rasterIndex, RHIFormat::R32_UINT);
            bound.indices = rasterIndex;
        }""")


def transform(path, source, *, capture):
    if path.name == "RenderUploadProcessor.cpp":
        return index_upload.transform(path, source)
    if capture:
        import cascade_capture
        source = attachment_build.transform(path, source)
        if path.stem in ("RenderSubsystem", "ShadowPass"):
            source = cascade_capture.transform(path, source)
    elif path.name != "ShadowPass.cpp":
        source = build_profile.transform(path, source)
    if path.name == "OpaquePass.cpp":
        source = opaque(source)
    elif path.name == "ShadowPass.cpp":
        source = shadow(source)
    elif path.name == "RenderSubsystem.cpp":
        begin = "            const auto frameBeginAcquireStart = std::chrono::steady_clock::now();"
        source = base.replace(source, begin, "            GorgeLab::OrderFrame orderFrame(frameSequence);\n" + begin)
        present = "            RecordFirstPresent(frameSequence);"
        source = base.replace(source, present,
                              "            orderFrame.Presented(submittedPoint.value, frameQualificationAccepted);\n"
                              + present)
        shutdown = "                        m_sceneRenderer->Shutdown(bypassCompletion);"
        source = base.replace(source, shutdown, shutdown + "\n                        GorgeLab::FlushOrder(!bypassCompletion);")
    else:
        return source
    return '#include "GorgeOrder.h"\n' + source


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--kind", choices=("attachments", "profile"), required=True)
    args = parser.parse_args()
    capture = args.kind == "attachments"
    paths = ["GorgeOrder.h", "GorgeRocks.h", "GorgeIndex.h", "index_upload.py", "build_gorge.py",
             "build_profile.py", "attachment_build.py"]
    if capture:
        paths.extend(("GorgeAttachments.h", "GorgeQueries.h", "GorgeCascadeReadback.h", "cascade_capture.py"))
        units = attachment_build.UNITS
    else:
        paths.append("GorgeProfile.h")
        units = tuple(row for row in base.UNITS if Path(row[0]).stem != "DepthPrepass")
    files = [Path(__file__).resolve(), base.SHARED / "build.py", *(base.HERE / p for p in paths)]
    base.build_host(args.tag, base=base.ROOT / "build/N0", image_stem="GorgeOrder",
                    schema="RVX.GorgeGeometry.Host.v1", unit_suffix="gorgeorder",
                    replacements=(*units, index_upload.SPEC),
                    source_transform=partial(transform, capture=capture),
                    include_dir=base.HERE, source_files=files,
                    extra_includes={base.GORGE: (base.ROOT / "Source/Runtime/RenderExtraction/Include",)})


if __name__ == "__main__":
    main()
